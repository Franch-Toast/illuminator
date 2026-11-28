#include "src/cli/runtime.h"
#include "src/cli/scanner.h"
#include "src/cli/scheduler_runner.h"
#include "src/plugin/loader.h"
#include "src/plugin/schema.h"
#include "src/core/platform/posix/posix_clock.h"
#include "src/core/platform/posix/posix_timer_fd.h"
#include "src/core/timer_service.h"
#include "src/data/downsampler.h"
#include "src/core/logging.h"
#include <condition_variable>
#include <future>
#include <set>
namespace illuminator::cli {
using server::Json;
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
Json error(Status s) {
    return s.ok() ? Json(nullptr)
                  : Json{{"code", s.code() == StatusCode::kTimeout ? "timeout"
                                  : s.code() == StatusCode::kConfiguration
                                      ? "config"
                                  : s.code() == StatusCode::kPermission
                                      ? "permission_required"
                                      : "runtime"},
                         {"message", s.message()}};
}
uint64_t interval(const Json& cfg) {
    return cfg.is_object()
               ? std::max(100ULL, cfg.value("interval_ms", 1000ULL)) *
                     1000000ULL
               : 1000000000ULL;
}
void put64(uint8_t* out, uint64_t v) {
    for (int i = 0; i < 8; ++i)
        out[i] = v >> (8 * i);
}
}  // namespace
struct Runtime::Impl {
    HostConfig config;
    server::Commands commands;
    server::ws::Hub hub;
    core::platform::posix::PosixClock clock;
    data::SeriesRegistry registry;
    data::BatchPool pool;
    core::Scheduler scheduler;
    core::Watchdog watchdog;
    core::ThreadPool compute, blocking;
    SchedulerRunner runner;
    std::thread manager, l1;
    std::atomic<bool> stopping{false}, l1_stopping{false}, shutdown{false};
    bool unsafe_resident = false;
    std::shared_ptr<const Json> snapshot =
        std::make_shared<const Json>(Json::object());
    std::mutex l1_mutex;
    std::condition_variable l1_ready;
    struct Item {
        std::optional<data::BatchPool::Batch> batch;
        uint32_t erase = 0;
    };
    std::deque<Item> batches;
    std::atomic<uint64_t> dropped_batches{0}, consumed_batches{0},
        dropped_retired_batches{0}, pending_cleanups{0};
    std::shared_ptr<const std::set<uint32_t>> retired_streams =
        std::make_shared<const std::set<uint32_t>>();
    const uint64_t steady_anchor = server::steady_ns(),
                   epoch_anchor = server::epoch_ns();
    const uint64_t started = steady_anchor;
    data::Aggregator aggregator;
    struct MetricRecord {
        std::shared_ptr<const data::SeriesEntry> entry;
        std::vector<data::RawPoint> points;
    };
    using MetricMap = std::map<uint32_t, std::shared_ptr<const MetricRecord>>;
    std::shared_ptr<const MetricMap> metric_snapshot =
        std::make_shared<const MetricMap>();
    struct Instance {
        std::atomic<bool> wakeup{false};
        std::string id, plugin_id, path, version, desired = "running";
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
    std::map<std::string, Json> saved_config, feature_errors;
    std::map<std::string, uint64_t> revisions;
    std::map<std::string, bool> desired_enabled;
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

    explicit Impl(HostConfig c)
        : config(std::move(c)),
          commands(config.max_pending_ops,
                   config.idempotency_ttl_s * 1000000000ULL),
          hub({config.ws_queue_bytes, config.ws_queue_frames, 32 * 1024 * 1024,
               2048}),
          registry({config.max_series_per_instance, config.max_series_total}),
          pool(256, config.step_budget_bytes,
               {config.max_records, config.max_bytes, config.max_global_bytes}),
          compute(config.compute_threads, 512),
          blocking(config.blocking_threads, 512, core::PoolKind::kBlocking),
          runner(scheduler, compute, blocking, watchdog),
          aggregator({config.retention_points, config.rollup_windows,
                      steady_anchor, epoch_anchor}) {
        runner.capabilities = [this](uint32_t id) {
            auto map = std::atomic_load(&capabilities);
            auto it = map->find(id);
            return it == map->end() ? 0 : it->second;
        };
    }
    uint64_t epoch(uint64_t ts) const {
        return ts >= steady_anchor ? epoch_anchor + (ts - steady_anchor)
                                   : epoch_anchor - (steady_anchor - ts);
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
                {"config_schema", server::parse_json(e.config_schema_json)},
                {"metric_schema", server::parse_json(e.metric_schema_json)},
                {"ui_schema", server::parse_json(e.ui_schema_json)}};
    }
    Json instance_json(const Instance& i) {
        size_t series_count = 0;
        for (const auto& e : hub.dictionary())
            series_count += e->instance == i.stream;
        return {{"id", i.id},
                {"plugin_id", i.plugin_id},
                {"version", i.version},
                {"stream_id", i.stream},
                {"state", state(i.life->state())},
                {"desired_state", i.desired},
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
                  {"dropped_data_frames", hub.dropped_data_frames.load()},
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
        size_t running = 0, paused = 0, failed = 0;
        for (const auto& [id, i] : instances) {
            auto item = instance_json(*i);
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
            auto defaults = server::config_defaults(schema);
            if (over.contains("default_config") && defaults.is_object())
                defaults.update(over["default_config"]);
            const auto config_value =
                saved_config.count(id) ? saved_config[id] : defaults;
            const auto in = instances.find(id);
            Json owned = Json::array();
            if (in != instances.end())
                owned.push_back(instance_json(*in->second));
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
            } else if (feature_errors.count(id))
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
                {"desired_enabled", desired_enabled[id]},
                {"available", available},
                {"availability",
                 {{"can_enable", available},
                  {"reason_code", reason},
                  {"message", p.value("load_error", "")}}},
                {"needs_root_unmet", p["needs_root_unmet"]},
                {"default_config", defaults},
                {"config", config_value},
                {"revision", in == instances.end()
                                 ? revisions[id]
                                 : in->second->life->applied_revision()},
                {"config_schema", schema},
                {"ui_schema", ui},
                {"summary", ui.value("summary", Json::array())},
                {"instances", owned},
                {"active_operation", commands.active(id)},
                {"error",
                 feature_errors.count(id) ? feature_errors[id] : Json(nullptr)},
                {"last_error", feature_errors.count(id) ? feature_errors[id]
                                                        : Json(nullptr)}};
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
              {"uptime_s", (server::steady_ns() - started) / 1e9},
              {"instances",
               {{"running", running}, {"paused", paused}, {"failed", failed}}},
              {"ws_clients", hub.clients()},
              {"dropped_batches", dropped_batches.load()},
              {"consumed_batches", consumed_batches.load()},
              {"dropped_tasks",
               runner.dropped_tasks.load() + scheduler.dropped_tasks()},
              {"dropped_data_frames", hub.dropped_data_frames.load()},
              {"dropped_history_frames", hub.dropped_history_frames.load()},
              {"dropped_control_frames", hub.dropped_control_frames.load()}}}};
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
            server::steady_ns() + uint64_t(config.step_timeout_ms) * 1000000;
        while (scheduler.IsInFlight(i.handle) && server::steady_ns() < until)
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
    void batch(data::BatchPool::Batch b) {
        std::lock_guard<std::mutex> l(l1_mutex);
        if (batches.size() >= 512) {
            ++dropped_batches;
            return;
        }
        if (std::atomic_load(&retired_streams)->count(b.series().id())) {
            ++dropped_retired_batches;
            return;
        }
        batches.push_back({std::move(b), 0});
        l1_ready.notify_one();
    }
    void erase(uint32_t stream) {
        // 删除先发布 tombstone；L1 清理仅登记，不阻塞 management。
        auto retired = std::make_shared<std::set<uint32_t>>(
            *std::atomic_load(&retired_streams));
        retired->insert(stream);
        std::atomic_store(&retired_streams,
                          std::shared_ptr<const std::set<uint32_t>>(retired));
        hub.erase(stream);
        {
            std::lock_guard<std::mutex> lock(l1_mutex);
            for (auto it = batches.begin(); it != batches.end();) {
                if (it->batch && it->batch->series().id() == stream) {
                    it = batches.erase(it);
                    ++dropped_retired_batches;
                } else
                    ++it;
            }
            ++pending_cleanups;
            batches.push_front({{}, stream});
        }
        l1_ready.notify_one();
    }
    Status create(const std::string& id, const std::string& plugin_id, Json cfg,
                  bool running, uint64_t revision,
                  const std::string& version = "", Json priority = "normal") {
        if (instances.count(id))
            return Status::Error(StatusCode::kState, "instance exists");
        auto e = entry(plugin_id, version);
        if (!e)
            return Status::Error(StatusCode::kInvalidArgument,
                                 "unknown plugin");
        if (!plugin::validate_config(server::parse_json(e->config_schema_json),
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
        if (priority.is_number_integer())
            i->band = core::Band(priority.get<int>());
        else if (priority == "control")
            i->band = core::Band::kControl;
        else if (priority == "realtime")
            i->band = core::Band::kRealtime;
        else if (priority == "background")
            i->band = core::Band::kBackground;
        i->path = e->path;
        i->version = e->key.version;
        i->config = cfg;
        i->desired = running ? "running" : "paused";
        i->desired_revision = revision;
        i->capabilities = e->capabilities;
        i->config_schema = server::parse_json(e->config_schema_json);
        i->ui_schema = server::parse_json(e->ui_schema_json);
        auto* ptr = i.get();
        plugin::Loader::InstanceOptions options;
        const auto text = cfg.dump();
        options.id = i->stream;
        options.config = text;
        options.revision = revision;
        options.run = true;
        options.step_timeout =
            std::chrono::milliseconds(config.step_timeout_ms);
        options.hooks.host.batch = [this](auto b) { batch(std::move(b)); };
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
            hub.control(server::ws::event(e.severity, e.instance,
                                          epoch(e.ts_ns), e.code, e.message));
        };
        options.hooks.state_changed = [this](plugin::LifecycleEvent e) {
            hub.control(server::ws::event(e.error ? IL_SEV_ERROR : IL_SEV_INFO,
                                          e.id, epoch(e.ts_ns), "lifecycle",
                                          state(e.to)));
        };
        auto s = loader->load(e->path, std::move(options), &i->life);
        if (!s.ok())
            return s;
        if (!running)
            s = i->life->pause(
                std::chrono::milliseconds(config.step_timeout_ms));
        if (running)
            s = schedule(*i);
        instances[id] = std::move(i);
        return s;
    }
    Status remove(const std::string& id) {
        auto it = instances.find(id);
        if (it == instances.end())
            return Status::Ok();
        auto& i = *it->second;
        if (!unschedule(i))
            return Status::Error(StatusCode::kTimeout,
                                 "scheduled work did not drain");
        auto s = loader->remove(
            i.stream, std::chrono::milliseconds(config.step_timeout_ms));
        // Lifecycle may report a stop failure after successfully destroying the
        // native instance. Preserve an unsafe/in-flight instance for diagnosis.
        if (loader->has_instance(i.stream))
            return s;
        erase(i.stream);
        instances.erase(it);
        return s;
    }
    Status update(const std::string& id, const Json& b, uint64_t revision) {
        auto it = instances.find(id);
        if (it == instances.end())
            return Status::Error(StatusCode::kState, "unknown instance");
        auto& i = *it->second;
        auto cfg = b.value("config", i.config);
        if (!plugin::validate_config(i.config_schema, cfg, nullptr))
            return Status::Error(StatusCode::kConfiguration,
                                 "invalid configuration");
        if (revision && i.life->applied_revision() != revision - 1)
            return Status::Error(StatusCode::kState,
                                 "revision changed before execution");
        i.desired = b.value("desired_state", i.desired);
        i.desired_revision = revision;
        if (!unschedule(i))
            return Status::Error(StatusCode::kTimeout,
                                 "scheduled work did not drain");
        auto timeout = std::chrono::milliseconds(config.step_timeout_ms);
        Status s = Status::Ok();
        if (i.life->state() == plugin::InstanceState::kRunning)
            s = i.life->pause(timeout);
        if (s.ok())
            s = i.life->configure(cfg.dump(), true, revision, timeout);
        if (s.ok())
            s = i.life->configure(cfg.dump(), false, revision, timeout);
        if (s.ok())
            i.config = cfg;
        if (s.ok() && i.desired == "running")
            s = i.life->start();
        if (s.ok() && i.desired == "running")
            s = schedule(i);
        return s;
    }
    Status execute(const server::Command& c) {
        if (server::steady_ns() > c.deadline_ns)
            return Status::Error(StatusCode::kTimeout,
                                 "command expired before execution");
        const auto& b = c.payload;
        if (c.kind == "shutdown") {
            shutdown = true;
            return Status::Ok();
        }
        if (c.kind == "plugin_load")
            return loader->ensure_loaded(b.at("path").get<std::string>());
        if (c.kind == "plugin_unload") {
            if (b.value("force", false)) {
                std::vector<std::string> ids;
                for (const auto& [id, i] : instances)
                    if (i->plugin_id == b.value("plugin_id", ""))
                        ids.push_back(id);
                for (const auto& id : ids) {
                    auto s = remove(id);
                    if (!s.ok())
                        return s;
                }
            }
            return loader->unload_path(b.at("path").get<std::string>());
        }
        if (c.kind == "instance_create")
            return create(c.target, b.at("plugin_id").get<std::string>(),
                          b.value("config", Json::object()),
                          b.value("desired_state", "running") == "running",
                          c.to_rev, b.value("version", ""),
                          b.value("priority", Json("normal")));
        if (c.kind == "instance_update")
            return update(c.target, b, c.to_rev);
        if (c.kind == "instance_delete")
            return remove(c.target);
        if (c.kind == "feature_enable") {
            desired_enabled[c.target] = true;
            saved_config[c.target] = b.at("config");
            revisions[c.target] = c.to_rev;
            auto s = create(c.target, c.target, b.at("config"), true, c.to_rev);
            if (!s.ok())
                feature_errors[c.target] = error(s);
            else
                feature_errors.erase(c.target);
            return s;
        }
        if (c.kind == "feature_disable") {
            desired_enabled[c.target] = false;
            auto s = remove(c.target);
            if (s.ok() && b.value("purge", false)) {
                auto e = entry(c.target);
                if (e)
                    s = loader->unload_path(e->path);
                if (s.ok())
                    saved_config.erase(c.target);
            }
            if (!s.ok())
                feature_errors[c.target] = error(s);
            else
                feature_errors.erase(c.target);
            return s;
        }
        if (c.kind == "feature_update") {
            auto it = instances.find(c.target);
            if (it == instances.end()) {
                saved_config[c.target] = b.at("config");
                revisions[c.target] = c.to_rev;
                return Status::Ok();
            }
            auto s = update(c.target, b, c.to_rev);
            saved_config[c.target] = it->second->config;
            revisions[c.target] = it->second->life->applied_revision();
            if (!s.ok())
                feature_errors[c.target] = error(s);
            else
                feature_errors.erase(c.target);
            return s;
        }
        return Status::Error(StatusCode::kInvalidArgument, "unknown command");
    }
    void l1_loop() {
        while (true) {
            Item item;
            {
                std::unique_lock<std::mutex> l(l1_mutex);
                l1_ready.wait(
                    l, [this] { return l1_stopping || !batches.empty(); });
                if (batches.empty() && l1_stopping)
                    break;
                item = std::move(batches.front());
                batches.pop_front();
            }
            data::SeriesRegistry::Dictionary affected;
            auto metrics = std::make_shared<MetricMap>(
                *std::atomic_load(&metric_snapshot));
            if (item.erase) {
                for (auto it = metrics->begin(); it != metrics->end();)
                    if (it->second->entry->instance == item.erase)
                        it = metrics->erase(it);
                    else
                        ++it;
                aggregator.erase_instance(item.erase);
            }
            if (item.batch) {
                auto& b = *item.batch;
                if (std::atomic_load(&retired_streams)
                        ->count(b.series().id())) {
                    ++dropped_retired_batches;
                    continue;
                }
                affected = *b.series().snapshot();
                auto s = aggregator.consume(b);
                if (!s.ok()) {
                    ++dropped_batches;
                    continue;
                }
                uint8_t* bytes = b.mutable_data();
                put64(bytes + 16,
                      aggregator.to_epoch(server::ws::get64(bytes + 16)));
                size_t at = 32;
                for (uint32_t n = 0; n < server::ws::get32(bytes + 8); ++n) {
                    auto count = server::ws::get32(bytes + at + 4);
                    auto size = server::ws::get32(bytes + at + 8);
                    if (bytes[at + 12] ==
                        uint8_t(data::TimestampEncoding::kAbsoluteNs))
                        for (uint32_t j = 0; j < count; ++j)
                            put64(bytes + at + 16 + j * 8,
                                  aggregator.to_epoch(server::ws::get64(
                                      bytes + at + 16 + j * 8)));
                    at += size;
                }
                ++consumed_batches;
                hub.publish(std::make_shared<const data::BatchPool::Batch>(
                    std::move(b)));
            }
            // L1 只发布有界 typed raw 快照；JSON 按查询构建，避免每批
            // 重建所有历史点的大量 map/string 分配拖延清理。
            const auto retired = std::atomic_load(&retired_streams);
            for (const auto& entry : affected) {
                if (retired->count(entry->instance))
                    continue;
                auto record = std::make_shared<MetricRecord>();
                record->entry = entry;
                record->points = aggregator.raw(entry->instance, entry->id);
                (*metrics)[entry->id] = std::move(record);
            }
            std::atomic_store(
                &metric_snapshot,
                std::shared_ptr<const MetricMap>(std::move(metrics)));
            if (item.erase)
                --pending_cleanups;
        }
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
            ready.set_value("");
            for (const auto& b :
                 config.value.value("instances", Json::array())) {
                auto e = entry(b.value("plugin", ""));
                auto cfg = e ? server::config_defaults(
                                   server::parse_json(e->config_schema_json))
                             : Json::object();
                if (b.contains("config") && cfg.is_object() &&
                    b["config"].is_object())
                    cfg.update(b["config"]);
                auto r = commands.submit(
                    {"",
                     "instance_create",
                     b.value("id", b.value("plugin", "instance")),
                     {{"plugin_id", b.value("plugin", "")},
                      {"config", cfg},
                      {"desired_state", b.value("desired_state", "running")},
                      {"priority", b.value("priority", Json("normal"))}},
                     0,
                     1},
                    "", "");
                (void)r;
            }
            const auto initial_snapshot = std::atomic_load(&snapshot);
            for (const auto& f : initial_snapshot->at("features"))
                if (override_for(f["id"]).value("enabled", false)) {
                    auto r = commands.submit({"",
                                              "feature_enable",
                                              f["id"],
                                              {{"config", f["default_config"]}},
                                              0,
                                              1},
                                             "", "");
                    (void)r;
                }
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
                        hub.control(server::ws::event(
                            IL_SEV_WARN, stream, server::epoch_ns(),
                            "watchdog_stall",
                            std::to_string(slot.stalls.load())));
                    if (action & 3)
                        for (const auto& [id, i] : instances)
                            if (i->stream == stream) {
                                auto reply = commands.submit(
                                    {"", "instance_delete", id}, "", "");
                                (void)reply;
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
                    Status s = Status::Ok();
                    try {
                        s = execute(*c);
                    } catch (const std::exception& e) {
                        IL_LOG_ERROR("operation {} exception {}", c->id,
                                     e.what());
                        s = Status::Error(StatusCode::kInternal,
                                          "operation exception");
                    }
                    publish();
                    commands.finish(*c, error(s));
                    hub.control(
                        server::ws::event(s.ok() ? IL_SEV_INFO : IL_SEV_ERROR,
                                          0, server::epoch_ns(), "operation",
                                          commands.get(c->id).dump()));
                    publish();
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
Runtime::Runtime(HostConfig c) : impl_(std::make_unique<Impl>(std::move(c))) {}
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
    i.l1 = std::thread([&i] { i.l1_loop(); });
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
    i.l1_stopping = true;
    i.l1_ready.notify_all();
    if (i.l1.joinable())
        i.l1.join();
}
bool Runtime::shutting_down() const {
    return impl_->shutdown;
}
Json Runtime::snapshot() const {
    auto out = *std::atomic_load(&impl_->snapshot);
    out["health"]["stalled_count"] = impl_->watchdog.stalled_count();
    out["health"]["consumed_batches"] = impl_->consumed_batches.load();
    out["health"]["pending_cleanups"] = impl_->pending_cleanups.load();
    out["health"]["dropped_retired_batches"] =
        impl_->dropped_retired_batches.load() +
        impl_->hub.dropped_retired_batches.load();
    return out;
}
Json Runtime::metrics(const std::map<std::string, std::string>& q) const {
    const auto snap = snapshot();
    std::map<uint32_t, std::string> names;
    for (const auto& i : snap.value("instances", Json::array()))
        names[i["stream_id"]] = i["id"];
    uint64_t from = q.count("from") ? std::stoull(q.at("from")) : 0,
             to = q.count("to") ? std::stoull(q.at("to")) : UINT64_MAX;
    if (from > to)
        throw std::invalid_argument("from exceeds to");
    size_t max = q.count("max_points")
                     ? std::min<uint64_t>(2000, std::stoull(q.at("max_points")))
                     : 2000;
    if (!max)
        throw std::invalid_argument("max_points must be positive");
    const uint64_t step = q.count("step") ? std::stoull(q.at("step")) : 0;
    if (q.count("step") && !step)
        throw std::invalid_argument("step must be positive nanoseconds");
    Json out = Json::array();
    const auto retained = std::atomic_load(&impl_->metric_snapshot);
    const auto retired = std::atomic_load(&impl_->retired_streams);
    for (const auto& [series_id, record] : *retained) {
        const auto& entry = *record->entry;
        const auto id = entry.instance;
        if (retired->count(id) || !names.count(id))
            continue;
        if (q.count("instance") && q.at("instance") != names.at(id) &&
            q.at("instance") != std::to_string(id))
            continue;
        if (q.count("metric") && q.at("metric") != entry.metric)
            continue;
        Json labels = Json::object();
        for (const auto& [key, value] : entry.labels)
            labels[key] = value;
        Json s = {
            {"series_id", series_id},
            {"stream_id", id},
            {"instance", names.at(id)},
            {"metric", entry.metric},
            {"labels", labels},
            {"unit", entry.unit},
            {"type", entry.value_type == IL_TYPE_GAUGE     ? "gauge"
                     : entry.value_type == IL_TYPE_COUNTER ? "counter"
                                                           : "histogram"}};
        Json points = Json::array();
        for (const auto& point : record->points) {
            if (point.ts_ns < from || point.ts_ns > to || point.words.empty())
                continue;
            const auto value = entry.value_type == IL_TYPE_GAUGE
                                   ? data::Codec::gauge_value(point.words[0])
                                   : double(point.words[0]);
            points.push_back({{"t", point.ts_ns},
                              {"min", value},
                              {"max", value},
                              {"avg", value},
                              {"last", value},
                              {"count", 1}});
        }
        if (!points.empty() && (points.size() > max || step)) {
            std::vector<data::NumericPoint> input;
            for (const auto& p : points)
                input.push_back({p["t"], p["last"]});
            auto first = input.front().ts_ns, last = input.back().ts_ns;
            auto sampled = data::Downsampler::sample(
                input, first, last,
                std::max(step, std::max(uint64_t(1), (last - first) / max + 1)),
                max);
            points = Json::array();
            for (const auto& p : sampled)
                points.push_back({{"t", p.ts_ns},
                                  {"min", p.numeric.min},
                                  {"max", p.numeric.max},
                                  {"avg", p.numeric.avg()},
                                  {"last", p.numeric.last},
                                  {"count", p.numeric.count}});
        }
        s["points"] = points;
        if (q.count("_catalog")) {
            s["first_ts"] =
                points.empty() ? Json(nullptr) : points.front()["t"];
            s["last_ts"] = points.empty() ? Json(nullptr) : points.back()["t"];
            s["points"] = points.size();
        }
        out.push_back(std::move(s));
    }
    return {{"series", out}};
}
data::SeriesRegistry::Dictionary Runtime::dictionary() const {
    return impl_->hub.dictionary();
}
server::Commands& Runtime::commands() {
    return impl_->commands;
}
server::ws::Hub& Runtime::hub() {
    return impl_->hub;
}
}  // namespace illuminator::cli
