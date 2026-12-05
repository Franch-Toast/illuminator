#pragma once
#include <atomic>
#include "src/control/commands.h"
#include "src/control/view.h"
#include "src/server/problem.h"
namespace illuminator::server {
using control::Commands;
using control::View;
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
    Router(View& view, Commands& commands) : view_(view), commands_(commands) {}
    Reply handle(const Request& request);

   private:
    View& view_;
    Commands& commands_;
    std::atomic<uint64_t> next_instance_{1};
};
std::map<std::string, std::string> query_params(const std::string& target);
}  // namespace illuminator::server
