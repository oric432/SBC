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
    const auto engine = status_source_.snapshot();
    const auto routing = routing_.snapshot();
    const auto calls = calls_.snapshot();
    const auto registrations = registrations_.snapshot();
    return {
        .engine_id = engine.engine_id_,
        .boot_id = engine.boot_id_,
        .version = engine.version_,
        .uptime_seconds = engine.uptime_seconds_,
        .state = engine.ready_ ? Protocols::EngineState::Ready : Protocols::EngineState::Starting,
        .route_snapshot_version = routing.route_snapshot_version_,
        .metrics =
            Protocols::EngineBusinessMetrics{
                .calls_active = calls.active_,
                .calls_peak = calls.peak_,
                .calls_total = calls.total_,
                .registered_users = registrations.registered_users_,
            },
    };
}

Result<std::string> Metrics::serialize_status() const {
    return serialize_envelope(make_envelope(snapshot()));
}

} // namespace SbcEngine
