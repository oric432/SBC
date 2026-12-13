#pragma once

#include <chrono>
#include <string>
#include <unordered_map>
#include <vector>

namespace SbcEngine {

// Tracks rolling REGISTER failures and fixed lockouts per source IP.
class RegisterAuthLockoutTracker {
public:
    void record_failure(const std::string& source_ip, std::chrono::steady_clock::time_point now);
    [[nodiscard]] bool is_blocked(const std::string& source_ip, std::chrono::steady_clock::time_point now) const;
    void sweep(std::chrono::steady_clock::time_point now);

private:
    struct FailureHistory {
        std::vector<std::chrono::steady_clock::time_point> timestamps_;
        std::chrono::steady_clock::time_point blocked_until_{std::chrono::steady_clock::time_point::min()};
    };

    std::unordered_map<std::string, FailureHistory> failures_;
    std::chrono::steady_clock::time_point next_capacity_sweep_{std::chrono::steady_clock::time_point::min()};
};

} // namespace SbcEngine
