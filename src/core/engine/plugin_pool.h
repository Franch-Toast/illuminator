// ============================================================================
// PluginPool / PluginExecutor — 插件串行调度与共享线程池
// ============================================================================
//
// 目标：插件空闲时不占线程；同一实例任意时刻最多执行一个业务方法；
// 所有插件按 FIFO 轮转，高频插件不会无限饿死低频插件。
//
// 角色划分：
//   - CollectPool：Source（Collect）
//   - ProcessPool：Processor（Process）/ Aggregator（Add/Flush）
//   - SinkPool   ：Sink（Write/Flush）
//   每个池对应一个 ThreadPool；池内只有一条待处理 FIFO 队列。
//
// 调度流程：
//   1. 输入到达（AsyncChannel 通知）或定时器触发 → Schedule(runtime)
//   2. Schedule 把 runtime 放入 ready_，并尝试向 ThreadPool 提交一个
//      “执行一次 turn”的任务；池满时停止提交，等已有任务完成后再 Pump。
//   3. worker 执行一次 turn：按预算（批次/字节/时间）消费输入，调用
//      Process/Write/Add/Collect，并把输出 Emit 给下游。
//   4. turn 完成后，如果还有待处理输入或期间又被唤醒，重新放入队尾；
//      否则清除 scheduled 标记，插件回到 Idle。
//
// 为什么不让 worker 连续循环？因为共享池中的 worker 属于所有插件，
// 单次预算（默认 8 批/256KiB/250μs）保证一次 turn 很快返回，队尾轮转
// 实现公平；需要更高吞吐时由配置提高预算，而不是独占线程。
//
// 容量等待：
//   ThreadPool 满时通过 WaitForCapacity 注册一次性唤醒；容量释放后重新
//   Pump。停止时撤销等待并清空 ready_。
// ============================================================================

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include "core/common/data_batch.h"
#include "core/common/status.h"
#include "core/engine/async_channel.h"
#include "core/threading/thread_pool.h"
#include "plugin/api/plugin_api.h"

namespace illuminator {

enum class PluginPoolKind {
    kCollect,
    kProcess,
    kSink,
};

inline const char* PluginPoolKindToString(PluginPoolKind kind) {
    switch (kind) {
        case PluginPoolKind::kCollect: return "collect";
        case PluginPoolKind::kProcess: return "process";
        case PluginPoolKind::kSink: return "sink";
    }
    return "unknown";
}

// ============================================================================
// PluginRuntime — 一个插件实例的调度运行态
// ============================================================================
// 由 Pipeline 创建并连接；PluginManager 通过 Pipeline 间接持有。
// input：来自上游的批次/控制消息；source 不使用 input，由定时器触发。
// emit：把处理结果投递到所有下游插件的 input。
class PluginRuntime {
public:
    PluginRuntime(std::shared_ptr<Plugin> plugin, PluginPoolKind kind,
                  size_t channel_capacity = 256,
                  size_t channel_max_bytes = 4 * 1024 * 1024)
        : plugin(std::move(plugin)),
          kind(kind),
          input(channel_capacity, DropPolicy::kDropNewest, 0.8, 0.2,
                channel_max_bytes) {}

    std::shared_ptr<Plugin> plugin;
    PluginPoolKind kind;
    AsyncChannel input;

    // 下游投递函数（Pipeline 设置）。返回 false 表示至少一个下游拒收。
    std::function<bool(DataBatchPtr)> emit;

    bool is_source = false;
    bool is_aggregator = false;

    std::atomic<bool> paused{false};
    std::atomic<bool> scheduled{false};    // 已在 ready_ 或正在执行
    std::atomic<bool> wake_pending{false}; // 执行期间又收到新输入
    std::atomic<bool> failed{false};
    std::atomic<SchedulingState> state{SchedulingState::kIdle};

    // 统计
    std::atomic<uint64_t> turns{0};
    std::atomic<uint64_t> batches{0};
    std::atomic<uint64_t> errors{0};
    std::atomic<uint64_t> dropped_outputs{0};

    // Source 周期采集定时器 ID（0 表示未注册，由 Pipeline 管理）
    uint32_t timer_id = 0;

    const char* Name() const { return plugin ? plugin->Name() : "null"; }
};

// ============================================================================
// PluginPool — 单个池的 FIFO 调度器
// ============================================================================
class PluginPool {
public:
    struct Stats {
        size_t ready = 0;
        size_t submitted = 0;
        uint64_t turns = 0;
        uint64_t errors = 0;
        bool stopping = false;
    };

    PluginPool(PluginPoolKind kind, std::shared_ptr<ThreadPool> thread_pool);
    ~PluginPool();

    PluginPool(const PluginPool&) = delete;
    PluginPool& operator=(const PluginPool&) = delete;

    // 请求调度一个插件实例。同一实例重复调用不会重复排队；若正在执行，
    // 只设置 wake_pending，当前 turn 结束后再排一次。
    void Schedule(const std::shared_ptr<PluginRuntime>& runtime);

    // 停止调度：撤销容量等待、清空待处理队列，等待正在执行的 turn 结束。
    void Stop();

    // 等待所有已排队/执行中的 turn 完成（不停止调度）。超时返回 false。
    bool WaitIdle(std::chrono::milliseconds timeout);

    Stats GetStats() const;
    PluginPoolKind kind() const { return kind_; }
    std::shared_ptr<ThreadPool> thread_pool() const { return thread_pool_; }

    // 执行一次 turn（供 worker 和测试调用）。返回 true 表示还有工作。
    static bool ExecuteTurn(PluginRuntime& runtime, const TurnBudget& budget);

private:
    void PumpLocked();
    void WorkerMain(const std::shared_ptr<PluginRuntime>& runtime);
    void FinishTurn(const std::shared_ptr<PluginRuntime>& runtime,
                    bool has_more_work);

    PluginPoolKind kind_;
    std::shared_ptr<ThreadPool> thread_pool_;

    mutable std::mutex mutex_;
    std::condition_variable idle_cv_;
    std::deque<std::shared_ptr<PluginRuntime>> ready_;
    size_t submitted_ = 0;         // 已提交给 ThreadPool、尚未完成的 turn 数
    uint64_t turns_total_ = 0;
    uint64_t errors_total_ = 0;
    bool stopping_ = false;
    bool capacity_waiter_active_ = false;
    ThreadPool::WaiterId capacity_waiter_id_ = 0;
};

}  // namespace illuminator
