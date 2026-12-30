#pragma once

#include <cstdint>
#include <mutex>

namespace SbcEngine {

struct CallSnapshot {
    std::uint64_t active_{};
    std::uint64_t peak_{};
    std::uint64_t total_{};
};

class CallMetrics {
public:
    void session_created();
    void session_removed();
    [[nodiscard]] CallSnapshot snapshot() const;

private:
    mutable std::mutex mutex_;
    std::uint64_t active_{};
    std::uint64_t peak_{};
    std::uint64_t total_{};
};

} // namespace SbcEngine
