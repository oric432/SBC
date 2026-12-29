#include "call_session.hpp"

#include <chrono>
#include <format>

#include "net/rtp/media_bridge.hpp"
#include "sip/call/call_manager.hpp"
#include "sip/call/i_call_event_sink.hpp"
#include "sip/router/extract_utils.hpp"
#include "core/utils/log.hpp"
#include "sip/sm/leg.hpp"
#include "sip/stack/sdp.hpp"

namespace SbcEngine {

namespace {
constexpr pj_size_t kPoolInitial = 4096;
constexpr pj_size_t kPoolIncrement = 4096;

std::string iso8601_now() {
    return std::format("{:%FT%TZ}", std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now()));
}
} // namespace

CallSession::CallSession(
    std::string call_id,
    PjContext* ctx,
    CallManager* call_manager,
    const EngineStores& stores,
    const boost::asio::any_io_executor& executor,
    pjsip_rx_data* rdata,
    std::function<std::optional<TargetHealthState>(const SipTarget&)> health_lookup)
    : call_id_(std::move(call_id))
    , ctx_(ctx)
    , call_manager_(call_manager)
    , pool_(pjsip_endpt_create_pool(ctx->endpt_, call_id_.c_str(), kPoolInitial, kPoolIncrement))
    , executor_(executor)
    , media_bridge_(make_media_bridge())
    , caller_offer_sdp_(extract_sdp(rdata))
    , current_rdata_(rdata)
    , inbound_max_forwards_(
          rdata != nullptr && rdata->msg_info.max_fwd != nullptr ? rdata->msg_info.max_fwd->ivalue
                                                                 : PJSIP_MAX_FORWARDS_VALUE)
    , request_uri_(extract_request_uri(rdata))
    , caller_uri_(extract_from_uri(rdata))
    , caller_display_name_(extract_from_display_name(rdata))
    , setup_actions_(*this, stores, std::move(health_lookup))
    , dialog_actions_(*this)
    , setup_sm_(setup_actions_, call_id_)
    , dialog_sm_(dialog_actions_, call_id_)
    , outbound_attempt_timer_(ctx->endpt_, call_id_, [this](std::uint64_t generation) {
        setup_actions_.on_outbound_attempt_timeout(generation);
    }) {}

std::shared_ptr<MediaBridge> CallSession::make_media_bridge() const {
    auto bridge = std::make_shared<MediaBridge>(executor_);
    bridge->set_error_handler([call_id = call_id_](RelayLeg leg, RelayOp operation, std::error_code error) {
        Log::call()->error(
            "[{}] media relay error: {} {} failed: {}",
            call_id,
            to_string(leg),
            to_string(operation),
            error.message());
    });
    return bridge;
}

CallSession::~CallSession() {
    outbound_attempt_timer_.cancel();
    hold_started_at_.reset();
    release_mod_data(inv_caller());
    release_mod_data(inv_callee());
    exchange_.reset();
    Log::call()->trace("[{}] CallSession destroyed, releasing pool", call_id_);
    if (pool_ != nullptr) {
        pjsip_endpt_release_pool(ctx_->endpt_, pool_);
        pool_ = nullptr;
    }
}

bool CallSession::create_exchange(
    const std::string& destination,
    std::optional<Protocols::SupportedCodec> required_codec) {
    if (exchange_) {
        return false;
    }
    exchange_ = std::make_unique<OfferAnswerExchange>(*this, destination, required_codec);
    return true;
}

void CallSession::release_exchange() {
    exchange_.reset();
}

void CallSession::discard_outbound_attempt() {
    outbound_attempt_timer_.cancel();
    pjsip_inv_session* const old_inv = inv_callee();
    release_mod_data(old_inv);
    leg(Leg::kCallee) = {};
    exchange_.reset();

    // A failed attempt's relay state must not carry into the next target.
    media_bridge_->close();
    media_bridge_ = make_media_bridge();
}

void CallSession::commit_offer_answer(std::string offer, std::string answer) {
    negotiated_offer_ = std::move(offer);
    negotiated_answer_ = std::move(answer);
}

void CallSession::report_call_started() {
    if (ctx_->call_events_ == nullptr) {
        return;
    }
    ctx_->call_events_->send_call_started(
        Protocols::CallStarted{
            .sip_call_id = call_id_,
            .caller = caller_uri_,
            .callee = request_uri_,
            .started_at = iso8601_now()});
}

void CallSession::report_call_answered() {
    answered_at_ = std::chrono::steady_clock::now();
    if (media_is_held()) {
        hold_started_at_ = answered_at_;
    }
    send_call_updated();
}

void CallSession::report_call_updated() {
    if (answered_at_) {
        send_call_updated();
    }
}

void CallSession::report_media_peer(std::optional<std::string> peer_call_id) {
    if ((peer_call_id && *peer_call_id == call_id_) || media_peer_call_id_ == peer_call_id) {
        return;
    }
    media_peer_call_id_ = std::move(peer_call_id);
    send_call_updated();
}

void CallSession::clear_media_peer(std::string_view peer_call_id) {
    if (media_peer_call_id_ && *media_peer_call_id_ == peer_call_id) {
        report_media_peer(std::nullopt);
    }
}

void CallSession::send_call_updated() {
    if (ctx_->call_events_ == nullptr) {
        return;
    }
    const auto& caller_codec = leg(Leg::kCaller).codec_;
    ctx_->call_events_->send_call_updated(
        Protocols::CallUpdated{
            .sip_call_id = call_id_,
            .route = outbound_destination_,
            .codec = caller_codec ? std::optional<std::string>{caller_codec->name_} : std::nullopt,
            .media_peer_call_id = media_peer_call_id_,
            .updated_at = iso8601_now()});
}

void CallSession::report_call_terminated(std::string_view status, std::optional<std::string> failure_reason) {
    if (terminated_reported_) {
        return;
    }
    terminated_reported_ = true;
    hold_started_at_.reset();
    if (ctx_->call_events_ == nullptr) {
        return;
    }
    Protocols::CallTerminated event{
        .sip_call_id = call_id_,
        .status = std::string(status),
        .failure_reason = std::move(failure_reason),
        .ended_at = iso8601_now(),
        .duration_seconds = std::nullopt};
    if (status == Protocols::CallStatus::kSuccess && answered_at_) {
        event.duration_seconds = static_cast<int>(
            std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - *answered_at_).count());
    }
    ctx_->call_events_->send_call_terminated(std::move(event));
}

std::optional<std::chrono::seconds> CallSession::established_duration() const {
    if (!answered_at_) {
        return std::nullopt;
    }
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - *answered_at_);
}

Leg CallSession::leg_for(const pjsip_inv_session* inv) const {
    return inv == leg(Leg::kCallee).inv_ ? Leg::kCallee : Leg::kCaller;
}

void CallSession::record_media_direction(Leg which, Sdp::MediaDirection direction) {
    const bool was_held = media_is_held();
    leg(which).media_direction_ = direction;
    const bool is_held = media_is_held();

    if (!hold_started_at_ && is_held && setup_sm_.is_established()) {
        hold_started_at_ = std::chrono::steady_clock::now();
    }
    else if (was_held && !is_held) {
        hold_started_at_.reset();
        media_bridge_->reset_inactivity_baseline();
    }
}

bool CallSession::media_is_held() const {
    const auto caller_direction = leg(Leg::kCaller).media_direction_;
    const auto callee_direction = leg(Leg::kCallee).media_direction_;

    const bool caller_requests_hold =
        caller_direction == Sdp::MediaDirection::kSendOnly || caller_direction == Sdp::MediaDirection::kInactive;
    const bool callee_requests_hold =
        callee_direction == Sdp::MediaDirection::kSendOnly || callee_direction == Sdp::MediaDirection::kInactive;
    const bool neither_leg_sends =
        caller_direction == Sdp::MediaDirection::kRecvOnly && callee_direction == Sdp::MediaDirection::kRecvOnly;

    return caller_requests_hold || callee_requests_hold || neither_leg_sends;
}

bool CallSession::rtp_inactivity_expired(
    std::chrono::steady_clock::time_point now,
    std::chrono::steady_clock::duration timeout) const {
    return !media_is_held() && now - media_bridge_->last_packet_time() >= timeout;
}

bool CallSession::hold_timeout_expired() {
    if (ctx_->config_.max_hold_duration_s_ <= 0) {
        return false;
    }

    if (!hold_started_at_.has_value()) {
        return false;
    }

    return std::chrono::steady_clock::now() - *hold_started_at_ >=
           std::chrono::seconds(ctx_->config_.max_hold_duration_s_);
}

void CallSession::set_negotiated_leg_media(
    Leg leg,
    const Sdp::RtpEndpoint& endpoint,
    Sdp::MediaDirection direction,
    bool codec_changed) {
    const RelayLeg relay_leg = leg == Leg::kCaller ? RelayLeg::kLegA : RelayLeg::kLegB;
    media_bridge_->set_negotiated_leg_media(
        relay_leg,
        endpoint.ip_,
        endpoint.port_,
        LegFlow{.can_send_ = Sdp::can_send(direction), .can_receive_ = Sdp::can_receive(direction)},
        codec_changed);
    record_media_direction(leg, direction);
}

void CallSession::apply_media_direction(Leg leg, Sdp::MediaDirection direction, bool codec_changed) {
    const RelayLeg relay_leg = leg == Leg::kCaller ? RelayLeg::kLegA : RelayLeg::kLegB;
    media_bridge_->set_leg_media_flow(
        relay_leg,
        LegFlow{.can_send_ = Sdp::can_send(direction), .can_receive_ = Sdp::can_receive(direction)},
        codec_changed);
    record_media_direction(leg, direction);
}

} // namespace SbcEngine
