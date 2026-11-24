// ============================================================================
// 工作流执行协议：只描述一次完整业务事件，不规定业务内部的组件层次。
// Pipeline 可以直接调用采集器、聚合器和符号化工具；这些工具无需继承本协议。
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
enum class PipelineEventKind { kTimer, kReadable, kData, kFlush, kEndInput };
struct PipelineEvent {
    PipelineEventKind kind = PipelineEventKind::kData;
    std::chrono::steady_clock::time_point timestamp =
        std::chrono::steady_clock::now();
    uint64_t trigger_id = 0;
    static PipelineEvent Data(DataBatchPtr batch) {
        PipelineEvent e;
        e.batch = std::move(batch);
        return e;
    }
    static PipelineEvent Signal(PipelineEventKind kind, uint64_t id = 0) {
        PipelineEvent e;
        e.kind = kind;
        e.trigger_id = id;
        return e;
    }
    DataBatchPtr MutableData() const { return batch; }
    ConstDataBatchPtr Data() const { return batch; }
    DataBatchPtr batch;
};
// stage 的含义由业务 Pipeline 定义；Pipeline 只保存它，不解释或注册内部步骤。
// yielded=true 表示当前事件尚未完成，下一次调用使用同一个事件和游标。
struct PipelineProgress {
    size_t stage = 0;
    DataBatchPtr batch;
    bool yielded = false;
    std::string phase;
    void Yield() { yielded = true; }
};
// 每次业务回调最多发布 4 MiB / 4096 批次；未发布的进度也受 Pipeline 检查。
// Emit 后业务必须放弃对批次的修改，异步输出只持有 const 视图。
class PipelineOutput {
   public:
    explicit PipelineOutput(size_t max_bytes = 4 * 1024 * 1024,
                            size_t max_batches = 4096)
        : max_bytes_(max_bytes), max_batches_(max_batches) {}
    Status Emit(DataBatchPtr batch) {
        if (!batch || batch->Empty())
            return Status::Ok();
        const auto bytes = batch->RetainedBytes();
        if (batches_.size() >= max_batches_ || bytes > max_bytes_ - bytes_) {
            status_ = Status::Error(StatusCode::kResourceExhausted,
                                    "pipeline output budget exceeded");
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
// fd 所有权属于 Pipeline；必须保持有效直到 Pipeline 撤销监听后才可关闭。
struct PipelineTrigger {
    PipelineEventKind event = PipelineEventKind::kTimer;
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
struct ExecutionSnapshot {
    // 生命周期和调度状态分离；phase 仅诊断用途，不是可启停的业务节点。
    std::string lifecycle = "stopped", scheduling = "idle", current_phase,
                last_error;
    size_t queued_items = 0, queued_bytes = 0, output_items = 0,
           output_bytes = 0;
    // batches/records 统计主流程发布量，不保证每个输出已写入成功。
    uint64_t batches = 0, records = 0, dropped = 0, missed_triggers = 0;
    uint64_t output_dropped = 0, errors = 0, turns = 0, last_collection_ns = 0;
    uint64_t last_queue_delay_us = 0;
    // 会话在资源启动后建立，若注册触发器失败则标记
    // incomplete；排空成功且无错误/丢弃才标记 complete。
    uint64_t session_id = 0, started_ns = 0, stopped_ns = 0;
    std::string completion = "none";
    bool input_pressure = false, output_pressure = false;
};
}  // namespace illuminator
