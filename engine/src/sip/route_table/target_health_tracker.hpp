#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <unordered_map>

#include "sip/route_table/routes_store.hpp"

namespace SbcEngine {

inline constexpr auto kTargetProbeInterval = std::chrono::seconds{30};
inline constexpr auto kTargetProbeTimeout = std::chrono::seconds{5};
inline constexpr std::size_t kTargetFailureThreshold = 3;
inline constexpr std::size_t kTargetRecoveryThreshold = 2;

enum class TargetHealthState : std::uint8_t { kUnknown, kUp, kDown };

struct TargetHealth {
    TargetHealthState state_ = TargetHealthState::kUnknown;
    std::size_t consecutive_successes_{};
    std::size_t consecutive_failures_{};
};

// Owns probe history for discovered SIP endpoints and rejects results for untracked targets.
class TargetHealthTracker {
public:
    [[nodiscard]] bool discover_target(const SipTarget& target);
    void remove_target(const SipTarget& target);
    // Returns whether the result was recorded, regardless of probe outcome.
    [[nodiscard]] bool record_probe_result(const SipTarget& target, bool success);
    [[nodiscard]] std::optional<TargetHealth> health(const SipTarget& target) const;

private:
    std::unordered_map<SipTarget, TargetHealth, SipTargetHash> targets_;
};

} // namespace SbcEngine
