#ifndef ILLUMINATOR_SRC_CORE_CLOCK_H_
#define ILLUMINATOR_SRC_CORE_CLOCK_H_

#include <cstdint>

namespace illuminator::core {

class Clock {
   public:
    virtual ~Clock() = default;
    virtual uint64_t NowNs() const noexcept = 0;
};

}  // namespace illuminator::core

#endif  // ILLUMINATOR_SRC_CORE_CLOCK_H_
