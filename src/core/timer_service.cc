#include "src/core/timer_service.h"

#include <algorithm>

namespace illuminator::core {

// Note:.agents/notes/implemented/architecture/2026-11-26-adr-007-timerfd-min-heap.md
TimerService::TimerService(Clock& clock, TimerFd& timer_fd, size_t capacity)
    : clock_(clock), timer_fd_(timer_fd), capacity_(capacity) {
    heap_.reserve(capacity_);
    due_.reserve(capacity_ * kMaxBackfill);
    requests_.reserve(capacity_ * kMaxBackfill);
}

TimerService::TimerService(Clock& clock, TimerFd& timer_fd,
                           Scheduler& scheduler, size_t capacity)
    : TimerService(clock, timer_fd, capacity) {
    scheduler_ = &scheduler;
}

TimerService::~TimerService() {
    if (reactor_ != nullptr) {
        const Status status = reactor_->Unwatch(timer_fd_.fd());
        (void)status;
    }
}

Status TimerService::Attach(Reactor& reactor) noexcept {
    if (reactor_ != nullptr) {
        return Status::Error(StatusCode::kState,
                             "timer service already attached");
    }
    const Status status =
        reactor.Watch(timer_fd_.fd(), kReadable, &TimerService::OnReadable,
                      &TimerService::OnError, this);
    if (!status.ok())
        return status;
    reactor_ = &reactor;
    return ArmNext();
}

Status TimerService::ScheduleAt(uint64_t deadline_ns, uint64_t period_ns,
                                TimerCallback callback, void* context,
                                TimerId* out_id,
                                MisfirePolicy policy) noexcept {
    if (!callback)
        return Status::Error(StatusCode::kInvalidArgument,
                             "timer callback is null");
    return Schedule(Entry{0, deadline_ns, period_ns, callback, context, policy},
                    out_id);
}

Status TimerService::ScheduleTaskAt(uint64_t deadline_ns, uint64_t period_ns,
                                    InstanceHandle instance, ScheduledTask task,
                                    TimerId* out_id,
                                    MisfirePolicy policy) noexcept {
    if (!scheduler_ || !task.callback)
        return Status::Error(StatusCode::kInvalidArgument,
                             "missing scheduler or task");
    Entry entry{0, deadline_ns, period_ns, nullptr, nullptr, policy};
    entry.request = {instance, task, deadline_ns};
    return Schedule(entry, out_id);
}

Status TimerService::Schedule(Entry entry, TimerId* out_id) noexcept {
    if (!out_id || entry.deadline_ns == 0 ||
        entry.policy > MisfirePolicy::kBackfill)
        return Status::Error(StatusCode::kInvalidArgument,
                             "invalid timer arguments");
    if (heap_.size() == capacity_)
        return Status::Error(StatusCode::kQuota, "timer capacity exceeded");
    entry.id = next_id_++;
    Push(entry);
    *out_id = entry.id;
    return ArmNext();
}

Status TimerService::ScheduleAfter(uint64_t delay_ns, TimerCallback callback,
                                   void* context, TimerId* out_id) noexcept {
    const uint64_t now_ns = clock_.NowNs();
    if (delay_ns > UINT64_MAX - now_ns) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "timer deadline overflow");
    }
    return ScheduleAt(now_ns + delay_ns, 0, callback, context, out_id);
}

Status TimerService::Cancel(TimerId id) noexcept {
    if (id == 0)
        return Status::Error(StatusCode::kInvalidArgument, "invalid timer id");
    bool pending = false;
    for (auto& entry : due_) {
        if (entry.id != id)
            continue;
        entry.callback = nullptr;
        entry.request.task.callback = nullptr;
        pending = true;
    }
    for (size_t index = 0; index < heap_.size(); ++index) {
        if (heap_[index].id != id)
            continue;
        heap_[index] = heap_.back();
        heap_.pop_back();
        if (index < heap_.size()) {
            SiftDown(index);
            SiftUp(index);
        }
        return ArmNext();
    }
    return pending ? Status::Ok()
                   : Status::Error(StatusCode::kInvalidArgument,
                                   "timer id not found");
}

void TimerService::DispatchDue(uint64_t now_ns) noexcept {
    if (dispatching_)
        return;
    dispatching_ = true;
    due_.clear();
    requests_.clear();
    // Collect and advance every timer before calling user code. Callbacks can
    // cancel peers (including already collected timers) or schedule the next
    // tick.
    while (!heap_.empty() && heap_.front().deadline_ns <= now_ns) {
        Entry entry = PopTop();
        const uint64_t missed =
            entry.period_ns ? (now_ns - entry.deadline_ns) / entry.period_ns
                            : 0;
        const bool skip =
            entry.policy == MisfirePolicy::kSkip && entry.deadline_ns < now_ns;
        const size_t count = skip ? 0
                             : entry.policy == MisfirePolicy::kBackfill
                                 ? static_cast<size_t>(std::min<uint64_t>(
                                       missed, kMaxBackfill - 1)) +
                                       1
                                 : 1;
        for (size_t i = 0; i < count; ++i) {
            Entry fire = entry;
            fire.deadline_ns += i * entry.period_ns;
            fire.request.deadline_ns = fire.deadline_ns;
            due_.push_back(fire);
        }
        if (entry.period_ns != 0) {
            // First absolute deadline strictly after now; preserve the original
            // phase even after a misfire. Avoid both multiplication and
            // addition overflow.
            const uint64_t advance =
                entry.period_ns -
                (now_ns - entry.deadline_ns) % entry.period_ns;
            if (advance <= UINT64_MAX - now_ns) {
                entry.deadline_ns = now_ns + advance;
                Push(entry);
            }
        }
    }
    for (const auto& entry : due_) {
        if (entry.callback)
            entry.callback(entry.context, entry.deadline_ns, now_ns);
    }
    // Callback timers may have cancelled scheduled tasks in this same tick.
    for (const auto& entry : due_) {
        if (entry.request.task.callback)
            requests_.push_back(entry.request);
    }
    if (!requests_.empty()) {
        ++batch_dispatches_;
        const auto status = scheduler_->EnqueueBatch(requests_.data(),
                                                     requests_.size(), ++tick_);
        (void)status;  // Partial admission is recorded by the scheduler.
    }
    due_.clear();
    dispatching_ = false;
    const Status status = ArmNext();
    (void)status;
}

void TimerService::OnReadable(void* context, uint32_t events) {
    auto* service = static_cast<TimerService*>(context);
    if ((events & kReadable) == 0)
        return;
    ++service->readable_wakeups_;
    const Status status = service->timer_fd_.Consume();
    if (status.ok())
        service->DispatchDue(service->clock_.NowNs());
    if (service->reactor_ != nullptr) {
        const Status rearm_status =
            service->reactor_->Rearm(service->timer_fd_.fd(), kReadable);
        (void)rearm_status;
    }
}

void TimerService::OnError(void* context, StatusCode error) {
    (void)context;
    (void)error;
}

void TimerService::SiftUp(size_t index) noexcept {
    while (index > 0) {
        const size_t parent = (index - 1) / 2;
        if (heap_[parent].deadline_ns <= heap_[index].deadline_ns)
            break;
        std::swap(heap_[parent], heap_[index]);
        index = parent;
    }
}

void TimerService::SiftDown(size_t index) noexcept {
    for (;;) {
        const size_t left = index * 2 + 1;
        const size_t right = left + 1;
        size_t smallest = index;
        if (left < heap_.size() &&
            heap_[left].deadline_ns < heap_[smallest].deadline_ns) {
            smallest = left;
        }
        if (right < heap_.size() &&
            heap_[right].deadline_ns < heap_[smallest].deadline_ns) {
            smallest = right;
        }
        if (smallest == index)
            break;
        std::swap(heap_[smallest], heap_[index]);
        index = smallest;
    }
}

TimerService::Entry TimerService::PopTop() noexcept {
    Entry top = heap_.front();
    heap_.front() = heap_.back();
    heap_.pop_back();
    if (!heap_.empty())
        SiftDown(0);
    return top;
}

void TimerService::Push(const Entry& entry) noexcept {
    heap_.push_back(entry);
    SiftUp(heap_.size() - 1);
}

Status TimerService::ArmNext() noexcept {
    return timer_fd_.ArmAt(heap_.empty() ? 0 : heap_.front().deadline_ns);
}

}  // namespace illuminator::core
