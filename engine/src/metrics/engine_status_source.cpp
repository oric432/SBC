#include "engine_status_source.hpp"

#include <algorithm>
#include <exception>
#include <random>
#include <string_view>
#include <utility>

#include "core/engine_version.hpp"

namespace SbcEngine {

Result<std::string> create_boot_id() {
    try {
        std::random_device random;
        constexpr std::string_view kHex = "0123456789abcdef";
        constexpr int kIdentityBytes = 16;
        constexpr unsigned int kHexMask = 15U;
        std::string identity;
        for (int index = 0; index < kIdentityBytes; ++index) {
            const auto value = random();
            identity += kHex.at((value >> 4U) & kHexMask);
            identity += kHex.at(value & kHexMask);
        }
        return identity;
    } catch (const std::exception&) {
        return std::unexpected(Error("failed to generate boot identity"));
    }
}

EngineStatusSource::EngineStatusSource(
    std::string engine_id,
    std::string boot_id,
    std::chrono::steady_clock::time_point startup,
    std::function<std::chrono::steady_clock::time_point()> now)
    : engine_id_(std::move(engine_id))
    , boot_id_(std::move(boot_id))
    , startup_(startup)
    , now_(std::move(now)) {}

std::string EngineStatusSource::boot_id() const {
    return boot_id_;
}

std::chrono::steady_clock::time_point EngineStatusSource::startup_time() const {
    return startup_;
}

void EngineStatusSource::set_ready(bool ready) {
    ready_.store(ready);
}

EngineSnapshot EngineStatusSource::snapshot() const {
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now_() - startup_).count();
    return {
        .engine_id_ = engine_id_,
        .boot_id_ = boot_id_,
        .version_ = std::string{kEngineVersion},
        .uptime_seconds_ = static_cast<std::uint64_t>(std::max(elapsed, decltype(elapsed){0})),
        .ready_ = ready_.load(),
    };
}

} // namespace SbcEngine
