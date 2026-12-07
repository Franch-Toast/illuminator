#include "src/plugin/lifecycle.h"

#include <algorithm>

#include "src/data/status_map.h"

namespace illuminator::plugin {
namespace {

using core::Status;
using core::StatusCode;

Status wrong_state() {
    return Status::Error(StatusCode::kState, "invalid lifecycle state or lane");
}

}  // namespace

Lifecycle::Lifecycle(uint32_t id, const CatalogEntry& entry,
                     const il_plugin_v1& descriptor, core::Clock& clock,
                     data::BatchPool& pool,
                     std::shared_ptr<data::SeriesRegistry::Instance> series,
                     Hooks hooks)
    : id_(id),
      key_(entry.key),
      descriptor_(descriptor),
      needs_root_unmet_(entry.needs_root_unmet),
      clock_(clock),
      host_(clock, pool, std::move(series), std::move(hooks.host)),
      state_changed_(std::move(hooks.state_changed)) {}

Status Lifecycle::capture(il_status result, const char* context) {
    last_error_.clear();
    if (result.code == IL_OK)
        return Status::Ok();
    last_error_ = data::from_abi(result.message);
    if (last_error_.empty())
        last_error_ = context;
    return data::from_abi(result.code, context);
}

void Lifecycle::transition(InstanceState next, il_errc error) noexcept {
    const auto previous = state_.exchange(next);
    if (previous == next)
        return;
    const LifecycleEvent event{id_,           descriptor_.kind,   previous,
                               next,          applied_revision(), error,
                               clock_.NowNs()};
    if (published_) {
        publish_transition(event);
        return;
    }
    try {
        initial_events_.push_back(event);
    } catch (...) {
        host_.notify(IL_SEV_ERROR, data::to_abi("lifecycle_event_failed"), {});
    }
}

void Lifecycle::publish_transition(LifecycleEvent event) noexcept {
    try {
        if (state_changed_)
            state_changed_(event);
    } catch (...) {
        host_.notify(IL_SEV_ERROR, data::to_abi("lifecycle_event_failed"), {});
    }
}

void Lifecycle::publish_initial_transitions() noexcept {
    published_ = true;
    auto events = std::move(initial_events_);
    for (const auto& event : events)
        publish_transition(event);
}

Status Lifecycle::create(std::string_view config) {
    if (!on_management() || state() != InstanceState::kLoaded)
        return wrong_state();
    void* created = nullptr;
    const auto result = capture(
        descriptor_.create(&host_.abi(), data::to_abi(config), &created),
        "create failed");
    if (!result.ok() || !created) {
        if (result.ok())
            last_error_ = "create returned a null instance";
        transition(InstanceState::kFailed,
                   result.ok() ? IL_ERR_INTERNAL : data::to_abi(result).code);
        return result.ok() ? Status::Error(StatusCode::kInternal,
                                           "create returned a null instance")
                           : result;
    }
    instance_ = created;
    host_.bind(instance_);
    transition(InstanceState::kCreated);
    return Status::Ok();
}

Status Lifecycle::configure(std::string_view json, bool dry_run,
                            uint64_t revision,
                            std::chrono::milliseconds timeout) {
    const auto current = state();
    const bool running = current == InstanceState::kRunning;
    if (!on_management() ||
        (current != InstanceState::kCreated &&
         current != InstanceState::kConfigured &&
         current != InstanceState::kPaused &&
         !(running && !dry_run &&
           (descriptor_.capabilities & IL_CAP_HOT_RECONFIGURE)))) {
        return wrong_state();
    }
    if (running) {
        close_gate();
        if (!wait_idle(timeout))
            return timeout_failure();
    }
    const auto status =
        capture(descriptor_.configure(instance_, data::to_abi(json), dry_run),
                "configure failed");
    if (status.ok() && !dry_run) {
        revision_.store(revision);
        if (current == InstanceState::kCreated)
            transition(InstanceState::kConfigured);
    }
    if (running) {
        const std::lock_guard<std::mutex> lock(gate_);
        gate_open_ = true;
    }
    return status;
}

Status Lifecycle::start() {
    const auto current = state();
    if (!on_management() || (current != InstanceState::kConfigured &&
                             current != InstanceState::kPaused)) {
        return wrong_state();
    }
    if (needs_root_unmet_) {
        last_error_ = "effective user is not root";
        host_.notify(IL_SEV_WARN, data::to_abi("permission_denied"),
                     data::to_abi(last_error_));
        transition(InstanceState::kFailed, IL_ERR_PERMISSION);
        return Status::Error(StatusCode::kPermission,
                             "effective user is not root");
    }
    const auto result = capture(descriptor_.start(instance_), "start failed");
    if (!result.ok()) {
        transition(InstanceState::kFailed, data::to_abi(result).code);
        return result;
    }
    started_ = true;
    transition(InstanceState::kRunning);
    const std::lock_guard<std::mutex> lock(gate_);
    gate_open_ = true;
    return Status::Ok();
}

void Lifecycle::close_gate() {
    const std::lock_guard<std::mutex> lock(gate_);
    gate_open_ = false;
    generation_.fetch_add(1);
}

bool Lifecycle::wait_idle(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(gate_);
    return idle_.wait_for(lock, timeout, [this] { return in_flight() == 0; });
}

Status Lifecycle::timeout_failure() {
    timed_out_ = true;
    stopped_cleanly_ = false;
    last_error_ = "plugin step did not finish by the deadline";
    transition(InstanceState::kFailed, IL_ERR_TIMEOUT);
    return Status::Error(StatusCode::kTimeout,
                         "plugin step did not finish by the deadline");
}

Status Lifecycle::pause(std::chrono::milliseconds timeout) {
    if (!on_management() || state() != InstanceState::kRunning)
        return wrong_state();
    close_gate();
    host_.suspend();
    if (!wait_idle(timeout))
        return timeout_failure();
    const auto status = capture(descriptor_.pause(instance_), "pause failed");
    if (!status.ok()) {
        const auto stopped = stop(timeout);
        return stopped.ok() ? status : stopped;
    }
    transition(InstanceState::kPaused);
    return Status::Ok();
}

void Lifecycle::destroy() noexcept {
    if (!instance_)
        return;
    descriptor_.destroy(instance_);
    host_.bind(nullptr);
    instance_ = nullptr;
}

Status Lifecycle::stop(std::chrono::milliseconds timeout) {
    if (!on_management())
        return wrong_state();
    if (state() == InstanceState::kStopped)
        return Status::Ok();
    const bool failed = state() == InstanceState::kFailed;
    close_gate();
    transition(InstanceState::kStopping);
    host_.suspend();
    const bool cancelled = host_.cancel_all();
    if (!wait_idle(timeout))
        return timeout_failure();
    auto status = Status::Ok();
    if (started_) {
        const data::BatchBuilder::Call call(host_.builder(), instance_,
                                            core::Budget{}, true);
        const auto limit = std::clamp<int64_t>(timeout.count(), 0, UINT32_MAX);
        status =
            capture(descriptor_.stop(instance_, static_cast<uint32_t>(limit)),
                    "stop failed");
        stopped_cleanly_ = status.ok() && !timed_out_;
        started_ = false;
    }
    if (!cancelled) {
        transition(InstanceState::kFailed, IL_ERR_STATE);
        return Status::Error(StatusCode::kState,
                             "host callback cancellation failed");
    }
    destroy();
    transition(failed || !status.ok() ? InstanceState::kFailed
                                      : InstanceState::kStopped,
               data::to_abi(status).code);
    return status;
}

void Lifecycle::finish_call() noexcept {
    const std::lock_guard<std::mutex> lock(gate_);
    in_flight_.store(0);
    idle_.notify_all();
}

Lifecycle::StepResult Lifecycle::step(uint64_t expected,
                                      core::Budget budget) noexcept {
    const auto keep_alive = weak_from_this().lock();
    {
        const std::lock_guard<std::mutex> lock(gate_);
        if (!gate_open_ || state() != InstanceState::kRunning ||
            generation() != expected || in_flight()) {
            return {wrong_state(), 0, 0};
        }
        in_flight_.store(1);
    }
    struct CallGuard {
        Lifecycle& owner;
        ~CallGuard() { owner.finish_call(); }
    } guard{*this};

    const data::BatchBuilder::Call call(host_.builder(), instance_, budget);
    StepResult result;
    const auto abi_result =
        descriptor_.step(instance_, budget.max_step_us, &result.flags);
    result.bytes_written = call.bytes_written();
    // Note:.agents/notes/implemented/architecture/2026-11-26-adr-006-cooperative-step-budget.md
    if (result.flags & IL_STEP_MORE)
        step_more_ignored_.fetch_add(1);
    if (abi_result.code != IL_OK) {
        step_errors_.fetch_add(1);
        host_.notify(IL_SEV_ERROR, data::to_abi("step_error"),
                     abi_result.message);
        result.status = data::from_abi(abi_result.code, "step failed");
    }
    return result;
}

}  // namespace illuminator::plugin
