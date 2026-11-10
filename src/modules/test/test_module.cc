// 真实 .so 样例：工厂导出完整业务，回调状态由工作流捕获并随其销毁。
#include "modules/api/module_api.h"
namespace {
void* Create() {
    using namespace illuminator;
    auto* w = new Workflow;
    w->name = "test_so_source";
    w->triggers = [] {
        return std::vector<WorkflowTrigger>{
            {WorkflowEventKind::kTimer, std::chrono::milliseconds(25), -1, 0}};
    };
    w->run = [](const WorkflowEvent& e, WorkflowProgress&,
                WorkflowOutput& out) {
        if (e.kind != WorkflowEventKind::kTimer)
            return Status::Ok();
        auto b = std::make_shared<DataBatch>();
        auto& record = b->AddRecord();
        record.timestamp = NowTimestamp();
        record.SetField(b->InternString("so_value"), int64_t{42});
        return out.Emit(std::move(b));
    };
    return w;
}
void Destroy(void* p) {
    delete static_cast<illuminator::Workflow*>(p);
}
}  // namespace
extern "C" const IlModuleDescriptor* illuminator_module_describe() {
    static const IlModuleDescriptor descriptor{
        IL_MODULE_API_VERSION, "test_so_source", "1", Create, Destroy};
    return &descriptor;
}
