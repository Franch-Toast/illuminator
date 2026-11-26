#ifndef ILLUMINATOR_SRC_CORE_SCHEDULER_H_
#define ILLUMINATOR_SRC_CORE_SCHEDULER_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

#include "src/core/budget.h"
#include "src/core/status.h"

namespace illuminator::core {

enum class Band : uint8_t { kControl = 0, kRealtime = 1, kNormal = 2, kBackground = 3 };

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

class Scheduler {
 public:
  // All methods are serialized by the reactor lane. Workers report completion through Post.
  static constexpr size_t kMaxInstances = 256;
  static constexpr size_t kTasksPerInstance = 64;

  explicit Scheduler(size_t max_instances = kMaxInstances);
  Scheduler(const Scheduler&) = delete;
  Scheduler& operator=(const Scheduler&) = delete;

  [[nodiscard]] Status Register(uint32_t instance_id, Band band, Budget budget,
                                InstanceHandle* out_handle) noexcept;
  [[nodiscard]] Status Unregister(InstanceHandle handle) noexcept;
  [[nodiscard]] Status Enqueue(InstanceHandle handle, ScheduledTask task) noexcept;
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
    bool in_flight = false;
    uint64_t over_budget_steps = 0;
    uint64_t budget_exhausted_steps = 0;
  };

  struct BandQueue {
    std::array<uint16_t, kMaxInstances> slots{};
    size_t head = 0;
    size_t count = 0;
  };

  bool Resolve(InstanceHandle handle, Slot** out_slot) noexcept;
  bool Resolve(InstanceHandle handle, const Slot** out_slot) const noexcept;
  void QueueSlot(size_t slot_index, Slot& slot) noexcept;
  bool PopBand(Band band, uint16_t* out_slot) noexcept;

  size_t max_instances_;
  std::unique_ptr<Slot[]> slots_;
  std::array<BandQueue, 4> bands_{};
  uint8_t next_band_ = 3;
};

}  // namespace illuminator::core

#endif  // ILLUMINATOR_SRC_CORE_SCHEDULER_H_
