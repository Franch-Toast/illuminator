#ifndef ILLUMINATOR_SRC_PLUGIN_LIFECYCLE_H_
#define ILLUMINATOR_SRC_PLUGIN_LIFECYCLE_H_

#include <chrono>
#include <condition_variable>
#include <thread>

#include "src/plugin/catalog_iface.h"
#include "src/plugin/host_services.h"
#include "src/plugin/lifecycle_iface.h"

namespace illuminator::plugin {

class Loader;

class Lifecycle final : public LifecycleInterface,
                        public std::enable_shared_from_this<Lifecycle> {
   public:
    struct Hooks {
        HostServices::Hooks host;
        std::function<void(LifecycleEvent)> state_changed;
    };

    struct StepResult {
        core::Status status = core::Status::Ok();
        uint32_t flags = 0;
        uint32_t bytes_written = 0;
    };

    uint32_t id() const noexcept override { return id_; }
    InstanceState state() const noexcept override { return state_.load(); }
    uint64_t generation() const noexcept override { return generation_.load(); }
    uint64_t applied_revision() const noexcept override {
        return revision_.load();
    }
    uint32_t in_flight() const noexcept { return in_flight_.load(); }
    uint64_t step_errors() const noexcept { return step_errors_.load(); }
    uint64_t step_more_ignored() const noexcept {
        return step_more_ignored_.load();
    }
    uint64_t series_overflow() const noexcept {
        return host_.builder().series_overflow();
    }
    uint64_t dropped_samples() const noexcept {
        return host_.builder().dropped();
    }
    const PluginKey& key() const noexcept { return key_; }
    // Management-lane diagnostic.
    const std::string& last_error() const noexcept { return last_error_; }

    // Management operations must execute on the thread that constructed the
    // loader.
    [[nodiscard]] core::Status configure(std::string_view json, bool dry_run,
                                         uint64_t revision,
                                         std::chrono::milliseconds timeout);
    [[nodiscard]] core::Status start();
    [[nodiscard]] core::Status pause(std::chrono::milliseconds timeout);
    [[nodiscard]] core::Status stop(std::chrono::milliseconds timeout);
    // The scheduler must pass the generation captured when the work was
    // enqueued.
    [[nodiscard]] StepResult step(uint64_t generation,
                                  core::Budget budget) noexcept;

   private:
    friend class Loader;
    Lifecycle(uint32_t id, const CatalogEntry& entry,
              const il_plugin_v1& descriptor, core::Clock& clock,
              data::BatchPool& pool,
              std::shared_ptr<data::SeriesRegistry::Instance> series,
              Hooks hooks);

    [[nodiscard]] core::Status create(std::string_view config);
    core::Status capture(il_status result, const char* context);
    void transition(InstanceState next, il_errc error = IL_OK) noexcept;
    void publish_transition(LifecycleEvent event) noexcept;
    void publish_initial_transitions() noexcept;
    void close_gate();
    bool wait_idle(std::chrono::milliseconds timeout);
    void destroy() noexcept;
    void finish_call() noexcept;
    [[nodiscard]] core::Status timeout_failure();
    bool on_management() const noexcept {
        return owner_ == std::this_thread::get_id();
    }

    const uint32_t id_;
    const PluginKey key_;
    const il_plugin_v1 descriptor_;
    const bool needs_root_unmet_;
    const std::thread::id owner_ = std::this_thread::get_id();
    core::Clock& clock_;
    HostServices host_;
    std::function<void(LifecycleEvent)> state_changed_;
    mutable std::mutex gate_;
    std::condition_variable idle_;
    std::atomic<uint32_t> in_flight_{0};
    std::atomic<InstanceState> state_{InstanceState::kDiscovered};
    std::atomic<uint64_t> generation_{1};
    std::atomic<uint64_t> revision_{0};
    std::atomic<uint64_t> step_errors_{0};
    std::atomic<uint64_t> step_more_ignored_{0};
    void* instance_ = nullptr;
    bool gate_open_ = false;
    bool started_ = false;
    bool stopped_cleanly_ = true;
    bool timed_out_ = false;
    bool published_ = false;
    std::vector<LifecycleEvent> initial_events_;
    std::string last_error_;
};

}  // namespace illuminator::plugin

#endif  // ILLUMINATOR_SRC_PLUGIN_LIFECYCLE_H_
