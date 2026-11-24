# 01 开源架构研究与本项目的取舍

[架构总览](../core-architecture-redesign.md)。以下比较基于公开文档和固定源码版本；它们解释设计依据，不表示本项目实现了这些项目的全部能力。

## 可借鉴的模式

| 项目 | 核心边界 | 对 Illuminator 的启发 | 需要区分的地方 |
| --- | --- | --- | --- |
| Perfetto | DataSource、Producer/Service、TracingSession、共享缓冲和离线分析 | 以完整采集能力和资源会话为边界；采集与展示分析分离 | 不应把它描述成任意同步 Plugin 链 |
| Netdata | collector/plugin 内组织具体采集模块，再进入统一指标数据库 | 专业采集代码可以直接编排；内部 helper 无需统一调度接口 | 其线程与进程模型有自己的隔离取舍，不照搬为每模块专属线程 |
| OpenTelemetry Collector | receiver → processor → exporter；普通 processor 直接调用下游，batch/queue 是明确异步边界 | 直接调用降低每步骤排队开销；队列放在有明确语义的边界 | 直接调用本身不意味着整条 pipeline 全局单在途 |
| Fluent Bit | 输入采集事件、过滤、chunk 缓冲和输出调度 | 事件循环只负责触发；输出需要独立的缓冲、容量与失败策略 | chunk 存储和交付机制比本项目当前内存 FIFO 完整 |
| Grafana Alloy | component controller 管理组件依赖、配置和健康 | 管理图与数据执行顺序分开；快照和操作结果适合前端展示 | 管理依赖图不能直接当成采集数据执行图 |
| Parca Agent | eBPF 采样、trace 处理、符号信息与 reporter | 采样、符号和上报属于专业业务；需要明确的数据边界 | 当前源码基于 OTel eBPF profiler，旧站点的固定频率/格式描述不能直接套用 |

## 固定版本资料

- Perfetto [`2cf939b`](https://github.com/google/perfetto/tree/2cf939bd84a96f480f8f8de66cc95a2f64766d49)：[service-model](https://github.com/google/perfetto/blob/2cf939bd84a96f480f8f8de66cc95a2f64766d49/docs/concepts/service-model.md)、[tracing-session](https://github.com/google/perfetto/blob/2cf939bd84a96f480f8f8de66cc95a2f64766d49/docs/design-docs/life-of-a-tracing-session.md)。
- Netdata [`1b08116`](https://github.com/netdata/netdata/blob/1b08116a07fee6f1a351bc31cee5c27eb3193ffa/src/collectors/proc.plugin/plugin_proc.c)：proc 模块表及 heartbeat 采集循环。
- OTel Collector [`83574f2`](https://github.com/open-telemetry/opentelemetry-collector/blob/83574f2ab9cf5cf2f29d9baea07065b2499aad67/processor/processorhelper/metrics.go)：同步 nextConsumer；同版本 `processor/batchprocessor` 与 `exporter/exporterhelper` 展示显式异步边界。
- Fluent Bit [`d9464c0`](https://github.com/fluent/fluent-bit/blob/d9464c001e4ab5a17b8dac566e4f7ab25c2bcb0b/src/flb_engine.c)：engine 与输入/输出调度。
- Alloy [`cbdd9bf`](https://github.com/grafana/alloy/blob/cbdd9bfd97139011f0ee40cc5c1965edf4701ca4/internal/component/component.go)：组件 Run/Update 与 controller。
- Parca Agent [`f31d563`](https://github.com/parca-dev/parca-agent/tree/f31d563ccc66b621e191dcbb11aeae1538dfb743)：`main.go` 的 map monitor/trace 处理，`reporter/parca_reporter.go` 的 reporter。

## 本项目最终选择

Illuminator 当前规模无需承担通用遥测图平台的全部复杂度。扩展单位选择完整业务 Pipeline 子类，由 PipelineManager 直接管理；内部使用普通采集和处理组件；一个 Pipeline 默认一个串行顺序域；跨 Pipeline 共享 ProcessPool；最终输出进入独立 FIFO 和 SinkPool。

这个选择保留低开销、顺序正确和统一管理，同时放弃任意节点的动态拓扑编辑。新增 Off-CPU、调度延迟等业务时，应先确定采集会话、事件丢失、聚合窗口与输出形态，再创建独立 Pipeline，而不是为了图形编辑器预先增加许多抽象节点。

需要高吞吐并行的未来场景包括：按 PID 分片符号化、不同 CPU ring buffer 消费、独立设备采集。应将无共享可变状态的分区拆为多个实例，或者在具体 Pipeline 中明确异步提交、结果归并和停止屏障。当前实现不自动并行一个 Pipeline 内部的事件。

本次简化让 Pipeline 同时成为业务类型与管理入口；执行机制保留在私有 PipelineExecutor 中。开源项目中的 Module/DataSource 名称不要求本项目再增加同义业务层；借鉴的是生命周期、共享执行和明确的异步边界。
