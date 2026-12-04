#pragma once

#include <chrono>
#include <cstdint>

#include <pjsip.h>

#include "sip/router/source_rate_limiter.hpp"

namespace SbcEngine {

struct SipSourceRateLimitSettings;

// Enforces per-source SIP limits on the SIP thread before rejected requests can create transactions.
class SipIngressHandler {
public:
    explicit SipIngressHandler(const SipSourceRateLimitSettings& settings);

    // PJ_TRUE consumes the request. PJ_FALSE lets PJSIP continue dispatching it.
    [[nodiscard]] pj_bool_t on_rx_request(pjsip_endpoint* endpoint, pjsip_rx_data* request);
    // Poll from the SIP event loop so pending counts are reported even when traffic stops.
    void log_source_limit_counts();

private:
    SourceRateLimiter source_limiter_;
    int retry_after_s_;
    std::uint64_t throttled_requests_ = 0;
    std::uint64_t dropped_requests_ = 0;
    std::chrono::steady_clock::time_point next_source_limit_log_;
};

} // namespace SbcEngine
