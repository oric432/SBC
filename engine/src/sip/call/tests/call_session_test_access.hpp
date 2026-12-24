#pragma once

#include <chrono>
#include <cstddef>
#include <optional>

#include "sip/call/call_session.hpp"
#include "sip/sm/setup_sm.hpp"

namespace SbcEngine {

struct CallSessionTestAccess {
    static void establish(CallSession& session) { session.setup_sm_.set_state_for_test_only<Setup::Established>(); }
    static void negotiate(CallSession& session) { session.setup_sm_.set_state_for_test_only<Setup::Negotiating>(); }

    static std::optional<std::chrono::steady_clock::time_point>& hold_started_at(CallSession& session) {
        return session.hold_started_at_;
    }

    static std::size_t outbound_attempt_timeout_count(const CallSession& session) {
        return session.outbound_attempt_timer_.timeout_count_;
    }
};

} // namespace SbcEngine
