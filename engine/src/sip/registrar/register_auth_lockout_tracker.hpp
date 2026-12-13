#pragma once

#include <chrono>
#include <cstddef>
#include <string>
#include <unordered_map>
#include <vector>

namespace SbcEngine {

// Tracks rolling REGISTER failures and fixed lockouts per source IP and username.
class RegisterAuthLockoutTracker {
public:
    void record_failure(
        const std::string& source_ip,
        const std::string& username,
        std::chrono::steady_clock::time_point now);
    [[nodiscard]] bool is_blocked(
        const std::string& source_ip,
        const std::string& username,
        std::chrono::steady_clock::time_point now) const;
    void sweep(std::chrono::steady_clock::time_point now);

private:
    struct FailureKey {
        std::string source_ip_;
        std::string username_;

        bool operator==(const FailureKey&) const = default;
    };

    struct FailureKeyHash {
        std::size_t operator()(const FailureKey& key) const;
    };

    struct FailureHistory {
        std::vector<std::chrono::steady_clock::time_point> timestamps_;
        std::chrono::steady_clock::time_point blocked_until_{std::chrono::steady_clock::time_point::min()};
    };

    std::unordered_map<FailureKey, FailureHistory, FailureKeyHash> failures_;
};

} // namespace SbcEngine
