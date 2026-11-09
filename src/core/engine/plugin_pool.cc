// ============================================================================
// PluginPool 实现 — 每插件串行、池内 FIFO、预算让出
// ============================================================================

#include "core/engine/plugin_pool.h"

#include <algorithm>
#include <utility>
#include <vector>

#include "core/common/logging.h"
#include "plugin/api/aggregator_plugin.h"
#include "plugin/api/processor_plugin.h"
#include "plugin/api/sink_plugin.h"
#include "plugin/api/source_plugin.h"

namespace illuminator {
namespace {

bool EmitOutput(PluginRuntime& runtime, DataBatchPtr batch) {
    if (!batch || batch->Empty()) return true;
    if (!runtime.emit) return false;
    if (!runtime.emit(std::move(batch))) {
        runtime.dropped_outputs.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return true;
}

}  // namespace

PluginPool::PluginPool(PluginPoolKind kind,
                       std::shared_ptr<ThreadPool> thread_pool)
    : kind_(kind), thread_pool_(std::move(thread_pool)) {}

PluginPool::~PluginPool() { Stop(); }

void PluginPool::Schedule(const std::shared_ptr<PluginRuntime>& runtime) {
    if (!runtime) return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_) return;

    // 已在队列或正在执行：只记录“结束后再跑一次”，不重复排队。
    if (runtime->scheduled.exchange(true, std::memory_order_acq_rel)) {
        runtime->wake_pending.store(true, std::memory_order_release);
        return;
    }

    runtime->state.store(SchedulingState::kReady, std::memory_order_release);
    ready_.push_back(runtime);
    PumpLocked();
}

void PluginPool::Stop() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (stopping_) {
        // 并发/重复 Stop：等待已有任务退出即可。
        idle_cv_.wait(lock, [this] { return submitted_ == 0; });
        return;
    }
    stopping_ = true;

    for (auto& runtime : ready_) {
        runtime->scheduled.store(false, std::memory_order_release);
        runtime->state.store(SchedulingState::kStopped,
                             std::memory_order_release);
    }
    ready_.clear();

    if (capacity_waiter_active_) {
        thread_pool_->CancelWaiter(capacity_waiter_id_);
        capacity_waiter_active_ = false;
        capacity_waiter_id_ = 0;
    }

    idle_cv_.wait(lock, [this] { return submitted_ == 0; });
}

bool PluginPool::WaitIdle(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    return idle_cv_.wait_for(lock, timeout, [this] {
        return ready_.empty() && submitted_ == 0;
    });
}

PluginPool::Stats PluginPool::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    Stats stats;
    stats.ready = ready_.size();
    stats.submitted = submitted_;
    stats.turns = turns_total_;
    stats.errors = errors_total_;
    stats.stopping = stopping_;
    return stats;
}

void PluginPool::PumpLocked() {
    while (!stopping_ && !ready_.empty()) {
        auto runtime = ready_.front();
        auto result = thread_pool_->TrySubmit(
            [this, runtime] { WorkerMain(runtime); });

        if (result == ThreadPool::SubmitResult::kAccepted) {
            ready_.pop_front();
            ++submitted_;
            continue;
        }

        if (result == ThreadPool::SubmitResult::kClosing ||
            result == ThreadPool::SubmitResult::kUnavailable) {
            // 池已关闭：不再尝试调度。已提交任务仍会完成并唤醒等待者。
            stopping_ = true;
            for (auto& rt : ready_) {
                rt->scheduled.store(false, std::memory_order_release);
                rt->state.store(SchedulingState::kStopped,
                                std::memory_order_release);
            }
            ready_.clear();
            idle_cv_.notify_all();
            return;
        }

        // kFull：登记一次性容量等待，然后复查一次；若仍满则等待唤醒。
        if (!capacity_waiter_active_) {
            capacity_waiter_active_ = true;
            capacity_waiter_id_ = thread_pool_->WaitForCapacity([this] {
                std::lock_guard<std::mutex> lock(mutex_);
                capacity_waiter_active_ = false;
                capacity_waiter_id_ = 0;
                PumpLocked();
            });
            // 登记后立即重试，消除“检查容量后、登记前恰好释放”的窗口。
            continue;
        }
        break;
    }
}

void PluginPool::WorkerMain(const std::shared_ptr<PluginRuntime>& runtime) {
    if (!runtime) return;

    bool has_more = false;
    bool should_run = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        should_run = !stopping_;
    }
    if (should_run) {
        has_more = ExecuteTurn(*runtime, TurnBudget{});
    }
    FinishTurn(runtime, has_more);
}

void PluginPool::FinishTurn(const std::shared_ptr<PluginRuntime>& runtime,
                            bool has_more_work) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (submitted_ > 0) --submitted_;
    ++turns_total_;
    if (runtime->failed.load(std::memory_order_relaxed)) {
        ++errors_total_;
    }

    if (stopping_) {
        runtime->scheduled.store(false, std::memory_order_release);
        runtime->state.store(SchedulingState::kStopped,
                             std::memory_order_release);
        PumpLocked();
        idle_cv_.notify_all();
        return;
    }

    // 执行期间收到的新输入通过 wake_pending 记录；input 非空也说明还需要
    // 继续处理。两者都满足时才回到 Idle。
    const bool woke = runtime->wake_pending.exchange(false,
                                                    std::memory_order_acq_rel);
    const bool has_input = runtime->input.SizeApprox() > 0;
    if (has_more_work || woke || has_input) {
        runtime->state.store(SchedulingState::kReady,
                             std::memory_order_release);
        ready_.push_back(runtime);
    } else {
        runtime->scheduled.store(false, std::memory_order_release);
        runtime->state.store(runtime->paused.load(std::memory_order_relaxed)
                                 ? SchedulingState::kIdle
                                 : SchedulingState::kIdle,
                             std::memory_order_release);
    }

    PumpLocked();
    idle_cv_.notify_all();
}

// ============================================================================
// ExecuteTurn — 执行一次有预算的业务 turn
// ============================================================================
bool PluginPool::ExecuteTurn(PluginRuntime& runtime,
                             const TurnBudget& budget) {
    if (!runtime.plugin) return false;
    if (runtime.paused.load(std::memory_order_acquire)) {
        runtime.state.store(SchedulingState::kIdle, std::memory_order_release);
        return false;
    }

    runtime.state.store(SchedulingState::kRunning, std::memory_order_release);
    const auto deadline =
        std::chrono::steady_clock::now() + budget.max_time;
    size_t processed = 0;
    size_t processed_bytes = 0;

    auto budget_left = [&]() {
        return processed < budget.max_batches &&
               processed_bytes < budget.max_bytes &&
               std::chrono::steady_clock::now() < deadline;
    };

    // ---- Source：每次 turn 只采集一次，避免在 worker 中长时间循环 ----
    if (runtime.kind == PluginPoolKind::kCollect) {
        auto* source = dynamic_cast<SourcePlugin*>(runtime.plugin.get());
        if (source) {
            auto result = source->Collect();
            if (result.ok()) {
                EmitOutput(runtime, std::move(result.value()));
            } else if (result.status().code() != StatusCode::kUnimplemented) {
                runtime.errors.fetch_add(1, std::memory_order_relaxed);
                runtime.failed.store(true, std::memory_order_release);
                IL_WARN("{}: Collect failed: {}", runtime.Name(),
                        result.status().ToString());
            }
        }
        runtime.turns.fetch_add(1, std::memory_order_relaxed);
        runtime.state.store(SchedulingState::kIdle, std::memory_order_release);
        return false;
    }

    // ---- Processor / Aggregator / Sink：按预算消费输入 ----
    auto* processor = dynamic_cast<ProcessorPlugin*>(runtime.plugin.get());
    auto* aggregator = dynamic_cast<AggregatorPlugin*>(runtime.plugin.get());
    auto* sink = dynamic_cast<SinkPlugin*>(runtime.plugin.get());

    while (budget_left()) {
        auto item = runtime.input.TryDequeue();
        if (!item.has_value()) break;

        bool is_flush = std::holds_alternative<FlushSentinel>(*item);
        DataBatchPtr batch;
        if (!is_flush) {
            batch = std::move(std::get<DataBatchPtr>(*item));
            processed_bytes += batch ? batch->RetainedBytes() : 0;
        }
        ++processed;

        if (is_flush) {
            if (aggregator) {
                auto flushed = aggregator->Flush();
                if (flushed.ok()) {
                    for (auto& out : flushed.value()) {
                        EmitOutput(runtime, std::move(out));
                    }
                } else {
                    runtime.errors.fetch_add(1, std::memory_order_relaxed);
                    runtime.failed.store(true, std::memory_order_release);
                }
            } else if (sink) {
                auto status = sink->Flush();
                if (!status.ok()) {
                    runtime.errors.fetch_add(1, std::memory_order_relaxed);
                    runtime.failed.store(true, std::memory_order_release);
                }
            }
            continue;
        }

        if (!batch) continue;
        runtime.batches.fetch_add(1, std::memory_order_relaxed);

        if (processor) {
            auto result = processor->Process(std::move(batch));
            if (result.ok()) {
                EmitOutput(runtime, std::move(result.value()));
            } else {
                runtime.errors.fetch_add(1, std::memory_order_relaxed);
                runtime.failed.store(true, std::memory_order_release);
                IL_WARN("{}: Process failed: {}", runtime.Name(),
                        result.status().ToString());
            }
        } else if (aggregator) {
            auto status = aggregator->Add(batch);
            if (!status.ok()) {
                runtime.errors.fetch_add(1, std::memory_order_relaxed);
                runtime.failed.store(true, std::memory_order_release);
            } else if (aggregator->FlushIntervalMs() == 0) {
                auto flushed = aggregator->Flush();
                if (flushed.ok()) {
                    for (auto& out : flushed.value()) {
                        EmitOutput(runtime, std::move(out));
                    }
                }
            }
        } else if (sink) {
            auto status = sink->Write(std::move(batch));
            if (!status.ok()) {
                runtime.errors.fetch_add(1, std::memory_order_relaxed);
                runtime.failed.store(true, std::memory_order_release);
                IL_WARN("{}: Write failed: {}", runtime.Name(),
                        status.ToString());
            }
        }
    }

    runtime.turns.fetch_add(1, std::memory_order_relaxed);

    const bool more = runtime.input.SizeApprox() > 0;
    runtime.state.store(more ? SchedulingState::kReady
                             : SchedulingState::kIdle,
                        std::memory_order_release);
    return more;
}

}  // namespace illuminator
