#include "src/cli/commands.h"
#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <iostream>
namespace illuminator::cli {
int ctl(const std::vector<std::string>& args) {
    if (args.size() < 2) {
        std::cerr << "ctl METHOD /api/v1/path [-d json] [-H key:value] "
                     "[--address host:port]\n";
        return 2;
    }
    std::string address = "127.0.0.1:8090";
    namespace http = boost::beast::http;
    http::request<http::string_body> req;
    req.version(11);
    req.method_string(args[0]);
    req.target(args[1]);
    req.set(http::field::content_type, "application/json");
    for (size_t n = 2; n < args.size(); ++n) {
        if (n + 1 >= args.size())
            return 2;
        auto option = args[n], value = args[++n];
        if (option == "-d")
            req.body() = value;
        else if (option == "--address")
            address = value;
        else if (option == "-H") {
            auto colon = value.find(':');
            if (colon == std::string::npos)
                return 2;
            req.set(value.substr(0, colon), value.substr(colon + 1));
        } else
            return 2;
    }
    try {
        boost::asio::io_context io;
        boost::asio::ip::tcp::resolver resolver(io);
        boost::beast::tcp_stream stream(io);
        stream.expires_after(std::chrono::seconds(15));
        auto colon = address.rfind(':');
        if (colon == std::string::npos)
            return 2;
        stream.connect(resolver.resolve(address.substr(0, colon),
                                        address.substr(colon + 1)));
        req.set(http::field::host, address);
        req.prepare_payload();
        http::write(stream, req);
        boost::beast::flat_buffer buffer;
        http::response<http::string_body> res;
        http::read(stream, buffer, res);
        std::cout << res.body() << '\n';
        return res.result_int() < 400 ? 0 : 2;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 70;
    }
}
}  // namespace illuminator::cli
