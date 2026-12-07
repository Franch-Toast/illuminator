#ifndef ILLUMINATOR_SRC_CORE_SCHEDULER_H_
#define ILLUMINATOR_SRC_CORE_SCHEDULER_H_

#include <array>
#include <atomic>
#include <mutex>
#include <cstddef>
#include <cstdint>
#include <memory>

#include "src/core/budget.h"
#include "src/core/status.h"

namespace illuminator::core {

enum class Band : uint8_t {
    kControl = 0,
    kRealtime = 1,
    kNormal = 2,
    kBackground = 3
};

struct InstanceHandle {
    uint16_t slot = 0;
    uint32_t generation = 0;
};

using ScheduledCallback = void (*)(void* context, const Budget& budget);

struct ScheduledTask {
    ScheduledCallback callback = nullptr;
    void* context = nullptr;
};

struct ScheduledWork {
    InstanceHandle instance;
    uint32_t instance_id = 0;
    ScheduledTask task;
    Budget budget;
};

struct ScheduledRequest {
    InstanceHandle instance;
    ScheduledTask task;
    uint64_t deadline_ns = 0;
};

class Scheduler {
   public:
    // Public operations are thread safe. The mutex protects queues and slot
    // lifetime; the atomic in-flight gate enforces one worker per instance.
    static constexpr size_t kMaxInstances = 256;
    static constexpr size_t kTasksPerInstance = 64;

    explicit Scheduler(size_t max_instances = kMaxInstances,
                       size_t band_reserve = 1);
    Scheduler(const Scheduler&) = delete;
    Scheduler& operator=(const Scheduler&) = delete;

    [[nodiscard]] Status Register(uint32_t instance_id, Band band,
                                  Budget budget,
                                  InstanceHandle* out_handle) noexcept;
    [[nodiscard]] Status Unregister(InstanceHandle handle) noexcept;
    // Management barrier: discard queued work, preserving any in-flight task.
    // Complete must still be called before Unregister can release the slot.
    [[nodiscard]] Status Cancel(InstanceHandle handle) noexcept;
    [[nodiscard]] Status Enqueue(InstanceHandle handle,
                                 ScheduledTask task) noexcept;
    // One timer tick per instance; tick is a monotonically increasing Reactor
    // epoch. Repeated or stale epochs coalesce, even after completion. Ordinary
    // Enqueue calls retain their FIFO semantics. Admission is per instance; a
    // failing batch can still admit other instances, and counts rejected tasks.
    [[nodiscard]] Status EnqueueBatch(const ScheduledRequest* requests,
                                      size_t count, uint64_t tick) noexcept;
    uint64_t dropped_tasks() const noexcept;
    [[nodiscard]] bool TryTake(ScheduledWork* out_work) noexcept;
    [[nodiscard]] Status Complete(InstanceHandle handle, uint32_t elapsed_us,
                                  uint32_t bytes_written) noexcept;
    [[nodiscard]] bool IsInFlight(InstanceHandle handle) const noexcept;
    uint64_t over_budget_steps(InstanceHandle handle) const noexcept;
    uint64_t budget_exhausted_steps(InstanceHandle handle) const noexcept;

   private:
    struct Slot {
        uint32_t instance_id = 0;
        uint32_t generation = 0;
        Band band = Band::kNormal;
        Budget budget;
        std::array<ScheduledTask, kTasksPerInstance> tasks{};
        size_t task_head = 0;
        size_t task_count = 0;
        bool occupied = false;
        bool queued = false;
        std::atomic<bool> in_flight{false};
        std::array<bool, kTasksPerInstance> timer_tasks{};
        bool pending_tick = false;
        bool has_tick = false;
        uint64_t last_tick = 0;
        uint64_t over_budget_steps = 0;
        uint64_t budget_exhausted_steps = 0;
    };

    struct BandQueue {
        std::array<uint16_t, kMaxInstances> slots{};
        size_t head = 0;
        size_t count = 0;
    };

    Status EnqueueLocked(InstanceHandle handle, ScheduledTask task,
                         bool timer) noexcept;
    bool Resolve(InstanceHandle handle, Slot** out_slot) noexcept;
    bool Resolve(InstanceHandle handle, const Slot** out_slot) const noexcept;
    void QueueSlot(size_t slot_index, Slot& slot) noexcept;
    bool PopBand(Band band, uint16_t* out_slot) noexcept;

    size_t max_instances_;
    std::unique_ptr<Slot[]> slots_;
    std::array<BandQueue, 4> bands_{};
    uint8_t next_band_ = 0;
    const size_t band_reserve_;
    size_t band_used_ = 0;
    uint64_t dropped_tasks_ = 0;
    mutable std::mutex mutex_;
};

}  // namespace illuminator::core

#endif  // ILLUMINATOR_SRC_CORE_SCHEDULER_H_
