#pragma once

#include "call_metrics.hpp"
#include "engine_status_source.hpp"
#include "routing_metrics.hpp"

namespace SbcEngine {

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
    [[nodiscard]] Protocols::EngineStatus snapshot() const;

private:
    EngineStatusSource status_source_;
    RoutingMetrics routing_;
    CallMetrics calls_;
};

} // namespace SbcEngine
