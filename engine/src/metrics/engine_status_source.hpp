#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <string>

#include "protocols/control_plane_ws.hpp"
#include "sip/route_table/routes_store.hpp"

namespace SbcEngine {

Result<std::string> create_boot_id();

// Provides thread-safe status snapshots without exposing mutable engine state.
class EngineStatusSource {
public:
    EngineStatusSource(
        std::string engine_id,
        std::string boot_id,
        RoutesStore& routes,
        std::chrono::steady_clock::time_point startup,
        std::function<std::chrono::steady_clock::time_point()> now = std::chrono::steady_clock::now);

    [[nodiscard]] std::string boot_id() const;
    [[nodiscard]] std::chrono::steady_clock::time_point startup_time() const;

    void set_ready(bool ready);
    [[nodiscard]] Protocols::EngineStatus snapshot() const;

private:
    std::string engine_id_;
    std::string boot_id_;
    RoutesStore& routes_;
    std::chrono::steady_clock::time_point startup_;
    std::function<std::chrono::steady_clock::time_point()> now_;
    std::atomic<bool> ready_{false};
};

} // namespace SbcEngine
