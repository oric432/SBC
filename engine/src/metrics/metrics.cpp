#include "metrics.hpp"

#include <utility>

#include "protocols/ws_serialization.hpp"

namespace SbcEngine {

Metrics::Metrics(
    std::string engine_id,
    std::string boot_id,
    std::chrono::steady_clock::time_point startup,
    std::function<std::chrono::steady_clock::time_point()> now)
    : status_source_(std::move(engine_id), std::move(boot_id), startup, std::move(now)) {}

void Metrics::set_ready(bool ready) {
    status_source_.set_ready(ready);
}

Protocols::EngineStatus Metrics::snapshot() const {
    auto status = status_source_.snapshot();
    status.route_snapshot_version = routing_.snapshot().route_snapshot_version_;
    const auto calls = calls_.snapshot();
    status.metrics = Protocols::EngineBusinessMetrics{
        .calls_active = calls.active_,
        .calls_peak = calls.peak_,
        .calls_total = calls.total_,
        .registered_users = registrations_.snapshot().registered_users_,
    };
    return status;
}

Result<std::string> Metrics::serialize_status() const {
    return serialize_envelope(make_envelope(snapshot()));
}

} // namespace SbcEngine
