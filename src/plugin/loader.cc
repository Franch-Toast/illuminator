#include "src/plugin/loader.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <sys/stat.h>

#if defined(__linux__)
#include <dlfcn.h>
#include <unistd.h>
#endif

#include "src/core/logging.h"
#include "src/data/status_map.h"
#include "src/plugin/schema.h"

namespace illuminator::plugin {
namespace {

using core::Status;
using core::StatusCode;

bool present(il_str text) {
    return text.data && text.len;
}

bool close_library(void* handle) {
#if defined(__linux__)
    return dlclose(handle) == 0;
#else
    return false;
#endif
}

std::string full_path(const std::string& path) {
    std::error_code error;
    auto resolved = std::filesystem::weakly_canonical(path, error);
    return error ? path : resolved.string();
}

Status wrong_lane() {
    return Status::Error(StatusCode::kState, "management lane required");
}

constexpr uint64_t kNsPerMs = 1000000;

}  // namespace

Loader::Loader(Catalog& catalog, core::Clock& clock,
               data::SeriesRegistry& registry, data::BatchPool& pool)
    : Loader(catalog, clock, registry, pool, Options{}) {}

Loader::Loader(Catalog& catalog, core::Clock& clock,
               data::SeriesRegistry& registry, data::BatchPool& pool,
               Options options)
    : catalog_(catalog),
      clock_(clock),
      registry_(registry),
      pool_(pool),
      options_(options),
      policy_(options.unload_mode) {}

Loader::~Loader() {
    if (on_management()) {
        for (auto it = instances_.begin(); it != instances_.end();) {
            const auto id = (it++)->first;
            const auto status = remove(id, std::chrono::milliseconds(0));
            if (!status.ok())
                IL_LOG_WARN("instance {} shutdown: {}", id, status.message());
        }
        const auto status = collect(true);
        if (!status.ok())
            IL_LOG_WARN("plugin shutdown: {}", status.message());
    }
    // A failed callback barrier leaves its host context reachable by native
    // code. Keep that context and its DSO resident until process exit.
    if (!instances_.empty()) {
        static auto* resident = new std::vector<std::shared_ptr<Lifecycle>>;
        static std::mutex resident_mutex;
        std::lock_guard<std::mutex> lock(resident_mutex);
        for (auto& [id, active] : instances_)
            resident->push_back(std::move(active.instance));
    }
}

CatalogEntry Loader::validate(const il_plugin_v1* descriptor, std::string path,
                              bool is_root) {
    CatalogEntry entry;
    entry.path = std::move(path);
    if (!descriptor) {
        entry.state = CatalogState::kFailed;
        entry.reason = "entry_null";
        return entry;
    }
    const auto reject = [&entry](std::string reason) {
        entry.state = CatalogState::kIncompatible;
        entry.reason = std::move(reason);
        return entry;
    };
    constexpr size_t required =
        offsetof(il_plugin_v1, destroy) + sizeof(il_plugin_v1::destroy);
    if (descriptor->struct_size < required)
        return reject("struct_too_small");
    entry.key = {std::string(data::from_abi(descriptor->id)),
                 descriptor->abi_major,
                 std::string(data::from_abi(descriptor->version))};
    if (descriptor->abi_major != IL_ABI_MAJOR) {
        return reject("abi_major_mismatch: plugin=" +
                      std::to_string(descriptor->abi_major) +
                      " host=" + std::to_string(IL_ABI_MAJOR));
    }
    entry.abi_minor = descriptor->abi_minor;
    if (!descriptor->create)
        return reject("fn_null: create");
    if (!descriptor->configure)
        return reject("fn_null: configure");
    if (!descriptor->start)
        return reject("fn_null: start");
    if (!descriptor->step)
        return reject("fn_null: step");
    if (!descriptor->pause)
        return reject("fn_null: pause");
    if (!descriptor->stop)
        return reject("fn_null: stop");
    if (!descriptor->destroy)
        return reject("fn_null: destroy");

    if (!present(descriptor->id))
        return reject("schema_invalid: id");
    if (!present(descriptor->version))
        return reject("schema_invalid: version");
    if (!present(descriptor->config_schema_json) ||
        !valid_json(data::from_abi(descriptor->config_schema_json))) {
        return reject("schema_invalid: config_schema_json");
    }
    std::vector<data::MetricSchema> metrics;
    if (!present(descriptor->metric_schema_json) ||
        !parse_metric_schema(data::from_abi(descriptor->metric_schema_json),
                             &metrics)) {
        return reject("schema_invalid: metric_schema_json");
    }
    if (!present(descriptor->ui_schema_json) ||
        !valid_json(data::from_abi(descriptor->ui_schema_json))) {
        return reject("schema_invalid: ui_schema_json");
    }
    if (descriptor->kind == 0 || descriptor->kind >= IL_KIND__MAX)
        return reject("kind_invalid");
    if (descriptor->capabilities & ~(uint64_t{IL_CAP__MAX} - 1)) {
        return reject("capabilities_unknown");
    }

    entry.kind = descriptor->kind;
    entry.capabilities = descriptor->capabilities;
    entry.needs_root_unmet =
        !is_root && (descriptor->capabilities & IL_CAP_NEEDS_ROOT);
    entry.display_name = data::from_abi(descriptor->display_name);
    entry.config_schema_json = data::from_abi(descriptor->config_schema_json);
    entry.metric_schema_json = data::from_abi(descriptor->metric_schema_json);
    entry.ui_schema_json = data::from_abi(descriptor->ui_schema_json);
    return entry;
}

Status Loader::discover(std::string path) {
    if (!on_management())
        return wrong_lane();
    if (path.empty())
        return Status::Error(StatusCode::kInvalidArgument, "empty plugin path");
    CatalogEntry entry;
    entry.path = full_path(path);
    const auto snapshot = catalog_.snapshot();
    if (!snapshot->paths.count(entry.path))
        catalog_.publish(entry);
    return Status::Ok();
}

Status Loader::probe(std::string path) {
    if (!on_management())
        return wrong_lane();
    path = full_path(path);
    struct stat st {};
    if (stat(path.c_str(), &st) != 0) {
        const auto snapshot = catalog_.snapshot();
        auto it = snapshot->paths.find(path);
        CatalogEntry entry;
        if (it != snapshot->paths.end())
            entry = it->second;
        entry.path = path;
        entry.file_missing = true;
        if (entry.state != CatalogState::kLoaded) {
            entry.state = CatalogState::kFailed;
            entry.reason = "file_missing";
        }
        catalog_.publish(entry);
        probe_cache_.erase(path);
        return Status::Error(StatusCode::kIo, "plugin file missing");
    }
    const uint64_t mtime =
        uint64_t(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
    const auto stamp = std::make_pair(mtime, uint64_t(st.st_size));
    if (probe_cache_.count(path) && probe_cache_[path] == stamp)
        return Status::Ok();
    for (auto& [key, library] : libraries_) {
        if (library.entry.path != path)
            continue;
        library.entry.update_available = library.entry.mtime_ns != mtime;
        library.entry.file_missing = false;
        catalog_.publish(library.entry);
        probe_cache_[path] = stamp;
        return Status::Ok();
    }
    CatalogEntry entry;
    entry.path = path;
    entry.state = CatalogState::kFailed;
#if defined(__linux__)
    void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        const char* e = dlerror();
        entry.reason = std::string("dlopen_failed: ") + (e ? e : "");
    } else {
        dlerror();
        auto symbol = dlsym(handle, "il_plugin_entry");
        if (dlerror() || !symbol)
            entry.reason = "symbol_missing: il_plugin_entry";
        else
            entry =
                validate(reinterpret_cast<const il_plugin_v1* (*)()>(symbol)(),
                         path, geteuid() == 0);
        // All strings have been copied; no function/descriptor pointer escapes
        // probe.
        if (!close_library(handle)) {
            entry.state = CatalogState::kFailed;
            entry.reason = "probe_dlclose_failed";
        }
    }
#else
    entry.reason = "dlopen_unsupported";
#endif
    entry.mtime_ns = mtime;
    catalog_.publish(entry, entry.state != CatalogState::kAvailable);
    probe_cache_[path] = stamp;
    return entry.state == CatalogState::kAvailable
               ? Status::Ok()
               : Status::Error(StatusCode::kConfiguration,
                               "plugin probe failed");
}

Status Loader::refresh() {
    if (!on_management())
        return wrong_lane();
    const auto snapshot = catalog_.snapshot();
    for (const auto& [path, entry] : snapshot->paths) {
        const auto status = probe(path);
        (void)status;
    }
    return Status::Ok();
}

Status Loader::ensure_loaded(std::string path) {
    if (!on_management())
        return wrong_lane();
    Library* library = nullptr;
    const auto status = open(full_path(path), &library);
    if (!status.ok())
        return status;
    struct stat st {};
    if (stat(library->entry.path.c_str(), &st) == 0)
        library->entry.mtime_ns =
            uint64_t(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
    library->entry.state = CatalogState::kLoaded;
    catalog_.publish(library->entry);
    return Status::Ok();
}

Status Loader::unload_path(std::string path) {
    if (!on_management())
        return wrong_lane();
    path = full_path(path);
    for (auto it = libraries_.begin(); it != libraries_.end(); ++it) {
        auto& library = it->second;
        if (library.entry.path != path)
            continue;
        if (library.facts.references)
            return Status::Error(StatusCode::kState, "plugin has instances");
        const auto decision = unload(library, clock_.NowNs(), true);
        if (decision.action != UnloadAction::kClose)
            return Status::Error(StatusCode::kState,
                                 "plugin cannot be safely unloaded");
        auto entry = library.entry;
        entry.state = CatalogState::kAvailable;
        catalog_.publish(entry);
        libraries_.erase(it);
        return Status::Ok();
    }
    return Status::Ok();
}

// Note:.agents/notes/implemented/architecture/2026-11-26-adr-013-in-process-plugins.md
Status Loader::open(const std::string& path, Library** library) {
    for (auto& [key, loaded] : libraries_) {
        if (loaded.entry.path != path)
            continue;
        if (!loaded.accepting_instances || loaded.quarantined ||
            loaded.unload_failed) {
            return Status::Error(StatusCode::kState,
                                 "plugin path has a resident failed handle");
        }
        *library = &loaded;
        return Status::Ok();
    }
    if (options_.unload_mode != UnloadMode::kStrict && quarantined_ &&
        quarantined_ >= options_.max_quarantined) {
        IL_LOG_WARN("quarantine_full: {} resident plugin handles",
                    quarantined_);
        return Status::Error(StatusCode::kQuota, "quarantine_full");
    }

    Library candidate;
    candidate.entry.path = path;
    candidate.entry.state = CatalogState::kFailed;
#if defined(__linux__)
    void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    struct PendingHandle {
        void* handle;
        ~PendingHandle() {
            if (handle)
                close_library(handle);
        }
    } pending{handle};
    if (!handle) {
        const auto* message = dlerror();
        candidate.entry.reason =
            std::string("dlopen_failed: ") + (message ? message : "");
    } else {
        dlerror();
        const auto symbol = dlsym(handle, "il_plugin_entry");
        if (dlerror() || !symbol) {
            candidate.entry.reason = "symbol_missing: il_plugin_entry";
        } else {
            const auto descriptor =
                reinterpret_cast<const il_plugin_v1* (*)()>(symbol)();
            candidate.entry = validate(descriptor, path, geteuid() == 0);
            if (candidate.entry.state == CatalogState::kAvailable) {
                std::memcpy(&candidate.descriptor, descriptor,
                            std::min<size_t>(descriptor->struct_size,
                                             sizeof(il_plugin_v1)));
                if (!parse_metric_schema(candidate.entry.metric_schema_json,
                                         &candidate.metrics)) {
                    return Status::Error(StatusCode::kConfiguration,
                                         "invalid metric schema");
                }
                if (candidate.entry.capabilities & IL_CAP_PROFILE) {
                    IL_LOG_WARN("plugin {} declares reserved IL_CAP_PROFILE",
                                candidate.entry.key.plugin_id);
                }
                candidate.handle = handle;
                candidate.last_unref_ns = clock_.NowNs();
                const auto key = candidate.entry.key;
                const auto [it, inserted] =
                    libraries_.try_emplace(key, std::move(candidate));
                if (!inserted) {
                    candidate.entry.state = CatalogState::kFailed;
                    candidate.entry.reason = "duplicate_plugin_key";
                    catalog_.publish(candidate.entry, true);
                    return Status::Error(StatusCode::kState,
                                         "duplicate plugin identity");
                }
                pending.handle = nullptr;
                *library = &it->second;
                return Status::Ok();
            }
        }
    }
#else
    candidate.entry.reason = "dlopen_unsupported";
#endif
    catalog_.publish(candidate.entry, true);
    return candidate.entry.state == CatalogState::kIncompatible
               ? Status::Error(StatusCode::kUnimplemented,
                               "incompatible plugin descriptor")
               : Status::Error(StatusCode::kIo, "plugin load failed");
}

Status Loader::load(std::string path, InstanceOptions options,
                    std::shared_ptr<Lifecycle>* instance) {
    if (!on_management())
        return wrong_lane();
    if (!instance || path.empty()) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "missing plugin path or output");
    }
    if (instances_.count(options.id)) {
        return Status::Error(StatusCode::kState, "instance already exists");
    }
    Library* library = nullptr;
    const auto opened = open(full_path(path), &library);
    if (!opened.ok())
        return opened;

    auto series = registry_.make_instance(options.id, library->metrics);
    if (!series)
        return Status::Error(StatusCode::kState,
                             "instance has retained batches");
    auto pending = std::shared_ptr<Lifecycle>(
        new Lifecycle(options.id, library->entry, library->descriptor, clock_,
                      pool_, std::move(series), std::move(options.hooks)));
    library->arenas.erase(
        std::remove_if(library->arenas.begin(), library->arenas.end(),
                       [](const auto& arena) { return arena.expired(); }),
        library->arenas.end());
    library->arenas.push_back(pending->host_.arena_lifetime());
    instances_.emplace(options.id, Active{pending, library});
    ++library->facts.references;
    pending->transition(InstanceState::kLoaded);
    auto status = pending->create(options.config);
    if (status.ok())
        status = pending->configure(options.config, true, options.revision,
                                    options.step_timeout);
    if (status.ok())
        status = pending->configure(options.config, false, options.revision,
                                    options.step_timeout);
    if (status.ok() && options.run)
        status = pending->start();
    if (!status.ok()) {
        auto failed = library->entry;
        failed.state = CatalogState::kFailed;
        failed.reason = pending->last_error().empty() ? status.message()
                                                      : pending->last_error();
        const auto removed = remove(options.id, options.step_timeout);
        if (!removed.ok()) {
            failed.reason += "; ";
            failed.reason += removed.message();
        }
        catalog_.publish(failed, true);
        return status;
    }

    library->entry.state = CatalogState::kLoaded;
    library->entry.references = library->facts.references;
    library->entry.reason.clear();
    catalog_.publish(library->entry);
    *instance = pending;
    pending->publish_initial_transitions();
    return Status::Ok();
}

void Loader::unref(Library& library, const Lifecycle& instance) {
    auto& facts = library.facts;
    facts.idle = facts.idle && !instance.in_flight();
    facts.callbacks_cancelled =
        facts.callbacks_cancelled && instance.host_.cancelled();
    facts.stopped_cleanly = facts.stopped_cleanly && instance.stopped_cleanly_;
    facts.arenas_released =
        facts.arenas_released && instance.host_.arenas_in_use() == 0;
    if (--facts.references == 0)
        library.last_unref_ns = clock_.NowNs();
    library.entry.references = facts.references;
}

Status Loader::remove(uint32_t id, std::chrono::milliseconds timeout) {
    if (!on_management())
        return wrong_lane();
    const auto it = instances_.find(id);
    if (it == instances_.end())
        return Status::Error(StatusCode::kState, "unknown plugin instance");
    auto& [instance, library] = it->second;
    const auto status = instance->stop(timeout);
    if (!instance->stopped_cleanly_ || !instance->host_.cancelled()) {
        library->accepting_instances = false;
    }
    if (instance->instance_ || instance->in_flight()) {
        return status;
    }
    unref(*library, *instance);
    instance->host_.detach_series();
    if (instance->published_ && library->entry.state == CatalogState::kLoaded) {
        catalog_.publish(library->entry);
    }
    instances_.erase(it);
    return status;
}

UnloadDecision Loader::unload(Library& library, uint64_t now, bool shutdown) {
    auto& facts = library.facts;
    facts.grace_elapsed = shutdown || (now >= library.last_unref_ns &&
                                       now - library.last_unref_ns >=
                                           options_.unload_grace_ms * kNsPerMs);
    // Re-evaluate at the grace deadline: consumers may have released batches
    // since unref. No instance can create new batches after references reaches
    // 0.
    if (facts.references == 0) {
        facts.arenas_released =
            std::all_of(library.arenas.begin(), library.arenas.end(),
                        [](const auto& arena) { return arena.expired(); });
    }
    facts.quarantine_full =
        quarantined_ && quarantined_ >= options_.max_quarantined;
    auto decision = policy_.decide(facts);
    if (decision.action == UnloadAction::kClose &&
        !close_library(library.handle)) {
        decision = policy_.close_failed();
    }
    return decision;
}

Status Loader::collect() {
    return collect(false);
}

// Note:.agents/notes/implemented/architecture/2026-11-26-adr-001-plugin-unload-auto.md
Status Loader::collect(bool shutdown) {
    if (!on_management())
        return wrong_lane();
    const auto now = clock_.NowNs();
    bool failed = false;
    for (auto it = libraries_.begin(); it != libraries_.end();) {
        auto& library = it->second;
        if (library.unload_failed) {
            ++it;
            continue;
        }
        if (library.quarantined) {
            // A management collect may retry an arena-only quarantine after
            // all consumers release their references. Unsafe callbacks/threads,
            // explicit quarantine and mixed failure reasons remain resident.
            if (library.entry.quarantine_reason != kArena ||
                !std::all_of(
                    library.arenas.begin(), library.arenas.end(),
                    [](const auto& arena) { return arena.expired(); })) {
                ++it;
                continue;
            }
            library.quarantined = false;
            --quarantined_;
        }
        const auto decision = unload(library, now, shutdown);
        auto entry = library.entry;
        switch (decision.action) {
            case UnloadAction::kWait:
                break;
            case UnloadAction::kClose:
                if (entry.state == CatalogState::kLoaded) {
                    entry.state = CatalogState::kAvailable;
                    entry.quarantine_reason = 0;
                    entry.reason.clear();
                    catalog_.publish(entry);
                }
                it = libraries_.erase(it);
                continue;
            case UnloadAction::kQuarantine:
                library.quarantined = true;
                ++quarantined_;
                entry.quarantine_reason = decision.reason;
                entry.reason = "quarantined";
                if (decision.reason & kArena) {
                    ++arena_leak_unloads_;
                    entry.reason = "quarantined: arena_leak";
                }
                library.entry = entry;
                catalog_.publish(entry);
                break;
            case UnloadAction::kFail:
                failed = library.unload_failed = true;
                entry.state = CatalogState::kFailed;
                entry.quarantine_reason = decision.reason;
                entry.reason = "unload_failed";
                catalog_.publish(entry);
                break;
        }
        ++it;
    }
    return failed ? Status::Error(StatusCode::kState, "unload_failed")
                  : Status::Ok();
}

std::optional<uint64_t> Loader::next_deadline_ns() const {
    std::optional<uint64_t> next;
    const auto interval = options_.unload_mode == UnloadMode::kAuto
                              ? options_.unload_grace_ms * kNsPerMs
                              : 0;
    for (const auto& [key, library] : libraries_) {
        if (library.facts.references || library.quarantined ||
            library.unload_failed)
            continue;
        const auto deadline = interval > UINT64_MAX - library.last_unref_ns
                                  ? UINT64_MAX
                                  : library.last_unref_ns + interval;
        if (!next || deadline < *next)
            next = deadline;
    }
    return next;
}

}  // namespace illuminator::plugin
