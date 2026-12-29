#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <pjsip_ua.h>

#include "protocols/call_event.hpp"
#include "protocols/sip_routes.hpp"
#include "protocols/supported_codecs.hpp"
#include "sip/engine_stores.hpp"
#include "sip/route_health/target_health_tracker.hpp"
#include "sip/sm/i_setup_actions.hpp"

namespace SbcEngine {
class CallSession;

// Per-call protocol adapter for the generic setup lifecycle.
class SetupActions : public ISetupActions {
public:
    // Optional read-only health dependency; an absent lookup or result means unknown health.
    SetupActions(
        CallSession& session,
        const EngineStores& stores,
        std::function<std::optional<TargetHealth>(const SipTarget&)> health_lookup = {})
        : session_(session)
        , stores_(stores)
        , health_lookup_(std::move(health_lookup)) {}

    // Translate stack callbacks into logical setup/exchange operations.
    void on_leg_state_changed(pjsip_inv_session* inv, pjsip_rx_data* rdata, pjsip_event_id_e source);
    void begin_setup() override;
    RouteResolution resolve_route(std::size_t candidate_index = 0) override;
    void route_failed() override;
    void route_rejected() override;
    void routing_loop_detected() override;
    void codec_mismatch_detected() override;
    ExchangeOutcome start_exchange(const RouteAttempt& attempt) override;
    [[nodiscard]] bool is_current_outbound_attempt(std::uint64_t generation) const override;
    ExchangeOutcome abort_timed_out_attempt() override;
    bool report_progress(int status_code, bool has_early_answer) override;
    [[nodiscard]] bool is_new_progress(int status_code, bool has_early_answer) const override;
    bool cancel_call() override;
    void establish_call() override;
    void terminate_call() override;
    void cleanup() override;

    void on_outbound_attempt_timeout(std::uint64_t generation);

private:
    struct AttemptFailure {
        int status_code_ = 0;
        std::string reason_;
    };

    void handle_early(pjsip_rx_data* rdata);
    void handle_disconnect(pjsip_inv_session* inv, pjsip_event_id_e source);
    void handle_callee_disconnect(int cause, pjsip_event_id_e source);
    // Keeps only the first failure noted -- the specific cause a failing path
    // recorded, not the generic fallback terminate_call() adds afterward.
    void note_failure(std::string_view status, std::string reason);
    // Logs a setup failure that has no other log line, then records it like note_failure().
    void fail_setup(std::string reason);
    void retry_failed_attempt(int status_code, std::string reason);
    void terminate_failed_attempt(int status_code, std::string reason);
    CallSession& session_;
    EngineStores stores_;
    std::function<std::optional<TargetHealth>(const SipTarget&)> health_lookup_;
    // The status code report_progress() last actually sent the caller (post
    // callee-code mirroring), 0 before the first one -- lets is_new_progress()
    // tell a genuine status change from a retransmission (see #214).
    int last_relayed_status_code_ = 0;
    int caller_failure_status_code_ = PJSIP_SC_REQUEST_TIMEOUT;
    std::string_view failure_status_ = Protocols::CallStatus::kFailed;
    std::string failure_reason_;
    std::optional<Protocols::SipRouteRule> selected_route_;
    std::vector<std::size_t> selected_candidates_;
    std::optional<RouteAttempt> current_attempt_;
    std::optional<AttemptFailure> last_attempt_failure_;
};
} // namespace SbcEngine
