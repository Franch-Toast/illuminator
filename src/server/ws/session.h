#pragma once
#include "src/server/ws/hub.h"
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
namespace illuminator::server::ws {
// Single-lane bounded queue. The in-progress write is owned separately.
class Outbox {
   public:
    Outbox(size_t bytes, size_t frames)
        : max_bytes_(bytes), max_frames_(frames) {}
    // -1 means control capacity exhausted, 0 accepted, positive DATA drops.
    int push(Frame);
    size_t discard_data();
    Frame pop();
    bool empty() const { return queue_.empty(); }
    size_t size() const { return queue_.size(); }

   private:
    size_t max_bytes_, max_frames_, bytes_ = 0;
    std::deque<Frame> queue_;
};
bool heartbeat_expired(uint64_t now, uint64_t last_pong);
void start_session(
    boost::beast::tcp_stream stream,
    boost::beast::http::request<boost::beast::http::string_body> request,
    Hub& hub);
}  // namespace illuminator::server::ws
