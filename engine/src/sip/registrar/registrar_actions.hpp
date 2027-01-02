#pragma once

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <boost/asio/any_io_executor.hpp>
#include <pjsip.h>

#include "metrics/registration_metrics.hpp"
#include "sip/call/pj_context.hpp"
#include "sip/registrar/binding_store.hpp"
#include "sip/registrar/i_registration_sink.hpp"
#include "sip/registrar/auth/register_authenticator.hpp"

namespace SbcEngine {

class RtpInactivityTimer;

struct RegistrarConfig {
    int min_expires_s_;
    int max_expires_s_;
    int binding_sweep_interval_s_;
};

// Handles binding updates and responses for authenticated REGISTER requests.
// Holds PjContext* (not pjsip_endpoint* directly) and reads ctx_->endpt_
// lazily: MessageRouter -- and therefore this object -- is constructed in
// SbcApp's member-init list, before SbcApp::init() populates ctx_.endpt_
// (see OptionsActions for the same requirement). config_ is a pointer to
// SbcApp's own member for the identical reason -- it isn't populated until
// well into SbcApp::init(), well after this object is constructed, but it's
// always valid by the time a REGISTER actually arrives. sink_ starts null
// and is wired up later still, via set_registration_sink() --
// ControlPlaneClient itself isn't constructed until after MessageRouter (and
// the RegistrarActions it owns) already is.
class RegistrarActions {
public:
    RegistrarActions(
        PjContext* ctx,
        UsersStore* users_store,
        BindingStore* binding_store,
        RegistrarConfig* config,
        RegistrationMetrics& metrics);

    [[nodiscard]] bool is_locked_out(const pjsip_rx_data* rdata) const { return authenticator_.is_locked_out(rdata); }

    void handle(pjsip_rx_data* rdata);
    void set_lockouts(const RegistrarSettings& settings) { authenticator_.set_lockouts(settings); }
    void set_registration_sink(IRegistrationSink* sink) { sink_ = sink; }

    // A single Asio timer requests periodic sweeps of BindingStore's expired
    // entries, mirroring CallManager::start_rtp_inactivity_timer()'s pattern
    // (RtpInactivityTimer is a generic periodic-scan-request timer despite
    // its RTP-specific name/location). The actual sweep runs in
    // process_pending_binding_sweep() on the SIP thread, where BindingStore
    // is otherwise exclusively touched.
    void start_binding_sweep_timer(
        const boost::asio::any_io_executor& executor,
        std::chrono::steady_clock::duration interval);
    void stop_binding_sweep_timer();
    void process_pending_binding_sweep();
    void refresh_metrics(std::chrono::steady_clock::time_point now);
    void sweep_authentication(std::chrono::steady_clock::time_point now);

    // Whether a binding's state change is significant enough to mirror to
    // the control plane, rather than a plain refresh with nothing new to
    // report. `previous` is nullopt for a binding that didn't exist before
    // this REGISTER. A pure state-change rule alone would let a live
    // binding's mirrored expiry lapse while the phone keeps refreshing it --
    // RegistrationsTable.tsx renders a past expiresAt as "stale" -- so the
    // half-granted-lifetime floor exists to keep re-mirroring a still-live
    // registration even when nothing else changed. Public and static so it's
    // testable without PJSIP.
    [[nodiscard]] static bool should_mirror(
        const std::optional<Binding>& previous,
        const Binding& incoming,
        bool removed,
        std::chrono::steady_clock::time_point now);

private:
    friend struct RegistrarActionsTestAccess;

    void publish_metrics(std::chrono::steady_clock::time_point now) const;
    void process_registration(pjsip_rx_data* rdata, const std::string& aor);
    // True (having sent 423 + Min-Expires) if some contact's requested expiry
    // is below config_->min_expires_s_. Expires: 0 (de-registration) is
    // exempt -- the floor doesn't apply to it.
    bool reject_if_too_brief(
        pjsip_rx_data* rdata,
        const std::vector<pjsip_contact_hdr*>& contacts,
        std::optional<int> top_level_expires);
    void respond(pjsip_rx_data* rdata, int status_code);
    // 200 OK listing every live binding currently on file for `aor`.
    void send_ok(pjsip_rx_data* rdata, const std::string& aor);
    // Finalizes mirrored_at_ on every binding in `new_bindings` (in place)
    // and returns which ones should_mirror() says to actually mirror, in the
    // same order -- must run before apply_contacts() overwrites `aor`'s
    // stored bindings.
    [[nodiscard]] std::vector<bool> decide_mirrors(
        const std::string& aor,
        std::vector<Binding>& new_bindings,
        std::chrono::steady_clock::time_point now) const;
    void mirror_registration(
        const std::string& aor,
        const Binding& binding,
        bool removed,
        const std::optional<std::string>& user_agent);

    PjContext* ctx_;
    RegisterAuthenticator authenticator_;
    BindingStore* binding_store_;
    IRegistrationSink* sink_ = nullptr;
    RegistrarConfig* config_;
    // Borrowed from Metrics, which outlives registrar processing.
    RegistrationMetrics& metrics_;
    std::optional<std::chrono::steady_clock::time_point> next_metrics_refresh_;
    std::shared_ptr<RtpInactivityTimer> binding_sweep_timer_;
};

} // namespace SbcEngine
