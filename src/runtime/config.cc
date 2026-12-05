#include "src/runtime/config.h"
#include <yaml-cpp/yaml.h>
#include <set>
namespace illuminator::runtime {
namespace {
using control::Json;
Json convert(const YAML::Node& n) {
    if (!n || n.IsNull())
        return nullptr;
    if (n.IsMap()) {
        Json out = Json::object();
        for (const auto& it : n)
            out[it.first.as<std::string>()] = convert(it.second);
        return out;
    }
    if (n.IsSequence()) {
        Json out = Json::array();
        for (const auto& item : n)
            out.push_back(convert(item));
        return out;
    }
    const auto text = n.Scalar();
    if (n.Tag() == "!")
        return text;
    if (text == "true")
        return true;
    if (text == "false")
        return false;
    auto numeric = Json::parse(text, nullptr, false);
    if (!numeric.is_discarded() && numeric.is_number())
        return numeric;
    return text;
}
size_t integer(const Json& root, const std::string& group,
               const std::string& key, size_t fallback, size_t max) {
    const auto parent = root.value(group, Json::object());
    auto v = parent.value(key, Json(fallback));
    if (!v.is_number_integer() || v.get<int64_t>() < 1 ||
        v.get<uint64_t>() > max)
        throw std::invalid_argument(group + "." + key +
                                    ": invalid positive integer");
    return v.get<size_t>();
}
}  // namespace
HostConfig parse_config(const std::string& path) {
    HostConfig c;
    try {
        c.value = convert(YAML::LoadFile(path));
    } catch (const YAML::Exception& e) {
        throw std::invalid_argument(e.what());
    }
    if (!c.value.is_object())
        throw std::invalid_argument("config: expected mapping");
    try {
        c.listen = c.value.value("listen", c.listen);
        c.web_root = c.value.value("web_root", "");
        if (c.value.contains("plugin_dirs"))
            c.plugin_dirs =
                c.value.at("plugin_dirs").get<std::vector<std::string>>();
        c.plugin_glob = c.value.value("plugin_glob", c.plugin_glob);
        c.compute_threads =
            integer(c.value, "runtime", "compute_threads", 2, 256);
        c.blocking_threads =
            integer(c.value, "runtime", "blocking_threads", 2, 256);
        c.server_threads = integer(c.value, "runtime", "server_threads", 2, 64);
        c.ws_queue_bytes =
            integer(c.value, "server", "ws_queue_bytes", 4194304, 268435456);
        c.ws_queue_frames =
            integer(c.value, "server", "ws_queue_frames", 2000, 100000);
        c.max_pending_ops =
            integer(c.value, "server", "max_pending_ops", 64, 200);
        c.idempotency_ttl_s =
            integer(c.value, "server", "idempotency_ttl_s", 60, 86400);
        c.retention_points =
            integer(c.value, "data", "retention_points", 600, 100000);
        c.max_series_per_instance =
            integer(c.value, "data", "max_series_per_instance", 20000, 1000000);
        c.max_series_total =
            integer(c.value, "data", "max_series_total", 200000, 1000000);
        c.step_budget_us =
            integer(c.value, "scheduler", "step_budget_us", 300, 1000000);
        c.step_budget_bytes =
            integer(c.value, "scheduler", "step_budget_bytes", 65536, 4194304);
        c.step_timeout_ms =
            integer(c.value, "scheduler", "step_timeout_ms", 3000, 60000);
        c.stall_limit = integer(c.value, "scheduler", "stall_limit", 3, 100);
        c.quarantine_after =
            integer(c.value, "scheduler", "quarantine_after", 6, 200);
        c.max_records =
            integer(c.value, "backpressure", "max_records", 20000, 10000000);
        c.max_bytes =
            integer(c.value, "backpressure", "max_bytes", 4194304, 1073741824);
        c.max_global_bytes = integer(c.value, "backpressure",
                                     "max_global_bytes", 67108864, 2147483647);
        c.max_quarantined =
            integer(c.value, "plugins", "max_quarantined", 32, 1024);
        c.unload_grace_ms =
            integer(c.value, "plugins", "unload_grace_ms", 5000, 600000);
        const auto plugins = c.value.value("plugins", Json::object());
        c.unload_policy = plugins.value("unload_policy", "auto");
        if (c.unload_policy != "auto" && c.unload_policy != "strict" &&
            c.unload_policy != "quarantine")
            throw std::invalid_argument(
                "plugins.unload_policy: invalid policy");
        c.misfire_policy = c.value.value("scheduler", Json::object())
                               .value("misfire_policy", "fire_once");
        if (c.misfire_policy != "fire_once" && c.misfire_policy != "skip" &&
            c.misfire_policy != "backfill")
            throw std::invalid_argument(
                "scheduler.misfire_policy: invalid policy");
        c.log_level =
            c.value.value("logging", Json::object()).value("level", "info");
        c.log_file = c.value.value("logging", Json::object()).value("file", "");
        if (std::set<std::string>{"trace", "debug", "info", "warn", "error",
                                  "critical", "off"}
                .count(c.log_level) == 0)
            throw std::invalid_argument("logging.level: invalid level");
        c.rollup_windows = c.value.value("data", Json::object())
                               .value("rollup_windows", Json(c.rollup_windows))
                               .get<std::vector<uint32_t>>();
        if (c.rollup_windows.size() > 16 || c.rollup_windows.empty())
            throw std::invalid_argument(
                "data.rollup_windows: expected 1..16 windows");
        for (auto window : c.rollup_windows)
            if (!window || window > 86400)
                throw std::invalid_argument(
                    "data.rollup_windows: invalid seconds");
        if (c.quarantine_after <= c.stall_limit)
            throw std::invalid_argument(
                "scheduler.quarantine_after: must exceed stall_limit");
        auto colon = c.listen.rfind(':');
        if (colon == std::string::npos || colon == 0)
            throw std::invalid_argument("listen: expected address:port");
        auto port = std::stoul(c.listen.substr(colon + 1));
        if (!port || port > 65535)
            throw std::invalid_argument("listen: port out of range");
        if (c.plugin_dirs.size() > 64 || c.plugin_glob.empty())
            throw std::invalid_argument(
                "plugin_dirs/plugin_glob: invalid scan settings");
        if (c.value.contains("instances") && !c.value["instances"].is_array())
            throw std::invalid_argument("instances: expected array");
        if (c.value.contains("features") && !c.value["features"].is_object())
            throw std::invalid_argument(
                "features: expected mapping keyed by plugin id");
    } catch (const nlohmann::json::exception& e) {
        throw std::invalid_argument(std::string("config: ") + e.what());
    }
    return c;
}
}  // namespace illuminator::runtime
