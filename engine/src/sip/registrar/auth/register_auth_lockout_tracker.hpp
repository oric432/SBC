#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace SbcEngine {

struct RegisterAuthLockoutPolicy {
    std::size_t failure_limit_;
    std::chrono::steady_clock::duration lockout_duration_;
    std::size_t capacity_;
};

struct RegisterAuthAccountKey {
    std::string source_ip_;
    std::string digest_username_;
    std::string realm_;

    bool operator==(const RegisterAuthAccountKey&) const = default;
};

struct RegisterAuthAccountKeyHash {
    std::size_t operator()(const RegisterAuthAccountKey& key) const noexcept;
};

template <typename Key, typename Hash = std::hash<Key>>
class RegisterAuthLockoutTracker {
public:
    explicit RegisterAuthLockoutTracker(RegisterAuthLockoutPolicy policy);

    // Returns true when this failure starts a new lockout.
    bool record_failure(const Key& key, std::chrono::steady_clock::time_point now);
    [[nodiscard]] bool is_blocked(const Key& key, std::chrono::steady_clock::time_point now) const;
    void clear(const Key& key);
    void sweep(std::chrono::steady_clock::time_point now);

private:
    struct FailureHistory {
        std::vector<std::chrono::steady_clock::time_point> timestamps_;
        std::chrono::steady_clock::time_point blocked_until_{std::chrono::steady_clock::time_point::min()};
    };

    RegisterAuthLockoutPolicy policy_;
    std::unordered_map<Key, FailureHistory, Hash> failures_;
    std::chrono::steady_clock::time_point next_capacity_sweep_{std::chrono::steady_clock::time_point::min()};
};

} // namespace SbcEngine
