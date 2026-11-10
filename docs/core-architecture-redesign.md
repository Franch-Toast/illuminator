# Illuminator 当前架构：业务模块与串行工作流

本文是当前代码的设计入口。配置和动态模块 SDK 使用 **API 3**；录制文件继续使用 **ILR v1**。旧的通用 Plugin 节点链已移除。

## 设计出发点

Illuminator 面向低开销的性能监控与性能分析：既有 `/proc` 周期指标，也有 eBPF 内核采样、增量窗口、符号化和离线录制。对这些业务而言，资源会话与数据顺序比任意组合一个处理图更重要。

一次采集可以先读取累计计数，再计算窗口增量、解析堆栈、过滤和聚合。业务拥有这些步骤的顺序和状态。宿主只需要知道怎样创建、配置、启停和观察这个完整业务。因此，扩展和管理的基本单位是 **Module（业务模块）**；**Pipeline 是模块使用的执行设施**，而非业务基类。

每个托管模块拥有一个 `Workflow`、一条 `Pipeline` 和自己的输出资源。`Workflow` 是一组捕获业务上下文的回调，不要求每个采集器、符号化器和聚合器实现统一基类。添加业务时可以直接编写普通 C++ 流程。

## 运行结构

```mermaid
flowchart TD
    Config[API 3 配置 / 控制请求] --> Manager[ModuleManager：一个管理线程]
    Manager --> Module[托管业务模块：配置、工作流、输出资源]
    Event[EventLoop：定时器 / fd 就绪] --> Queue[模块 Pipeline 有界事件 FIFO]
    Manager -->|生命周期屏障 / 有序 Flush| Queue
    Module --> Queue
    Queue --> Pool[共享 ProcessPool]
    Pool --> Flow[完整业务工作流：普通调用 / 显式续跑]
    Flow --> OutQueue[每输出连接的有界 FIFO]
    OutQueue --> Sink[共享 SinkPool：Write / Flush]
    Sink --> File[ILR / folded 文件]
```

默认一个事件线程、一个管理线程、两个 ProcessPool worker、两个 SinkPool worker。模块和内部组件都不创建专属 ProcessThread。没有 CollectPool，也没有公开的 TimerWheel。Linux EventLoop 在内部使用 epoll、eventfd、timerfd 和定时器优先队列。

## 必须保持的语义

1. 定时、fd 就绪、显式数据和 Flush 最终进入同一 Pipeline 顺序域。暂停、更新和停止采用管理线程上的生命周期屏障；不会要求一个“停止请求”先挤进已满业务队列。
2. 同一 Pipeline 最多有一个已排队、等待池容量或执行中的主任务。一个事件的全部续跑段完成之前，后续事件不能越过它。
3. worker 直接调用完整工作流。工作流内部普通函数调用不逐步骤提交线程池；长工作流可以保存业务游标，在安全边界返回。
4. 一个 turn 默认最多 8 次回调、256 KiB 输入成本或 250 μs，然后保存当前事件和进度重新排队。时间预算是协作式检查，无法抢占一个长函数。
5. 不同模块共享池并发运行。相同模块如果未来需要按 PID、CPU 或设备并行，应先明确分区状态和合并顺序，再设计多个独立实例或模块内部的专用异步边界。
6. 发布后的批次只允许只读访问。每个输出 FIFO 独立串行，写盘慢不会立即阻塞下一次采集；积压达到上限后按配置丢弃并计数。
7. 停止先拒绝新输入、撤销触发器、等待主工作流、静默采样资源，再执行 EndInput、最终业务输出和输出 Flush，最后关闭资源。

## 代码边界

| 目录 | 责任 |
| --- | --- |
| `src/core/engine` | 工作流协议、Pipeline 顺序和预算、输出协议、共享基础设施 |
| `src/core/platform/linux` | epoll 后端与定时器实现 |
| `src/modules/infra` | 完整业务工厂、管理面、SO 加载、内置业务编排 |
| `src/modules/api` | API 3 模块级动态扩展 SDK |
| `src/collectors` | 普通采集组件和 eBPF 资源封装，不参与宿主节点注册 |
| `src/processing` | 普通处理工具，例如堆栈符号化 |
| `src/outputs` | 独立异步输出：录制、折叠栈文本 |
| `src/core/common` | DataBatch、配置、Status、ProcFs、序列化 |
| `src/storage` | 存储后端；目前与 Pipeline 文件输出是独立能力 |
| `src/cli` | 宿主示例、配置驱动运行和 profile 命令 |

核心引擎不依赖 modules、collectors、processing 或 outputs 的具体实现。生产代码不再包含 `src/plugin`。

## 为什么保留模块接口

如果每条业务只是一段程序，直接写一个函数当然可行。模块接口解决的是宿主的统一扩展需求：按类型创建业务、实例配置、资源生命周期、运行状态、异步操作结果以及以后前后端控制。它不要求业务步骤统一接口，不支持从 UI 随意拆开采样器和符号化器启停。

`Output` 保留窄接口，因为文件打开、批次写入、刷新和关闭是稳定且有独立阻塞特征的边界。普通内部组件保留自己的自然接口，例如 `Collect`、`Process` 和资源启停方法。

## 取舍与边界

同一模块串行会产生队头阻塞；ProcessPool 中的 `/proc`、ELF 读取和符号化也可能变慢。两个池只是隔离常见输出阻塞，不能保证所有主流程调用都不阻塞。异步输出采用有界丢弃，尚无 WAL、重试交付或持久化完成回执。当前输出执行错误使所属模块失败，其他模块继续运行。

会话快照记录进程内唯一编号、起止时间和运行时排空结果。`complete` 仅表示本执行设施已排空且没有记录到错误/队列丢弃，不等价于介质持久化、无内核采样丢失或业务结果完整。HTTP、WebSocket、前端编辑器、模块内并行、全局内存准入均未实现。

## 分篇阅读

- [01 开源研究与设计取舍](core-architecture/01-research-and-current-state.md)
- [02 调度、顺序与生命周期](core-architecture/02-runtime-and-scheduling.md)
- [03 模块开发与平台边界](core-architecture/03-module-contract-and-platform.md)
- [04 配置与管理接口](core-architecture/04-control-config-hotplug.md)
- [05 数据、预算与迁移](core-architecture/05-data-performance-and-migration.md)
- [模块与输出参考](module-reference.md)
- [实施状态](implementation-status.md)
- [测试指南](testing.md)
