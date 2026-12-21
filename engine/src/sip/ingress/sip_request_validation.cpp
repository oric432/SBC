#include "sip_request_validation.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <format>
#include <memory>
#include <ranges>
#include <string_view>
#include <utility>

#include <pj/except.h>

#include "sip/router/extract_utils.hpp"

namespace SbcEngine {

namespace {

constexpr int kMaxInboundMessageBytes = 1500;
constexpr unsigned kMaxRequestHeaders = 64;

bool is_valid_hostname(std::string_view host) {
    constexpr auto kIsAlpha = [](char character) {
        return (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z');
    };
    constexpr auto kIsLabelCharacter = [kIsAlpha](char character) {
        return kIsAlpha(character) || (character >= '0' && character <= '9') || character == '-';
    };
    if (host.ends_with('.')) {
        host.remove_suffix(1);
    }
    if (host.empty()) {
        return false;
    }

    for (const auto part : host | std::views::split('.')) {
        const std::string_view label(part);
        if (label.empty() || label.starts_with('-') || label.ends_with('-') ||
            !std::ranges::all_of(label, kIsLabelCharacter)) {
            return false;
        }
    }

    const auto last_dot = host.rfind('.');
    const auto top_label = host.substr(last_dot == std::string_view::npos ? 0 : last_dot + 1);
    return kIsAlpha(top_label.front());
}

} // namespace

ValidationResult validate_message_size(const pjsip_rx_data* request) {
    if (request->msg_info.len > kMaxInboundMessageBytes) {
        return std::unexpected(
            ValidationError{
                .code_ = PJSIP_SC_NULL,
                .message_ = std::format(
                    "Dropping SIP request exceeding the {}-byte limit ({} bytes)",
                    kMaxInboundMessageBytes,
                    request->msg_info.len),
            });
    }
    return {};
}

ValidationResult validate_header_count(const pjsip_rx_data* request) {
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

ValidationResult validate_singleton_headers(const pjsip_rx_data* request) {
    constexpr std::array kSingletonHeaders{
        std::pair{"Call-ID", "i"},
        std::pair{"Content-Disposition", ""},
        std::pair{"Content-Length", "l"},
        std::pair{"Content-Type", "c"},
        std::pair{"CSeq", ""},
        std::pair{"Date", ""},
        std::pair{"Expires", ""},
        std::pair{"From", "f"},
        std::pair{"Max-Forwards", ""},
        std::pair{"MIME-Version", ""},
        std::pair{"Min-Expires", ""},
        std::pair{"Organization", ""},
        std::pair{"Priority", ""},
        std::pair{"Reply-To", ""},
        std::pair{"Retry-After", ""},
        std::pair{"Server", ""},
        std::pair{"Subject", "s"},
        std::pair{"Timestamp", ""},
        std::pair{"To", "t"},
        std::pair{"User-Agent", ""},
    };
    const auto* message = request->msg_info.msg;
    for (const auto& [name, compact_name] : kSingletonHeaders) {
        pj_str_t long_name{};
        pj_cstr(&long_name, name);
        pj_str_t short_name{};
        pj_cstr(&short_name, compact_name);
        const auto* first =
            static_cast<const pjsip_hdr*>(pjsip_msg_find_hdr_by_names(message, &long_name, &short_name, nullptr));
        if (first != nullptr && first->next != &message->hdr &&
            pjsip_msg_find_hdr_by_names(message, &long_name, &short_name, first->next) != nullptr) {
            return std::unexpected(
                ValidationError{
                    .code_ = PJSIP_SC_NULL,
                    .message_ = std::format("Dropping SIP request with duplicate {} header", name),
                });
        }
    }
    return {};
}

ValidationResult validate_mandatory_headers(const pjsip_rx_data* request) {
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

ValidationResult validate_parse_errors(const pjsip_rx_data* request) {
    if (pj_list_empty(&request->msg_info.parse_err) == 0) {
        const auto& error = *request->msg_info.parse_err.next;
        const auto header_name = error.hname.slen > 0 && error.hname.ptr != nullptr
                                     ? std::string_view(error.hname.ptr, static_cast<std::size_t>(error.hname.slen))
                                     : std::string_view("unknown");
        return std::unexpected(
            ValidationError{
                .code_ = PJSIP_SC_BAD_REQUEST,
                .message_ = std::format(
                    "Rejecting SIP request with recovered parser errors: {} in header '{}' at line {}, column {}",
                    pj_exception_id_name(error.except_code),
                    header_name,
                    error.line,
                    error.col),
            });
    }
    return {};
}

ValidationResult validate_cseq(const pjsip_rx_data* request) {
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

ValidationResult validate_request_uri(const pjsip_rx_data* request) {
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

    const std::string_view host_view(host.ptr, static_cast<std::size_t>(host.slen));
    // PJSIP's parsed host points immediately after the opening bracket in the receive buffer.
    const bool bracketed = host.ptr[-1] == '['; // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    const bool is_ipv6 = bracketed || host_view.contains(':');
    pj_in6_addr ipv6_address{};
    if (is_ipv6 && pj_inet_pton(pj_AF_INET6(), &host, &ipv6_address) != PJ_SUCCESS) {
        return std::unexpected(
            ValidationError{
                .code_ = PJSIP_SC_BAD_REQUEST,
                .message_ = "Rejecting SIP request with malformed Request-URI IPv6 address",
            });
    }

    pj_in_addr ipv4_address{};
    const bool is_ipv4 =
        host_view.contains('.') && host_view.find_first_not_of("0123456789.") == std::string_view::npos;
    if (is_ipv4 && pj_inet_pton(pj_AF_INET(), &host, &ipv4_address) != PJ_SUCCESS) {
        return std::unexpected(
            ValidationError{
                .code_ = PJSIP_SC_BAD_REQUEST,
                .message_ = "Rejecting SIP request with malformed Request-URI IPv4 address",
            });
    }
    if (!is_ipv6 && !is_ipv4 && !is_valid_hostname(host_view)) {
        return std::unexpected(
            ValidationError{
                .code_ = PJSIP_SC_BAD_REQUEST,
                .message_ = "Rejecting SIP request with malformed Request-URI hostname",
            });
    }
    return {};
}

ValidationResult validate_max_forwards(const pjsip_rx_data* request) {
    constexpr unsigned kMaxForwards = 255;
    auto hops = request->msg_info.max_fwd->ivalue;
    // PJSIP can truncate the original decimal value when parsing this header.
    if (request->msg_info.msg_buf != nullptr && request->msg_info.len > 0) {
        const auto value = extract_raw_header_value(request, "Max-Forwards");
        const auto* end = std::to_address(value.cend());
        const auto [ptr, error] = std::from_chars(value.data(), end, hops);
        if (error != std::errc{} || ptr != end) {
            hops = kMaxForwards + 1;
        }
    }
    if (hops > kMaxForwards) {
        return std::unexpected(
            ValidationError{
                .code_ = PJSIP_SC_BAD_REQUEST,
                .message_ = "Rejecting SIP request with out-of-range Max-Forwards",
            });
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access) — PJSIP receive-request callback
    const auto method = request->msg_info.msg->line.req.method.id;
    if (hops != 0 || method == PJSIP_OPTIONS_METHOD) {
        return {};
    }

    return std::unexpected(
        ValidationError{
            .code_ = PJSIP_SC_TOO_MANY_HOPS,
            .message_ = "Rejecting SIP request with exhausted Max-Forwards",
        });
}

} // namespace SbcEngine
