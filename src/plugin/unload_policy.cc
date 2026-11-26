#include "src/plugin/unload_policy.h"

namespace illuminator::plugin {

UnloadDecision UnloadPolicy::decide(const UnloadFacts& facts) const noexcept {
    if (facts.references)
        return {UnloadAction::kWait, kReferences};
    if (mode_ == UnloadMode::kQuarantine) {
        return {UnloadAction::kQuarantine, kExplicitQuarantine};
    }
    if (mode_ == UnloadMode::kAuto && !facts.grace_elapsed) {
        return {UnloadAction::kWait, kGrace};
    }
    uint32_t reason = 0;
    if (!facts.idle)
        reason |= kInFlight;
    if (!facts.callbacks_cancelled)
        reason |= kCallbacks;
    if (!facts.stopped_cleanly)
        reason |= kPluginThreads;
    if (!facts.arenas_released)
        reason |= kArena;
    if (mode_ == UnloadMode::kStrict) {
        return reason ? UnloadDecision{UnloadAction::kFail, reason}
                      : UnloadDecision{UnloadAction::kClose};
    }
    if (facts.quarantine_full)
        reason |= kQuarantineFull;
    return reason ? UnloadDecision{UnloadAction::kQuarantine, reason}
                  : UnloadDecision{UnloadAction::kClose};
}

UnloadDecision UnloadPolicy::close_failed() const noexcept {
    return {mode_ == UnloadMode::kStrict ? UnloadAction::kFail
                                         : UnloadAction::kQuarantine,
            kDlcloseFailed};
}

}  // namespace illuminator::plugin
