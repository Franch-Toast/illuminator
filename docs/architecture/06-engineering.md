# 06 · 工程与构建

> 读者：实现与维护构建、测试、CI 的工程师；新建插件的工程师。
> 前置：[README](README.md) 的目录结构；Bazel 7.6.1 + bzlmod 基础。
> 本文给出目标划分、依赖边界、`plugin_so` 宏、eBPF 条件构建、四层测试、CI job、代码风格与错误处理约定。

## 1. 工具链基线

| 项 | 值 | 说明 |
|----|----|------|
| Bazel | 7.6.1 + bzlmod | `.bazelversion` 固定；BCR 拉三方依赖 |
| C++ 标准 | C++17 | `std::span`/`std::jthread`/`std::atomic_ref` 不可用（受 gcc 9.4 约束） |
| 编译器 | **CI 容器 `ubuntu:20.04`（gcc 9.4）为准**；本地开发机可能更高（本机实测 gcc 13.3），不作为基线 | CI 与本地编译器版本不一致时以 CI 结果判定；clang-17（`/usr/bin/clang-17`）仅用于 ASAN/TSAN 与 BPF |
| 插件 ABI | C99 | `src/abi` 用 `-std=c99` 编译一份做兼容性检查 |
| 前端 | Node 22（CI）、pnpm 10 | Node 20 已 EOL，CI 不使用 |
| 日志 | spdlog 1.17（BCR） | 允许作为三方依赖 |
| JSON | nlohmann_json 3.12（BCR） | 配置与 schema 处理 |
| YAML | yaml-cpp 0.9（BCR） | `illuminator.yaml` |
| HTTP/WS | Boost.Beast + Asio 1.90.0（BCR `boost.beast`） | 见 04 |

主 CI、eBPF 和发布工作流都用 `USE_BAZEL_VERSION` 显式选择 Bazel 版本。`BAZEL_VERSION` 用于 CI 缓存，Bazelisk 从 `USE_BAZEL_VERSION` 或 `.bazelversion` 选择版本，未找到配置时可能回退到最新版。主 CI 用 `bazel --version` 断言实际版本，让版本漂移在构建前暴露。

## 2. 包与目标

| 目录 | 主要目标 | 类型 |
|------|----------|------|
| `src/abi` | `:il_plugin`（`cc_library`，无依赖） | public |
| `src/core` | `:core`（reactor/timer/scheduler/pools/budget/backpressure/watchdog） | public |
| `src/core/platform/posix` | `:posix`（epoll/timerfd/eventfd/proc/dlopen 封装） | `//src/core:__subpackages__` |
| `src/core/platform/null` | `:null`（桩，返回 `kUnimplemented`） | `//src/core:__subpackages__` |
| `src/data` | `:data`（series/batch/aggregator/retention/downsampler/codec） | public |
| `src/plugin` | `:plugin`（catalog/loader/lifecycle/host_services）、`:schema` | `:plugin` 只对 `//src/runtime` 可见 |
| `src/control` | `:control`（功能状态、命令、操作记录、读取接口） | runtime / server |
| `src/runtime` | `:runtime`、`:publication`（发布接口） | cli / server |
| `src/server` | `:server`、`:control`（HTTP 路由适配）、`:web_assets` / `:web_assets_stub` | cli |
| `src/plugins/cpu_proc` | `:cpu_proc`（`plugin_so`） | public |
| `src/plugins/cpu_ebpf` | 一期不做 | — |
| `src/cli` | `:illuminator`（hermetic，链 `web_assets_stub`）、`:illuminator_web`（链 `web_assets`，`manual`） | public |
| `src/testkit` | `:testkit`（FakeHost/ManualClock/ScriptedReactor/fixture `.so`） | `//src/plugins:__subpackages__, //src/...:*_test` |
| `web` | `:dist`（genrule）、`:web_assets`（生成的 `cc_library`，`manual`） | `//src/server` |
| `tools` | `:json_to_c_header.py`（JSON → C 头文件脚本，genrule 以 `python3` 调用） | `//src/plugins/...` |

schema 生成脚本只依赖 Python 标准库。构建用 `exports_files` 暴露脚本，由 genrule 调用 CI 已提供的 `python3`。为单个脚本引入 `rules_python` 会增加 BCR 依赖和下载，旧版 Bazel 的原生 `py_binary` 在 Bazel 9 已移除。

### 2.1 依赖边界（CI 强制）

| 目标 | 项目内依赖与职责 |
|------|----------------|
| `//src/abi` | 独立 C 接口 |
| `//src/core`、`//src/data`、`//src/plugin` | 核心设施、指标基础与插件宿主依次复用下层 |
| `//src/control:control` | 独立控制模型与读取接口 |
| `//src/runtime:runtime` | 使用控制面、数据与插件设施 |
| `//src/server:server` | 使用控制面、指标数据、schema 校验和发布接口 |
| `//src/plugins/*` | 编译依赖限于插件目录和 C ABI 边界 |
| `//src/cli` | 装配运行时与服务端 |

`scripts/check_architecture_deps.sh` 在 CI 检查控制面、生产运行时和服务端目标的传递依赖。`scripts/check_plugin_deps.sh` 检查插件边界。Bazel visibility 限制插件宿主实现的调用方，服务端集成测试通过独立测试目标接入完整运行时。

## 3. `plugin_so` 宏

```python
# build/plugin.bzl（实现）
def plugin_so(name, srcs, deps = [], visibility = None, **kwargs):
    """Expose //pkg:name and produce name.so; entry must have default visibility.
    ...
    """
    copts = kwargs.pop("copts", [])
    linkopts = kwargs.pop("linkopts", [])
    cc_binary(
        name = name + ".so",
        srcs = srcs,
        deps = deps,
        copts = copts + ["-fvisibility=hidden", "-fno-exceptions", "-fno-rtti"],
        # sanitizer 运行时在宿主可执行文件里解析 __asan_report_* 等符号，
        # linkshared 插件无法满足 --no-undefined，故 il_san 时关闭该检查。
        linkopts = linkopts + select({
            "//:il_san_linux": [],
            "//:linux": ["-Wl,--no-undefined"],
            "//conditions:default": [],
        }),
        linkshared = True,
        visibility = visibility or ["//visibility:public"],
        **kwargs
    )
    native.alias(name = name, actual = ":" + name + ".so",
                 visibility = visibility or ["//visibility:public"])
```

`--config=asan` / `--config=tsan` 会额外传入 `--define=il_san=1`，对应根 `BUILD` 中的 `//:il_san_linux` 配置。

使用：

```python
# src/plugins/cpu_proc/BUILD
load("//build:plugin.bzl", "plugin_so")

plugin_so(
    name = "cpu_proc",
    srcs = ["cpu_proc.c", "config.c", "proc_stat.c"],
    deps = ["//src/abi:il_plugin"],
)
```

约定：

- `il_plugin_entry` 在源码中必须带 `__attribute__((visibility("default")))`；
- `-fno-exceptions` 是硬要求：插件内部若用 C++ 写了会抛异常的代码，编译期即失败（这是有意的）；
- 产物命名 `cpu_proc.so`，部署到 `plugins/` 目录（`bazel build //src/plugins/cpu_proc:cpu_proc` 后拷贝）；
- CI 检查导出符号：

```bash
# 导出符号判据（与 02 §9 K1 同一条命令）：--defined-only 覆盖全部段（T/D/R/B/W），
# 不只 grep ' T '；按符号名去重后必须恰好只有 il_plugin_entry。
nm -D --defined-only bazel-bin/src/plugins/cpu_proc/cpu_proc.so \
  | awk 'NF >= 3 { print $3 }' | sort -u \
  | diff - <(echo il_plugin_entry)
```

### 3.1 `cpu_proc` 插件契约（一期唯一插件）

源码：`src/plugins/cpu_proc/{cpu_proc.c,proc_stat.c,config.c}`（C11，只依赖 `//src/abi`），schema 三份随插件发布。

指标（metric schema 的单一真相是 `metric.schema.json`）：

| 指标 | 类型 | 单位 | 标签 | 说明 |
|------|------|------|------|------|
| `cpu.usage` | gauge | percent | `cpu=total\|0..N-1` | 总/每核占用率 |
| `system.load1/5/15` | gauge | count | — | `/proc/loadavg` |
| `system.procs_running` / `system.procs_blocked` | gauge | count | — | `/proc/stat` |
| `system.context_switch_rate` / `system.interrupt_rate` | gauge | **per_second** | — | 由 counter 差分得到 |
| `system.context_switches` / `system.interrupts` / `system.forks` | counter | count | — | 原始累计值 |
| `cpu.jiffies` | counter | count | `cpu`, `state` | 默认只出 total，`raw_per_cpu=true` 才出每核 |

语义与配置：

- 每周期只读一次 `/proc/stat` + `/proc/loadavg`，差分算 usage/rate；**首帧为 warmup**，只出 load 等无需差分的指标；
- `idle` 含 `iowait`；`guest`/`guest_nice` 已计入 user/nice，不重复累加；
- 配置（`config.schema.json`）：`interval_ms`（100..60000，默认 1000）、`per_cpu`、`raw_per_cpu`（默认 false）、`proc_root`（默认 `/proc`，单测注入 fixture）；
- **无需 root**；`ui_schema.json` 的 `summary` 显式给出 `cpu.usage{cpu=total}` 与 `load1`，每核热力图用 `query.exclude_labels: {cpu:"total"}` 排除总量；
- 测试：`proc_stat_test`（fixture `/proc` 两帧差分）、`plugin_test`（ABI conformance 子集：协商、生命周期、停止后无回调）。



`cpu_ebpf` 留待后续接入。`bpf_skeleton` 与 `--config=ebpf` 是二期方案，当前实际采集插件为 `cpu_proc`。eBPF 工作流找不到 `cpu_ebpf` 目标时跳过编译和测试。[一期目标](README.md#21-目标一期必须达成) · [eBPF 工作流](../../.github/workflows/ebpf.yml)

目标（二期）：**默认构建不依赖 bpftool / clang-17 / 内核头**，CI 普通 job 仍可完整构建与测试。

| 构建 | 产物 | 行为 |
|------|------|------|
| 默认（无 `--config=ebpf`） | `cpu_ebpf_unavailable.so` | 声明 `IL_CAP_NEEDS_ROOT`，`start()` 返回 `IL_ERR_UNSUPPORTED`，前端展示「未编译 eBPF 支持」 |
| `--config=ebpf` | `cpu_ebpf.so` | 链接生成的 skeleton，真实 attach |

```python
# build/ebpf.bzl（思路，沿用旧 bpf_skeleton genrule）
def bpf_skeleton(name, src, out):
    native.genrule(
        name = name,
        srcs = [src],
        outs = [out + ".c", out + ".h"],
        cmd = "$(location @llvm_toolchain//:clang) -O2 -g -target bpf " +
              "-D__TARGET_ARCH_x86 -I$(GENDIR) -c $(location {}) -o $(@D)/{}.o && "
              .format(src, out) +
              "$(location @bpftool//:bpftool) gen skeleton $(@D)/{}.o > $(@D)/{}.h".format(out, out),
        tools = ["@llvm_toolchain//:clang", "@bpftool//:bpftool"],
        tags = ["requires-network"],   # 若 bpftool 来自外部仓库
    )
```

`.bazelrc` 扩展：

```
build:ebpf --define=illuminator_ebpf=1
build:ebpf --@llvm_toolchain//:clang_version=17
```

BUILD 内用 `select()` 切换实现：

```python
cc_library(
    name = "cpu_ebpf_impl",
    srcs = select({
        "//conditions:default": ["cpu_ebpf_unavailable.cc"],
        ":ebpf_enabled": ["cpu_ebpf_real.cc", ":skeleton"],
    }),
)
```

（`config_setting(name="ebpf_enabled", values={"define": "illuminator_ebpf=1"})`。）

约束：

- BPF 对象与 skeleton 由构建期生成，**运行期不编译**；
- `libbpf` 版本固定在 Bazel 工具链（BCR 或 `third_party`），不依赖系统 `libbpf` 版本；
- `cpu_ebpf` 只在 `--config=ebpf` 下参与构建；普通 `bazel build //...` 必须成功。

## 5. 测试四层与验收标准

| 层 | 目标 | 覆盖 | 触发 | 验收 |
|----|------|------|------|------|
| **单测** | `//src/core/...`、`//src/data/...`、`//src/plugin/...`、`//src/server/...`、`//src/runtime:config_test` | reactor 语义、timer 边界、调度公平性与单在途、背压滞回、batch 编解码、rate 回绕/重置、降采样、schema 校验、HTTP/WS、operation 语义、配置解析 | 每次 build | 全绿；`--config=tsan` 无告警 |
| **契约（conformance）** | 规划 `//src/plugins/<p>:conformance_test` | [02 §9](02-plugin-abi.md) 的 K1–K17 | 未提供 | — |
| **集成** | `//src/server:integration_test`、`//src/server:runtime_integration_test` | fixture 插件走 load→create→start→批次增长→stop→destroy；HTTP/WS 全流程、RESYNC、关闭顺序、实例归属与跨入口版本一致性 | 每次 build | 全绿；主工作区已连续跑通 |
| **端到端** | `//src/plugins/cpu_proc:plugin_test` + `src/cli/e2e_cpu.py` | 真实 `/proc` 采样；真实 serve → enable → WS DATA → PATCH → disable | 每次 build / 手工 | 曲线在数秒内出现；脚本化 E2E 已由主工作区验证 |
| **稳定性** | 规划 `soak_test`、`unload_stress_test` | 100 实例 × 1 Hz + 50 WS 短压测（已做）；15 分钟 soak 与 10 000 次卸载回归未做 | 手工 / 夜间 | 无崩溃、无 dropped 失控 |

验收标准（一期整体）：

1. `bazel test //src/... --test_output=errors` 全绿；
2. `bazel test //src/core/... //src/data/... --config=tsan` 全绿；
3. `bazel test //src/plugin/... --config=asan` 全绿；
4. `cpu_proc` 的插件测试与集成测试全绿（conformance 套件尚未提供，见文末状态）；
5. 用 `//src/cli:illuminator_web`（或 `--web-root web/dist`）启动后，浏览器打开 `http://127.0.0.1:8090` 能看到 `cpu_proc` 的实时曲线，改配置后曲线参数变化在 2 s 内生效；
6. 默认 `//src/cli:illuminator` 不含内嵌前端资源：未找到本地 `web/dist` 时 `GET /` 返回 404，REST/WS 仍可用；有可读 `web/dist/index.html` 时回退到该目录（`local_web_root()`，相对 cwd）。

## 6. CI 五个 job

工作流文件 `.github/workflows/ci.yml`，共 **5 个 job**：`build-test`、`sanitizers`、`lint`、`deps-policy`、`frontend`。eBPF 条件构建与发布各自使用独立工作流（`ebpf.yml`、`release.yml`）。`build-test`、`lint`、`deps-policy` 和 ASan 使用 `ubuntu:20.04` 容器，TSan 和前端直接在 GitHub 托管虚拟机运行。

### job 1：`build-test`

```yaml
build-test:
  runs-on: ubuntu-latest
  container: ubuntu:20.04
  steps:
    - uses: actions/checkout@v4
    - name: install toolchain      # build-essential、gcc、g++、libelf-dev，装 bazelisk
    - name: Build
      run: bazel build //src/... --config=ci
    - name: Test
      run: bazel test //src/... --config=ci --test_output=errors
    - name: Upload test logs on failure
      if: failure()
      uses: actions/upload-artifact@v4
```

> 现状：`//web:dist` **不在**这个 job 里（genrule 需要网络）；`bazel test //src/...` 现覆盖 22 个测试目标（含 server/cli/plugins）。

### job 2：`sanitizers`

矩阵 `[asan, tsan]`，`fail-fast: false`。两项均使用 Clang 17，分别跑 `--config=asan --config=clang` 和 `--config=tsan --config=clang`。TSan 在独立的 `ubuntu-24.04` 虚拟机上将 `vm.mmap_rnd_bits` 设为 28，供 LLVM 17 预留影子内存地址。测试失败时按矩阵项上传 Bazel 输出和测试日志。 [运行器选择](../../.agents/notes/implemented/process/2026-12-07-tsan-runner-address-layout.md)

### job 3：`lint`

```yaml
lint:
  container: ubuntu:20.04
  steps:
    - name: buildifier (BUILD / MODULE.bazel 格式)
      run: buildifier --mode=check --lint=warn MODULE.bazel BUILD web/BUILD $(find src -name BUILD -o -name '*.bzl' | sort)
    - name: clang-format (C++ 格式)
      run: scripts/check_format.sh
```

现状：`//tools:clang_tidy` 与 `scripts/check_abi_boundary.sh` 都**没有**接入（目标与脚本均不存在）；`scripts/check_format.sh` 在找不到 `clang-format` 时 `exit 0`，CI 容器内装有 `clang-format` 所以生效。

### job 4：`deps-policy`

```yaml
deps-policy:
  container: ubuntu:20.04
  steps:
    - name: Check plugin dependencies
      run: scripts/check_plugin_deps.sh
```

插件依赖白名单对 `//src/plugins/...` 生效。任务先安装 `build-essential`，因为 Bazel 查询插件的传递依赖时会初始化 C++ 工具链，即使步骤本身只运行 `bazel query`。

### job 5：`frontend`

```yaml
frontend:
  defaults: { run: { working-directory: web } }
  steps:
    - uses: pnpm/action-setup@v4   # pnpm 10
    - uses: actions/setup-node@v4  # node 22，缓存 pnpm
    - run: pnpm install --frozen-lockfile
    - run: pnpm build              # tsc --noEmit && vite build
    - run: pnpm test               # vitest
    - uses: actions/upload-artifact@v4   # web/dist
```

### 独立工作流：`ebpf.yml` 与 `release.yml`

```yaml
# ebpf.yml
ebpf:
  on: { push: { paths: ["src/**/BUILD", ".bazelrc", "MODULE.bazel"] }, pull_request: ..., workflow_dispatch: }
  continue-on-error: true          # eBPF 是可选能力，失败不阻塞主 CI
  steps: [install llvm+clang+libbpf-dev, bazel build --config=ebpf]
```

- `ebpf.yml` 现在只做**编译与骨架生成校验**，不做真实 attach（托管 runner 无 `CAP_BPF`）；
- 触发条件是路径过滤 + `workflow_dispatch`，**不是** PR label；
- `release.yml` 在打 tag 或手动触发时构建并装配发布包，见「实现状态」里的空包风险。

五个 job 的职责互不重叠：`build-test` 保证正确性，`sanitizers` 保证内存与并发安全，`lint` 保证风格，`deps-policy` 保证依赖边界，`frontend` 保证前端可构建可测。eBPF 的真实 attach 仍然只在具备权限的环境手工跑（`scripts/ebpf_smoke.sh`）。

## 7. 代码风格

| 项 | 规定 |
|----|------|
| 格式化 | `.clang-format`（基于 Google 风格，但 **`IndentWidth: 4`、`ColumnLimit: 80`**，非 2 空格 100 列）——仓库已有，不另行修改；本地无 `clang-format` 时 `scripts/check_format.sh` 会跳过检查，以 CI 为准 |
| 静态检查 | `.clang-tidy`：`bugprone-*`、`performance-*`、`readability-braces-around-statements`；`modernize-*` 只开 C++17 可用的子集 |
| 命名 | 类型 `CamelCase`，函数/变量 `snake_case`，成员 `trailing_underscore_`，常量 `kCamelCase`；ABI 边界一律 `il_` 前缀 |
| 头文件 | `#ifndef ILLUMINATOR_<PATH>_H_`；`src/abi` 用 `.h`（C 兼容），其余 `src/` 内部用 `.h` 保持一致 |
| 注释 | 只写「为什么」，不写「做什么」；公共接口必须有契约注释（前置/后置/线程） |
| 错误传播 | 见 §8 |
| 禁止 | `std::endl`（用 `\n`）、裸 `new/delete`（用 `make_unique`）、`using namespace` 于头文件、`printf`（用 spdlog） |

## 8. 错误处理约定

### 8.1 三层

| 层 | 形态 | 说明 |
|----|------|------|
| ABI 边界 | `il_status {il_errc code, il_str message}` | **从不抛异常**；`-fno-exceptions` 编译 |
| 内部 C++ | `Result<T>`（自定义 `expected` 风格）或 `Status` | 不抛异常；错误必须被检查（`[[nodiscard]]`） |
| 进程级 | `log critical + exit(code)` | 仅启动期致命错误（端口占用、配置不可解析） |

```cpp
// src/core/status.h（示意）
enum class Code : int32_t { kOk = 0, kInvalidArg, kUnsupported, kConfig, kState,
                            kIo, kPermission, kBackpressure, kTimeout, kQuota, kInternal };

template <typename T>
class Result {
 public:
  static Result Ok(T v);
  static Result Err(Code c, std::string msg);
  bool ok() const;
  T& value();               // 调用前必须 ok()
  const std::string& message() const;
};
```

规则：

1. **错误码与 ABI 的 `il_errc` 一一对应**，`src/data/status_map.cc` 是唯一映射点，禁止散落 `static_cast`；
2. 每个错误必须在某一层被「消费」：要么转换为用户可见的 `problem+json` / WS EVENT，要么重试（有次数上限），要么记录并降级；**不允许静默吞掉**；
3. 热路径（`step`、编码、聚合）不构造 `std::string` 错误消息，只用错误码；消息只在边界生成；
4. `[[nodiscard]]` 标注所有返回 `Result`/`Status` 的函数，CI 用 clang-tidy 的 `bugprone-unused-return-value` 兜底；
5. 日志级别：`trace` 只用于本地调试（默认关闭）、`debug` 关键路径、`info` 生命周期、`warn` 可恢复异常（背压、权限不足）、`error` 需要人介入、`critical` 即将退出。

### 8.2 日志约定

```cpp
// 统一宏，禁止直接 spdlog::info
IL_LOG_INFO("instance {} started, plugin={} rev={}", id, plugin, rev);
IL_LOG_WARN("backpressure instance={} dropped={} bytes={}", id, dropped, bytes);
```

- 日志 sink：stderr（默认）+ 可选文件（`logging.file`），文件按 16 MiB 轮转、保留 5 份；
- 每条日志带 `instance_id` 与 `generation`（有则带），便于与 WS EVENT 对齐；
- 热路径（每秒每实例多次）只允许 `trace`，默认不编译输出。

## 9. 常用命令

```bash
# 全量构建与测试
bazel build //src/...
bazel test //src/... --test_output=errors

# 单测单个目标
bazel test //src/core:scheduler_test --test_output=all

# sanitizer
bazel test //src/core/... //src/data/... --config=tsan
bazel test //src/plugin/... --config=asan

# 前端
cd web && pnpm install --frozen-lockfile && pnpm dev
pnpm -C web test
pnpm -C web build

# 运行（默认二进制不含前端资源）
bazel build //src/cli:illuminator
./bazel-bin/src/cli/illuminator serve --config illuminator.yaml --web-root web/dist

# 含内嵌前端资源（需要网络与 pnpm）
bazel build //src/cli:illuminator_web
./bazel-bin/src/cli/illuminator_web serve --config illuminator.yaml
```

> 按项目约定，`bazel build` / `bazel test` 由开发者按需手动执行；本文只描述 CI 会跑什么。

## 10. 未覆盖与待验证

- **V1（待验证）**：Beast 编译成本与二进制体积。
- **V2（待验证）**：`//web:dist` 的 genrule 在 CI 容器内的可重复性（网络、pnpm store 缓存、`no-sandbox`）。
- **V10（待验证）**：`--config=ebpf` 下 `bpftool` 与 `clang-17` 通过 Bazel 外部仓库提供（而非系统安装）的可行性；当前环境 `bpftool` 是系统包，可能需要 `third_party` 封装。
- 未覆盖：发布流水线与制品签名、容器镜像构建。
- 未覆盖：性能基准的持续跟踪（只在 M5 做一次性压测）。

## 实现状态（2026-11-28）

> 口径：`//src/...` 共 22 个 `cc_test` 目标；`src/server`、`src/cli`、`src/plugins/cpu_proc`、`build/plugin.bzl`、`//src/server:web_assets` 均已存在。`//web:dist` 与 `//src/server:web_assets` 仍非 hermetic（`no-sandbox` + `requires-network`）。

### 已实现

| 文档章节 | 实现 | 位置 / 目标 |
|----------|------|-------------|
| §1 工具链 | `.bazelversion` 固定 7.6.1，CI 另设 `USE_BAZEL_VERSION` 并断言实际版本；bzlmod 依赖：`rules_cc`、`platforms`、`nlohmann_json` 3.12、`yaml-cpp` 0.9、`spdlog` 1.17、`googletest` 1.15.2、`boost.asio`/`boost.beast` 1.90.0.bcr.1 | `MODULE.bazel`、`.bazelversion`、`.github/workflows/ci.yml` |
| §1 C++17 与警告 | `-std=c++17`、`-Wall -Wextra`、`-fno-omit-frame-pointer`、`--strip=never`、`--stamp` + `workspace_status_command` | `.bazelrc`、`tools/workspace_status.sh` |
| §1 sanitizer 配置 | `--config=asan`、`--config=tsan`、`--config=opt`、`--config=dbg`、`--config=ci`、`--config=ebpf`（eBPF 仅配置位，无目标） | `.bazelrc` |
| §2 目标划分 | `//src/abi`、`//src/core`、`//src/core/platform/{posix,null}`、`//src/data`、`//src/plugin:{plugin,catalog_iface,lifecycle_iface,schema}`、`//src/server:{server,control,web_assets,web_assets_stub}`、`//src/cli:{illuminator,illuminator_web,runtime}`、`//src/plugins/cpu_proc`、`//src/testkit`、`//tools:json_to_c_header` | 各 `BUILD` |
| §2 abi 依赖边界 | `//src/abi:il_plugin` 无 `deps`，`hdrs` 只有 `il_plugin.h` | `src/abi/BUILD` |
| §2.1 依赖边界 | 控制面独立编译。运行时依赖控制面与插件宿主，服务端仅使用发布接口、只读视图与命令入口 | `src/control/BUILD`、`src/runtime/BUILD`、`scripts/check_architecture_deps.sh` |
| §2.1 依赖白名单脚本 | `scripts/check_plugin_deps.sh`（`bazel query` + `except //src/abi/...`）；`plugins/` 非空，已生效 | `scripts/check_plugin_deps.sh` |
| §3 `plugin_so` 宏 | `cc_binary(<name>.so)` + `--no-undefined`（Linux，sanitizer 构建除外）+ `-fno-exceptions/-fno-rtti/-fvisibility=hidden`，并提供同名 alias | `build/plugin.bzl`、根 `BUILD`；被 `src/plugins/cpu_proc/BUILD` 使用 |
| §3 导出符号判据 | `nm -D --defined-only` + 去重后只允许 `il_plugin_entry` | 见 §3 命令；用于手工/CI 校验 |
| §5 单测与集成 | 22 个 `cc_test`：abi 2、core 7、data 1、plugin 2、testkit 1、server 4（http/control/ws/integration）、cli 2（config/runtime）、cpu_proc 2、其余 1 | `//src/**/*_test` |
| §5 端到端 | `src/cli/e2e_cpu.py`（真实 serve → enable → WS → PATCH → disable）；短压测脚本 `loadgen.py` | `src/cli/e2e_cpu.py`、`src/cli/loadgen.py` |
| §6 CI 的 lint 与 deps 部分 | `lint` job（buildifier + `scripts/check_format.sh`）、`deps-policy` job、`frontend` job（pnpm install/build/test） | `.github/workflows/ci.yml` |
| §7 格式化 | `.clang-format`（Google 基线 + `IndentWidth: 4`、`ColumnLimit: 80`）+ `scripts/check_format.sh` | `.clang-format`、`scripts/check_format.sh` |
| §8 错误处理与日志 | ABI 边界 `il_status`；内部 `Status`；`IL_LOG_*` 宏（spdlog stderr + 可选文件） | `src/core/status.h`、`src/core/logging.h`、`src/cli/logging.cc` |
| §9 web 资源 | `//web:dist`（genrule，`no-sandbox`+`requires-network`）→ `gen_web_assets.py` → `//src/server:web_assets`（`manual`）；`web_assets_stub` 供 CI/默认二进制 | `web/BUILD`、`src/server/BUILD:36-60` |
| `.gitignore` 约定 | `/build/*` + `!/build/plugin.bzl`（宏需跟踪）；`illuminator.yaml` 忽略，示例文件跟踪 | `.gitignore` |

### 未实现 / 未覆盖

| 条目 | 归属 | 说明 |
|------|------|------|
| §4 `bpf_skeleton` 与 `--config=ebpf` 的实际构建 | 一期不做 | 无 `build/ebpf.bzl`、无 `cpu_ebpf`、无 `@llvm_toolchain`/`@bpftool` |
| §5 契约层（conformance K1–K17） | 未提供 | 无 `conformance_test` 目标 |
| §5 稳定性层（10 000 次卸载、15 分钟 soak） | 未做 | 现有 `plugin_test` 覆盖加载/卸载基本路径；长压测未做 |
| §7 `//tools:clang_tidy`、`scripts/check_abi_boundary.sh` | 未提供 | `tools/BUILD` 只有 `json_to_c_header` 与 `workspace_status.sh`；lint job 未调用 |
| §9 `//web:dist` 的 hermetic 构建 | 未实现 | 需要网络与 pnpm；CI 用 stub 目标规避 |
| release 装配的真实二进制 | 待补 | `release.yml` 在目标缺失时会产空包，见下表 |

### 与文档不一致的实现选择

| 项 | 文档 | 实现 | 收口方 |
|----|------|------|--------|
| `plugin_so` 产物命名 | 早期写 `name` 即 `.so` | 实际目标名为 `<name>.so`，另加 `<name>` alias | 文档已按实现记录（§3） |
| `build/` 的跟踪范围 | `.gitignore` 曾整体忽略 `build/` | 改为 `/build/*` + `!/build/plugin.bzl`，宏入仓库 | 已收敛；新增 `build/*.bzl` 需同步放行 |
| eBPF 验收标准 | §5 写 `cpu_ebpf:e2e_test`、root-gated job | 一期没有 `cpu_ebpf`，相关验收不适用 | 文档已标注「一期未实现」 |
| CI job 数量 | 早期文档写「四个 job」 | `ci.yml` 实际 5 个；`ebpf.yml`、`release.yml` 独立 | 已按实现改写 |
| `check_format.sh` 的严格性 | 无 `clang-format` 时 `exit 0` | 本地可能无声通过；CI 镜像装有 clang-format | 以 CI 为准 |
