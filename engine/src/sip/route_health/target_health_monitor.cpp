#include "target_health_monitor.hpp"

#include <algorithm>
#include <string_view>
#include <utility>

#include "core/utils/log.hpp"

namespace SbcEngine {

namespace {

constexpr std::size_t kMaxProbesPerPoll = 64;

std::string_view health_name(TargetHealthState state) {
    switch (state) {
    case TargetHealthState::kUnknown: return "unknown";
    case TargetHealthState::kUp: return "up";
    case TargetHealthState::kDown: return "down";
    }
    return "unknown";
}

} // namespace

TargetHealthMonitor::TargetHealthMonitor(
    RoutesStore& routes,
    std::function<void(const SipTarget&, std::function<void(bool)>)> send,
    const SipHealthProbeSettings& settings,
    std::function<std::chrono::steady_clock::time_point()> now)
    : routes_(routes)
    , send_(std::move(send))
    , interval_(
          std::chrono::seconds{
              settings.interval_s > 0 ? settings.interval_s : SettingsDefaults::kHealthProbeIntervalSeconds})
    , now_(std::move(now))
    , tracker_(settings) {}

void TargetHealthMonitor::synchronize(std::chrono::steady_clock::time_point now) {
    auto snapshot = routes_.sip_targets_snapshot(snapshot_.generation_);
    if (!snapshot) {
        return;
    }
    std::erase_if(due_, [&](const auto& entry) {
        const auto retained = snapshot->targets_.find(entry.first);
        if (retained != snapshot->targets_.end() && retained->second == snapshot_.targets_.at(entry.first)) {
            return false;
        }
        tracker_.remove_target(entry.first);
        if (const auto pending = pending_.find(entry.first); pending != pending_.end()) {
            pending->second = false;
        }
        return true;
    });

    const auto spacing =
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(interval_) /
        static_cast<std::chrono::steady_clock::rep>(std::max(std::size_t{1}, snapshot->targets_.size()));
    auto deadline = now + spacing;
    for (const auto& [target, generation] : snapshot->targets_) {
        if (tracker_.discover_target(target)) {
            due_.emplace(target, deadline);
            deadline += spacing;
        }
    }
    snapshot_ = std::move(*snapshot);
}

void TargetHealthMonitor::poll() {
    if (stopped_) {
        return;
    }
    const auto now = now_();
    synchronize(now);
    for (std::size_t sent = 0; sent < kMaxProbesPerPoll; ++sent) {
        auto next = due_.end();
        for (auto entry = due_.begin(); entry != due_.end(); ++entry) {
            if (entry->second <= now && (next == due_.end() || entry->second < next->second) &&
                !pending_.contains(entry->first)) {
                next = entry;
            }
        }
        if (next == due_.end()) {
            return;
        }

        const auto target = next->first;
        next->second = now + interval_;
        pending_.emplace(target, true);
        send_(target, [this, target](bool success) { complete(target, success); });
    }
}

void TargetHealthMonitor::complete(const SipTarget& target, bool success) {
    if (stopped_) {
        return;
    }
    synchronize(now_());
    const auto pending = pending_.extract(target);
    if (pending.empty() || !pending.mapped()) {
        return;
    }
    const auto before = tracker_.health(target);
    if (!before || !tracker_.record_probe_result(target, success)) {
        return;
    }
    const auto after = tracker_.health(target);
    if (after && after->state_ != before->state_) {
        Log::sip()->info(
            "SIP target {}:{} health {} -> {}",
            target.address_,
            target.port_,
            health_name(before->state_),
            health_name(after->state_));
    }
}

void TargetHealthMonitor::stop() {
    stopped_ = true;
    snapshot_ = {};
    due_.clear();
    pending_.clear();
    tracker_ = TargetHealthTracker{SipHealthProbeSettings{}};
}

std::optional<TargetHealth> TargetHealthMonitor::health(const SipTarget& target) const {
    return tracker_.health(target);
}

} // namespace SbcEngine
