#pragma once

#include <pj/timer.h>
#include <pjsip/sip_endpoint.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace SbcEngine {

// Owns the deadline for the current outbound B-leg attempt.
class OutboundAttemptTimer {
public:
    using TimeoutCallback = std::function<void(std::uint64_t)>;

    OutboundAttemptTimer(pjsip_endpoint* endpoint, std::string call_id, TimeoutCallback timeout_callback);
    ~OutboundAttemptTimer();

    OutboundAttemptTimer(const OutboundAttemptTimer&) = delete;
    OutboundAttemptTimer& operator=(const OutboundAttemptTimer&) = delete;
    OutboundAttemptTimer(OutboundAttemptTimer&&) = delete;
    OutboundAttemptTimer& operator=(OutboundAttemptTimer&&) = delete;

    [[nodiscard]] std::optional<std::uint64_t> arm(std::chrono::milliseconds timeout);
    void cancel();
    [[nodiscard]] bool is_current(std::uint64_t generation) const;

private:
    friend struct CallSessionTestAccess;

    static void on_expiry(pj_timer_heap_t* heap, pj_timer_entry* entry);

    pjsip_endpoint* endpoint_;
    pj_timer_entry timer_{};
    std::optional<std::uint64_t> active_generation_;
    TimeoutCallback timeout_callback_;
    std::size_t timeout_count_ = 0;
    std::string call_id_;
    std::uint64_t generation_ = 0;
};

} // namespace SbcEngine
