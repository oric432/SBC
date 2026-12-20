#include "sip_ingress_handler.hpp"

#include <algorithm>
#include <array>
#include <expected>
#include <iterator>
#include <string_view>
#include <utility>

#include "core/settings.hpp"
#include "core/utils/log.hpp"
#include "sip/router/message_router.hpp"

namespace SbcEngine {

namespace {

constexpr unsigned kMaxRequestHeaders = 64;
constexpr auto kSourceLimitLogInterval = std::chrono::minutes{1};

struct ValidationError {
    pjsip_status_code code_;
    std::string_view message_;
};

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

std::expected<void, ValidationError> validate_header_count(const pjsip_rx_data* request) {
    const auto& headers = request->msg_info.msg->hdr;
    unsigned count = 0;
    for (const auto* header = headers.next; header != &headers; header = header->next) {
        if (++count > kMaxRequestHeaders) {
            return std::unexpected(
                ValidationError{
                    .code_ = PJSIP_SC_NULL,
                    .message_ = "Dropping SIP request exceeding the 64 parsed header limit",
                });
        }
    }
    return {};
}

std::expected<void, ValidationError> validate_singleton_headers(const pjsip_rx_data* request) {
    constexpr std::array kSingletonHeaders{
        std::pair{"Call-ID", "Dropping SIP request with duplicate Call-ID header"},
        std::pair{"Content-Disposition", "Dropping SIP request with duplicate Content-Disposition header"},
        std::pair{"Content-Length", "Dropping SIP request with duplicate Content-Length header"},
        std::pair{"Content-Type", "Dropping SIP request with duplicate Content-Type header"},
        std::pair{"CSeq", "Dropping SIP request with duplicate CSeq header"},
        std::pair{"Date", "Dropping SIP request with duplicate Date header"},
        std::pair{"Expires", "Dropping SIP request with duplicate Expires header"},
        std::pair{"From", "Dropping SIP request with duplicate From header"},
        std::pair{"Max-Forwards", "Dropping SIP request with duplicate Max-Forwards header"},
        std::pair{"MIME-Version", "Dropping SIP request with duplicate MIME-Version header"},
        std::pair{"Min-Expires", "Dropping SIP request with duplicate Min-Expires header"},
        std::pair{"Organization", "Dropping SIP request with duplicate Organization header"},
        std::pair{"Priority", "Dropping SIP request with duplicate Priority header"},
        std::pair{"Reply-To", "Dropping SIP request with duplicate Reply-To header"},
        std::pair{"Retry-After", "Dropping SIP request with duplicate Retry-After header"},
        std::pair{"Server", "Dropping SIP request with duplicate Server header"},
        std::pair{"Subject", "Dropping SIP request with duplicate Subject header"},
        std::pair{"Timestamp", "Dropping SIP request with duplicate Timestamp header"},
        std::pair{"To", "Dropping SIP request with duplicate To header"},
        std::pair{"User-Agent", "Dropping SIP request with duplicate User-Agent header"},
    };
    const auto* message = request->msg_info.msg;
    pj_str_t compact_subject{};
    pj_cstr(&compact_subject, "s");
    for (const auto& [name, diagnostic] : kSingletonHeaders) {
        pj_str_t long_name{};
        pj_cstr(&long_name, name);
        // PJSIP canonicalizes compact names for typed headers, while Subject is generic.
        const auto* short_name = std::string_view{name} == "Subject" ? &compact_subject : &long_name;
        const auto* first =
            static_cast<const pjsip_hdr*>(pjsip_msg_find_hdr_by_names(message, &long_name, short_name, nullptr));
        if (first != nullptr && first->next != &message->hdr &&
            pjsip_msg_find_hdr_by_names(message, &long_name, short_name, first->next) != nullptr) {
            return std::unexpected(
                ValidationError{
                    .code_ = PJSIP_SC_NULL,
                    .message_ = diagnostic,
                });
        }
    }
    return {};
}

std::expected<void, ValidationError> validate_mandatory_headers(const pjsip_rx_data* request) {
    const auto& info = request->msg_info;
    if (info.via == nullptr) {
        return std::unexpected(
            ValidationError{
                .code_ = PJSIP_SC_NULL,
                .message_ = "Rejecting SIP request missing Via header",
            });
    }
    const std::array missing_response_headers{
        info.from == nullptr ? "Rejecting SIP request missing From header" : nullptr,
        info.to == nullptr ? "Rejecting SIP request missing To header" : nullptr,
        info.cid == nullptr || info.cid->id.slen == 0 ? "Rejecting SIP request missing Call-ID header" : nullptr,
        info.cseq == nullptr ? "Rejecting SIP request missing CSeq header" : nullptr,
    };
    for (const auto* diagnostic : missing_response_headers) {
        if (diagnostic != nullptr) {
            return std::unexpected(
                ValidationError{
                    .code_ = PJSIP_SC_NULL,
                    .message_ = diagnostic,
                });
        }
    }

    if (info.via->transport.slen <= 0 || info.via->sent_by.host.slen <= 0) {
        return std::unexpected(
            ValidationError{
                .code_ = PJSIP_SC_NULL,
                .message_ = "Rejecting SIP request with unusable Via header",
            });
    }
    if (info.max_fwd == nullptr) {
        return std::unexpected(
            ValidationError{
                .code_ = PJSIP_SC_BAD_REQUEST,
                .message_ = "Rejecting SIP request missing Max-Forwards header",
            });
    }
    return {};
}

std::expected<void, ValidationError> validate_cseq(const pjsip_rx_data* request) {
    const auto& cseq = *request->msg_info.cseq;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access) — PJSIP receive-request callback
    const auto& method = request->msg_info.msg->line.req.method;
    if (pjsip_method_cmp(&cseq.method, &method) != 0) {
        return std::unexpected(
            ValidationError{
                .code_ = PJSIP_SC_BAD_REQUEST,
                .message_ = "Rejecting SIP request with CSeq method mismatch",
            });
    }
    return {};
}

std::expected<void, ValidationError> validate_request_uri(const pjsip_rx_data* request) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access) — PJSIP receive-request callback
    const auto* uri = request->msg_info.msg->line.req.uri;
    if (uri == nullptr) {
        return std::unexpected(
            ValidationError{
                .code_ = PJSIP_SC_BAD_REQUEST,
                .message_ = "Rejecting SIP request with missing Request-URI",
            });
    }
    if (!PJSIP_URI_SCHEME_IS_SIP(uri) && !PJSIP_URI_SCHEME_IS_SIPS(uri)) {
        return std::unexpected(
            ValidationError{
                .code_ = PJSIP_SC_UNSUPPORTED_URI_SCHEME,
                .message_ = "Rejecting SIP request with unsupported Request-URI scheme",
            });
    }

    const auto* sip_uri = static_cast<const pjsip_sip_uri*>(pjsip_uri_get_uri(uri));
    const auto& host = sip_uri->host;
    if (host.slen <= 0 || host.ptr == nullptr) {
        return std::unexpected(
            ValidationError{
                .code_ = PJSIP_SC_BAD_REQUEST,
                .message_ = "Rejecting SIP request with missing Request-URI host",
            });
    }

    // PJSIP strips brackets from IPv6 references without checking the address.
    const std::string_view host_view(host.ptr, static_cast<std::size_t>(host.slen));
    pj_in6_addr address{};
    if (host_view.contains(':') && pj_inet_pton(pj_AF_INET6(), &host, &address) != PJ_SUCCESS) {
        return std::unexpected(
            ValidationError{
                .code_ = PJSIP_SC_BAD_REQUEST,
                .message_ = "Rejecting SIP request with malformed Request-URI IPv6 address",
            });
    }
    return {};
}

std::expected<void, ValidationError> validate_max_forwards(const pjsip_rx_data* request) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access) — PJSIP receive-request callback
    const auto method = request->msg_info.msg->line.req.method.id;
    if (request->msg_info.max_fwd->ivalue != 0 || method == PJSIP_OPTIONS_METHOD) {
        return {};
    }

    return std::unexpected(
        ValidationError{
            .code_ = PJSIP_SC_TOO_MANY_HOPS,
            .message_ = "Rejecting SIP request with exhausted Max-Forwards",
        });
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
    constexpr std::array kValidators{
        validate_header_count,
        validate_singleton_headers,
        validate_mandatory_headers,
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
        Log::sip()->warn("{}", message);
        if (code != PJSIP_SC_NULL) {
            respond_to_invalid_request(endpoint_, request, code);
        }
        return false;
    });
}

pj_bool_t SipIngressHandler::on_rx_request(pjsip_rx_data* request, const MessageRouter* router) {
    if (!validate_request(request)) {
        return PJ_TRUE;
    }
    if (router != nullptr && router->is_register_locked_out(request)) {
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
