#include "register_auth_lockout_tracker.hpp"

#include <algorithm>
#include <cstddef>

#include <boost/container_hash/hash.hpp>

namespace SbcEngine {

namespace {

constexpr auto kFailureWindow = std::chrono::seconds{60};

} // namespace

std::size_t RegisterAuthAccountKeyHash::operator()(const RegisterAuthAccountKey& key) const noexcept {
    std::size_t seed = 0;
    boost::hash_combine(seed, key.source_ip_);
    boost::hash_combine(seed, key.digest_username_);
    boost::hash_combine(seed, key.realm_);
    return seed;
}

template <typename Key, typename Hash>
RegisterAuthLockoutTracker<Key, Hash>::RegisterAuthLockoutTracker(RegisterAuthLockoutPolicy policy)
    : policy_(policy) {}

template <typename Key, typename Hash>
bool RegisterAuthLockoutTracker<Key, Hash>::record_failure(const Key& key, std::chrono::steady_clock::time_point now) {
    if (policy_.lockout_duration_ <= std::chrono::steady_clock::duration::zero()) {
        return false;
    }

    auto entry = failures_.find(key);
    if (entry == failures_.end()) {
        if (failures_.size() >= policy_.capacity_ && now >= next_capacity_sweep_) {
            sweep(now);
        }
        if (failures_.size() >= policy_.capacity_) {
            return false;
        }
        entry = failures_.try_emplace(key).first;
    }
    auto& history = entry->second;
    // Retries during a lockout leave its original deadline intact.
    if (now < history.blocked_until_) {
        return false;
    }

    std::erase_if(history.timestamps_, [now](auto timestamp) { return now - timestamp >= kFailureWindow; });
    history.timestamps_.push_back(now);
    if (history.timestamps_.size() >= policy_.failure_limit_) {
        // The next failure window starts fresh after the lockout expires.
        history.timestamps_.clear();
        history.blocked_until_ = now + policy_.lockout_duration_;
        next_capacity_sweep_ = std::min(next_capacity_sweep_, history.blocked_until_);
        return true;
    }
    return false;
}

template <typename Key, typename Hash>
bool RegisterAuthLockoutTracker<Key, Hash>::is_blocked(const Key& key, std::chrono::steady_clock::time_point now)
    const {
    const auto entry = failures_.find(key);
    return entry != failures_.end() && now < entry->second.blocked_until_;
}

template <typename Key, typename Hash>
void RegisterAuthLockoutTracker<Key, Hash>::clear(const Key& key) {
    if (failures_.erase(key) != 0) {
        next_capacity_sweep_ = std::chrono::steady_clock::time_point::min();
    }
}

template <typename Key, typename Hash>
void RegisterAuthLockoutTracker<Key, Hash>::sweep(std::chrono::steady_clock::time_point now) {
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
    next_capacity_sweep_ = failures_.size() >= policy_.capacity_ ? next_expiry : now;
}

template class RegisterAuthLockoutTracker<std::string>;
template class RegisterAuthLockoutTracker<RegisterAuthAccountKey, RegisterAuthAccountKeyHash>;

} // namespace SbcEngine
