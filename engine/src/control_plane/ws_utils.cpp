#include "ws_utils.hpp"

#include <utility>
#include <glaze/glaze.hpp>

namespace SbcEngine {

Result<WsUrlParts> parse_ws_url(std::string_view url) {
    constexpr std::string_view kScheme = "ws://";
    if (!url.starts_with(kScheme)) {
        return std::unexpected(Error("control-plane ws_url must start with \"ws://\": {}", std::string(url)));
    }

    const std::string_view rest = url.substr(kScheme.size());
    const auto slash_pos = rest.find('/');
    const std::string_view authority = slash_pos == std::string_view::npos ? rest : rest.substr(0, slash_pos);
    std::string target = slash_pos == std::string_view::npos ? "/" : std::string(rest.substr(slash_pos));

    const auto colon_pos = authority.find(':');
    if (colon_pos == std::string_view::npos) {
        return std::unexpected(Error("control-plane ws_url is missing a port: {}", std::string(url)));
    }

    return WsUrlParts{
        .host_ = std::string(authority.substr(0, colon_pos)),
        .port_ = std::string(authority.substr(colon_pos + 1)),
        .target_ = std::move(target),
    };
}

} // namespace SbcEngine
