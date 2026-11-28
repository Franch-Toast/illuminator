#pragma once
#include "src/cli/config.h"
#include "src/server/commands.h"
#include "src/server/runtime_iface.h"
#include "src/server/ws/hub.h"
namespace illuminator::cli {
class Runtime : public server::RuntimeView {
   public:
    explicit Runtime(HostConfig config);
    ~Runtime();
    std::string start();
    void stop();
    bool shutting_down() const;
    server::Json snapshot() const override;
    server::Json metrics(
        const std::map<std::string, std::string>&) const override;
    data::SeriesRegistry::Dictionary dictionary() const override;
    server::Commands& commands();
    server::ws::Hub& hub();

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}  // namespace illuminator::cli
