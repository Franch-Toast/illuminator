#ifndef ILLUMINATOR_SRC_PLUGIN_HOST_SERVICES_H_
#define ILLUMINATOR_SRC_PLUGIN_HOST_SERVICES_H_

#include "src/core/clock.h"
#include "src/data/batch_builder.h"

namespace illuminator::plugin {

struct HostEvent {
    uint32_t instance;
    uint64_t ts_ns;
    int32_t severity;
    std::string code;
    std::string message;
};

class HostServices {
   public:
    struct Hooks {
        data::BatchBuilder::Sink batch;
        std::function<void(HostEvent)> notify;
        std::function<void(uint32_t)> suspend;
        // Must return only after any registered timer/fd/post callbacks are
        // fenced.
        std::function<bool(uint32_t)> cancel_all;
        // Thread-safe, nonblocking bridge to Reactor::Post or Scheduler
        // enqueue. cancel_all must fence any notifications already posted by
        // this hook.
        std::function<void(uint32_t)> wakeup;
    };

    HostServices(core::Clock& clock, data::BatchPool& pool,
                 std::shared_ptr<data::SeriesRegistry::Instance> series,
                 Hooks hooks);

    const il_host_v1& abi() const noexcept { return abi_; }
    data::BatchBuilder& builder() noexcept { return builder_; }
    const data::BatchBuilder& builder() const noexcept { return builder_; }
    void bind(void* instance) noexcept { instance_.store(instance); }
    void suspend() noexcept;
    void wakeup(void* instance) noexcept;
    uint64_t wakeup_requests() const noexcept {
        return wakeup_requests_.load();
    }
    uint64_t dropped_wakeups() const noexcept {
        return dropped_wakeups_.load();
    }
    // Each active or committed Batch owns exactly one Series Instance
    // reference. The builder owns one more until removal; dictionary snapshots
    // do not own it. Management lane, after the last ABI call has returned.
    uint64_t arenas_in_use() const noexcept;
    std::weak_ptr<data::SeriesRegistry::Instance> arena_lifetime()
        const noexcept {
        return arena_lifetime_;
    }
    void detach_series() noexcept;
    bool cancel_all() noexcept;
    void notify(int32_t severity, il_str code, il_str message) noexcept;
    bool cancelled() const noexcept { return cancelled_.load(); }

   private:
    static HostServices& self(void* ctx) noexcept {
        return *static_cast<HostServices*>(ctx);
    }
    static data::BatchBuilder* get_builder(void* ctx) noexcept {
        return &self(ctx).builder_;
    }

    core::Clock& clock_;
    uint32_t id_;
    Hooks hooks_;
    std::weak_ptr<data::SeriesRegistry::Instance> arena_lifetime_;
    data::BatchBuilder builder_;
    std::atomic<bool> series_attached_{true};
    std::atomic<uint64_t> wakeup_requests_{0};
    std::atomic<uint64_t> dropped_wakeups_{0};
    std::atomic<void*> instance_{nullptr};
    std::atomic<bool> cancelled_{false};
    std::mutex cancel_mutex_;
    std::mutex wakeup_mutex_;
    bool wakeups_closed_ = false;
    il_host_v1 abi_{};
};

}  // namespace illuminator::plugin

#endif  // ILLUMINATOR_SRC_PLUGIN_HOST_SERVICES_H_
