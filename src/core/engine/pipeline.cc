// ============================================================================
// Pipeline 实现 — 插件串行调度编排
// ============================================================================

#include "core/engine/pipeline.h"

#include <algorithm>
#include <utility>

namespace illuminator {
namespace {

// 未显式注入线程池时的进程级共享回退池。
// 它不是“每 Pipeline 一条线程”，而是所有未配置池的 Pipeline 共用，
// 仅用于测试/简单工具；生产路径由 InfrastructureManager 注入。
std::shared_ptr<ThreadPool> GetFallbackPool() {
    static std::shared_ptr<ThreadPool> pool =
        std::make_shared<ThreadPool>(2, "pipeline-fallback");
    return pool;
}

}  // namespace

Pipeline::Pipeline(const std::string& name, size_t channel_capacity,
                   DropPolicy drop_policy, double bp_high, double bp_low)
    : name_(name),
      channel_capacity_(channel_capacity),
      drop_policy_(drop_policy),
      bp_high_(bp_high),
      bp_low_(bp_low) {}

Pipeline::~Pipeline() { Stop(); }

std::shared_ptr<PluginRuntime> Pipeline::MakeRuntime(
    std::shared_ptr<Plugin> plugin, PluginPoolKind kind, bool source,
    bool aggregator) {
    auto runtime = std::make_shared<PluginRuntime>(
        std::move(plugin), kind, channel_capacity_, 4 * 1024 * 1024);
    runtime->is_source = source;
    runtime->is_aggregator = aggregator;
    return runtime;
}

void Pipeline::SetSource(std::unique_ptr<SourcePlugin> source) {
    if (!source) return;
    SetSourceShared(std::shared_ptr<SourcePlugin>(source.release()));
}

void Pipeline::SetSourceShared(std::shared_ptr<SourcePlugin> source) {
    if (!source) return;
    std::shared_ptr<Plugin> plugin = std::move(source);
    source_rt_ = MakeRuntime(plugin, PluginPoolKind::kCollect,
                             /*source=*/true, /*aggregator=*/false);
    source_rt_->emit = [this](DataBatchPtr batch) {
        return DeliverToFirstStage(std::move(batch));
    };
    std::unique_lock<std::shared_mutex> lock(topology_mutex_);
    all_runtimes_.push_back(source_rt_);
}

SourcePlugin* Pipeline::GetSource() {
    return source_rt_ ? dynamic_cast<SourcePlugin*>(source_rt_->plugin.get())
                      : nullptr;
}

void Pipeline::AddProcessor(std::unique_ptr<ProcessorPlugin> proc) {
    if (!proc) return;
    AddProcessorShared(std::shared_ptr<ProcessorPlugin>(proc.release()));
}

void Pipeline::AddProcessorShared(std::shared_ptr<ProcessorPlugin> proc) {
    if (!proc) return;
    std::shared_ptr<Plugin> plugin = std::move(proc);
    auto runtime =
        MakeRuntime(plugin, PluginPoolKind::kProcess, false, false);
    const size_t index = processors_.size();
    // 输出到下一个 Processor；最后一个输出到 Aggregator 或 Sink。
    runtime->emit = [this, index](DataBatchPtr batch) {
        return DeliverFromProcessor(index, std::move(batch));
    };
    processors_.push_back(runtime);
    std::unique_lock<std::shared_mutex> lock(topology_mutex_);
    all_runtimes_.push_back(runtime);
}

void Pipeline::SetAggregator(std::unique_ptr<AggregatorPlugin> agg) {
    if (!agg) return;
    SetAggregatorShared(std::shared_ptr<AggregatorPlugin>(agg.release()));
}

void Pipeline::SetAggregatorShared(std::shared_ptr<AggregatorPlugin> agg) {
    if (!agg) return;
    std::shared_ptr<Plugin> plugin = std::move(agg);
    aggregator_rt_ = MakeRuntime(plugin, PluginPoolKind::kProcess, false, true);
    aggregator_rt_->emit = [this](DataBatchPtr batch) {
        return DeliverToSinks(std::move(batch));
    };
    std::unique_lock<std::shared_mutex> lock(topology_mutex_);
    all_runtimes_.push_back(aggregator_rt_);
}

void Pipeline::AddSink(std::unique_ptr<SinkPlugin> sink) {
    if (!sink) return;
    AddSinkShared(std::shared_ptr<SinkPlugin>(sink.release()));
}

void Pipeline::AddSinkShared(std::shared_ptr<SinkPlugin> sink) {
    if (!sink) return;
    std::shared_ptr<Plugin> plugin = std::move(sink);
    auto runtime = MakeRuntime(plugin, PluginPoolKind::kSink, false, false);
    runtime->emit = nullptr;
    std::unique_lock<std::shared_mutex> lock(topology_mutex_);
    sinks_.push_back(runtime);
    all_runtimes_.push_back(runtime);
}

std::shared_ptr<PluginRuntime> Pipeline::FindRuntime(
    const std::string& name) const {
    std::shared_lock<std::shared_mutex> lock(topology_mutex_);
    for (const auto& runtime : all_runtimes_) {
        if (runtime && runtime->plugin && runtime->plugin->Name() == name) {
            return runtime;
        }
    }
    return nullptr;
}

Status Pipeline::PausePlugin(const std::string& name) {
    auto runtime = FindRuntime(name);
    if (!runtime) {
        return Status::Error(StatusCode::kNotFound,
                             "pipeline has no plugin named " + name);
    }
    runtime->paused.store(true, std::memory_order_release);
    if (auto* pool = PoolFor(*runtime)) {
        // 管理操作允许等待整个池空闲：它只发生在配置变更/暂停路径。
        if (!pool->WaitIdle(std::chrono::milliseconds(5000))) {
            return Status::Error(StatusCode::kUnavailable,
                                 "timed out waiting for plugin turn: " + name);
        }
    }
    return runtime->plugin->Pause();
}

Status Pipeline::ResumePlugin(const std::string& name) {
    auto runtime = FindRuntime(name);
    if (!runtime) {
        return Status::Error(StatusCode::kNotFound,
                             "pipeline has no plugin named " + name);
    }
    Status status = runtime->plugin->Resume();
    runtime->paused.store(false, std::memory_order_release);
    // Source 恢复后立即补一次采集，避免等待下一个定时器周期。
    if (status.ok() && runtime->is_source) {
        if (auto* pool = PoolFor(*runtime)) pool->Schedule(runtime);
    }
    return status;
}

bool Pipeline::Deliver(const std::shared_ptr<PluginRuntime>& target,
                       DataBatchPtr batch) {
    if (!target || !batch) return false;
    if (!target->input.TryEnqueue(std::move(batch))) {
        local_errors_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (auto* pool = PoolFor(*target)) {
        pool->Schedule(target);
    }
    return true;
}

bool Pipeline::DeliverToFirstStage(DataBatchPtr batch) {
    if (!processors_.empty()) {
        return Deliver(processors_.front(), std::move(batch));
    }
    if (aggregator_rt_) {
        return Deliver(aggregator_rt_, std::move(batch));
    }
    return DeliverToSinks(std::move(batch));
}

bool Pipeline::DeliverFromProcessor(size_t index, DataBatchPtr batch) {
    if (index + 1 < processors_.size()) {
        return Deliver(processors_[index + 1], std::move(batch));
    }
    if (aggregator_rt_) {
        return Deliver(aggregator_rt_, std::move(batch));
    }
    return DeliverToSinks(std::move(batch));
}

bool Pipeline::DeliverToSinks(DataBatchPtr batch) {
    std::vector<std::shared_ptr<PluginRuntime>> sinks;
    {
        std::shared_lock<std::shared_mutex> lock(topology_mutex_);
        sinks = sinks_;
    }
    bool all_ok = true;
    for (auto& sink : sinks) {
        // 每个 Sink 需要自己的 shared_ptr 副本。
        DataBatchPtr copy = batch;
        if (!Deliver(sink, std::move(copy))) all_ok = false;
    }
    return all_ok;
}

PluginPool* Pipeline::PoolFor(PluginRuntime& runtime) {
    switch (runtime.kind) {
        case PluginPoolKind::kCollect: return collect_sched_.get();
        case PluginPoolKind::kProcess: return process_sched_.get();
        case PluginPoolKind::kSink: return sink_sched_.get();
    }
    return nullptr;
}

Status Pipeline::Start() {
    if (running_.load(std::memory_order_acquire)) {
        return Status::Error(StatusCode::kAlreadyExists,
                             "Pipeline already running: " + name_);
    }
    if (!source_rt_) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "Pipeline has no source: " + name_);
    }
    {
        std::shared_lock<std::shared_mutex> lock(topology_mutex_);
        if (sinks_.empty()) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "Pipeline has no sinks: " + name_);
        }
    }

    if (!sink_pool_) sink_pool_ = GetFallbackPool();
    if (!collect_pool_) collect_pool_ = sink_pool_;
    if (!process_pool_) process_pool_ = sink_pool_;

    collect_sched_ = std::make_unique<PluginPool>(PluginPoolKind::kCollect,
                                                  collect_pool_);
    process_sched_ = std::make_unique<PluginPool>(PluginPoolKind::kProcess,
                                                  process_pool_);
    sink_sched_ = std::make_unique<PluginPool>(PluginPoolKind::kSink, sink_pool_);

    // 下游 → 上游启动：Sink → Aggregator → Processor（倒序）→ Source。
    std::vector<std::shared_ptr<PluginRuntime>> sinks;
    {
        std::shared_lock<std::shared_mutex> lock(topology_mutex_);
        sinks = sinks_;
    }

    size_t started_sinks = 0;
    for (auto& sink : sinks) {
        auto status = sink->plugin->Start();
        if (!status.ok()) {
            RollbackStart(started_sinks, false, 0, false);
            return Status::Wrap(status, "start sink " + std::string(sink->Name()));
        }
        ++started_sinks;
    }

    bool aggregator_started = false;
    if (aggregator_rt_) {
        auto status = aggregator_rt_->plugin->Start();
        if (!status.ok()) {
            RollbackStart(started_sinks, false, 0, false);
            return Status::Wrap(status, "start aggregator");
        }
        aggregator_started = true;
    }

    size_t started_processors = 0;
    for (size_t i = processors_.size(); i > 0; --i) {
        auto status = processors_[i - 1]->plugin->Start();
        if (!status.ok()) {
            RollbackStart(started_sinks, aggregator_started,
                          started_processors, false);
            return Status::Wrap(status, "start processor");
        }
        ++started_processors;
    }

    auto source_status = source_rt_->plugin->Start();
    if (!source_status.ok()) {
        RollbackStart(started_sinks, aggregator_started, started_processors,
                      false);
        return Status::Wrap(source_status, "start source");
    }

    running_.store(true, std::memory_order_release);

    // 定时器：Source 周期采集 + Aggregator 周期 flush。
    if (timer_wheel_) {
        auto* source = GetSource();
        if (auto_collect_ && source) {
            uint32_t interval_ms = source->IntervalMs();
            if (interval_ms == 0) interval_ms = 1;
            auto id = timer_wheel_->AddRepeating(
                std::chrono::milliseconds(interval_ms), [this] {
                    if (!running_.load(std::memory_order_acquire)) return;
                    if (collect_sched_ && source_rt_) {
                        collect_sched_->Schedule(source_rt_);
                    }
                });
            source_timer_id_ = id;
        }
        if (aggregator_rt_ && FlushIntervalMs() > 0) {
            auto id = timer_wheel_->AddRepeating(
                std::chrono::milliseconds(FlushIntervalMs()),
                [this] { InjectFlush(); });
            flush_timer_id_ = id;
        }
    }

    IL_INFO("Pipeline '{}' started (shared pools, channel capacity={})",
            name_, channel_capacity_);
    return Status::Ok();
}

void Pipeline::RollbackStart(size_t started_sinks, bool aggregator_started,
                             size_t started_processors, bool source_started) {
    if (source_started && source_rt_) source_rt_->plugin->Stop();
    for (size_t i = 0; i < started_processors; ++i) {
        processors_[i]->plugin->Stop();
    }
    if (aggregator_started && aggregator_rt_) aggregator_rt_->plugin->Stop();
    std::shared_lock<std::shared_mutex> lock(topology_mutex_);
    for (size_t i = 0; i < started_sinks && i < sinks_.size(); ++i) {
        sinks_[i]->plugin->Stop();
    }
}

Status Pipeline::Stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        return Status::Ok();
    }

    if (timer_wheel_) {
        if (source_timer_id_ != 0) {
            timer_wheel_->Cancel(source_timer_id_);
            source_timer_id_ = 0;
        }
        if (flush_timer_id_ != 0) {
            timer_wheel_->Cancel(flush_timer_id_);
            flush_timer_id_ = 0;
        }
    }

    // 先暂停 Source，阻止新的 Collect 结果进入管道。
    if (auto* source = GetSource()) {
        source->Pause();
        source->PauseCollection();
    }

    // 排空已有输入；Source 的当前 turn 也必须在 WaitIdle 中被等待。
    DrainAllInputs(std::chrono::seconds(5));

    // 输出 Aggregator 的最后窗口。
    if (aggregator_rt_) {
        aggregator_rt_->input.InjectFlush();
        if (process_sched_) process_sched_->Schedule(aggregator_rt_);
        DrainAllInputs(std::chrono::seconds(2));
    }

    // 停止调度器：之后不会再开始新的 turn。
    StopSchedulers();

    // 上游 → 下游停止插件。
    if (auto* source = GetSource()) source->Stop();
    for (auto& proc : processors_) proc->plugin->Stop();
    if (aggregator_rt_) aggregator_rt_->plugin->Stop();

    std::vector<std::shared_ptr<PluginRuntime>> sinks;
    {
        std::shared_lock<std::shared_mutex> lock(topology_mutex_);
        sinks = sinks_;
    }
    for (auto& sink : sinks) {
        if (auto* plugin = dynamic_cast<SinkPlugin*>(sink->plugin.get())) {
            plugin->Flush();
        }
        sink->plugin->Stop();
    }

    CloseChannels();

    IL_INFO("Pipeline '{}' stopped (enqueued={}, dequeued={}, dropped={}, "
            "flush_injected={})",
            name_, ChannelEnqueued(), ChannelDequeued(), ChannelDropped(),
            ChannelFlushInjected());
    return Status::Ok();
}

void Pipeline::StopSchedulers() {
    if (collect_sched_) collect_sched_->Stop();
    if (process_sched_) process_sched_->Stop();
    if (sink_sched_) sink_sched_->Stop();
}

void Pipeline::CloseChannels() {
    std::vector<std::shared_ptr<PluginRuntime>> all;
    {
        std::shared_lock<std::shared_mutex> lock(topology_mutex_);
        all = all_runtimes_;
    }
    for (auto& runtime : all) runtime->input.Close();
}

bool Pipeline::AllInputsEmpty() const {
    std::shared_lock<std::shared_mutex> lock(topology_mutex_);
    for (const auto& runtime : all_runtimes_) {
        if (runtime->is_source) continue;
        if (runtime->input.SizeApprox() > 0) return false;
    }
    return true;
}

void Pipeline::DrainAllInputs(std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        std::vector<std::shared_ptr<PluginRuntime>> snapshot;
        {
            std::shared_lock<std::shared_mutex> lock(topology_mutex_);
            snapshot = all_runtimes_;
        }
        for (auto& runtime : snapshot) {
            if (runtime->is_source) continue;
            if (runtime->input.SizeApprox() > 0) {
                if (auto* pool = PoolFor(*runtime)) pool->Schedule(runtime);
            }
        }

        if (collect_sched_) collect_sched_->WaitIdle(timeout);
        if (process_sched_) process_sched_->WaitIdle(timeout);
        if (sink_sched_) sink_sched_->WaitIdle(timeout);

        if (AllInputsEmpty()) return;
        if (std::chrono::steady_clock::now() >= deadline) {
            IL_WARN("Pipeline '{}': drain timeout with pending input", name_);
            return;
        }
    }
}

void Pipeline::Enqueue(DataBatchPtr batch) {
    if (!batch || batch->Empty()) return;
    if (!running_.load(std::memory_order_acquire)) return;

    const size_t record_count = batch->Size();
    const bool accepted = DeliverToFirstStage(std::move(batch));
    if (accepted) {
        records_processed_.fetch_add(record_count, std::memory_order_relaxed);
        batches_processed_.fetch_add(1, std::memory_order_relaxed);
    } else {
        IL_WARN("Pipeline '{}': input channel full, data dropped", name_);
    }

    // 反压通知仍以第一个输入通道为准。
    AsyncChannel* ingest = IngestChannel();
    bool bp = ingest ? ingest->IsBackpressured() : false;
    if (bp && source_rt_) {
        if (auto* source = GetSource()) source->OnBackpressure(true);
    }
}

void Pipeline::InjectFlush() {
    if (!running_.load(std::memory_order_acquire)) return;
    if (aggregator_rt_) {
        aggregator_rt_->input.InjectFlush();
        if (process_sched_) process_sched_->Schedule(aggregator_rt_);
        return;
    }
    // 无 Aggregator 时把 flush 交给所有 Sink（调用其 Flush）。
    std::vector<std::shared_ptr<PluginRuntime>> sinks;
    {
        std::shared_lock<std::shared_mutex> lock(topology_mutex_);
        sinks = sinks_;
    }
    for (auto& sink : sinks) {
        sink->input.InjectFlush();
        if (sink_sched_) sink_sched_->Schedule(sink);
    }
}

Status Pipeline::AddSinkRuntime(std::unique_ptr<SinkPlugin> sink) {
    if (!sink) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "Pipeline AddSinkRuntime received null sink");
    }
    if (running_.load(std::memory_order_acquire)) {
        auto status = sink->Start();
        if (!status.ok()) return status;
    }

    std::shared_ptr<Plugin> plugin(sink.release());
    auto runtime = MakeRuntime(plugin, PluginPoolKind::kSink, false, false);
    std::unique_lock<std::shared_mutex> lock(topology_mutex_);
    sinks_.push_back(runtime);
    all_runtimes_.push_back(runtime);
    return Status::Ok();
}

Status Pipeline::RemoveSinkRuntime(const std::string& name) {
    std::shared_ptr<PluginRuntime> removed;
    {
        std::unique_lock<std::shared_mutex> lock(topology_mutex_);
        auto it = std::find_if(sinks_.begin(), sinks_.end(),
                               [&name](const auto& rt) {
                                   return rt && rt->Name() == name;
                               });
        if (it == sinks_.end()) {
            return Status::Error(StatusCode::kNotFound,
                                 "Sink not found in pipeline: " + name);
        }
        removed = *it;
        sinks_.erase(it);
        all_runtimes_.erase(
            std::remove(all_runtimes_.begin(), all_runtimes_.end(), removed),
            all_runtimes_.end());
    }

    // 暂停并拒绝新输入，然后等待可能正在执行的 Write 结束。
    removed->paused.store(true, std::memory_order_release);
    removed->input.Close();
    if (sink_sched_) sink_sched_->WaitIdle(std::chrono::seconds(2));

    if (auto* plugin = dynamic_cast<SinkPlugin*>(removed->plugin.get())) {
        plugin->Flush();
    }
    removed->plugin->Stop();
    return Status::Ok();
}

uint64_t Pipeline::ErrorCount() const {
    uint64_t errors = local_errors_.load(std::memory_order_relaxed);
    std::shared_lock<std::shared_mutex> lock(topology_mutex_);
    for (const auto& runtime : all_runtimes_) {
        errors += runtime->errors.load(std::memory_order_relaxed);
    }
    return errors;
}

AsyncChannel* Pipeline::IngestChannel() const {
    if (!processors_.empty()) return &processors_.front()->input;
    if (aggregator_rt_) return &aggregator_rt_->input;
    std::shared_lock<std::shared_mutex> lock(topology_mutex_);
    if (!sinks_.empty()) return &sinks_.front()->input;
    return nullptr;
}

uint64_t Pipeline::ChannelEnqueued() const {
    auto* ch = IngestChannel();
    return ch ? ch->stats().enqueued.load(std::memory_order_relaxed) : 0;
}
uint64_t Pipeline::ChannelDequeued() const {
    auto* ch = IngestChannel();
    return ch ? ch->stats().dequeued.load(std::memory_order_relaxed) : 0;
}
uint64_t Pipeline::ChannelDropped() const {
    auto* ch = IngestChannel();
    return ch ? ch->stats().dropped.load(std::memory_order_relaxed) : 0;
}
uint64_t Pipeline::ChannelFlushInjected() const {
    auto* ch = IngestChannel();
    return ch ? ch->stats().flush_injected.load(std::memory_order_relaxed) : 0;
}
uint64_t Pipeline::ChannelBackpressureEvents() const {
    auto* ch = IngestChannel();
    return ch ? ch->stats().backpressure_events.load(std::memory_order_relaxed)
              : 0;
}
size_t Pipeline::ChannelSize() const {
    auto* ch = IngestChannel();
    return ch ? ch->SizeApprox() : 0;
}
size_t Pipeline::ChannelCapacity() const {
    auto* ch = IngestChannel();
    return ch ? ch->capacity() : channel_capacity_;
}
bool Pipeline::ChannelBackpressured() const {
    auto* ch = IngestChannel();
    return ch ? ch->IsBackpressured() : false;
}

StatusOr<DataBatchPtr> Pipeline::RunProcessors(DataBatchPtr batch) {
    for (auto& runtime : processors_) {
        auto* proc = dynamic_cast<ProcessorPlugin*>(runtime->plugin.get());
        if (!proc) continue;
        auto result = proc->Process(std::move(batch));
        if (!result.ok()) return result.status();
        batch = std::move(*result);
    }
    return batch;
}

std::vector<std::shared_ptr<SinkPlugin>> Pipeline::GetSinks() const {
    std::shared_lock<std::shared_mutex> lock(topology_mutex_);
    std::vector<std::shared_ptr<SinkPlugin>> result;
    result.reserve(sinks_.size());
    for (auto& runtime : sinks_) {
        if (auto* sink = dynamic_cast<SinkPlugin*>(runtime->plugin.get())) {
            result.push_back(std::shared_ptr<SinkPlugin>(runtime->plugin, sink));
        }
    }
    return result;
}

Status Pipeline::Reconfigure(const ConfigValue& params) {
    bool requires_restart = false;
    auto apply = [&](Plugin& plugin) -> Status {
        auto status = plugin.Reconfigure(params);
        if (!IsReconfigureContinueCode(status.code())) return status;
        if (status.code() == StatusCode::kRequiresRestart) {
            requires_restart = true;
        }
        return Status::Ok();
    };

    if (source_rt_) {
        auto status = apply(*source_rt_->plugin);
        if (!status.ok()) return status;
    }
    for (auto& runtime : processors_) {
        auto status = apply(*runtime->plugin);
        if (!status.ok()) return status;
    }
    if (aggregator_rt_) {
        auto status = apply(*aggregator_rt_->plugin);
        if (!status.ok()) return status;
    }
    {
        std::shared_lock<std::shared_mutex> lock(topology_mutex_);
        for (auto& runtime : sinks_) {
            auto status = apply(*runtime->plugin);
            if (!status.ok()) return status;
        }
    }

    if (requires_restart) {
        return Status(StatusCode::kRequiresRestart,
                      "some parameters require restart to take effect");
    }
    return Status::Ok();
}

}  // namespace illuminator
