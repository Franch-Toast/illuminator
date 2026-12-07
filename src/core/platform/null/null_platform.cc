#include "src/core/platform/null/null_platform.h"

namespace illuminator::core::platform::null {

namespace {
Status Unsupported() noexcept {
    return Status::Error(StatusCode::kUnimplemented,
                         "platform backend is unavailable");
}
}  // namespace

Status NullReactor::Watch(int, uint32_t, ReactorCallback, ReactorErrorCallback,
                          void*) noexcept {
    return Unsupported();
}

Status NullReactor::Rearm(int, uint32_t) noexcept {
    return Unsupported();
}
Status NullReactor::Unwatch(int) noexcept {
    return Unsupported();
}
Status NullReactor::Post(PostTask*) noexcept {
    return Unsupported();
}
Status NullReactor::Run() noexcept {
    return Unsupported();
}
Status NullTimerFd::ArmAt(uint64_t) noexcept {
    return Unsupported();
}
Status NullTimerFd::Consume() noexcept {
    return Unsupported();
}

}  // namespace illuminator::core::platform::null
