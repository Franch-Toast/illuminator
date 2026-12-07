#ifndef ILLUMINATOR_SRC_CORE_PLATFORM_POSIX_POSIX_REACTOR_H_
#define ILLUMINATOR_SRC_CORE_PLATFORM_POSIX_POSIX_REACTOR_H_

#include <array>
#include <atomic>

#include "src/core/reactor.h"

namespace illuminator::core::platform::posix {

class PosixReactor final : public Reactor {
   public:
    static constexpr size_t kMaxWatches = 1024;

    PosixReactor() noexcept;
    PosixReactor(const PosixReactor&) = delete;
    PosixReactor& operator=(const PosixReactor&) = delete;
    ~PosixReactor() override;

    [[nodiscard]] Status Init() noexcept;
    [[nodiscard]] Status Watch(int fd, uint32_t mask, ReactorCallback callback,
                               ReactorErrorCallback on_error,
                               void* context) noexcept override;
    [[nodiscard]] Status Rearm(int fd, uint32_t mask) noexcept override;
    [[nodiscard]] Status Unwatch(int fd) noexcept override;
    [[nodiscard]] Status Post(PostTask* task) noexcept override;
    uint64_t NowNs() const noexcept override;
    [[nodiscard]] Status Run() noexcept override;
    void Stop() noexcept override;

   private:
    struct WatchSlot {
        int fd = -1;
        uint32_t mask = 0;
        ReactorCallback callback = nullptr;
        ReactorErrorCallback on_error = nullptr;
        void* context = nullptr;
        bool active = false;
    };

    [[nodiscard]] Status UpdateWatch(WatchSlot& slot, uint32_t mask,
                                     int operation) noexcept;
    [[nodiscard]] Status Wake() noexcept;
    void DrainWakeups() noexcept;
    PostTask* PopPostTask() noexcept;
    void PushStub() noexcept;
    void Dispatch(uint64_t tag, uint32_t events) noexcept;

    int epoll_fd_ = -1;
    int event_fd_ = -1;
    std::array<WatchSlot, kMaxWatches> watches_{};
    std::atomic<bool> stopped_{false};
    std::atomic<PostTask*> post_head_;
    PostTask* post_tail_;
    PostTask stub_{nullptr, nullptr};
};

}  // namespace illuminator::core::platform::posix

#endif  // ILLUMINATOR_SRC_CORE_PLATFORM_POSIX_POSIX_REACTOR_H_
