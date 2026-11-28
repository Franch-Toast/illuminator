#include "src/server/commands.h"
#include <algorithm>
namespace illuminator::server {
namespace {
Reply accepted(const Json& operation, bool replay) {
    return {replay ? 200u : 202u,
            operation,
            {{"Location",
              "/api/v1/operations/" + operation.at("id").get<std::string>()},
             {"Idempotent-Replayed", replay ? "true" : "false"}}};
}
}  // namespace
Commands::Commands(size_t max, uint64_t ttl) : max_pending_(max), ttl_(ttl) {}
void Commands::expire_locked() const {
    const auto now = steady_ns();
    for (auto& [id, record] : records_) {
        auto& op = record.value;
        if (now < record.deadline ||
            (op["state"] != "pending" && op["state"] != "running"))
            continue;
        const bool executing = op["state"] == "running";
        op["state"] = "failed";
        op["error"] = {
            {"code", "timeout"},
            {"message",
             "operation deadline exceeded; inspect actual snapshot"}};
        op["finished_at"] = timestamp();
        op["execution_pending"] = executing;
        // 超时可观测不代表 native 调用已返回；保留 target，防止重试误入。
        if (!executing)
            targets_.erase(op["target"].get<std::string>());
    }
    pending_.erase(std::remove_if(pending_.begin(), pending_.end(),
                                  [&](const Command& c) {
                                      return records_.at(c.id).value["state"] !=
                                             "pending";
                                  }),
                   pending_.end());
}
void Commands::prune() {
    const auto now = steady_ns();
    for (auto it = keys_.begin(); it != keys_.end();) {
        if (records_.at(it->second).expires <= now)
            it = keys_.erase(it);
        else
            ++it;
    }
    // Never evict active operations or results referenced by an unexpired key.
    while (records_.size() >= 200) {
        auto it = std::find_if(
            order_.begin(), order_.end(), [&](const std::string& id) {
                const auto& r = records_.at(id);
                return r.value["state"] != "pending" &&
                       r.value["state"] != "running" &&
                       !r.value.value("execution_pending", false) &&
                       (r.key.empty() || !keys_.count(r.key) ||
                        keys_.at(r.key) != id);
            });
        if (it == order_.end())
            break;
        records_.erase(*it);
        order_.erase(it);
    }
}
std::optional<Reply> Commands::replay_locked(const std::string& key,
                                             const std::string& fp) {
    if (key.empty())
        return {};
    auto it = keys_.find(key);
    if (it == keys_.end())
        return {};
    auto& r = records_.at(it->second);
    if (r.expires <= steady_ns()) {
        keys_.erase(it);
        return {};
    }
    if (r.fingerprint != fp)
        return problem(409, "idempotency_key_reuse",
                       "key belongs to a different request");
    return accepted(r.value, true);
}
std::optional<Reply> Commands::replay(const std::string& key,
                                      const std::string& fp) {
    std::lock_guard<std::mutex> lock(mutex_);
    expire_locked();
    return replay_locked(key, fp);
}
Reply Commands::submit(Command c, const std::string& key,
                       const std::string& fp) {
    std::lock_guard<std::mutex> lock(mutex_);
    expire_locked();
    if (auto r = replay_locked(key, fp))
        return *r;
    if (targets_.count(c.target))
        return problem(
            409, "operation_in_flight", "target has an active operation",
            {{"operation", records_.at(targets_.at(c.target)).value}});
    prune();
    if (pending_.size() >= max_pending_ || records_.size() >= 200)
        return problem(429, "too_many_requests",
                       "operation capacity exhausted");
    c.id = "op-" + std::to_string(next_++);
    const uint64_t timeout =
        c.kind.rfind("plugin_", 0) == 0 ? 30000000000ULL : 10000000000ULL;
    const auto default_deadline = steady_ns() + timeout;
    c.deadline_ns = c.deadline_ns ? std::min(c.deadline_ns, default_deadline)
                                  : default_deadline;
    Json op = {{"id", c.id},
               {"kind", c.kind},
               {"target", c.target},
               {"state", "pending"},
               {"from_rev", c.from_rev},
               {"to_rev", c.to_rev},
               {"created_at", timestamp()},
               {"idempotency_key", key}};
    records_[c.id] = {op, fp, key, steady_ns() + ttl_, c.deadline_ns};
    order_.push_back(c.id);
    if (!key.empty())
        keys_[key] = c.id;
    targets_[c.target] = c.id;
    pending_.push_back(std::move(c));
    return accepted(op, false);
}
std::optional<Command> Commands::take() {
    std::lock_guard<std::mutex> lock(mutex_);
    expire_locked();
    if (pending_.empty())
        return {};
    auto c = std::move(pending_.front());
    pending_.pop_front();
    auto& op = records_.at(c.id).value;
    op["state"] = "running";
    op["started_at"] = timestamp();
    return c;
}
void Commands::finish(const Command& c, const Json& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    expire_locked();
    auto& op = records_.at(c.id).value;
    if (op["state"] == "failed" && op.value("execution_pending", false)) {
        op["execution_pending"] = false;
        op["completed_at"] = timestamp();
        if (!error.is_null())
            op["completion_error"] = error;
        targets_.erase(c.target);
        return;
    }
    Json actual = error;
    if (actual.is_null() && steady_ns() > c.deadline_ns)
        actual = {{"code", "timeout"},
                  {"message",
                   "operation exceeded deadline; inspect actual snapshot"}};
    op["state"] = actual.is_null() ? "succeeded" : "failed";
    op["finished_at"] = timestamp();
    if (!actual.is_null())
        op["error"] = actual;
    targets_.erase(c.target);
}
Json Commands::get(const std::string& id) const {
    std::lock_guard<std::mutex> l(mutex_);
    expire_locked();
    auto it = records_.find(id);
    return it == records_.end() ? Json(nullptr) : it->second.value;
}
Json Commands::active(const std::string& target) const {
    std::lock_guard<std::mutex> l(mutex_);
    expire_locked();
    auto it = targets_.find(target);
    return it == targets_.end() ? Json(nullptr) : records_.at(it->second).value;
}
Json Commands::operations(const std::string& state, size_t limit) const {
    std::lock_guard<std::mutex> l(mutex_);
    expire_locked();
    Json out = Json::array();
    for (auto it = order_.rbegin();
         it != order_.rend() && out.size() < std::min(limit, size_t(200));
         ++it) {
        auto op = records_.at(*it).value;
        if (state.empty() || op["state"] == state)
            out.push_back(std::move(op));
    }
    return out;
}
void Commands::cancel_pending() {
    std::lock_guard<std::mutex> l(mutex_);
    for (const auto& c : pending_) {
        auto& op = records_.at(c.id).value;
        op["state"] = "cancelled";
        op["finished_at"] = timestamp();
        targets_.erase(c.target);
    }
    pending_.clear();
}
}  // namespace illuminator::server
