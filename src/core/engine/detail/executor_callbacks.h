// 执行器内部适配表：仅把 Pipeline 虚钩子接到既有调度设施，不是业务扩展协议。
// 业务开发只继承 Pipeline，无需创建或注册本结构；测试用它隔离验证调度原语。
#pragma once
#include "core/engine/pipeline_event.h"
namespace illuminator::detail {
// 基类生成的回调借用 Pipeline 指针；所有者必须先 Stop，再进入具体析构。
// 同一实例的回调不会与其 run 并发，资源回调由管理线程调用。
// reconfigure 必须先验证再提交；不支持的更新返回 kRequiresRestart。
struct ExecutorCallbacks {
    std::string name;
    std::vector<DataBatch::Type> output_types;
    std::function<Status(const PipelineEvent&, PipelineProgress&,
                         PipelineOutput&)>
        run;
    std::function<Status(const ConfigValue&)> reconfigure;
    std::function<Status()> check_support, start, pause, resume, stop;
    std::function<std::vector<PipelineTrigger>()> triggers;
};
}  // namespace illuminator::detail
