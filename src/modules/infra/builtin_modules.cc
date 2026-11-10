// ============================================================================
// 内置业务编排。只有这里理解 collect → symbolize 等业务顺序；核心引擎
// 不识别采集器类型，也不构造通用处理节点图。组件由共享上下文持有，
// 生命周期回调与执行回调共用同一份资源，停止排空完成后一起释放。
// ============================================================================
#include "modules/infra/builtin_modules.h"
#include "modules/infra/module_registry.h"
#include "collectors/common/metric_source_base.h"
#include "collectors/system_cpu/system_cpu_source.h"
#include "collectors/system_memory/system_memory_source.h"
#include "collectors/system_disk/system_disk_source.h"
#include "collectors/system_network/system_network_source.h"
#include "collectors/process_cpu/process_cpu_source.h"
#include "collectors/on_cpu_profile/on_cpu_profile_source.h"
#include "processing/stack_symbolizer/stack_symbolizer_processor.h"
#include "outputs/recording_sink/recording_sink.h"
#include "outputs/folded_stack/folded_stack_sink.h"
namespace illuminator {
namespace {
// /proc 业务只有一个短采集段，普通调用完成后发布批次即可。
template <typename Collector>
std::shared_ptr<Workflow> MetricWorkflow() {
    auto c = std::make_shared<Collector>();
    auto w = std::make_shared<Workflow>();
    w->name = c->Name();
    w->description = "周期采集 Linux /proc 指标";
    w->output_types = {DataBatch::Type::kMetrics};
    w->init = [c](const ConfigValue& v) { return c->Init(v); };
    w->reconfigure = [c](const ConfigValue& v) { return c->Reconfigure(v); };
    w->check_support = [c] { return c->CheckSupport(); };
    w->start = [c] { return c->Start(); };
    w->pause = [c] { return c->Pause(); };
    w->resume = [c] { return c->Resume(); };
    w->stop = [c] { return c->Stop(); };
    w->triggers = [c] {
        return std::vector<WorkflowTrigger>{
            {WorkflowEventKind::kTimer,
             std::chrono::milliseconds(c->IntervalMs()), -1, 0}};
    };
    w->run = [c](const WorkflowEvent& e, WorkflowProgress&,
                 WorkflowOutput& out) {
        if (e.kind != WorkflowEventKind::kTimer)
            return Status::Ok();
        auto result = c->Collect();
        return result.ok() ? out.Emit(std::move(*result)) : result.status();
    };
    return w;
}
// On-CPU 是一个完整业务模块。符号化工具是普通对象，不能被管理器单独启停。
std::shared_ptr<Workflow> OnCpuWorkflow() {
    struct Context {
        OnCpuProfileSource source;
        StackSymbolizerProcessor symbolizer;
    };
    auto c = std::make_shared<Context>();
    auto w = std::make_shared<Workflow>();
    w->name = "on_cpu_profile";
    w->description = "eBPF on-CPU 采样、增量窗口与符号化";
    w->output_types = {DataBatch::Type::kProfile};
    w->init = [c](const ConfigValue& v) {
        // symbolizer.* 属于模块配置的一个子域，采样器无需知道符号化参数。
        ConfigValue sampling;
        for (const auto& e : v.Raw())
            if (e.first.compare(0, 11, "symbolizer.") != 0)
                sampling.Set(e.first, e.second);
        auto st = c->symbolizer.Init(v["symbolizer"]);
        return st.ok() ? c->source.Init(sampling) : st;
    };
    w->reconfigure = [c](const ConfigValue& v) {
        return c->source.Reconfigure(v);
    };
    w->check_support = [c] { return c->source.CheckSupport(); };
    w->start = [c] { return c->source.Start(); };
    w->pause = [c] { return c->source.Pause(); };
    w->resume = [c] { return c->source.Resume(); };
    w->stop = [c] { return c->source.Stop(); };
    w->triggers = [c] {
        return std::vector<WorkflowTrigger>{
            {WorkflowEventKind::kTimer,
             std::chrono::milliseconds(c->source.IntervalMs()), -1, 0}};
    };
    w->run = [c](const WorkflowEvent& e, WorkflowProgress& progress,
                 WorkflowOutput& out) {
        if (e.kind != WorkflowEventKind::kTimer &&
            e.kind != WorkflowEventKind::kEndInput)
            return Status::Ok();
        if (progress.stage == 0) {
            auto result =
                c->source.Collect(e.kind == WorkflowEventKind::kEndInput);
            if (!result.ok())
                return result.status();
            progress.batch = std::move(*result);
            progress.stage = 1;
            progress.phase = "symbolize";
            progress.Yield();
            return Status::Ok();
        }
        auto result = c->symbolizer.Process(progress.batch);
        return result.ok() ? out.Emit(std::move(progress.batch))
                           : result.status();
    };
    return w;
}
}  // namespace
void RegisterBuiltinModules() {
    static const bool registered = [] {
        auto& r = ModuleRegistry::Instance();
        r.Register("system_cpu", MetricWorkflow<SystemCpuSource>);
        r.Register("system_memory", MetricWorkflow<SystemMemorySource>);
        r.Register("system_disk", MetricWorkflow<SystemDiskSource>);
        r.Register("system_network", MetricWorkflow<SystemNetworkSource>);
        r.Register("process_cpu", MetricWorkflow<ProcessCpuSource>);
        r.Register("on_cpu_profile", OnCpuWorkflow);
        OutputRegistry::Instance().Register(
            "recording", [] { return std::make_shared<RecordingSink>(); });
        OutputRegistry::Instance().Register(
            "folded_stack", [] { return std::make_shared<FoldedStackSink>(); });
        return true;
    }();
    (void)registered;
}
}  // namespace illuminator
