#include "src/server/server.h"
#include "src/server/static_assets.h"
#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <gtest/gtest.h>
#include <filesystem>
#include <fstream>
#include <cstdlib>
namespace illuminator::server {
namespace {
class View : public RuntimeView {
   public:
    Json snapshot() const override { return {{"health", {{"status", "ok"}}}}; }
    Json metrics(const std::map<std::string, std::string>&) const override {
        return Json::object();
    }
    data::SeriesRegistry::Dictionary dictionary() const override { return {}; }
};
boost::beast::http::response<boost::beast::http::string_body> get_root(
    Server& server) {
    namespace http = boost::beast::http;
    boost::asio::io_context io;
    boost::asio::ip::tcp::socket socket(io);
    socket.connect({boost::asio::ip::make_address("127.0.0.1"), server.port()});
    http::request<http::string_body> request{http::verb::get, "/", 11};
    request.keep_alive(false);
    http::write(socket, request);
    boost::beast::flat_buffer buffer;
    http::response<http::string_body> response;
    http::read(socket, buffer, response);
    return response;
}
TEST(Http, KeepAliveLimitsAndRequestId) {
    View view;
    Commands commands;
    Server server(view, commands);
    ASSERT_TRUE(server.start({"127.0.0.1:0", "", 2}).empty());
    boost::asio::io_context io;
    boost::asio::ip::tcp::socket socket(io);
    socket.connect({boost::asio::ip::make_address("127.0.0.1"), server.port()});
    namespace http = boost::beast::http;
    boost::beast::flat_buffer buffer;
    for (int n = 0; n < 2; ++n) {
        http::request<http::string_body> req{http::verb::get, "/api/v1/health",
                                             11};
        req.set("X-Request-Id", "test-request");
        http::write(socket, req);
        http::response<http::string_body> res;
        http::read(socket, buffer, res);
        EXPECT_EQ(res.result_int(), 200);
        EXPECT_EQ(res["X-Request-Id"], "test-request");
        EXPECT_TRUE(res.keep_alive());
    }
    std::string too_big =
        "POST /api/v1/features HTTP/1.1\r\nHost: localhost\r\nContent-Length: "
        "1048577\r\n\r\n";
    boost::asio::write(socket, boost::asio::buffer(too_big));
    http::response<http::string_body> res;
    http::read(socket, buffer, res);
    EXPECT_EQ(res.result_int(), 413);
    EXPECT_EQ(res[http::field::content_type], "application/problem+json");
    server.stop();
}
TEST(Http, StaticSpaAndTraversal) {
    auto root = std::filesystem::temp_directory_path() / "ilr-http-test";
    std::filesystem::create_directories(root);
    std::ofstream(root / "index.html") << "demo";
    EXPECT_EQ(static_asset("/feature/cpu", root.string()).body, "demo");
    EXPECT_EQ(static_asset("/../etc/passwd", root.string()).status, 400);
    EXPECT_EQ(static_asset("/%2e%2e/etc/passwd", root.string()).status, 400);
    EXPECT_EQ(static_asset("/missing.js", root.string()).status, 404);
    std::filesystem::remove_all(root);
}
TEST(Http, FallbackIndexAndExplicitWebRootPriority) {
    const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR")) /
                      "web-root-selection";
    const auto fallback = root / "fallback", explicit_root = root / "explicit";
    std::filesystem::create_directories(fallback);
    std::filesystem::create_directories(explicit_root);
    std::ofstream(fallback / "index.html") << "<html>fallback index</html>";
    std::ofstream(explicit_root / "index.html")
        << "<html>explicit index</html>";
    View view;
    Commands commands;
    const auto selected = select_web_root("", false, fallback.string());
    EXPECT_EQ(selected.root, fallback.string());
    EXPECT_NE(selected.message.find(fallback.string()), std::string::npos);
    Server fallback_server(view, commands);
    ASSERT_TRUE(
        fallback_server.start({"127.0.0.1:0", selected.root, 2}).empty());
    const auto fallback_response = get_root(fallback_server);
    EXPECT_EQ(fallback_response.result_int(), 200);
    EXPECT_EQ(fallback_response.body(), "<html>fallback index</html>");
    fallback_server.stop();

    // An explicit path also wins when an embedded index is available.
    const auto explicit_selection =
        select_web_root(explicit_root.string(), true, fallback.string());
    EXPECT_EQ(explicit_selection.root, explicit_root.string());
    EXPECT_TRUE(explicit_selection.message.empty());
    Server explicit_server(view, commands);
    ASSERT_TRUE(
        explicit_server.start({"127.0.0.1:0", explicit_selection.root, 2})
            .empty());
    const auto explicit_response = get_root(explicit_server);
    EXPECT_EQ(explicit_response.result_int(), 200);
    EXPECT_EQ(explicit_response.body(), "<html>explicit index</html>");
    explicit_server.stop();
    EXPECT_TRUE(select_web_root("", true, fallback.string()).root.empty());
    std::filesystem::remove_all(root);
}
TEST(Http, MissingWebSourcesReturnActionableError) {
    const auto root =
        std::filesystem::path(std::getenv("TEST_TMPDIR")) / "missing-web-index";
    std::filesystem::create_directories(root);
    auto selected = select_web_root("", false, root.string());
    EXPECT_TRUE(selected.root.empty());
    EXPECT_NE(selected.message.find("index.html"), std::string::npos);
    EXPECT_NE(selected.message.find("--web-root"), std::string::npos);
    View view;
    Commands commands;
    Server server(view, commands);
    ASSERT_TRUE(server.start({"127.0.0.1:0", selected.root, 2}).empty());
    const auto response = get_root(server);
    EXPECT_EQ(response.result_int(), 404);
    EXPECT_NE(response.body().find("//src/cli:illuminator_web"),
              std::string::npos);
    EXPECT_NE(response.body().find("--web-root"), std::string::npos);
    server.stop();
    const auto explicit_missing = root / "explicit-missing";
    EXPECT_EQ(
        select_web_root(explicit_missing.string(), false, root.string()).root,
        explicit_missing.string());
    std::filesystem::remove_all(root);
}

TEST(Http, DefaultLocalRootIsCwdRelative) {
    const auto root = local_web_root();
    EXPECT_TRUE(root.is_absolute());
    EXPECT_EQ(root.parent_path().filename().string(), "web");
    EXPECT_EQ(root.filename().string(), "dist");
}
}  // namespace
}  // namespace illuminator::server
