#include "src/runtime/runtime.h"
#include "src/control/features.h"
#include "src/control/read_model.h"
#include "src/data/codec.h"
#include "src/runtime/scanner.h"
#include "src/runtime/scheduler_runner.h"
#include "src/plugin/loader.h"
#include "src/plugin/schema.h"
#include "src/core/platform/posix/posix_clock.h"
#include "src/core/platform/posix/posix_timer_fd.h"
#include "src/core/timer_service.h"
#include "src/runtime/metric_store.h"
#include "src/core/logging.h"
#include <condition_variable>
#include <future>
#include <set>
namespace illuminator::runtime {
using control::Command;
using control::CommandKind;
using control::Json;
using control::RunState;
namespace {
using core::Status;
using core::StatusCode;
std::string state(plugin::InstanceState s) {
    static const char* names[] = {"discovered", "loaded",  "created",
                                  "configured", "running", "paused",
                                  "stopping",   "stopped", "failed"};
    return names[unsigned(s)];
}
std::string state(plugin::CatalogState s) {
    static const char* names[] = {"available", "loaded", "incompatible",
                                  "failed"};
    return names[unsigned(s)];
}
std::optional<control::OperationError> error(const Status& s) {
    if (s.ok())
        return {};
    const char* code =
        s.code() == StatusCode::kTimeout            ? "timeout"
        : s.code() == StatusCode::kConfiguration    ? "config"
        : s.code() == StatusCode::kPermission       ? "permission_required"
        : s.code() == StatusCode::kRevisionConflict ? "revision_conflict"
                                                    : "runtime";
    return control::OperationError{code, s.message()};
}
uint64_t interval(const Json& cfg) {
    return cfg.is_object()
               ? std::max(100ULL, cfg.value("interval_ms", 1000ULL)) *
                     1000000ULL
               : 1000000000ULL;
}
}  // namespace
struct Runtime::Impl {
    HostConfig config;
    control::Commands commands;
    std::shared_ptr<Publication> publication;
    core::platform::posix::PosixClock clock;
    data::SeriesRegistry registry;
    data::BatchPool pool;
    core::Scheduler scheduler;
    core::Watchdog watchdog;
    core::ThreadPool compute, blocking;
    SchedulerRunner runner;
    std::thread manager, l1;
    std::atomic<bool> stopping{false}, shutdown{false};
    bool unsafe_resident = false;
    std::shared_ptr<const Json> snapshot =
        std::make_shared<const Json>(Json::object());
    const uint64_t steady_anchor = control::steady_ns(),
                   epoch_anchor = control::epoch_ns();
    MetricStore metrics;
    struct Instance {
        std::atomic<bool> wakeup{false};
        std::string id, plugin_id, path, version, owner_feature;
        RunState desired = RunState::kRunning;
        core::Band band = core::Band::kNormal;
        uint32_t stream = 0;
        Json config, config_schema, ui_schema;
        uint64_t desired_revision = 1, capabilities = 0, generation = 0;
        core::InstanceHandle handle;
        core::TimerId timer = 0;
        bool registered = false;
        std::shared_ptr<plugin::Lifecycle> life;
        std::atomic<uint64_t> steps{0};
    };
    // This map is management-owned. Data callbacks capture a stable Instance.
    std::map<std::string, std::unique_ptr<Instance>> instances;
    std::set<uint32_t> used_streams;
    uint64_t next_stream = 1;
    std::map<std::string, control::Feature> feature_state;
    std::shared_ptr<const std::map<uint32_t, uint64_t>> capabilities =
        std::make_shared<const std::map<uint32_t, uint64_t>>();
    plugin::Catalog* catalog = nullptr;
    plugin::Loader* loader = nullptr;
    core::TimerService* timers = nullptr;
    std::mutex timer_mutex;
    struct WatchSlot {
        std::atomic<uint32_t> stream{0}, stalls{0}, actions{0};
    };
    std::array<WatchSlot, core::Scheduler::kMaxInstances> watch_slots;
    struct Timing {
        Impl& owner;
        std::atomic<bool> stopped{false};
        std::thread thread;
        explicit Timing(Impl& o)
            : owner(o), thread([this] {
                  while (!stopped) {
                      {
                          std::lock_guard<std::mutex> lock(owner.timer_mutex);
                          owner.timers->DispatchDue(owner.clock.NowNs());
                      }
                      std::this_thread::sleep_for(std::chrono::milliseconds(1));
                  }
              }) {}
        void stop() {
            stopped = true;
            if (thread.joinable())
                thread.join();
        }
        ~Timing() { stop(); }
    };

    // Note:.agents/notes/implemented/architecture/2026-11-26-adr-008-fixed-execution-pools.md
    Impl(HostConfig c, std::shared_ptr<Publication> output)
        : config(std::move(c)),
          commands(config.max_pending_ops,
                   config.idempotency_ttl_s * 1000000000ULL),
          publication(std::move(output)),
          registry({config.max_series_per_instance, config.max_series_total}),
          pool(256, config.step_budget_bytes,
               {config.max_records, config.max_bytes, config.max_global_bytes}),
          compute(config.compute_threads, 512),
          blocking(config.blocking_threads, 512, core::PoolKind::kBlocking),
          runner(scheduler, compute, blocking, watchdog),
          metrics({config.retention_points, config.rollup_windows,
                   steady_anchor, epoch_anchor},
                  *publication) {
        runner.capabilities = [this](uint32_t id) {
            auto map = std::atomic_load(&capabilities);
            auto it = map->find(id);
            return it == map->end() ? 0 : it->second;
        };
    }
    uint64_t epoch(uint64_t ts) const {
        return data::Codec::translate_timestamp(ts, steady_anchor,
                                                epoch_anchor);
    }
    Json plugin_json(const plugin::CatalogEntry& e) {
        return {{"id", e.key.plugin_id},
                {"version", e.key.version},
                {"abi_major", e.key.abi_major},
                {"abi_minor", e.abi_minor},
                {"display_name", e.display_name},
                {"kind", e.kind == IL_KIND_SOURCE ? "source" : "processor"},
                {"capabilities", e.capabilities},
                {"state", state(e.state)},
                {"path", e.path},
                {"mtime_ns", e.mtime_ns},
                {"file_missing", e.file_missing},
                {"update_available", e.update_available},
                {"needs_root_unmet", e.needs_root_unmet},
                {"load_error", e.reason},
                {"config_schema", control::parse_json(e.config_schema_json)},
                {"metric_schema", control::parse_json(e.metric_schema_json)},
                {"ui_schema", control::parse_json(e.ui_schema_json)}};
    }
    Json instance_json(const Instance& i, size_t series_count,
                       uint64_t dropped_frames) {
        return {
            {"id", i.id},
            {"plugin_id", i.plugin_id},
            {"version", i.version},
            {"stream_id", i.stream},
            {"state", state(i.life->state())},
            {"desired_state",
             i.desired == RunState::kRunning ? "running" : "paused"},
            {"owner_feature",
             i.owner_feature.empty() ? Json(nullptr) : Json(i.owner_feature)},
            {"applied_revision", i.life->applied_revision()},
            {"desired_revision", i.desired_revision},
            {"priority", unsigned(i.band)},
            {"band",
             std::array<const char*, 4>{"control", "realtime", "normal",
                                        "background"}[unsigned(i.band)]},
            {"config", i.config},
            {"config_schema", i.config_schema},
            {"ui_schema", i.ui_schema},
            {"stats",
             {{"steps", i.steps.load()},
              {"step_us_ewma", 0},
              {"step_overruns", scheduler.over_budget_steps(i.handle)},
              {"dropped_samples", i.life->dropped_samples()},
              {"series_overflow", i.life->series_overflow()},
              {"dropped_data_frames", dropped_frames},
              {"series_count", series_count},
              {"stalled_count", watchdog.consecutive_stalls(i.stream)}}}};
    }
    Json override_for(const std::string& id) const {
        auto features = config.value.value("features", Json::object());
        return features.value(id, Json::object());
    }
    void publish() {
        Json plugins = Json::array(), items = Json::array(),
             features = Json::array();
        const auto stats = publication->stats();
        auto series_counts = metrics.series_counts();
        size_t running = 0, paused = 0, failed = 0;
        for (const auto& [id, i] : instances) {
            auto item =
                instance_json(*i, series_counts[i->stream], stats.dropped_data);
            running += item["state"] == "running";
            paused += item["state"] == "paused";
            failed += item["state"] == "failed";
            items.push_back(std::move(item));
        }
        const auto snap = catalog->snapshot();
        std::map<std::string, Json> selected;
        for (const auto& [path, e] : snap->paths) {
            auto p = plugin_json(e);
            p["instances"] = Json::array();
            for (const auto& i : items)
                if (i["plugin_id"] == p["id"])
                    p["instances"].push_back(i);
            plugins.push_back(p);
            if (!e.key.plugin_id.empty() &&
                (!selected.count(e.key.plugin_id) ||
                 selected[e.key.plugin_id]["version"] < p["version"]))
                selected[e.key.plugin_id] = p;
        }
        for (const auto& [id, p] : selected) {
            const auto schema = p["config_schema"], ui = p["ui_schema"],
                       over = override_for(id);
            auto defaults = control::config_defaults(schema);
            if (over.contains("default_config"))
                defaults = control::merge_config(std::move(defaults),
                                                 over["default_config"]);
            const auto& feature = feature_state[id];
            const auto config_value = feature.config.value_or(defaults);
            const auto in = feature.instance_id
                                ? instances.find(*feature.instance_id)
                                : instances.end();
            Json owned = Json::array();
            if (in != instances.end())
                owned.push_back(instance_json(*in->second,
                                              series_counts[in->second->stream],
                                              stats.dropped_data));
            std::string reason;
            if (p.value("needs_root_unmet", false))
                reason = "permission_required";
            else if (p.value("file_missing", false))
                reason = "file_missing";
            else if (p["state"] == "incompatible")
                reason = "incompatible";
            else if (p["state"] == "failed")
                reason = "load_error";
            const bool available = reason.empty();
            std::string status = "disabled";
            if (in != instances.end()) {
                const auto s = in->second->life->state();
                status = s == plugin::InstanceState::kRunning ||
                                 s == plugin::InstanceState::kPaused
                             ? "enabled"
                         : s == plugin::InstanceState::kFailed ? "failed"
                                                               : "disabled";
            } else if (feature.error)
                status = "failed";
            Json f = {
                {"id", id},
                {"plugin_id", id},
                {"plugin_version", p["version"]},
                {"title", ui.value("title", p.value("display_name", id))},
                {"group", over.value("group", ui.value("group", "System"))},
                {"icon", over.value("icon", ui.value("icon", "activity"))},
                {"order", over.value("order", ui.value("order", 0))},
                {"state", status},
                {"desired_enabled", feature.desired_enabled},
                {"available", available},
                {"availability",
                 {{"can_enable", available},
                  {"reason_code", reason},
                  {"message", p.value("load_error", "")}}},
                {"needs_root_unmet", p["needs_root_unmet"]},
                {"default_config", defaults},
                {"config", config_value},
                {"revision", feature.revision},
                {"desired_revision", feature.desired_revision},
                {"desired_config",
                 feature.desired_config.value_or(config_value)},
                {"config_schema", schema},
                {"ui_schema", ui},
                {"summary", ui.value("summary", Json::array())},
                {"instances", owned},
                {"active_operation", nullptr},
                {"error", control::error_json(feature.error)},
                {"last_error", control::error_json(feature.error)}};
            features.push_back(std::move(f));
        }
        Json out = {
            {"plugins", plugins},
            {"instances", items},
            {"features", features},
            {"catalog_revision", snap->revision},
            {"config", config.value},
            {"shutting_down", shutdown.load()},
            {"health",
             {{"status", shutdown ? "shutting_down"
                         : failed ? "degraded"
                                  : "ok"},
              {"version", "0.1.0"},
              {"uptime_s", (control::steady_ns() - steady_anchor) / 1e9},
              {"instances",
               {{"running", running}, {"paused", paused}, {"failed", failed}}},
              {"ws_clients", stats.clients},
              {"dropped_batches", metrics.dropped_batches.load()},
              {"consumed_batches", metrics.consumed_batches.load()},
              {"dropped_tasks",
               runner.dropped_tasks.load() + scheduler.dropped_tasks()},
              {"dropped_data_frames", stats.dropped_data},
              {"dropped_history_frames", stats.dropped_history},
              {"dropped_control_frames", stats.dropped_control}}}};
        std::atomic_store(&snapshot,
                          std::make_shared<const Json>(std::move(out)));
        auto caps = std::make_shared<std::map<uint32_t, uint64_t>>();
        for (const auto& [id, i] : instances)
            (*caps)[i->stream] = i->capabilities;
        std::atomic_store(
            &capabilities,
            std::shared_ptr<const std::map<uint32_t, uint64_t>>(caps));
    }
    std::optional<plugin::CatalogEntry> entry(const std::string& id,
                                              const std::string& version = "") {
        const auto snap = catalog->snapshot();
        std::optional<plugin::CatalogEntry> best;
        for (const auto& [key, e] : snap->plugins)
            if (key.plugin_id == id &&
                (version.empty() || version == key.version) &&
                (!best || best->key.version < key.version))
                best = e;
        return best;
    }
    uint32_t allocate(const std::string& id) {
        const bool numeric =
            !id.empty() &&
            id.find_first_not_of("0123456789") == std::string::npos;
        if (numeric) {
            uint64_t v;
            try {
                v = std::stoull(id);
            } catch (...) {
                return 0;
            }
            if (!v || v > UINT32_MAX || used_streams.count(v))
                return 0;
            used_streams.insert(v);
            return v;
        }
        while (next_stream <= UINT32_MAX && used_streams.count(next_stream))
            ++next_stream;
        if (next_stream > UINT32_MAX)
            return 0;
        const auto v = uint32_t(next_stream++);
        used_streams.insert(v);
        return v;
    }
    static void step(void* context, const core::Budget& budget) {
        auto& i = *static_cast<Instance*>(context);
        auto result = i.life->step(i.generation, budget);
        if (result.status.ok())
            ++i.steps;
    }
    Status schedule(Instance& i) {
        if (i.registered)
            return Status::Ok();
        auto s = scheduler.Register(
            i.stream, i.band, {config.step_budget_us, config.step_budget_bytes},
            &i.handle);
        if (!s.ok())
            return s;
        i.registered = true;
        i.generation = i.life->generation();
        std::lock_guard<std::mutex> timer_lock(timer_mutex);
        s = watchdog.Register(i.stream);
        if (!s.ok()) {
            auto ignored = scheduler.Unregister(i.handle);
            (void)ignored;
            i.registered = false;
            return s;
        }
        watch_slots[i.handle.slot].actions = 0;
        watch_slots[i.handle.slot].stalls = 0;
        watch_slots[i.handle.slot].stream = i.stream;
        {
            s = timers->ScheduleTaskAt(
                clock.NowNs() + interval(i.config), interval(i.config),
                i.handle, {step, &i}, &i.timer,
                config.misfire_policy == "skip" ? core::MisfirePolicy::kSkip
                : config.misfire_policy == "backfill"
                    ? core::MisfirePolicy::kBackfill
                    : core::MisfirePolicy::kFireOnce);
        }
        if (!s.ok()) {
            auto a = watchdog.Unregister(i.stream);
            auto b = scheduler.Unregister(i.handle);
            (void)a;
            (void)b;
            i.registered = false;
        }
        return s;
    }
    bool unschedule(Instance& i) {
        if (!i.registered)
            return true;
        if (i.timer) {
            std::lock_guard<std::mutex> lock(timer_mutex);
            auto s = timers->Cancel(i.timer);
            (void)s;
            i.timer = 0;
        }
        auto canceled = scheduler.Cancel(i.handle);
        (void)canceled;
        const auto until =
            control::steady_ns() + uint64_t(config.step_timeout_ms) * 1000000;
        while (scheduler.IsInFlight(i.handle) && control::steady_ns() < until)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (scheduler.IsInFlight(i.handle))
            return false;
        auto unregistered = scheduler.Unregister(i.handle);
        if (!unregistered.ok())
            return false;
        std::lock_guard<std::mutex> timer_lock(timer_mutex);
        watch_slots[i.handle.slot].stream = 0;
        watch_slots[i.handle.slot].actions = 0;
        auto s = watchdog.Unregister(i.stream);
        (void)s;
        i.registered = false;
        return true;
    }
    Status create(const std::string& id, const std::string& plugin_id, Json cfg,
                  bool running, uint64_t revision, const std::string& version,
                  uint8_t priority, std::string owner = {}) {
        if (instances.count(id))
            return Status::Error(StatusCode::kState, "instance exists");
        auto e = entry(plugin_id, version);
        if (!e)
            return Status::Error(StatusCode::kInvalidArgument,
                                 "unknown plugin");
        if (!plugin::validate_config(control::parse_json(e->config_schema_json),
                                     cfg, nullptr))
            return Status::Error(StatusCode::kConfiguration,
                                 "schema changed before execution");
        auto loaded = loader->ensure_loaded(e->path);
        if (!loaded.ok())
            return loaded;
        auto i = std::make_unique<Instance>();
        i->id = id;
        i->plugin_id = plugin_id;
        i->stream = allocate(id);
        if (!i->stream)
            return Status::Error(StatusCode::kQuota, "stream id unavailable");
        i->band = core::Band(priority);
        i->owner_feature = std::move(owner);
        i->path = e->path;
        i->version = e->key.version;
        i->config = cfg;
        i->desired = running ? RunState::kRunning : RunState::kPaused;
        i->desired_revision = revision;
        i->capabilities = e->capabilities;
        i->config_schema = control::parse_json(e->config_schema_json);
        i->ui_schema = control::parse_json(e->ui_schema_json);
        auto* ptr = i.get();
        plugin::Loader::InstanceOptions options;
        const auto text = cfg.dump();
        options.id = i->stream;
        options.config = text;
        options.revision = revision;
        options.run = true;
        options.step_timeout =
            std::chrono::milliseconds(config.step_timeout_ms);
        options.hooks.host.batch = [this](auto b) {
            metrics.batch(std::move(b));
        };
        options.hooks.host.cancel_all = [this, ptr](uint32_t) {
            return unschedule(*ptr);
        };
        options.hooks.host.suspend = [this, ptr](uint32_t) {
            if (ptr->registered && ptr->timer) {
                std::lock_guard<std::mutex> lock(timer_mutex);
                auto s = timers->Cancel(ptr->timer);
                (void)s;
                ptr->timer = 0;
            }
            if (ptr->registered) {
                auto s = scheduler.Cancel(ptr->handle);
                (void)s;
            }
        };
        options.hooks.host.wakeup = [ptr](uint32_t) {
            ptr->wakeup.store(true);
        };
        options.hooks.host.notify = [this](plugin::HostEvent e) {
            publication->event(e.severity, e.instance, epoch(e.ts_ns), e.code,
                               e.message);
        };
        options.hooks.state_changed = [this](plugin::LifecycleEvent e) {
            publication->event(e.error ? IL_SEV_ERROR : IL_SEV_INFO, e.id,
                               epoch(e.ts_ns), "lifecycle", state(e.to));
        };
        auto s = loader->load(e->path, std::move(options), &i->life);
        if (!s.ok())
            return s;
        if (!running)
            s = i->life->pause(
                std::chrono::milliseconds(config.step_timeout_ms));
        if (running)
            s = schedule(*i);
        if (!i->owner_feature.empty()) {
            auto& feature = feature_state.at(i->owner_feature);
            feature.instance_id = id;
            feature.apply(i->config, i->life->applied_revision());
        }
        instances[id] = std::move(i);
        return s;
    }
    Status remove(const std::string& id, bool preserve_intent = false) {
        auto it = instances.find(id);
        if (it == instances.end())
            return Status::Ok();
        auto& i = *it->second;
        if (!unschedule(i))
            return Status::Error(StatusCode::kTimeout,
                                 "scheduled work did not drain");
        auto s = loader->remove(
            i.stream, std::chrono::milliseconds(config.step_timeout_ms));
        // 销毁后即撤销关联。超时仍在执行时保留实例和回调上下文。
        if (loader->has_instance(i.stream))
            return s;
        if (!i.owner_feature.empty()) {
            auto& feature = feature_state.at(i.owner_feature);
            if (preserve_intent)
                feature.instance_id.reset();
            else
                feature.detach();
        }
        metrics.erase(i.stream);
        instances.erase(it);
        return s;
    }
    Status update(Instance& i, const Command& command) {
        const auto& cfg = command.config ? *command.config : i.config;
        if (!plugin::validate_config(i.config_schema, cfg, nullptr))
            return Status::Error(StatusCode::kConfiguration,
                                 "invalid configuration");
        const auto current = i.life->applied_revision();
        if (command.expected_revision && *command.expected_revision != current)
            return Status::Error(StatusCode::kRevisionConflict,
                                 "revision changed before execution");
        const auto revision = current + 1;
        commands.set_revisions(command.id, current, revision);
        i.desired = command.run_state.value_or(i.desired);
        i.desired_revision = revision;
        auto* feature = i.owner_feature.empty()
                            ? nullptr
                            : &feature_state.at(i.owner_feature);
        if (feature)
            feature->request(cfg, revision);
        if (!unschedule(i))
            return Status::Error(StatusCode::kTimeout,
                                 "scheduled work did not drain");
        const auto timeout = std::chrono::milliseconds(config.step_timeout_ms);
        auto s = Status::Ok();
        if (i.life->state() == plugin::InstanceState::kRunning)
            s = i.life->pause(timeout);
        if (s.ok())
            s = i.life->configure(cfg.dump(), true, revision, timeout);
        if (s.ok())
            s = i.life->configure(cfg.dump(), false, revision, timeout);
        if (s.ok()) {
            i.config = cfg;
            if (feature)
                feature->apply(i.config, revision);
        }
        if (s.ok() && i.desired == RunState::kRunning)
            s = i.life->start();
        if (s.ok() && i.desired == RunState::kRunning)
            s = schedule(i);
        if (feature)
            feature->error = error(s);
        return s;
    }
    std::optional<control::OperationError> execute_feature(
        const Command& command) {
        auto& feature = feature_state[command.target];
        if (auto invalid = feature.check(command))
            return invalid;

        Status result = Status::Ok();
        switch (command.kind) {
            case CommandKind::kEnableFeature: {
                const auto revision = feature.revision + 1;
                commands.set_revisions(command.id, feature.revision, revision);
                feature.desired_enabled = true;
                feature.request(*command.config, revision);
                result =
                    create(command.instance_id, command.target, *command.config,
                           true, revision, command.version, command.priority,
                           command.target);
                break;
            }
            case CommandKind::kDisableFeature: {
                feature.desired_enabled = false;
                const auto owned = feature.instance_id;
                const auto descriptor =
                    command.purge ? entry(command.target, command.version)
                                  : std::nullopt;
                const auto path = owned        ? instances.at(*owned)->path
                                  : descriptor ? descriptor->path
                                               : "";
                if (owned)
                    result = remove(*owned);
                if (result.ok() && command.purge) {
                    if (!path.empty())
                        result = loader->unload_path(path);
                    if (result.ok())
                        feature.purge_config();
                }
                break;
            }
            case CommandKind::kUpdateFeature:
                if (feature.instance_id) {
                    result =
                        update(*instances.at(*feature.instance_id), command);
                } else {
                    const auto descriptor =
                        entry(command.target, command.version);
                    if (!descriptor ||
                        !plugin::validate_config(
                            control::parse_json(descriptor->config_schema_json),
                            *command.config, nullptr))
                        return control::OperationError{
                            "config",
                            "configuration schema changed before execution"};
                    const auto revision = feature.revision + 1;
                    commands.set_revisions(command.id, feature.revision,
                                           revision);
                    feature.request(*command.config, revision);
                    feature.apply(*command.config, revision);
                }
                break;
            default:
                std::abort();
        }
        feature.error = error(result);
        return feature.error;
    }
    std::optional<control::OperationError> execute(const Command& c) {
        if (control::steady_ns() >= c.deadline_ns)
            return control::OperationError{"timeout",
                                           "command expired before execution"};
        switch (c.kind) {
            case CommandKind::kShutdown:
                shutdown = true;
                return {};
            case CommandKind::kLoadPlugin:
                return error(loader->ensure_loaded(c.path));
            case CommandKind::kUnloadPlugin:
                if (c.force) {
                    std::vector<std::string> ids;
                    for (const auto& [id, i] : instances)
                        if (i->plugin_id == c.target)
                            ids.push_back(id);
                    for (const auto& id : ids) {
                        auto s = remove(id);
                        if (!s.ok())
                            return error(s);
                    }
                }
                return error(loader->unload_path(c.path));
            case CommandKind::kCreateInstance:
                return error(create(c.target, c.plugin_id,
                                    c.config.value_or(Json::object()),
                                    c.run_state != RunState::kPaused, 1,
                                    c.version, c.priority));
            case CommandKind::kUpdateInstance:
            case CommandKind::kDeleteInstance: {
                const auto it = instances.find(c.target);
                if (it == instances.end() ||
                    (c.stream_id && *c.stream_id != it->second->stream))
                    return control::OperationError{
                        "conflict", "instance changed before execution"};
                return error(c.kind == CommandKind::kUpdateInstance
                                 ? update(*it->second, c)
                                 : remove(c.target, !c.stream_id));
            }
            case CommandKind::kEnableFeature:
            case CommandKind::kDisableFeature:
            case CommandKind::kUpdateFeature:
                return execute_feature(c);
        }
        std::abort();
    }
    void management(std::promise<std::string> ready) {
        try {
            plugin::Catalog catalog_value;
            plugin::Loader::Options opts;
            opts.unload_grace_ms = config.unload_grace_ms;
            opts.max_quarantined = config.max_quarantined;
            opts.unload_mode = config.unload_policy == "strict"
                                   ? plugin::UnloadMode::kStrict
                               : config.unload_policy == "quarantine"
                                   ? plugin::UnloadMode::kQuarantine
                                   : plugin::UnloadMode::kAuto;
            plugin::Loader loader_value(catalog_value, clock, registry, pool,
                                        opts);
            catalog = &catalog_value;
            loader = &loader_value;
            core::platform::posix::PosixTimerFd timer_fd;
            core::TimerService timer_service(clock, timer_fd, scheduler);
            timers = &timer_service;
            Scanner scanner(config.plugin_dirs, config.plugin_glob);
            for (const auto& path : scanner.scan()) {
                auto s = loader->probe(path);
                (void)s;
            }
            core::Watchdog::Hooks hooks;
            hooks.context = this;
            hooks.request_stop = [](void* ptr, uint32_t stream) {
                auto& self = *static_cast<Impl*>(ptr);
                for (auto& slot : self.watch_slots)
                    if (slot.stream.load() == stream) {
                        slot.actions.fetch_or(1);
                        return;
                    }
            };
            hooks.request_quarantine = [](void* ptr, uint32_t stream) {
                auto& self = *static_cast<Impl*>(ptr);
                for (auto& slot : self.watch_slots)
                    if (slot.stream.load() == stream) {
                        slot.actions.fetch_or(2);
                        return;
                    }
            };
            hooks.event = [](void* ptr, const core::StallEvent& event) {
                auto& self = *static_cast<Impl*>(ptr);
                for (auto& slot : self.watch_slots)
                    if (slot.stream.load() == event.instance_id) {
                        slot.stalls = event.consecutive_stalls;
                        slot.actions.fetch_or(4);
                        return;
                    }
            };
            auto w =
                watchdog.Start(timer_service,
                               {uint64_t(config.step_timeout_ms) * 1000000,
                                config.stall_limit, config.quarantine_after},
                               hooks);
            if (!w.ok())
                throw std::runtime_error(w.message());
            Timing timing(*this);
            publish();
            auto defaults = config.value.value("instances", Json::array());
            std::set<std::string> reserved;
            for (const auto& b : defaults) {
                const auto id = b.value("id", b.value("plugin", "instance"));
                Command command(CommandKind::kCreateInstance, id);
                command.plugin_id = b.value("plugin", "");
                auto e = entry(command.plugin_id);
                auto cfg = e ? control::config_defaults(
                                   control::parse_json(e->config_schema_json))
                             : Json::object();
                if (b.contains("config"))
                    cfg = control::merge_config(std::move(cfg), b["config"]);
                command.config = std::move(cfg);
                command.run_state =
                    b.value("desired_state", "running") == "paused"
                        ? RunState::kPaused
                        : RunState::kRunning;
                command.priority =
                    control::priority_band(b.value("priority", Json("normal")))
                        .value_or(2);
                command.to_rev = 1;
                if (commands.submit(std::move(command)).state ==
                    control::SubmissionState::kAccepted)
                    reserved.insert(id);
            }
            const auto initial_snapshot = std::atomic_load(&snapshot);
            for (const auto& f : initial_snapshot->at("features"))
                if (override_for(f["id"]).value("enabled", false)) {
                    Command command(CommandKind::kEnableFeature, f["id"]);
                    command.instance_id =
                        control::feature_instance_id(command.target, reserved);
                    reserved.insert(command.instance_id);
                    command.version = f["plugin_version"];
                    command.config = f["default_config"];
                    command.expected_revision = 0;
                    command.to_rev = 1;
                    commands.submit(std::move(command));
                }
            ready.set_value("");
            uint64_t last_publish = 0;
            while (!stopping) {
                for (auto& slot : watch_slots) {
                    const auto action = slot.actions.exchange(0);
                    if (!action)
                        continue;
                    const auto stream = slot.stream.load();
                    if (!stream)
                        continue;
                    if (action & 4)
                        publication->event(IL_SEV_WARN, stream,
                                           control::epoch_ns(),
                                           "watchdog_stall",
                                           std::to_string(slot.stalls.load()));
                    if (action & 3)
                        for (const auto& [id, i] : instances)
                            if (i->stream == stream) {
                                Command command(CommandKind::kDeleteInstance,
                                                id);
                                command.owner_feature = i->owner_feature;
                                commands.submit(std::move(command));
                            }
                }
                for (auto& [id, i] : instances)
                    if (i->wakeup.exchange(false) && i->registered) {
                        auto s = scheduler.Enqueue(i->handle, {step, i.get()});
                        if (!s.ok())
                            ++runner.dropped_tasks;
                    }
                if (scanner.poll(clock.NowNs())) {
                    for (const auto& path : scanner.scan()) {
                        auto s = loader->probe(path);
                        (void)s;
                    }
                    auto s = loader->refresh();
                    (void)s;
                }
                if (auto c = commands.take()) {
                    std::optional<control::OperationError> failure;
                    try {
                        failure = execute(*c);
                    } catch (const std::exception& e) {
                        IL_LOG_ERROR("operation {} exception {}", c->id,
                                     e.what());
                        failure = control::OperationError{
                            "runtime", "operation exception"};
                    }
                    publish();
                    commands.finish(*c, failure);
                    if (const auto operation = commands.get(c->id))
                        publication->event(
                            failure ? IL_SEV_ERROR : IL_SEV_INFO, 0,
                            control::epoch_ns(), "operation",
                            control::operation_json(*operation).dump());
                }
                if (clock.NowNs() - last_publish >= 100000000ULL) {
                    publish();
                    last_publish = clock.NowNs();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            shutdown = true;
            commands.cancel_pending();
            timing.stop();
            watchdog.Stop();
            for (auto& [id, i] : instances)
                unschedule(*i);
            runner.stop();
            compute.Stop();
            blocking.Stop();
            std::vector<std::string> shutdown_ids;
            for (const auto& [id, i] : instances)
                shutdown_ids.push_back(id);
            for (const auto& id : shutdown_ids) {
                auto s = remove(id);
                if (!s.ok())
                    IL_LOG_WARN("shutdown instance {}: {}", id, s.message());
            }
            // Unsafe cancellation retains hook contexts for process lifetime.
            unsafe_resident = !instances.empty();
            publish();
            timers = nullptr;
            loader = nullptr;
            catalog = nullptr;
        } catch (const std::exception& e) {
            try {
                ready.set_value(e.what());
            } catch (...) {
            }
            shutdown = true;
            stopping = true;
            IL_LOG_ERROR("runtime manager: {}", e.what());
        }
    }
};
Runtime::Runtime(HostConfig c, std::shared_ptr<Publication> output)
    : impl_(std::make_unique<Impl>(std::move(c), std::move(output))) {}
Runtime::~Runtime() {
    stop();
    if (impl_->unsafe_resident) {
        static auto* resident = new std::vector<std::unique_ptr<Impl>>;
        static std::mutex mutex;
        std::lock_guard<std::mutex> lock(mutex);
        resident->push_back(std::move(impl_));
    }
}
std::string Runtime::start() {
    auto& i = *impl_;
    auto s = i.compute.Start();
    if (!s.ok())
        return s.message();
    s = i.blocking.Start();
    if (!s.ok())
        return s.message();
    i.l1 = std::thread([&i] { i.metrics.run(); });
    i.runner.start();
    std::promise<std::string> ready;
    auto future = ready.get_future();
    i.manager = std::thread([&i, ready = std::move(ready)]() mutable {
        i.management(std::move(ready));
    });
    return future.get();
}
void Runtime::stop() {
    if (!impl_)
        return;
    auto& i = *impl_;
    i.stopping = true;
    if (i.manager.joinable())
        i.manager.join();
    i.runner.stop();
    i.compute.Stop();
    i.blocking.Stop();
    i.metrics.stop();
    if (i.l1.joinable())
        i.l1.join();
}
bool Runtime::shutting_down() const {
    return impl_->shutdown;
}
Json Runtime::snapshot() const {
    auto out = *std::atomic_load(&impl_->snapshot);
    out["health"]["stalled_count"] = impl_->watchdog.stalled_count();
    out["health"]["consumed_batches"] = impl_->metrics.consumed_batches.load();
    out["health"]["pending_cleanups"] = impl_->metrics.pending_cleanups.load();
    out["health"]["dropped_retired_batches"] =
        impl_->metrics.dropped_retired_batches.load() +
        impl_->publication->stats().dropped_retired;
    return out;
}
Json Runtime::metrics(const control::MetricQuery& query) const {
    const auto snap = std::atomic_load(&impl_->snapshot);
    std::map<uint32_t, std::string> names;
    for (const auto& instance : snap->value("instances", Json::array()))
        names.emplace(instance["stream_id"].get<uint32_t>(),
                      instance["id"].get<std::string>());
    return impl_->metrics.query(query, names);
}
control::Commands& Runtime::commands() {
    return impl_->commands;
}
}  // namespace illuminator::runtime
