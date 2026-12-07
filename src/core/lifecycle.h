#ifndef ILLUMINATOR_SRC_CORE_LIFECYCLE_H_
#define ILLUMINATOR_SRC_CORE_LIFECYCLE_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>

#include "src/core/status.h"

namespace illuminator::core {

enum class LifecycleState : uint8_t {
    kCreated,
    kRunning,
    kQuiescing,
    kStopped
};

class LifecycleGate {
   public:
    [[nodiscard]] Status Start() noexcept;
    [[nodiscard]] Status BeginStep() noexcept;
    void EndStep() noexcept;
    [[nodiscard]] Status BeginStop() noexcept;
    [[nodiscard]] Status WaitForQuiescence(std::chrono::milliseconds timeout);

    LifecycleState state() const noexcept {
        return state_.load(std::memory_order_acquire);
    }
    uint32_t in_flight() const noexcept {
        return in_flight_.load(std::memory_order_acquire);
    }

   private:
    void NotifyIfIdle() noexcept;

    std::atomic<LifecycleState> state_{LifecycleState::kCreated};
    std::atomic<uint32_t> in_flight_{0};
    std::mutex wait_mutex_;
    std::condition_variable wait_cv_;
};

}  // namespace illuminator::core

#endif  // ILLUMINATOR_SRC_CORE_LIFECYCLE_H_
