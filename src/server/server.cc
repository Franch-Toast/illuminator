#include "src/server/server.h"
#include "src/server/http_session.h"
#include "src/server/ws/hub.h"
#include <boost/asio.hpp>
#include <thread>
namespace illuminator::server {
// Note:.agents/notes/implemented/architecture/2026-11-26-adr-002-beast-asio-transport.md
struct Server::Impl {
    boost::asio::io_context io;
    boost::asio::ip::tcp::acceptor acceptor{boost::asio::make_strand(io)};
    Router router;
    ws::Hub* hub;
    Options options;
    std::vector<std::thread> threads;
    explicit Impl(View& v, Commands& c, ws::Hub* h) : router(v, c), hub(h) {}
    void accept() {
        acceptor.async_accept(boost::asio::make_strand(io),
                              [this](boost::system::error_code ec,
                                     boost::asio::ip::tcp::socket socket) {
                                  if (!ec)
                                      http_session(std::move(socket), router,
                                                   options.web_root, hub);
                                  if (acceptor.is_open())
                                      accept();
                              });
    }
};
Server::Server(View& v, Commands& c, ws::Hub* h)
    : impl_(std::make_unique<Impl>(v, c, h)) {}
Server::~Server() {
    stop();
}
std::string Server::start(Options options) {
    auto& i = *impl_;
    i.options = std::move(options);
    try {
        const auto colon = i.options.listen.rfind(':');
        if (colon == std::string::npos)
            return "listen must be address:port";
        const auto port = std::stoul(i.options.listen.substr(colon + 1));
        if (port > 65535)
            return "invalid port";
        const auto addr =
            boost::asio::ip::make_address(i.options.listen.substr(0, colon));
        boost::asio::ip::tcp::endpoint ep(addr, uint16_t(port));
        i.acceptor.open(ep.protocol());
        i.acceptor.set_option(boost::asio::socket_base::reuse_address(true));
        i.acceptor.bind(ep);
        i.acceptor.listen();
        i.accept();
        for (size_t n = 0; n < std::max(size_t(1), i.options.threads); ++n)
            i.threads.emplace_back([&i] { i.io.run(); });
    } catch (const std::exception& e) {
        stop();
        return e.what();
    }
    return "";
}
void Server::stop() {
    if (!impl_)
        return;
    auto& i = *impl_;
    if (i.threads.empty())
        return;
    // Give close control frames a bounded drain window before stopping the IO
    // lane.
    if (i.hub)
        i.hub->shutdown();
    boost::asio::post(i.acceptor.get_executor(), [&i] {
        boost::system::error_code ec;
        i.acceptor.close(ec);
    });
    auto timer = std::make_shared<boost::asio::steady_timer>(
        i.io, std::chrono::milliseconds(50));
    timer->async_wait([&i, timer](auto) { i.io.stop(); });
    for (auto& t : i.threads)
        if (t.joinable())
            t.join();
    i.threads.clear();
}
uint16_t Server::port() const {
    return impl_->acceptor.local_endpoint().port();
}
}  // namespace illuminator::server
