#include "src/core/platform/posix/posix_timer_fd.h"

#include <errno.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

namespace illuminator::core::platform::posix {

PosixTimerFd::PosixTimerFd() noexcept {
    fd_ = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    status_ = fd_ >= 0
                  ? Status::Ok()
                  : Status::Error(StatusCode::kIo, "timerfd_create failed");
}

PosixTimerFd::~PosixTimerFd() {
    if (fd_ >= 0)
        close(fd_);
}

// Note:.agents/notes/implemented/architecture/2026-11-26-adr-007-timerfd-min-heap.md
Status PosixTimerFd::ArmAt(uint64_t deadline_ns) noexcept {
    if (fd_ < 0)
        return status_;
    itimerspec spec{};
    if (deadline_ns != 0) {
        spec.it_value.tv_sec = static_cast<time_t>(deadline_ns / 1000000000ULL);
        spec.it_value.tv_nsec = static_cast<long>(deadline_ns % 1000000000ULL);
    }
    if (timerfd_settime(fd_, TFD_TIMER_ABSTIME, &spec, nullptr) != 0) {
        return Status::Error(StatusCode::kIo, "timerfd_settime failed");
    }
    return Status::Ok();
}

Status PosixTimerFd::Consume() noexcept {
    if (fd_ < 0)
        return status_;
    uint64_t expirations = 0;
    for (;;) {
        const ssize_t bytes = read(fd_, &expirations, sizeof(expirations));
        if (bytes == static_cast<ssize_t>(sizeof(expirations)))
            continue;
        if (bytes < 0 && errno == EINTR)
            continue;
        if (bytes < 0 && errno == EAGAIN)
            return Status::Ok();
        return Status::Error(StatusCode::kIo, "timerfd read failed");
    }
}

}  // namespace illuminator::core::platform::posix
