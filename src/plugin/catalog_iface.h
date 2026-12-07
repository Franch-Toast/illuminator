#ifndef ILLUMINATOR_SRC_PLUGIN_CATALOG_IFACE_H_
#define ILLUMINATOR_SRC_PLUGIN_CATALOG_IFACE_H_

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <tuple>

namespace illuminator::plugin {

struct PluginKey {
    std::string plugin_id;
    uint32_t abi_major = 0;
    std::string version;

    bool operator<(const PluginKey& other) const noexcept {
        return std::tie(plugin_id, abi_major, version) <
               std::tie(other.plugin_id, other.abi_major, other.version);
    }
};

// Per-library identity (plugin_id, abi_major, version), shared by its
// instances. These four states describe discover/load/validation outcomes. Each
// instance independently traverses InstanceState; quarantine is recorded as a
// reason.
enum class CatalogState { kAvailable, kLoaded, kIncompatible, kFailed };

struct CatalogEntry {
    PluginKey key;
    std::string path;
    std::string display_name;
    std::string config_schema_json;
    std::string metric_schema_json;
    std::string ui_schema_json;
    uint32_t abi_minor = 0;
    uint32_t kind = 0;
    uint64_t capabilities = 0;
    CatalogState state = CatalogState::kAvailable;
    bool needs_root_unmet = false;
    uint64_t mtime_ns = 0;
    bool file_missing = false;
    bool update_available = false;
    uint32_t references = 0;
    uint32_t quarantine_reason = 0;
    std::string reason;
};

struct CatalogSnapshot {
    uint64_t revision = 0;
    std::map<PluginKey, CatalogEntry> plugins;
    std::map<std::string, CatalogEntry> paths;
    std::map<std::string, CatalogEntry> load_errors;
};

class CatalogInterface {
   public:
    virtual ~CatalogInterface() = default;
    virtual std::shared_ptr<const CatalogSnapshot> snapshot()
        const noexcept = 0;
};

}  // namespace illuminator::plugin

#endif  // ILLUMINATOR_SRC_PLUGIN_CATALOG_IFACE_H_
