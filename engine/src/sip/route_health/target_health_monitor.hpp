#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <unordered_map>

#include "sip/route_health/target_health_tracker.hpp"

namespace SbcEngine {

// Staggers SIP-thread probes for current route targets and must outlive their completion callbacks.
class TargetHealthMonitor {
public:
    TargetHealthMonitor(
        RoutesStore& routes,
        std::function<void(const SipTarget&, std::function<void(bool)>)> send,
        const SipHealthProbeSettings& settings,
        std::function<std::chrono::steady_clock::time_point()> now = std::chrono::steady_clock::now);
    ~TargetHealthMonitor() = default;

    TargetHealthMonitor(const TargetHealthMonitor&) = delete;
    TargetHealthMonitor& operator=(const TargetHealthMonitor&) = delete;
    TargetHealthMonitor(TargetHealthMonitor&&) = delete;
    TargetHealthMonitor& operator=(TargetHealthMonitor&&) = delete;

    void poll();
    void stop();
    [[nodiscard]] std::optional<TargetHealth> health(const SipTarget& target) const;

private:
    struct TargetSchedule {
        // Removed targets retain their outstanding slot until the old transaction completes.
        std::optional<std::uint64_t> generation_;
        std::chrono::steady_clock::time_point deadline_;
        std::optional<std::uint64_t> outstanding_generation_;
    };

    void synchronize(std::chrono::steady_clock::time_point now);
    void complete(const SipTarget& target, bool success);

    RoutesStore& routes_;
    std::function<void(const SipTarget&, std::function<void(bool)>)> send_;
    std::chrono::milliseconds interval_;
    std::function<std::chrono::steady_clock::time_point()> now_;
    std::uint64_t snapshot_generation_{};
    TargetHealthTracker tracker_;
    std::unordered_map<SipTarget, TargetSchedule, SipTargetHash> schedules_;
    bool stopped_ = false;
};

} // namespace SbcEngine
