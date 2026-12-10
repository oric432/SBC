#include "mid_dialog_offer.hpp"

#include <array>
#include <expected>
#include <string_view>

#include <boost/asio/ip/address.hpp>

#include "core/utils/log.hpp"
#include "net/rtp/media_bridge.hpp"
#include "sip/call/call_manager.hpp"
#include "sip/call/call_session.hpp"
#include "sip/sm/events.hpp"
#include "sip/stack/sdp.hpp"

namespace SbcEngine {

namespace {

bool supports_media_address(const std::string& address_text) {
    boost::system::error_code error;
    const auto address = boost::asio::ip::make_address(address_text, error);
    return !error && (address.is_v4() || address.is_unspecified());
}

bool reconfigure_media_bridge(
    CallSession& session,
    Leg leg,
    const Protocols::SupportedCodec& codec,
    std::optional<std::uint8_t> dtmf_pt) {
    const CallSession::CallLeg& other_leg = session.leg(other(leg));
    const auto* other_codec =
        other_leg.codec_ ? Protocols::find_supported_codec_by_name(other_leg.codec_->name_) : nullptr;
    PjmediaEndpoint* endpoint = session.ctx()->pjmedia_endpoint_;
    if (other_codec == nullptr || endpoint == nullptr) {
        Log::call()->error(
            "[{}] reconfigure_media_bridge: other leg codec or PjmediaEndpoint missing",
            session.call_id());
        return false;
    }

    const LegCodec changed{.audio_ = codec, .dtmf_pt_ = dtmf_pt};
    const LegCodec unchanged{.audio_ = *other_codec, .dtmf_pt_ = other_leg.dtmf_pt_};
    auto res = session.media_bridge()->configure_legs(
        *endpoint,
        leg == Leg::kCaller ? changed : unchanged,
        leg == Leg::kCaller ? unchanged : changed);
    if (!res) {
        Log::call()->error("[{}] reconfigure_media_bridge failed: {}", session.call_id(), res.error().message());
        return false;
    }
    return true;
}

void report_retarget(CallSession& session, Leg leg, const std::string& address, std::uint16_t port) {
    Log::call()->debug("[{}] {} leg relay retargeted to {}:{}", session.call_id(), to_string(leg), address, port);

    // CUCM transfers by pointing each call's leg at the other call's media, which this SBC anchors.
    auto* peer = address == session.ctx()->config_.local_ip_
                     ? session.call_manager()->find_by_relay_port(port, &session)
                     : nullptr;
    if (peer == nullptr) {
        session.report_media_peer(std::nullopt);
        return;
    }

    session.call_manager()->link_media_peers(session, *peer);
    Log::call()->info(
        "[{}] media chain: {} leg now relayed through call [{}] ({} -> {})",
        session.call_id(),
        to_string(leg),
        peer->call_id(),
        peer->caller_uri(),
        peer->outbound_destination());
}

} // namespace

bool media_changed(
    const std::optional<Sdp::AudioCodecInfo>& current,
    std::optional<std::uint8_t> current_dtmf_pt,
    std::string_view chosen,
    std::optional<std::uint8_t> dtmf_pt) {
    return !current || current->name_ != chosen || current_dtmf_pt != dtmf_pt;
}

bool caller_codec_changed(
    Leg leg,
    const std::optional<Sdp::AudioCodecInfo>& before,
    const std::optional<Sdp::AudioCodecInfo>& after) {
    if (leg != Leg::kCaller) {
        return false;
    }
    if (!before || !after) {
        return before.has_value() != after.has_value();
    }
    return before->name_ != after->name_;
}

void commit_negotiated_media(CallSession& session, Leg leg, const NegotiatedOffer& negotiated) {
    CallSession::CallLeg& current = session.leg(leg);
    const bool report_codec_changed = caller_codec_changed(leg, current.codec_, negotiated.codec_);
    const auto& previous = current.codec_;
    const auto& next = negotiated.codec_;
    const bool codec_changed = previous.has_value() != next.has_value() || current.dtmf_pt_ != negotiated.dtmf_pt_ ||
                               (previous && next &&
                                (previous->name_ != next->name_ || previous->payload_type_ != next->payload_type_ ||
                                 previous->clock_rate_ != next->clock_rate_));

    current.codec_ = negotiated.codec_;
    current.dtmf_pt_ = negotiated.dtmf_pt_;

    const auto& endpoint = negotiated.remote_endpoint_;
    session.set_negotiated_leg_media(leg, endpoint, negotiated.offer_direction_, codec_changed);
    if (endpoint.port_ != 0 && !endpoint.ip_.empty() && !Sdp::is_hold_address(endpoint.ip_)) {
        report_retarget(session, leg, endpoint.ip_, endpoint.port_);
    }

    if (report_codec_changed) {
        session.report_call_updated();
    }
}

std::expected<NegotiatedOffer, ExchangeOutcome>
negotiate_mid_dialog_offer(CallSession& session, const std::string& offer, Leg leg) {
    const pjsip_inv_session* inv = session.leg(leg).inv_;
    if (inv == nullptr || inv->neg == nullptr) {
        return std::unexpected(ExchangeOutcome::kFailed);
    }

    const char* leg_name = to_string(leg);
    if (!Sdp::is_valid_sdp(offer)) {
        Log::call()->warn("[{}] rejected invalid mid-dialog SDP offer from {}", session.call_id(), leg_name);
        return std::unexpected(ExchangeOutcome::kRolledBack);
    }

    pjmedia_sdp_session* offer_sdp = Sdp::parse(session.pool(), offer);
    const auto offer_endpoint = Sdp::extract_rtp_endpoint(offer_sdp);
    if (!supports_media_address(offer_endpoint.ip_)) {
        Log::call()->warn("[{}] rejected unusable mid-dialog RTP address from {}", session.call_id(), leg_name);
        return std::unexpected(ExchangeOutcome::kRolledBack);
    }

    const auto offer_direction = Sdp::extract_audio_direction(offer_sdp, offer_endpoint);
    const auto answer_direction = Sdp::answer_direction(offer_direction);

    const auto chosen =
        Sdp::pick_answer_codec(session.leg(other(leg)).codec_, Sdp::extract_all_audio_codecs(offer_sdp));

    if (!chosen) {
        Log::call()->warn("[{}] mid-dialog offer from {} offers no supported codec", session.call_id(), leg_name);
        return std::unexpected(ExchangeOutcome::kRolledBack);
    }

    const auto dtmf_pt = Sdp::extract_telephone_event_pt(offer_sdp);

    const CallSession::CallLeg& current = session.leg(leg);
    const bool codec_or_dtmf_changed = media_changed(current.codec_, current.dtmf_pt_, chosen->name_, dtmf_pt);
    if (codec_or_dtmf_changed && !reconfigure_media_bridge(session, leg, *chosen, dtmf_pt)) {
        return std::unexpected(ExchangeOutcome::kRolledBack);
    }

    const std::array<Protocols::SupportedCodec, 1> allowed{*chosen};
    Sdp::restrict_audio_codecs(session.pool(), offer_sdp, allowed);
    if (!Sdp::set_audio_direction(session.pool(), offer_sdp, answer_direction)) {
        return std::unexpected(ExchangeOutcome::kFailed);
    }

    const auto relay_port =
        leg == Leg::kCaller ? session.media_bridge()->leg_a_port() : session.media_bridge()->leg_b_port();

    if (!relay_port) {
        Log::call()->error(
            "[{}] mid-dialog offer leg has no relay port: {}",
            session.call_id(),
            relay_port.error().message());
        return std::unexpected(ExchangeOutcome::kFailed);
    }

    Sdp::rewrite_connection_and_port(session.pool(), offer_sdp, session.ctx()->config_.local_ip_, *relay_port);

    if (codec_or_dtmf_changed) {
        Log::call()->info("[{}] codec changed to {} (re-INVITE from {})", session.call_id(), chosen->name_, leg_name);
    }
    else {
        Log::call()->debug(
            "[{}] re-INVITE from {} re-negotiated {} (no codec change)",
            session.call_id(),
            leg_name,
            chosen->name_);
    }

    Log::call()->debug(
        "[{}] mid-dialog media from {}: offer direction {}, answer direction {}",
        session.call_id(),
        leg_name,
        direction_name(offer_direction),
        direction_name(answer_direction));

    return NegotiatedOffer{
        .answer_sdp_ = offer_sdp,
        .codec_ = Sdp::extract_active_audio_codec(offer_sdp),
        .dtmf_pt_ = dtmf_pt,
        .remote_endpoint_ = offer_endpoint,
        .offer_direction_ = offer_direction,
    };
}

bool apply_answered_media(CallSession& session, Leg leg, const pjmedia_sdp_session* answer) {
    const auto endpoint = Sdp::extract_rtp_endpoint(answer);
    if (endpoint.port_ != 0 && !supports_media_address(endpoint.ip_)) {
        Log::call()->warn(
            "[{}] disabling media for unusable RTP address in ACK answer from {}",
            session.call_id(),
            to_string(leg));
        session.set_negotiated_leg_media(leg, {}, Sdp::MediaDirection::kInactive);
        return true;
    }

    const bool declined = endpoint.port_ == 0;
    const auto direction = declined ? Sdp::MediaDirection::kInactive : Sdp::extract_audio_direction(answer, endpoint);

    const CallSession::CallLeg& current = session.leg(leg);
    std::optional<Sdp::AudioCodecInfo> codec = current.codec_;
    std::optional<std::uint8_t> dtmf_pt = current.dtmf_pt_;

    if (!declined) {
        const auto chosen = Sdp::pick_answer_codec(current.codec_, Sdp::extract_all_audio_codecs(answer));
        if (!chosen) {
            Log::call()->warn(
                "[{}] offerless re-INVITE answer from {} has no supported codec",
                session.call_id(),
                to_string(leg));
            return false;
        }
        dtmf_pt = Sdp::extract_telephone_event_pt(answer);
        if (media_changed(current.codec_, current.dtmf_pt_, chosen->name_, dtmf_pt)) {
            if (!reconfigure_media_bridge(session, leg, *chosen, dtmf_pt)) {
                return false;
            }
            codec = Sdp::extract_active_audio_codec(answer);
        }
    }

    commit_negotiated_media(
        session,
        leg,
        NegotiatedOffer{
            .answer_sdp_ = nullptr,
            .codec_ = codec,
            .dtmf_pt_ = dtmf_pt,
            .remote_endpoint_ = endpoint,
            .offer_direction_ = direction,
        });
    return true;
}

} // namespace SbcEngine
