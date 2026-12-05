#pragma once

#include "src/runtime/config.h"
#include "src/control/commands.h"
#include "src/control/view.h"
#include "src/runtime/publication.h"

namespace illuminator::runtime {

class Runtime : public control::View {
   public:
    Runtime(HostConfig config, std::shared_ptr<Publication> publication);
    ~Runtime();
    std::string start();
    void stop();
    bool shutting_down() const;
    control::Json snapshot() const override;
    control::Json metrics(const control::MetricQuery&) const override;
    control::Commands& commands();

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace illuminator::runtime
