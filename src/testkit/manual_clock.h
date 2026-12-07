#ifndef ILLUMINATOR_SRC_TESTKIT_MANUAL_CLOCK_H_
#define ILLUMINATOR_SRC_TESTKIT_MANUAL_CLOCK_H_

#include <atomic>
#include <cstdint>

#include "src/core/clock.h"

namespace illuminator::testkit {

class ManualClock final : public core::Clock {
   public:
    explicit ManualClock(uint64_t initial_ns = 1) noexcept
        : now_ns_(initial_ns) {}

    uint64_t NowNs() const noexcept override {
        return now_ns_.load(std::memory_order_acquire);
    }
    void Set(uint64_t value_ns) noexcept {
        now_ns_.store(value_ns, std::memory_order_release);
    }
    void Advance(uint64_t delta_ns) noexcept {
        now_ns_.fetch_add(delta_ns, std::memory_order_acq_rel);
    }

   private:
    std::atomic<uint64_t> now_ns_;
};

}  // namespace illuminator::testkit

#endif  // ILLUMINATOR_SRC_TESTKIT_MANUAL_CLOCK_H_
