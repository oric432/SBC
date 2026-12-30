#pragma once

#include <string>
#include <string_view>

#include "core/utils/error.hpp"
#include "protocols/ws_serialization.hpp"

namespace SbcEngine {

// A parsed, plaintext ws://host:port[/target] URL. No wss:// support -- TLS
// is out of scope for the whole engine today (PJLIB_WITH_SSL is off).
struct WsUrlParts {
    std::string host_;
    std::string port_;
    std::string target_;
};

Result<WsUrlParts> parse_ws_url(std::string_view url);

} // namespace SbcEngine
