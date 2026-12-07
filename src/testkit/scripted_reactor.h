#ifndef ILLUMINATOR_SRC_TESTKIT_SCRIPTED_REACTOR_H_
#define ILLUMINATOR_SRC_TESTKIT_SCRIPTED_REACTOR_H_

#include <array>
#include <atomic>
#include <mutex>

#include "src/core/reactor.h"
#include "src/testkit/manual_clock.h"

namespace illuminator::testkit {

class ScriptedReactor final : public core::Reactor {
   public:
    explicit ScriptedReactor(ManualClock& clock) noexcept : clock_(clock) {}

    [[nodiscard]] core::Status Watch(int fd, uint32_t mask,
                                     core::ReactorCallback callback,
                                     core::ReactorErrorCallback on_error,
                                     void* context) noexcept override;
    [[nodiscard]] core::Status Rearm(int fd, uint32_t mask) noexcept override;
    [[nodiscard]] core::Status Unwatch(int fd) noexcept override;
    [[nodiscard]] core::Status Post(core::PostTask* task) noexcept override;
    uint64_t NowNs() const noexcept override { return clock_.NowNs(); }
    [[nodiscard]] core::Status Run() noexcept override;
    void Stop() noexcept override {
        stopped_.store(true, std::memory_order_release);
    }

    [[nodiscard]] core::Status Fire(int fd, uint32_t events) noexcept;
    void DrainPosted() noexcept;
    bool stopped() const noexcept {
        return stopped_.load(std::memory_order_acquire);
    }

   private:
    struct WatchSlot {
        int fd = -1;
        uint32_t mask = 0;
        core::ReactorCallback callback = nullptr;
        core::ReactorErrorCallback on_error = nullptr;
        void* context = nullptr;
        bool registered = false;
        bool armed = false;
    };

    static constexpr size_t kMaxWatches = 64;
    static constexpr size_t kMaxPosts = 128;

    ManualClock& clock_;
    std::array<WatchSlot, kMaxWatches> watches_{};
    std::array<core::PostTask*, kMaxPosts> posts_{};
    size_t post_head_ = 0;
    size_t post_count_ = 0;
    std::mutex posts_mutex_;
    std::atomic<bool> stopped_{false};
};

}  // namespace illuminator::testkit

#endif  // ILLUMINATOR_SRC_TESTKIT_SCRIPTED_REACTOR_H_
