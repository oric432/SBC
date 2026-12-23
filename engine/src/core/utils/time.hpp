#pragma once

#include <chrono>
#include <format>
#include <string>

namespace SbcEngine {

inline std::string iso8601_now() {
    return std::format("{:%FT%TZ}", std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now()));
}

} // namespace SbcEngine

