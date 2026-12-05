#include "src/runtime/runtime.h"
#include "src/server/router.h"
#include "src/server/server.h"
#include "src/server/ws/hub.h"
#include <gtest/gtest.h>
#include <filesystem>
#include <thread>
namespace illuminator::server {
TEST(Integration, LoadCreateMetricsStopUnload) {
    runtime::HostConfig cfg;
    cfg.value = Json::object();
    cfg.plugin_dirs = {
        std::filesystem::canonical("src/testkit/fixture_plugin.so")
            .parent_path()};
    auto hub = std::make_shared<ws::Hub>();
    runtime::Runtime runtime(cfg, hub);
    ASSERT_TRUE(runtime.start().empty());
    Router router(runtime, runtime.commands());
    auto invoke = [&](std::string target, std::string body) {
        auto reply = router.handle({"POST", "/api/v1/" + target, body, {}});
        EXPECT_EQ(reply.status, 202);
        if (reply.status != 202)
            return Json(nullptr);
        auto id = reply.body["id"].get<std::string>();
        for (int n = 0; n < 400; ++n) {
            auto op =
                router.handle({"GET", "/api/v1/operations/" + id, "", {}}).body;
            if (op["state"] == "succeeded" || op["state"] == "failed")
                return op;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return Json(nullptr);
    };
    EXPECT_EQ(invoke("plugins/fixture:load", "{}")["state"], "succeeded");
    EXPECT_EQ(
        invoke("features/fixture:enable", R"({"config":"sample"})")["state"],
        "succeeded");
    for (int n = 0; n < 400 && hub->dictionary().empty(); ++n)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    EXPECT_FALSE(router.handle({"GET", "/api/v1/metrics", "", {}})
                     .body["series"]
                     .empty());
    EXPECT_EQ(invoke("features/fixture:disable", "{}")["state"], "succeeded");
    EXPECT_EQ(invoke("plugins/fixture:unload", "{}")["state"], "succeeded");
    runtime.stop();
}
}  // namespace illuminator::server

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
namespace illuminator::server {
TEST(Integration, LiveDataResyncDictionaryAndEpochBackfill) {
    runtime::HostConfig cfg;
    cfg.value = Json::object();
    cfg.plugin_dirs = {
        std::filesystem::canonical("src/testkit/fixture_plugin.so")
            .parent_path()};
    auto hub = std::make_shared<ws::Hub>();
    runtime::Runtime runtime(cfg, hub);
    ASSERT_TRUE(runtime.start().empty());
    Router router(runtime, runtime.commands());
    auto enable = router.handle({"POST",
                                 "/api/v1/features/fixture:enable",
                                 R"({"config":"sample"})",
                                 {}});
    ASSERT_EQ(enable.status, 202);
    for (int n = 0; n < 600 && hub->dictionary().empty(); ++n)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    ASSERT_FALSE(hub->dictionary().empty());
    const auto owner =
        runtime.snapshot()["instances"][0]["stream_id"].get<uint32_t>();
    Server server(runtime, runtime.commands(), hub.get());
    ASSERT_TRUE(server.start({"127.0.0.1:0", "", 2}).empty());
    boost::asio::io_context io;
    boost::beast::websocket::stream<boost::beast::tcp_stream> socket(io);
    socket.next_layer().connect(
        {boost::asio::ip::make_address("127.0.0.1"), server.port()});
    socket.handshake("localhost", "/api/v1/stream");
    socket.binary(true);
    uint32_t previous = 0, client_seq = 0;
    auto read = [&] {
        boost::beast::flat_buffer buffer;
        socket.read(buffer);
        auto text = boost::beast::buffers_to_string(buffer.data());
        ws::Bytes bytes(text.begin(), text.end());
        EXPECT_GT(ws::get32(bytes.data() + 4), previous);
        previous = ws::get32(bytes.data() + 4);
        return bytes;
    };
    auto send = [&](ws::Frame f) {
        auto head = ws::header(f, ++client_seq);
        ws::Bytes b(head.begin(), head.end());
        b.insert(b.end(), f.payload.data, f.payload.data + f.payload.size);
        socket.write(boost::asio::buffer(b));
    };
    auto hello = read();
    ASSERT_EQ(hello[3], ws::Hello);
    auto dict = read();
    ASSERT_EQ(dict[3], ws::Dict);
    EXPECT_EQ(ws::get32(dict.data() + 24), owner);
    EXPECT_EQ(ws::get32(dict.data() + 12), 2u);
    auto terminal = read();
    ASSERT_EQ(terminal[3], ws::Dict);
    ASSERT_EQ(ws::get32(terminal.data() + 16), 0u);
    auto subscribe = [&](uint64_t since) {
        ws::Bytes p;
        ws::u32(p, 1);
        ws::u32(p, owner);
        ws::u32(p, 0);
        ws::u32(p, 1000);
        ws::u32(p, 2000);
        ws::u64(p, since);
        send({ws::Subscribe, 0, ws::payload(std::move(p))});
    };
    subscribe(1);
    uint64_t last = 0;
    int data_count = 0;
    for (int n = 0; n < 20 && data_count < 2; ++n) {
        auto f = read();
        if (f[3] == ws::Ping)
            send(ws::heartbeat(ws::Pong, control::epoch_ns()));
        if (f[3] == ws::Data) {
            data::DecodedBatch b;
            ASSERT_TRUE(
                data::Codec::decode(f.data() + 16, f.size() - 16, &b).ok());
            ASSERT_FALSE(b.chunks.empty());
            EXPECT_GT(b.base_ts_ns, 1000000000000000000ULL);
            last = b.chunks[0].timestamps.back();
            ++data_count;
        }
    }
    ASSERT_EQ(data_count, 2);
    send(ws::resync(3, previous, 0));
    bool reset = false, done = false;
    for (int n = 0; n < 20 && !done; ++n) {
        auto f = read();
        if (f[3] == ws::Resync)
            reset = true;
        else if (reset) {
            EXPECT_NE(f[3], ws::Data);
            if (f[3] == ws::Dict && ws::get32(f.data() + 16) == 0)
                done = true;
        }
    }
    ASSERT_TRUE(reset);
    ASSERT_TRUE(done);
    subscribe(last);
    bool recovered = false;
    for (int n = 0; n < 20 && !recovered; ++n) {
        auto f = read();
        if (f[3] == ws::Ping)
            send(ws::heartbeat(ws::Pong, control::epoch_ns()));
        if (f[3] == ws::Data) {
            data::DecodedBatch b;
            ASSERT_TRUE(
                data::Codec::decode(f.data() + 16, f.size() - 16, &b).ok());
            EXPECT_GT(b.chunks[0].timestamps.front(), last);
            recovered = true;
        }
    }
    EXPECT_TRUE(recovered);
    socket.close(boost::beast::websocket::close_code::normal);
    runtime.stop();
    server.stop();
}
}  // namespace illuminator::server

#include "src/server/static_assets.h"
#include <boost/beast/http.hpp>
#include <fstream>
#include <cstdlib>
namespace illuminator::server {
TEST(Integration, ServeFallbackAndExplicitWebRootExposeRealIndex) {
    const auto root =
        std::filesystem::path(std::getenv("TEST_TMPDIR")) / "serve-static";
    const auto fallback = root / "dist", override_root = root / "override";
    std::filesystem::create_directories(fallback);
    std::filesystem::create_directories(override_root);
    std::ofstream(fallback / "index.html") << "<html>demo entry</html>";
    std::ofstream(override_root / "index.html")
        << "<html>override entry</html>";
    runtime::HostConfig config;
    config.value = Json::object();
    config.plugin_dirs = {};
    auto hub = std::make_shared<ws::Hub>();
    runtime::Runtime runtime(config, hub);
    ASSERT_TRUE(runtime.start().empty());
    for (const auto& requested :
         std::vector<std::string>{"", override_root.string()}) {
        const auto web = select_web_root(requested, false, fallback.string());
        Server server(runtime, runtime.commands(), hub.get());
        ASSERT_TRUE(server.start({"127.0.0.1:0", web.root, 2}).empty());
        boost::asio::io_context io;
        boost::asio::ip::tcp::socket socket(io);
        socket.connect(
            {boost::asio::ip::make_address("127.0.0.1"), server.port()});
        namespace http = boost::beast::http;
        http::request<http::string_body> request{http::verb::get, "/", 11};
        request.keep_alive(false);
        http::write(socket, request);
        boost::beast::flat_buffer buffer;
        http::response<http::string_body> response;
        http::read(socket, buffer, response);
        EXPECT_EQ(response.result_int(), 200);
        EXPECT_EQ(response.body(), requested.empty()
                                       ? "<html>demo entry</html>"
                                       : "<html>override entry</html>");
        server.stop();
    }
    runtime.stop();
    std::filesystem::remove_all(root);
}
}  // namespace illuminator::server
