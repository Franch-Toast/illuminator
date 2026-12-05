#pragma once

#include "src/control/json_util.h"
#include <optional>

namespace illuminator::control {

struct MetricQuery {
    std::optional<std::string> instance, metric;
    uint64_t from = 0, to = UINT64_MAX, step = 0;
    size_t max_points = 2000;
    bool catalog_only = false;
};

// HTTP 和管理线程通过只读快照交换状态。
class View {
   public:
    virtual ~View() = default;
    virtual Json snapshot() const = 0;
    virtual Json metrics(const MetricQuery&) const = 0;
};

}  // namespace illuminator::control
