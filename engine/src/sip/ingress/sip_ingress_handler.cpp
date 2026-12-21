#include "sip_ingress_handler.hpp"

#include <algorithm>
#include <array>
#include <iterator>

#include "core/settings.hpp"
#include "core/utils/log.hpp"
#include "net/pj_status_error.hpp"
#include "sip/router/message_router.hpp"
#include "sip/ingress/sip_request_validation.hpp"

namespace SbcEngine {

namespace {

// Log the first rejection in each category for immediate diagnostics and summarize repeats at the interval boundary.
constexpr auto kIngressLogInterval = std::chrono::minutes{1};

pj_status_t respond_to_invalid_request(pjsip_endpoint* endpoint, pjsip_rx_data* request, pjsip_status_code code) {
    // PJSIP requires a transport-populated received parameter and forbids responses to ACK.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access) — PJSIP receive-request callback
    const auto method = request->msg_info.msg->line.req.method.id;
    if (request->msg_info.via->recvd_param.slen == 0 || request->tp_info.transport == nullptr ||
        method == PJSIP_ACK_METHOD) {
        return PJ_SUCCESS;
    }
    return pjsip_endpt_respond_stateless(endpoint, request, code, nullptr, nullptr, nullptr);
}

SourceRateLimiter::Limits source_limits_for(const SipSourceRateLimitMethodSettings& settings) {
    return {
        .burst_capacity_ = static_cast<std::size_t>(std::max(0, settings.burst_capacity)),
        .requests_per_second_ = settings.requests_per_second,
        .hard_burst_capacity_ = static_cast<std::size_t>(std::max(0, settings.hard_burst_capacity)),
    };
}

// Let PJSIP handle retransmissions of admitted requests without spending another rate-limit token.
bool has_server_transaction(const pjsip_rx_data* request) {
    pj_str_t key{};
    if (pjsip_tsx_create_key(request->tp_info.pool, &key, PJSIP_ROLE_UAS, &request->msg_info.cseq->method, request) !=
        PJ_SUCCESS) {
        return false;
    }

    // The stack dispatches transactions on the SIP thread, and this lookup only tests membership.
    const auto* transaction = pjsip_tsx_layer_find_tsx2(&key, PJ_FALSE);
    return transaction != nullptr && transaction->state < PJSIP_TSX_STATE_TERMINATED &&
           transaction->cseq == request->msg_info.cseq->cseq;
}

} // namespace

SipIngressHandler::SipIngressHandler(pjsip_endpoint* endpoint, const SipSourceRateLimitSettings& settings)
    : endpoint_(endpoint)
    , source_limiter_(
          SourceRateLimiter::Config{
              .invite_ = source_limits_for(settings.invite),
              .register_ = source_limits_for(settings.registration),
              .exempt_cidrs_ = settings.exempt_cidrs,
          })
    , retry_after_s_(std::max(0, settings.retry_after_s))
    , next_ingress_log_(std::chrono::steady_clock::now() + kIngressLogInterval) {}

bool SipIngressHandler::validate_request(pjsip_rx_data* request) {
    constexpr std::array kValidators{
        validate_message_size,
        validate_header_count,
        validate_singleton_headers,
        validate_mandatory_headers,
        validate_parse_errors,
        validate_cseq,
        validate_request_uri,
        validate_max_forwards,
    };
    return std::ranges::all_of(kValidators, [&](const auto validate) {
        const auto result = validate(request);
        if (result) {
            return true;
        }
        const auto& [code, message] = result.error();
        if (++rejected_requests_ == 1) {
            Log::sip()->warn("{}", message);
        }
        if (code != PJSIP_SC_NULL) {
            const auto status = respond_to_invalid_request(endpoint_, request, code);
            if (status != PJ_SUCCESS && ++failed_responses_ == 1) {
                Log::sip()->warn("Failed to send SIP {} response ({})", static_cast<int>(code), status);
            }
        }
        return false;
    });
}

pj_bool_t SipIngressHandler::on_rx_request(pjsip_rx_data* request, const MessageRouter* router) {
    if (router != nullptr && router->is_register_locked_out(request)) {
        return PJ_TRUE;
    }
    if (!validate_request(request)) {
        return PJ_TRUE;
    }
    return apply_source_limit(request);
}

pj_bool_t SipIngressHandler::apply_source_limit(pjsip_rx_data* request) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access) — PJSIP receive-request callback
    const auto method = request->msg_info.msg->line.req.method.id;
    if (method != PJSIP_INVITE_METHOD && method != PJSIP_REGISTER_METHOD) {
        return PJ_FALSE;
    }
    // The UA module validates the dialog tag after the transaction layer.
    if ((method == PJSIP_INVITE_METHOD && request->msg_info.to->tag.slen != 0) || has_server_transaction(request)) {
        return PJ_FALSE;
    }

    boost::system::error_code error;
    const auto source = boost::asio::ip::make_address(std::data(request->pkt_info.src_name), error);
    const auto method_class = method == PJSIP_INVITE_METHOD ? SourceRateLimiter::MethodClass::kInvite
                                                            : SourceRateLimiter::MethodClass::kRegister;
    const auto decision = error ? SourceRateLimiter::Decision::kDrop : source_limiter_.decide(source, method_class);
    switch (decision) {
    case SourceRateLimiter::Decision::kAllow: return PJ_FALSE;
    case SourceRateLimiter::Decision::kThrottle: {
        ++throttled_requests_;
        pjsip_hdr headers{};
        pj_list_init(&headers);
        pj_list_push_back(&headers, pjsip_retry_after_hdr_create(request->tp_info.pool, retry_after_s_));
        pjsip_endpt_respond_stateless(endpoint_, request, PJSIP_SC_SERVICE_UNAVAILABLE, nullptr, &headers, nullptr);
        return PJ_TRUE;
    }
    case SourceRateLimiter::Decision::kDrop: ++dropped_requests_; return PJ_TRUE;
    }
    return PJ_TRUE;
}

void SipIngressHandler::on_rx_dropped(const pjsip_tp_dropped_data& data) {
    if (data.status != PJ_EIGNORED && ++parser_drops_ == 1) {
        Log::sip()->warn(
            "Dropping SIP message rejected by PJSIP ({} bytes): {} ({})",
            data.len,
            pj_status_str(data.status),
            data.status);
    }
}

void SipIngressHandler::log_ingress_counts(std::chrono::steady_clock::time_point now) {
    if (now < next_ingress_log_) {
        return;
    }
    next_ingress_log_ = now + kIngressLogInterval;
    if (rejected_requests_ > 1 || parser_drops_ > 1 || failed_responses_ > 1) {
        Log::sip()->warn(
            "SIP ingress rejections: validation={}, parser={}, failed responses={}",
            rejected_requests_,
            parser_drops_,
            failed_responses_);
    }
    rejected_requests_ = 0;
    parser_drops_ = 0;
    failed_responses_ = 0;
    if (throttled_requests_ != 0 || dropped_requests_ != 0) {
        Log::sip()->warn("SIP source limits: throttled={}, dropped={}", throttled_requests_, dropped_requests_);
        throttled_requests_ = 0;
        dropped_requests_ = 0;
    }
}

} // namespace SbcEngine
