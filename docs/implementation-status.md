# 实施状态

[返回总览](../README.md)。设计文档见
[核心架构重设计](core-architecture-redesign.md)。本文记录当前代码实际完成的内容、
与设计的差异和后续项，避免把计划当成已实现能力。

## 1. 里程碑

| 里程碑 | 内容 | 状态 |
| --- | --- | --- |
| M0 | C++17 基线、`StatusCode` 扩展、测试设施 | 已完成 |
| M1 | ThreadPool 硬容量、AsyncChannel 字节预算/通知、EventLoop | 已完成（Linux） |
| M2 | Plugin 生命周期、PluginPool 串行调度、Pipeline v4 | 已完成（shared 路径；dedicated/融合未实现） |
| M3 | RuntimeConfig/YAML、PluginManager、CLI `run --config` | 已完成 |
| M4 | 5 个 `/proc` 指标插件 | 已完成 |
| M5 | eBPF on-CPU、符号化、折叠栈 Sink | 已完成（默认构建为不可用后端） |
| M6 | CI 扩展、脚本、文档 | 已完成 |

## 2. 已实现

### 核心运行时

- `Pipeline` 不再创建 `ProcessThread`；每条连接一个 `AsyncChannel`；
- 三个共享池：CollectPool（Source）、ProcessPool（Processor/Aggregator）、
  SinkPool（Sink），每个池一条 FIFO ready 队列；
- 同一插件实例最多一个在途 turn，逻辑串行；turn 预算 8 batches /
  256 KiB / 250 μs，超出后重新入队；
- 下游优先启动、上游优先停止；停止前等待在途、Flush，再关闭 Sink；
- `ThreadPool` 支持硬容量、`SubmitResult`、一次性 FIFO waiter、关闭/排空；
- `AsyncChannel` 支持条目与字节预算、控制消息、`WaitDequeue` 与数据通知；
- `EventLoop`：Linux `epoll + eventfd + timerfd`，其他平台返回
  `kUnimplemented`；`TimerWheel` 保留为兼容外观；
- `InfrastructureManager` 管理事件线程、三个池与定时器，支持实例化。

### 配置与生命周期

- `api_version: 1`，`plugins:` + `pipelines:` 配置；
- 严格校验未知根键/插件键、必填项、引用存在性与实例唯一使用；
- `PluginManager::ApplyConfig/Start/Stop/Pause/Resume/Reconfigure/
  RemoveInstance/GetSnapshot`；
- 配置版本冲突返回 `kConflict`；`Reconfigure` 在插件暂停、在途排空后执行；
- 运行中允许删除 Sink，其他角色要求先 Stop；
- CLI：`demo`、`run --source`、`run --config`、`profile`、`plugins`、
  `storage`、`version`。

### 插件

| 插件 | 角色 | 状态 |
| --- | --- | --- |
| `system_cpu` | Source | 已实现 |
| `system_memory` | Source | 已实现 |
| `system_disk` | Source | 已实现 |
| `system_network` | Source | 已实现 |
| `process_cpu` | Source | 已实现 |
| `on_cpu_profile` | Source | 已实现（eBPF 后端需 `--config=ebpf`） |
| `recording` | Sink | 已实现 |
| `stack_symbolizer` | Processor | 已实现 |
| `folded_stack` | Sink | 已实现 |

配置键与输出字段见 [插件参考](plugin-reference.md)。

### 测试与 CI

- 28 个测试目标，覆盖核心原语、Pipeline 生命周期、配置、5 个指标
  插件、eBPF 非特权路径、符号化和折叠输出；
- CI：`backend-build`、`backend-test`、`cli-smoke`、`ebpf-build`、
  `sanitizer-asan`、`sanitizer-tsan`、`ci-gate`、手动 Docker 构建；
- `scripts/ebpf_smoke.sh` 提供特权环境冒烟；
- `make fmt-check` / `make lint` 与 `.clang-format` / `.clang-tidy` 已提供，
  但未设为托管 CI 的阻断项（现有代码尚未整体格式化）。

## 3. 与设计的差异

| 设计 | 当前实现 | 原因 |
| --- | --- | --- |
| `run_mode: dedicated` | 配置可解析，但 `ApplyConfig` 返回 `kUnimplemented` | 首期只交付 shared 池；dedicated 需要独立执行器与预算核算 |
| `run_mode: process` | 明确拒绝 | 本期不做进程隔离 |
| 短 Processor 融合 | 未实现 | 调度正确性优先；融合需要等价的控制请求拆分测试 |
| eBPF 流式 ring buffer | 未实现 | 主路径采用聚合 map + 用户态差分 |
| 全量 schema 注册 | 仅轻量元数据 | 避免在首期引入 schema 校验器 |
| HTTP/SSE/WebSocket、JSON Patch | 不在本期 | 仅进程内生命周期 |
| cgroup 内存采集 | 不支持 | `system_memory` 只读 `/proc/meminfo` |
| 全平台 EventLoop | 仅 Linux | QNX/Windows/macOS 保留接口 |
| 托管 CI 真实 eBPF attach | 不做 | 避免特权 runner；改用本地脚本 |

## 4. 已知限制

- `on_cpu_profile` 的用户栈质量依赖 frame pointer、ELF 可读性和二进制是否
  stripped；完全 stripped 时只能保留地址；
- 聚合 map 满或 LRU 淘汰会造成少量计数重置；
- Map 快照间隔内进程退出，最后一个窗口可能不完整；
- 共享池的 turn 预算固定为默认值，尚未暴露 YAML 配置；
- `PluginManager` 的 `Reconfigure` 是同步管理操作，调用方不要在高频路径使用；
- `bazel run` 的工作目录是 Bazel execroot，配置中的相对输出路径会落在
  execroot 下；需要稳定位置时使用绝对路径或显式 `--output-dir`。

## 5. 后续项

1. `dedicated` 执行器与 shared/dedicated 在线切换（需重启 Pipeline）；
2. 短 Processor 融合与等价性测试；
3. Processor/Aggregator 独立调度测试与多输入公平性专项；
4. EventLoop 的 QNX/Windows/macOS 后端；
5. 流式 eBPF 事件与 ring buffer 消费；
6. HTTP 控制面、配置推送与前端实时展示；
7. ResourceLimiter 准入与更细的内存预算；
8. 目标设备（含 QNX）上的性能/延迟验收。
