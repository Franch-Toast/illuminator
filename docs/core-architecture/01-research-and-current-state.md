# 01 现状审阅与开源架构研究

[返回总览](../core-architecture-redesign.md)。研究日期：2026-11-09。以下区分本地源码事实、开源机制与本项目设计推导。

> 实施状态：本篇记录的现状已在 M0–M6 中改造完成；当前代码状态见
> [实施状态](../implementation-status.md)。下表保留为设计依据与迁移前基线。

## 1. 当前核心的实际状态

改造前 README 定义的是独立 C++20 核心、最小 CLI、插件和录制/SQLite 模块；服务端与前端已移除。改造后核心已统一为 C++17，并新增共享池调度、配置驱动和 6 个采集插件。不能把历史记忆中的 FeatureManager、WebSocketManager 或 CPU 探针实现当成本次仍存在的模块。

旧方案位于相邻 Scriptorium 仓库，其中 [核心审阅](../../../Scriptorium/docs/document/撰修司/illuminator性能监控平台/设计方案/10-core-audit-and-evolution.md) 已列出多项生命周期问题。本次重新核对当前源码；按本轮用户要求，新提案直接保存在本仓库 `docs`。

| 本地位置 | 核对到的行为 | 对新架构的要求 |
| --- | --- | --- |
| [`pipeline.h`](../../src/core/engine/pipeline.h) 的 `Start`、`ProcessLoop`、`process_thread_` | 每 Pipeline 建立一个线程；空闲仍每 100ms 等待/检查；有状态处理串行 | 保留串行语义，去掉线程所有权；空闲不轮询 |
| 同文件 `SubmitToSinks` | 每个 batch × Sink 提交任务到共享池；同一 Sink 可能并发、乱序 | 每实例串行，或显式声明并行及输出排序协议 |
| 同文件 `RemoveSinkRuntime` | 只移除列表项后立即 Flush / Stop；已提交 Write 仍可能执行 | 停止接收 → 等待排队及在途任务 → Flush → Stop |
| 同文件 `Reconfigure`、`RunProcessors` | 调用线程可直接进入插件；Reconfigure 沿链广播同一个配置，发生错误时无整体回滚 | 统一控制入口与版本化计划；控制和数据访问需串行化 |
| [`source_plugin.h`](../../src/plugin/api/source_plugin.h) | 定时 `Collect` 为共同入口；Source 默认 `Reconfigure` 返回成功；暂停仅是虚方法 | 触发方式与业务接口解耦；不支持更新必须显式声明 |
| [`ebpf_source_base.h`](../../src/plugin/api/ebpf_source_base.h) 的 `Collect` | 定时 consume ring buffer 再读 maps；event_batch 非空时直接返回它 | 就绪事件与定时 map 快照同时可用，不丢掉其中一种输出 |
| [`thread_pool.h`](../../src/core/threading/thread_pool.h) | 内部任务队列无硬容量；Submit 无停止状态拒绝；外部 PendingTasks 检查不是原子准入 | 提供有界队列、原子容量预留、明确拒绝与关闭协议 |
| [`main.cc`](../../src/cli/main.cc) | CLI 用 busy 标记避免 Source Collect 重叠；停机依靠入口先停 timer 再排空采集 | 把这些正确性条件变成运行时保证，不交给每个宿主重复实现 |
| [`timer_wheel.h`](../../src/core/engine/timer_wheel.h) | 实现是最小堆 + timerfd/epoll/eventfd，含 Linux 头；名称不代表实际采用时间轮 | 首期可继续用最小堆；通过 EventLoop 封装 OS 事件后端 |
| [`infrastructure_manager.h`](../../src/core/engine/infrastructure_manager.h) | 全局单例管理 timer/CollectPool/SinkPool | 保留 InfrastructureManager，支持实例化注入，方便独立测试和嵌入 |
| [`plugin_api.h`](../../src/plugin/api/plugin_api.h)、[`plugin_manager.h`](../../src/plugin/infra/plugin_manager.h) | 已有 Plugin 基类与四角色；动态工厂返回 C++ 对象，宿主转型；没有完整 C ABI | 改进现有抽象即可，不必再发明平行业务基类 |
| [`so_loader.h`](../../src/plugin/infra/so_loader.h) | Loader 析构 dlclose，工厂捕获 descriptor；模块与实例寿命尚未绑定 | SoLoader 的动态库共享句柄覆盖工厂、实例、批次及回调 |
| [`data_batch.h`](../../src/core/common/data_batch.h) | Arena + Record/StackSample，Type 有 trace/log；Type 不等于已有完整 trace/log payload | 沿用批处理与 Arena，增加真实 schema/版本，而不是只加枚举 |
| [`src/core/BUILD`](../../src/core/BUILD)、[`.bazelrc`](../../.bazelrc) | engine 直接链接 libbpf；默认编译参数与工具路径偏 Linux/GCC/Clang | core 与 BPF 依赖解耦，按平台拆 target / toolchain |

上述部分行为在 CLI 的串行使用约定下可工作，但不能直接作为任意前端并发控制、热插拔与四平台运行的生产契约。

## 2. 研究方法与版本

本次直接读取下表**固定发行标签的上游源码**，而不是仅根据产品简介推断架构。这些标签用于复核机制，不表示它们是研究当天最新版本，也不建议直接作为生产依赖版本。

| 项目 | 核对版本 | 关注问题 |
| --- | --- | --- |
| Fluent Bit | `v4.0.0` | C/C++ 风格 agent 如何统一 timer/FD 采集、控制事件循环开销 |
| Vector | `v0.45.0` | 大量数据组件如何 task 化、缓冲、按差异重载 |
| OpenTelemetry Collector | `v0.123.0` | 公共组件生命周期、数据图、上下游顺序、数据可变性 |
| Grafana Alloy | `v1.8.0` | 声明式组件、配置更新、依赖图与生命周期协调 |
| libuv | `v1.50.0` | 同一异步模型如何映射多个 OS，阻塞 I/O 如何隔离 |
| libbpf | `v1.5.0` | BPF ring buffer 的就绪集成、限量消费接口 |

未把 Go goroutine / Rust Future 当成 C++ 操作系统线程；也没有声称这些系统都采用本方案的插件串行调度、都支持无损热更新，或已经跨平台支持全部探针。

## 3. Fluent Bit：触发方式可以不同，输入行为可以统一

源码 [flb_input.c](https://github.com/fluent/fluent-bit/blob/v4.0.0/src/flb_input.c#L1490) 明确区分：

- `flb_input_set_collector_time`：周期触发 collector。
- `flb_input_set_collector_event`：文件描述符有 READ 事件时触发。
- socket collector：监听连接事件。

`collector_start` 将 collector 接入相应事件循环；非 threaded input 使用共享事件循环，threaded input 可有独立路径。[flb_input.h](https://github.com/fluent/fluent-bit/blob/v4.0.0/include/fluent-bit/flb_input.h#L171) 同时有采集、暂停和恢复回调。[engine 主循环](https://github.com/fluent/fluent-bit/blob/v4.0.0/src/flb_engine.c#L971) 等待并分派事件。

值得采用的是“插件向宿主注册触发需求”的方法。对于本项目，`/proc` 采集可注册 timer，eBPF ringbuf 注册 readiness，BPF maps 注册 snapshot timer，不需要各自创建循环线程，也不需要为了统一而把就绪型输入强制变成轮询。

不能照搬其回调直接在事件循环中执行所有采集：上游注释已要求 callback 时间短，否则阻塞主循环。本项目通过 CollectPool / ProcessPool / SinkPool 执行业务，EventLoop 仅投递通知；Fluent Bit 也有 threaded 模式，因此不能据此声称它的所有插件完全没有额外线程。

## 4. Vector：组件是 task，热重载是图差异处理

[builder.rs](https://github.com/vectordotdev/vector/blob/v0.45.0/src/topology/builder.rs#L776) 根据 `Function / Synchronous / Task` 构建 transform。同步 transform 还按配置选择 `run_inline` 或 `run_concurrently`；并行路径显式限制在途任务，并用 `FuturesOrdered` 接收结果。Source / Sink 之间使用通道和缓冲，组件不是各自默认占一个 OS 线程。

[running.rs 的 reload_config_and_respawn](https://github.com/vectordotdev/vector/blob/v0.45.0/src/topology/running.rs#L226) 具体执行：

1. 拒绝运行时修改某些全局选项。
2. 计算 `ConfigDiff`，关闭变化/删除的组件并回收可复用缓冲。
3. 构建变化部分、执行 healthcheck，再连接并启动。
4. 新配置失败后，翻转 diff 尝试恢复旧配置；恢复本身也可能失败。

采用它的 task/线程分离、差异变更、准备/健康检查和错误恢复思想。C++ 运行时自行实现短任务调度，不引入 Tokio。

特别需要保留的工程事实：此版本 Vector 的重载不是“先让所有新组件无缝运行，再一次原子切换”的普遍保证。独占端口、设备和探针可能要求先停旧资源；恢复也不是绝对成功。本项目必须如实返回 downtime、gap 和 recovery 状态。

## 5. OpenTelemetry Collector：公共生命周期与依赖顺序

[component.go](https://github.com/open-telemetry/opentelemetry-collector/blob/v0.123.0/component/component.go#L14) 为 Receiver / Processor / Exporter 等组件定义共同的创建、Start、Shutdown 过程。Shutdown 返回之后不能再调用组件，后台操作必须结束。角色专有的数据接口与共同生命周期分开。

[graph.go](https://github.com/open-telemetry/opentelemetry-collector/blob/v0.123.0/service/internal/graph/graph.go#L403) 明确下游先启动，上游先停止；这样上游开始发送时下游已就绪，上游排空时下游尚未关闭。构图还会检查环和下游数据可变性，决定接收方是否需要复制数据，参见 [buildComponents](https://github.com/open-telemetry/opentelemetry-collector/blob/v0.123.0/service/internal/graph/graph.go#L291)。

本项目保留 Plugin 和现有四类子类，由 Pipeline 明确上下游顺序和数据所有权。AggregatorPlugin 继续直接继承 Plugin，沿用 Add / Flush，不增加另一套生命周期。

不能把 Collector 的同步 consumer 调用链误描述成“天然每节点异步队列”。每个边都加队列有调度成本，本方案先通过 Plugin 内部队列保证串行执行，是否融合短处理器必须靠基准数据决定。

## 6. Alloy：统一组件更新协议与可观察状态

[component.go](https://github.com/grafana/alloy/blob/v1.8.0/internal/component/component.go#L82) 的核心接口是 `Run(ctx)` 和 `Update(args)`，并提供 Debug 等扩展接口；Arguments / Exports 默认视为不可变。接口明确说明 `Update` 可与 `Run` 并发，组件自己必须处理这种并发。

[node_builtin_component.go](https://github.com/grafana/alloy/blob/v1.8.0/internal/runtime/internal/controller/node_builtin_component.go#L308) 对现存组件调用 Update；[loader.go](https://github.com/grafana/alloy/blob/v1.8.0/internal/runtime/internal/controller/loader.go#L598) 维护依赖图并检查引用；[scheduler.go](https://github.com/grafana/alloy/blob/v1.8.0/internal/runtime/internal/controller/scheduler.go#L139) 为逻辑 runnable 启动 goroutine、通过 context 取消并等待退出。

采用声明式组件与清晰配置接口、不可变参数、状态可观察性。**不照搬 Run/Update 并发给 C++ 插件作者**：本项目的可变业务状态由 Plugin 的内部调度保证串行访问，慢速准备工作使用配置快照和独立资源对象；这样普通插件不必到处加锁。

Alloy 的“每组件一个 goroutine”仍是可伸缩的逻辑执行模型，不等于本项目当前的“每业务一个 std::thread”。

## 7. libuv / libbpf：候选参考与 eBPF 接入依据

[libuv design](https://github.com/libuv/libuv/blob/v1.50.0/docs/src/design.rst) 描述 event loop、handle 与 request：网络使用平台事件机制，文件/DNS 等会使用线程池；loop/handle 操作通常只允许在 loop 所属线程执行。[threadpool](https://github.com/libuv/libuv/blob/v1.50.0/docs/src/threadpool.rst) 是全局共享池，不等于业务级公平和硬容量控制。

该版本 [CMakeLists](https://github.com/libuv/libuv/blob/v1.50.0/CMakeLists.txt#L424) 有 QNX target，使用 `posix-poll.c`、`qnx.c` 等文件；但 [支持列表](https://github.com/libuv/libuv/blob/v1.50.0/SUPPORTED_PLATFORMS.md) 没有把 QNX 列为 Tier 1。结论是“有适配基础，但本项目核心采用薄平台封装，不把 libuv 作为核心依赖”；libuv 保留为 Windows 等平台的备选，也不能据此宣布 QNX 7.1/8.0 生产兼容。

[libbpf ringbuf.c](https://github.com/libbpf/libbpf/blob/v1.5.0/src/ringbuf.c#L287) 提供 `ring_buffer__consume_n`、`ring_buffer__poll`、`ring_buffer__epoll_fd`。Linux 适配器可把聚合 epoll fd 接入平台 watch，在 CollectPool 中串行执行 Source 的非阻塞限量采集；实际目标 libbpf 版本若缺少限量接口，应实现明确兼容路径或限定版本，不能在核心直接假定存在。

epoll fd 的 readiness 不代表 libbpf 对象可以任意并发访问，也不代表 consume callback 中的数据可以跨回调借用。相应约束进入插件及资源寿命契约。

## 8. 研究形成的设计结论

| 问题 | 借鉴机制 | 本项目决策 |
| --- | --- | --- |
| 线程随业务增长 | Vector task / Alloy goroutine 与 OS 线程分离 | Plugin 内部串行队列 + 固定 ThreadPool |
| 普通/eBPF 行为割裂 | Fluent Bit timer/FD collector | 同生命周期和输出，分别支持定时与事件采集 |
| 新插件难写 | OTel 公共组件 + 专门角色 | 保留 Plugin、四类子类和 Collect / Process / Add / Write |
| 配置很僵硬 | Alloy 不可变 Arguments、Vector diff | ConfigValue + 配置 schema + PlanUpdate / Reconfigure |
| 更新/删除不安全 | OTel shutdown、Vector 差异恢复 | PluginManager 统一管理资源、等待旧任务并记录结果 |
| UI 无法精确控制 | Alloy 组件描述/状态思想 | PluginRegistry 提供说明，PluginManager 提供实际状态和操作查询 |
| 跨平台耦合 | libuv handle/request（参考） | InfrastructureManager 封装薄平台 EventLoop，EbpfSourceBase 是 Linux 扩展 |
| “高性能”缺证据 | 显式缓冲、并行限制与可观测性 | 硬容量、丢失计数、公平性与实测验收 |

最终方案是这些机制在 C++ 车端 agent 约束下的组合，不声称某个上游项目完整实现了本方案。后续实现新依赖时仍需独立完成版本、许可证、漏洞与目标工具链核对。
