#ifndef ILLUMINATOR_SRC_CORE_WATCHDOG_H_
#define ILLUMINATOR_SRC_CORE_WATCHDOG_H_

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include "src/core/status.h"
#include "src/core/timer_service.h"

namespace illuminator::core {

enum class StallAction : uint8_t { kObserve, kStop, kQuarantine };

struct StallEvent {
    uint32_t instance_id;
    uint32_t consecutive_stalls;
    StallAction action;
};

using WatchdogCallback = void (*)(void* context, const StallEvent& event);

class Watchdog {
   public:
    static constexpr size_t kMaxInstances = 256;

    struct Options {
        uint64_t timeout_ns = 3000000000ULL;
        uint32_t stall_limit = 3;
        uint32_t quarantine_after = 6;
    };
    struct Hooks {
        WatchdogCallback event = nullptr;
        // Must enqueue requests onto the management lane, never call blocking
        // stop/destroy on the Reactor. Both actions are independently
        // observable.
        void (*request_stop)(void*, uint32_t) = nullptr;
        void (*request_quarantine)(void*, uint32_t) = nullptr;
        void* context = nullptr;
    };
    explicit Watchdog(size_t max_instances = kMaxInstances) noexcept;
    ~Watchdog();
    // Start/Stop/Poll are Reactor-lane operations. timers must outlive this
    // object. Start installs the documented one-second periodic timer.
    [[nodiscard]] Status Start(TimerService& timers, Options options,
                               Hooks hooks) noexcept;
    void Stop() noexcept;
    void Poll(uint64_t now_ns) noexcept;
    uint64_t stalled_count() const noexcept { return stalled_count_.load(); }
    uint64_t stop_requests() const noexcept { return stop_requests_.load(); }
    uint64_t quarantine_requests() const noexcept {
        return quarantine_requests_.load();
    }
    uint32_t consecutive_stalls(uint32_t instance_id) const noexcept;
    [[nodiscard]] Status Register(uint32_t instance_id) noexcept;
    [[nodiscard]] Status Unregister(uint32_t instance_id) noexcept;
    [[nodiscard]] Status StepStarted(uint32_t instance_id,
                                     uint64_t now_ns) noexcept;
    [[nodiscard]] Status StepFinished(uint32_t instance_id) noexcept;
    // Compatibility observer; Start/Poll(now) is the action-producing runtime
    // path.
    void Poll(uint64_t now_ns, uint64_t timeout_ns, uint32_t stall_limit,
              StallAction exhausted_action, WatchdogCallback callback,
              void* context) noexcept;

   private:
    struct Entry {
        uint32_t instance_id = 0;
        uint64_t running_since_ns = 0;
        uint32_t consecutive_stalls = 0;
        bool occupied = false;
        bool running = false;
    };

    size_t max_instances_;
    std::array<Entry, kMaxInstances> entries_{};
    mutable std::mutex mutex_;
    TimerService* timers_ = nullptr;
    TimerId timer_id_ = 0;
    Options options_;
    Hooks hooks_;
    std::atomic<uint64_t> stalled_count_{0};
    std::atomic<uint64_t> stop_requests_{0};
    std::atomic<uint64_t> quarantine_requests_{0};
};

}  // namespace illuminator::core

#endif  // ILLUMINATOR_SRC_CORE_WATCHDOG_H_
