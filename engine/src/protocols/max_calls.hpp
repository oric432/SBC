#pragma once

#include <optional>
#include <string_view>
#include <glaze/glaze.hpp>

namespace SbcEngine::Protocols {

struct MaxCalls {
    std::optional<int> value_;
};

struct MaxCallsObjectMetadata {
    static constexpr bool requires_key(std::string_view key, bool is_nullable) {
        return key != "max_calls" && !is_nullable;
    }

    static constexpr bool
    skip_if(const auto& /*field*/, std::string_view /*key*/, const glz::meta_context& /*context*/) {
        return false;
    }

    static constexpr bool
    skip_if(const MaxCalls& limit, std::string_view /*key*/, const glz::meta_context& /*context*/) {
        return !limit.value_.has_value();
    }
};

} // namespace SbcEngine::Protocols

template <>
struct glz::meta<SbcEngine::Protocols::MaxCalls> {
    static constexpr auto kRead = [](SbcEngine::Protocols::MaxCalls& limit, int value, glz::context& ctx) {
        // Omission means unlimited, so reject zero to avoid an ambiguous call policy.
        if (value < 1) {
            ctx.error = glz::error_code::constraint_violated;
            return;
        }
        limit.value_ = value;
    };

    // NOLINTNEXTLINE(readability-identifier-naming) -- Glaze metadata entry point.
    static constexpr auto value = glz::custom<kRead, &SbcEngine::Protocols::MaxCalls::value_>;
};
