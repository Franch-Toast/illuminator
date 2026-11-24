// /proc 指标业务的复用模板：采集器作为成员，业务事件直接 Collect→发布。
// 不注册内部采集步骤，不创建回调 Context，不为每个实例创建线程。
#pragma once
#include "core/engine/pipeline.h"
#include "collectors/system_cpu/system_cpu_source.h"
#include "collectors/system_memory/system_memory_source.h"
#include "collectors/system_disk/system_disk_source.h"
#include "collectors/system_network/system_network_source.h"
#include "collectors/process_cpu/process_cpu_source.h"
namespace illuminator {
template <typename Collector>
class MetricPipeline : public Pipeline {
   public:
    PipelineDescription Describe() const override {
        return {collector_.Name(),
                collector_.Version(),
                "周期采集 Linux /proc 指标",
                {DataBatch::Type::kMetrics}};
    }

   protected:
    Status OnInit(const ConfigValue& c) override { return collector_.Init(c); }
    Status OnCheckSupport() const override { return collector_.CheckSupport(); }
    Status OnStartResources() override { return collector_.Start(); }
    Status OnPauseProduction() override { return collector_.Pause(); }
    Status OnResumeProduction() override { return collector_.Resume(); }
    Status OnStopResources() override { return collector_.Stop(); }
    Status OnReconfigure(const ConfigValue& c) override {
        return collector_.Reconfigure(c);
    }
    std::vector<PipelineTrigger> OnTriggers() const override {
        return {{PipelineEventKind::kTimer,
                 std::chrono::milliseconds(collector_.IntervalMs()), -1, 0}};
    }
    Status OnEvent(const PipelineEvent& e, PipelineProgress&,
                   PipelineOutput& out) override {
        if (e.kind != PipelineEventKind::kTimer)
            return Status::Ok();
        auto result = collector_.Collect();
        return result.ok() ? out.Emit(std::move(*result)) : result.status();
    }

   private:
    Collector collector_;  // Pipeline 拥有差分基线，直到 Stop 排空后才能析构。
};
// 对外使用明确业务名称；共同的 /proc 生命周期仅实现一次。
class SystemCpuPipeline final : public MetricPipeline<SystemCpuSource> {};
class SystemMemoryPipeline final : public MetricPipeline<SystemMemorySource> {};
class SystemDiskPipeline final : public MetricPipeline<SystemDiskSource> {};
class SystemNetworkPipeline final : public MetricPipeline<SystemNetworkSource> {
};
class ProcessCpuPipeline final : public MetricPipeline<ProcessCpuSource> {};
}  // namespace illuminator
