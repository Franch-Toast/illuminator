#ifndef ILLUMINATOR_SRC_PLUGIN_LIFECYCLE_IFACE_H_
#define ILLUMINATOR_SRC_PLUGIN_LIFECYCLE_IFACE_H_

#include <cstdint>
#include <string>

namespace illuminator::plugin {

// Per-created-instance execution state (nine states). Library discovery,
// ABI compatibility and dlopen availability belong to CatalogState; unloading
// or quarantining a DSO is not another executable instance state.
enum class InstanceState : uint8_t {
    kDiscovered,
    kLoaded,
    kCreated,
    kConfigured,
    kRunning,
    kPaused,
    kStopping,
    kStopped,
    kFailed,
};

struct LifecycleEvent {
    uint32_t id;
    uint32_t kind;
    InstanceState from;
    InstanceState to;
    uint64_t revision;
    int32_t error;
    uint64_t ts_ns;
};

class LifecycleInterface {
   public:
    virtual ~LifecycleInterface() = default;
    virtual uint32_t id() const noexcept = 0;
    virtual InstanceState state() const noexcept = 0;
    virtual uint64_t generation() const noexcept = 0;
    virtual uint64_t applied_revision() const noexcept = 0;
};

}  // namespace illuminator::plugin

#endif  // ILLUMINATOR_SRC_PLUGIN_LIFECYCLE_IFACE_H_
