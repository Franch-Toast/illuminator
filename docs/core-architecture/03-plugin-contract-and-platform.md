# 03 插件接口、扩展方式与跨平台

[返回总览](../core-architecture-redesign.md)。以下基于现有类提出扩展。

> 实施状态：`Reconfigure/Pause/Resume/CheckSupport`、插件类型与平台后端
> 已实现；示意接口与最终代码在细节上可能不同，以
> [实施状态](../implementation-status.md) 和源码为准。

## 1. 保留 Plugin 和四种子类

```mermaid
classDiagram
    Plugin <|-- SourcePlugin
    Plugin <|-- ProcessorPlugin
    Plugin <|-- AggregatorPlugin
    Plugin <|-- SinkPlugin
    SourcePlugin <|-- EbpfSourceBase
    SourcePlugin <|-- SystemCpuSource
    EbpfSourceBase <|-- OnCpuProfileSource
    SinkPlugin <|-- RecordingSink
```

继承关系与当前项目一致，AggregatorPlugin 继续直接继承 Plugin，不为改架构调整成另一种角色。普通 Source 与 EbpfSourceBase 使用相同的管理和配置接口。

Plugin 负责公共属性、生命周期、当前配置和内部串行调度。业务子类只实现自己的采集、转换、聚合或输出。PluginManager 通过 Plugin 的公共接口管理所有实例，不按业务类型写启停分支。

## 2. 尽量保留现有方法

| 类 | 保留的方法 | 需要补充或明确的部分 |
| --- | --- | --- |
| Plugin | Name / Version / Type、Init / Start / Stop | 公共 Reconfigure、Pause / Resume、能力检查与更新计划；私有队列/调度状态 |
| SourcePlugin | Collect、IntervalMs、OnBackpressure、QueryExtra | 可选事件采集、多批次采集；暂停接口与基类统一 |
| ProcessorPlugin | Process | 配置接口提升到基类，明确输入所有权和输出规则 |
| AggregatorPlugin | Add、Flush、FlushIntervalMs | Add 与 Flush 串行，停止前输出最后窗口 |
| SinkPlugin | Write、Flush | Write 与 Flush/Stop 不重叠，定义写入完成和耐久同步的区别 |
| EbpfSourceBase | skeleton/map/ring buffer 的公共封装 | 事件监听、内核过滤、资源准备、暂停 gate 与等待后释放 |

示意公共接口：

```cpp
class Plugin {
public:
    virtual ~Plugin() = default;

    virtual const char* Name() const = 0;
    virtual const char* Version() const = 0;
    virtual PluginType Type() const = 0;

    // 保留当前生命周期名称。
    virtual Status Init(const ConfigValue& config);
    virtual Status Start();
    virtual Status Stop();

    // 四类插件共同适用，不再由各子类重复定义。
    virtual Status Reconfigure(const ConfigValue& config);
    virtual Status Pause();
    virtual Status Resume();

    // 新增：检查真实平台能力，以及本次更新如何执行。
    virtual Status CheckSupport() const;
    virtual StatusOr<PluginUpdatePlan> PlanUpdate(
        const ConfigValue& desired_config) const;

private:
    // 队列、调度状态、在途任务、当前配置与资源记录。
    // 由 PluginManager / InfrastructureManager 调度，不暴露给外部调用方。
};
```

### 2.1 运行方式

每个插件在配置里声明运行方式，默认使用共享池：

| run_mode | 行为 | 适用 |
| --- | --- | --- |
| shared（默认） | 进入所属池的待处理队列，与其他插件共享线程 | 绝大多数插件 |
| dedicated | 自己的有界队列 + 一个固定线程；不进共享待处理队列 | 必须固定线程、优先级或亲和性的 SDK |
| process（后续） | 独立进程 | 不可信或可能崩溃的扩展 |

dedicated 的线程数、优先级、亲和性和栈大小记入 EngineConfig 总预算，不能因为配置了 dedicated 就绕过线程上限。dedicated 仍然只有一个业务方法在途，业务接口和 shared 完全相同。

PluginUpdatePlan 是说明更新方式的数据结构，包括在线更新、暂停后更新、重建插件或需要重启宿主，以及受影响实例、资源增量、可能间隙和失败恢复办法。它不是新的运行时组件。

PlanUpdate 若读取插件当前业务状态，也必须通过同一串行调度进入；const 不能替代并发保护。PluginRegistry 的静态说明可以直接读取，PluginManager 的状态查询使用独立发布的快照。

基类可以为无资源插件提供明确的空实现，如无资源的 Start/Stop。**不支持配置变更不能默认返回成功**：Reconfigure 默认返回 Unimplemented，由更新计划选择重建插件。不支持某个平台或动作也必须返回结构化错误，不能以 stub 启动后一直不产出数据。

PauseCollection / ResumeCollection 在迁移期转到 Pause / Resume；最终只保留一套公共暂停语义。现有 SDK 方法升级、private 调度成员和对象所有权变化需要正常编译/迁移，不承诺旧二进制 ABI 不变。

## 3. 生命周期沿用 Init → Start → Stop

| 阶段 | 插件做什么 | 管理器保证什么 |
| --- | --- | --- |
| 创建与能力检查 | 构造对象，检查权限、内核、原生接口等 | 不向外开放采集，不让不支持的实例假成功 |
| Init(config) | 严格解析并保存初始配置，建立必要状态 | 配置 schema 和交叉字段校验已通过 |
| Start() | 打开文件、建立探针/连接等运行资源 | 下游先就绪；Source 输入尚未开放，BPF gate 尚未开启 |
| Resume() / 正常工作 | 开放采集，执行 Collect/Process/Add/Write | 同实例业务方法互斥，所有任务受额度限制 |
| Pause() | 暂停采集；BPF 关闭 gate 等 | 停止新调度，等待已执行的方法返回，必要时排空旧数据 |
| Reconfigure(config) | 应用已校验的新配置 | 不与旧业务方法重叠，按计划完成暂停和等待 |
| Flush / Stop() | 输出剩余缓冲、释放文件和探针等资源 | 已处理相关队列，所有会访问资源的旧任务/回调结束 |

Init / Start / Stop / Reconfigure 都按 02 §3.4 的独占执行约定进入，不与业务方法并发。

管理器的 StartPlugin 操作包含上述完整启动过程，用户无需先 Start 再手动 Resume。保持 Source 输入关闭是启动过程的内部步骤；当前 eBPF Start 行为需相应调整，不能一边打开 gate 一边假设准备阶段没有采集副作用。

Init/Start/Stop 等可能阻塞的方法也不能在事件循环或管理线程上直接运行。按角色提交到 CollectPool / SinkPool，或受限后台线程池，整个调用期间保留插件独占执行权。ProcessPool 只执行短操作；完成通知回到管理器推进下一步。

部分配置需要预打开文件或构造新过滤表时，可以增加 Reconfigure 的可选准备辅助接口，例如 PrepareReconfigure / CancelReconfigure。简单插件不必实现；复杂插件要明确哪些副作用可恢复。不能因为保留了一个熟悉的方法名就承诺所有外部动作都原子生效。

## 4. 共享设施通过 InfrastructureManager 提供

插件通过注入的 InfrastructureManager 引用或受限访问方法使用共享设施，不自行创建线程，也不访问全局可变配置。

| 需求 | 使用方式 |
| --- | --- |
| 周期采集/刷新 | TimerWheel 注册定时任务，句柄记在插件的资源记录中 |
| 可读/异步完成通知 | EventLoop 注册跨平台监听，回调只投递事件 |
| 阻塞采集 | CollectPool，硬容量 TrySubmit |
| 短数据处理 | ProcessPool，插件按批执行 |
| 文件与存储写入 | SinkPool，同一 Sink 顺序执行 |
| 内存/在途/探针额度 | ResourceLimiter，在分配或提交前预留 |
| 运行指标 | InternalMetrics，热路径累计、定时汇总 |
| 数据输出 | Pipeline 按连接投递到下一个插件的 AsyncChannel |

插件只拿所需设施的受限访问权；即使注入了 InfrastructureManager，也不能绕过基类串行调度，把任意自身方法提交成并发任务。对外回调使用受控投递函数和对象引用，不使用插件裸指针。

## 5. 普通 Source 的扩展示例

一个普通插件仍可以直接继承 SourcePlugin：

```cpp
class SystemCpuSource final : public SourcePlugin {
public:
    const char* Name() const override { return "system_cpu"; }
    const char* Version() const override { return "1.0.0"; }

    Status Init(const ConfigValue& config) override;
    Status Start() override;
    Status Stop() override;
    uint32_t IntervalMs() const override;
    StatusOr<DataBatchPtr> Collect() override;
    Status Reconfigure(const ConfigValue& config) override;

private:
    // 采集周期、平台读取器、上一次 CPU 快照等。
};
```

Collect 继续可以更新上次快照，因为同一插件不会同时 Collect 或 Reconfigure；它在 CollectPool 中执行，不占 ProcessPool。后续若有昂贵读取，再拆成独立快照任务，完成后串行计算差值。无需先引入通用模板适配器才能写第一个插件。

跨平台共享 CPU 指标定义和 DataBatch schema，读取逻辑使用平台实现：Linux 读取 procfs，QNX 使用原生接口，Windows 使用系统计数接口，macOS 使用 Mach/系统接口，不在其他平台伪造 /proc/stat。

新增插件的步骤：定义配置和输出说明 → 继承对应子类 → 实现现有业务方法 → PluginRegistry 注册工厂和说明 → 补充 BUILD 与平台约束 → 完成契约验证。管理器、HTTP 路由不应增加业务名称判断。

## 6. EbpfSourceBase 的扩展

OnCpuProfileSource 继续继承当前 EbpfSourceBase。公共基类负责 BPF 程序、Map、Link、ring buffer 的寿命及内核能力检测；PluginManager 不直接操作具体探针。

```text
CheckSupport  检查 BPF/BTF、权限、helper、Map 和 probe 支持
Init          校验配置，记录过滤、采样率等参数
Start         预留并创建资源、加载探针，gate 保持关闭
Resume        下游就绪后开放 gate，注册周期快照或可读监听
Collect       读 Map 聚合结果，或非阻塞限量消费 ring buffer
Pause         关闭 gate、停止新触发，确认监听撤销
Flush/Stop    输出剩余结果；所有旧任务结束后 detach/free/close
```

事件采集可在 SourcePlugin 增加 `RegisterEvents` 与 `CollectAvailable` 等可选方法：前者登记监听，后者在可读通知后采集并返回多个 batch。名称和签名在 SDK 阶段冻结，定时型插件无需实现。

一个 Source 同时有 Map 快照和 ring buffer 时，两类触发分别产生结果，不能继续用“event_batch 非空就覆盖 map_result”的单返回值行为。可增加 CollectBatches 辅助接口，现有 Collect 自动适配为一个 batch；不同 schema 通过命名输出区分。

### 采集成本与内核过滤

CPU profiling 优先在内核按 stack id / PID 聚合，确实需要原始事件的 tracing 才流式输出。PID 白名单在内核热路径尽早过滤，不能靠前端隐藏无关记录来降低采集成本。过滤自身仍有成本，不宣称绝对零开销。

PID 要结合启动时间或等价稳定身份识别，处理复用；仅有数字 PID 的内核实现应说明竞态。ring buffer 回调的样本在回调退出前复制到自有 DataBatch/Arena，不能把借用指针跨线程排队。

### 消费与快照边界

限量消费依赖实际 libbpf 版本。若只有无上限 consume 接口，需验证持续满 ring 时的执行时长并给出兼容办法，不把它放进短任务池后忽略饥饿风险。

读 Map 再 clear 会丢掉并发更新；遍历和 lookup_and_delete 也不是全窗口原子快照。按插件选择累计值差分、双 Map、内核版本标记或暂停后读取，并说明精度和缺口。

双缓冲过滤表也不能自动终止所有 CPU 上已经开始的 probe。严格切换需相应内核协议；否则记录近似切换区间和实际版本，不把用户态一次切换宣传成全系统原子更新。

## 7. 跨平台分层

```text
Plugin / Pipeline / PluginManager / ThreadPool / AsyncChannel / DataBatch
                             ↓
InfrastructureManager：TimerWheel / EventLoop / 平台访问接口
                             ↓
Linux 实现 | QNX 实现 | Windows 实现 | macOS 实现
                             ↓
可选能力：Linux eBPF / 原生追踪 / 其他平台采集
```

EventLoop 使用薄平台封装（见 7.2）；TimerWheel 可以基于相同事件线程工作。fd/句柄的注册和关闭都在所属线程执行，并等待关闭完成后释放内存。

业务采集与写入仍使用受硬容量约束的 CollectPool/SinkPool；若平台 API 或第三方库另用内部线程池，需统计隐含线程和任务，不能遗漏在进程预算之外。

| 能力 | Linux | QNX | Windows | macOS |
| --- | --- | --- | --- | --- |
| 公共插件管理/线程池/配置 | 首批实现与验证 | 后续适配 | 后续适配 | 后续适配 |
| EventLoop 后端 | epoll（已确认，Linux 先行） | poll（后续） | IOCP（后续） | kqueue（后续） |
| 系统/进程采集 | procfs/系统接口 | 原生接口 | 系统计数与进程接口 | Mach/系统接口 |
| 内置热插拔/录制 | 同一管理协议与数据语义 | 同左 | 同左 | 同左 |
| EbpfSourceBase | 按内核/权限可用 | 明确不可用 | 首期不提供 | 不提供 |
| 高级原生追踪 | perf/eBPF 按需 | 原生 trace 预留 | ETW 预留 | 原生 tracing 预留 |
| 后续动态模块 | .so | .so | .dll | .dylib |

四平台兼容指公共行为一致，不要求采集机制完全相同。原生高级追踪仍是独立开发任务，不能凭接口预留声称已有 ETW 或 QNX SAT 插件。

### 7.1 QNX 与工具链

QNX 目标工具链使用 **C++17**。核心代码统一按 C++17 编写，不使用 coroutine、concepts、designated initializers 等 C++20-only 特性；Linux 构建同样以 C++17 验证，避免平台之间出现语言特性分叉。QNX 7.1/8.0、CPU 架构、编译器和标准库的具体版本仍需目标设备确认；已有 QNX 源码路径不代表工具链已经生产可用。

### 7.2 EventLoop 选型（已确认：薄平台封装）

**决策：采用薄平台封装。** 主要平台是 Linux，当前开发和验证也全部在 Linux；先完成 Linux 后端，QNX/macOS/Windows 按同一接口后续适配。libuv 保留为对比和 Windows 备选，不作为核心依赖。

**方案 A：薄平台封装。** 定义一个很小的 EventLoop 接口（注册/撤销 fd 监听、添加/取消定时器、跨线程投递、运行/停止），每个平台各自实现：Linux 用 epoll + eventfd + timerfd，QNX 用 poll + 管道唤醒 + 定时堆，macOS 用 kqueue，Windows 用 IOCP。

**方案 B：libuv 统一后端。** EventLoop 内部封装 `uv_loop_t`，用 `uv_poll` 监听 fd、`uv_timer` 定时、`uv_async` 跨线程唤醒。

| 维度 | 薄平台封装 | libuv |
| --- | --- | --- |
| 依赖 | 无新增第三方 | 新增 libuv，需要版本、构建和许可证核对 |
| 线程预算 | 完全可控 | 文件/DNS 异步会使用 libuv 内部线程池，需计入或避免 |
| QNX | poll 可用，需目标验证 | 有 QNX 移植但不是 Tier 1，需目标验证 |
| Windows 完成语义 | 可用 IOCP 实现 | `uv_poll` 主要覆盖 socket/pipe；文件操作走内部线程池，不是通用 IOCP |
| eBPF ring buffer | 直接 `epoll_ctl` 注册 `ring_buffer__epoll_fd()` | 需验证 `uv_poll` 对该 fd 的行为 |
| 定时器 | 复用现有 TimerWheel/最小堆 | `uv_timer` 成熟，但精度为毫秒 |
| 关闭与资源寿命 | 自己定义，透明但需覆盖边界 | 有成熟规则，但所有 handle 操作必须在 loop 线程 |
| 开发/维护 | 四套实现，IOCP 工作量大 | 接入较快，后续依赖上游维护 |
| 车端/RT | 无隐藏线程，便于预算和审计 | 需额外核对内部线程和调度行为 |

Linux 先做：

1. 定义 EventLoop 接口（Watch/Unwatch、AddTimer/CancelTimer、Post、Run/Stop）；
2. 用 epoll + eventfd + timerfd 实现，复用现有 TimerWheel 的等待逻辑；
3. eBPF 用 `ring_buffer__epoll_fd()` 直接注册；
4. 覆盖定时、取消、跨线程唤醒、撤销/关闭竞态测试。

其他平台后续按同一接口实现：QNX 用 poll，macOS 用 kqueue，Windows 用 IOCP。Windows 如需缩短交付时间，可以在该平台内部使用 libuv，但不改变核心接口。

热路径不依赖未验证的 TLS 初始化或独立 libpthread 假设。线程命名、路径、进程统计和时钟通过平台实现处理。通用公开头不包含 Linux/BPF/Windows 原生头，Bazel 按 platform/toolchain 拆依赖，不能让 core/engine 默认链接 libbpf。

## 8. 动态库沿用 PluginRegistry / PluginManager / SoLoader

内置类型仍在 PluginRegistry 注册，PluginManager 仍负责发现和加载。SoLoader 目前只针对 .so；未来可在相同加载层内增加 .dll/.dylib 平台实现，无需增加另一套插件管理器。

当前 extern "C" 工厂返回 C++ 对象，只能作为固定工具链 C++ SDK。后续需要跨工具链时，为现有 IlPluginDescriptor 设计**显式版本化的新入口/函数表**，不可直接改变旧结构布局却保留原 API 版本。

新二进制边界使用 opaque handle、固定宽度字段、明确的字节数据寿命、由插件 destroy 销毁对象。不能跨边界传 STL、C++ 异常或依赖虚表布局。

SoLoader 保存的动态库共享句柄必须覆盖注册工厂、插件对象、在途任务、回调，以及使用库内析构函数/解码器的数据对象。所有这些引用结束且没有线程/TLS 析构风险后，才考虑关闭库。首期实例可移除，库代码保持加载到宿主退出，是更容易保证正确的策略。

不可信代码或不可约束的阻塞插件走独立进程，仍使用相同配置和状态说明；进程隔离、WASM 和可靠卸载都不能以占位接口冒充已经实现。
