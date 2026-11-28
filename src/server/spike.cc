#include <boost/asio.hpp>
#include <boost/beast.hpp>
#include <iostream>
int main() {
    boost::asio::io_context io;
    boost::beast::http::response<boost::beast::http::string_body> r{
        boost::beast::http::status::ok, 11};
    r.body() = "illuminator";
    r.prepare_payload();
    std::cout << r;
}
