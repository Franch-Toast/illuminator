#pragma once
#include "src/server/problem.h"
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
namespace illuminator::server {
struct Command {
    std::string id, kind, target;
    Json payload = Json::object();
    uint64_t from_rev = 0, to_rev = 0;
    uint64_t deadline_ns = 0;
};
class Commands {
   public:
    explicit Commands(size_t max_pending = 64,
                      uint64_t ttl_ns = 60000000000ULL);
    std::optional<Reply> replay(const std::string& key,
                                const std::string& fingerprint);
    Reply submit(Command command, const std::string& key,
                 const std::string& fingerprint);
    std::optional<Command> take();
    void finish(const Command&, const Json& error = nullptr);
    Json operations(const std::string& state = "", size_t limit = 200) const;
    Json get(const std::string& id) const;
    Json active(const std::string& target) const;
    void cancel_pending();

   private:
    struct Record {
        Json value;
        std::string fingerprint, key;
        uint64_t expires = 0, deadline = 0;
    };
    std::optional<Reply> replay_locked(const std::string&, const std::string&);
    void prune();
    void expire_locked() const;
    size_t max_pending_;
    uint64_t ttl_, next_ = 1;
    mutable std::mutex mutex_;
    mutable std::deque<Command> pending_;
    std::deque<std::string> order_;
    mutable std::map<std::string, Record> records_;
    std::map<std::string, std::string> keys_;
    mutable std::map<std::string, std::string> targets_;
};
}  // namespace illuminator::server
