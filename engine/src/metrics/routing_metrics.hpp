#pragma once

#include <cstdint>
#include <mutex>
#include <optional>

namespace SbcEngine {

struct RoutingStatus {
    std::optional<std::int64_t> route_snapshot_version_;
};

// Keeps the published applied version separate so status readers never access routing tables.
class RoutingMetrics {
public:
    void publish_applied_version(std::int64_t version);

    [[nodiscard]] RoutingStatus snapshot() const;

private:
    mutable std::mutex mutex_;
    RoutingStatus status_;
};

} // namespace SbcEngine
