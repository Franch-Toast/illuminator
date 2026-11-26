# Illuminator

Illuminator 是一个 C++17 的 Linux 性能监控平台：稳定的调度内核 + 可热插拔的监控插件 + 自带 Web 前后端。

- **插件化**：每个监控能力是一个只依赖 `//src/abi` 的动态库，新增监控项只需新增一个目录和一个 Bazel 目标。
- **热插拔**：装载、卸载、启停、改配置都在运行中完成，无需重启进程；库级卸载按 `unload_policy` 决定是否真正 `dlclose`。
- **可控调度**：固定线程数与插件数量解耦，每实例单在途、轮转公平、协作式预算、错过 tick 合并，慢插件不形成无界积压。
- **自带前后端**：REST 控制面 + WebSocket 二进制数据面，前端按插件声明的 `ui_schema` 动态渲染面板。

设计细节见 [docs/architecture/README.md](docs/architecture/README.md)。

## 当前状态

| 模块 | 状态 |
| --- | --- |
| `src/abi` 插件 ABI（C99） | 已完成 |
| `src/core` Reactor / 定时器 / 调度器 / 线程池 / 背压 / watchdog | 已完成 |
| `src/testkit` FakeHost / ManualClock / ScriptedReactor | 已完成 |
| `web/` 前端骨架（布局、WS 解码、配置表单、mock 模式） | 已完成 |
| `src/data` series / batch / 聚合 / 降采样 | 未开始 |
| `src/plugin` Catalog / Loader / 生命周期 | 未开始 |
| `src/server` REST + WebSocket | 未开始 |
| `src/plugins/cpu_proc`、`cpu_ebpf` | 未开始 |
| `src/cli` 守护进程与命令行 | 未开始 |
| CI（构建、测试、sanitizer、格式、依赖边界、eBPF 条件构建） | 已完成 |

## 构建与测试

仅需 Bazel（7.6.1，仓库内 `.bazelversion` 固定）与 C++17 编译器。依赖由 bzlmod 从 BCR 拉取。

```bash
# 构建与单元测试
bazel build //src/...
bazel test //src/... --test_output=errors

# Sanitizer
bazel test //src/... --config=asan --test_output=errors
bazel test //src/... --config=tsan --test_output=errors

# eBPF 插件（需要 clang 与 bpftool，默认构建不需要）
bazel build //src/plugins/cpu_ebpf/... --config=ebpf
```

前端是独立的 pnpm 工程，产物由 Bazel 打包供后端嵌入：

```bash
pnpm -C web install --frozen-lockfile
pnpm -C web build        # 产出 web/dist
pnpm -C web test
bazel build //web:dist   # 打包为 tar，供 //src/server 嵌入
```

前端在没有后端时可直接开发（内置 mock，含 REST 与 WS 二进制流）：

```bash
pnpm -C web dev          # VITE_MOCK 默认开启
```

## 运行

```bash
bazel run //src/cli:illuminator -- serve --config illuminator.yaml
```

默认监听 `127.0.0.1:8090`。可用 `illuminator ctl` 子命令做命令行管理。配置示例见 [illuminator.yaml.example](illuminator.yaml.example)。

## 编写插件

1. 只依赖 `//src/abi`，实现 `il_plugin_entry()` 返回的 `il_plugin_v1` 表。
2. 用 `plugin_so()` 宏构建动态库，导出符号只有 `il_plugin_entry`。
3. 通过 `//src/testkit` 的 conformance 套件；CI 会校验依赖边界（插件依赖其他项目目标即失败）。

```python
# src/plugins/my_monitor/BUILD
plugin_so(
    name = "my_monitor",
    srcs = ["my_monitor.cc"],
    deps = ["//src/abi:il_plugin"],
)
```

ABI 约定、生命周期语义与热插拔安全边界见 [02-plugin-abi.md](docs/architecture/02-plugin-abi.md)。

## 目录结构

```
src/abi              插件 ABI（纯 C99，零依赖）
src/core             Reactor、定时器、调度器、线程池、预算、背压、watchdog
src/core/platform    POSIX 实现与跨平台桩
src/data             series 字典、batch、聚合、保留、降采样、编解码
src/plugin           Catalog、Loader、生命周期、宿主服务
src/server           REST、WebSocket、查询、operation 管理、前端资源
src/plugins/*        具体监控插件（只依赖 src/abi）
src/cli              守护进程与命令行
src/testkit          FakeHost、ManualClock、ScriptedReactor、conformance
web/                 React + Vite + Tailwind + shadcn/ui 前端
docs/architecture    设计文档（运行时、ABI、数据模型、控制面、前端、工程、决策）
```

依赖严格单向：`abi ← core ← data ← plugin ← server ← cli`；插件只依赖 `abi`。

## 一期不做

- L3 持久化录制（`.ilr` / SQLite）——保留 `kind` 与 sink 接口位。
- 前端 ESM 视图插件热挂载——面板按 `panelRegistry` 扩展，未知类型回落为 JSON 面板。
- 火焰图 / 栈采样可视化——ABI 与数据模型已留 `IL_CAP_PROFILE` 与 profile 编码。
- 进程隔离与崩溃隔离——同进程 ABI 解决 ABI 与所有权边界，不提供故障隔离。
- 插件间依赖解析、通用 DAG 编排、多 Reactor 分片、时间轮定时器。

## 许可证

MIT，见 [LICENSE](LICENSE)。
