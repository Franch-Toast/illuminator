# 05 数据、预算、限制和迁移

[架构总览](../core-architecture-redesign.md)。API 3 是配置/模块 SDK 版本，ILR v1 是文件格式版本，两者独立。

## 数据所有权

主工作流持有可变 `DataBatchPtr`，用于直接采集和原地处理。字符串由批次 Arena 托管，跨异步边界必须持有整个批次，不能保存已销毁批次的 string_view。发布后业务必须放弃修改；输出获得 `ConstDataBatchPtr`。这是所有权契约，C++ shared_ptr 本身无法阻止违规保留可变别名。

工作流最终输出声明 `output_types`，输出声明 `InputTypes`，空列表表示通用类型。Start 先做类型兼容检查，运行时仍检查最终批次。业务内部步骤的类型关系由业务代码表达，核心不建立步骤拓扑。

历史 DataBatch 中 `source_plugin_id`、`producer_plugin_id` 等字段继续保留，语义改为所属模块和完整业务的最终生产者，避免无关修改数据身份字段名。运行时另外添加 `module_id`、`session_id` 元信息；ILR v1 保留 records/stack_samples 结构，新增 metadata、sequence 与配置身份等可选字段供离线关联。revision 表示实际应用配置；session id 仅在当前进程内唯一，不是跨重启的持久化主键。

## 当前硬边界

| 边界 | 当前值/行为 |
| --- | --- |
| 每 lane 数据项 | small=1024、medium=4096、large=16384 |
| 每 lane 排队数据 | 4 MiB RetainedBytes 成本 |
| 控制标记积压 | 常规请求最多 256，内部停止路径保留准入 |
| 一次回调发布 | 最多 4 MiB / 4096 批次 |
| 当前事件续跑进度 | 事件与 progress.batch 保留成本最多 4 MiB |
| turn 预算 | 最多 8 回调 / 256 KiB 成本 / 250 μs，回调返回后检查 |
| 池容量 | 可配置 queue/in_flight；0 不限制 |
| 全局托管内存 | 预留配置，未全局实施 |

队列容量不是整个进程 RSS 上限。正在执行的 batch、采集器快照、ELF 缓存、内核 map、folded 输出内部聚合都可能占用额外内存。快照也不计算当前回调栈上的所有临时分配。需要严格内存上限时，后续应分别限制业务状态和缓存，并增加全局预算与准入。

## 丢弃与完成语义

FIFO 满时按配置丢新/丢旧，不丢控制标记，计数反映输入和输出丢弃。丢弃会破坏业务样本完整性；需要无损采集的业务必须设计不同的存储/背压协议，不能简单增加线程。

`batches` 统计主流程发布的批次，不等于成功写到文件的批次数。输出多个连接时，每个连接可能单独丢弃。`complete` 表示执行设施成功排空且无已记录运行时错误/队列丢弃；文件大小策略、内核采样丢失、磁盘 fsync 等不在该证明范围。

folded 输出的聚合是文本格式整理，位于 SinkPool；影响业务结果窗口的聚合必须在工作流中按顺序完成。录制每次 Write 刷新 C++ 流，未提供 fsync 级持久性或远端确认。

## API 2 → API 3

旧配置：plugins 列出 cpu、symbolizer、recording 等实例，pipelines 用 steps/sinks 连接。新配置：每个完整业务是一个 modules 条目，内部普通步骤由工厂直接编排，outputs 嵌入该模块。

| 原做法 | API 3 替代 |
| --- | --- |
| `Plugin::Execute` 及 Processor/Aggregator 角色接口 | 完整模块的 Workflow 回调 + 普通组件方法 |
| `Pipeline::AddStep` 多节点链 | `BindWorkflow` 一次，只接受一个完整工作流 |
| `PluginManager` 按内部实例管理 | `ModuleManager` 按模块 id 管理 |
| `plugins / pipelines / steps / sinks` | `modules / outputs` |
| `global.plugin_dirs` | `global.module_dirs` |
| `engine.max_plugin_instances` | `engine.max_module_instances` |
| `illuminator_plugin_describe` | API 3 `illuminator_module_describe`，重新编译完整模块 |
| `src/plugin/sources` | `src/collectors` |
| `src/plugin/processors`、`common` | `src/processing` |
| `src/plugin/sinks` | `src/outputs` |
| `src/plugin/infra` | `src/modules/infra` |

On-CPU 不再配置独立 stack_symbolizer 实例，改为模块 `config.symbolizer` 子配置；folded_stack 是它的一个输出。`run --source` 暂保留命令行拼写，但参数现在指定模块 type；列出能力使用 `modules` 命令。

## 后续扩展约束

同模块并发前必须明确：共享状态归谁、结果怎样归并、失败是否取消其他任务、更新和停止如何等待所有在途任务。独立资源消费可以拆成模块实例或模块特有异步边界；当前没有独立 Plugin 执行器。

新增前端先补管理查询与数据分析 API，不应让 UI 直接修改业务内部函数调用顺序。新增平台先实现 EventLoop 后端和真实采集模块，不将 Linux fd 假设渗入核心协议。
