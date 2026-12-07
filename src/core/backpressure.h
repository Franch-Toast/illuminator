#ifndef ILLUMINATOR_SRC_CORE_BACKPRESSURE_H_
#define ILLUMINATOR_SRC_CORE_BACKPRESSURE_H_

#include <cstdint>
#include <mutex>

#include "src/core/status.h"

namespace illuminator::core {

enum class BackpressureState : uint8_t { kNormal, kPressured };

struct BackpressureLimits {
    uint64_t max_records = 20000;
    uint64_t max_bytes = 4 * 1024 * 1024;
    // Process-wide usage is shared across Accounts and BatchPools. Configure
    // the same global ceiling for every runtime account.
    uint64_t max_global_bytes = 64 * 1024 * 1024;
};

class Backpressure {
   public:
    explicit Backpressure(BackpressureLimits limits = {}) noexcept;
    ~Backpressure();
    Backpressure(const Backpressure&) = delete;
    Backpressure& operator=(const Backpressure&) = delete;

    [[nodiscard]] Status TryAcquire(uint64_t records, uint64_t bytes,
                                    uint64_t global_bytes) noexcept;
    void Release(uint64_t records, uint64_t bytes,
                 uint64_t global_bytes) noexcept;

    BackpressureState state() const noexcept;
    uint64_t dropped() const noexcept;
    uint64_t backpressure_events() const noexcept;
    uint64_t records() const noexcept;
    uint64_t bytes() const noexcept;
    uint64_t global_bytes() const noexcept;

   private:
    bool AtOrAboveHighWatermark() const noexcept;
    bool AtOrBelowLowWatermark() const noexcept;

    mutable std::mutex mutex_;
    BackpressureLimits limits_;
    uint64_t records_ = 0;
    uint64_t bytes_ = 0;
    uint64_t global_bytes_ = 0;
    uint64_t dropped_ = 0;
    uint64_t backpressure_events_ = 0;
    mutable BackpressureState state_ = BackpressureState::kNormal;
};

}  // namespace illuminator::core

#endif  // ILLUMINATOR_SRC_CORE_BACKPRESSURE_H_
