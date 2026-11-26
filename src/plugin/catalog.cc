#include "src/plugin/catalog.h"

#include <atomic>

namespace illuminator::plugin {

std::shared_ptr<const CatalogSnapshot> Catalog::snapshot() const noexcept {
    return std::atomic_load_explicit(&snapshot_, std::memory_order_acquire);
}

void Catalog::publish(const CatalogEntry& entry, bool error_only) {
    auto next = std::make_shared<CatalogSnapshot>(*snapshot());
    ++next->revision;
    if (!entry.key.plugin_id.empty() && !entry.key.version.empty() &&
        (!error_only || next->plugins.find(entry.key) == next->plugins.end() ||
         next->plugins.at(entry.key).state != CatalogState::kLoaded)) {
        next->plugins[entry.key] = entry;
    }
    const auto previous = next->paths.find(entry.path);
    if (error_only) {
        next->load_errors[entry.path] = entry;
        if (previous == next->paths.end() ||
            previous->second.state != CatalogState::kLoaded) {
            next->paths[entry.path] = entry;
        }
    } else {
        next->paths[entry.path] = entry;
        if (entry.state == CatalogState::kLoaded && entry.references > 0) {
            next->load_errors.erase(entry.path);
        }
    }
    std::atomic_store_explicit(
        &snapshot_, std::shared_ptr<const CatalogSnapshot>(std::move(next)),
        std::memory_order_release);
}

}  // namespace illuminator::plugin
