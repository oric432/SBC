#pragma once

#include <chrono>
#include <cstdint>

#include <pjsip.h>

#include "sip/ingress/source_rate_limiter.hpp"

namespace SbcEngine {

struct SipSourceRateLimitSettings;
class MessageRouter;

// Validates and rate-limits SIP requests before transaction dispatch.
class SipIngressHandler {
public:
    SipIngressHandler(pjsip_endpoint* endpoint, const SipSourceRateLimitSettings& settings);

    // PJ_TRUE consumes the request. PJ_FALSE lets PJSIP continue dispatching it.
    [[nodiscard]] pj_bool_t on_rx_request(pjsip_rx_data* request, const MessageRouter* router = nullptr);
    // Poll from the SIP event loop so pending counts are reported even when traffic stops.
    void log_source_limit_counts();

private:
    [[nodiscard]] bool validate_request(pjsip_rx_data* request) const;
    [[nodiscard]] pj_bool_t apply_source_limit(pjsip_rx_data* request);

    pjsip_endpoint* endpoint_;

    SourceRateLimiter source_limiter_;
    int retry_after_s_;
    std::uint64_t throttled_requests_ = 0;
    std::uint64_t dropped_requests_ = 0;
    std::chrono::steady_clock::time_point next_source_limit_log_;
};

} // namespace SbcEngine
