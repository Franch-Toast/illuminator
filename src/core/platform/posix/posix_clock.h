#ifndef ILLUMINATOR_SRC_CORE_PLATFORM_POSIX_POSIX_CLOCK_H_
#define ILLUMINATOR_SRC_CORE_PLATFORM_POSIX_POSIX_CLOCK_H_

#include "src/core/clock.h"

namespace illuminator::core::platform::posix {

class PosixClock final : public Clock {
   public:
    uint64_t NowNs() const noexcept override;
};

}  // namespace illuminator::core::platform::posix

#endif  // ILLUMINATOR_SRC_CORE_PLATFORM_POSIX_POSIX_CLOCK_H_
