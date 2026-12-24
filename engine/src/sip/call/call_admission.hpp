#pragma once

#include <optional>
#include <string>

#include "protocols/sip_routes.hpp"

namespace SbcEngine {

struct CallAdmission {
    std::optional<Protocols::SipRouteRule> selected_route_;
    std::optional<std::string> caller_aor_;
};

} // namespace SbcEngine

