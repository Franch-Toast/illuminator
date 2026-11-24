// PipelineExecutor 是 Pipeline 的串行执行设施：一个业务回调、一个事件
// FIFO、多个异步输出。
// 同一实例最多一个主任务在途；业务内部步骤不在这里注册或单独调度。
#pragma once
#include <chrono>
#include <memory>
#include <string>
#include <vector>
#include "core/engine/async_channel.h"
#include "core/engine/event_loop.h"
#include "core/threading/thread_pool.h"
#include "core/engine/detail/executor_callbacks.h"
#include "core/engine/output.h"

namespace illuminator::detail {
inline size_t ResolveChannelCapacity(const std::string& size) {
    return size == "small" ? 1024 : size == "large" ? 16384 : 4096;
}
inline DropPolicy ResolveDropPolicy(const std::string& policy) {
    return policy == "drop_oldest" ? DropPolicy::kDropOldest
                                   : DropPolicy::kDropNewest;
}
class PipelineExecutor {
   public:
    explicit PipelineExecutor(const std::string& name, size_t capacity = 4096,
                              DropPolicy policy = DropPolicy::kDropNewest,
                              double high = .8, double low = .2);
    ~PipelineExecutor();
    PipelineExecutor(const PipelineExecutor&) = delete;
    PipelineExecutor& operator=(const PipelineExecutor&) = delete;
    const std::string& name() const;
    // 停止状态下只能绑定一次完整业务回调，明确拒绝再次追加“内部节点”。
    Status BindCallbacks(const std::string& id,
                         std::shared_ptr<ExecutorCallbacks> callbacks,
                         uint32_t revision = 1);
    // 输出资源由 Pipeline 拥有；连接之间可并发，单连接始终保持 FIFO。
    Status AddSink(const std::string& id, std::shared_ptr<Output> output,
                   uint32_t revision = 1);
    Status RemoveSinkRuntime(const std::string& id, bool* removed = nullptr);
    // 执行器与事件循环在启动前配置，宿主须在所有 PipelineExecutor
    // 停止后才释放。
    void SetProcessPool(std::shared_ptr<ThreadPool> pool);
    void SetSinkPool(std::shared_ptr<ThreadPool> pool);
    void SetEventLoop(EventLoop* loop);
    // 生命周期必须由管理线程调用；回调内不可同步等待自己的排空。
    Status Start();
    Status Pause();
    Status Resume();
    Status Reconfigure(const std::string& id, const ConfigValue& config);
    Status Stop(std::chrono::milliseconds timeout = std::chrono::seconds(5));
    bool IsRunning() const;
    bool HasActiveResources() const;
    // 所有事件进入同一有界 FIFO；id 只能为空或当前 Pipeline
    // id，不能跳到内部步骤。
    // 停止意图走独立生命周期路径，队列满也能停止准入和排空。
    Status Enqueue(DataBatchPtr batch);
    Status Trigger(const std::string& id, PipelineEvent event);
    Status InjectFlush();
    bool WaitIdle(std::chrono::milliseconds timeout = std::chrono::seconds(5));
    // 查询只读取队列/状态，不调用业务资源。计数是当前会话的运行时观测。
    ExecutionSnapshot GetSnapshot() const;
    uint64_t BatchesProcessed() const { return GetSnapshot().batches; }
    uint64_t RecordsProcessed() const { return GetSnapshot().records; }
    uint64_t ErrorCount() const { return GetSnapshot().errors; }

   private:
    struct State;
    std::shared_ptr<State> state_;
};
}  // namespace illuminator::detail
