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
    };

    HostServices(core::Clock& clock, data::BatchPool& pool,
                 std::shared_ptr<data::SeriesRegistry::Instance> series,
                 Hooks hooks);

    const il_host_v1& abi() const noexcept { return abi_; }
    data::BatchBuilder& builder() noexcept { return builder_; }
    const data::BatchBuilder& builder() const noexcept { return builder_; }
    void bind(void* instance) noexcept { instance_.store(instance); }
    void suspend() noexcept;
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
    data::BatchBuilder builder_;
    std::atomic<void*> instance_{nullptr};
    std::atomic<bool> cancelled_{false};
    std::mutex cancel_mutex_;
    il_host_v1 abi_{};
};

}  // namespace illuminator::plugin

#endif  // ILLUMINATOR_SRC_PLUGIN_HOST_SERVICES_H_
