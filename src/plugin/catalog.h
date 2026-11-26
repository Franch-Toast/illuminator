#ifndef ILLUMINATOR_SRC_PLUGIN_CATALOG_H_
#define ILLUMINATOR_SRC_PLUGIN_CATALOG_H_

#include <thread>

#include "src/plugin/catalog_iface.h"

namespace illuminator::plugin {

class Catalog final : public CatalogInterface {
   public:
    std::shared_ptr<const CatalogSnapshot> snapshot() const noexcept override;

   private:
    friend class Loader;
    void publish(const CatalogEntry& entry, bool error_only = false);
    std::thread::id owner_ = std::this_thread::get_id();
    std::shared_ptr<const CatalogSnapshot> snapshot_ =
        std::make_shared<const CatalogSnapshot>();
};

}  // namespace illuminator::plugin

#endif  // ILLUMINATOR_SRC_PLUGIN_CATALOG_H_
