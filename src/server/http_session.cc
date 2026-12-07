#include "src/server/http_session.h"
#include "src/server/static_assets.h"
#include "src/server/ws/session.h"
#include "src/core/logging.h"
#include <boost/beast/websocket.hpp>
#include <optional>
namespace illuminator::server {
namespace {
namespace beast = boost::beast;
namespace http = beast::http;
std::atomic<uint64_t> next_request{1};
class Session : public std::enable_shared_from_this<Session> {
    beast::tcp_stream stream_;
    beast::flat_buffer buffer_;
    std::optional<http::request_parser<http::string_body>> parser_;
    http::response<http::string_body> response_;
    Router& router_;
    std::string web_root_;
    ws::Hub* hub_;

   public:
    Session(boost::asio::ip::tcp::socket socket, Router& router,
            std::string root, ws::Hub* hub)
        : stream_(std::move(socket)),
          router_(router),
          web_root_(std::move(root)),
          hub_(hub) {}
    void read() {
        parser_.emplace();
        parser_->body_limit(1024 * 1024);
        parser_->header_limit(16 * 1024);
        stream_.expires_after(std::chrono::seconds(15));
        http::async_read(
            stream_, buffer_, *parser_,
            [self = shared_from_this()](beast::error_code ec, size_t) {
                self->received(ec);
            });
    }
    void received(beast::error_code ec) {
        if (ec == http::error::body_limit || ec == http::error::header_limit) {
            auto r = problem(413, "payload_too_large",
                             "HTTP body or header limit exceeded");
            send(std::move(r), false, 11,
                 "req-" + std::to_string(next_request++));
            return;
        }
        if (ec)
            return;
        auto req = parser_->release();
        const std::string target(req.target());
        // Note:.agents/notes/implemented/architecture/2026-11-26-adr-012-rest-control-ws-data.md
        if (hub_ && target == "/api/v1/stream" &&
            beast::websocket::is_upgrade(req)) {
            stream_.expires_never();
            ws::start_session(std::move(stream_), std::move(req), *hub_);
            return;
        }
        Request r{std::string(req.method_string()), target, req.body(), {}};
        for (const auto& field : req) {
            auto name = std::string(field.name_string());
            std::transform(name.begin(), name.end(), name.begin(),
                           [](unsigned char c) { return std::tolower(c); });
            r.headers[name] = std::string(field.value());
        }
        auto id = r.header("x-request-id");
        if (id.empty() || id.size() > 128 ||
            id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRS"
                                 "TUVWXYZ0123456789-_.") != std::string::npos)
            id = "req-" + std::to_string(next_request++);
        if (target.rfind("/api/", 0) != 0) {
            auto asset =
                r.method == "GET" || r.method == "HEAD"
                    ? static_asset(target, web_root_)
                    : StaticReply{405, "method not allowed", "text/plain"};
            response_ = http::response<http::string_body>{
                http::status(asset.status), req.version()};
            response_.set(http::field::content_type, asset.content_type);
            response_.body() = r.method == "HEAD" ? "" : std::move(asset.body);
            response_.set("X-Request-Id", id);
            response_.keep_alive(req.keep_alive());
            response_.prepare_payload();
            write();
            return;
        }
        Reply reply;
        try {
            reply = router_.handle(r);
        } catch (const std::exception& e) {
            IL_LOG_ERROR("request {} failed: {}", id, e.what());
            reply = problem(500, "internal", "unexpected host error");
        }
        IL_LOG_INFO("request_id={} method={} path={} status={}", id, r.method,
                    target, reply.status);
        send(std::move(reply), req.keep_alive(), req.version(), id);
    }
    void send(Reply reply, bool keep, unsigned version, const std::string& id) {
        response_ = http::response<http::string_body>{
            http::status(reply.status), version};
        response_.set(http::field::content_type, "application/json");
        response_.set(http::field::cache_control, "no-store");
        for (const auto& [k, v] : reply.headers)
            response_.set(k, v);
        response_.set("X-Request-Id", id);
        response_.set(http::field::server, "illuminator/0.1.0");
        response_.body() = reply.body.dump();
        response_.keep_alive(keep);
        response_.prepare_payload();
        write();
    }
    void write() {
        stream_.expires_after(std::chrono::seconds(15));
        http::async_write(
            stream_, response_,
            [self = shared_from_this()](beast::error_code ec, size_t) {
                if (ec)
                    return;
                if (self->response_.keep_alive())
                    self->read();
                else {
                    beast::error_code ignored;
                    self->stream_.socket().shutdown(
                        boost::asio::ip::tcp::socket::shutdown_send, ignored);
                }
            });
    }
};
}  // namespace
void http_session(boost::asio::ip::tcp::socket socket, Router& router,
                  const std::string& root, ws::Hub* hub) {
    std::make_shared<Session>(std::move(socket), router, root, hub)->read();
}
}  // namespace illuminator::server
