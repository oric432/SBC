#include "registration_metrics.hpp"

namespace SbcEngine {

void RegistrationMetrics::publish_registered_users(std::uint64_t count) {
    registered_users_.store(count, std::memory_order_relaxed);
}

RegistrationSnapshot RegistrationMetrics::snapshot() const {
    return {.registered_users_ = registered_users_.load(std::memory_order_relaxed)};
}

} // namespace SbcEngine
