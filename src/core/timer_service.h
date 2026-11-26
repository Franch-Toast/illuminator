#ifndef ILLUMINATOR_SRC_CORE_TIMER_SERVICE_H_
#define ILLUMINATOR_SRC_CORE_TIMER_SERVICE_H_

#include <cstddef>
#include <cstdint>
#include <vector>

#include "src/core/clock.h"
#include "src/core/reactor.h"
#include "src/core/status.h"
#include "src/core/timer_fd.h"

namespace illuminator::core {

using TimerCallback = void (*)(void* context, uint64_t scheduled_ns, uint64_t now_ns);
using TimerId = uint64_t;

class TimerService {
 public:
  explicit TimerService(Clock& clock, TimerFd& timer_fd, size_t capacity = 4096);
  TimerService(const TimerService&) = delete;
  TimerService& operator=(const TimerService&) = delete;
  ~TimerService();

  [[nodiscard]] Status Attach(Reactor& reactor) noexcept;
  [[nodiscard]] Status ScheduleAt(uint64_t deadline_ns, uint64_t period_ns,
                                  TimerCallback callback, void* context,
                                  TimerId* out_id) noexcept;
  [[nodiscard]] Status ScheduleAfter(uint64_t delay_ns, TimerCallback callback,
                                     void* context, TimerId* out_id) noexcept;
  [[nodiscard]] Status Cancel(TimerId id) noexcept;

  void DispatchDue(uint64_t now_ns) noexcept;
  size_t size() const noexcept { return heap_.size(); }

 private:
  struct Entry {
    TimerId id;
    uint64_t deadline_ns;
    uint64_t period_ns;
    TimerCallback callback;
    void* context;
  };

  static void OnReadable(void* context, uint32_t events);
  static void OnError(void* context, StatusCode error);
  void SiftUp(size_t index) noexcept;
  void SiftDown(size_t index) noexcept;
  Entry PopTop() noexcept;
  void Push(const Entry& entry) noexcept;
  [[nodiscard]] Status ArmNext() noexcept;

  Clock& clock_;
  TimerFd& timer_fd_;
  Reactor* reactor_ = nullptr;
  std::vector<Entry> heap_;
  size_t capacity_;
  TimerId next_id_ = 1;
  TimerId current_id_ = 0;
  bool current_cancelled_ = false;
};

}  // namespace illuminator::core

#endif  // ILLUMINATOR_SRC_CORE_TIMER_SERVICE_H_
