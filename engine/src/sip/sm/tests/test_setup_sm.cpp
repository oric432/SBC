// NOLINTBEGIN(cppcoreguidelines-avoid-do-while,readability-function-cognitive-complexity,misc-use-anonymous-namespace)
#include <algorithm>
#include <queue>
#include <catch2/catch_test_macros.hpp>

#include "sip/sm/setup_sm.hpp"
#include "sip/sm/setup_sm_runner.hpp"
#include "mock_sbc_actions.hpp"
#include "sip/route_health/target_health_tracker.hpp"

namespace SbcEngine {

TEST_CASE("Setup drains route retry and cleanup without nested dispatch", "[setup_sm]") {
    // SML holds this lock across process_event() and its queued follow-ups.
    struct SetupDispatchLock {
        void lock() {
            REQUIRE_FALSE(locked_);
            locked_ = true;
        }

        void unlock() { locked_ = false; }

        bool locked_ = false;
    };

    MockSetupActions actions;
    constexpr std::uint64_t kGeneration = 1;
    actions.active_attempt_generation_ = kGeneration;
    Sml::sm<SetupSm<ISetupActions>, Sml::process_queue<std::queue>, Sml::thread_safe<SetupDispatchLock>> machine(
        static_cast<ISetupActions&>(actions));
    REQUIRE(machine.process_event(Setup::Requested{}));
    actions.reset();
    std::vector<std::string> expected_calls;

    SECTION("Outbound timer expiry") {
        static_cast<void>(machine.process_event(Setup::AttemptTimedOut{kGeneration}));
        expected_calls.emplace_back("abort_timed_out_attempt");
    }
    SECTION("Outbound exchange rollback") {
        REQUIRE(machine.process_event(Setup::ExchangeFinished{ExchangeOutcome::kRolledBack}));
    }

    expected_calls.insert(expected_calls.end(), {"resolve_next_route:1", "route_failed", "terminate_call", "cleanup"});
    CHECK(machine.is(Sml::state<Setup::Done>));
    CHECK(actions.calls_ == expected_calls);
}

TEST_CASE("Setup starts an exchange and establishes only on commit", "[setup_sm]") {
    MockSetupActions actions;
    actions.route_resolution_.attempt_ = {
        .target_kind_ = Protocols::SipRouteTargetKind::kSip,
        .timeout_ms_ = 25,
        .destination_ = "callee",
        .required_codec_ = Protocols::kSupportedCodecs.at(1),
        .failoverable_ = true,
    };
    SetupSmRunner runner(actions, "setup");
    REQUIRE_FALSE(runner.process_event(Setup::ExchangeFinished{ExchangeOutcome::kCommitted}));
    REQUIRE(runner.process_event(Setup::Requested{}));
    REQUIRE(actions.calls_ == std::vector<std::string>{"begin_setup", "resolve_next_route:0", "start_exchange:callee"});
    REQUIRE(actions.started_attempts_.size() == 1);
    CHECK(actions.started_attempts_.front().target_kind_ == Protocols::SipRouteTargetKind::kSip);
    CHECK(actions.started_attempts_.front().timeout_ms_ == 25);
    REQUIRE(actions.started_attempts_.front().required_codec_.has_value());
    CHECK(actions.started_attempts_.front().required_codec_->name_ == "PCMU");
    SECTION("With progress") {
        REQUIRE(runner.process_event(Setup::ProgressReceived{.status_code_ = 180, .has_early_answer_ = false}));
        REQUIRE(runner.process_event(Setup::ProgressReceived{.status_code_ = 180, .has_early_answer_ = false}));
        // A repeated bodiless ProgressReceived while already Ringing must not
        // re-send 180 -- with 100rel active that would queue a second
        // reliable provisional needing its own PRACK (see #123).
        REQUIRE(std::ranges::count(actions.calls_, "report_progress:180:none") == 1);
    }
    SECTION("With early media arriving after a bodiless progress") {
        REQUIRE(runner.process_event(Setup::ProgressReceived{.status_code_ = 180, .has_early_answer_ = false}));
        REQUIRE(runner.process_event(Setup::ProgressReceived{.status_code_ = 183, .has_early_answer_ = true}));
        // A late-arriving early answer still gets relayed once, even though
        // Ringing already sent a bodiless 180 (see #214).
        REQUIRE(
            actions.calls_ == std::vector<std::string>{
                                  "begin_setup",
                                  "resolve_next_route:0",
                                  "start_exchange:callee",
                                  "report_progress:180:none",
                                  "report_progress:183:early"});
        // A retransmission of that same 183 must not relay again.
        REQUIRE(runner.process_event(Setup::ProgressReceived{.status_code_ = 183, .has_early_answer_ = true}));
        REQUIRE(std::ranges::count(actions.calls_, "report_progress:183:early") == 1);
    }
    SECTION("With a bodiless status change after a bodiless progress") {
        REQUIRE(runner.process_event(Setup::ProgressReceived{.status_code_ = 180, .has_early_answer_ = false}));
        // No SDP either time, but the callee's own code changed -- a genuine
        // status change, not a retransmission, so it must still be relayed
        // (see #214: this must not be conflated with the retransmission
        // suppression above).
        REQUIRE(runner.process_event(Setup::ProgressReceived{.status_code_ = 183, .has_early_answer_ = false}));
        REQUIRE(
            actions.calls_ == std::vector<std::string>{
                                  "begin_setup",
                                  "resolve_next_route:0",
                                  "start_exchange:callee",
                                  "report_progress:180:none",
                                  "report_progress:183:none"});
        // A retransmission of that same bodiless 183 must not relay again.
        REQUIRE(runner.process_event(Setup::ProgressReceived{.status_code_ = 183, .has_early_answer_ = false}));
        REQUIRE(std::ranges::count(actions.calls_, "report_progress:183:none") == 1);
    }
    SECTION("With a retransmitted bodiless status change after a failed relay") {
        const Setup::ProgressReceived ringing{.status_code_ = 180};
        const Setup::ProgressReceived progress{.status_code_ = 183};
        REQUIRE(runner.process_event(ringing));
        actions.progress_relay_succeeds_ = false;
        REQUIRE(runner.process_event(progress));
        CHECK(runner.is_ringing());
        actions.progress_relay_succeeds_ = true;
        REQUIRE(runner.process_event(progress));
        REQUIRE(runner.process_event(progress));
        CHECK(std::ranges::count(actions.calls_, "report_progress:183:none") == 2);
    }
    SECTION("Without progress") {}
    REQUIRE_FALSE(runner.is_established());
    REQUIRE(runner.process_event(Setup::ExchangeFinished{ExchangeOutcome::kCommitted}));
    REQUIRE(runner.is_established());
    REQUIRE_FALSE(actions.was_called("cleanup"));
    REQUIRE_FALSE(actions.was_called("terminate_call"));
    REQUIRE_FALSE(runner.process_event(Setup::ExchangeFinished{ExchangeOutcome::kCommitted}));
    REQUIRE_FALSE(runner.process_event(Setup::Requested{}));
}

TEST_CASE("Setup routing failures never allocate an exchange", "[setup_sm]") {
    MockSetupActions actions;
    std::string_view expected_call;
    SECTION("No route") {
        actions.route_resolution_.kind_ = RouteResolution::Kind::kFailed;
        expected_call = "route_failed";
    }
    SECTION("Policy rejection") {
        actions.route_resolution_.kind_ = RouteResolution::Kind::kRejected;
        expected_call = "route_rejected";
    }
    SECTION("Routing loop") {
        actions.route_resolution_.kind_ = RouteResolution::Kind::kLoop;
        expected_call = "routing_loop_detected";
    }
    SECTION("Codec mismatch") {
        actions.route_resolution_.kind_ = RouteResolution::Kind::kCodecMismatch;
        expected_call = "codec_mismatch_detected";
    }
    SetupSmRunner runner(actions, "setup");
    REQUIRE(runner.process_event(Setup::Requested{}));
    REQUIRE(runner.is_done());
    REQUIRE_FALSE(runner.is_established());
    REQUIRE_FALSE(actions.was_called("start_exchange"));
    REQUIRE(actions.was_called(expected_call));
    REQUIRE(actions.was_called("terminate_call"));
    REQUIRE(actions.was_called("cleanup"));
}

TEST_CASE("Setup handles exchange failure without protocol knowledge", "[setup_sm]") {
    MockSetupActions actions;
    SetupSmRunner runner(actions, "setup");
    runner.process_event(Setup::Requested{});
    SECTION("Rollback before progress") {
        REQUIRE(runner.process_event(Setup::ExchangeFinished{ExchangeOutcome::kRolledBack}));
    }
    SECTION("Fatal failure before progress") {
        REQUIRE(runner.process_event(Setup::ExchangeFinished{ExchangeOutcome::kFailed}));
    }
    SECTION("Rollback after progress") {
        runner.process_event(Setup::ProgressReceived{});
        REQUIRE(runner.process_event(Setup::ExchangeFinished{ExchangeOutcome::kRolledBack}));
    }
    SECTION("Fatal failure after progress") {
        runner.process_event(Setup::ProgressReceived{});
        REQUIRE(runner.process_event(Setup::ExchangeFinished{ExchangeOutcome::kFailed}));
    }
    REQUIRE(runner.is_done());
    REQUIRE_FALSE(runner.is_established());
    REQUIRE(actions.was_called("terminate_call"));
    REQUIRE(actions.was_called("cleanup"));
    actions.reset();
    REQUIRE_FALSE(runner.process_event(Setup::ExchangeFinished{ExchangeOutcome::kCommitted}));
    REQUIRE_FALSE(runner.process_event(Setup::ExchangeFinished{ExchangeOutcome::kFailed}));
    REQUIRE(actions.calls_.empty());
}

TEST_CASE("Setup only fails for the active outbound attempt timeout", "[setup_sm]") {
    MockSetupActions actions;
    actions.active_attempt_generation_ = 2;
    SetupSmRunner runner(actions, "setup");
    REQUIRE(runner.process_event(Setup::Requested{}));

    SECTION("Stale expiry is ignored") {
        REQUIRE(runner.process_event(Setup::AttemptTimedOut{1}));
        REQUIRE_FALSE(runner.is_done());
        REQUIRE_FALSE(actions.was_called("terminate_call"));
        REQUIRE_FALSE(actions.was_called("cleanup"));
    }

    SECTION("Active expiry exhausts the route") {
        REQUIRE(actions.is_current_outbound_attempt(2));
        static_cast<void>(runner.process_event(Setup::AttemptTimedOut{2}));
        REQUIRE(runner.is_done());
        REQUIRE(actions.was_called("abort_timed_out_attempt"));
        REQUIRE(actions.was_called("terminate_call"));
        REQUIRE(actions.was_called("cleanup"));
        CHECK(
            actions.calls_ == std::vector<std::string>{
                                  "begin_setup",
                                  "resolve_next_route:0",
                                  "start_exchange:callee",
                                  "abort_timed_out_attempt",
                                  "resolve_next_route:1",
                                  "route_failed",
                                  "terminate_call",
                                  "cleanup"});
    }
}

TEST_CASE("Setup classifies active target timeouts for failover", "[setup_sm]") {
    constexpr std::uint64_t kGeneration = 1;

    SECTION("Normal SIP target retries before progress") {
        MockSetupActions actions;
        actions.active_attempt_generation_ = kGeneration;
        actions.route_resolutions_ = {
            {.kind_ = RouteResolution::Kind::kFound,
             .attempt_ = {.destination_ = "first", .required_codec_ = std::nullopt, .failoverable_ = true}},
            {.kind_ = RouteResolution::Kind::kFound,
             .attempt_ = {.destination_ = "second", .required_codec_ = std::nullopt, .failoverable_ = true}},
        };
        SetupSmRunner runner(actions, "setup");

        REQUIRE(runner.process_event(Setup::Requested{}));
        REQUIRE(runner.process_event(Setup::AttemptTimedOut{kGeneration}));
        REQUIRE_FALSE(runner.is_done());
        REQUIRE(
            actions.calls_ == std::vector<std::string>{
                                  "begin_setup",
                                  "resolve_next_route:0",
                                  "start_exchange:first",
                                  "abort_timed_out_attempt",
                                  "resolve_next_route:1",
                                  "start_exchange:second"});
    }

    SECTION("Ringing ignores an attempt timeout") {
        MockSetupActions actions;
        actions.active_attempt_generation_ = kGeneration;
        actions.route_resolutions_ = {
            {.kind_ = RouteResolution::Kind::kFound,
             .attempt_ = {.destination_ = "first", .required_codec_ = std::nullopt, .failoverable_ = true}},
            {.kind_ = RouteResolution::Kind::kFound,
             .attempt_ = {.destination_ = "second", .required_codec_ = std::nullopt, .failoverable_ = true}},
        };
        SetupSmRunner runner(actions, "setup");

        REQUIRE(runner.process_event(Setup::Requested{}));
        REQUIRE(runner.process_event(Setup::ProgressReceived{.status_code_ = 180, .has_early_answer_ = false}));
        REQUIRE_FALSE(runner.process_event(Setup::AttemptTimedOut{kGeneration}));
        REQUIRE(runner.is_ringing());
        REQUIRE_FALSE(actions.was_called("abort_timed_out_attempt"));
        REQUIRE_FALSE(actions.was_called("resolve_next_route:1"));
        REQUIRE_FALSE(actions.was_called("terminate_call"));
    }

    SECTION("Registered target timeout is terminal") {
        MockSetupActions actions;
        actions.active_attempt_generation_ = kGeneration;
        actions.route_resolutions_ = {
            {.kind_ = RouteResolution::Kind::kFound,
             .attempt_ =
                 {.target_kind_ = Protocols::SipRouteTargetKind::kRegistered,
                  .destination_ = "registered",
                  .required_codec_ = std::nullopt,
                  .failoverable_ = false}},
            {.kind_ = RouteResolution::Kind::kFound,
             .attempt_ = {.destination_ = "next", .required_codec_ = std::nullopt, .failoverable_ = true}},
        };
        SetupSmRunner runner(actions, "setup");

        REQUIRE(runner.process_event(Setup::Requested{}));
        REQUIRE(runner.process_event(Setup::AttemptTimedOut{kGeneration}));
        REQUIRE(runner.is_done());
        REQUIRE_FALSE(actions.was_called("resolve_next_route:1"));
        REQUIRE(actions.was_called("terminate_call"));
    }
}

TEST_CASE("Setup ignores an outbound attempt timeout after terminal setup transitions", "[setup_sm]") {
    constexpr std::uint64_t kGeneration = 1;

    SECTION("Caller cancellation") {
        MockSetupActions actions;
        actions.active_attempt_generation_ = kGeneration;
        SetupSmRunner runner(actions, "setup");
        REQUIRE(runner.process_event(Setup::Requested{}));
        REQUIRE(runner.process_event(Setup::CancelRequested{}));
        actions.reset();

        REQUIRE_FALSE(runner.process_event(Setup::AttemptTimedOut{kGeneration}));
        REQUIRE(actions.calls_.empty());
    }

    SECTION("Call establishment") {
        MockSetupActions actions;
        actions.active_attempt_generation_ = kGeneration;
        SetupSmRunner runner(actions, "setup");
        REQUIRE(runner.process_event(Setup::Requested{}));
        REQUIRE(runner.process_event(Setup::ExchangeFinished{ExchangeOutcome::kCommitted}));
        actions.reset();

        REQUIRE_FALSE(runner.process_event(Setup::AttemptTimedOut{kGeneration}));
        REQUIRE(actions.calls_.empty());
    }

    SECTION("Cleanup") {
        MockSetupActions actions;
        actions.active_attempt_generation_ = kGeneration;
        SetupSmRunner runner(actions, "setup");
        REQUIRE(runner.process_event(Setup::Requested{}));
        REQUIRE(runner.process_event(Setup::ExchangeFinished{ExchangeOutcome::kFailed}));
        REQUIRE(runner.is_done());
        actions.reset();

        REQUIRE_FALSE(runner.process_event(Setup::AttemptTimedOut{kGeneration}));
        REQUIRE(actions.calls_.empty());
    }
}

TEST_CASE("Setup cancellation waits for completion and handles crossing success", "[setup_sm]") {
    MockSetupActions actions;
    SetupSmRunner runner(actions, "setup");
    runner.process_event(Setup::Requested{});
    SECTION("Before progress") {}
    SECTION("After progress") {
        runner.process_event(Setup::ProgressReceived{});
    }
    REQUIRE(runner.process_event(Setup::CancelRequested{}));
    REQUIRE(runner.is_cancelling());
    REQUIRE(actions.was_called("cancel_call"));
    REQUIRE(runner.process_event(Setup::ExchangeFinished{ExchangeOutcome::kRolledBack}));
    REQUIRE(runner.is_cancelling());
    REQUIRE_FALSE(actions.was_called("cleanup"));
    REQUIRE(runner.process_event(Setup::CancelRequested{}));
    REQUIRE(runner.process_event(Setup::CancellationCompleted{}));
    REQUIRE(runner.is_done());
    REQUIRE(actions.was_called("cleanup"));
}

TEST_CASE("Setup never establishes after cancellation", "[setup_sm]") {
    MockSetupActions actions;
    SetupSmRunner runner(actions, "setup");
    runner.process_event(Setup::Requested{});
    runner.process_event(Setup::CancelRequested{});
    SECTION("Crossing commit") {
        REQUIRE(runner.process_event(Setup::ExchangeFinished{ExchangeOutcome::kCommitted}));
    }
    SECTION("Exchange failure") {
        REQUIRE(runner.process_event(Setup::ExchangeFinished{ExchangeOutcome::kFailed}));
    }
    REQUIRE(runner.is_done());
    REQUIRE_FALSE(actions.was_called("establish_call"));
    REQUIRE(actions.was_called("terminate_call"));
    REQUIRE(actions.was_called("cleanup"));
}

TEST_CASE("Setup consumes synchronous exchange startup failure once", "[setup_sm]") {
    MockSetupActions actions;
    std::vector<std::string> expected_calls;
    SECTION("Transport failure with no eligible successor") {
        SECTION("Targets exhausted") {
            actions.route_resolution_.attempt_.has_successor_ = false;
        }
        SECTION("Registered target") {
            actions.route_resolution_.attempt_.failoverable_ = false;
            actions.route_resolution_.attempt_.has_successor_ = true;
        }
        actions.exchange_result_ = ExchangeOutcome::kRetryableTransportFailure;
        expected_calls = {
            "begin_setup",
            "resolve_next_route:0",
            "start_exchange:callee",
            "route_failed",
            "terminate_call",
            "cleanup",
        };
    }
    SECTION("Terminal failure") {
        actions.exchange_result_ = ExchangeOutcome::kRolledBack;
        expected_calls = {"begin_setup", "resolve_next_route:0", "start_exchange:callee", "terminate_call", "cleanup"};
    }
    SetupSmRunner runner(actions, "setup");
    REQUIRE(runner.process_event(Setup::Requested{}));
    REQUIRE(runner.is_done());
    REQUIRE(actions.calls_ == expected_calls);
    REQUIRE_FALSE(runner.is_processing());
}

TEST_CASE("Setup completes synchronous cancellation without a callback", "[setup_sm]") {
    MockSetupActions actions;
    actions.cancellation_complete_ = true;
    SetupSmRunner runner(actions, "setup");
    runner.process_event(Setup::Requested{});
    actions.reset();
    REQUIRE(runner.process_event(Setup::CancelRequested{}));
    REQUIRE(runner.is_done());
    REQUIRE(actions.calls_ == std::vector<std::string>{"cancel_call", "cleanup"});
    REQUIRE_FALSE(runner.process_event(Setup::CancellationCompleted{}));
}

TEST_CASE("Setup retries the next route candidate only before progress", "[setup_sm]") {
    MockSetupActions actions;
    actions.route_resolutions_ = {
        {.kind_ = RouteResolution::Kind::kFound,
         .attempt_ = {.timeout_ms_ = 10, .destination_ = "first", .required_codec_ = std::nullopt}},
        {.kind_ = RouteResolution::Kind::kFound,
         .attempt_ = {.timeout_ms_ = 20, .destination_ = "second", .required_codec_ = std::nullopt}},
    };
    SetupSmRunner runner(actions, "setup");
    REQUIRE(runner.process_event(Setup::Requested{}));
    REQUIRE(runner.process_event(Setup::ExchangeFinished{ExchangeOutcome::kRolledBack}));
    REQUIRE(
        actions.calls_ == std::vector<std::string>{
                              "begin_setup",
                              "resolve_next_route:0",
                              "start_exchange:first",
                              "resolve_next_route:1",
                              "start_exchange:second"});
    REQUIRE_FALSE(actions.was_called("terminate_call"));
    REQUIRE_FALSE(runner.is_done());
    REQUIRE(actions.started_attempts_.at(0).timeout_ms_ == 10);
    REQUIRE(actions.started_attempts_.at(1).timeout_ms_ == 20);

    REQUIRE(runner.process_event(Setup::ProgressReceived{}));
    REQUIRE(runner.process_event(Setup::ExchangeFinished{ExchangeOutcome::kRolledBack}));
    REQUIRE(runner.is_done());
    REQUIRE_FALSE(actions.was_called("resolve_next_route:2"));
}

TEST_CASE("Setup failover depends on whether progress was relayed", "[setup_sm]") {
    MockSetupActions actions;
    actions.route_resolutions_ = {
        {
            .kind_ = RouteResolution::Kind::kFound,
            .attempt_ = {.destination_ = "first", .required_codec_ = std::nullopt, .has_successor_ = true},
        },
        {
            .kind_ = RouteResolution::Kind::kFound,
            .attempt_ = {.destination_ = "second", .required_codec_ = std::nullopt},
        },
    };
    const auto progress = GENERATE(
        Setup::ProgressReceived{.status_code_ = 180},
        (Setup::ProgressReceived{.status_code_ = 183, .has_early_answer_ = true}));

    SetupSmRunner runner(actions, "setup");
    REQUIRE(runner.process_event(Setup::Requested{}));
    // A retryable callee response such as 503 is modeled as an exchange rollback.
    const Setup::ExchangeFinished failure{ExchangeOutcome::kRolledBack};

    SECTION("Failed relay allows failover") {
        actions.progress_relay_succeeds_ = false;
        REQUIRE(runner.process_event(progress));
        CHECK_FALSE(runner.is_ringing());
        REQUIRE(runner.process_event(failure));
        CHECK(actions.was_called("start_exchange:second"));
        CHECK_FALSE(actions.was_called("terminate_call"));
        CHECK_FALSE(runner.is_done());
    }
    SECTION("Successful relay prevents failover") {
        REQUIRE(runner.process_event(progress));
        CHECK(runner.is_ringing());
        REQUIRE(runner.process_event(failure));
        CHECK_FALSE(actions.was_called("resolve_next_route:1"));
        CHECK(actions.was_called("terminate_call"));
        CHECK(runner.is_done());
    }
}

TEST_CASE("Setup skips unusable route candidates", "[setup_sm]") {
    MockSetupActions actions;
    actions.route_resolutions_ = {
        {
            .kind_ = RouteResolution::Kind::kFound,
            .attempt_ = {.destination_ = "first", .required_codec_ = std::nullopt},
        },
        {.kind_ = RouteResolution::Kind::kLoop, .attempt_ = {}, .try_next_candidate_ = true},
        {.kind_ = RouteResolution::Kind::kCodecMismatch, .attempt_ = {}, .try_next_candidate_ = true},
        {.kind_ = RouteResolution::Kind::kFailed, .attempt_ = {}, .try_next_candidate_ = true},
        {
            .kind_ = RouteResolution::Kind::kFound,
            .attempt_ = {.destination_ = "backup", .required_codec_ = std::nullopt},
        },
    };
    SetupSmRunner runner(actions, "setup");
    REQUIRE(runner.process_event(Setup::Requested{}));
    REQUIRE(runner.process_event(Setup::ExchangeFinished{ExchangeOutcome::kRolledBack}));
    CHECK_FALSE(runner.is_done());
    CHECK(
        actions.calls_ == std::vector<std::string>{
                              "begin_setup",
                              "resolve_next_route:0",
                              "start_exchange:first",
                              "resolve_next_route:1",
                              "resolve_next_route:2",
                              "resolve_next_route:3",
                              "resolve_next_route:4",
                              "start_exchange:backup"});
}

TEST_CASE("Setup stops retrying when route candidates are exhausted", "[setup_sm]") {
    MockSetupActions actions;
    const auto candidate_count = GENERATE(std::size_t{1}, std::size_t{3});
    std::vector<std::string> expected_calls{"begin_setup"};
    for (std::size_t index = 0; index < candidate_count; ++index) {
        const auto destination = "target-" + std::to_string(index);
        actions.route_resolutions_.push_back({
            .kind_ = RouteResolution::Kind::kFound,
            .attempt_ = {.destination_ = destination, .required_codec_ = std::nullopt},
        });
        expected_calls.push_back("resolve_next_route:" + std::to_string(index));
        expected_calls.push_back("start_exchange:" + destination);
    }
    SetupSmRunner runner(actions, "setup");
    REQUIRE(runner.process_event(Setup::Requested{}));
    for (std::size_t index = 0; index < candidate_count; ++index) {
        REQUIRE_FALSE(runner.is_done());
        REQUIRE(actions.started_attempts_.size() == index + 1);
        REQUIRE(runner.process_event(Setup::ExchangeFinished{ExchangeOutcome::kRolledBack}));
    }
    REQUIRE(runner.is_done());
    expected_calls.insert(
        expected_calls.end(),
        {"resolve_next_route:" + std::to_string(candidate_count), "route_failed", "terminate_call", "cleanup"});
    REQUIRE(actions.calls_ == expected_calls);
    actions.reset();
    REQUIRE_FALSE(runner.process_event(Setup::ExchangeFinished{ExchangeOutcome::kRolledBack}));
    REQUIRE(actions.calls_.empty());
}

TEST_CASE("Setup does not fail over a registered target", "[setup_sm]") {
    MockSetupActions actions;
    actions.route_resolutions_ = {
        {.kind_ = RouteResolution::Kind::kFound,
         .attempt_ =
             {.target_kind_ = Protocols::SipRouteTargetKind::kRegistered,
              .destination_ = "registered",
              .required_codec_ = std::nullopt,
              .failoverable_ = false}},
        {.kind_ = RouteResolution::Kind::kFound, .attempt_ = {.destination_ = "next", .required_codec_ = std::nullopt}},
    };
    SetupSmRunner runner(actions, "setup");

    REQUIRE(runner.process_event(Setup::Requested{}));
    REQUIRE(runner.process_event(Setup::ExchangeFinished{ExchangeOutcome::kRolledBack}));
    REQUIRE(runner.is_done());
    REQUIRE_FALSE(actions.was_called("resolve_next_route:1"));
    REQUIRE_FALSE(actions.was_called("start_exchange:next"));
}

TEST_CASE("Health filtering preserves terminal setup guards", "[setup_sm][target_health]") {
    const bool registered = GENERATE(false, true);
    const auto progress_code = GENERATE(180, 183);
    const std::vector<Protocols::SipRouteTarget> targets{
        {.kind = Protocols::SipRouteTargetKind::kSip, .address = "down", .port = 5060, .codec = std::nullopt},
        {
            .kind = registered ? Protocols::SipRouteTargetKind::kRegistered : Protocols::SipRouteTargetKind::kSip,
            .address = "selected",
            .port = 5060,
            .codec = std::nullopt,
        },
        {.kind = Protocols::SipRouteTargetKind::kSip, .address = "successor", .port = 5060, .codec = std::nullopt},
    };
    const auto selected = select_next_route_target(targets, {}, [](const SipTarget& target) {
        return target.address_ == "down" ? TargetHealthState::kDown : TargetHealthState::kUp;
    });
    REQUIRE(selected == 1);
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access) -- Catch2 hides the assertion above.
    const auto selected_index = selected.value();
    MockSetupActions actions;
    for (const auto index : {selected_index, std::size_t{2}}) {
        const auto& target = targets.at(index);
        actions.route_resolutions_.push_back({
            .kind_ = RouteResolution::Kind::kFound,
            .attempt_ =
                {
                    .target_kind_ = target.kind,
                    .destination_ = target.address,
                    .required_codec_ = std::nullopt,
                    .failoverable_ = target.kind != Protocols::SipRouteTargetKind::kRegistered,
                    .has_successor_ = index == selected_index,
                },
        });
    }
    SetupSmRunner runner(actions, "setup");
    REQUIRE(runner.process_event(Setup::Requested{}));
    if (!registered) {
        REQUIRE(runner.process_event(Setup::ProgressReceived{.status_code_ = progress_code}));
        REQUIRE(runner.is_ringing());
    }
    REQUIRE(runner.process_event(Setup::ExchangeFinished{ExchangeOutcome::kRolledBack}));
    CHECK(runner.is_done());
    CHECK(actions.started_attempts_.size() == 1);
    CHECK_FALSE(actions.was_called("start_exchange:successor"));
    CHECK_FALSE(actions.was_called("resolve_next_route:1"));
}

TEST_CASE("Setup cancellation prevents a pending route retry", "[setup_sm]") {
    MockSetupActions actions;
    SetupSmRunner runner(actions, "setup");
    REQUIRE(runner.process_event(Setup::Requested{}));
    REQUIRE(runner.process_event(Setup::CancelRequested{}));
    REQUIRE(runner.is_cancelling());
    REQUIRE_FALSE(runner.process_event(Setup::RetryRoute{}));
    REQUIRE_FALSE(actions.was_called("resolve_next_route:1"));
}
} // namespace SbcEngine
// NOLINTEND(cppcoreguidelines-avoid-do-while,readability-function-cognitive-complexity,misc-use-anonymous-namespace)
