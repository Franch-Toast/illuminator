#pragma once

#include "src/control/json_util.h"
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <vector>

namespace illuminator::control {

enum class CommandKind {
    kLoadPlugin,
    kUnloadPlugin,
    kCreateInstance,
    kUpdateInstance,
    kDeleteInstance,
    kEnableFeature,
    kDisableFeature,
    kUpdateFeature,
    kShutdown,
};
enum class Resource { kHost, kPlugin, kInstance, kFeature };
enum class RunState { kRunning, kPaused };
enum class OperationState {
    kPending,
    kRunning,
    kSucceeded,
    kFailed,
    kCancelled
};
enum class SubmissionState { kAccepted, kReplayed, kKeyConflict, kBusy, kFull };

struct Target {
    Resource resource;
    std::string id;
    bool operator<(const Target& other) const;
};

struct Command {
    CommandKind kind;
    std::string target;
    std::string id;
    std::string plugin_id, version, path;
    std::optional<Json> config;
    std::optional<RunState> run_state;
    // Feature enable 预留实例 ID。实例命令通过所属功能 ID 共享串行约束。
    std::string instance_id, owner_feature;
    std::optional<uint32_t> stream_id;
    std::optional<uint64_t> expected_revision;
    uint64_t from_rev = 0, to_rev = 0, deadline_ns = 0;
    uint8_t priority = 2;
    bool purge = false, force = false;

    Command(CommandKind kind, std::string target);
    Target resource() const;
    std::vector<Target> reservations() const;
};

struct OperationError {
    std::string code, message;
};

struct Operation {
    std::string id, target;
    CommandKind kind;
    OperationState state = OperationState::kPending;
    uint64_t from_rev = 0, to_rev = 0;
    std::string idempotency_key, created_at, started_at, finished_at,
        completed_at;
    std::optional<OperationError> error, completion_error;
    std::optional<bool> execution_pending;
};

struct Submission {
    SubmissionState state;
    std::optional<Operation> operation;
};

const char* state_name(OperationState state);
const char* kind_name(CommandKind kind);

class Commands {
   public:
    explicit Commands(size_t max_pending = 64,
                      uint64_t ttl_ns = 60000000000ULL);
    std::optional<Submission> replay(const std::string& key,
                                     const std::string& fingerprint);
    Submission submit(Command command, const std::string& key = {},
                      const std::string& fingerprint = {});
    std::optional<Command> take();
    void set_revisions(const std::string& id, uint64_t from, uint64_t to);
    void finish(const Command&, std::optional<OperationError> error = {});
    std::vector<Operation> operations(const std::string& state = "",
                                      size_t limit = 200) const;
    std::optional<Operation> get(const std::string& id) const;
    std::optional<Operation> active(const Target& target) const;
    void cancel_pending();

   private:
    struct Record {
        Operation value;
        std::string fingerprint;
        uint64_t expires, deadline;
        std::vector<Target> reservations;
    };
    std::optional<Submission> replay_locked(const std::string&,
                                            const std::string&);
    void release(const Record&) const;
    void prune();
    void expire_locked() const;

    size_t max_pending_;
    uint64_t ttl_, next_ = 1;
    mutable std::mutex mutex_;
    mutable std::deque<Command> pending_;
    std::deque<std::string> order_;
    mutable std::map<std::string, Record> records_;
    std::map<std::string, std::string> keys_;
    mutable std::map<Target, std::string> targets_;
};

}  // namespace illuminator::control
