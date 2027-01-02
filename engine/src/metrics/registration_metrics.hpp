#pragma once

#include <atomic>
#include <cstdint>

namespace SbcEngine {

struct RegistrationSnapshot {
    std::uint64_t registered_users_{};
};

// Publishes the SIP thread count so status readers never access thread-confined bindings.
class RegistrationMetrics {
public:
    void publish_registered_users(std::uint64_t count);
    [[nodiscard]] RegistrationSnapshot snapshot() const;

private:
    std::atomic<std::uint64_t> registered_users_{};
};

} // namespace SbcEngine
