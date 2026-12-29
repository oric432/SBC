#include "setup_actions.hpp"

#include <algorithm>
#include <chrono>
#include <expected>
#include <format>
#include <utility>
#include <pjsip/sip_transaction.h>
#include <pjsip_ua.h>

#include "sip/call/call_manager.hpp"
#include "sip/call/call_session.hpp"
#include "sip/registrar/binding_store.hpp"
#include "sip/router/extract_utils.hpp"
#include "sip/route_table/routes_store.hpp"
#include "sip/stack/inv_session.hpp"
#include "sip/stack/sdp.hpp"
#include "core/utils/log.hpp"

namespace SbcEngine {
namespace {
constexpr int kMinFinalErrorCode = 300;
constexpr int kTransportFailureCode = PJSIP_SC_SERVICE_UNAVAILABLE;

bool is_retryable_status(int status_code) {
    return status_code == PJSIP_SC_REQUEST_TIMEOUT || status_code == PJSIP_SC_INTERNAL_SERVER_ERROR ||
           status_code == PJSIP_SC_BAD_GATEWAY || status_code == PJSIP_SC_SERVICE_UNAVAILABLE ||
           status_code == PJSIP_SC_SERVER_TIMEOUT;
}

struct RouteEndpoint {
    std::string address_;
    int port_;
};

std::expected<RouteEndpoint, RouteResolution::Kind> resolve_target_endpoint(
    const CallSession& session,
    const BindingStore* bindings,
    const Protocols::SipRouteTarget& target) {
    if (target.kind == Protocols::SipRouteTargetKind::kRegistered) {
        const auto binding = bindings != nullptr
                                 ? bindings->find_preferred(target.address, std::chrono::steady_clock::now())
                                 : std::nullopt;
        if (!binding) {
            Log::sip()->warn(
                "[{}] registered route target {} has no active binding",
                session.call_id(),
                target.address);
            return std::unexpected(RouteResolution::Kind::kFailed);
        }
        // Use the observed registration endpoint so NATed clients remain reachable.
        return RouteEndpoint{.address_ = binding->source_address_, .port_ = binding->source_port_};
    }

    const auto& config = session.ctx()->config_;
    if (target.kind == Protocols::SipRouteTargetKind::kSip && target.address == config.local_ip_ &&
        std::cmp_equal(target.port, config.sip_port_)) {
        Log::sip()->warn(
            "[{}] route for {} points back at this SBC ({}:{}), loop detected",
            session.call_id(),
            session.request_uri(),
            target.address,
            target.port);
        return std::unexpected(RouteResolution::Kind::kLoop);
    }
    return RouteEndpoint{.address_ = target.address, .port_ = target.port};
}

const Protocols::SupportedCodec* validate_required_codec(const CallSession& session, std::string_view name) {
    const auto* supported = Protocols::find_supported_codec_by_name(name);
    if (supported == nullptr) {
        Log::sip()->warn(
            "[{}] route for {} requires unrecognized codec '{}'",
            session.call_id(),
            session.request_uri(),
            name);
        return nullptr;
    }
    const auto* caller_offer = Sdp::parse(session.pool(), session.caller_offer_sdp());
    const auto offered = Sdp::extract_all_audio_codecs(caller_offer);
    if (std::ranges::none_of(offered, [supported](const auto& codec) { return codec.name_ == supported->name_; })) {
        Log::sip()->warn(
            "[{}] caller's offer for {} doesn't include route-required codec '{}'",
            session.call_id(),
            session.request_uri(),
            supported->name_);
        return nullptr;
    }
    return supported;
}

std::string build_route_destination(
    const std::string& request_uri,
    const Protocols::SipRouteRewrite& rewrite,
    const RouteEndpoint& endpoint) {
    // The route target supplies the host and port, while rewrites apply to the dialed user.
    std::string user = extract_uri_user(request_uri);
    if (rewrite.strip_prefix && user.starts_with(*rewrite.strip_prefix)) {
        user.erase(0, rewrite.strip_prefix->size());
    }
    if (rewrite.add_prefix) {
        user.insert(0, *rewrite.add_prefix);
    }
    return user.empty() ? std::format("sip:{}:{}", endpoint.address_, endpoint.port_)
                        : std::format("sip:{}@{}:{}", user, endpoint.address_, endpoint.port_);
}

void finish_exchange(CallSession& session, ExchangeOutcome outcome) {
    if (outcome == ExchangeOutcome::kPending) {
        return;
    }
    session.release_exchange();
    session.outbound_attempt_timer().cancel();
    session.setup_sm().process_event(Setup::ExchangeFinished{outcome});
}
} // namespace

void SetupActions::begin_setup() {
    session_.report_call_started();
    // Acknowledge the INVITE before routing to suppress retransmissions on unreliable transports.
    if (!Inv::answer_request(session_.inv_caller(), session_.current_rdata(), PJSIP_SC_TRYING)) {
        Log::sip()->warn("[{}] initial 100 Trying failed", session_.call_id());
    }
    const std::string source_address = extract_source_address(session_.current_rdata());
    const auto source_aor =
        stores_.bindings_ != nullptr
            ? stores_.bindings_->find_aor_by_source_address(source_address, std::chrono::steady_clock::now())
            : std::nullopt;
    std::optional<std::string> source_user;
    if (source_aor) {
        source_user = extract_user_from_aor(source_aor.value());
    }
    auto decision = stores_.routes_ != nullptr ? stores_.routes_->decide(
                                                     RouteQuery{
                                                         .destination_ = extract_uri_user(session_.request_uri()),
                                                         .source_address_ = source_address,
                                                         .source_user_ = source_user,
                                                     })
                                               : RouteDecision{};
    // Keep the same rule across target retries even if the routing snapshot is replaced.
    selected_route_ = decision.kind_ == RouteDecision::Kind::kRoute ? std::move(decision.rule_) : std::nullopt;
    attempted_targets_.clear();
}

RouteResolution SetupActions::resolve_route(std::size_t candidate_index) {
    const std::string& request_uri = session_.request_uri();

    if (!selected_route_) {
        Log::sip()->warn("[{}] route policy rejected {}", session_.call_id(), request_uri);
        return {.kind_ = RouteResolution::Kind::kRejected, .attempt_ = {}};
    }

    const auto& route = *selected_route_;

    if (route.targets.empty()) {
        Log::sip()->warn("[{}] route for {} has no target", session_.call_id(), request_uri);
        return {.kind_ = RouteResolution::Kind::kFailed, .attempt_ = {}};
    }
    std::optional<std::size_t> first_remaining;
    std::optional<std::size_t> selected;
    for (std::size_t index = 0; index < route.targets.size(); ++index) {
        if (std::ranges::contains(attempted_targets_, index)) {
            continue;
        }
        if (!first_remaining) {
            first_remaining = index;
        }
        const auto& candidate = route.targets.at(index);
        const auto health = candidate.kind == Protocols::SipRouteTargetKind::kSip && health_lookup_
                                ? health_lookup_({.address_ = candidate.address, .port_ = candidate.port})
                                : std::nullopt;
        if (!health || health->state_ != TargetHealthState::kDown) {
            selected = index;
            break;
        }
    }
    if (!selected) {
        selected = first_remaining;
    }
    if (!selected || candidate_index >= route.targets.size()) {
        Log::sip()->warn("[{}] route for {} has no remaining target", session_.call_id(), request_uri);
        return {.kind_ = RouteResolution::Kind::kFailed, .attempt_ = {}};
    }
    attempted_targets_.push_back(*selected);
    const auto& target = route.targets.at(*selected);
    const bool has_successor = attempted_targets_.size() < route.targets.size();

    const auto endpoint = resolve_target_endpoint(session_, stores_.bindings_, target);
    if (!endpoint) {
        return {.kind_ = endpoint.error(), .attempt_ = {}, .try_next_candidate_ = has_successor};
    }

    const auto* required_codec = target.codec ? validate_required_codec(session_, *target.codec) : nullptr;
    if (target.codec && required_codec == nullptr) {
        return {.kind_ = RouteResolution::Kind::kCodecMismatch, .attempt_ = {}, .try_next_candidate_ = has_successor};
    }

    auto destination = build_route_destination(request_uri, route.rewrite, *endpoint);
    Log::sip()->debug(
        "Found route for request uri {}, route target: {}:{}",
        request_uri,
        endpoint->address_,
        endpoint->port_);
    return {
        .kind_ = RouteResolution::Kind::kFound,
        .attempt_ =
            {
                .target_kind_ = target.kind,
                .timeout_ms_ = Protocols::effective_timeout(target),
                .destination_ = std::move(destination),
                .required_codec_ = required_codec != nullptr ? std::optional{*required_codec} : std::nullopt,
                // An attempt to a registered endpoint is terminal even when another target is listed.
                .failoverable_ = target.kind != Protocols::SipRouteTargetKind::kRegistered,
                .has_successor_ = has_successor,
            },
    };
}

void SetupActions::note_failure(std::string_view status, std::string reason) {
    if (failure_reason_.empty()) {
        failure_status_ = status;
        failure_reason_ = std::move(reason);
    }
}

void SetupActions::fail_setup(std::string reason) {
    const std::string& destination = session_.outbound_destination();
    Log::call()->warn(
        "[{}] setup failed: {}{}",
        session_.call_id(),
        reason,
        destination.empty() ? std::string{} : std::format(" (towards {})", destination));
    note_failure(Protocols::CallStatus::kFailed, std::move(reason));
}

void SetupActions::retry_failed_attempt(int status_code, std::string reason) {
    last_attempt_failure_ = AttemptFailure{.status_code_ = status_code, .reason_ = std::move(reason)};
    session_.discard_outbound_attempt();
    session_.setup_sm().process_event(Setup::ExchangeFinished{ExchangeOutcome::kRolledBack});
}

void SetupActions::terminate_failed_attempt(int status_code, std::string reason) {
    fail_setup(std::move(reason));
    session_.outbound_attempt_timer().cancel();
    if (session_.exchange() != nullptr) {
        session_.exchange()->reject(status_code);
        session_.release_exchange();
    }
    session_.setup_sm().process_event(Setup::ExchangeFinished{ExchangeOutcome::kFailed});
}

void SetupActions::route_failed() {
    if (last_attempt_failure_) {
        const AttemptFailure& failure = last_attempt_failure_.value();
        note_failure(Protocols::CallStatus::kFailed, failure.reason_);
        Inv::answer(session_.inv_caller(), failure.status_code_);
        return;
    }
    note_failure(
        Protocols::CallStatus::kNoRouteAvailable,
        std::format("no route available for {}", session_.request_uri()));
    Inv::answer(session_.inv_caller(), PJSIP_SC_TEMPORARILY_UNAVAILABLE);
}
void SetupActions::route_rejected() {
    note_failure(Protocols::CallStatus::kFailed, std::format("route policy rejected {}", session_.request_uri()));
    Inv::answer(session_.inv_caller(), PJSIP_SC_FORBIDDEN);
}
void SetupActions::routing_loop_detected() {
    if (last_attempt_failure_) {
        route_failed();
        return;
    }
    note_failure(Protocols::CallStatus::kFailed, "routing loop detected");
    Inv::answer(session_.inv_caller(), PJSIP_SC_LOOP_DETECTED);
}
void SetupActions::codec_mismatch_detected() {
    if (last_attempt_failure_) {
        route_failed();
        return;
    }
    note_failure(Protocols::CallStatus::kFailed, "no codec in common with the route");
    Inv::answer(session_.inv_caller(), PJSIP_SC_NOT_ACCEPTABLE_HERE);
}
ExchangeOutcome SetupActions::start_exchange(const RouteAttempt& attempt) {
    last_attempt_failure_.reset();
    current_attempt_ = attempt;
    if (session_.inv_callee() != nullptr) {
        // Prevent delayed callbacks from the failed B-leg reaching this retry.
        session_.discard_outbound_attempt();
    }
    if (!session_.create_exchange(attempt.destination_, attempt.required_codec_)) {
        return ExchangeOutcome::kFailed;
    }
    if (!session_.outbound_attempt_timer().arm(std::chrono::milliseconds(attempt.timeout_ms_))) {
        caller_failure_status_code_ = PJSIP_SC_INTERNAL_SERVER_ERROR;
        note_failure(Protocols::CallStatus::kFailed, "outbound attempt timer scheduling failed");
        session_.release_exchange();
        return ExchangeOutcome::kFailed;
    }
    const auto outcome = session_.exchange()->start(session_.caller_offer_sdp());
    if (outcome == ExchangeOutcome::kRetryableTransportFailure) {
        last_attempt_failure_ =
            AttemptFailure{.status_code_ = kTransportFailureCode, .reason_ = "outbound INVITE send failed"};
        auto* inv = session_.inv_callee();
        session_.discard_outbound_attempt();
        if (inv != nullptr && inv->state != PJSIP_INV_STATE_DISCONNECTED) {
            pjsip_inv_terminate(inv, kTransportFailureCode, PJ_FALSE);
        }
    }
    else if (outcome != ExchangeOutcome::kPending) {
        session_.release_exchange();
        session_.outbound_attempt_timer().cancel();
    }
    return outcome;
}

bool SetupActions::is_current_outbound_attempt(std::uint64_t generation) const {
    return session_.outbound_attempt_timer().is_current(generation);
}

ExchangeOutcome SetupActions::abort_timed_out_attempt() {
    last_attempt_failure_ =
        AttemptFailure{.status_code_ = PJSIP_SC_REQUEST_TIMEOUT, .reason_ = "callee did not answer in time"};
    if (session_.exchange() != nullptr) {
        session_.exchange()->stop();
    }
    auto* inv = session_.inv_callee();
    if (inv != nullptr && inv->invite_tsx != nullptr && inv->invite_tsx->status_code < PJSIP_SC_TRYING) {
        // Keep the transaction alive for late responses while CANCEL is deferred.
        const auto status = pjsip_tsx_stop_retransmit(inv->invite_tsx);
        if (status != PJ_SUCCESS) {
            Log::sip()->warn("[{}] stopping timed-out INVITE retransmissions failed ({})", session_.call_id(), status);
        }
    }
    Inv::end_session(inv, PJSIP_SC_REQUEST_TIMEOUT);
    session_.discard_outbound_attempt();
    return ExchangeOutcome::kRolledBack;
}

void SetupActions::on_outbound_attempt_timeout(std::uint64_t generation) {
    session_.setup_sm().process_event(Setup::AttemptTimedOut{generation});
}

namespace {
// Mirror the callee's own bodiless provisional. PJSIP cannot carry SDP on a
// 180/181 (process_answer() excludes them from completing negotiation), so
// any other code the callee used still collapses to plain Ringing.
int mirrored_progress_code(int status_code) {
    return status_code == PJSIP_SC_PROGRESS ? PJSIP_SC_PROGRESS : PJSIP_SC_RINGING;
}
} // namespace

bool SetupActions::report_progress(int status_code, bool has_early_answer) {
    const pjmedia_sdp_session* early_sdp =
        has_early_answer && session_.exchange() != nullptr ? session_.exchange()->held_answer() : nullptr;
    const int code = early_sdp != nullptr ? PJSIP_SC_PROGRESS : mirrored_progress_code(status_code);
    if (!Inv::answer(session_.inv_caller(), code, early_sdp)) {
        if (early_sdp != nullptr) {
            Log::sip()->warn("[{}] failed to relay early media SDP to caller", session_.call_id());
        }
        return false;
    }
    if (early_sdp != nullptr) {
        session_.exchange()->mark_early_media_relayed();
    }
    session_.outbound_attempt_timer().cancel();
    last_relayed_status_code_ = code;
    return true;
}

bool SetupActions::is_new_progress(int status_code, bool has_early_answer) const {
    const bool has_unrelayed_early_answer =
        has_early_answer && (session_.exchange() == nullptr || !session_.exchange()->early_media_relayed());
    return has_unrelayed_early_answer || mirrored_progress_code(status_code) != last_relayed_status_code_;
}

bool SetupActions::cancel_call() {
    note_failure(Protocols::CallStatus::kFailed, "caller cancelled the call");
    if (session_.exchange() != nullptr) {
        session_.exchange()->stop();
        session_.release_exchange();
    }
    session_.outbound_attempt_timer().cancel();
    Inv::end_session(session_.inv_caller(), PJSIP_SC_REQUEST_TERMINATED);
    Inv::end_session(session_.inv_callee(), PJSIP_SC_REQUEST_TERMINATED);
    return session_.inv_callee() == nullptr || session_.inv_callee()->state == PJSIP_INV_STATE_DISCONNECTED;
}

void SetupActions::establish_call() {
    // The exchange has committed; the permanent lifecycle is now established.
    const auto caller_relay_port = session_.media_bridge()->leg_a_port();
    const auto callee_relay_port = session_.media_bridge()->leg_b_port();
    const auto caller_rtp = session_.media_bridge()->remote_leg_a();
    const auto callee_rtp = session_.media_bridge()->remote_leg_b();
    Log::call()->info(
        "[{}] established: {} -> {}",
        session_.call_id(),
        session_.caller_uri(),
        session_.outbound_destination());
    Log::call()->debug(
        "[{}] media: relay-only, caller {}<->{}, callee {}<->{}",
        session_.call_id(),
        caller_rtp ? std::format("{}:{}", caller_rtp->address().to_string(), caller_rtp->port()) : "unknown",
        caller_relay_port.value_or(0),
        callee_rtp ? std::format("{}:{}", callee_rtp->address().to_string(), callee_rtp->port()) : "unknown",
        callee_relay_port.value_or(0));
    session_.report_call_answered();
    if (const auto& replacement = session_.replacement_target()) {
        if (auto* replaced = session_.call_manager()->find_by_call_id(replacement->replaced_session_id_)) {
            session_.call_manager()->link_media_peers(session_, *replaced);
        }
        session_.call_manager()->queue_replaced_session(
            replacement->replaced_session_id_,
            replacement->matched_dialog_is_uac_);
    }
}

void SetupActions::terminate_call() {
    if (last_attempt_failure_) {
        note_failure(Protocols::CallStatus::kFailed, last_attempt_failure_->reason_);
    }
    else {
        note_failure(Protocols::CallStatus::kFailed, "call setup failed");
    }
    if (session_.exchange() != nullptr) {
        session_.exchange()->stop();
        session_.release_exchange();
    }
    session_.outbound_attempt_timer().cancel();
    Inv::end_session(session_.inv_caller(), caller_failure_status_code_);
    Inv::end_session(session_.inv_callee(), PJSIP_SC_REQUEST_TIMEOUT);
}

void SetupActions::cleanup() {
    session_.outbound_attempt_timer().cancel();
    session_.report_call_terminated(
        failure_status_,
        failure_reason_.empty() ? std::nullopt : std::optional<std::string>{failure_reason_});
    session_.media_bridge()->close();

    session_.call_manager()->schedule_remove(session_.call_id());
    Log::call()->trace("[{}] setup cleanup complete", session_.call_id());
}

void SetupActions::on_leg_state_changed(pjsip_inv_session* inv, pjsip_rx_data* rdata, pjsip_event_id_e source) {
    const Leg leg = session_.leg_for(inv);
    auto& setup = session_.setup_sm();
    // PJSIP reports local state changes synchronously during sends/termination.
    // Those operations inspect the send result and leg state before returning;
    // only independent incoming callbacks should drive another SM operation.
    if (setup.is_processing() || ((session_.exchange() != nullptr) && session_.exchange()->is_processing())) {
        return;
    }

    Inv::log_state_transition(session_.call_id(), leg, inv);

    switch (inv->state) {
    case PJSIP_INV_STATE_EARLY:
        if (leg == Leg::kCallee) {
            handle_early(rdata);
        }
        break;

    case PJSIP_INV_STATE_CONNECTING:
        // 200 OK from the callee (ACK auto-sent by PJSIP) → forward answer.
        if (leg == Leg::kCallee) {
            if (setup.is_cancelling()) {
                // A success raced with cancellation: end the now-accepted leg.
                setup.process_event(Setup::CancelRequested{});
            }
            else {
                if (session_.exchange() != nullptr) {
                    session_.outbound_attempt_timer().cancel();
                    finish_exchange(session_, session_.exchange()->receive_answer(extract_sdp(rdata)));
                }
            }
        }
        break;

    case PJSIP_INV_STATE_CONFIRMED:
        // ACK from the caller → dialog established.
        if (leg == Leg::kCaller && session_.exchange() != nullptr) {
            finish_exchange(session_, session_.exchange()->confirm());
        }
        break;

    case PJSIP_INV_STATE_DISCONNECTED:
        if (!setup.is_done()) {
            handle_disconnect(inv, source);
        }
        break;

    default: break;
    }
}

void SetupActions::handle_early(pjsip_rx_data* rdata) {
    // 180/183 from the callee → forward progress to the caller (see
    // report_progress()). Any SDP carried on it is the callee's early answer
    // (RFC 3262 S5); stage it now via the exchange so it's ready to relay --
    // both on this same provisional (issue #214) and, as a fallback, on the
    // final response once the exchange actually completes (issue #123).
    bool has_early_answer = false;
    if (session_.exchange() != nullptr) {
        const std::string early_sdp = extract_sdp(rdata);
        if (!early_sdp.empty()) {
            finish_exchange(session_, session_.exchange()->receive_early_answer(early_sdp));
            has_early_answer = session_.exchange() != nullptr && session_.exchange()->held_answer() != nullptr;
        }
    }
    session_.setup_sm().process_event(
        Setup::ProgressReceived{.status_code_ = extract_status_code(rdata), .has_early_answer_ = has_early_answer});
}

void SetupActions::handle_disconnect(pjsip_inv_session* inv, pjsip_event_id_e source) {
    auto& setup = session_.setup_sm();
    const Leg leg = session_.leg_for(inv);
    const int cause = static_cast<int>(inv->cause);

    if (setup.is_cancelling()) {
        if (leg == Leg::kCallee) {
            setup.process_event(Setup::CancellationCompleted{});
        }
        return;
    }
    if ((session_.exchange() != nullptr) && session_.exchange()->awaiting_confirmation()) {
        if (leg == Leg::kCaller && cause == PJSIP_SC_REQUEST_TIMEOUT) {
            fail_setup("caller never acknowledged the answer");
            finish_exchange(session_, session_.exchange()->confirmation_timeout());
        }
        else {
            setup.process_event(Setup::ExchangeFinished{ExchangeOutcome::kFailed});
        }
        return;
    }
    if (leg == Leg::kCallee) {
        handle_callee_disconnect(cause, source);
    }
    else {
        setup.process_event(Setup::CancelRequested{});
    }
}

void SetupActions::handle_callee_disconnect(int cause, pjsip_event_id_e source) {
    const bool can_retry = current_attempt_ && current_attempt_->failoverable_ && !session_.setup_sm().is_ringing();
    if (cause == PJSIP_SC_REQUEST_TIMEOUT) {
        const std::string reason = "callee did not answer in time";
        if (can_retry) {
            retry_failed_attempt(cause, reason);
            return;
        }
        terminate_failed_attempt(cause, reason);
        return;
    }
    const bool local_transport_failure = cause == kTransportFailureCode && source == PJSIP_EVENT_TRANSPORT_ERROR;
    if (cause >= kMinFinalErrorCode && !local_transport_failure) {
        const std::string reason = std::format("callee rejected the call with {}", cause);
        if (can_retry && is_retryable_status(cause)) {
            retry_failed_attempt(cause, reason);
            return;
        }
        terminate_failed_attempt(cause, reason);
        return;
    }
    const std::string reason = std::format("callee transport failure (cause {})", cause);
    Log::call()->warn("[{}] {}", session_.call_id(), reason);
    if (can_retry) {
        retry_failed_attempt(kTransportFailureCode, reason);
        return;
    }
    terminate_failed_attempt(kTransportFailureCode, reason);
}

} // namespace SbcEngine
