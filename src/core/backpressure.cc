#include "src/core/backpressure.h"

#include <algorithm>

namespace illuminator::core {

namespace {

bool Exceeds(uint64_t current, uint64_t requested, uint64_t limit) noexcept {
  return requested > limit || current > limit - requested;
}

bool RatioAtLeast(uint64_t value, uint64_t limit, uint64_t numerator,
                  uint64_t denominator) noexcept {
  return limit == 0 || value >= (limit / denominator) * numerator +
                                  ((limit % denominator) * numerator + denominator - 1) /
                                      denominator;
}

bool RatioAtMost(uint64_t value, uint64_t limit, uint64_t numerator,
                 uint64_t denominator) noexcept {
  return limit == 0 || value <= (limit / denominator) * numerator +
                                  ((limit % denominator) * numerator) / denominator;
}

}  // namespace

Backpressure::Backpressure(BackpressureLimits limits) noexcept : limits_(limits) {}

Status Backpressure::TryAcquire(uint64_t records, uint64_t bytes,
                                uint64_t global_bytes) noexcept {
  if (Exceeds(records_, records, limits_.max_records) ||
      Exceeds(bytes_, bytes, limits_.max_bytes) ||
      Exceeds(global_bytes_, global_bytes, limits_.max_global_bytes)) {
    ++dropped_;
    if (state_ == BackpressureState::kNormal) {
      state_ = BackpressureState::kPressured;
      ++backpressure_events_;
    }
    return Status::Error(StatusCode::kBackpressure, "configured capacity exceeded");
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
  records_ -= std::min(records_, records);
  bytes_ -= std::min(bytes_, bytes);
  global_bytes_ -= std::min(global_bytes_, global_bytes);
  if (state_ == BackpressureState::kPressured && AtOrBelowLowWatermark()) {
    state_ = BackpressureState::kNormal;
  }
}

bool Backpressure::AtOrAboveHighWatermark() const noexcept {
  return RatioAtLeast(records_, limits_.max_records, 4, 5) ||
         RatioAtLeast(bytes_, limits_.max_bytes, 4, 5) ||
         RatioAtLeast(global_bytes_, limits_.max_global_bytes, 4, 5);
}

bool Backpressure::AtOrBelowLowWatermark() const noexcept {
  return RatioAtMost(records_, limits_.max_records, 1, 2) &&
         RatioAtMost(bytes_, limits_.max_bytes, 1, 2) &&
         RatioAtMost(global_bytes_, limits_.max_global_bytes, 1, 2);
}

}  // namespace illuminator::core
