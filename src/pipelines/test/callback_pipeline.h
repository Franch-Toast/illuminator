// 测试专用业务子类：通过已有故障注入器验证管理面与基类的契约。
// 生产代码直接持有采集组件，不使用这个回调桥接器。
#pragma once
#include "core/engine/pipeline.h"
#include "src/core/engine/test/executor_test_support.h"
namespace illuminator::test {
class CallbackPipeline final : public Pipeline {
   public:
    explicit CallbackPipeline(
        std::shared_ptr<Node> node = std::make_shared<Node>())
        : node_(std::move(node)) {}
    PipelineDescription Describe() const override {
        return {"test_pipeline", "4", "测试业务流", {}};
    }

   protected:
    Status OnEvent(const PipelineEvent& e, PipelineProgress& p,
                   PipelineOutput& o) override {
        return node_->run(e, p, o);
    }
    Status OnStartResources() override { return node_->Start(); }
    Status OnPauseProduction() override { return node_->Pause(); }
    Status OnResumeProduction() override { return node_->Resume(); }
    Status OnStopResources() override { return node_->Stop(); }
    Status OnReconfigure(const ConfigValue& c) override {
        return node_->reconfigure ? node_->reconfigure(c) : Status::Ok();
    }

   private:
    std::shared_ptr<Node> node_;
};
}  // namespace illuminator::test
