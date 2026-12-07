# Illuminator

Illuminator 是一个 C++17 的 Linux 性能监控平台：稳定的调度内核 + 可热插拔的监控插件 + 自带 Web 前后端。

> **实现状态（2026-11-28）**：一期 demo 已可运行——`illuminator serve` 在 `127.0.0.1:8090` 同端口提供 REST 控制面、WS v2 数据面与前端静态资源；`cpu_proc` 插件按 `/features` 勾选启停。设计文档见 [docs/architecture/README.md](docs/architecture/README.md)，逐篇的已实现/未实现清单见各文档末尾的「实现状态」小节。

- **插件化**：每个监控能力是只依赖 `//src/abi` 的动态库，用 [`build/plugin.bzl`](build/plugin.bzl) 的 `plugin_so` 宏构建。
- **功能开关**：`/api/v1/features` 是用户入口，feature = 插件 + 默认配置 + 展示元数据；前端勾选即创建并启动实例，取消即停止并销毁。
- **热插拔**：实例级装载、卸载、启停、改配置在运行中完成；库级卸载按 `unload_policy` 决定是否真正 `dlclose`。
- **可控调度**：固定线程数与插件数量解耦，每实例单在途、轮转公平、协作式预算、错过 tick 合并。
- **自带前后端**：REST 控制面 + WebSocket 二进制数据面，前端按插件声明的 `ui_schema` 动态渲染面板。

## 当前状态

| 模块 | 目标 | 状态 |
| --- | --- | --- |
| `src/abi` | `//src/abi:il_plugin` | **已实现**：纯 C99 ABI，与 [02-plugin-abi.md](docs/architecture/02-plugin-abi.md) 逐字一致；C99 与 C++17 双标准语法检查测试 |
| `src/core` | `//src/core:core` | **已实现**：Reactor（epoll/timerfd/eventfd）、TimerService、Scheduler、ThreadPool、Backpressure、Watchdog、Lifecycle、Status、Logging |
| `src/core/platform` | `//src/core/platform/posix:posix`、`:null` | **已实现**：POSIX 实现 + 跨平台桩（返回 `kUnimplemented`） |
| `src/data` | `//src/data:data` | **已实现**：SeriesRegistry、BatchBuilder、Codec、Aggregator（含 monotonic→epoch 单锚点转换）、Retention、Downsampler |
| `src/plugin` | `//src/plugin:plugin`（+`catalog_iface`、`lifecycle_iface`） | **已实现**：Catalog、Loader（`probe`/`ensure_loaded`）、Lifecycle、HostServices、UnloadPolicy、Schema（含配置 JSON Schema 子集校验） |
| `src/testkit` | `//src/testkit:testkit` | **已实现**：FakeHost、ManualClock、ScriptedReactor、fixture `.so`；conformance 契约套件**未提供** |
| `src/server` | `//src/server:server` | **已实现**：Beast HTTP/1.1 + WS v2、REST 路由、operation 管理、查询、静态资源服务（`--web-root` 目录或 `web_assets` 嵌入） |
| `src/cli` | `//src/cli:illuminator` | **已实现**：`serve`/`check`/`ctl`/`version`；运行时接线（management/timing/L1）、目录扫描、scheduler runner；`--persist` 未实现（传了返回 2） |
| `src/plugins/cpu_proc` | `//src/plugins/cpu_proc:cpu_proc` | **已实现**：`/proc` 采样插件（总/每核 CPU、load、procs、上下文切换与中断速率、jiffies 等），无 root 可运行，`proc_root` 可注入 |
| `src/plugins/cpu_ebpf` | — | **未实现**（一期范围外） |
| `web/` | `//web:dist`、`//src/server:web_assets` | **已实现**：概览页 + 功能分区、feature 勾选启停、时序/热力/仪表/统计/表格面板，shadcn/ui + Radix + Tailwind v4。`//src/cli:illuminator` 默认链 `web_assets_stub`（不含前端资源），完整 UI 用 `//src/cli:illuminator_web` 或 `--web-root` |
| `build/plugin.bzl`（`plugin_so` 宏） | — | **已实现**；`.gitignore` 用 `/build/*` + `!/build/plugin.bzl` 保留该宏 |
| CI | `.github/workflows/` | **已实现**：构建测试、sanitizer、格式、依赖边界、前端、eBPF 条件构建 |

当前测试规模：`//src/...` 共 22 个 Bazel 测试目标；前端 11 个测试文件、约 50 个用例（vitest）。

## 构建与测试

只需 Bazel 7.6.1（仓库内 `.bazelversion` 固定）与 C++17 编译器；依赖由 bzlmod 从 BCR 拉取。

```bash
# 构建与单元测试
bazel build //src/...
bazel test //src/... --test_output=errors

# Sanitizer
bazel test //src/... --config=asan --test_output=errors
bazel test //src/... --config=tsan --test_output=errors
```

前端是独立的 pnpm 工程，需要 Node 22 与 pnpm 10：

```bash
pnpm -C web install --frozen-lockfile
pnpm -C web build        # 产出 web/dist
pnpm -C web test         # 11 个测试文件
```

前端带内置 mock 后端，没有真实服务端时可用：

```bash
VITE_MOCK=1 pnpm -C web dev
```

`//web:dist` 与消费它的 `//src/server:web_assets` 都带 `no-sandbox` + `requires-network` 标签，在沙箱内调用 `pnpm install`，**不是 hermetic 构建**；无网 CI 用 `//src/server:web_assets_stub`。

## 开发决策笔记

项目约定见 [AGENTS.md](AGENTS.md)。重要改动前先查 [`.agents/notes/`](.agents/notes/) 中的历史取舍，和相关代码一起维护现行决定。Codex 用 `$write-notes-like-deepseek`，Claude Code 用 `/write-notes-like-deepseek`。可以接着写「先查 WS v2 的现行笔记与源码，列出 RESYNC 必须维持的时序，再评估新方案。」

首次检出，或切换到更新了 Skill 版本的分支后，在仓库根目录同步 Git 子模块。

```bash
git submodule update --init -- .agents/vendor/write-notes-like-deepseek
```

从仓库根目录运行 `scripts/verify_notes.sh` 校验笔记。Node 24 可以直接运行项目内 TypeScript，Node 20 或 22 使用固定版本的 `tsx`。

升级 Skill 时运行 `git submodule update --remote -- .agents/vendor/write-notes-like-deepseek`。核对上游改动并跑过笔记校验后，将子模块的新提交指针纳入 PR。

## 运行

```bash
# 首次运行时复制配置，已有配置可直接复用
test -f illuminator.yaml || cp illuminator.yaml.example illuminator.yaml

# 构建内嵌前端的服务和 CPU 采集插件，并把插件放入默认扫描目录
bazel build //src/cli:illuminator_web //src/plugins/cpu_proc:cpu_proc
install -D -m 755 bazel-bin/src/plugins/cpu_proc/cpu_proc.so plugins/cpu_proc.so
./bazel-bin/src/cli/illuminator_web serve --config illuminator.yaml
```

```bash
# 单独构建前端并用 --web-root 加载
bazel build //src/cli:illuminator
pnpm -C web build
./bazel-bin/src/cli/illuminator serve --config illuminator.yaml --web-root web/dist

# 其它子命令
illuminator check --config illuminator.yaml          # 只校验配置，配置错返回 2
illuminator ctl GET /api/v1/features                 # 薄 REST 客户端
illuminator version
```

`//src/cli:illuminator` 是 hermetic 目标，链接 `//src/server:web_assets_stub`（空资源表），**不含内嵌前端资源**；REST/WS 始终可用。`serve` 未显式指定 `--web-root`、内嵌资源也为空时，会回退到**当前工作目录**的 `web/dist`（`local_web_root()`，存在可读 `index.html` 才生效）；**未找到本地 `web/dist` 时 `GET /` 返回 404**。要稳定看到完整前端，用 `illuminator_web`，或显式 `--web-root web/dist`；显式根与内嵌资源优先于本地回退。

常用参数：`--config`、`--listen`、`--plugin-dir`、`--web-root`、`--log-level`。`--persist` 在本次发布**未实现**，传入会打印提示并返回 2；运行期启用状态只在内存中，重启后按 YAML 恢复。

典型闭环：浏览器打开 `http://127.0.0.1:8090` → 概览页 → 勾选 CPU 功能 → WS 收到 v2 DICT/DATA → 曲线出现 → 改配置（PATCH，带 revision）→ 取消勾选后实例销毁。

页面反复显示「正在连接」或报「缺少 HELLO」时，检查浏览器的 `/api/v1/stream`。旧前端在 HTTP 升级成功后仍会错误地丢弃序号为 1 的首帧。重新构建并重启 `illuminator_web` 可更新内嵌前端。若页面显示「实时连接」且功能列表为空，检查 `/api/v1/features` 和配置的 `plugin_dirs`，确认其中有 `cpu_proc.so`。

## 编写插件

- **构建**：用 [`build/plugin.bzl`](build/plugin.bzl) 的 `plugin_so(name, srcs, deps = ["//src/abi:il_plugin"])`，自动加 `-fvisibility=hidden -fno-exceptions -fno-rtti` 与非 sanitizer 构建的 `--no-undefined`（ASan/TSan 下关闭，因为运行时符号由宿主可执行文件提供），产物为 `<name>.so`。
- **ABI 契约**：`il_plugin_entry()` 是唯一导出符号，描述符自带 `config_schema_json`/`metric_schema_json`/`ui_schema_json`；细节见 [02-plugin-abi.md](docs/architecture/02-plugin-abi.md)。
- **示例**：`src/plugins/cpu_proc/` 是完整的参考实现（C11 + `proc_stat.c` 解析 + fixture 单测）。
- **接入**：把 `.so` 放到 `plugin_dirs` 中的目录（默认 `./plugins`），重启后 Catalog 扫描发现；`/features` 会自动出现对应条目（一期 `feature.id == plugin_id`）。
- **尚未提供**：conformance 契约测试套件、完整 JSON Schema 2020-12 校验器（当前是覆盖 cpu_proc 所需关键字的子集校验）。

## 目录结构

```
src/abi              插件 ABI（纯 C99，零依赖）
src/core             Reactor、定时器、调度器、线程池、预算、背压、watchdog、生命周期
src/core/platform    POSIX 实现与跨平台桩
src/data             series 字典、batch、聚合、保留、降采样、编解码
src/plugin           Catalog、Loader、生命周期、宿主服务、卸载策略
src/control          功能状态、类型化命令、操作队列、幂等、读取接口
src/runtime          插件与调度装配、管理线程、L1 指标存储与查询
src/server           REST 适配、WS v2、订阅与前端资源嵌入
src/plugins/cpu_proc /proc 采样插件
src/cli              命令行（serve/check/ctl/version）与进程装配
src/testkit          FakeHost、ManualClock、ScriptedReactor、fixture 插件
web/src/features     按功能组织页面、配置与订阅
web/                 React 18 + Vite 6 + TypeScript + Tailwind v4 前端
build/plugin.bzl     plugin_so 宏（仓库内唯一跟踪的 build/ 文件）
docs/architecture    设计文档（运行时、ABI、数据模型、控制面、前端、工程、决策）
```

CLI 装配宿主运行时与服务端。两者使用 `src/control` 的命令和读取接口交互。服务端的 WS Hub 实现运行时定义的发布接口，实现细节由各自模块持有。CI 检查插件 ABI 依赖和控制面、运行时、传输层的依赖方向。

功能停用后保留已生效的配置和 revision。普通实例与功能实例可以并存。首选实例 ID 被占用时，启用 API 的 `X-Instance-Id` 返回为功能分配的 ID。详情见[控制面设计](docs/architecture/04-control-plane.md)。

## 前端技术栈

React 18 + Vite 6 + TypeScript + Tailwind v4；图表用 uPlot（时序/迷你趋势）与 ECharts（热力/仪表），状态用 zustand 与 `@tanstack/react-query`。UI 用 **shadcn/ui（new-york）风格组件 + Radix**，组件源码直接放进 `web/src/components/ui/`，不跑 shadcn CLI。

## 一期不做

- L3 持久化录制（`.ilr` / SQLite）——保留 `kind` 与 sink 接口位。
- 前端 ESM 视图插件热挂载——面板按 `panelRegistry` 扩展，未知类型回落为 JSON 面板；火焰图只注册面板类型与回落，等 profile 数据源。
- 进程隔离与崩溃隔离——同进程 ABI 解决 ABI 与所有权边界，不提供故障隔离。
- `cpu_ebpf` 插件、跨 run 历史查询、`--persist` 持久化、浏览器自动化 E2E（Playwright）。
- 插件间依赖解析、通用 DAG 编排、多 Reactor 分片、时间轮定时器。

设计文档见 [docs/architecture/README.md](docs/architecture/README.md)，逐篇的实现状态与未完成项记在各文档末尾的「实现状态」小节。

## 许可证

MIT，见 [LICENSE](LICENSE)。
