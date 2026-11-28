#include "src/server/router.h"
#include "src/plugin/schema.h"
#include <algorithm>
#include <cctype>
namespace illuminator::server {
namespace {
std::string decode(std::string s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            auto n = [](char c) {
                return c >= '0' && c <= '9'   ? c - '0'
                       : c >= 'a' && c <= 'f' ? c - 'a' + 10
                       : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                              : -1;
            };
            int a = n(s[i + 1]), b = n(s[i + 2]);
            if (a < 0 || b < 0)
                throw std::invalid_argument("invalid URL encoding");
            out += char(a * 16 + b);
            i += 2;
        } else
            out += s[i] == '+' ? ' ' : s[i];
    }
    return out;
}
Json find(const Json& items, const std::string& id) {
    for (const auto& item : items)
        if (item.value("id", "") == id)
            return item;
    return nullptr;
}
Json plugin_version(const Json& items, const std::string& id,
                    const std::string& version) {
    Json best = nullptr;
    for (const auto& item : items)
        if (item.value("id", "") == id &&
            (version.empty() || item.value("version", "") == version))
            if (best.is_null() ||
                best.value("version", "") < item.value("version", ""))
                best = item;
    return best;
}
Reply validate(const Json& schema, const Json& config) {
    std::vector<plugin::Error> errors;
    if (plugin::validate_config(schema, config, &errors))
        return {};
    Json out = Json::array();
    for (const auto& e : errors)
        out.push_back({{"path", e.path}, {"message", e.message}});
    return problem(422, "schema_validation_failed",
                   "invalid plugin configuration", {{"errors", out}});
}
std::optional<Reply> revision(const Request& r, const Json& b, const Json& item,
                              const std::map<std::string, std::string>& q) {
    const auto match = r.header("if-match");
    if (match == "*") {
        if (q.count("force") && q.at("force") == "1")
            return {};
        return problem(400, "invalid_argument", "If-Match * requires force=1");
    }
    if (match.empty() || !b.contains("revision"))
        return problem(409, "revision_conflict",
                       "revision and If-Match are required");
    if (!b["revision"].is_number_unsigned() &&
        !b["revision"].is_number_integer())
        return problem(400, "invalid_argument", "revision must be an integer");
    const auto supplied = b["revision"].get<int64_t>();
    if (supplied < 0 || match != "\"rev-" + std::to_string(supplied) + "\"")
        return problem(400, "invalid_argument",
                       "body revision and If-Match differ");
    const auto current =
        item.value("applied_revision", item.value("revision", uint64_t(0)));
    if (uint64_t(supplied) != current)
        return problem(412, "precondition_failed", "configuration changed",
                       {{"current_revision", current},
                        {"current", item},
                        {"diff",
                         {{"current", item.value("config", Json::object())},
                          {"submitted", b.value("config", Json::object())}}}});
    return {};
}
}  // namespace
std::map<std::string, std::string> query_params(const std::string& target) {
    std::map<std::string, std::string> q;
    auto i = target.find('?');
    if (i == std::string::npos)
        return q;
    std::string s = target.substr(i + 1);
    size_t at = 0;
    while (at < s.size()) {
        auto end = s.find('&', at);
        auto pair = s.substr(at, end - at);
        auto eq = pair.find('=');
        q[decode(pair.substr(0, eq))] =
            eq == std::string::npos ? "" : decode(pair.substr(eq + 1));
        if (end == std::string::npos)
            break;
        at = end + 1;
    }
    return q;
}
Reply Router::handle(const Request& r) {
    try {
        const auto path = r.target.substr(0, r.target.find('?'));
        if (path.rfind("/api/v1/", 0) != 0)
            return problem(404, "not_found", "unknown API path");
        const auto resource = path.substr(8);
        const auto q = query_params(r.target);
        Json b = Json::object();
        if (!r.body.empty()) {
            b = Json::parse(r.body, nullptr, false);
            if (b.is_discarded() || !b.is_object())
                return problem(400, "invalid_argument",
                               "request must be a JSON object");
        }
        const auto fp = r.method + " " + r.target + " " + b.dump() + " " +
                        r.header("if-match");
        const auto key = r.header("idempotency-key");
        const bool mutating =
            r.method == "POST" || r.method == "PATCH" || r.method == "DELETE";
        if (mutating)
            if (auto replay = commands_.replay(key, fp))
                return *replay;
        const auto snap = view_.snapshot();
        if (resource == "health" && r.method == "GET")
            return {200, snap.value("health", Json::object()), {}};
        if (snap.value("shutting_down", false))
            return problem(503, "unavailable", "server is shutting down");
        if (resource == "config" && r.method == "GET")
            return {200, snap.value("config", Json::object()), {}};
        if (resource == "operations" && r.method == "GET") {
            size_t limit = q.count("limit") ? std::stoull(q.at("limit")) : 200;
            return {200,
                    {{"operations",
                      commands_.operations(
                          q.count("state") ? q.at("state") : "", limit)}},
                    {}};
        }
        if (resource.rfind("operations/", 0) == 0 && r.method == "GET") {
            auto op = commands_.get(decode(resource.substr(11)));
            return op.is_null() ? problem(404, "operation_not_found",
                                          "unknown operation")
                                : Reply{200, op, {}};
        }
        if ((resource == "metrics" || resource == "catalog/series") &&
            r.method == "GET") {
            auto query = q;
            if (resource == "catalog/series")
                query["_catalog"] = "1";
            return {200, view_.metrics(query), {}};
        }
        auto submit = [&](Command c) {
            return commands_.submit(std::move(c), key, fp);
        };
        if (resource == "shutdown" && r.method == "POST")
            return submit({"", "shutdown", "global", b});
        auto plugins = snap.value("plugins", Json::array());
        auto instances = snap.value("instances", Json::array());
        if (resource == "plugins" && r.method == "GET") {
            if (q.count("state")) {
                Json out = Json::array();
                for (const auto& p : plugins)
                    if (p["state"] == q.at("state"))
                        out.push_back(p);
                plugins = out;
            }
            return {200, {{"plugins", plugins}}, {}};
        }
        if (resource.rfind("plugins/", 0) == 0) {
            auto name = decode(resource.substr(8));
            auto colon = name.find(':');
            auto id = name.substr(0, colon);
            auto p = plugin_version(
                plugins, id,
                b.value("version", q.count("version") ? q.at("version") : ""));
            if (p.is_null() &&
                !(r.method == "POST" && colon != std::string::npos &&
                  b.contains("path")))
                return problem(404, "plugin_not_found", "unknown plugin");
            if (r.method == "GET" && colon == std::string::npos)
                return {200, p, {}};
            if (r.method == "POST" && colon != std::string::npos) {
                auto action = name.substr(colon + 1);
                if (action == "unload")
                    for (const auto& i : instances)
                        if (i["plugin_id"] == id && !b.value("force", false))
                            return problem(409, "plugin_has_instances",
                                           "plugin is in use");
                if (action == "load" && !p.is_null() &&
                    p["state"] == "incompatible")
                    return problem(422, "incompatible",
                                   "plugin is incompatible");
                if (action == "load" || action == "unload") {
                    b["plugin_id"] = id;
                    if (!b.contains("path") && !p.is_null())
                        b["path"] = p["path"];
                    return submit({"", "plugin_" + action, "plugin:" + id, b});
                }
            }
        }
        auto features = snap.value("features", Json::array());
        for (auto& f : features) {
            f["active_operation"] =
                commands_.active(f["id"].get<std::string>());
            if (!f["active_operation"].is_null()) {
                const auto kind = f["active_operation"].value("kind", "");
                if (kind == "feature_enable") {
                    f["state"] = "enabling";
                    f["desired_enabled"] = true;
                }
                if (kind == "feature_disable") {
                    f["state"] = "disabling";
                    f["desired_enabled"] = false;
                }
            }
        }
        if (resource == "features" && r.method == "GET")
            return {200,
                    {{"catalog_revision", snap.value("catalog_revision", 0)},
                     {"features", features}},
                    {}};
        if (resource.rfind("features/", 0) == 0) {
            auto name = decode(resource.substr(9));
            auto colon = name.find(':');
            auto id = name.substr(0, colon);
            auto f = find(features, id);
            if (f.is_null())
                return problem(404, "feature_not_found", "unknown feature");
            if (r.method == "GET" && colon == std::string::npos)
                return {200, f, {}};
            if (auto active = commands_.active(id);
                !active.is_null() && mutating)
                return problem(409, "operation_in_flight",
                               "feature has an active operation",
                               {{"operation", active}});
            if (r.method == "POST" && colon != std::string::npos) {
                const auto action = name.substr(colon + 1);
                if (action == "enable") {
                    if (!f["availability"].value("can_enable", false)) {
                        auto reason = f["availability"].value("reason_code",
                                                              "unavailable");
                        return problem(
                            reason == "permission_required" ? 409 : 422, reason,
                            "feature unavailable");
                    }
                    auto cfg = f.value(
                        "config", f.value("default_config", Json::object()));
                    if (b.contains("config")) {
                        if (cfg.is_object() && b["config"].is_object())
                            cfg.update(b["config"]);
                        else
                            cfg = b["config"];
                    }
                    auto v =
                        validate(f.value("config_schema", Json::object()), cfg);
                    if (v.status != 200)
                        return v;
                    if (f["state"] == "enabled" && cfg == f["config"])
                        return {200, f, {}};
                    if (f["state"] == "enabled")
                        return problem(
                            409, "conflict",
                            "use PATCH to configure enabled feature");
                    b["config"] = cfg;
                    auto result = submit({"", "feature_enable", id, b,
                                          f.value("revision", 0ULL),
                                          f.value("revision", 0ULL) + 1});
                    if (result.status == 202)
                        result.headers["X-Instance-Id"] = id;
                    return result;
                }
                if (action == "disable") {
                    if (f["state"] == "disabled" &&
                        !(q.count("purge") && q.at("purge") == "1"))
                        return {200, f, {}};
                    b["purge"] = q.count("purge") && q.at("purge") == "1";
                    return submit({"", "feature_disable", id, b});
                }
            }
            if (r.method == "PATCH" && colon == std::string::npos) {
                if (auto error = revision(r, b, f, q))
                    return *error;
                if (!b.contains("config"))
                    return problem(400, "invalid_argument",
                                   "config is required");
                auto v = validate(f.value("config_schema", Json::object()),
                                  b["config"]);
                if (v.status != 200)
                    return v;
                return submit({"", "feature_update", id, b,
                               f.value("revision", 0ULL),
                               f.value("revision", 0ULL) + 1});
            }
        }
        if (resource == "instances") {
            if (r.method == "GET") {
                if (q.count("plugin")) {
                    Json out = Json::array();
                    for (const auto& i : instances)
                        if (i["plugin_id"] == q.at("plugin"))
                            out.push_back(i);
                    instances = out;
                }
                return {200, {{"instances", instances}}, {}};
            }
            if (r.method == "POST") {
                auto id = b.value(
                    "instance_id",
                    b.value("id",
                            "instance-" +
                                std::to_string(next_instance_.fetch_add(1))));
                if (id.empty() || id.size() > 128 ||
                    id.find_first_of("/:?\\") != std::string::npos)
                    return problem(400, "invalid_argument",
                                   "invalid instance id");
                auto p = plugin_version(plugins, b.value("plugin_id", ""),
                                        b.value("version", ""));
                if (p.is_null())
                    return problem(404, "plugin_not_found", "unknown plugin");
                if (!find(instances, id).is_null())
                    return problem(409, "instance_exists", "instance exists");
                if (p.value("needs_root_unmet", false))
                    return problem(409, "permission_required",
                                   "plugin requires root");
                auto cfg =
                    config_defaults(p.value("config_schema", Json::object()));
                if (b.contains("config")) {
                    if (cfg.is_object() && b["config"].is_object())
                        cfg.update(b["config"]);
                    else
                        cfg = b["config"];
                }
                auto v =
                    validate(p.value("config_schema", Json::object()), cfg);
                if (v.status != 200)
                    return v;
                b["config"] = cfg;
                b["version"] = p["version"];
                if (b.contains("priority")) {
                    if (b["priority"].is_number_integer()) {
                        const auto band = b["priority"].get<int>();
                        if (band < 0 || band > 3)
                            return problem(400, "invalid_argument",
                                           "priority must be 0..3");
                    } else if (b["priority"] != "control" &&
                               b["priority"] != "realtime" &&
                               b["priority"] != "normal" &&
                               b["priority"] != "background")
                        return problem(400, "invalid_argument",
                                       "invalid priority band");
                }
                b["instance_id"] = id;
                if (b.value("desired_state", "running") != "running" &&
                    b["desired_state"] != "paused")
                    return problem(400, "invalid_argument",
                                   "invalid desired_state");
                auto result = submit({"", "instance_create", id, b, 0, 1});
                if (result.status == 202)
                    result.headers["X-Instance-Id"] = id;
                return result;
            }
        }
        if (resource.rfind("instances/", 0) == 0) {
            auto id = decode(resource.substr(10));
            auto i = find(instances, id);
            if (i.is_null())
                return problem(404, "instance_not_found", "unknown instance");
            if (r.method == "GET")
                return {200, i, {}};
            if (r.method == "DELETE")
                return submit({"", "instance_delete", id, b});
            if (r.method == "PATCH") {
                if (auto error = revision(r, b, i, q))
                    return *error;
                if (b.contains("config")) {
                    auto v = validate(i.value("config_schema", Json::object()),
                                      b["config"]);
                    if (v.status != 200)
                        return v;
                }
                if (b.contains("desired_state") &&
                    b["desired_state"] != "running" &&
                    b["desired_state"] != "paused")
                    return problem(400, "invalid_argument",
                                   "invalid desired_state");
                return submit({"", "instance_update", id, b,
                               i.value("applied_revision", 0ULL),
                               i.value("applied_revision", 0ULL) + 1});
            }
        }
        return problem(404, "not_found", "unknown route");
    } catch (const nlohmann::json::exception& e) {
        return problem(400, "invalid_argument", e.what());
    } catch (const std::invalid_argument& e) {
        return problem(400, "invalid_query", e.what());
    } catch (const std::out_of_range& e) {
        return problem(400, "invalid_query", e.what());
    }
}
}  // namespace illuminator::server
