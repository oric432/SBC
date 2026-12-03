#pragma once

#include <cstddef>
#include <memory>

#include "events.hpp"
#include "i_setup_actions.hpp"
#include "types.hpp"

namespace SbcEngine {

namespace Setup {
struct Idle {};
struct Routing {};
struct Negotiating {};
struct Ringing {};
struct Cancelling {};
struct Established {};
struct Failed {};
struct Done {};
} // namespace Setup

// Synchronous routing and cleanup decisions use SML's internal process queue.
// Exchange operations return a result before setup consumes it.
using SetupSelfFireQueue = Sml::back::process<
    Setup::RouteFound,
    Setup::RetryRoute,
    Setup::RouteFailed,
    Setup::RouteRejected,
    Setup::LoopDetected,
    Setup::CodecMismatch,
    Setup::ProgressRelayed,
    Setup::ExchangeFinished,
    Setup::CancellationCompleted,
    Setup::Cleanup>;

template <typename Context>
struct SetupSm {
    auto operator()() const {
        const auto candidate_index = std::make_shared<std::size_t>(0);
        const auto current_attempt_is_failoverable = std::make_shared<bool>(true);
        const auto resolve_candidate = [candidate_index,
                                        current_attempt_is_failoverable](Context& actions, SetupSelfFireQueue result) {
            const RouteResolution route = actions.resolve_route(*candidate_index);
            switch (route.kind_) {
            case RouteResolution::Kind::kFound:
                *current_attempt_is_failoverable = route.attempt_.failoverable_;
                result(Setup::RouteFound{route.attempt_});
                break;
            case RouteResolution::Kind::kFailed: result(Setup::RouteFailed{}); break;
            case RouteResolution::Kind::kRejected: result(Setup::RouteRejected{}); break;
            case RouteResolution::Kind::kLoop: result(Setup::LoopDetected{}); break;
            case RouteResolution::Kind::kCodecMismatch: result(Setup::CodecMismatch{}); break;
            }
        };
        const auto begin = [candidate_index, resolve_candidate](Context& actions, SetupSelfFireQueue result) {
            *candidate_index = 0;
            actions.begin_setup();
            resolve_candidate(actions, result);
        };
        const auto retry = [candidate_index, resolve_candidate](Context& actions, SetupSelfFireQueue result) {
            ++*candidate_index;
            resolve_candidate(actions, result);
        };
        const auto route_failed = [](Context& actions, SetupSelfFireQueue result) {
            actions.route_failed();
            actions.terminate_call();
            result(Setup::Cleanup{});
        };
        const auto route_rejected = [](Context& actions, SetupSelfFireQueue result) {
            actions.route_rejected();
            actions.terminate_call();
            result(Setup::Cleanup{});
        };
        const auto loop = [](Context& actions, SetupSelfFireQueue result) {
            actions.routing_loop_detected();
            actions.terminate_call();
            result(Setup::Cleanup{});
        };
        const auto codec_mismatch = [](Context& actions, SetupSelfFireQueue result) {
            actions.codec_mismatch_detected();
            actions.terminate_call();
            result(Setup::Cleanup{});
        };
        const auto start = [](Context& actions, const Setup::RouteFound& event, SetupSelfFireQueue result) {
            const auto outcome = actions.start_exchange(event.attempt_);
            if (outcome == ExchangeOutcome::kRetryableTransportFailure && event.attempt_.failoverable_ &&
                event.attempt_.has_successor_) {
                result(Setup::RetryRoute{});
            }
            else if (outcome == ExchangeOutcome::kRolledBack) {
                result(Setup::ExchangeFinished{ExchangeOutcome::kFailed});
            }
            else if (outcome != ExchangeOutcome::kPending) {
                result(Setup::ExchangeFinished{outcome});
            }
        };
        const auto first_progress =
            [](const Setup::ProgressReceived& event, Context& actions, SetupSelfFireQueue result) {
                if (actions.report_progress(event.status_code_, event.has_early_answer_)) {
                    result(Setup::ProgressRelayed{});
                }
            };
        const auto subsequent_progress = [](const Setup::ProgressReceived& event, Context& actions) {
            static_cast<void>(actions.report_progress(event.status_code_, event.has_early_answer_));
        };
        const auto current_attempt_timeout = [](const Setup::AttemptTimedOut& event, const Context& actions) {
            return actions.is_current_outbound_attempt(event.generation_);
        };
        const auto attempt_timed_out = [](Context& actions, SetupSelfFireQueue result) {
            result(Setup::ExchangeFinished{actions.abort_timed_out_attempt()});
        };
        // Guards the Ringing self-loop so a genuinely new provisional --
        // whether it's a 183+SDP arriving after an earlier bodiless 180
        // (issue #214) or just a bodiless status change (e.g. 180 then 183,
        // no SDP either time) -- still gets relayed, while a retransmitted
        // provisional (PJSIP_INV_STATE_EARLY refires on those too) doesn't
        // queue a duplicate one.
        const auto has_new_progress = [](const Setup::ProgressReceived& event, const Context& actions) {
            return actions.is_new_progress(event.status_code_, event.has_early_answer_);
        };
        const auto established = [](Context& actions) { actions.establish_call(); };
        const auto cancel = [](Context& actions, SetupSelfFireQueue result) {
            if (actions.cancel_call()) {
                result(Setup::CancellationCompleted{});
            }
        };
        const auto committed = [](const Setup::ExchangeFinished& event) {
            return event.outcome_ == ExchangeOutcome::kCommitted;
        };
        const auto rolled_back = [](const Setup::ExchangeFinished& event) {
            return event.outcome_ == ExchangeOutcome::kRolledBack;
        };
        const auto fatal = [](const Setup::ExchangeFinished& event) {
            return event.outcome_ == ExchangeOutcome::kFailed;
        };
        const auto transport_failure = [](const Setup::ExchangeFinished& event) {
            return event.outcome_ == ExchangeOutcome::kRetryableTransportFailure;
        };
        const auto retryable = [current_attempt_is_failoverable](const Setup::ExchangeFinished& event) {
            return event.outcome_ == ExchangeOutcome::kRolledBack && *current_attempt_is_failoverable;
        };
        const auto non_failoverable_rollback = [current_attempt_is_failoverable](const Setup::ExchangeFinished& event) {
            return event.outcome_ == ExchangeOutcome::kRolledBack && !*current_attempt_is_failoverable;
        };
        const auto retry_next_candidate = [](SetupSelfFireQueue result) { result(Setup::RetryRoute{}); };
        const auto failed = [](Context& actions, SetupSelfFireQueue result) {
            actions.terminate_call();
            result(Setup::Cleanup{});
        };
        const auto cancelled = [](SetupSelfFireQueue result) { result(Setup::Cleanup{}); };
        const auto cleanup = [](Context& actions) { actions.cleanup(); };

        using Sml::operator!;

        // clang-format off
        return Sml::make_transition_table(
             // Idle state
            *Sml::state<Setup::Idle>        + (Sml::event<Setup::Requested> / begin) = Sml::state<Setup::Routing>,

             // Routing state
             Sml::state<Setup::Routing>     + (Sml::event<Setup::RouteFound>    / start)          = Sml::state<Setup::Negotiating>,
             Sml::state<Setup::Routing>     + (Sml::event<Setup::RetryRoute>    / retry)          = Sml::state<Setup::Routing>,
             Sml::state<Setup::Routing>     + (Sml::event<Setup::CancelRequested> / cancel)        = Sml::state<Setup::Cancelling>,
             Sml::state<Setup::Routing>     + (Sml::event<Setup::RouteFailed>   / route_failed)   = Sml::state<Setup::Failed>,
             Sml::state<Setup::Routing>     + (Sml::event<Setup::RouteRejected> / route_rejected) = Sml::state<Setup::Failed>,
             Sml::state<Setup::Routing>     + (Sml::event<Setup::LoopDetected>  / loop)           = Sml::state<Setup::Failed>,
             Sml::state<Setup::Routing>     + (Sml::event<Setup::CodecMismatch> / codec_mismatch) = Sml::state<Setup::Failed>,

             // Negotiating state
             Sml::state<Setup::Negotiating> + (Sml::event<Setup::RetryRoute> / retry) = Sml::state<Setup::Routing>,
             Sml::state<Setup::Negotiating> + (Sml::event<Setup::ProgressReceived> / first_progress),
             Sml::state<Setup::Negotiating> + Sml::event<Setup::ProgressRelayed> = Sml::state<Setup::Ringing>,
             Sml::state<Setup::Negotiating> + (Sml::event<Setup::ExchangeFinished>[committed]   / established) = Sml::state<Setup::Established>,
             Sml::state<Setup::Negotiating> + (Sml::event<Setup::ExchangeFinished>[retryable]  / retry_next_candidate) = Sml::state<Setup::Routing>,
             Sml::state<Setup::Negotiating> + (Sml::event<Setup::ExchangeFinished>[transport_failure] / route_failed) = Sml::state<Setup::Failed>,
             Sml::state<Setup::Negotiating> + (Sml::event<Setup::ExchangeFinished>[non_failoverable_rollback] / failed) = Sml::state<Setup::Failed>,
             Sml::state<Setup::Negotiating> + (Sml::event<Setup::ExchangeFinished>[fatal]       / failed)      = Sml::state<Setup::Failed>,
             Sml::state<Setup::Negotiating> + (Sml::event<Setup::AttemptTimedOut>[current_attempt_timeout] / attempt_timed_out) = Sml::state<Setup::Negotiating>,
             Sml::state<Setup::Negotiating> + Sml::event<Setup::AttemptTimedOut>[!current_attempt_timeout] = Sml::state<Setup::Negotiating>,
             Sml::state<Setup::Negotiating> + (Sml::event<Setup::CancelRequested>               / cancel)      = Sml::state<Setup::Cancelling>,

             // Ringing state
             // Already sent one progress response. A later provisional only
             // gets a second one out if it's a genuine change -- a newly
             // relayable early answer or a different bodiless status (see
             // #214) -- otherwise it's a retransmission of what we already sent.
             Sml::state<Setup::Ringing>     + (Sml::event<Setup::ProgressReceived>[has_new_progress]  / subsequent_progress) = Sml::state<Setup::Ringing>,
             Sml::state<Setup::Ringing>     + Sml::event<Setup::ProgressReceived>[!has_new_progress]                = Sml::state<Setup::Ringing>,
             Sml::state<Setup::Ringing>     + (Sml::event<Setup::ExchangeFinished>[committed]   / established) = Sml::state<Setup::Established>,
             Sml::state<Setup::Ringing>     + (Sml::event<Setup::ExchangeFinished>[transport_failure] / route_failed) = Sml::state<Setup::Failed>,
             Sml::state<Setup::Ringing>     + (Sml::event<Setup::ExchangeFinished>[rolled_back] / failed)      = Sml::state<Setup::Failed>,
             Sml::state<Setup::Ringing>     + (Sml::event<Setup::ExchangeFinished>[fatal]       / failed)      = Sml::state<Setup::Failed>,
             Sml::state<Setup::Ringing>     + (Sml::event<Setup::AttemptTimedOut>[current_attempt_timeout] / attempt_timed_out) = Sml::state<Setup::Ringing>,
             Sml::state<Setup::Ringing>     + Sml::event<Setup::AttemptTimedOut>[!current_attempt_timeout] = Sml::state<Setup::Ringing>,
             Sml::state<Setup::Ringing>     + (Sml::event<Setup::CancelRequested>               / cancel)      = Sml::state<Setup::Cancelling>,

             // Cancelling state
             Sml::state<Setup::Cancelling>  + (Sml::event<Setup::CancelRequested>             / cancel),
             Sml::state<Setup::Cancelling>  + Sml::event<Setup::ExchangeFinished>[rolled_back] = Sml::state<Setup::Cancelling>,
             Sml::state<Setup::Cancelling>  + (Sml::event<Setup::ExchangeFinished>[committed] / failed)    = Sml::state<Setup::Failed>,
             Sml::state<Setup::Cancelling>  + (Sml::event<Setup::ExchangeFinished>[fatal]     / failed)    = Sml::state<Setup::Failed>,
             Sml::state<Setup::Cancelling>  + (Sml::event<Setup::CancellationCompleted>       / cancelled) = Sml::state<Setup::Failed>,

             // Failed state
             Sml::state<Setup::Failed>      + (Sml::event<Setup::Cleanup> / cleanup) = Sml::state<Setup::Done>
        );
        // clang-format on
    }
};

} // namespace SbcEngine
