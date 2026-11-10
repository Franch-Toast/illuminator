#include <gtest/gtest.h>
#include <algorithm>
#include "modules/infra/module_registry.h"
namespace illuminator {
namespace {
std::shared_ptr<Workflow> Example() {
    auto w = std::make_shared<Workflow>();
    w->run = [](const WorkflowEvent&, WorkflowProgress&, WorkflowOutput& out) {
        auto b = std::make_shared<DataBatch>();
        b->AddRecord();
        return out.Emit(std::move(b));
    };
    return w;
}
TEST(ModuleRegistryTest,
     FactoryCreatesIndependentInstancesAndSupportsUnifiedAction) {
    auto& registry = ModuleRegistry::Instance();
    registry.Register("example", Example);
    auto a = registry.Create("example"), b = registry.Create("example");
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    EXPECT_NE(a, b);
    WorkflowOutput out;
    WorkflowProgress progress;
    ASSERT_TRUE(
        a->run(WorkflowEvent::Signal(WorkflowEventKind::kTimer), progress, out)
            .ok());
    EXPECT_EQ(out.Take().size(), 1u);
    auto names = registry.List();
    EXPECT_NE(std::find(names.begin(), names.end(), "example"), names.end());
    EXPECT_EQ(registry.Create("missing"), nullptr);
}
TEST(ModuleRegistryTest, FactoryMayReenterRegistry) {
    auto& registry = ModuleRegistry::Instance();
    registry.Register("reentrant",
                      [&registry] { return registry.Create("example"); });
    registry.Register("example", Example);
    EXPECT_NE(registry.Create("reentrant"), nullptr);
}
}  // namespace
}  // namespace illuminator
