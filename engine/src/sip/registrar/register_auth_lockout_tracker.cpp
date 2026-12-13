#include "register_auth_lockout_tracker.hpp"

#include <cstddef>
#include <tuple>

#include <boost/container_hash/hash.hpp>

namespace SbcEngine {

namespace {

constexpr auto kFailureWindow = std::chrono::seconds{60};
constexpr auto kLockoutDuration = std::chrono::minutes{5};
constexpr std::size_t kFailureLimit = 5;

} // namespace

std::size_t RegisterAuthLockoutTracker::FailureKeyHash::operator()(const FailureKey& key) const {
    return boost::hash_value(std::tie(key.source_ip_, key.username_));
}

void RegisterAuthLockoutTracker::record_failure(
    const std::string& source_ip,
    const std::string& username,
    std::chrono::steady_clock::time_point now) {
    auto& history = failures_[FailureKey{.source_ip_ = source_ip, .username_ = username}];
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
    }
}

bool RegisterAuthLockoutTracker::is_blocked(
    const std::string& source_ip,
    const std::string& username,
    std::chrono::steady_clock::time_point now) const {
    const auto entry = failures_.find(FailureKey{.source_ip_ = source_ip, .username_ = username});
    return entry != failures_.end() && now < entry->second.blocked_until_;
}

void RegisterAuthLockoutTracker::sweep(std::chrono::steady_clock::time_point now) {
    for (auto entry = failures_.begin(); entry != failures_.end();) {
        auto& history = entry->second;
        std::erase_if(history.timestamps_, [now](auto timestamp) { return now - timestamp >= kFailureWindow; });
        if (history.timestamps_.empty() && now >= history.blocked_until_) {
            entry = failures_.erase(entry);
        }
        else {
            ++entry;
        }
    }
}

} // namespace SbcEngine
