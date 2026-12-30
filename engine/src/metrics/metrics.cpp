#include "metrics.hpp"

#include <utility>

namespace SbcEngine {

Metrics::Metrics(
    std::string engine_id,
    std::string boot_id,
    RoutesStore& routes,
    std::chrono::steady_clock::time_point startup,
    std::function<std::chrono::steady_clock::time_point()> now)
    : status_source_(std::move(engine_id), std::move(boot_id), routes, startup, std::move(now)) {}

void Metrics::set_ready(bool ready) {
    status_source_.set_ready(ready);
}

Protocols::EngineStatus Metrics::snapshot() const {
    return status_source_.snapshot();
}

} // namespace SbcEngine
