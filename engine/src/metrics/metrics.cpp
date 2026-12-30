#include "metrics.hpp"

#include <utility>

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
    return status;
}

} // namespace SbcEngine
