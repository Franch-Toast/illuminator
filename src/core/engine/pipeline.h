// ============================================================================
// Illuminator Pipeline v4 — 共享池上的插件串行调度管道
// ============================================================================
//
// 与 v3 的关键区别：Pipeline 不再拥有 ProcessThread。
//
//   旧：每个 Pipeline 一条 ProcessThread 轮询 ingest_channel
//   新：每条“连接”一个 AsyncChannel，下游插件持有；PluginPool 在共享
//       CollectPool / ProcessPool / SinkPool 上按 FIFO 调度插件 turn。
//
// 数据流：
//   Source --Collect--> [Processor 1 input] --Process--> ... --> [Sink input]
//                          ▲ 数据到达通知 Schedule()
//                          │
//                 PluginPool（共享线程池，单插件串行）
//
// 生命周期（Pipeline 只负责编排，不执行插件业务）：
//   - Start：下游到上游启动（Sink → Aggregator → Processor → Source）。
//   - Stop ：上游到下游停止；先撤销定时器/暂停 Source，再排空在途 turn，
//             flush Aggregator/Sink，最后停止插件。
//   - 动态 Sink：Add/Remove 在拓扑锁下修改列表；Remove 先暂停该 Sink、
//                等待在途 Write 结束，再 Flush/Stop。
//
// 线程约束：
//   - Enqueue / InjectFlush 可从任意线程调用；
//   - Stop 与 Enqueue 并发时，Stop 之后到达的数据被拒绝；
//   - 插件业务方法只由 PluginPool 的 worker 执行，同一实例串行。
// ============================================================================

#pragma once

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <vector>

#include "core/common/data_batch.h"
#include "core/common/logging.h"
#include "core/common/status.h"
#include "core/engine/async_channel.h"
#include "core/engine/plugin_pool.h"
#include "core/engine/timer_wheel.h"
#include "core/threading/thread_pool.h"
#include "plugin/api/aggregator_plugin.h"
#include "plugin/api/processor_plugin.h"
#include "plugin/api/sink_plugin.h"
#include "plugin/api/source_plugin.h"

namespace illuminator {

inline size_t ResolveChannelCapacity(const std::string& size) {
    if (size == "small") return 1024;
    if (size == "large") return 16384;
    return 4096;
}

inline DropPolicy ResolveDropPolicy(const std::string& policy) {
    return policy == "drop_oldest" ? DropPolicy::kDropOldest
                                   : DropPolicy::kDropNewest;
}

class Pipeline {
public:
    explicit Pipeline(const std::string& name,
                      size_t channel_capacity = 4096,
                      DropPolicy drop_policy = DropPolicy::kDropNewest,
                      double bp_high = 0.8, double bp_low = 0.2);
    ~Pipeline();

    Pipeline(const Pipeline&) = delete;
    Pipeline& operator=(const Pipeline&) = delete;

    const std::string& name() const { return name_; }

    // ---- 管线组装（Start 之前调用） ----
    // unique_ptr 版本保留给直接装配的调用方；PluginManager 使用 shared_ptr
    // 版本以便在管理面持有实例引用（查询状态/暂停/重配置）。
    void SetSource(std::unique_ptr<SourcePlugin> source);
    void SetSourceShared(std::shared_ptr<SourcePlugin> source);
    SourcePlugin* GetSource();
    void AddProcessor(std::unique_ptr<ProcessorPlugin> proc);
    void AddProcessorShared(std::shared_ptr<ProcessorPlugin> proc);
    void SetAggregator(std::unique_ptr<AggregatorPlugin> agg);
    void SetAggregatorShared(std::shared_ptr<AggregatorPlugin> agg);
    void AddSink(std::unique_ptr<SinkPlugin> sink);
    void AddSinkShared(std::shared_ptr<SinkPlugin> sink);

    // ---- 线程池与定时器注入（Start 之前） ----
    void SetSinkPool(std::shared_ptr<ThreadPool> pool) {
        sink_pool_ = std::move(pool);
    }
    void SetCollectPool(std::shared_ptr<ThreadPool> pool) {
        collect_pool_ = std::move(pool);
    }
    void SetProcessPool(std::shared_ptr<ThreadPool> pool) {
        process_pool_ = std::move(pool);
    }
    void SetTimerWheel(TimerWheel* timer_wheel) { timer_wheel_ = timer_wheel; }

    // 是否按 Source::IntervalMs() 自动注册周期采集定时器。
    // 直接使用 Pipeline 的测试默认关闭，由 PluginManager 打开。
    void SetAutoCollect(bool enabled) { auto_collect_ = enabled; }

    // ---- 动态 Sink ----
    Status AddSinkRuntime(std::unique_ptr<SinkPlugin> sink);
    Status RemoveSinkRuntime(const std::string& name);

    // ---- 插件级暂停/恢复（管理面使用） ----
    // 暂停会先阻止新 turn 进入该插件，再等待插件池中所有在途 turn 结束，
    // 最后调用插件自身的 Pause()。恢复过程中定时器/输入无需重新接线。
    Status PausePlugin(const std::string& name);
    Status ResumePlugin(const std::string& name);

    // ---- 生命周期 ----
    Status Start();
    Status Stop();
    bool IsRunning() const { return running_.load(std::memory_order_acquire); }

    // ---- 数据入口 ----
    void Enqueue(DataBatchPtr batch);
    void InjectFlush();

    bool HasAggregator() const { return aggregator_rt_ != nullptr; }
    uint32_t FlushIntervalMs() const {
        if (!aggregator_rt_) return 0;
        auto* agg = dynamic_cast<AggregatorPlugin*>(
            aggregator_rt_->plugin.get());
        return agg ? agg->FlushIntervalMs() : 0;
    }

    // ---- 统计 ----
    uint64_t BatchesProcessed() const {
        return batches_processed_.load(std::memory_order_relaxed);
    }
    uint64_t RecordsProcessed() const {
        return records_processed_.load(std::memory_order_relaxed);
    }
    uint64_t ErrorCount() const;

    uint64_t ChannelEnqueued() const;
    uint64_t ChannelDequeued() const;
    uint64_t ChannelDropped() const;
    uint64_t ChannelFlushInjected() const;
    uint64_t ChannelBackpressureEvents() const;
    size_t ChannelSize() const;
    size_t ChannelCapacity() const;
    bool ChannelBackpressured() const;

    // 同步执行 Processor 链（供测试/工具使用，不进入调度器）。
    StatusOr<DataBatchPtr> RunProcessors(DataBatchPtr batch);

    std::vector<std::shared_ptr<SinkPlugin>> GetSinks() const;

    // 兼容旧接口：直接广播 Reconfigure。新代码应由 PluginManager 逐插件
    // 在独占执行权内更新；Pipeline 不再承担配置广播职责。
    Status Reconfigure(const ConfigValue& params);

private:
    std::shared_ptr<PluginRuntime> MakeRuntime(std::shared_ptr<Plugin> plugin,
                                               PluginPoolKind kind,
                                               bool source = false,
                                               bool aggregator = false);

    // 把批次投递到一个插件输入队列，并在成功入队后请求调度。
    bool Deliver(const std::shared_ptr<PluginRuntime>& target,
                 DataBatchPtr batch);
    // 投递到处理器链头部（无处理器时到 Aggregator/Sink）。
    bool DeliverToFirstStage(DataBatchPtr batch);
    // 从第 index 个 Processor 输出流向下游。
    bool DeliverFromProcessor(size_t index, DataBatchPtr batch);
    // 复制 Sink 列表并投递到所有 Sink；返回是否全部接受。
    bool DeliverToSinks(DataBatchPtr batch);

    std::shared_ptr<PluginRuntime> FindRuntime(const std::string& name) const;
    PluginPool* PoolFor(PluginRuntime& runtime);
    void DrainAllInputs(std::chrono::milliseconds timeout);
    bool AllInputsEmpty() const;
    void StopSchedulers();
    void CloseChannels();
    AsyncChannel* IngestChannel() const;
    void RollbackStart(size_t started_sinks, bool aggregator_started,
                       size_t started_processors, bool source_started);

    std::string name_;
    size_t channel_capacity_;
    DropPolicy drop_policy_;
    double bp_high_;
    double bp_low_;

    std::shared_ptr<PluginRuntime> source_rt_;
    std::shared_ptr<PluginRuntime> aggregator_rt_;
    std::vector<std::shared_ptr<PluginRuntime>> processors_;
    std::vector<std::shared_ptr<PluginRuntime>> sinks_;
    std::vector<std::shared_ptr<PluginRuntime>> all_runtimes_;
    mutable std::shared_mutex topology_mutex_;

    std::shared_ptr<ThreadPool> collect_pool_;
    std::shared_ptr<ThreadPool> process_pool_;
    std::shared_ptr<ThreadPool> sink_pool_;
    std::unique_ptr<PluginPool> collect_sched_;
    std::unique_ptr<PluginPool> process_sched_;
    std::unique_ptr<PluginPool> sink_sched_;

    TimerWheel* timer_wheel_ = nullptr;
    uint32_t source_timer_id_ = 0;
    uint32_t flush_timer_id_ = 0;
    bool auto_collect_ = false;

    std::atomic<bool> running_{false};
    std::atomic<uint64_t> batches_processed_{0};
    std::atomic<uint64_t> records_processed_{0};
    std::atomic<uint64_t> local_errors_{0};
};

}  // namespace illuminator
