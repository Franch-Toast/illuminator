#pragma once
#include "src/server/router.h"
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
namespace illuminator::server {
namespace ws {
class Hub;
}
void http_session(boost::asio::ip::tcp::socket socket, Router& router,
                  const std::string& web_root, ws::Hub* hub);
}  // namespace illuminator::server
