#pragma once
#include <atomic>
#include "src/server/commands.h"
#include "src/server/runtime_iface.h"
namespace illuminator::server {
struct Request {
    std::string method, target, body;
    std::map<std::string, std::string> headers;
    std::string header(const std::string& name) const {
        auto it = headers.find(name);
        return it == headers.end() ? "" : it->second;
    }
};
class Router {
   public:
    Router(RuntimeView& view, Commands& commands)
        : view_(view), commands_(commands) {}
    Reply handle(const Request& request);

   private:
    RuntimeView& view_;
    Commands& commands_;
    std::atomic<uint64_t> next_instance_{1};
};
std::map<std::string, std::string> query_params(const std::string& target);
}  // namespace illuminator::server
