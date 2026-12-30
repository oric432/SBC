#include "message_router.hpp"

#include <pjsip_ua.h>

#include "sip/call/call_manager.hpp"
#include "sip/call/call_session.hpp"
#include "sip/router/extract_utils.hpp"
#include "sip/sm/events.hpp"
#include "sip/stack/inv_session.hpp"

namespace SbcEngine {

namespace {

// Per pjsip's on_rx_reinvite contract a non-PJ_SUCCESS return auto-answers
// with the active SDP, so a rejection must be sent explicitly.
void reject_reinvite(pjsip_inv_session* inv, pjsip_rx_data* rdata, int status_code) {
    Inv::answer_request(inv, rdata, status_code);
}

} // namespace
bool MessageRouter::is_register_locked_out(const pjsip_rx_data* request) const {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access) — PJSIP receive-request callback
    return request->msg_info.msg->line.req.method.id == PJSIP_REGISTER_METHOD &&
           registrar_actions_.is_locked_out(request);
}

bool MessageRouter::on_rx_request(pjsip_rx_data* request) {
    const std::string method = extract_method(request);
    const pjsip_dialog* dialog = pjsip_rdata_get_dlg(request);
    if (method == "ACK") {
        request_actions_.handle_unmatched_ack(request);
        return true;
    }
    if (method == "CANCEL") {
        request_actions_.handle_unmatched_dialog_request(request);
        return true;
    }
    if (has_replaces_header(request) && (method != "INVITE" || dialog != nullptr)) {
        request_actions_.reject_bad_request(request);
        return true;
    }
    if (dialog != nullptr) {
        // PJSIP's existing dialog usages own every in-dialog method except
        // REFER, which this module claims and dispatches from on_tsx_state.
        return method == "REFER";
    }

    if (method == "INVITE") {
        process_invite(request);
    }
    else if (method == "OPTIONS") {
        process_options(request);
    }
    else if (method == "REGISTER") {
        process_register(request);
    }
    else if (method == "BYE") {
        request_actions_.handle_unmatched_dialog_request(request);
    }
    else if (method == "REFER") {
        request_actions_.reject_out_of_dialog_refer(request);
    }
    else {
        request_actions_.reject_unsupported_method(request);
    }
    return true;
}

void MessageRouter::on_rx_refer(pjsip_rx_data* request) {
    pjsip_dialog* dialog = pjsip_rdata_get_dlg(request);
    auto* session = call_manager_->find_by_dialog(dialog);
    if (session == nullptr) {
        pjsip_dlg_respond(dialog, request, PJSIP_SC_CALL_TSX_DOES_NOT_EXIST, nullptr, nullptr, nullptr);
        return;
    }
    if (!session->setup_sm().is_established()) {
        pjsip_dlg_respond(dialog, request, PJSIP_SC_CALL_TSX_DOES_NOT_EXIST, nullptr, nullptr, nullptr);
        return;
    }

    const Leg leg = session->leg(Leg::kCaller).dialog_ == dialog ? Leg::kCaller : Leg::kCallee;
    session->dialog_actions().set_pending_refer(request);
    const bool handled = session->dialog_sm().process_event(ReferReceived{leg});
    session->dialog_actions().set_pending_refer(nullptr);
    if (!handled) {
        pjsip_dlg_respond(dialog, request, PJSIP_SC_CALL_TSX_DOES_NOT_EXIST, nullptr, nullptr, nullptr);
    }
}

void MessageRouter::on_inv_state_changed(pjsip_inv_session* inv, pjsip_rx_data* request, pjsip_event_id_e source) {
    auto* session = call_manager_->find_by_inv(inv);
    if (session == nullptr) {
        // A timed-out target can send 200 OK after failover, so send BYE once PJSIP has ACKed its dialog.
        if (inv != nullptr && inv->role == PJSIP_ROLE_UAC && inv->cancelling != PJ_FALSE &&
            inv->state == PJSIP_INV_STATE_CONFIRMED) {
            Inv::end_session(inv, PJSIP_SC_REQUEST_TERMINATED);
        }
        return;
    }
    if (session->setup_sm().is_established()) {
        session->dialog_actions().on_leg_state_changed(inv, request);
    }
    else if (!session->setup_sm().is_done()) {
        session->setup_actions().on_leg_state_changed(inv, request, source);
    }
}

pj_status_t
MessageRouter::on_rx_reinvite(pjsip_inv_session* inv, const pjmedia_sdp_session* offer, pjsip_rx_data* rdata) {
    auto* session = call_manager_->find_by_inv(inv);
    if (session == nullptr) {
        reject_reinvite(inv, rdata, PJSIP_SC_CALL_TSX_DOES_NOT_EXIST);
        return PJ_SUCCESS;
    }
    if (!session->setup_sm().is_established()) {
        reject_reinvite(inv, rdata, PJSIP_SC_CALL_TSX_DOES_NOT_EXIST);
        return PJ_SUCCESS;
    }

    const Leg leg = session->leg_for(inv);
    const std::string sdp = offer != nullptr ? Sdp::serialize(offer) : std::string{};
    // The response must be built from this rdata (see Inv::answer_request),
    // but the SM's ReinviteReceived event stays pjsip-free, so the handler
    // holds it for the duration of this dispatch only.
    session->dialog_actions().set_pending_reinvite(rdata);
    const bool handled = session->dialog_sm().process_event(ReinviteReceived{.sdp_ = sdp, .leg_ = leg});
    session->dialog_actions().set_pending_reinvite(nullptr);
    if (!handled) {
        reject_reinvite(inv, rdata, PJSIP_SC_INTERNAL_SERVER_ERROR);
        return PJ_SUCCESS;
    }
    // Offerless re-INVITE: deliberately return non-PJ_SUCCESS so pjsip
    // auto-negotiates, invoking on_create_offer for the 200 OK and
    // on_media_update once the answer arrives in the ACK.
    return offer != nullptr ? PJ_SUCCESS : PJ_EIGNORED;
}

void MessageRouter::on_rx_offer(pjsip_inv_session* inv, const pjmedia_sdp_session* offer, pjsip_rx_data* rdata) {
    // Only UPDATE reaches here in practice: pjsip claims the initial INVITE's
    // offer and every re-INVITE offer via on_rx_reinvite before this fires.
    if (extract_method(rdata) != "UPDATE") {
        return;
    }
    auto* session = call_manager_->find_by_inv(inv);
    if (session == nullptr) {
        return;
    }
    // PJSIP already enforces RFC 3311 S5.1 per leg before on_rx_offer2 ever
    // fires (sip_inv.c's inv_respond_incoming_update: 491/500 while that leg's
    // own negotiator isn't DONE) -- this only gates our own media readiness.
    // early_media_relayed() is true once the early answer went out *and* the
    // bridge is armed (#219), which is exactly what negotiate_mid_dialog_offer()
    // needs from the other leg (#211).
    const bool early_media_active = session->exchange() != nullptr && session->exchange()->early_media_relayed();
    if (!session->setup_sm().is_established() && !early_media_active) {
        return;
    }

    const Leg leg = session->leg_for(inv);
    const std::string sdp = offer != nullptr ? Sdp::serialize(offer) : std::string{};
    session->dialog_sm().process_event(UpdateReceived{.sdp_ = sdp, .leg_ = leg});
    // An early-dialog UPDATE shares DialogSm with the confirmed phase (#116),
    // but nothing else drives that machine until setup reaches Established --
    // a kFailed here would otherwise leave it wedged in Terminating. Hand
    // teardown back to the machine that's actually still running the call.
    if (!session->setup_sm().is_established() && session->dialog_sm().is_terminating()) {
        session->setup_sm().process_event(Setup::ExchangeFinished{ExchangeOutcome::kFailed});
    }
}

void MessageRouter::on_create_offer(pjsip_inv_session* inv, pjmedia_sdp_session** offer) {
    auto* session = call_manager_->find_by_inv(inv);
    if (session != nullptr && session->setup_sm().is_established()) {
        session->dialog_actions().on_create_offer(inv, offer);
    }
}

void MessageRouter::on_inv_media_update(pjsip_inv_session* inv, pj_status_t status) {
    auto* session = call_manager_->find_by_inv(inv);
    if (session != nullptr && session->setup_sm().is_established()) {
        session->dialog_actions().on_media_update(inv, status);
    }
}

void MessageRouter::process_invite(pjsip_rx_data* request) {
    if (auto* session = request_actions_.create_call(request)) {
        session->setup_sm().process_event(Setup::Requested{});
        session->clear_rdata();
    }
}

void MessageRouter::process_options(pjsip_rx_data* request) {
    options_actions_.set_request(request);
    options_sm_.reset(extract_call_id(request));
    options_sm_.process_event(MessageReceived{});
}

void MessageRouter::process_register(pjsip_rx_data* request) {
    registrar_actions_.handle(request);
}

void MessageRouter::process_pending_media_events() {
    call_manager_->process_pending_rtp_inactivity();
    // Scans for call timeouts only when enabled
    if (ctx_->config_.max_hold_duration_s_ > 0) {
        call_manager_->process_pending_hold_timeouts();
    }

    call_manager_->process_pending_replacements();
    call_manager_->purge_scheduled();
    // Authentication state must expire even when binding sweeps are disabled.
    registrar_actions_.sweep_authentication(std::chrono::steady_clock::now());
    registrar_actions_.process_pending_binding_sweep();
    if (bindings_ != nullptr) {
        bindings_->refresh_metrics(std::chrono::steady_clock::now());
    }
}
} // namespace SbcEngine
