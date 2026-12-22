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
    auto snapshot = routes_.sip_targets_snapshot(snapshot_generation_);
    if (!snapshot) {
        return;
    }
    for (auto entry = schedules_.begin(); entry != schedules_.end();) {
        auto& schedule = entry->second;
        const auto retained = snapshot->targets_.find(entry->first);
        if (retained != snapshot->targets_.end() && retained->second == schedule.generation_) {
            ++entry;
            continue;
        }
        tracker_.remove_target(entry->first);
        if (schedule.outstanding_generation_) {
            schedule.generation_.reset();
            ++entry;
        }
        else {
            entry = schedules_.erase(entry);
        }
    }

    const auto spacing =
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(interval_) /
        static_cast<std::chrono::steady_clock::rep>(std::max(std::size_t{1}, snapshot->targets_.size()));
    auto deadline = now + spacing;
    for (const auto& [target, generation] : snapshot->targets_) {
        if (tracker_.discover_target(target)) {
            auto& schedule = schedules_[target];
            schedule.generation_ = generation;
            schedule.deadline_ = deadline;
            deadline += spacing;
        }
    }
    snapshot_generation_ = snapshot->generation_;
}

void TargetHealthMonitor::poll() {
    if (stopped_) {
        return;
    }
    const auto now = now_();
    synchronize(now);
    for (std::size_t sent = 0; sent < kMaxProbesPerPoll; ++sent) {
        auto next = schedules_.end();
        for (auto entry = schedules_.begin(); entry != schedules_.end(); ++entry) {
            const auto& schedule = entry->second;
            if (schedule.generation_ && !schedule.outstanding_generation_ && schedule.deadline_ <= now &&
                (next == schedules_.end() || schedule.deadline_ < next->second.deadline_)) {
                next = entry;
            }
        }
        if (next == schedules_.end()) {
            return;
        }

        const auto target = next->first;
        next->second.deadline_ = now + interval_;
        next->second.outstanding_generation_ = next->second.generation_;
        send_(target, [this, target](bool success) { complete(target, success); });
    }
}

void TargetHealthMonitor::complete(const SipTarget& target, bool success) {
    if (stopped_) {
        return;
    }
    synchronize(now_());
    const auto entry = schedules_.find(target);
    if (entry == schedules_.end() || !entry->second.outstanding_generation_) {
        return;
    }
    auto& schedule = entry->second;
    const auto outstanding = std::exchange(schedule.outstanding_generation_, std::nullopt);
    if (!schedule.generation_) {
        schedules_.erase(entry);
        return;
    }
    if (outstanding != schedule.generation_) {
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
    snapshot_generation_ = 0;
    schedules_.clear();
    tracker_ = TargetHealthTracker{SipHealthProbeSettings{}};
}

std::optional<TargetHealth> TargetHealthMonitor::health(const SipTarget& target) const {
    return tracker_.health(target);
}

} // namespace SbcEngine
