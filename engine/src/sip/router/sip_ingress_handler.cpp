#include "sip_ingress_handler.hpp"

#include <algorithm>
#include <array>
#include <iterator>
#include <string_view>

#include "core/settings.hpp"
#include "core/utils/log.hpp"

namespace SbcEngine {

namespace {

constexpr unsigned kMaxRequestHeaders = 64;
constexpr auto kSourceLimitLogInterval = std::chrono::minutes{1};

void respond_to_invalid_request(pjsip_endpoint* endpoint, pjsip_rx_data* request, pjsip_status_code code) {
    // PJSIP requires a transport-populated received parameter and forbids responses to ACK.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access) — PJSIP receive-request callback
    const auto method = request->msg_info.msg->line.req.method.id;
    if (request->msg_info.via->recvd_param.slen == 0 || request->tp_info.transport == nullptr ||
        method == PJSIP_ACK_METHOD) {
        return;
    }
    const auto status = pjsip_endpt_respond_stateless(endpoint, request, code, nullptr, nullptr, nullptr);
    if (status != PJ_SUCCESS) {
        Log::sip()->warn("Failed to send SIP {} response ({})", static_cast<int>(code), status);
    }
}

bool validate_header_count(const pjsip_rx_data* request) {
    const auto& headers = request->msg_info.msg->hdr;
    unsigned count = 0;
    for (const auto* header = headers.next; header != &headers; header = header->next) {
        if (++count > kMaxRequestHeaders) {
            Log::sip()->warn("Dropping SIP request exceeding the {} parsed header limit", kMaxRequestHeaders);
            return false;
        }
    }
    return true;
}

bool validate_singleton_headers(const pjsip_rx_data* request) {
    constexpr std::array kSingletonNames{
        "Call-ID",
        "Content-Disposition",
        "Content-Length",
        "Content-Type",
        "CSeq",
        "Date",
        "Expires",
        "From",
        "Max-Forwards",
        "MIME-Version",
        "Min-Expires",
        "Organization",
        "Priority",
        "Reply-To",
        "Retry-After",
        "Server",
        "Subject",
        "Timestamp",
        "To",
        "User-Agent",
    };
    const auto* message = request->msg_info.msg;
    pj_str_t compact_subject{};
    pj_cstr(&compact_subject, "s");
    for (const auto* name : kSingletonNames) {
        pj_str_t long_name{};
        pj_cstr(&long_name, name);
        // PJSIP canonicalizes compact names for typed headers, while Subject is generic.
        const auto* short_name = std::string_view{name} == "Subject" ? &compact_subject : &long_name;
        const auto* first =
            static_cast<const pjsip_hdr*>(pjsip_msg_find_hdr_by_names(message, &long_name, short_name, nullptr));
        if (first != nullptr && first->next != &message->hdr &&
            pjsip_msg_find_hdr_by_names(message, &long_name, short_name, first->next) != nullptr) {
            Log::sip()->warn("Dropping SIP request with duplicate {} header", name);
            return false;
        }
    }
    return true;
}

bool validate_mandatory_headers(pjsip_endpoint* endpoint, pjsip_rx_data* request) {
    const auto& info = request->msg_info;
    const std::array missing_response_headers{
        info.via == nullptr ? "Via" : nullptr,
        info.from == nullptr ? "From" : nullptr,
        info.to == nullptr ? "To" : nullptr,
        info.cid == nullptr || info.cid->id.slen == 0 ? "Call-ID" : nullptr,
        info.cseq == nullptr ? "CSeq" : nullptr,
    };
    bool can_reply = true;
    for (const auto* header : missing_response_headers) {
        if (header != nullptr) {
            Log::sip()->warn("Rejecting SIP request missing {} header", header);
            can_reply = false;
        }
    }

    const bool usable_via = info.via != nullptr && info.via->transport.slen > 0 && info.via->sent_by.host.slen > 0;
    if (info.via != nullptr && !usable_via) {
        Log::sip()->warn("Rejecting SIP request with unusable Via header");
    }
    if (info.max_fwd != nullptr) {
        return can_reply && usable_via;
    }

    Log::sip()->warn("Rejecting SIP request missing Max-Forwards header");
    if (can_reply && usable_via) {
        respond_to_invalid_request(endpoint, request, PJSIP_SC_BAD_REQUEST);
    }
    return false;
}

bool validate_cseq(pjsip_endpoint* endpoint, pjsip_rx_data* request) {
    const auto& cseq = *request->msg_info.cseq;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access) — PJSIP receive-request callback
    const auto& method = request->msg_info.msg->line.req.method;
    if (pjsip_method_cmp(&cseq.method, &method) != 0) {
        Log::sip()->warn("Rejecting SIP request with CSeq method mismatch");
        respond_to_invalid_request(endpoint, request, PJSIP_SC_BAD_REQUEST);
        return false;
    }
    return true;
}

bool validate_request_uri(pjsip_endpoint* endpoint, pjsip_rx_data* request) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access) — PJSIP receive-request callback
    const auto* uri = request->msg_info.msg->line.req.uri;
    if (uri == nullptr) {
        Log::sip()->warn("Rejecting SIP request with missing Request-URI");
        respond_to_invalid_request(endpoint, request, PJSIP_SC_BAD_REQUEST);
        return false;
    }
    if (!PJSIP_URI_SCHEME_IS_SIP(uri) && !PJSIP_URI_SCHEME_IS_SIPS(uri)) {
        Log::sip()->warn("Rejecting SIP request with unsupported Request-URI scheme");
        respond_to_invalid_request(endpoint, request, PJSIP_SC_UNSUPPORTED_URI_SCHEME);
        return false;
    }

    const auto* sip_uri = static_cast<const pjsip_sip_uri*>(pjsip_uri_get_uri(uri));
    const auto& host = sip_uri->host;
    if (host.slen <= 0 || host.ptr == nullptr) {
        Log::sip()->warn("Rejecting SIP request with missing Request-URI host");
        respond_to_invalid_request(endpoint, request, PJSIP_SC_BAD_REQUEST);
        return false;
    }

    // PJSIP strips brackets from IPv6 references without checking the address.
    const std::string_view host_view(host.ptr, static_cast<std::size_t>(host.slen));
    pj_in6_addr address{};
    if (host_view.contains(':') && pj_inet_pton(pj_AF_INET6(), &host, &address) != PJ_SUCCESS) {
        Log::sip()->warn("Rejecting SIP request with malformed Request-URI IPv6 address");
        respond_to_invalid_request(endpoint, request, PJSIP_SC_BAD_REQUEST);
        return false;
    }
    return true;
}

bool validate_max_forwards(pjsip_endpoint* endpoint, pjsip_rx_data* request) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access) — PJSIP receive-request callback
    const auto method = request->msg_info.msg->line.req.method.id;
    if (request->msg_info.max_fwd->ivalue != 0 || method == PJSIP_OPTIONS_METHOD) {
        return true;
    }

    Log::sip()->warn("Rejecting SIP request with exhausted Max-Forwards");
    respond_to_invalid_request(endpoint, request, PJSIP_SC_TOO_MANY_HOPS);
    return false;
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
    , next_source_limit_log_(std::chrono::steady_clock::now() + kSourceLimitLogInterval) {}

bool SipIngressHandler::validate_request(pjsip_rx_data* request) const {
    return validate_header_count(request) && validate_singleton_headers(request) &&
           validate_mandatory_headers(endpoint_, request) && validate_cseq(endpoint_, request) &&
           validate_request_uri(endpoint_, request) && validate_max_forwards(endpoint_, request);
}

pj_bool_t SipIngressHandler::on_rx_request(pjsip_rx_data* request) {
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

void SipIngressHandler::log_source_limit_counts() {
    const auto now = std::chrono::steady_clock::now();
    if (now < next_source_limit_log_) {
        return;
    }
    next_source_limit_log_ = now + kSourceLimitLogInterval;
    if (throttled_requests_ != 0 || dropped_requests_ != 0) {
        Log::sip()->warn("SIP source limits: throttled={}, dropped={}", throttled_requests_, dropped_requests_);
        throttled_requests_ = 0;
        dropped_requests_ = 0;
    }
}

} // namespace SbcEngine
