# 05 DataBatch、性能预算与实施验收

[返回总览](../core-architecture-redesign.md)。本篇沿用当前数据类、自观测类和目录，说明如何逐步实施与验证。性能阈值仍是候选目标。

> 实施状态：DataBatch 元数据、`RetainedBytes`、Arena 容量与字节预算已实现；
> 完整 schema 注册、ResourceLimiter 准入、目标设备性能验收仍属后续项，见
> [实施状态](../implementation-status.md)。

## 1. 扩展 DataBatch，不另建一套数据对象

继续采用 DataBatch + Arena，内部按批次传递，不先转为 JSON。扩充 DataBatch 的元数据，必要时用其内部有类型结构保存：

```text
DataBatch 的批次信息：
  stream_id、source_plugin_id、source_instance_version
  producer_plugin_id、producer_config_revision
  source_config_revision、pipeline_version
  schema_id、schema_version、数据种类
  sequence、来源序号范围
  单调时间范围、系统时间锚点、时钟标识
  记录数、保留字节、质量/丢失标记
```

PluginRegistry 保存插件输入输出的 schema 定义与版本，Pipeline 在连接前校验兼容性。schema 的具体校验和编码可以拆辅助实现，不需要让插件作者学习另一套注册器。

Source 给入口数据分配序号；Processor 分裂/合并批次时，输出流分配自己的序号并保留来源信息。跨源汇总记录有限的来源集合，不伪造全局 Source 序号。配置版本标识实际产生/转换数据的配置，需要时保留处理链版本。

同一插件 ID 被替换后，instance_version 改变，客户端不能把新流当成旧流连续。过滤、降采样和丢失分别记录，不能只凭序号跳变判断采集丢失。

时延使用单调时钟；历史查询使用系统时间与校准锚点。记录设备启动和时钟域，处理时间跳变、睡眠和重启，不直接比较不同 OS 的单调时间。

面向 JavaScript 的 JSON，64 位纳秒时间、序号或计数超过安全整数范围时使用十进制字符串或明确的编码，不经 double 静默损失精度。

### 数据类型与所有权

Record / StackSample 是当前起点。metrics、profile、trace、log 需要各自真实的数据定义，只增加 Type 枚举不代表已经支持对应载荷。可扩展结构化 batch 或带 encoding 的自有字节数据，schema、解码和最大尺寸必须明确。

构造阶段独占填充 DataBatch，发布后只读共享。Processor 修改时创建新 batch，或由 Pipeline 在可证明独占时提供可写对象，不随意 const_cast。高频固定数据可以后续优化布局，不首期引入多套通用容器。

Arena 内 string_view 的寿命由所有引用它的 batch 覆盖；共享 Arena 仍有数据在用时不能 Clear / Reset。池化回收以全部引用结束为准，不以出队为准。来自动态库的析构器/解码器还需要持有 SoLoader 的库共享句柄。

## 2. ResourceLimiter 从检查扩展为准入

当前 Arena 构造立即申请 64KiB。4096 个各自持有默认 Arena 的驻留 batch，仅 Arena 容量约 256MiB，尚未计入容器和队列。因此不能只按条目数或有效 payload 长度限制内存。

```text
管理内存上限 >= 插件状态 + 队列 + 保留的 DataBatch
             + 后台任务输入/结果 + 聚合状态 + 前端缓存
             + 新旧配置准备资源 + 控制/完成通知预留

进程实际内存 = 上述实占 + 分配器开销 + 线程栈
             + 第三方库 + 未通过预算分配的插件内存 + 其他开销

外部资源 = BPF Map/ring buffer + 内核对象 + 页缓存等
```

ResourceLimiter 只能硬限制经其预留的资源；进程内插件直接 malloc、第三方缓存和内核资源不能自动包含在其中。RSS 检查作为补充，整个进程/系统的硬限制需要 OS 机制或进程隔离。

具体规则：

- DataBatch/Arena 分配和扩容前取额度，按实际容量记账；预算失败返回错误。
- 提交后台任务前预留队列、在途数和最大结果容量，不先无界分配再检查。
- 共享 batch 实际内存计一次，各目的地另扣自己的保留额度，防止慢消费者长期占住大对象。
- 聚合键、堆栈深度、符号缓存、PID/线程数和标签种类都有上限与淘汰/拒绝策略。
- 准备更新时计算新旧对象/Map 共存的峰值；清理失败的旧资源继续占额度。
- 空闲插件不默认分配大通道或大 Arena，评估小容量起步、懒分配和安全复用。
- 定时器、监听、文件、连接、BPF Link/Map、磁盘、订阅和并发操作同样需要额度。

InfrastructureManager 管理总体额度，PluginManager 在创建/更新时检查，AsyncChannel / ThreadPool / Arena 在实际使用时原子预留。只有配置检查或定期报警不能称为硬上限。

## 3. 性能改进顺序

1. 采集端减量：尽早过滤、内核聚合、控制采样率，基础监控和昂贵追踪独立启停。
2. 共享线程：Plugin 空闲不占线程，Pipeline 不创建 ProcessThread。
3. 隔离阻塞：CollectPool 做采集，SinkPool 做写入，ProcessPool 不等待慢 I/O。
4. 批量执行：限制最大 batch 与刷新延迟，不逐 record 分配、调度和序列化。
5. 控制尾延迟：按插件轮转，每次有限处理，限制在途数并使用背压滞回。
6. 短 Processor 融合：在 P1 实现，只对单上游、无阻塞、无独立触发器的相邻 Processor 启用；不满足条件时保持逐级队列。
7. 有基准证据后优化内存布局、线程亲和性或队列分片。

InternalMetrics 在热路径累计原子/分片计数，定时汇总，避免每条事件拼接指标名和全局加锁。错误/过载日志限频，报告抑制数量，不让 drop 日志成为瓶颈。

指标名固定，标签种类受限，不将无限 PID/实例名称拼接成无限指标。细粒度实例统计可以通过状态查询提供。

## 4. 生产自观测

| 现有组件/范围 | 至少暴露的内容 |
| --- | --- |
| InfrastructureManager / ThreadPool | 实际线程、忙碌率、队列/在途数、排队字节、关闭状态 |
| Plugin / AsyncChannel | 数据条目/字节、方法执行和排队时长、在途任务、状态、配置版本 |
| TimerWheel / EventLoop | 定时合并/遗漏、重复可读抑制、监听重新启用/撤销失败、过期通知 |
| ResourceLimiter | 已用/预留内存、实例、文件/探针额度、RSS 与资源拒绝 |
| Pipeline | 输入/处理/输出数、各阶段错误、过滤/采样/丢失及缺口 |
| SinkPlugin | 缓冲/已写入/已同步/已确认、Flush 时长、磁盘与轮转状态 |
| PluginManager | 更新阶段、耗时、失败恢复、清理残留、期望与实际版本差距 |
| EbpfSourceBase | Map 用量、ring/perf lost、采样率、过滤/截断、一致性模式 |
| 前端订阅 | 客户端数、发送队列、降采样、丢失和断连/重连情况 |

延迟采用有界直方图，报告 p50/p95/p99/max、负载和测量区间。内核、采集入口、应用队列和客户端丢失分别计数，不能全部混入 ErrorCount。

生命周期正常运行不代表数据质量良好，health 可以因持续丢失而降级。进程存活与能否继续接受操作分开表达。

## 5. 保留 RecordingSink 与 StorageBackend 的边界

RecordingSink 负责顺序录制和会话，StorageBackend 负责数据库等存储。后续 StorageSink 可以作为普通 SinkPlugin 调用 SQLite；查询通过只读存储接口完成，PluginManager 只做登记、权限和转交，不持有供 UI 直接操作的数据库连接。

保留 .ilr v1 兼容 reader，新增 schema、缺口、配置版本等信息时明确格式版本或扩展规则，不直接改变旧字段含义。首期可继续 batch NDJSON，二进制格式不是调度重构的前提。

录制需明确文件头、设备/时间/配置身份、部分写入边界、轮转、磁盘配额、关闭校验和截断恢复。ofstream.flush 不等于耐久同步；文件达到上限后应轮转或明确报告录制停止，不能静默 Stop/Ok。

| 模式 | 承诺 |
| --- | --- |
| 尽力实时/UI | 允许丢弃，明确缺口，不拖慢必要输出 |
| 有界缓冲录制 | 进程存活且输出可用时排空；崩溃可能丢内存数据 |
| 持久化至少一次导出 | 需要有界 WAL、确认、重试、稳定事件 ID 和去重；首期可不实现 |
| 通用 exactly-once | 不承诺，探针和外部 Sink 不具备普遍事务条件 |

WAL 也恢复不了尚未进入用户态或内核已丢弃的事件。历史查询限制时间范围、返回量和并发，不占采集/处理线程跑全表扫描。实时与回放复用 DataBatch schema 和对外数据帧定义。

## 6. 保留现有目录，按需要补充实现

```text
src/core/common/
  config.h、data_batch.h、status.h 等，继续使用
src/core/engine/
  pipeline.h、async_channel.h、infrastructure_manager.h
  timer_wheel.h、self_observability.h
  event_loop.h 与实现：新增跨平台事件监听
src/core/threading/
  thread_pool.h：增加容量、拒绝、关闭、完成通知
src/core/memory/
  arena.h：增加预算记账，评估小批分配
src/core/platform/：按需新增平台实现文件
  linux/、qnx/、windows/、macos/
src/plugin/api/
  plugin_api.h、source_plugin.h、processor_plugin.h
  aggregator_plugin.h、sink_plugin.h、ebpf_source_base.h
src/plugin/infra/
  plugin_manager.h 及拆出的配置/操作实现文件
  plugin_registry.h、so_loader.h、builtin_plugins.*
src/plugin/sources/、processors/、aggregators/、sinks/
  业务插件；不存在的分类目录按实现需要补充
src/ebpf_common/：Linux 专用能力，继续保留
src/storage/：StorageBackend / StorageFactory / SQLite，继续保留
src/cli/：使用 PluginManager，不直接拼接采集停止协议
src/server/：后续 HTTP/SSE/WebSocket 协议适配
```

优先在现有文件内落实职责，文件过大再拆实现，不做与功能无关的全目录搬迁。Plugin 的私有执行信息可用内部结构隐藏，不新增公开包装对象。

构建依赖必须拆清：Plugin API 需要的 AsyncChannel 可独立为只依赖基础数据的 target，仍保留原路径；不能因为 Plugin 增加队列就让 plugin/api 依赖整个 core/engine，再反向循环依赖。

core/engine 只依赖 plugin/api，不依赖 plugin/infra；PluginManager 可以依赖 engine 组织流程。BPF target 只给 EbpfSourceBase/Linux 实现使用，通用 core 不强制链接 libbpf。新增插件同时登记 BUILD 和 PluginRegistry，防止链接裁剪造成未注册。

## 7. 迁移阶段与完成标准

| 阶段 | 在哪些现有类上修改 | 完成标准 |
| --- | --- | --- |
| P0 契约与基线 | 核对 Plugin/Pipeline 生命周期、配置和设备矩阵 | 旧 CLI 线程/延迟/内存/录制基线可复现；核心在 C++17 下编译通过；接口草案可评审 |
| P1 共享调度 | Plugin 内部状态、ThreadPool 硬容量、InfrastructureManager 增加 ProcessPool、AsyncChannel 通知、EventLoop（Linux epoll/eventfd/timerfd）、短 Processor 融合 | Linux 上合成采集→处理→录制闭环；无每 Pipeline 线程；短 Processor 融合通过等价性验证；§8 调度器专项用例通过；README 架构图与构建参数同步更新 |
| P2 安全启停 | PluginManager / Pipeline 统一顺序与等待，Sink 串行，资源寿命绑定 | 采集/写入并发停机、移除、失败清理确定性验证通过 |
| P3 其他平台 | QNX/macOS/Windows 的 EventLoop 与平台读取、Bazel toolchain | 各平台单独验证后发布对应兼容声明，不作为 Linux P1/P2 的门槛 |
| P4 配置与热插拔 | PluginRegistry 配置说明，PluginManager 更新计划、版本、操作日志 | CLI 统一接口启停/修改/删除，失败结果真实，旧广播更新可删 |
| P5 eBPF 接入 | EbpfSourceBase 事件采集、多批输出、内核过滤、Map/Link 计数 | Linux 真机 attach/更新/stop、权限失败、lost 和快照验证 |
| P6 前端入口 | server 协议转换，PluginManager 查询/订阅登记，StreamSink | UI 控制同一实例状态，慢客户端与录制隔离 |
| P7 后续扩展 | SoLoader 新二进制协议、独立进程插件、原生高级追踪、可靠输出 | 各能力独立验证，不影响现有插件公共模型 |

阶段表示依赖顺序，不表示已实施状态或交付日期。Linux 是当前开发和验证平台，也是 P1/P2 的完成标准；QNX/macOS/Windows 按同一接口后续适配，不能只留接口就声称支持。

C++17 审计已完成：测试与宏中的 designated initializers 已替换，Bazel 参数已从 `-std=c++2a` 切到 `-std=c++17`，Linux 全量构建/测试通过；QNX 工具链仍需目标设备验证。

首期直接把现有 Collect 放到 CollectPool 并保留实例独占调用，迁移成本较低；需要更高并发的插件再拆独立快照任务。现有同步方法不是问题本身，问题是没有统一保护它们的调用顺序和资源寿命。

过渡中同一插件只能由一种调度路径驱动，不能同时运行旧定时器和新事件登记。最终删除 ProcessLoop/process_thread_、无界 Submit、控制入口裸指针和广播 Reconfigure，但保留并改进 Pipeline、PluginManager 等现有类。

## 8. 正确性验收

实施时用可控锁存器、模拟时钟和显式完成通知验证时序，不靠大量 sleep 碰概率。本轮只定义验证方案，不新增或运行测试代码。

| 场景 | 必须成立 |
| --- | --- |
| 插件刚处理完时收到新事件 | 不丢唤醒，不重复调度同一实例 |
| 同一插件并发收到多个事件 | 任一时刻只有一个业务方法执行，待处理队列中最多一条 |
| 池满或输出满 | 进入 Waiting，不占线程、不忙转；容量释放后回到 Ready |
| 高频插件持续有活 | 低频插件的等待有上界，不被无限推迟 |
| 业务方法抛出异常 | 记录失败、状态复位，后续任务仍可执行 |
| 同一插件多个输入 | 各输入内部有序，输入之间轮转，不互相饿死 |
| dedicated 插件 | 固定线程、不进共享队列，仍只有一个业务方法在途 |
| Collect/Write 执行中更新或 Stop | 等当前调用结束，不并发进入或提前关闭资源 |
| 数据队列满且大量控制请求 | 完成通知可靠，已接受控制不丢，额外请求明确拒绝 |
| 采集慢于周期 | 不重叠采集，定时通知合并并计数 |
| Submit 与线程池关闭并发 | 已接受任务完成或明确取消，其他返回 Closing |
| 顺序编号批次写入 Sink | 接收顺序与副作用完成顺序一致，Flush/Stop 不交叠 |
| 删除时任务已排队但尚未执行 | 与正在执行任务一样纳入等待，不遗漏 |
| 定时器/监听撤销与事件并发 | 旧实例版本事件无新业务效果，资源正确归还 |
| EventLoop 定时与唤醒 | 到期、取消、跨线程唤醒不丢不重，停止后不再回调 |
| EventLoop 撤销与关闭 | 撤销后无回调访问已释放资源，fd 关闭无悬空访问 |
| 嵌套数组/联合类型/非法字段更新 | 严格校验、错误带路径，不宽松转型或假成功 |
| 两客户端从同版本修改 | 只有一个成功，另一个得到版本冲突 |
| 准备/应用/恢复分别失败 | 实际资源与生效状态一致，部分恢复不报完整成功 |
| 分支/共享实例/多输入 | 所有相关旧数据与在途输出完成后才能修改或删除 |
| 无法取消的阻塞超时 | 隔离并保留资源，不无限补建线程 |
| 新旧资源峰值超额 | 破坏旧状态前拒绝，或明确选择先停旧再准备 |
| 慢客户端、断网、游标过期 | 有界队列、缺口/reset，不无限反压采集 |
| 内存/磁盘/句柄耗尽 | 受控失败，状态可定位，无持续资源泄漏 |
| 记录配置前后崩溃 | 重启检查未完成操作，不把中断变成成功 |
| ring 满、PID 复用、Map 并发读清 | 丢失与一致性模式真实可观察 |
| 各平台时钟、路径、关闭 | 同服务语义，能力拒绝准确，无 Linux 头泄漏 |

在支持的平台使用 ASAN/TSAN/UBSAN，结合目标设备压力测试。Linux sanitizer 通过不等于 QNX/Windows 已验证；不支持的目标需要对应替代和实际集成结果。

## 9. 性能对照实验

旧模型与新模型使用同 CPU 配额、工具链/优化、输入、batch、Sink、有效记录数和时长。分别测计数 Sink 和实际录制，避免无 I/O 基准掩盖瓶颈。

| 实验 | 负载与观察 | 候选标准 |
| --- | --- | --- |
| 空闲伸缩 | 1/10/100/1000 插件，测试单独提高实例额度 | 线程数不随插件增长，无每插件定期空转；内存增长可解释 |
| 常规采集 | 多个 1Hz 系统/进程采集，典型 PID/线程规模 | CPU/RSS/I/O 满足确认的设备预算，排队 p99 不持续恶化 |
| 稳态到过载 | 固定输入逐步到饱和前后 | 同时报告接受/处理/输出/丢弃，不用高丢弃伪造低延迟 |
| 公平性 | 高频 profile + 低频指标 + 慢写 | 无饥饿；候选轻量处理等待 p99 <5ms，需固定平台/负载确认 |
| 全异步 vs 融合 | 短 Processor 链路，比较每级入队与相邻 Processor 合并处理 | P1 融合前后的吞吐/延迟/CPU 对比，确认收益且语义等价 |
| 背压与内存 | 持续过量、大 batch、多输出 | 管理内存不突破额度，RSS 稳定余量可解释，丢失分层可见 |
| 反复热更新 | 满载修改过滤/窗口、启停/移除 Sink ≥1000 次 | 无悬空访问、乱序和回调残留，资源回到合理基线 |
| 可视化体验 | 常规启停和状态/数据推送 | 候选指标刷新 <1s，操作按各步骤分别报告耗时 |
| 长稳 | 目标设备常规模式 ≥24h，发布前更长验证 | 无无界队列和资源持续增长，可控制、可停止 |
| 故障负载 | 磁盘满、设备断开、异常、挂死 SDK | 受控降级、隔离或按策略重启，无无限线程恢复 |

1000 空闲插件只证明调度伸缩，不代表允许 1000 个昂贵探针。CPU 开销分别报告单核等效占用、整机占用和被监控业务变化，明确归一化。

报告包括 p50/p95/p99/max、线程/上下文切换、RSS/虚拟栈保留、batch 尺寸、有效速率、丢弃率、时长、硬件/内核/工具链和配置。虚拟栈保留不等于驻留内存，不能把减少线程数直接乘默认栈大小当成 RSS 收益。

## 10. 对原始需求的交付检查

| 需求 | 由哪些现有类落实 | 需要的结果 |
| --- | --- | --- |
| 统一、跨平台、普通/eBPF 一致 | Plugin、InfrastructureManager、EbpfSourceBase | Linux 先闭环，其他平台后续适配；Linux 真探针共用管理接口 |
| 基类/子类扩展 | Plugin 与四类子类、PluginRegistry | 新业务不修改核心管理分支即可接入 |
| 灵活配置与热插拔 | ConfigValue、PluginManager、Pipeline | 嵌套更新、重建、删除、失败恢复、并发操作验收 |
| 可视化接口 | PluginManager、Pipeline 输出、StorageBackend | 前端展示实际生效状态，慢客户端隔离 |
| 性能与生产质量 | ThreadPool、AsyncChannel、ResourceLimiter、InternalMetrics | 固定线程、有界资源、基准/压力/长稳结果 |

先评审类职责、Plugin 串行执行和 Reconfigure 的调用前提，再冻结接口进入实现。类名和业务方法尽量延续当前项目，正确性条件则通过管理器和基础设施统一落实。
