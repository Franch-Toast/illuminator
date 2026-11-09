# Illuminator 核心架构重设计

日期：2026-11-09。状态：**已实现（Linux）**。代码核对基线：
`ba05c04ea85fdf45469171b3354b6d17f64f3510`；当前实现与差异见
[实施状态](implementation-status.md)。

> 实现映射：M0–M6 已完成。核心为 C++17、无每 Pipeline 专属线程；5 个
> `/proc` 指标插件、eBPF on-CPU 插件、符号化 Processor、折叠栈 Sink、
> 配置驱动 PluginManager 和 CLI 均已落地。尚未实现的项（`dedicated`/
> `process` 运行方式、短 Processor 融合、流式 ring buffer、HTTP 控制面）
> 在实施状态文档中明确列出。

## 1. 核心思路

保留当前项目的类和数据处理流程：

```text
SourcePlugin → ProcessorPlugin[] → AggregatorPlugin（可选）→ SinkPlugin[]
```

重点改进执行方式：**Plugin 按需在线程池中执行，同一个 Plugin 实例默认串行；Pipeline 不再创建专属 ProcessThread。**

插件的输入队列、待处理事件、运行状态和在途任务计数，直接作为 `Plugin` 的内部成员。插件空闲时不占用线程，有数据或采集事件时，才提交一次有限时长的处理任务。不同插件可以并行，同一插件的业务方法不并发执行。

一次处理有时间、批量或字节预算，达到预算就让出线程并重新排队，避免共享池被一个插件长期占用。插件不能依赖线程身份，也不能用 `thread_local` 保存跨调用的业务状态。

普通插件和 eBPF 插件沿用同一套基类、生命周期、配置更新和停止协议。区别在采集方式：普通指标可以定时 `Collect()`，eBPF 可以收到可读通知后采集，也可以定时读取 Map。统一的是管理方式和数据接口，不要求所有采集都使用定时轮询。

## 2. 以现有类组织架构

| 类或对象 | 当前职责 | 本方案中的职责 |
| --- | --- | --- |
| `Plugin` | 公共基类，提供 Init / Start / Stop | 保留基类；补充统一配置更新、状态、事件队列、串行调度和资源清理约定 |
| `SourcePlugin` | Collect / IntervalMs / 暂停采集 | 保留接口；补充事件驱动采集与一轮输出多个批次 |
| `ProcessorPlugin` | Process | 保留接口，由共享 ProcessPool 执行 |
| `AggregatorPlugin` | Add / Flush / FlushIntervalMs | 保留接口，Add 与 Flush 串行，不创建自己的线程 |
| `SinkPlugin` | Write / Flush | 保留接口，同一实例的 Write / Flush / Stop 串行 |
| `Pipeline` | 装配插件、持有通道、创建 ProcessThread | 保留装配、数据路由和上下游启停顺序；移除专属线程，按插件队列分发数据 |
| `AsyncChannel` | 有界队列、水位和丢弃策略 | 保留名字，扩展字节额度、可靠通知与控制消息；空队列不轮询 |
| `ThreadPool` | 共享线程池 | 扩展硬容量、任务拒绝、关闭和完成通知 |
| `InfrastructureManager` | 管理 TimerWheel / CollectPool / SinkPool | 保留职责，增加共享 ProcessPool、事件监听及资源预算 |
| `PluginRegistry` | 注册插件类型与工厂 | 保留注册与创建，增加类型说明、配置 schema、平台能力和输入输出信息 |
| `PluginManager` | 发现、加载插件，桥接到注册表 | 在现有类上补齐实例管理、配置更新、Pipeline 管理和操作状态查询 |
| `EbpfSourceBase` | eBPF Source 公共实现 | 保留名称，统一探针、Map、ring buffer 的启停、过滤和清理 |
| `ConfigValue / GlobalConfig / EngineConfig` | 插件配置与全局参数 | 沿用名字，补充严格校验、插件/Pipeline 声明及配置版本 |
| `DataBatch / Arena` | 批次数据与内存所有权 | 沿用名字，补充数据 schema、配置版本、序号和内存预算 |
| `InternalMetrics / ResourceLimiter` | 自观测与资源检查 | 保留名字，增加队列/任务/探针额度和分层丢失统计 |

表中“补充”“扩展”均为计划中的变化，并不表示当前代码已经具备这些能力。内部实现可以拆分文件和私有辅助结构，不为每个步骤增加一层公开管理对象。

## 3. 总体结构

```mermaid
flowchart TB
    Client[前端 / CLI / 嵌入式调用方] --> PM[PluginManager：实例 / 配置 / 启停 / 操作状态]
    PM --> PR[PluginRegistry：类型 / 工厂 / 配置说明]
    PM --> Pipe[Pipeline：插件组合与数据连接]
    Pipe --> Source[SourcePlugin]
    Source --> Processor[ProcessorPlugin]
    Processor --> Aggregator[AggregatorPlugin：可选]
    Aggregator --> Sink[SinkPlugin]
    Processor --> Sink

    subgraph Infra[InfrastructureManager：共享基础设施]
      Timer[TimerWheel：定时采集与刷新]
      Events[EventLoop：跨平台事件监听，新增]
      CP[CollectPool：采集任务]
      PP[ProcessPool：处理任务，新增]
      SP[SinkPool：写入任务]
    end

    Timer --> Source
    Timer --> Aggregator
    Events --> Source
    Source -.使用.-> CP
    Processor -.使用.-> PP
    Aggregator -.使用.-> PP
    Sink -.使用.-> SP
```

箭头中的数据通过 `AsyncChannel` 传递。`CollectPool`、`ProcessPool`、`SinkPool` 都是 `ThreadPool` 对象的用途名称，不是三套不同的执行框架。线程数在 `EngineConfig` 中统一配置，不随插件或 Pipeline 数增加。

`EventLoop` 是必要的新增基础设施，用于屏蔽 epoll、kqueue、IOCP 等平台差异；`TimerWheel` 继续负责定时任务。两者可以共享一个底层事件循环线程，避免重复创建线程。

## 4. 关键职责如何配合

**PluginRegistry 负责“有什么插件”。** 注册类型、创建工厂、配置 schema、输入输出类型和平台要求。增加插件时在这里登记，不在管理器里添加按业务名称分支。

**PluginManager 负责“运行哪些插件，使用什么配置”。** 持有插件实例与 Pipeline，统一处理创建、启停、更新、删除；记录期望配置、实际生效配置、版本和操作结果。未来前端与现有 CLI 都通过它控制插件。

**Pipeline 负责“数据怎么流动”。** 保留 Source → Processor → Aggregator → Sink 组合，校验连接的数据类型，组织启动和停止顺序，转交批次。它不再拥有 ProcessThread，也不替代 PluginManager 接收外部配置操作。

**Plugin 负责“如何采集、处理或输出”。** 具体行为仍由子类实现；基类内部维护串行执行所需的队列和状态。插件业务方法与生命周期方法由统一调度进入，外部不能拿裸指针直接调用。

**InfrastructureManager 负责“使用哪些共享资源”。** 管理线程池、定时器、事件循环和 ResourceLimiter。它不识别 CPU 监控、profiling、录制等具体业务。

## 5. 接口尽量沿用当前命名

| 用途 | 接口方向 |
| --- | --- |
| 初始化、启动、停止 | 保留 Init(config)、Start()、Stop() |
| 更新配置 | 将现有 Reconfigure(config) 统一到 Plugin 基类，所有角色适用 |
| 暂停和恢复 | 公共 Pause() / Resume()；现有 Source 的 PauseCollection / ResumeCollection 在迁移期适配 |
| 定时采集 | 保留 Collect()、IntervalMs() |
| 事件采集 | SourcePlugin 增加可选事件登记/回调 |
| 数据转换 | 保留 Process(batch) |
| 窗口聚合 | 保留 Add(batch)、Flush()、FlushIntervalMs() |
| 输出 | 保留 Write(batch)、Flush() |
| 更新前预览 | PluginManager::PlanUpdate，说明影响、资源和是否需要重建 |
| 前端启停与查询 | PluginManager 的实例管理和操作查询接口；HTTP 只做协议转换 |

PluginManager 与 Pipeline 统一组织“停止接收 → 排空 → 等待在途 → Flush → Stop”。Plugin::Stop() 清理已经没有旧任务使用的插件资源，调用方不再自行拼接这些前提。

## 6. 热更新示例

例如前端把 on-CPU profiler 的 PID 列表从 `[123]` 改为 `[123, 456]`：

1. 前端读取配置说明、当前配置及版本，提交新配置。
2. PluginManager 校验完整配置，生成更新计划，检查需要暂停哪些采集、增加多少资源。
3. 提前准备能准备的资源；必要时暂停输入，等待旧采集和旧批次处理完成。
4. 在该插件没有其他业务方法执行时调用 Reconfigure；eBPF 实现更新内核过滤表。
5. 更新成功后记录生效版本，恢复采集，并清理旧资源。
6. 前端查询同一操作的结果，看到实际配置、失败原因和采样间隙。

普通插件使用同一流程，只替换实际更新动作。不是把同一个配置沿 Pipeline 广播给所有插件，也不保证每种设备或探针都能无间隙更新。

## 7. 已确认范围

| 项目 | 范围 |
| --- | --- |
| 跨平台 | Linux 为当前开发和验证平台；QNX、Windows、macOS 按同一接口后续适配；高级采集按能力分别提供 |
| 插件扩展 | Plugin 基类 + 现有四类子类，统一生命周期与管理方式 |
| 热插拔 | 内置插件实例创建、启用、暂停、恢复、更新、替换和删除，无需重启宿主 |
| 动态库 | 预留 .so/.dylib/.dll 扩展，首期不承诺运行中安全卸载代码 |
| 可视化 | 统一管理、查询、订阅接口，未来 HTTP/SSE/WebSocket 调用这些接口 |
| 性能与可靠性 | 固定线程预算、有界队列、在途等待、分层丢失统计和真实失败状态 |

吞吐、CPU 开销、延迟与 QNX 工具链兼容性仍需目标设备验证。文中的配额和阈值
在首期实现中采用默认值（8 batches / 256 KiB / 250 μs），仍属于候选验收条件，
不是已在目标设备上达成的结果。设计与实现的落点见
[实施状态](implementation-status.md)。

Linux 是 P1/P2 的完成标准和当前唯一验证平台；QNX、Windows、macOS 不阻塞 Linux 闭环。

## 8. 阅读导航

| 文档 | 内容 |
| --- | --- |
| [01 现状与开源研究](./core-architecture/01-research-and-current-state.md) | 当前源码问题及 Fluent Bit / Vector / OTel Collector / Alloy 的机制 |
| [02 插件调度与线程池](./core-architecture/02-runtime-and-scheduling.md) | Plugin 串行执行、ProcessPool、AsyncChannel、背压和停止等待 |
| [03 插件接口与跨平台](./core-architecture/03-plugin-contract-and-platform.md) | 沿用现有接口，普通/eBPF 插件实现，平台能力与动态库寿命 |
| [04 配置、热插拔与前端接口](./core-architecture/04-control-config-hotplug.md) | PluginManager 的配置更新、实例管理、操作状态与网络协议 |
| [05 数据、性能与实施验收](./core-architecture/05-data-performance-and-migration.md) | DataBatch、ResourceLimiter、现有目录上的迁移步骤和验收 |

上述顺序已在首期实现中执行：先完成 Plugin 串行调度、ThreadPool 硬容量和停止
等待，再补齐 PluginManager 的热插拔与配置管理；CLI 采集到录制的闭环保留，
专属 ProcessThread 和重复控制路径已删除。

## 9. 本轮补充的关键协议

本轮没有改变总体结构，只补了实现前必须明确的细节：

- 每个池有独立的待处理队列，插件按类型固定属于一个池（02 §3.2）；
- 容量满时统一走“等待登记 → 释放唤醒”，避免丢唤醒和忙转（02 §3.3）；
- 插件回调、控制请求和异常处理的约束（02 §3.4）；
- 线程迁移后的状态可见性（02 §3.5）；
- `run_mode: shared / dedicated / process` 的运行方式与线程预算（03 §2.1）。

本轮确认的决策：

- 核心统一使用 **C++17**（QNX 目标工具链），不使用 C++20-only 特性；
- **短 Processor 融合放到 P1**，只对满足条件的相邻链路启用（02 §10）；
- EventLoop 采用**薄平台封装**，Linux 先用 epoll + eventfd + timerfd，其他平台后续适配（03 §7.2）。
