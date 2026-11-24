# 05 数据、预算、限制和迁移

[架构总览](../core-architecture-redesign.md)。API 4 是配置/Pipeline SDK 版本，ILR v1 是文件格式版本，两者独立。

## 数据所有权

主工作流持有可变 `DataBatchPtr`，用于直接采集和原地处理。字符串由批次 Arena 托管，跨异步边界必须持有整个批次，不能保存已销毁批次的 string_view。发布后业务必须放弃修改；输出获得 `ConstDataBatchPtr`。这是所有权契约，C++ shared_ptr 本身无法阻止违规保留可变别名。

工作流最终输出声明 `output_types`，输出声明 `InputTypes`，空列表表示通用类型。Start 先做类型兼容检查，运行时仍检查最终批次。业务内部步骤的类型关系由业务代码表达，核心不建立步骤拓扑。

历史 DataBatch 中 `source_plugin_id`、`producer_plugin_id` 等字段继续保留，继续标识采集来源与完整业务的最终生产者，避免无关修改数据身份字段名。运行时另外添加 `pipeline_id`、`session_id` 元信息；ILR v1 保留 records/stack_samples 结构，新增 metadata、sequence 与配置身份等可选字段供离线关联。revision 表示实际应用配置；session id 仅在当前进程内唯一，不是跨重启的持久化主键。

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

## API 3 → API 4：移除 Module 层

API 3 使用 Module 工厂返回 Workflow 回调对象，管理器额外创建 Pipeline 调度设施。API 4 将完整业务实现为 Pipeline 子类，调度机制移入私有 PipelineExecutor。配置和 C++ SDK 均有破坏性变更，旧动态库必须重编译。

| API 3 | API 4 |
| --- | --- |
| ModuleManager / ModuleRegistry | PipelineManager / PipelineRegistry |
| 工厂返回 shared_ptr<Workflow>、捕获 Context | 工厂返回 MakePipeline<具体子类>()，组件为子类成员 |
| Workflow::run | protected OnEvent；资源操作实现对应 OnStartResources 等钩子 |
| 宿主创建 Pipeline 并 BindWorkflow | 子类对象 Init；内部执行器由基类唯一持有，业务不绑定回调 |
| modules / outputs | pipelines / outputs |
| global.module_dirs | global.pipeline_dirs |
| engine.max_module_instances | engine.max_pipeline_instances |
| illuminator_module_describe / IlModuleDescriptor | illuminator_pipeline_describe / IlPipelineDescriptor，api_version=4 |
| create 返回 Workflow* | create 返回转换为基类的 Pipeline*，宿主先 Stop 再 destroy |
| WorkflowEvent / WorkflowProgress / WorkflowOutput | PipelineEvent / PipelineProgress / PipelineOutput |
| src/modules | src/pipelines；核心调度实现位于 core/engine/detail |
| CLI modules | CLI pipelines；run --source 的参数现在指定 Pipeline type |
| metadata.module_id | metadata.pipeline_id；session_id 与 ILR v1 文件结构保持 |

迁移配置时将 api_version 改为 4，modules 改为 pipelines，并迁移目录/实例上限字段。业务 type、config、outputs 的含义保持。配置加载器拒绝旧版和未知宿主字段，不静默猜测业务拓扑。离线读取历史 ILR 时，消费者若需要关联旧业务身份，可自行读取旧 metadata.module_id；新写出只产生 pipeline_id。

旧 API 1/2 Plugin 节点链同样不兼容：将 steps/sinks 中有业务顺序的采集、处理和聚合写入具体 Pipeline::OnEvent，只把最终写出放入 outputs。内部采集组件位于 collectors，处理工具位于 processing，输出位于 outputs，不再继承通用 Plugin。On-CPU 使用 config.symbolizer 子配置，不注册独立符号化实例。

### 所有权迁移检查

用 MakePipeline 创建内置对象；动态库按 SDK 返回 new 的基类指针并在库内 delete。不要再依赖基类析构调用虚钩子。最后一个所有者在管理/宿主线程释放，先完成 Stop、EndInput 和输出排空，再释放子类成员和动态库。显式 Stop 失败时保留实例重试；最终 deleter 安全优先，永久阻塞仍可能等待，资源清理返回失败会 terminate。

## 后续扩展约束

同一 Pipeline 并发前必须明确：共享状态归谁、结果怎样归并、失败是否取消其他任务、更新和停止如何等待所有在途任务。独立资源消费可以拆成多个 Pipeline 实例或业务专有异步边界；当前没有独立 Plugin 执行器。

新增前端先补管理查询与数据分析 API，不应让 UI 直接修改业务内部函数调用顺序。新增平台先实现 EventLoop 后端和真实采集 Pipeline，不将 Linux fd 假设渗入核心协议。
