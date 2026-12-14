#include "register_auth_lockout_tracker.hpp"

#include <algorithm>
#include <cstddef>

#include "core/utils/log.hpp"

namespace SbcEngine {

namespace {

constexpr auto kFailureWindow = std::chrono::seconds{60};
constexpr auto kLockoutDuration = std::chrono::minutes{5};
constexpr std::size_t kFailureLimit = 5;
constexpr std::size_t kMaxTrackedSources = 4096;

} // namespace

void RegisterAuthLockoutTracker::record_failure(
    const std::string& source_ip,
    std::chrono::steady_clock::time_point now) {
    auto entry = failures_.find(source_ip);
    if (entry == failures_.end()) {
        if (failures_.size() >= kMaxTrackedSources && now >= next_capacity_sweep_) {
            sweep(now);
        }
        if (failures_.size() >= kMaxTrackedSources) {
            return;
        }
        entry = failures_.try_emplace(source_ip).first;
    }
    auto& history = entry->second;
    // Retries during a lockout leave its original deadline intact.
    if (now < history.blocked_until_) {
        return;
    }

    std::erase_if(history.timestamps_, [now](auto timestamp) { return now - timestamp >= kFailureWindow; });
    history.timestamps_.push_back(now);
    if (history.timestamps_.size() >= kFailureLimit) {
        // The next failure window starts fresh after the lockout expires.
        history.timestamps_.clear();
        history.blocked_until_ = now + kLockoutDuration;
        Log::sip()->warn("REGISTER authentication lockout started for source IP {}", source_ip);
    }
}

bool RegisterAuthLockoutTracker::is_blocked(const std::string& source_ip, std::chrono::steady_clock::time_point now)
    const {
    const auto entry = failures_.find(source_ip);
    return entry != failures_.end() && now < entry->second.blocked_until_;
}

void RegisterAuthLockoutTracker::sweep(std::chrono::steady_clock::time_point now) {
    auto next_expiry = std::chrono::steady_clock::time_point::max();
    for (auto entry = failures_.begin(); entry != failures_.end();) {
        auto& history = entry->second;
        std::erase_if(history.timestamps_, [now](auto timestamp) { return now - timestamp >= kFailureWindow; });
        if (history.timestamps_.empty() && now >= history.blocked_until_) {
            entry = failures_.erase(entry);
        }
        else {
            const auto expires_at =
                history.timestamps_.empty() ? history.blocked_until_ : history.timestamps_.back() + kFailureWindow;
            next_expiry = std::min(next_expiry, expires_at);
            ++entry;
        }
    }
    // A full tracker cannot free a slot before its earliest history expires.
    next_capacity_sweep_ = failures_.size() >= kMaxTrackedSources ? next_expiry : now;
}

} // namespace SbcEngine
