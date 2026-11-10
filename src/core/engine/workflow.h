// ============================================================================
// 工作流执行协议：只描述一次完整业务事件，不规定业务内部的组件层次。
// 模块可以直接调用采集器、聚合器和符号化工具；这些工具无需继承本协议。
// Pipeline 保存事件与续跑游标，在安全边界让出 worker，保证后续事件不越过它。
// ============================================================================
#pragma once
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
#include "core/common/config.h"
#include "core/common/data_batch.h"
#include "core/common/status.h"

namespace illuminator {
// Flush 与 EndInput 都有顺序语义；EndInput 发生在生产资源静默后。
enum class WorkflowEventKind { kTimer, kReadable, kData, kFlush, kEndInput };
struct WorkflowEvent {
    WorkflowEventKind kind = WorkflowEventKind::kData;
    std::chrono::steady_clock::time_point timestamp =
        std::chrono::steady_clock::now();
    uint64_t trigger_id = 0;
    static WorkflowEvent Data(DataBatchPtr batch) {
        WorkflowEvent e;
        e.batch = std::move(batch);
        return e;
    }
    static WorkflowEvent Signal(WorkflowEventKind kind, uint64_t id = 0) {
        WorkflowEvent e;
        e.kind = kind;
        e.trigger_id = id;
        return e;
    }
    DataBatchPtr MutableData() const { return batch; }
    ConstDataBatchPtr Data() const { return batch; }
    DataBatchPtr batch;
};
// stage 的含义由业务模块定义；Pipeline 只保存它，不解释或注册内部步骤。
// yielded=true 表示当前事件尚未完成，下一次调用使用同一个事件和游标。
struct WorkflowProgress {
    size_t stage = 0;
    DataBatchPtr batch;
    bool yielded = false;
    std::string phase;
    void Yield() { yielded = true; }
};
// 每次业务回调最多发布 4 MiB / 4096 批次；未发布的进度也受 Pipeline 检查。
// Emit 后业务必须放弃对批次的修改，异步输出只持有 const 视图。
class WorkflowOutput {
   public:
    explicit WorkflowOutput(size_t max_bytes = 4 * 1024 * 1024,
                            size_t max_batches = 4096)
        : max_bytes_(max_bytes), max_batches_(max_batches) {}
    Status Emit(DataBatchPtr batch) {
        if (!batch || batch->Empty())
            return Status::Ok();
        const auto bytes = batch->RetainedBytes();
        if (batches_.size() >= max_batches_ || bytes > max_bytes_ - bytes_) {
            status_ = Status::Error(StatusCode::kResourceExhausted,
                                    "workflow output budget exceeded");
            return status_;
        }
        bytes_ += bytes;
        batches_.push_back(std::move(batch));
        return Status::Ok();
    }
    std::vector<DataBatchPtr> Take() { return std::move(batches_); }
    const Status& status() const { return status_; }

   private:
    size_t max_bytes_, max_batches_, bytes_ = 0;
    Status status_;
    std::vector<DataBatchPtr> batches_;
};
// fd 所有权属于模块；必须保持有效直到 Pipeline 撤销监听后才可关闭。
struct WorkflowTrigger {
    WorkflowEventKind event = WorkflowEventKind::kTimer;
    std::chrono::milliseconds interval{1000};
    int fd = -1;
    uint64_t id = 0;
};
// 单次 worker turn 的协作式预算：只在业务回调返回后检查，不可中断长调用。
struct TurnBudget {
    size_t max_actions = 8;
    size_t max_bytes = 256 * 1024;
    std::chrono::microseconds max_time{250};
};
// 完整业务定义。回调捕获自己的 shared context，避免捕获管理器或宿主裸指针。
// 同一实例的回调不会与其 run 并发，资源回调由管理线程调用。
// init/reconfigure 必须先验证再提交；不支持的更新返回 kRequiresRestart。
struct Workflow {
    std::string name, version = "1.0.0", description;
    std::vector<DataBatch::Type> output_types;
    std::function<Status(const WorkflowEvent&, WorkflowProgress&,
                         WorkflowOutput&)>
        run;
    std::function<Status(const ConfigValue&)> init, reconfigure;
    std::function<Status()> check_support, start, pause, resume, stop;
    std::function<std::vector<WorkflowTrigger>()> triggers;
    std::function<std::unordered_map<std::string, std::string>()> resource_info;
};
}  // namespace illuminator
