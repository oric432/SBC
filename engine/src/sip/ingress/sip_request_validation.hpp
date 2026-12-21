#pragma once

#include <expected>
#include <string>

#include <pjsip.h>

namespace SbcEngine {

struct ValidationError {
    pjsip_status_code code_;
    std::string message_;
};

using ValidationResult = std::expected<void, ValidationError>;

ValidationResult validate_message_size(const pjsip_rx_data* request);
ValidationResult validate_header_count(const pjsip_rx_data* request);
ValidationResult validate_singleton_headers(const pjsip_rx_data* request);
ValidationResult validate_mandatory_headers(const pjsip_rx_data* request);
ValidationResult validate_parse_errors(const pjsip_rx_data* request);
ValidationResult validate_cseq(const pjsip_rx_data* request);
ValidationResult validate_request_uri(const pjsip_rx_data* request);
ValidationResult validate_max_forwards(const pjsip_rx_data* request);

} // namespace SbcEngine
