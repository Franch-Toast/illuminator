#include "src/core/platform/posix/posix_clock.h"

#include <time.h>

namespace illuminator::core::platform::posix {

uint64_t PosixClock::NowNs() const noexcept {
    timespec value{};
    if (clock_gettime(CLOCK_MONOTONIC, &value) != 0)
        return 0;
    return static_cast<uint64_t>(value.tv_sec) * 1000000000ULL +
           static_cast<uint64_t>(value.tv_nsec);
}

}  // namespace illuminator::core::platform::posix
