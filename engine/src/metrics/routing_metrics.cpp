#include "routing_metrics.hpp"

namespace SbcEngine {

void RoutingMetrics::publish_applied_version(std::int64_t version) {
    const std::scoped_lock lock(mutex_);
    status_.route_snapshot_version_ = version;
}

RoutingSnapshot RoutingMetrics::snapshot() const {
    const std::scoped_lock lock(mutex_);
    return status_;
}

} // namespace SbcEngine
