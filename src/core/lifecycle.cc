#include "src/core/lifecycle.h"

namespace illuminator::core {

Status LifecycleGate::Start() noexcept {
    LifecycleState expected = LifecycleState::kCreated;
    if (!state_.compare_exchange_strong(expected, LifecycleState::kRunning,
                                        std::memory_order_acq_rel)) {
        return Status::Error(StatusCode::kState, "instance is not created");
    }
    return Status::Ok();
}

Status LifecycleGate::BeginStep() noexcept {
    if (state_.load(std::memory_order_acquire) != LifecycleState::kRunning) {
        return Status::Error(StatusCode::kState, "instance is not running");
    }
    uint32_t expected = 0;
    if (!in_flight_.compare_exchange_strong(expected, 1,
                                            std::memory_order_acq_rel)) {
        return Status::Error(StatusCode::kState, "step already in flight");
    }
    if (state_.load(std::memory_order_acquire) != LifecycleState::kRunning) {
        EndStep();
        return Status::Error(StatusCode::kState, "instance is quiescing");
    }
    return Status::Ok();
}

void LifecycleGate::EndStep() noexcept {
    in_flight_.store(0, std::memory_order_release);
    NotifyIfIdle();
}

Status LifecycleGate::BeginStop() noexcept {
    LifecycleState expected = LifecycleState::kRunning;
    if (!state_.compare_exchange_strong(expected, LifecycleState::kQuiescing,
                                        std::memory_order_acq_rel)) {
        if (expected == LifecycleState::kQuiescing)
            return Status::Ok();
        return Status::Error(StatusCode::kState, "instance is not running");
    }
    NotifyIfIdle();
    return Status::Ok();
}

Status LifecycleGate::WaitForQuiescence(std::chrono::milliseconds timeout) {
    if (state_.load(std::memory_order_acquire) != LifecycleState::kQuiescing) {
        return Status::Error(StatusCode::kState, "instance is not quiescing");
    }
    std::unique_lock<std::mutex> lock(wait_mutex_);
    if (!wait_cv_.wait_for(lock, timeout, [this] {
            return in_flight_.load(std::memory_order_acquire) == 0;
        })) {
        return Status::Error(StatusCode::kTimeout,
                             "in-flight step did not finish");
    }
    state_.store(LifecycleState::kStopped, std::memory_order_release);
    return Status::Ok();
}

void LifecycleGate::NotifyIfIdle() noexcept {
    if (in_flight_.load(std::memory_order_acquire) == 0)
        wait_cv_.notify_all();
}

}  // namespace illuminator::core
