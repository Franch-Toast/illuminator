// Pipeline 子类与管理契约的确定性回归。
#include <gtest/gtest.h>
#include <algorithm>
#include "pipelines/infra/pipeline_registry.h"
namespace illuminator {
namespace {
// 工厂创建真正的 Pipeline 子类；执行顺序由基类控制。
class ExamplePipeline final : public Pipeline {
   public:
    PipelineDescription Describe() const override {
        return {"example", "4", "注册测试", {}};
    }

   protected:
    Status OnEvent(const PipelineEvent&, PipelineProgress&,
                   PipelineOutput&) override {
        return Status::Ok();
    }
};
std::shared_ptr<Pipeline> Example() {
    return MakePipeline<ExamplePipeline>();
}
TEST(PipelineRegistryTest,
     FactoryCreatesIndependentInstancesAndSupportsUnifiedAction) {
    auto& registry = PipelineRegistry::Instance();
    registry.Register("example", Example);
    auto a = registry.Create("example"), b = registry.Create("example");
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    EXPECT_NE(a, b);
    ASSERT_TRUE(a->Init("first", {}).ok());
    ASSERT_TRUE(b->Init("second", {}).ok());
    EXPECT_EQ(a->id(), "first");
    EXPECT_EQ(b->id(), "second");
    EXPECT_EQ(a->Describe().name, "example");
    auto names = registry.List();
    EXPECT_NE(std::find(names.begin(), names.end(), "example"), names.end());
    EXPECT_EQ(registry.Create("missing"), nullptr);
}
TEST(PipelineRegistryTest, FactoryMayReenterRegistry) {
    auto& registry = PipelineRegistry::Instance();
    registry.Register("reentrant",
                      [&registry] { return registry.Create("example"); });
    registry.Register("example", Example);
    EXPECT_NE(registry.Create("reentrant"), nullptr);
}
}  // namespace
}  // namespace illuminator
