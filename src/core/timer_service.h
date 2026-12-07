#ifndef ILLUMINATOR_SRC_CORE_TIMER_SERVICE_H_
#define ILLUMINATOR_SRC_CORE_TIMER_SERVICE_H_

#include <cstddef>
#include <cstdint>
#include <vector>

#include "src/core/clock.h"
#include "src/core/reactor.h"
#include "src/core/status.h"
#include "src/core/scheduler.h"
#include "src/core/timer_fd.h"

namespace illuminator::core {

using TimerCallback = void (*)(void* context, uint64_t scheduled_ns,
                               uint64_t now_ns);
using TimerId = uint64_t;
// FireOnce executes one late callback; Skip drops a late callback; Backfill
// executes at most kMaxBackfill original deadlines. All retain absolute phase.
enum class MisfirePolicy : uint8_t { kFireOnce, kSkip, kBackfill };

class TimerService {
   public:
    explicit TimerService(Clock& clock, TimerFd& timer_fd,
                          size_t capacity = 4096);
    TimerService(Clock& clock, TimerFd& timer_fd, Scheduler& scheduler,
                 size_t capacity = 4096);
    TimerService(const TimerService&) = delete;
    TimerService& operator=(const TimerService&) = delete;
    ~TimerService();

    [[nodiscard]] Status Attach(Reactor& reactor) noexcept;
    [[nodiscard]] Status ScheduleAt(
        uint64_t deadline_ns, uint64_t period_ns, TimerCallback callback,
        void* context, TimerId* out_id,
        MisfirePolicy policy = MisfirePolicy::kFireOnce) noexcept;
    // Step timers use one EnqueueBatch per DispatchDue. Backfilled step
    // triggers also coalesce to one pending tick per instance; callback timers
    // retain every backfill callback. Scheduler must outlive this service.
    [[nodiscard]] Status ScheduleTaskAt(
        uint64_t deadline_ns, uint64_t period_ns, InstanceHandle instance,
        ScheduledTask task, TimerId* out_id,
        MisfirePolicy policy = MisfirePolicy::kFireOnce) noexcept;
    [[nodiscard]] Status ScheduleAfter(uint64_t delay_ns,
                                       TimerCallback callback, void* context,
                                       TimerId* out_id) noexcept;
    [[nodiscard]] Status Cancel(TimerId id) noexcept;

    void DispatchDue(uint64_t now_ns) noexcept;
    size_t size() const noexcept { return heap_.size(); }
    uint64_t now_ns() const noexcept { return clock_.NowNs(); }
    uint64_t batch_dispatches() const noexcept { return batch_dispatches_; }
    uint64_t readable_wakeups() const noexcept { return readable_wakeups_; }
    static constexpr size_t kMaxBackfill = 8;

   private:
    struct Entry {
        TimerId id;
        uint64_t deadline_ns;
        uint64_t period_ns;
        TimerCallback callback;
        void* context;
        MisfirePolicy policy = MisfirePolicy::kFireOnce;
        ScheduledRequest request{};
    };

    Status Schedule(Entry entry, TimerId* out_id) noexcept;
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
    // Reactor-lane storage is reserved at construction, including bounded
    // backfill.
    Scheduler* scheduler_ = nullptr;
    std::vector<Entry> due_;
    std::vector<ScheduledRequest> requests_;
    bool dispatching_ = false;
    uint64_t tick_ = 0;
    uint64_t batch_dispatches_ = 0;
    uint64_t readable_wakeups_ = 0;
};

}  // namespace illuminator::core

#endif  // ILLUMINATOR_SRC_CORE_TIMER_SERVICE_H_
