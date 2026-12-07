#include "src/core/watchdog.h"

#include <limits>

namespace illuminator::core {

Watchdog::Watchdog(size_t max_instances) noexcept
    : max_instances_(max_instances == 0
                         ? 1
                         : (max_instances > kMaxInstances ? kMaxInstances
                                                          : max_instances)) {}

Watchdog::~Watchdog() {
    Stop();
}

Status Watchdog::Start(TimerService& timers, Options options,
                       Hooks hooks) noexcept {
    if (timers_)
        return Status::Error(StatusCode::kState, "watchdog already started");
    if (!options.timeout_ns || !options.stall_limit ||
        options.quarantine_after <= options.stall_limit ||
        !hooks.request_stop || !hooks.request_quarantine)
        return Status::Error(StatusCode::kInvalidArgument,
                             "invalid watchdog policy or action hooks");
    constexpr uint64_t period = 1000000000ULL;
    if (timers.now_ns() > UINT64_MAX - period)
        return Status::Error(StatusCode::kInvalidArgument,
                             "watchdog deadline overflow");
    const auto status = timers.ScheduleAt(
        timers.now_ns() + period, period,
        [](void* context, uint64_t, uint64_t now) {
            static_cast<Watchdog*>(context)->Poll(now);
        },
        this, &timer_id_);
    if (!status.ok())
        return status;
    options_ = options;
    hooks_ = hooks;
    timers_ = &timers;
    return Status::Ok();
}

void Watchdog::Stop() noexcept {
    if (timers_) {
        const auto status = timers_->Cancel(timer_id_);
        (void)status;
        timers_ = nullptr;
        timer_id_ = 0;
    }
}

uint32_t Watchdog::consecutive_stalls(uint32_t instance_id) const noexcept {
    const std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& entry : entries_)
        if (entry.occupied && entry.instance_id == instance_id)
            return entry.consecutive_stalls;
    return 0;
}

void Watchdog::Poll(uint64_t now_ns) noexcept {
    if (!timers_)
        return;
    std::array<StallEvent, kMaxInstances> events{};
    size_t count = 0;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        for (auto& entry : entries_) {
            if (!entry.occupied || !entry.running ||
                now_ns < entry.running_since_ns ||
                now_ns - entry.running_since_ns < options_.timeout_ns)
                continue;
            if (entry.consecutive_stalls !=
                std::numeric_limits<uint32_t>::max())
                ++entry.consecutive_stalls;
            StallAction action = StallAction::kObserve;
            if (entry.consecutive_stalls == options_.stall_limit)
                action = StallAction::kStop;
            if (entry.consecutive_stalls == options_.quarantine_after)
                action = StallAction::kQuarantine;
            events[count++] = {entry.instance_id, entry.consecutive_stalls,
                               action};
        }
    }
    const auto hooks = hooks_;
    for (size_t i = 0; i < count; ++i) {
        const auto& event = events[i];
        ++stalled_count_;
        // Requests run outside the lock: a management bridge may finish the
        // step.
        if (event.action == StallAction::kStop) {
            ++stop_requests_;
            hooks.request_stop(hooks.context, event.instance_id);
        } else if (event.action == StallAction::kQuarantine) {
            ++quarantine_requests_;
            hooks.request_quarantine(hooks.context, event.instance_id);
        }
        if (hooks.event)
            hooks.event(hooks.context, event);
    }
}

Status Watchdog::Register(uint32_t instance_id) noexcept {
    if (instance_id == 0)
        return Status::Error(StatusCode::kInvalidArgument,
                             "invalid instance id");
    std::lock_guard<std::mutex> lock(mutex_);
    Entry* free_entry = nullptr;
    for (size_t index = 0; index < max_instances_; ++index) {
        Entry& entry = entries_[index];
        if (entry.occupied && entry.instance_id == instance_id) {
            return Status::Error(StatusCode::kState,
                                 "instance already registered");
        }
        if (!entry.occupied && free_entry == nullptr)
            free_entry = &entry;
    }
    if (free_entry == nullptr)
        return Status::Error(StatusCode::kQuota, "watchdog capacity exceeded");
    *free_entry = Entry{instance_id, 0, 0, true, false};
    return Status::Ok();
}

Status Watchdog::Unregister(uint32_t instance_id) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    for (size_t index = 0; index < max_instances_; ++index) {
        Entry& entry = entries_[index];
        if (!entry.occupied || entry.instance_id != instance_id)
            continue;
        if (entry.running)
            return Status::Error(StatusCode::kState,
                                 "instance step is running");
        entry = Entry{};
        return Status::Ok();
    }
    return Status::Error(StatusCode::kInvalidArgument,
                         "instance not registered");
}

Status Watchdog::StepStarted(uint32_t instance_id, uint64_t now_ns) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    for (size_t index = 0; index < max_instances_; ++index) {
        Entry& entry = entries_[index];
        if (!entry.occupied || entry.instance_id != instance_id)
            continue;
        if (entry.running)
            return Status::Error(StatusCode::kState, "step already running");
        entry.running = true;
        entry.running_since_ns = now_ns;
        return Status::Ok();
    }
    return Status::Error(StatusCode::kInvalidArgument,
                         "instance not registered");
}

Status Watchdog::StepFinished(uint32_t instance_id) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    for (size_t index = 0; index < max_instances_; ++index) {
        Entry& entry = entries_[index];
        if (!entry.occupied || entry.instance_id != instance_id)
            continue;
        entry.running = false;
        entry.running_since_ns = 0;
        entry.consecutive_stalls = 0;
        return Status::Ok();
    }
    return Status::Error(StatusCode::kInvalidArgument,
                         "instance not registered");
}

void Watchdog::Poll(uint64_t now_ns, uint64_t timeout_ns, uint32_t stall_limit,
                    StallAction exhausted_action, WatchdogCallback callback,
                    void* context) noexcept {
    if (callback == nullptr || timeout_ns == 0 || stall_limit == 0)
        return;
    std::array<StallEvent, kMaxInstances> events{};
    size_t event_count = 0;
    {
        std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock())
            return;
        for (size_t index = 0; index < max_instances_; ++index) {
            Entry& entry = entries_[index];
            if (!entry.occupied || !entry.running ||
                now_ns < entry.running_since_ns ||
                now_ns - entry.running_since_ns < timeout_ns) {
                continue;
            }
            ++entry.consecutive_stalls;
            const StallAction action = entry.consecutive_stalls >= stall_limit
                                           ? exhausted_action
                                           : StallAction::kObserve;
            events[event_count++] =
                StallEvent{entry.instance_id, entry.consecutive_stalls, action};
        }
    }
    for (size_t index = 0; index < event_count; ++index)
        callback(context, events[index]);
}

}  // namespace illuminator::core
