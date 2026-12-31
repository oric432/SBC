#pragma once

#include "protocols/control_plane_ws.hpp"

#include "call_metrics.hpp"
#include "engine_status_source.hpp"
#include "routing_metrics.hpp"
#include "registration_metrics.hpp"

namespace SbcEngine {

// Owns component storage and must outlive borrowers; snapshots sample components independently.
class Metrics {
public:
    Metrics(
        std::string engine_id,
        std::string boot_id,
        std::chrono::steady_clock::time_point startup,
        std::function<std::chrono::steady_clock::time_point()> now = std::chrono::steady_clock::now);

    void set_ready(bool ready);
    [[nodiscard]] RoutingMetrics& routing() { return routing_; }
    [[nodiscard]] CallMetrics& calls() { return calls_; }
    [[nodiscard]] const CallMetrics& calls() const { return calls_; }
    [[nodiscard]] RegistrationMetrics& registrations() { return registrations_; }
    [[nodiscard]] const RegistrationMetrics& registrations() const { return registrations_; }
    [[nodiscard]] Protocols::EngineStatus snapshot() const;
    [[nodiscard]] Result<std::string> serialize_status() const;

private:
    EngineStatusSource status_source_;
    RoutingMetrics routing_;
    CallMetrics calls_;
    RegistrationMetrics registrations_;
};

} // namespace SbcEngine
