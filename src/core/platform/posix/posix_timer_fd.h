#ifndef ILLUMINATOR_SRC_CORE_PLATFORM_POSIX_POSIX_TIMER_FD_H_
#define ILLUMINATOR_SRC_CORE_PLATFORM_POSIX_POSIX_TIMER_FD_H_

#include "src/core/timer_fd.h"

namespace illuminator::core::platform::posix {

class PosixTimerFd final : public TimerFd {
   public:
    PosixTimerFd() noexcept;
    PosixTimerFd(const PosixTimerFd&) = delete;
    PosixTimerFd& operator=(const PosixTimerFd&) = delete;
    ~PosixTimerFd() override;

    int fd() const noexcept override { return fd_; }
    [[nodiscard]] Status ArmAt(uint64_t deadline_ns) noexcept override;
    [[nodiscard]] Status Consume() noexcept override;
    [[nodiscard]] Status status() const noexcept { return status_; }

   private:
    int fd_ = -1;
    Status status_ = Status::Error(StatusCode::kIo, "timerfd not initialized");
};

}  // namespace illuminator::core::platform::posix

#endif  // ILLUMINATOR_SRC_CORE_PLATFORM_POSIX_POSIX_TIMER_FD_H_
