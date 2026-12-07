#ifndef ILLUMINATOR_SRC_CORE_REACTOR_H_
#define ILLUMINATOR_SRC_CORE_REACTOR_H_

#include <atomic>
#include <cstdint>

#include "src/core/status.h"

namespace illuminator::testkit {
class ScriptedReactor;
}

namespace illuminator::core::platform::posix {
class PosixReactor;
}

namespace illuminator::core {

enum ReactorEvent : uint32_t {
    kReadable = 1u << 0,
    kWritable = 1u << 1,
    kErrorEvent = 1u << 2,
    kHangup = 1u << 3,
};

using ReactorCallback = void (*)(void* context, uint32_t events);
using ReactorErrorCallback = void (*)(void* context, StatusCode error);

class PostTask {
   public:
    PostTask(ReactorCallback callback, void* context) noexcept
        : callback_(callback), context_(context) {}
    PostTask(const PostTask&) = delete;
    PostTask& operator=(const PostTask&) = delete;

   private:
    friend class ::illuminator::core::platform::posix::PosixReactor;
    friend class ::illuminator::testkit::ScriptedReactor;
    std::atomic<PostTask*> next_{nullptr};
    std::atomic<bool> queued_{false};
    ReactorCallback callback_;
    void* context_;
};

class Reactor {
   public:
    virtual ~Reactor() = default;
    // Watch, Rearm, and Unwatch run on the reactor thread. Setup may happen
    // before Run. Post is cross-thread safe. A posted task must outlive its
    // callback and cannot be queued twice.
    [[nodiscard]] virtual Status Watch(int fd, uint32_t mask,
                                       ReactorCallback callback,
                                       ReactorErrorCallback on_error,
                                       void* context) noexcept = 0;
    [[nodiscard]] virtual Status Rearm(int fd, uint32_t mask) noexcept = 0;
    [[nodiscard]] virtual Status Unwatch(int fd) noexcept = 0;
    [[nodiscard]] virtual Status Post(PostTask* task) noexcept = 0;
    virtual uint64_t NowNs() const noexcept = 0;
    [[nodiscard]] virtual Status Run() noexcept = 0;
    virtual void Stop() noexcept = 0;
};

}  // namespace illuminator::core

#endif  // ILLUMINATOR_SRC_CORE_REACTOR_H_
