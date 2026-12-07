#ifndef ILLUMINATOR_SRC_CORE_PLATFORM_NULL_NULL_PLATFORM_H_
#define ILLUMINATOR_SRC_CORE_PLATFORM_NULL_NULL_PLATFORM_H_

#include "src/core/reactor.h"
#include "src/core/timer_fd.h"

namespace illuminator::core::platform::null {

class NullReactor final : public Reactor {
   public:
    [[nodiscard]] Status Watch(int, uint32_t, ReactorCallback,
                               ReactorErrorCallback, void*) noexcept override;
    [[nodiscard]] Status Rearm(int, uint32_t) noexcept override;
    [[nodiscard]] Status Unwatch(int) noexcept override;
    [[nodiscard]] Status Post(PostTask*) noexcept override;
    uint64_t NowNs() const noexcept override { return 0; }
    [[nodiscard]] Status Run() noexcept override;
    void Stop() noexcept override {}
};

class NullTimerFd final : public TimerFd {
   public:
    int fd() const noexcept override { return -1; }
    [[nodiscard]] Status ArmAt(uint64_t) noexcept override;
    [[nodiscard]] Status Consume() noexcept override;
};

}  // namespace illuminator::core::platform::null

#endif  // ILLUMINATOR_SRC_CORE_PLATFORM_NULL_NULL_PLATFORM_H_
