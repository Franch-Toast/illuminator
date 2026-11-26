#ifndef ILLUMINATOR_SRC_PLUGIN_UNLOAD_POLICY_H_
#define ILLUMINATOR_SRC_PLUGIN_UNLOAD_POLICY_H_

#include <cstdint>

namespace illuminator::plugin {

enum class UnloadMode { kAuto, kQuarantine, kStrict };
enum class UnloadAction { kWait, kClose, kQuarantine, kFail };

enum QuarantineReason : uint32_t {
    kReferences = 1 << 0,
    kGrace = 1 << 1,
    kInFlight = 1 << 2,
    kCallbacks = 1 << 3,
    kPluginThreads = 1 << 4,
    kArena = 1 << 5,
    kQuarantineFull = 1 << 6,
    kDlcloseFailed = 1 << 7,
    kExplicitQuarantine = 1 << 8,
};

struct UnloadFacts {
    uint32_t references = 0;
    bool grace_elapsed = false;
    bool idle = true;
    bool callbacks_cancelled = true;
    bool stopped_cleanly = true;
    bool arenas_released = true;
    bool quarantine_full = false;
};

struct UnloadDecision {
    UnloadAction action;
    uint32_t reason = 0;
};

class UnloadPolicy {
   public:
    explicit UnloadPolicy(UnloadMode mode) : mode_(mode) {}

    UnloadDecision decide(const UnloadFacts& facts) const noexcept;
    UnloadDecision close_failed() const noexcept;

   private:
    UnloadMode mode_;
};

}  // namespace illuminator::plugin

#endif  // ILLUMINATOR_SRC_PLUGIN_UNLOAD_POLICY_H_
