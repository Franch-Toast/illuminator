#ifndef ILLUMINATOR_SRC_CORE_WATCHDOG_H_
#define ILLUMINATOR_SRC_CORE_WATCHDOG_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include "src/core/status.h"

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

  explicit Watchdog(size_t max_instances = kMaxInstances) noexcept;
  [[nodiscard]] Status Register(uint32_t instance_id) noexcept;
  [[nodiscard]] Status Unregister(uint32_t instance_id) noexcept;
  [[nodiscard]] Status StepStarted(uint32_t instance_id, uint64_t now_ns) noexcept;
  [[nodiscard]] Status StepFinished(uint32_t instance_id) noexcept;
  void Poll(uint64_t now_ns, uint64_t timeout_ns, uint32_t stall_limit,
            StallAction exhausted_action, WatchdogCallback callback, void* context) noexcept;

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
  std::mutex mutex_;
};

}  // namespace illuminator::core

#endif  // ILLUMINATOR_SRC_CORE_WATCHDOG_H_
