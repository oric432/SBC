#pragma once

#include "engine_status_source.hpp"

namespace SbcEngine {

class Metrics {
public:
    Metrics(
        std::string engine_id,
        std::string boot_id,
        RoutesStore& routes,
        std::chrono::steady_clock::time_point startup,
        std::function<std::chrono::steady_clock::time_point()> now = std::chrono::steady_clock::now);

    void set_ready(bool ready);
    [[nodiscard]] Protocols::EngineStatus snapshot() const;

private:
    EngineStatusSource status_source_;
};

} // namespace SbcEngine
