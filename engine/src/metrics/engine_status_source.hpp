#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>

#include "core/utils/error.hpp"

namespace SbcEngine {

struct EngineSnapshot {
    std::string engine_id_;
    std::string boot_id_;
    std::string version_;
    std::uint64_t uptime_seconds_{};
    bool ready_{};
};

Result<std::string> create_boot_id();

// Process identity and startup time stay fixed so reconnects preserve boot identity and uptime.
class EngineStatusSource {
public:
    EngineStatusSource(
        std::string engine_id,
        std::string boot_id,
        std::chrono::steady_clock::time_point startup,
        std::function<std::chrono::steady_clock::time_point()> now = std::chrono::steady_clock::now);

    [[nodiscard]] std::string boot_id() const;
    [[nodiscard]] std::chrono::steady_clock::time_point startup_time() const;

    void set_ready(bool ready);
    [[nodiscard]] EngineSnapshot snapshot() const;

private:
    std::string engine_id_;
    std::string boot_id_;
    std::chrono::steady_clock::time_point startup_;
    std::function<std::chrono::steady_clock::time_point()> now_;
    std::atomic<bool> ready_{false};
};

} // namespace SbcEngine
