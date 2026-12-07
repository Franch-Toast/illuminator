#ifndef ILLUMINATOR_SRC_CORE_TIMER_FD_H_
#define ILLUMINATOR_SRC_CORE_TIMER_FD_H_

#include <cstdint>

#include "src/core/status.h"

namespace illuminator::core {

class TimerFd {
   public:
    virtual ~TimerFd() = default;
    virtual int fd() const noexcept = 0;
    [[nodiscard]] virtual Status ArmAt(uint64_t deadline_ns) noexcept = 0;
    [[nodiscard]] virtual Status Consume() noexcept = 0;
};

}  // namespace illuminator::core

#endif  // ILLUMINATOR_SRC_CORE_TIMER_FD_H_
