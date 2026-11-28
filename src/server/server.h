#pragma once
#include "src/server/router.h"
#include <memory>
namespace illuminator::server {
namespace ws {
class Hub;
}
class Server {
   public:
    struct Options {
        std::string listen = "127.0.0.1:8090", web_root;
        size_t threads = 2;
    };
    Server(RuntimeView& view, Commands& commands, ws::Hub* hub = nullptr);
    ~Server();
    std::string start(Options options);
    void stop();
    uint16_t port() const;

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}  // namespace illuminator::server
