#include "src/control/commands.h"
#include <algorithm>
#include <tuple>
#include <utility>

namespace illuminator::control {
namespace {
constexpr size_t kRecordLimit = 200;

OperationError timeout_error() {
    return {"timeout", "operation deadline exceeded; inspect actual snapshot"};
}
}  // namespace

bool Target::operator<(const Target& other) const {
    return std::tie(resource, id) < std::tie(other.resource, other.id);
}

Command::Command(CommandKind kind, std::string target)
    : kind(kind), target(std::move(target)) {}

Target Command::resource() const {
    switch (kind) {
        case CommandKind::kLoadPlugin:
        case CommandKind::kUnloadPlugin:
            return {Resource::kPlugin, target};
        case CommandKind::kCreateInstance:
        case CommandKind::kUpdateInstance:
        case CommandKind::kDeleteInstance:
            return {Resource::kInstance, target};
        case CommandKind::kEnableFeature:
        case CommandKind::kDisableFeature:
        case CommandKind::kUpdateFeature:
            return {Resource::kFeature, target};
        case CommandKind::kShutdown:
            return {Resource::kHost, target};
    }
    std::abort();
}

std::vector<Target> Command::reservations() const {
    std::vector<Target> result{resource()};
    if (!instance_id.empty())
        result.push_back({Resource::kInstance, instance_id});
    if (!owner_feature.empty())
        result.push_back({Resource::kFeature, owner_feature});
    return result;
}

const char* state_name(OperationState state) {
    switch (state) {
        case OperationState::kPending:
            return "pending";
        case OperationState::kRunning:
            return "running";
        case OperationState::kSucceeded:
            return "succeeded";
        case OperationState::kFailed:
            return "failed";
        case OperationState::kCancelled:
            return "cancelled";
    }
    std::abort();
}

const char* kind_name(CommandKind kind) {
    switch (kind) {
        case CommandKind::kLoadPlugin:
            return "plugin_load";
        case CommandKind::kUnloadPlugin:
            return "plugin_unload";
        case CommandKind::kCreateInstance:
            return "instance_create";
        case CommandKind::kUpdateInstance:
            return "instance_update";
        case CommandKind::kDeleteInstance:
            return "instance_delete";
        case CommandKind::kEnableFeature:
            return "feature_enable";
        case CommandKind::kDisableFeature:
            return "feature_disable";
        case CommandKind::kUpdateFeature:
            return "feature_update";
        case CommandKind::kShutdown:
            return "shutdown";
    }
    std::abort();
}

Commands::Commands(size_t max, uint64_t ttl) : max_pending_(max), ttl_(ttl) {}

void Commands::release(const Record& record) const {
    for (const auto& target : record.reservations)
        targets_.erase(target);
}

void Commands::expire_locked() const {
    const auto now = steady_ns();
    for (auto& [id, record] : records_) {
        auto& op = record.value;
        if (now < record.deadline || (op.state != OperationState::kPending &&
                                      op.state != OperationState::kRunning))
            continue;
        const bool executing = op.state == OperationState::kRunning;
        op.state = OperationState::kFailed;
        op.error = timeout_error();
        op.finished_at = timestamp();
        op.execution_pending = executing;
        // Native 调用仍未返回时，继续占用全部资源，避免重试与原调用并行。
        if (!executing)
            release(record);
    }
    pending_.erase(std::remove_if(pending_.begin(), pending_.end(),
                                  [&](const Command& c) {
                                      return records_.at(c.id).value.state !=
                                             OperationState::kPending;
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
    while (records_.size() >= kRecordLimit) {
        const auto it =
            std::find_if(order_.begin(), order_.end(), [&](const auto& id) {
                const auto& op = records_.at(id).value;
                const auto key = keys_.find(op.idempotency_key);
                return op.state != OperationState::kPending &&
                       op.state != OperationState::kRunning &&
                       !op.execution_pending.value_or(false) &&
                       (key == keys_.end() || key->second != id);
            });
        if (it == order_.end())
            break;
        records_.erase(*it);
        order_.erase(it);
    }
}

std::optional<Submission> Commands::replay_locked(
    const std::string& key, const std::string& fingerprint) {
    const auto it = keys_.find(key);
    if (it == keys_.end())
        return {};
    const auto& record = records_.at(it->second);
    if (record.expires <= steady_ns()) {
        keys_.erase(it);
        return {};
    }
    if (record.fingerprint != fingerprint)
        return Submission{SubmissionState::kKeyConflict, {}};
    return Submission{SubmissionState::kReplayed, record.value};
}

std::optional<Submission> Commands::replay(const std::string& key,
                                           const std::string& fingerprint) {
    std::lock_guard<std::mutex> lock(mutex_);
    expire_locked();
    return replay_locked(key, fingerprint);
}

Submission Commands::submit(Command c, const std::string& key,
                            const std::string& fingerprint) {
    std::lock_guard<std::mutex> lock(mutex_);
    expire_locked();
    if (auto replay = replay_locked(key, fingerprint))
        return *replay;
    auto reservations = c.reservations();
    for (const auto& target : reservations) {
        const auto found = targets_.find(target);
        if (found != targets_.end())
            return {SubmissionState::kBusy, records_.at(found->second).value};
    }
    prune();
    if (pending_.size() >= max_pending_ || records_.size() >= kRecordLimit)
        return {SubmissionState::kFull, {}};
    c.id = "op-" + std::to_string(next_++);
    const auto now = steady_ns();
    const uint64_t timeout = c.resource().resource == Resource::kPlugin
                                 ? 30000000000ULL
                                 : 10000000000ULL;
    const auto deadline = now + timeout;
    c.deadline_ns =
        c.deadline_ns ? std::min(c.deadline_ns, deadline) : deadline;
    Operation op;
    op.id = c.id;
    op.target = c.resource().resource == Resource::kPlugin
                    ? "plugin:" + c.target
                    : c.target;
    op.kind = c.kind;
    op.from_rev = c.from_rev;
    op.to_rev = c.to_rev;
    op.idempotency_key = key;
    op.created_at = timestamp();
    for (const auto& target : reservations)
        targets_[target] = c.id;
    records_.emplace(c.id, Record{op, fingerprint, now + ttl_, c.deadline_ns,
                                  std::move(reservations)});
    order_.push_back(c.id);
    if (!key.empty())
        keys_[key] = c.id;
    pending_.push_back(std::move(c));
    return {SubmissionState::kAccepted, std::move(op)};
}

std::optional<Command> Commands::take() {
    std::lock_guard<std::mutex> lock(mutex_);
    expire_locked();
    if (pending_.empty())
        return {};
    auto c = std::move(pending_.front());
    pending_.pop_front();
    auto& op = records_.at(c.id).value;
    op.state = OperationState::kRunning;
    op.started_at = timestamp();
    return c;
}

void Commands::set_revisions(const std::string& id, uint64_t from,
                             uint64_t to) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& operation = records_.at(id).value;
    operation.from_rev = from;
    operation.to_rev = to;
}

void Commands::finish(const Command& c, std::optional<OperationError> error) {
    std::lock_guard<std::mutex> lock(mutex_);
    expire_locked();
    auto& record = records_.at(c.id);
    auto& op = record.value;
    if (op.state == OperationState::kFailed &&
        op.execution_pending.value_or(false)) {
        op.execution_pending = false;
        op.completed_at = timestamp();
        op.completion_error = std::move(error);
    } else {
        op.state = error ? OperationState::kFailed : OperationState::kSucceeded;
        op.finished_at = timestamp();
        op.error = std::move(error);
    }
    release(record);
}

std::optional<Operation> Commands::get(const std::string& id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    expire_locked();
    const auto it = records_.find(id);
    return it == records_.end() ? std::nullopt
                                : std::optional<Operation>(it->second.value);
}

std::optional<Operation> Commands::active(const Target& target) const {
    std::lock_guard<std::mutex> lock(mutex_);
    expire_locked();
    const auto it = targets_.find(target);
    return it == targets_.end()
               ? std::nullopt
               : std::optional<Operation>(records_.at(it->second).value);
}

std::vector<Operation> Commands::operations(const std::string& state,
                                            size_t limit) const {
    std::lock_guard<std::mutex> lock(mutex_);
    expire_locked();
    std::vector<Operation> out;
    for (auto it = order_.rbegin(); it != order_.rend() && out.size() < limit;
         ++it) {
        const auto& op = records_.at(*it).value;
        if (state.empty() || state == state_name(op.state))
            out.push_back(op);
    }
    return out;
}

void Commands::cancel_pending() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& c : pending_) {
        auto& record = records_.at(c.id);
        record.value.state = OperationState::kCancelled;
        record.value.finished_at = timestamp();
        release(record);
    }
    pending_.clear();
}

}  // namespace illuminator::control
