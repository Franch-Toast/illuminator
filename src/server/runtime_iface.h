#pragma once
#include <map>
#include "src/server/json_util.h"
#include "src/data/series_registry.h"
#include <vector>
namespace illuminator::server {
// Immutable snapshots are the only management state visible on HTTP/WS lanes.
class RuntimeView {
   public:
    virtual ~RuntimeView() = default;
    virtual Json snapshot() const = 0;
    virtual Json metrics(
        const std::map<std::string, std::string>& query) const = 0;
    virtual data::SeriesRegistry::Dictionary dictionary() const = 0;
};
}  // namespace illuminator::server
