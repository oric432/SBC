#pragma once

#include <expected>
#include <string_view>

#include <pjsip.h>

namespace SbcEngine {

struct ValidationError {
    pjsip_status_code code_;
    std::string_view message_;
};

std::expected<void, ValidationError> validate_header_count(const pjsip_rx_data* request);
std::expected<void, ValidationError> validate_singleton_headers(const pjsip_rx_data* request);
std::expected<void, ValidationError> validate_mandatory_headers(const pjsip_rx_data* request);
std::expected<void, ValidationError> validate_cseq(const pjsip_rx_data* request);
std::expected<void, ValidationError> validate_request_uri(const pjsip_rx_data* request);
std::expected<void, ValidationError> validate_max_forwards(const pjsip_rx_data* request);

} // namespace SbcEngine
