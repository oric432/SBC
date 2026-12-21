#include "target_health_tracker.hpp"

#include <limits>

namespace SbcEngine {

bool TargetHealthTracker::discover_target(const SipTarget& target) {
    return targets_.try_emplace(target).second;
}

void TargetHealthTracker::remove_target(const SipTarget& target) {
    targets_.erase(target);
}

bool TargetHealthTracker::record_probe_result(const SipTarget& target, bool success) {
    const auto entry = targets_.find(target);
    if (entry == targets_.end()) {
        return false;
    }
    auto& health = entry->second;
    if (success) {
        health.consecutive_failures_ = 0;
        if (health.consecutive_successes_ < std::numeric_limits<std::size_t>::max()) {
            ++health.consecutive_successes_;
        }
        if (health.consecutive_successes_ >= kTargetRecoveryThreshold) {
            health.state_ = TargetHealthState::kUp;
        }
    }
    else {
        health.consecutive_successes_ = 0;
        if (health.consecutive_failures_ < std::numeric_limits<std::size_t>::max()) {
            ++health.consecutive_failures_;
        }
        if (health.consecutive_failures_ >= kTargetFailureThreshold) {
            health.state_ = TargetHealthState::kDown;
        }
    }
    return true;
}

std::optional<TargetHealth> TargetHealthTracker::health(const SipTarget& target) const {
    const auto entry = targets_.find(target);
    if (entry == targets_.end()) {
        return std::nullopt;
    }
    return entry->second;
}

} // namespace SbcEngine
