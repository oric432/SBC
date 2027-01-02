#pragma once

#include <cstddef>
#include <vector>
#include <string>
#include <string_view>
#include <algorithm>
#include <optional>

#include "protocols/supported_codecs.hpp"
#include "sm/i_dialog_actions.hpp"
#include "sm/i_options_actions.hpp"
#include "sm/i_setup_actions.hpp"

namespace SbcEngine {

class MockSetupActions : public ISetupActions {
public:
    std::vector<std::string> calls_;

    RouteResolution route_resolution_{
        .kind_ = RouteResolution::Kind::kFound,
        .attempt_ = {.destination_ = "callee", .required_codec_ = std::nullopt}};
    std::vector<RouteResolution> route_resolutions_;
    std::vector<RouteAttempt> started_attempts_;

    ExchangeOutcome exchange_result_ = ExchangeOutcome::kPending;
    ExchangeOutcome timeout_result_ = ExchangeOutcome::kRolledBack;
    std::optional<std::uint64_t> active_attempt_generation_;
    bool cancellation_complete_ = false;
    bool progress_relay_succeeds_ = true;
    bool early_media_relayed_ = false;
    int last_relayed_status_code_ = 0;

    void begin_setup() override {
        calls_.emplace_back("begin_setup");
        next_resolution_ = 0;
    }
    RouteResolution resolve_next_route() override {
        const auto candidate_index = next_resolution_++;
        calls_.emplace_back("resolve_next_route:" + std::to_string(candidate_index));
        if (!route_resolutions_.empty()) {
            return candidate_index < route_resolutions_.size() ? route_resolutions_.at(candidate_index)
                                                               : RouteResolution{};
        }
        return candidate_index == 0 ? route_resolution_ : RouteResolution{};
    }
    void route_failed() override { calls_.emplace_back("route_failed"); }
    void route_rejected() override { calls_.emplace_back("route_rejected"); }
    void routing_loop_detected() override { calls_.emplace_back("routing_loop_detected"); }
    void codec_mismatch_detected() override { calls_.emplace_back("codec_mismatch_detected"); }
    ExchangeOutcome start_exchange(const RouteAttempt& attempt) override {
        started_attempts_.push_back(attempt);
        calls_.push_back("start_exchange:" + attempt.destination_);
        return exchange_result_;
    }
    [[nodiscard]] bool is_current_outbound_attempt(std::uint64_t generation) const override {
        return active_attempt_generation_ == generation;
    }
    ExchangeOutcome abort_timed_out_attempt() override {
        calls_.emplace_back("abort_timed_out_attempt");
        return timeout_result_;
    }
    static constexpr int kSessionProgress = 183;
    static constexpr int kRinging = 180;
    static int mirrored_progress_code(int status_code) {
        return status_code == kSessionProgress ? kSessionProgress : kRinging;
    }
    bool report_progress(int status_code, bool has_early_answer) override {
        calls_.push_back(
            "report_progress:" + std::to_string(status_code) + ":" + (has_early_answer ? "early" : "none"));
        if (!progress_relay_succeeds_) {
            return false;
        }
        if (has_early_answer) {
            early_media_relayed_ = true;
        }
        last_relayed_status_code_ = has_early_answer ? kSessionProgress : mirrored_progress_code(status_code);
        return true;
    }
    [[nodiscard]] bool is_new_progress(int status_code, bool has_early_answer) const override {
        const bool has_unrelayed_early_answer = has_early_answer && !early_media_relayed_;
        return has_unrelayed_early_answer || mirrored_progress_code(status_code) != last_relayed_status_code_;
    }
    bool cancel_call() override {
        calls_.emplace_back("cancel_call");
        return cancellation_complete_;
    }
    void establish_call() override { calls_.emplace_back("establish_call"); }
    void terminate_call() override { calls_.emplace_back("terminate_call"); }
    void cleanup() override { calls_.emplace_back("cleanup"); }

    [[nodiscard]] bool was_called(std::string_view name) const {
        return std::ranges::any_of(calls_, [name](const auto& call) { return call.starts_with(name); });
    }

    void reset() {
        calls_.clear();
        started_attempts_.clear();
    }

private:
    std::size_t next_resolution_ = 0;
};

class MockDialogActions : public IDialogActions {
public:
    std::vector<std::string> calls_;
    ExchangeOutcome start_result_ = ExchangeOutcome::kPending;
    bool refer_start_result_ = true;
    std::optional<TerminationReason> termination_reason_;

    void forward_bye_to_other_leg(Leg /*leg*/) override { calls_.emplace_back("forward_bye_to_other_leg"); }

    ExchangeOutcome answer_reinvite(const std::string& sdp, Leg leg) override {
        calls_.push_back(
            "answer_reinvite:" + std::to_string(sdp.length()) + "B:" + (leg == Leg::kCaller ? "caller" : "callee"));
        return start_result_;
    }
    void reject_reinvite_491_request_pending(Leg leg) override {
        calls_.push_back(
            std::string("reject_reinvite_491_request_pending:") + (leg == Leg::kCaller ? "caller" : "callee"));
    }

    ExchangeOutcome answer_update(const std::string& sdp, Leg leg) override {
        calls_.push_back(
            "answer_update:" + std::to_string(sdp.length()) + "B:" + (leg == Leg::kCaller ? "caller" : "callee"));
        return start_result_;
    }
    void reject_update_collision(Leg leg) override {
        calls_.push_back(std::string("reject_update_collision:") + (leg == Leg::kCaller ? "caller" : "callee"));
    }

    bool refer_started(Leg leg) override {
        calls_.push_back(std::string("refer_started:") + (leg == Leg::kCaller ? "caller" : "callee"));
        return refer_start_result_;
    }
    void refer_completed(ReferOutcome outcome) override {
        calls_.push_back(
            std::string("refer_completed:") + (outcome == ReferOutcome::kSucceeded ? "success" : "failure"));
    }
    void refer_busy(Leg leg) override {
        calls_.push_back(std::string("refer_busy:") + (leg == Leg::kCaller ? "caller" : "callee"));
    }

    void terminate_call(TerminationReason reason) override {
        calls_.emplace_back("terminate_call");
        termination_reason_ = reason;
    }

    void cleanup() override { calls_.emplace_back("cleanup"); }

    [[nodiscard]] bool was_called(std::string_view name) const {
        return std::ranges::any_of(calls_, [name](const auto& call) { return call.starts_with(name); });
    }

    void reset() { calls_.clear(); }
};

class MockOptionsActions : public IOptionsActions {
public:
    std::vector<std::string> calls_;

    void send_options_response() override { calls_.emplace_back("send_options_response"); }

    void cleanup() override { calls_.emplace_back("cleanup"); }

    [[nodiscard]] bool was_called(std::string_view name) const {
        return std::ranges::any_of(calls_, [name](const auto& call) { return call.starts_with(name); });
    }

    void reset() { calls_.clear(); }
};

} // namespace SbcEngine
