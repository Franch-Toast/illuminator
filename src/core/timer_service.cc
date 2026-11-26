#include "src/core/timer_service.h"

#include <algorithm>

namespace illuminator::core {

TimerService::TimerService(Clock& clock, TimerFd& timer_fd, size_t capacity)
    : clock_(clock), timer_fd_(timer_fd), capacity_(capacity) {
  heap_.reserve(capacity_);
}

TimerService::~TimerService() {
  if (reactor_ != nullptr) {
    const Status status = reactor_->Unwatch(timer_fd_.fd());
    (void)status;
  }
}

Status TimerService::Attach(Reactor& reactor) noexcept {
  if (reactor_ != nullptr) {
    return Status::Error(StatusCode::kState, "timer service already attached");
  }
  const Status status = reactor.Watch(timer_fd_.fd(), kReadable, &TimerService::OnReadable,
                                      &TimerService::OnError, this);
  if (!status.ok()) return status;
  reactor_ = &reactor;
  return ArmNext();
}

Status TimerService::ScheduleAt(uint64_t deadline_ns, uint64_t period_ns,
                                TimerCallback callback, void* context,
                                TimerId* out_id) noexcept {
  if (callback == nullptr || out_id == nullptr || deadline_ns == 0) {
    return Status::Error(StatusCode::kInvalidArgument, "invalid timer arguments");
  }
  if (heap_.size() == capacity_) {
    return Status::Error(StatusCode::kQuota, "timer capacity exceeded");
  }
  const TimerId id = next_id_++;
  Push(Entry{id, deadline_ns, period_ns, callback, context});
  *out_id = id;
  return ArmNext();
}

Status TimerService::ScheduleAfter(uint64_t delay_ns, TimerCallback callback,
                                   void* context, TimerId* out_id) noexcept {
  const uint64_t now_ns = clock_.NowNs();
  if (delay_ns > UINT64_MAX - now_ns) {
    return Status::Error(StatusCode::kInvalidArgument, "timer deadline overflow");
  }
  return ScheduleAt(now_ns + delay_ns, 0, callback, context, out_id);
}

Status TimerService::Cancel(TimerId id) noexcept {
  if (id == 0) return Status::Error(StatusCode::kInvalidArgument, "invalid timer id");
  if (id == current_id_) {
    current_cancelled_ = true;
    return Status::Ok();
  }
  for (size_t index = 0; index < heap_.size(); ++index) {
    if (heap_[index].id != id) continue;
    heap_[index] = heap_.back();
    heap_.pop_back();
    if (index < heap_.size()) {
      SiftDown(index);
      SiftUp(index);
    }
    return ArmNext();
  }
  return Status::Error(StatusCode::kInvalidArgument, "timer id not found");
}

void TimerService::DispatchDue(uint64_t now_ns) noexcept {
  while (!heap_.empty() && heap_.front().deadline_ns <= now_ns) {
    Entry entry = PopTop();
    current_id_ = entry.id;
    current_cancelled_ = false;
    entry.callback(entry.context, entry.deadline_ns, now_ns);
    current_id_ = 0;

    if (entry.period_ns != 0 && !current_cancelled_) {
      if (entry.deadline_ns > UINT64_MAX - entry.period_ns) continue;
      uint64_t next_deadline = entry.deadline_ns + entry.period_ns;
      if (next_deadline <= now_ns) {
        next_deadline = now_ns > UINT64_MAX - entry.period_ns ? UINT64_MAX
                                                              : now_ns + entry.period_ns;
      }
      if (heap_.size() < capacity_) {
        entry.deadline_ns = next_deadline;
        Push(entry);
      }
    }
  }
  const Status status = ArmNext();
  (void)status;
}

void TimerService::OnReadable(void* context, uint32_t events) {
  auto* service = static_cast<TimerService*>(context);
  if ((events & kReadable) == 0) return;
  const Status status = service->timer_fd_.Consume();
  if (status.ok()) service->DispatchDue(service->clock_.NowNs());
  if (service->reactor_ != nullptr) {
    const Status rearm_status = service->reactor_->Rearm(service->timer_fd_.fd(), kReadable);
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
    if (heap_[parent].deadline_ns <= heap_[index].deadline_ns) break;
    std::swap(heap_[parent], heap_[index]);
    index = parent;
  }
}

void TimerService::SiftDown(size_t index) noexcept {
  for (;;) {
    const size_t left = index * 2 + 1;
    const size_t right = left + 1;
    size_t smallest = index;
    if (left < heap_.size() && heap_[left].deadline_ns < heap_[smallest].deadline_ns) {
      smallest = left;
    }
    if (right < heap_.size() && heap_[right].deadline_ns < heap_[smallest].deadline_ns) {
      smallest = right;
    }
    if (smallest == index) break;
    std::swap(heap_[smallest], heap_[index]);
    index = smallest;
  }
}

TimerService::Entry TimerService::PopTop() noexcept {
  Entry top = heap_.front();
  heap_.front() = heap_.back();
  heap_.pop_back();
  if (!heap_.empty()) SiftDown(0);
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
