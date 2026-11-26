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

## 2. 包与目标

| 目录 | 主要目标 | 类型 |
|------|----------|------|
| `src/abi` | `:il_plugin`（`cc_library`，无依赖） | public |
| `src/core` | `:core`（reactor/timer/scheduler/pools/budget/backpressure/watchdog） | public |
| `src/core/platform/posix` | `:posix`（epoll/timerfd/eventfd/proc/dlopen 封装） | `//src/core:__subpackages__` |
| `src/core/platform/null` | `:null`（桩，返回 `kUnimplemented`） | `//src/core:__subpackages__` |
| `src/data` | `:data`（series/batch/aggregator/retention/downsampler/codec） | public |
| `src/plugin` | `:plugin`（catalog/loader/lifecycle/host_services） | `//src/server, //src/cli` |
| `src/server` | `:server`（http/routes/ws/op/query/web_assets） | `//src/cli` |
| `src/plugins/cpu_proc` | `:cpu_proc`（`plugin_so`） | public |
| `src/plugins/cpu_ebpf` | `:cpu_ebpf`（`plugin_so`，条件） / `:cpu_ebpf_unavailable` | public |
| `src/cli` | `:illuminator`（`cc_binary`） | public |
| `src/testkit` | `:testkit`（FakeHost/ManualClock/ScriptedReactor/conformance） | `//src/plugins:__subpackages__, //src/...:*_test` |
| `web` | `:dist`（genrule）、`:web_assets`（生成的 `cc_library`） | `//src/server` |

### 2.1 依赖边界（CI 强制）

| 目标 | 允许依赖 | 禁止 |
|------|----------|------|
| `//src/abi` | 仅 C/C++ 标准库头（`stddef.h`、`stdint.h`） | 任何项目内目标、任何 STL 容器 |
| `//src/core` | `//src/abi` | `//src/data`、`//src/plugin`、`//src/server` |
| `//src/data` | `//src/abi`、`//src/core` | `//src/server`、`//src/plugin` |
| `//src/plugin` | `//src/abi`、`//src/core`、`//src/data` | `//src/server` |
| `//src/server` | `//src/data`、`//src/plugin` 的**接口目标**（`catalog_iface`、`lifecycle_iface`） | `//src/plugin:plugin`（实现） |
| `//src/plugins/*` | **仅** `//src/abi` | 其余一切 |
| `//src/cli` | 全部 | — |

守护手段（两道）：

```bash
# 1. Bazel visibility（编译期）
#    //src/abi 设为 public；//src/plugin:plugin 只对 //src/cli 可见
# 2. 依赖白名单脚本（CI lint job）
bazel query 'kind("cc_.*", //src/plugins/...) ' --output=label |
  while read -r t; do
    bazel query "deps($t) except //src/abi:* except //src/plugins/..." \
      | grep -q . && { echo "DEP VIOLATION: $t"; exit 1; }
  done
```

脚本落在 `scripts/check_plugin_deps.sh`，只允许出现 `//src/abi` 与标准库；任何违规直接 fail。

### 2.2 关键 BUILD 片段

```python
# src/abi/BUILD
cc_library(
    name = "il_plugin",
    hdrs = ["il_plugin.h"],
    includes = [".."],        # 使插件可以 #include "src/abi/il_plugin.h"
    visibility = ["//visibility:public"],
)

# src/core/BUILD
cc_library(
    name = "core",
    srcs = glob(["*.cc"]),
    hdrs = glob(["*.h"]),
    # core 只用 spdlog 与 //src/abi；Boost.Asio 归 //src/server，不在此层出现。
    deps = ["//src/abi:il_plugin", "@spdlog"],
    visibility = ["//visibility:public"],
)

# src/cli/BUILD
cc_binary(
    name = "illuminator",
    srcs = ["main.cc"],
    deps = ["//src/server:server", "//src/plugin:plugin", "//src/data:data",
            "//src/core:core", "@yaml-cpp//:yaml-cpp"],
)
```

## 3. `plugin_so` 宏

```python
# build/plugin.bzl
def plugin_so(name, srcs, hdrs = [], deps = [], copts = [], **kwargs):
    """构建一个 illuminator 插件 .so。

    约束（见 docs/architecture/02-plugin-abi.md）：
      - 只允许依赖 //src/abi
      - 导出符号只有 il_plugin_entry
      - 不允许未定义符号
    """
    native.cc_binary(
        name = name,
        srcs = srcs,
        hdrs = hdrs,
        deps = deps,
        linkshared = True,
        linkstatic = True,
        copts = copts + [
            "-fvisibility=hidden",      # 默认隐藏；il_plugin_entry 用 default 属性显式导出
            "-fno-exceptions",          # ABI 边界不抛异常
            "-fno-rtti",
        ],
        linkopts = [
            "-Wl,--no-undefined",
            "-Wl,--exclude-libs,ALL",
            "-Wl,-z,defs",
        ],
        **kwargs
    )
```

使用：

```python
# src/plugins/cpu_proc/BUILD
load("//build:plugin.bzl", "plugin_so")

plugin_so(
    name = "cpu_proc",
    srcs = ["cpu_proc.cc"],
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

## 4. eBPF 条件构建

目标：**默认构建不依赖 bpftool / clang-17 / 内核头**，CI 普通 job 仍可完整构建与测试。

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
| **单测** | `//src/core/...`、`//src/data/...`、`//src/plugin/...` | reactor 语义（one-shot/rearm/错误分发）、timer 最小堆边界、调度公平性与单在途、背压滞回、batch 编解码、rate 回绕/重置、降采样、schema 校验 | 每次 build | 全绿；`--config=tsan` 无告警；行覆盖率 core+data ≥ 70% |
| **契约（conformance）** | `//src/plugins/<p>:conformance_test`（每个插件一个） | [02 §9](02-plugin-abi.md) 的 K1–K17 | 每个插件必过 | 17 项全绿，否则不允许合入 |
| **集成** | `//src/server:integration_test`、`//src/plugin:hotplug_test` | 全 daemon + FakeHost + 假插件：REST `load→create→start→metrics→stop→unload` 全流程、WS 帧解码、RESYNC、卸载屏障、关闭顺序 | 每次 build | 全绿；无 flaky（连续 20 次运行一致） |
| **端到端** | `//src/plugins/cpu_proc:e2e_test`、`//src/plugins/cpu_ebpf:e2e_test` | 真实 `cpu_proc` 读 `/proc`；`cpu_ebpf` 真 attach（`tags=["requires-root"]`） | 每次 build（proc）/ 夜间（eBPF） | proc：曲线在 5 s 内有 ≥ 3 个点；eBPF：有事件且 detach 干净 |
| **稳定性（夜间）** | `//src/plugin:unload_stress_test`、`//src/core:soak_test` | ASAN 下 10 000 次 `load→unload`；100 实例 × 10 min；watchdog 注入 | `schedule` 触发 | 无崩溃、无泄漏（RSS 增长 < 5%）、无 dropped 失控 |

验收标准（一期整体）：

1. `bazel test //src/... --test_output=errors` 全绿；
2. `bazel test //src/core/... //src/data/... --config=tsan` 全绿；
3. `bazel test //src/plugin/... --config=asan` 全绿，含 10 000 次卸载回归；
4. 每个插件 `conformance_test` 全绿；
5. 浏览器打开 `http://127.0.0.1:8090` 能看到 `cpu_proc` 的实时曲线，改配置后曲线参数变化在 2 s 内生效；
6. 非 root 下 `cpu_ebpf` 明确显示「权限不足」，不伪报成功。

## 6. CI 五个 job

工作流文件 `.github/workflows/ci.yml`，共 **5 个 job**：`build-test`、`sanitizers`、`lint`、`deps-policy`、`frontend`。eBPF 条件构建与发布各自是**独立工作流**（`ebpf.yml`、`release.yml`），不在 `ci.yml` 里。镜像用 `ubuntu:20.04` 容器（`lint` 用 `ubuntu:22.04` 以拿到 `clang-format`），digest 待固定。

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

> 现状：`//web:dist` **不在**这个 job 里（genrule 需要网络）。`--test_arg=--iterations=10000` 的 ASAN 卸载回归也没有对应目标，见下方「实现状态」。

### job 2：`sanitizers`

矩阵 `[asan, tsan]`，`fail-fast: false`；同一 job 内装 clang-17（APT LLVM 仓库），分别跑 `--config=asan` 与 `--config=tsan`。

```yaml
sanitizers:
  strategy: { fail-fast: false, matrix: { sanitizer: [asan, tsan] } }
  steps:
    - name: Install LLVM 17
    - run: bazel test //src/... --config=${{ matrix.sanitizer }}
```

### job 3：`lint`

```yaml
lint:
  container: ubuntu:22.04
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

脚本在 `//src/plugins/...` 为空时打印「跳过」并 `exit 0`；等 `src/plugins` 落地后自动开始拦截。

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
bazel build //src/... //web:dist
bazel test //src/... --test_output=errors

# 单测单个目标
bazel test //src/core:scheduler_fairness_test --test_output=all

# sanitizer
bazel test //src/core/... //src/data/... --config=tsan
bazel test //src/plugin/... --config=asan --test_arg=--iterations=1000

# eBPF
bazel build //src/plugins/cpu_ebpf --config=ebpf
sudo -E bazel test //src/plugins/cpu_ebpf/... --config=ebpf --test_tag_filters=requires-root

# 前端
cd web && pnpm install --frozen-lockfile && pnpm dev

# 运行
bazel build //src/cli:illuminator
./bazel-bin/src/cli/illuminator serve --config=illuminator.yaml
```

> 按项目约定，`bazel build` / `bazel test` 由开发者按需手动执行；本文只描述 CI 会跑什么。

## 10. 未覆盖与待验证

- **V1（待验证）**：Beast 编译成本与二进制体积。
- **V2（待验证）**：`//web:dist` 的 genrule 在 CI 容器内的可重复性（网络、pnpm store 缓存、`no-sandbox`）。
- **V10（待验证）**：`--config=ebpf` 下 `bpftool` 与 `clang-17` 通过 Bazel 外部仓库提供（而非系统安装）的可行性；当前环境 `bpftool` 是系统包，可能需要 `third_party` 封装。
- 未覆盖：发布流水线与制品签名、容器镜像构建。
- 未覆盖：性能基准的持续跟踪（只在 M5 做一次性压测）。

## 实现状态（2026-11-26）

> 口径：仓库当前有 24 个 `cc_*` 目标（`//src/{abi,core,data,plugin,testkit}` 与 `//web:dist`），13 个 `cc_test` 目标、49 个测试用例。**不存在的目录**：`src/server`、`src/cli`、`src/plugins`、`build/`；**不存在的目标**：`//src/server:*`、`//web:web_assets`、`//tools:clang_tidy`、任何 `plugin_so`。

### 已实现

| 文档章节 | 实现 | 位置 / 目标 |
|----------|------|-------------|
| §1 工具链 | `.bazelversion` 固定 7.6.1；bzlmod 依赖：`rules_cc`、`platforms`、`nlohmann_json` 3.12、`yaml-cpp` 0.9、`spdlog` 1.17、`googletest` 1.15.2、`boost.asio`/`boost.beast` 1.90.0.bcr.1 | `MODULE.bazel`、`.bazelversion` |
| §1 C++17 与警告 | `-std=c++17`、`-Wall -Wextra`、`-fno-omit-frame-pointer`、`--strip=never`、`--stamp` + `workspace_status_command` | `.bazelrc`、`tools/workspace_status.sh` |
| §1 sanitizer 配置 | `--config=asan`、`--config=tsan`、`--config=opt`、`--config=dbg`、`--config=ci`、`--config=ebpf` | `.bazelrc` |
| §2 目标划分 | `//src/abi:il_plugin`、`//src/core:core`、`//src/core/platform/posix:posix`、`//src/core/platform/null:null`、`//src/data:data`、`//src/plugin:{catalog_iface,lifecycle_iface,plugin}`、`//src/testkit:testkit` + 3 个 fixture `.so` | 各 `BUILD` |
| §2 abi 依赖边界 | `//src/abi:il_plugin` 无 `deps`，`hdrs` 只有 `il_plugin.h` | `src/abi/BUILD` |
| §2.1 core / data 边界 | `//src/core` 只依赖 `//src/abi` + `@spdlog`；`//src/data` 依赖 `//src/abi` + `//src/core` | `src/core/BUILD`、`src/data/BUILD` |
| §2.1 依赖白名单脚本 | `scripts/check_plugin_deps.sh`（`bazel query` + `except //src/abi/...`） | `scripts/check_plugin_deps.sh` |
| §5 单测层 | 13 个 `cc_test`、49 个用例：core 7 个目标、plugin 2 个、data 1 个、abi 2 个（语法编译）、testkit 1 个 | `//src/**/*_test` |
| §7 格式化 | `.clang-format`（Google 基线 + `IndentWidth: 4`、`ColumnLimit: 80`）+ `scripts/check_format.sh`（缺 `clang-format` 时跳过） | `.clang-format`、`scripts/check_format.sh` |
| §7 静态检查配置 | `.clang-tidy` 规则集已落地（`bugprone-*`、`performance-*` 等），但**没有驱动目标** | `.clang-tidy` |
| §8 错误处理 | ABI 边界 `il_status`；内部 `core::Status`/`StatusCode`；唯一映射点 `to_abi`/`from_abi` | `src/core/status.h`、`src/data/status_map.h` |
| §8.2 日志宏 | `IL_LOG_*` 宏，默认 spdlog stderr | `src/core/logging.h:14-24` |
| §6 CI 的 lint 与 deps 部分 | `lint` job（buildifier + `scripts/check_format.sh`）、`deps-policy` job、`frontend` job（pnpm install/build/test） | `.github/workflows/ci.yml:116-218` |
| §4 eBPF 冒烟脚本 | 特权冒烟脚本（托管 CI 不跑） | `scripts/ebpf_smoke.sh` |

### 未实现

| 条目 | 归属 | 阻塞原因 |
|------|------|----------|
| §3 `plugin_so` 宏 | 待 M4 | `build/` 目录不存在；`src/plugins` 也不存在，无消费者 |
| §2 `//src/server`、`//src/cli:illuminator` | 待 M5 | 目录不存在 |
| §2 `//web:web_assets` | 待 M5 | `web/BUILD` 只有 `:dist` genrule（产出 `web_dist.tar`），没有把 tar 转成 `cc_library` 的目标 |
| §4 `bpf_skeleton` genrule 与 `--config=ebpf` 的实际构建 | 待 M4 | `build/ebpf.bzl` 不存在；`MODULE.bazel` 没有 `@llvm_toolchain`、`@bpftool` 外部仓库 |
| §5 契约层（conformance K1–K17） | 待 M4 | 无 `conformance_test` 目标 |
| §5 集成层（`//src/server:integration_test`、`//src/plugin:hotplug_test`） | 待 M5 | 无 server；`hotplug_test` 目标名不存在（`plugin_test` 覆盖了部分语义） |
| §5 端到端层（真实 `cpu_proc`/`cpu_ebpf`） | 待 M5 | 无插件 |
| §5 稳定性层（10 000 次卸载、100 实例 × 10 min soak） | 待 M4/M5 | 无对应目标；现有最长回归是 1 000 次 `kStrict` 卸载循环 |
| §7 `//tools:clang_tidy` | 待 M4 | `tools/BUILD` 只有 `exports_files(["workspace_status.sh"])` |
| §7 `scripts/check_abi_boundary.sh` | 待 M4 | 脚本不存在；`lint` job 也未调用 |
| §9 常用命令中的 `//src/plugins/...`、`//src/cli:illuminator` | 待 M5 | 目标不存在，照抄会失败 |
| **V1、V2、V10** | 未实测 | 见 §10 |

### 与文档不一致的实现选择

| 项 | 文档 | 实现 | 收口方 |
|----|------|------|--------|
| CI job 数量 | §6「四个 job」 | `ci.yml` 实际 **5 个**：`build-test`、`sanitizers`、`lint`、`deps-policy`、`frontend`；此外 `ebpf.yml`、`release.yml` 是独立工作流 | 已按实现改写本节标题与描述 |
| `build-test` 的构建面 | §6 job 1 `bazel build //src/... //web:dist` | 实际只有 `bazel build //src/...`；`//web:dist` 未进该 job | 待 M5 补；`//web:dist` 需网络 |
| ASAN 迭代次数 | §6 job 1 `--iterations=10000` | 没有对应测试目标，参数无处可用 | 待 M4 |
| eBPF 触发方式 | §6 job 4 用 `schedule` + PR label `ebpf` | `ebpf.yml` 用 `push`/`pull_request`/`workflow_dispatch`，不带 label 条件 | 已按实现改写；是否需要 label 门控待确认 |
| `check_plugin_deps.sh` 的拦截力 | §2.1 声称 CI 强制 | 脚本在 `//src/plugins/...` 为空时打印「跳过」并 `exit 0`，当前实际不拦截任何东西 | 待 M4 与 `src/plugins` 一起生效 |
| `check_format.sh` 的严格性 | §6 job 2 `clang-format --dry-run --Werror` | 脚本在找不到 `clang-format` 时 `exit 0`（本机即如此），格式检查可能无声通过 | CI 镜像装了 `clang-format`，所以 CI 内有效；本地不保证 |
| 发布流程 | §10「未覆盖：发布流水线」 | `.github/workflows/release.yml` 已存在，但二进制目标不存在时会打警告并继续，「装配产物」仍会产出只含 yaml/docs 的空包 | 待 M5；本次未改 workflow |
| clang-tidy 的执行方式 | §7 由 `//tools:clang_tidy` 通过 aquery 生成 `compile_commands` | 无该目标；`.clang-tidy` 目前只在本地手工运行 | 待 M4 |
