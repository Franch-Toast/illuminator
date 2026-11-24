// 真实 API 4 动态库：导出完整 Pipeline 子类，由宿主先排空再销毁。
#include "pipelines/api/pipeline_api.h"
namespace {
using namespace illuminator;
class TestPipeline final : public Pipeline {
   public:
    PipelineDescription Describe() const override {
        return {"test_so_source", "4", "动态库测试", {}};
    }

   protected:
    std::vector<PipelineTrigger> OnTriggers() const override {
        return {
            {PipelineEventKind::kTimer, std::chrono::milliseconds(25), -1, 0}};
    }
    Status OnEvent(const PipelineEvent& e, PipelineProgress&,
                   PipelineOutput& out) override {
        if (e.kind != PipelineEventKind::kTimer)
            return Status::Ok();
        auto b = std::make_shared<DataBatch>();
        auto& record = b->AddRecord();
        record.timestamp = NowTimestamp();
        record.SetField(b->InternString("so_value"), int64_t{42});
        return out.Emit(std::move(b));
    }
};
void* Create() {
    return static_cast<Pipeline*>(new TestPipeline);
}
void Destroy(void* p) {
    delete static_cast<Pipeline*>(p);
}
}  // namespace
extern "C" const IlPipelineDescriptor* illuminator_pipeline_describe() {
    static const IlPipelineDescriptor descriptor{
        IL_PIPELINE_API_VERSION, "test_so_source", "4", Create, Destroy};
    return &descriptor;
}
