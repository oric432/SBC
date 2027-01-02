#pragma once

#include <boost/asio.hpp>

#include <array>
#include <boost/asio/any_io_executor.hpp>
#include <cstdint>
#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include <pjsip.h>
#include <pjsip_ua.h>

#include "sip/call/call_admission.hpp"
#include "sip/call/pj_context.hpp"
#include "sip/engine_stores.hpp"
#include "sip/sm/leg.hpp"
#include "sip/call/dialog_actions.hpp"
#include "sip/call/outbound_attempt_timer.hpp"
#include "sip/call/setup_actions.hpp"
#include "net/rtp/media_bridge.hpp"
#include "sip/sm/dialog_sm_runner.hpp"
#include "sip/sm/setup_sm_runner.hpp"
#include "sip/call/offer_answer_exchange.hpp"
#include "sip/stack/sdp.hpp"

namespace SbcEngine {

class CallManager;

struct ReplacementTarget {
    std::string replaced_session_id_;
    std::string call_id_;
    std::string to_tag_;
    std::string from_tag_;
    std::string target_uri_;
    bool early_only_ = false;
    bool matched_dialog_is_uac_ = false;
};

// Owns everything for one B2BUA call: the two PJSIP invite-session legs, the two
// RTP relay sockets, and the Setup/Dialog state machines with their per-call
// action objects. Non-copyable/movable — held by CallManager via unique_ptr.
class CallSession {
public:
    // Per-leg PJSIP session pointer and negotiated codec/DTMF metadata (see
    // issue #128: the SBC negotiates each leg independently, so these can differ).
    struct CallLeg {
        pjsip_inv_session* inv_ = nullptr;
        pjsip_dialog* dialog_ = nullptr;
        bool disconnected_ = false;
        std::optional<Sdp::AudioCodecInfo> codec_;
        std::optional<std::uint8_t> dtmf_pt_;
        Sdp::MediaDirection media_direction_ = Sdp::MediaDirection::kSendRecv;
    };

    // request_uri/caller_offer_sdp are extracted from rdata internally.
    // stores is forwarded to SetupActions only — CallSession does not retain
    // it.
    CallSession(
        std::string call_id,
        PjContext* ctx,
        CallManager* call_manager,
        const EngineStores& stores,
        const boost::asio::any_io_executor& executor,
        pjsip_rx_data* rdata,
        CallAdmission admission = {},
        std::function<std::optional<TargetHealthState>(const SipTarget&)> health_lookup = {});
    ~CallSession();

    CallSession(const CallSession&) = delete;
    CallSession& operator=(const CallSession&) = delete;
    CallSession(CallSession&&) = delete;
    CallSession& operator=(CallSession&&) = delete;

    [[nodiscard]] const std::string& call_id() const { return call_id_; }
    [[nodiscard]] PjContext* ctx() const { return ctx_; }
    [[nodiscard]] CallManager* call_manager() const { return call_manager_; }
    [[nodiscard]] pj_pool_t* pool() const { return pool_; }

    [[nodiscard]] const CallAdmission& admission() const { return admission_; }

    [[nodiscard]] const std::optional<Protocols::SipRouteRule>& selected_route() const {
        return admission_.selected_route_;
    }

    [[nodiscard]] const std::optional<std::string>& caller_aor() const { return admission_.caller_aor_; }

    SetupActions& setup_actions() { return setup_actions_; }
    DialogActions& dialog_actions() { return dialog_actions_; }

    SetupSmRunner& setup_sm() { return setup_sm_; }
    DialogSmRunner& dialog_sm() { return dialog_sm_; }

    // One temporary exchange slot. The caller performs an exchange operation,
    // releases a finished exchange, then notifies the setup machine once.
    bool create_exchange(const std::string& destination, std::optional<Protocols::SupportedCodec> required_codec);
    OfferAnswerExchange* exchange() { return exchange_.get(); }
    void release_exchange();
    [[nodiscard]] bool has_exchange() const { return exchange_ != nullptr; }
    // Codec/DTMF-PT are already live on CallLeg by the time either exchange
    // commits (see OfferAnswerActions::prepare_answer(), #211) -- this only
    // records the negotiated SDP text.
    void commit_offer_answer(std::string offer, std::string answer);
    [[nodiscard]] const std::string& negotiated_offer() const { return negotiated_offer_; }
    [[nodiscard]] const std::string& negotiated_answer() const { return negotiated_answer_; }

    [[nodiscard]] pjsip_inv_session* inv_caller() const { return leg(Leg::kCaller).inv_; }
    [[nodiscard]] pjsip_inv_session* inv_callee() const { return leg(Leg::kCallee).inv_; }
    // Also claims the invite session and dialog module slots so CallManager
    // can recover this session from either callback context in O(1).
    void set_inv_caller(pjsip_inv_session* inv) {
        leg(Leg::kCaller).inv_ = inv;
        leg(Leg::kCaller).dialog_ = inv != nullptr ? inv->dlg : nullptr;
        leg(Leg::kCaller).disconnected_ = false;
        claim_mod_data(inv);
    }
    void set_inv_callee(pjsip_inv_session* inv) {
        leg(Leg::kCallee).inv_ = inv;
        leg(Leg::kCallee).dialog_ = inv != nullptr ? inv->dlg : nullptr;
        leg(Leg::kCallee).disconnected_ = false;
        claim_mod_data(inv);
    }
    OutboundAttemptTimer& outbound_attempt_timer() { return outbound_attempt_timer_; }
    // Detaches a PJSIP-owned outbound attempt so late callbacks cannot recover this session.
    void discard_outbound_attempt();

    // Indexed access for call sites that resolve "which leg" generically
    // (as opposed to a call site that always means one specific leg, which
    // should keep using the named accessors above).
    [[nodiscard]] CallLeg& leg(Leg which) { return legs_.at(static_cast<std::size_t>(which)); }
    [[nodiscard]] const CallLeg& leg(Leg which) const { return legs_.at(static_cast<std::size_t>(which)); }
    [[nodiscard]] bool media_is_held() const;
    [[nodiscard]] bool hold_timeout_expired();
    [[nodiscard]] bool rtp_inactivity_expired(
        std::chrono::steady_clock::time_point now,
        std::chrono::steady_clock::duration timeout) const;
    // Which leg's pjsip_inv_session this is. Matches only against inv_callee();
    // anything else (including nullptr) is reported as the caller leg, same
    // fallback semantics the ad-hoc `inv == inv_callee()` comparisons had.
    [[nodiscard]] Leg leg_for(const pjsip_inv_session* inv) const;

    std::shared_ptr<MediaBridge> media_bridge() { return media_bridge_; }

    // Request-URI and offer SDP of the original inbound INVITE — extracted from
    // rx_data once, at construction, and read-only from then on.
    [[nodiscard]] const std::string& caller_offer_sdp() const { return caller_offer_sdp_; }
    [[nodiscard]] pj_uint32_t inbound_max_forwards() const { return inbound_max_forwards_; }
    [[nodiscard]] const std::string& request_uri() const { return request_uri_; }
    [[nodiscard]] const std::string& caller_uri() const { return caller_uri_; }
    [[nodiscard]] const std::string& caller_display_name() const { return caller_display_name_; }
    [[nodiscard]] const std::string& outbound_destination() const { return outbound_destination_; }
    void set_outbound_destination(std::string dest) { outbound_destination_ = std::move(dest); }
    [[nodiscard]] const std::optional<ReplacementTarget>& replacement_target() const { return replacement_target_; }
    void set_replacement_target(std::optional<ReplacementTarget> target) { replacement_target_ = std::move(target); }

    // rx_data of the request currently driving the setup SM's cascade: set at
    // construction from the inbound INVITE, cleared once that cascade settles
    // (see MessageRouter::process_invite) so the session never holds onto it
    // as ambient state afterward.
    [[nodiscard]] pjsip_rx_data* current_rdata() const { return current_rdata_; }
    void clear_rdata() { current_rdata_ = nullptr; }

    // Call-history events (see ICallEventSink); no-ops when no sink is wired.
    // report_call_answered() also starts the clock report_call_terminated()
    // measures duration from. report_call_updated() is only for an answered
    // call; media-peer changes are reported immediately so early replacements
    // are not lost. report_call_terminated() only ever reports once.
    void report_call_started();
    void report_call_answered();
    void report_call_updated();
    void report_media_peer(std::optional<std::string> peer_call_id);
    void clear_media_peer(std::string_view peer_call_id);
    void report_call_terminated(std::string_view status, std::optional<std::string> failure_reason);

    // Time since report_call_answered() was called, for the dialog-teardown
    // log line -- nullopt before the call was answered.
    [[nodiscard]] std::optional<std::chrono::seconds> established_duration() const;

    void set_negotiated_leg_media(
        Leg leg,
        const Sdp::RtpEndpoint& endpoint,
        Sdp::MediaDirection direction,
        bool codec_changed = false);
    void apply_media_direction(Leg leg, Sdp::MediaDirection direction, bool codec_changed = false);

private:
    friend struct CallSessionTestAccess;

    void send_call_updated();
    [[nodiscard]] std::shared_ptr<MediaBridge> make_media_bridge() const;
    void claim_mod_data(pjsip_inv_session* inv) {
        if (inv != nullptr && ctx_->module_id_ >= 0) {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index) - PJSIP C API, not a constant expr
            inv->mod_data[ctx_->module_id_] = this;
            if (inv->dlg != nullptr) {
                // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index) - PJSIP C API, not a constant expr
                inv->dlg->mod_data[ctx_->module_id_] = this;
            }
        }
    }
    // PJSIP owns both objects beyond CallSession's lifetime, so clear both
    // lookup slots before this session is destroyed.
    void release_mod_data(pjsip_inv_session* inv) {
        if (inv != nullptr && ctx_->module_id_ >= 0) {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index) - PJSIP C API, not a constant expr
            inv->mod_data[ctx_->module_id_] = nullptr;
            if (inv->dlg != nullptr) {
                // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index) - PJSIP C API, not a constant expr
                inv->dlg->mod_data[ctx_->module_id_] = nullptr;
            }
        }
    }

    void record_media_direction(Leg which, Sdp::MediaDirection direction);

    std::string call_id_;
    PjContext* ctx_;
    CallManager* call_manager_;
    pj_pool_t* pool_ = nullptr;
    boost::asio::any_io_executor executor_;

    std::array<CallLeg, 2> legs_;

    std::shared_ptr<MediaBridge> media_bridge_;

    std::string caller_offer_sdp_;
    pjsip_rx_data* current_rdata_;
    pj_uint32_t inbound_max_forwards_;

    std::string request_uri_;
    std::string caller_uri_;
    std::string caller_display_name_;
    std::string outbound_destination_;
    std::optional<ReplacementTarget> replacement_target_;
    std::optional<std::string> media_peer_call_id_;

    // Actions must outlive (so precede) the runners whose machines reference them.
    CallAdmission admission_;
    SetupActions setup_actions_;
    DialogActions dialog_actions_;

    SetupSmRunner setup_sm_;
    DialogSmRunner dialog_sm_;

    std::unique_ptr<OfferAnswerExchange> exchange_;
    OutboundAttemptTimer outbound_attempt_timer_;
    std::string negotiated_offer_;
    std::string negotiated_answer_;

    std::optional<std::chrono::steady_clock::time_point> answered_at_;
    bool terminated_reported_ = false;

    std::optional<std::chrono::steady_clock::time_point> hold_started_at_;
};

} // namespace SbcEngine
