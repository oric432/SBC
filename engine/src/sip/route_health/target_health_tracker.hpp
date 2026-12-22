#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <unordered_map>

#include "core/settings.hpp"
#include "sip/route_table/routes_store.hpp"

namespace SbcEngine {

inline constexpr auto kTargetProbeTimeout = std::chrono::milliseconds{SettingsDefaults::kHealthProbeTimeoutMs};

enum class TargetHealthState : std::uint8_t { kUnknown, kUp, kDown };

struct TargetHealth {
    TargetHealthState state_ = TargetHealthState::kUnknown;
    std::size_t consecutive_successes_{};
    std::size_t consecutive_failures_{};
};

struct TargetHealthTransition {
    TargetHealthState previous_;
    TargetHealthState current_;
};

// Owns probe history for discovered SIP endpoints and rejects results for untracked targets.
class TargetHealthTracker {
public:
    explicit TargetHealthTracker(const SipHealthProbeSettings& settings)
        : failure_threshold_(settings.effective_failure_threshold())
        , success_threshold_(settings.effective_success_threshold()) {}

    [[nodiscard]] bool discover_target(const SipTarget& target);
    void remove_target(const SipTarget& target);
    [[nodiscard]] std::optional<TargetHealthTransition> record_probe_result(const SipTarget& target, bool success);
    [[nodiscard]] std::optional<TargetHealth> health(const SipTarget& target) const;

private:
    std::size_t failure_threshold_;
    std::size_t success_threshold_;
    std::unordered_map<SipTarget, TargetHealth, SipTargetHash> targets_;
};

} // namespace SbcEngine
