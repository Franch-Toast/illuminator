// On-CPU 完整业务：子类直接持有采样器和符号化器，以业务游标保持跨 turn 顺序。
#pragma once
#include "core/engine/pipeline.h"
#include "collectors/on_cpu_profile/on_cpu_profile_source.h"
#include "processing/stack_symbolizer/stack_symbolizer_processor.h"
namespace illuminator {
class OnCpuProfilePipeline final : public Pipeline {
   public:
    explicit OnCpuProfilePipeline(
        std::shared_ptr<OnCpuProfileBackend> backend = nullptr)
        : source_(std::move(backend)) {}
    PipelineDescription Describe() const override {
        return {"on_cpu_profile",
                "1.0.0",
                "eBPF on-CPU 采样、增量窗口与符号化",
                {DataBatch::Type::kProfile}};
    }

   protected:
    Status OnInit(const ConfigValue& c) override {
        ConfigValue sampling;
        // symbolizer 子域归本业务管理，采样器无需依赖符号化配置。
        for (const auto& e : c.Raw())
            if (e.first.compare(0, 11, "symbolizer.") != 0)
                sampling.Set(e.first, e.second);
        auto st = symbolizer_.Init(c["symbolizer"]);
        return st.ok() ? source_.Init(sampling) : st;
    }
    Status OnCheckSupport() const override { return source_.CheckSupport(); }
    Status OnStartResources() override { return source_.Start(); }
    Status OnPauseProduction() override { return source_.Pause(); }
    Status OnResumeProduction() override { return source_.Resume(); }
    Status OnStopResources() override { return source_.Stop(); }
    Status OnReconfigure(const ConfigValue& c) override {
        return source_.Reconfigure(c);
    }
    std::vector<PipelineTrigger> OnTriggers() const override {
        return {{PipelineEventKind::kTimer,
                 std::chrono::milliseconds(source_.IntervalMs()), -1, 0}};
    }
    Status OnEvent(const PipelineEvent& e, PipelineProgress& p,
                   PipelineOutput& out) override {
        if (e.kind != PipelineEventKind::kTimer &&
            e.kind != PipelineEventKind::kEndInput)
            return Status::Ok();
        if (p.stage == 0) {
            // EndInput 在采样 gate 暂停后读取最后差分；续跑不会再次采样。
            auto result =
                source_.Collect(e.kind == PipelineEventKind::kEndInput);
            if (!result.ok())
                return result.status();
            p.batch = std::move(*result);
            p.stage = 1;
            p.phase = "symbolize";
            p.Yield();
            return Status::Ok();
        }
        auto result = symbolizer_.Process(p.batch);
        return result.ok() ? out.Emit(std::move(p.batch)) : result.status();
    }

   private:
    OnCpuProfileSource source_;
    StackSymbolizerProcessor symbolizer_;
};
}  // namespace illuminator
