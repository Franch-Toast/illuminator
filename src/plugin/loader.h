#ifndef ILLUMINATOR_SRC_PLUGIN_LOADER_H_
#define ILLUMINATOR_SRC_PLUGIN_LOADER_H_

#include <optional>

#include "src/plugin/catalog.h"
#include "src/plugin/lifecycle.h"
#include "src/plugin/unload_policy.h"

namespace illuminator::plugin {

class Loader {
   public:
    struct Options {
        UnloadMode unload_mode = UnloadMode::kAuto;
        uint32_t unload_grace_ms = 5000;
        size_t max_quarantined = 32;
    };

    struct InstanceOptions {
        uint32_t id = 0;
        std::string_view config = "{}";
        uint64_t revision = 1;
        bool run = true;
        std::chrono::milliseconds step_timeout{1000};
        Lifecycle::Hooks hooks;
    };

    Loader(Catalog& catalog, core::Clock& clock, data::SeriesRegistry& registry,
           data::BatchPool& pool);
    Loader(Catalog& catalog, core::Clock& clock, data::SeriesRegistry& registry,
           data::BatchPool& pool, Options options);
    ~Loader();
    Loader(const Loader&) = delete;
    Loader& operator=(const Loader&) = delete;

    // Management-lane APIs. Hook captures must remain valid until removal or
    // until the loader is destroyed. Consumers can keep lifecycle handles after
    // removal, but no call can enter plugin code after the lifecycle gate
    // closes.
    [[nodiscard]] core::Status discover(std::string path);
    [[nodiscard]] core::Status probe(std::string path);
    [[nodiscard]] core::Status refresh();
    [[nodiscard]] core::Status ensure_loaded(std::string path);
    [[nodiscard]] core::Status unload_path(std::string path);
    [[nodiscard]] core::Status load(std::string path, InstanceOptions options,
                                    std::shared_ptr<Lifecycle>* instance);
    [[nodiscard]] core::Status remove(uint32_t instance,
                                      std::chrono::milliseconds timeout);
    // Management-lane diagnostic: failed cancellation may keep the native
    // instance and its hook context reachable. Retain that context until false.
    bool has_instance(uint32_t instance) const noexcept {
        return on_management() && instances_.count(instance) != 0;
    }
    // Also retries a quarantine caused solely by arenas once all references
    // have been released. Other quarantine reasons are permanent.
    [[nodiscard]] core::Status collect();

    // Arm a management-lane collect at this steady-clock deadline.
    std::optional<uint64_t> next_deadline_ns() const;
    size_t handle_count() const noexcept { return libraries_.size(); }
    size_t quarantined() const noexcept { return quarantined_; }
    uint64_t arena_leak_unloads() const noexcept { return arena_leak_unloads_; }

    // Does not read any function field unless struct_size covers the v1.0 tail.
    static CatalogEntry validate(const il_plugin_v1* descriptor,
                                 std::string path, bool is_root);

   private:
    struct Library {
        CatalogEntry entry;
        il_plugin_v1 descriptor{};
        std::vector<data::MetricSchema> metrics;
        void* handle = nullptr;
        uint64_t last_unref_ns = 0;
        UnloadFacts facts;
        // Weak refs keep no arena alive. Once builders detach, their use_count
        // is the exact number of unconsumed batches belonging to this library.
        std::vector<std::weak_ptr<data::SeriesRegistry::Instance>> arenas;
        bool quarantined = false;
        bool accepting_instances = true;
        bool unload_failed = false;
    };

    struct Active {
        std::shared_ptr<Lifecycle> instance;
        Library* library;
    };

    core::Status open(const std::string& path, Library** library);
    void unref(Library& library, const Lifecycle& instance);
    UnloadDecision unload(Library& library, uint64_t now, bool shutdown);
    core::Status collect(bool shutdown);
    bool on_management() const noexcept {
        return catalog_.owner_ == std::this_thread::get_id();
    }

    Catalog& catalog_;
    core::Clock& clock_;
    data::SeriesRegistry& registry_;
    data::BatchPool& pool_;
    const Options options_;
    const UnloadPolicy policy_;
    std::map<PluginKey, Library> libraries_;
    std::map<uint32_t, Active> instances_;
    size_t quarantined_ = 0;
    uint64_t arena_leak_unloads_ = 0;
    std::map<std::string, std::pair<uint64_t, uint64_t>> probe_cache_;
};

}  // namespace illuminator::plugin

#endif  // ILLUMINATOR_SRC_PLUGIN_LOADER_H_
