#pragma once

#include <chrono>
#include <functional>

#include "sip/route_table/target_health_tracker.hpp"

namespace SbcEngine {

// Schedules route probes on the SIP thread and must outlive their completion callbacks.
class TargetHealthMonitor {
public:
    TargetHealthMonitor(
        RoutesStore& routes,
        std::function<void(const SipTarget&, std::function<void(bool)>)> send,
        std::chrono::milliseconds interval = kTargetProbeInterval,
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
    void synchronize(std::chrono::steady_clock::time_point now);
    void complete(const SipTarget& target, bool success);

    RoutesStore& routes_;
    std::function<void(const SipTarget&, std::function<void(bool)>)> send_;
    std::chrono::milliseconds interval_;
    std::function<std::chrono::steady_clock::time_point()> now_;
    SipTargetsSnapshot snapshot_;
    TargetHealthTracker tracker_;
    std::unordered_map<SipTarget, std::chrono::steady_clock::time_point, SipTargetHash> due_;
    // Removed targets retain their outstanding slot until the old transaction completes.
    std::unordered_map<SipTarget, bool, SipTargetHash> pending_;
    bool stopped_ = false;
};

} // namespace SbcEngine
