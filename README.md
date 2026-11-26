# Illuminator

Illuminator 是一个 C++17 的 Linux 性能监控平台：稳定的调度内核 + 可热插拔的监控插件 + 自带 Web 前后端。

> **实现状态**：核心运行时（ABI / core / data / plugin / testkit）与前端骨架已实现；服务端、命令行、两个 CPU 监控插件**尚未实现**，见下方[当前状态](#当前状态)表。设计文档见 [docs/architecture/README.md](docs/architecture/README.md)。

- **插件化**：每个监控能力是只依赖 `//src/abi` 的动态库，新增监控项只需新增一个目录和一个 Bazel 目标（`plugin_so` 宏尚未提供，见状态表）。
- **热插拔**：实例级装载、卸载、启停、改配置在运行中完成；库级卸载按 `unload_policy` 决定是否真正 `dlclose`。
- **可控调度**：固定线程数与插件数量解耦，每实例单在途、轮转公平、协作式预算、错过 tick 合并。
- **自带前后端**：REST 控制面 + WebSocket 二进制数据面，前端按插件声明的 `ui_schema` 动态渲染面板。

## 当前状态

| 模块 | 目标 | 状态 |
| --- | --- | --- |
| `src/abi` | `//src/abi:il_plugin` | **已实现**：纯 C99 ABI，与 [02-plugin-abi.md](docs/architecture/02-plugin-abi.md) 逐字一致；C99 与 C++17 双标准语法检查测试 |
| `src/core` | `//src/core:core` | **已实现**：Reactor（epoll/timerfd/eventfd）、TimerService、Scheduler、ThreadPool、Backpressure、Watchdog、Lifecycle、Status、Logging |
| `src/core/platform` | `//src/core/platform/posix:posix`、`:null` | **已实现**：POSIX 实现 + 跨平台桩（返回 `kUnimplemented`） |
| `src/data` | `//src/data:data` | **已实现（未接入服务端）**：SeriesRegistry、BatchBuilder、Codec、Aggregator、Retention、Downsampler |
| `src/plugin` | `//src/plugin:plugin`（+`catalog_iface`、`lifecycle_iface`） | **已实现（未接入服务端）**：Catalog、Loader、Lifecycle、HostServices、UnloadPolicy、Schema |
| `src/testkit` | `//src/testkit:testkit` | **已实现**：FakeHost、ManualClock、ScriptedReactor、三个 fixture `.so`。conformance 契约套件**未提供** |
| `web/` | `//web:dist` | **已实现骨架**：布局、REST 客户端、WS 二进制解码、面板注册表、配置表单、mock 后端 |
| `src/server` | — | **未实现**：REST 与 WebSocket 服务端 |
| `src/plugins/cpu_proc` | — | **未实现** |
| `src/plugins/cpu_ebpf` | — | **未实现** |
| `src/cli` | — | **未实现**：无 `serve` / `ctl` 子命令，无 `illuminator` 二进制 |
| `build/plugin.bzl`（`plugin_so` 宏） | — | **未提供** |
| CI | `.github/workflows/` | **已实现**：构建测试、sanitizer、格式、依赖边界、前端、eBPF 条件构建 |

当前测试规模：12 个 Bazel 测试目标、31 个用例，全部通过。

## 构建与测试

只需 Bazel 7.6.1（仓库内 `.bazelversion` 固定）与 C++17 编译器；依赖由 bzlmod 从 BCR 拉取。

```bash
# 构建与单元测试（当前可用）
bazel build //src/...
bazel test //src/... --test_output=errors

# Sanitizer（当前可用）
bazel test //src/... --config=asan --test_output=errors
bazel test //src/... --config=tsan --test_output=errors
```

前端是独立的 pnpm 工程，需要 Node 22 与 pnpm 10：

```bash
pnpm -C web install --frozen-lockfile
pnpm -C web build        # 产出 web/dist
pnpm -C web test         # 6 个测试文件、18 个用例
```

前端带了内置 mock 后端，**需要显式开启**，没有后端也能跑通全部交互：

```bash
VITE_MOCK=1 pnpm -C web dev
```

`//web:dist` 目标存在，会把 `web/dist` 打成 tar；但消费它的 `//src/server` 尚未实现，嵌入链路为空。该目标在沙箱内调用 `pnpm install`，需要网络与 pnpm 在 PATH 中。

## 运行

**尚未提供可执行程序。** `//src/cli:illuminator` 不存在，因此以下命令当前都无法执行，仅作为后续接口约定记录：

```text
bazel run //src/cli:illuminator -- serve --config illuminator.yaml   # 待实现
illuminator ctl ...                                                   # 待实现
```

设计约定：默认监听 `127.0.0.1:8090`，配置文件为 `illuminator.yaml`（示例见 [illuminator.yaml.example](illuminator.yaml.example)）。

## 编写插件

ABI 契约已就绪（`//src/abi` + [02-plugin-abi.md](docs/architecture/02-plugin-abi.md)），但配套工具尚未提供：

- **已具备**：C99 ABI 头文件、`il_plugin_entry()` 描述符约定、版本协商规则、`//src/testkit` 的 FakeHost 与 fixture `.so` 示例（`src/testkit/fixture_plugin.c` 可直接作为最小插件参考）。
- **尚未提供**：`plugin_so()` 构建宏（`build/` 目录不存在）、conformance 契约测试套件、插件目录扫描（inotify）。

在宏落地前，可直接用 `cc_binary(name=..., linkshared=True, deps=["//src/abi:il_plugin"])` 配合 `-fvisibility=hidden` 构建插件，参考资料中 `src/testkit` 的 fixture 目标。约定见 [02-plugin-abi.md](docs/architecture/02-plugin-abi.md) 与 [06-engineering.md §3](docs/architecture/06-engineering.md)。

## 目录结构

```
src/abi              插件 ABI（纯 C99，零依赖）
src/core             Reactor、定时器、调度器、线程池、预算、背压、watchdog、生命周期
src/core/platform    POSIX 实现与跨平台桩
src/data             series 字典、batch、聚合、保留、降采样、编解码
src/plugin           Catalog、Loader、生命周期、宿主服务、卸载策略
src/server           （未实现）REST、WebSocket、查询、operation 管理、前端资源
src/plugins/*        （未实现）具体监控插件
src/cli              （未实现）守护进程与命令行
src/testkit          FakeHost、ManualClock、ScriptedReactor、fixture 插件
web/                 React 18 + Vite 6 + TypeScript + Tailwind v4 前端
docs/architecture    设计文档（运行时、ABI、数据模型、控制面、前端、工程、决策）
```

依赖严格单向：`abi ← core ← data ← plugin ← server ← cli`；插件只依赖 `abi`（由 `scripts/check_plugin_deps.sh` 在 CI 中强制）。

## 前端技术栈

React 18 + Vite 6 + TypeScript + Tailwind v4，图表用 uPlot（时序）与 ECharts（热力/聚合），状态用 zustand 与 `@tanstack/react-query`，表单用 react-hook-form + zod。

UI 基元位于 `web/src/components/ui/primitives.tsx`，是**手写组件**，并未使用 shadcn/ui 或 Radix。

## 一期不做

- L3 持久化录制（`.ilr` / SQLite）——保留 `kind` 与 sink 接口位。
- 前端 ESM 视图插件热挂载——面板按 `panelRegistry` 扩展，未知类型回落为 JSON 面板。
- 火焰图 / 栈采样可视化——ABI 与数据模型已留 `IL_CAP_PROFILE` 与 profile 编码。
- 进程隔离与崩溃隔离——同进程 ABI 解决 ABI 与所有权边界，不提供故障隔离。
- 插件间依赖解析、通用 DAG 编排、多 Reactor 分片、时间轮定时器。

设计文档见 [docs/architecture/README.md](docs/architecture/README.md)，逐篇的实现状态与未完成项记在各文档末尾的「实现状态」小节。

## 许可证

MIT，见 [LICENSE](LICENSE)。
