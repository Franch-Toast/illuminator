# 03 Pipeline 继承契约、组件复用与平台边界

[架构总览](../core-architecture-redesign.md)。公共基类为 `src/core/engine/pipeline.h`，事件协议为 `pipeline_event.h`，SDK 为 `src/pipelines/api/pipeline_api.h`。

## 一个子类就是一个完整业务流

Pipeline 子类直接拥有采集器、处理工具、聚合窗口与缓存，在 `OnEvent` 中按顺序调用它们。PipelineManager 通过 PipelineRegistry 创建子类实例，为实例初始化配置、挂接输出、设置共享池和事件循环，再统一启停。不存在 Module 或额外的公开 Workflow 对象。

基类内部用唯一 `PipelineExecutor` 封装调度；detail 中的 ExecutorCallbacks 只是将虚钩子接到执行设施的内部适配表，业务不得使用它定义新类型。普通 helper 可以是类或函数，也可以复用于多个业务类型；每个实例自己的可变状态必须独立。

| 业务类型 | 具体子类 | 成员与顺序 |
| --- | --- | --- |
| system_cpu / memory / disk / network、process_cpu | SystemCpuPipeline 等五个子类 | MetricPipeline 模板复用资源钩子，直接调用 Collector::Collect |
| on_cpu_profile | OnCpuProfilePipeline | OnCpuProfileSource 采样/差分 → 保存进度 → StackSymbolizerProcessor 符号化 → 发布 |

Source/Processor 类名仅描述普通组件职责，不是宿主调度角色。新增业务可以有任意多个普通处理步骤，不受固定 Processor/Aggregator 链长度限制。

## 公共控制与受保护钩子

公共 `Init / Start / Pause / Resume / Reconfigure / Stop`、输出和设施配置方法都是 final，子类不能覆盖以绕过顺序与排空。设施应在 Init 成功后、Start 前设置；管理面串行调用生命周期，数据生产者可以并发 Trigger。

| 钩子 | 职责与默认行为 |
| --- | --- |
| `Describe()`（公共纯虚） | 返回类型名、版本、描述与最终输出类型；必须是稳定、无副作用的描述 |
| `OnInit(config)` | 解析校验业务配置；默认成功，不开始生产或建立后台线程 |
| `OnCheckSupport()` | 检查平台/能力；默认成功 |
| `OnStartResources()` | 启用资源；默认成功；失败后也可能被调用 Stop 做部分资源清理 |
| `OnPauseProduction()` | 静默采样，保留最终窗口可读取的资源；默认成功 |
| `OnResumeProduction()` | 恢复采样；默认成功 |
| `OnStopResources()` | 排空后释放资源；默认成功；失败必须允许重试 |
| `OnReconfigure(config)` | 静默点更新，先完整验证再提交；默认 kRequiresRestart |
| `OnEvent(event, progress, output)`（纯虚） | 处理一个事件或继续同一事件；普通函数调用表达业务顺序 |
| `OnTriggers()` | 声明定时/Flush/fd 触发器；默认空，fd 在资源启动后获取 |
| `OnResourceInfo()` | 静默点返回资源诊断信息，由管理器缓存；默认空 |

无资源的业务只需实现 Describe 和 OnEvent。`Init` 成功后不能重复初始化；更换不支持热更新的配置应先停止宿主，再 ApplyConfig 创建新对象。构造与 OnInit 失败时只能留下可由普通成员析构回收的状态，不得提前启用需要 OnStop 的生产资源。

## 最小业务示例

```cpp
#include "core/engine/pipeline.h"
#include "pipelines/infra/pipeline_registry.h"
using namespace illuminator;

class CounterPipeline final : public Pipeline {
 public:
    PipelineDescription Describe() const override {
        return {"counter", "1", "周期计数", {DataBatch::Type::kMetrics}};
    }
 protected:
    std::vector<PipelineTrigger> OnTriggers() const override {
        return {{PipelineEventKind::kTimer, std::chrono::milliseconds(1000), -1, 0}};
    }
    Status OnEvent(const PipelineEvent& e, PipelineProgress&, PipelineOutput& out) override {
        if (e.kind != PipelineEventKind::kTimer) return Status::Ok();
        auto batch = std::make_shared<DataBatch>(DataBatch::Type::kMetrics);
        auto& record = batch->AddRecord();
        record.timestamp = NowTimestamp();
        record.SetField(batch->InternString("value"), ++counter_);
        return out.Emit(std::move(batch));
    }
 private:
    int64_t counter_ = 0; // 仅由本实例的串行事件访问。
};

void RegisterCounter() {
    PipelineRegistry::Instance().Register("counter", [] {
        return MakePipeline<CounterPipeline>();
    });
}
```

工厂每次返回新对象，不能把已经 Init 的实例再次提供给另一个配置。管理器拒绝同一配置内复用 Pipeline 或 Output 指针；可变 helper 的独立性由业务自己保证。每个 Pipeline 至少有一个输出，触发器同种事件的 id 在实例内唯一，定时周期必须为正。

## 生命周期与销毁安全

C++ 先析构子类成员、再进入基类析构。若只在 `Pipeline::~Pipeline()` 中 Stop，在途 OnEvent 或 OnStopResources 就可能访问已释放的采样器与缓存。因此统一使用 `MakePipeline<T>`：最后一个 shared_ptr 在管理/所有者线程释放时，自定义 deleter 先执行 `Stop(milliseconds::max())`，成功后才进入具体析构。

正常运行中优先显式 Stop，并处理错误。5 秒默认超时只约束排空等待，失败保留对象、池和资源供重试。最终 deleter 无法返回失败，因此无限等待安全排空；清理仍返回失败则 terminate，禁止继续释放仍在使用的对象。基类析构只检查未停止资源，不调用子类虚方法。

不要在所属事件或输出回调中释放最后一个 Pipeline 所有者或同步 Stop 自己，这会等待当前调用结束。也不要使用普通 make_shared 替代所有权入口；栈对象和自定义所有权必须自行保证具体析构前 Stop 成功。共享上下文不得借用短生命周期对象。

## 业务游标与最终窗口

`PipelineProgress.stage`、`batch`、`phase` 由业务解释。`Yield()` 表示当前事件尚未完成，下次继续同一事件；同一 worker 预算允许时可以立即继续，预算用尽才重新排队。不能假定 Yield 必然换线程或已经处理完事件。

On-CPU 的 stage 0 读取累计 map 并计算差分，stage 1 符号化并发布，续跑不重复采样。单段长循环仍需自己拆分，预算不能中断任意函数。phase 只供诊断，不是可独立启停的节点。

Flush/EndInput 同样有序。聚合业务应先 Emit 最终窗口，再完成事件；执行器随后将输出 Flush 排在数据之后。On-CPU 在采样 gate 暂停后处理 EndInput，允许最终读取后端，随后才释放 perf/BPF 资源。

## Output 和动态库

Output 保留 Init、Start、Write、Flush、Stop 和可选资源能力。写出通过 SinkPool；业务窗口聚合在 OnEvent 内，folded 输出内部的聚合仅用于最终文本格式整理。

API 4 库导出 `illuminator_pipeline_describe()`，返回 `IlPipelineDescriptor`；create 返回已转换为基类指针的 `Pipeline*`，例如 `return static_cast<Pipeline*>(new MyPipeline);`。destroy 在库内 delete Pipeline 指针。**不要**把 MakePipeline 创建的 shared_ptr 裸指针交给 SDK 工厂。

宿主的 shared_ptr deleter 先排空再调用 destroy，并持有 library token 到具体析构完成。注册工厂也持有 token，防止库提前 dlclose。SDK 使用带版本的 C++ 对象，需要兼容编译器、标准库与头文件，不是跨语言稳定 C ABI。API 1/2/3 库的旧符号或不兼容版本明确拒绝，必须重编译。

## 平台能力

核心事件协议不包含 Linux 原生类型；Linux 实现使用 epoll。真实采集仍依赖 `/proc` 或 eBPF，QNX EventLoop 后端与采集业务尚未实现。

默认 On-CPU 后端返回 unavailable，`--config=ebpf` 才选择 libbpf 后端。能力与权限失败必须上报，不能把无数据当作成功。非特权 fake 测试和 skeleton 构建不证明真实 attach 可用。
