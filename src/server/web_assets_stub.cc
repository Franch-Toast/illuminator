#include "src/server/static_assets.h"
namespace illuminator::server {
const std::vector<Asset>& embedded_assets() {
    static const std::vector<Asset> assets;
    return assets;
}
}  // namespace illuminator::server
