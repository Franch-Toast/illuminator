// 内置业务注册只关联类型和子类工厂，业务编排由各个 Pipeline 子类自己实现。
#include "pipelines/infra/builtin_pipelines.h"
#include "pipelines/infra/pipeline_registry.h"
#include "pipelines/metric_pipeline.h"
#include "pipelines/on_cpu_profile_pipeline.h"
#include "outputs/recording_sink/recording_sink.h"
#include "outputs/folded_stack/folded_stack_sink.h"
namespace illuminator {
void RegisterBuiltinPipelines() {
    static const bool registered = [] {
        auto& r = PipelineRegistry::Instance();
        r.Register("system_cpu",
                   [] { return MakePipeline<SystemCpuPipeline>(); });
        r.Register("system_memory",
                   [] { return MakePipeline<SystemMemoryPipeline>(); });
        r.Register("system_disk",
                   [] { return MakePipeline<SystemDiskPipeline>(); });
        r.Register("system_network",
                   [] { return MakePipeline<SystemNetworkPipeline>(); });
        r.Register("process_cpu",
                   [] { return MakePipeline<ProcessCpuPipeline>(); });
        r.Register("on_cpu_profile",
                   [] { return MakePipeline<OnCpuProfilePipeline>(); });
        OutputRegistry::Instance().Register(
            "recording", [] { return std::make_shared<RecordingSink>(); });
        OutputRegistry::Instance().Register(
            "folded_stack", [] { return std::make_shared<FoldedStackSink>(); });
        return true;
    }();
    (void)registered;
}
}  // namespace illuminator
