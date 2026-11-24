# Illuminator 当前架构：业务 Pipeline 与共享执行设施

本文是当前代码的设计入口。**Pipeline 是完整业务流的基类，具体采集功能实现 Pipeline 子类，PipelineManager 直接管理它们。** 配置与动态扩展 SDK 使用 **API 4**；文件格式仍为 **ILR v1**。Module、ModuleManager 和公开 Workflow 回调对象已经移除。

## 设计出发点

Illuminator 面向低开销的性能监控与性能分析，包含 `/proc` 周期指标、eBPF 内核采样、窗口差分、符号化和离线录制。一次采集需要按业务要求读取计数、计算增量、过滤、聚合，再提交最终输出。业务代码最清楚这些步骤的顺序与状态，因此每种业务直接继承 Pipeline，在 `OnEvent` 中组织普通函数调用。

Pipeline 基类负责统一控制契约，内部 `PipelineExecutor` 负责调度机制；它不是另一个需要业务注册、配置或继承的层。采集器和处理器是 Pipeline 的普通成员，保留 Collect、Process 等自然接口。输出使用独立 Output 接口，因为阻塞写出需要稳定的异步边界。

## 运行结构

```mermaid
flowchart TD
    Config[API 4 配置 / 控制请求] --> Manager[PipelineManager：一个管理线程]
    Manager --> Business[具体 Pipeline 子类：资源、状态、完整业务]
    Event[EventLoop：定时器 / fd 就绪] --> Queue[内部执行器：有界事件 FIFO]
    Manager -->|统一生命周期屏障| Business
    Business --> Queue
    Queue --> Pool[共享 ProcessPool]
    Pool --> Flow[Pipeline.OnEvent：采集、处理、业务聚合]
    Flow --> OutQueue[每输出连接的有界 FIFO]
    OutQueue --> Sink[共享 SinkPool：Write / Flush]
    Sink --> File[ILR / folded 文件]
```

默认一个事件线程、一个管理线程、两个 ProcessPool worker、两个 SinkPool worker。增加 Pipeline 实例不增加专属线程。没有 CollectPool、ProcessThread 或公开 TimerWheel；Linux EventLoop 内部使用 epoll、eventfd、timerfd 与定时器优先队列。

## 必须保持的语义

1. 定时、fd 就绪、数据和 Flush 进入同一 Pipeline 顺序域。暂停、更新和停止走管理线程的生命周期屏障，停止不依赖业务队列腾出位置。
2. 同一 Pipeline 最多有一个已排队、等待池容量或执行中的主任务；同一事件所有续跑结束后才处理下一事件。
3. worker 直接进入 `OnEvent`，采集、处理、聚合直接调用，不逐组件提交线程池。
4. 一个 turn 默认最多 8 次回调、256 KiB 成本或 250 μs，超预算保存进度并重新排队；预算是协作式检查，不能抢占长函数。
5. 不同 Pipeline 可共享池并发。同一业务需要按 PID、CPU、设备并行时，应先明确分区状态与合并顺序，再创建多个实例或设计业务专有异步边界。
6. 最终批次提交输出 FIFO 后主流程可以继续。每个输出单独保持 FIFO，不同输出可并行；积压达到上限按配置丢弃并计数。
7. Stop 拒绝新输入、撤销触发器、等待主流程、静默采样，再执行 EndInput 最后窗口、输出 Flush/排空，最后释放资源。
8. Pipeline 子类成员必须存活到排空完成。使用 `MakePipeline<T>` 在具体析构前执行 Stop；不能指望基类析构再调用子类钩子清理资源。

## 代码边界

| 路径 | 责任 |
| --- | --- |
| `src/core/engine/pipeline.h`、`.cc` | 业务基类、final 控制方法、受保护业务钩子、所有权入口 |
| `src/core/engine/pipeline_event.h` | 事件、业务进度、触发器、输出容器与执行快照 |
| `src/core/engine/detail` | 私有执行设施：事件顺序、续跑、容量唤醒、输出排空 |
| `src/core/engine/output.h` | 独立输出资源协议 |
| `src/core/platform/linux` | epoll/eventfd/timerfd 后端 |
| `src/pipelines` | 指标与 On-CPU 具体业务子类 |
| `src/pipelines/infra` | PipelineManager、工厂注册、SO 加载与内置类型注册 |
| `src/pipelines/api` | API 4 Pipeline 动态扩展 SDK |
| `src/collectors`、`src/processing` | 普通采集组件与处理工具，不独立注册为业务 |
| `src/outputs` | 录制与 folded 异步输出 |
| `src/core/common`、`src/storage` | 数据、配置、序列化与独立存储后端 |
| `src/cli` | 命令行宿主、配置驱动运行、profile 示例 |

核心不依赖具体 Pipeline、采集器或输出实现。业务开发只继承 Pipeline，不接触 detail 中的回调适配表。

## 取舍与边界

同一 Pipeline 串行存在队头阻塞；ProcessPool 内 `/proc`、ELF 读取和符号化可能变慢，两个池不能保证所有主流程调用都非阻塞。业务应在安全边界拆分长计算；未来如增加异步计算，必须同时设计结果排序、取消与停止屏障。

当前输出采用有界丢弃，没有 WAL、重试交付或 fsync 级完成回执。输出执行错误会使所属 Pipeline 失败，其他 Pipeline 继续。`complete` 仅表示已排空且没有记录到运行时错误或队列丢弃，不证明介质持久性、内核采样无损或业务数据完整。

当前支持管理快照与操作编号，适合以后接入前后端；HTTP、WebSocket、UI、任意拓扑编辑、Pipeline 内自动并行、全局内存准入均未实现。不可取消的永久阻塞调用仍可能使安全析构等待。

## 分篇阅读

- [01 开源研究与设计取舍](core-architecture/01-research-and-current-state.md)
- [02 调度、顺序与生命周期](core-architecture/02-runtime-and-scheduling.md)
- [03 Pipeline 开发与平台边界](core-architecture/03-pipeline-contract-and-platform.md)
- [04 配置与管理接口](core-architecture/04-control-config-hotplug.md)
- [05 数据、预算与迁移](core-architecture/05-data-performance-and-migration.md)
- [Pipeline 与输出参考](pipeline-reference.md)
- [实施状态](implementation-status.md)
- [测试指南](testing.md)
