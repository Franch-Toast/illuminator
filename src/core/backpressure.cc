#include "src/core/backpressure.h"

#include <algorithm>
#include <atomic>

namespace illuminator::core {

namespace {

// Shared by every Account, including Accounts in different BatchPools.
std::atomic<uint64_t> process_bytes{0};

bool AcquireGlobal(uint64_t bytes, uint64_t limit) noexcept {
    auto current = process_bytes.load();
    for (;;) {
        if (bytes > limit || current > limit - bytes)
            return false;
        if (process_bytes.compare_exchange_weak(current, current + bytes))
            return true;
    }
}

bool Exceeds(uint64_t current, uint64_t requested, uint64_t limit) noexcept {
    return requested > limit || current > limit - requested;
}

bool RatioAtLeast(uint64_t value, uint64_t limit, uint64_t numerator,
                  uint64_t denominator) noexcept {
    return limit == 0 ||
           value >= (limit / denominator) * numerator +
                        ((limit % denominator) * numerator + denominator - 1) /
                            denominator;
}

bool RatioAtMost(uint64_t value, uint64_t limit, uint64_t numerator,
                 uint64_t denominator) noexcept {
    return limit == 0 ||
           value <= (limit / denominator) * numerator +
                        ((limit % denominator) * numerator) / denominator;
}

}  // namespace

Backpressure::Backpressure(BackpressureLimits limits) noexcept
    : limits_(limits) {}

Status Backpressure::TryAcquire(uint64_t records, uint64_t bytes,
                                uint64_t global_bytes) noexcept {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (Exceeds(records_, records, limits_.max_records) ||
        Exceeds(bytes_, bytes, limits_.max_bytes) ||
        !AcquireGlobal(global_bytes, limits_.max_global_bytes)) {
        ++dropped_;
        if (state_ == BackpressureState::kNormal) {
            state_ = BackpressureState::kPressured;
            ++backpressure_events_;
        }
        return Status::Error(StatusCode::kBackpressure,
                             "configured capacity exceeded");
    }

    records_ += records;
    bytes_ += bytes;
    global_bytes_ += global_bytes;
    if (state_ == BackpressureState::kNormal && AtOrAboveHighWatermark()) {
        state_ = BackpressureState::kPressured;
        ++backpressure_events_;
    }
    return Status::Ok();
}

void Backpressure::Release(uint64_t records, uint64_t bytes,
                           uint64_t global_bytes) noexcept {
    const std::lock_guard<std::mutex> lock(mutex_);
    records_ -= std::min(records_, records);
    bytes_ -= std::min(bytes_, bytes);
    const auto released = std::min(global_bytes_, global_bytes);
    process_bytes.fetch_sub(released);
    global_bytes_ -= released;
    if (state_ == BackpressureState::kPressured && AtOrBelowLowWatermark()) {
        state_ = BackpressureState::kNormal;
    }
}

Backpressure::~Backpressure() {
    process_bytes.fetch_sub(global_bytes_);
}

BackpressureState Backpressure::state() const noexcept {
    const std::lock_guard<std::mutex> lock(mutex_);
    // Another instance can release the process-wide pressure.
    if (state_ == BackpressureState::kPressured && AtOrBelowLowWatermark())
        state_ = BackpressureState::kNormal;
    return state_;
}

uint64_t Backpressure::global_bytes() const noexcept {
    return process_bytes.load();
}

uint64_t Backpressure::records() const noexcept {
    const std::lock_guard<std::mutex> lock(mutex_);
    return records_;
}

uint64_t Backpressure::bytes() const noexcept {
    const std::lock_guard<std::mutex> lock(mutex_);
    return bytes_;
}

uint64_t Backpressure::dropped() const noexcept {
    const std::lock_guard<std::mutex> lock(mutex_);
    return dropped_;
}

uint64_t Backpressure::backpressure_events() const noexcept {
    const std::lock_guard<std::mutex> lock(mutex_);
    return backpressure_events_;
}

bool Backpressure::AtOrAboveHighWatermark() const noexcept {
    return RatioAtLeast(records_, limits_.max_records, 4, 5) ||
           RatioAtLeast(bytes_, limits_.max_bytes, 4, 5) ||
           RatioAtLeast(process_bytes.load(), limits_.max_global_bytes, 4, 5);
}

bool Backpressure::AtOrBelowLowWatermark() const noexcept {
    return RatioAtMost(records_, limits_.max_records, 1, 2) &&
           RatioAtMost(bytes_, limits_.max_bytes, 1, 2) &&
           RatioAtMost(process_bytes.load(), limits_.max_global_bytes, 1, 2);
}

}  // namespace illuminator::core
