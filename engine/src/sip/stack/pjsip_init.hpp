#pragma once

#include <cstdint>
#include <string>

#include <pjlib.h>
#include <pjsip.h>

#include "core/settings.hpp"
#include "core/utils/error.hpp"
#include "sip/ingress/sip_ingress_handler.hpp"
#include "sip/route_health/options_probe.hpp"

namespace SbcEngine {

class MessageRouter;

constexpr uint16_t kDefaultSipPort = 5060;
constexpr int kDefaultInviteTimeoutMs = 32000; // matches PJSIP's own default (PJSIP_TD_TIMEOUT)
constexpr int kDefaultRtpInactivityTimeoutSeconds = 60;
constexpr int kDefaultMaxHoldDurationSeconds = 0;

// Runtime configuration for the PJSIP stack.
struct PjsipConfig {
    std::string bind_ip_ = "0.0.0.0"; // interface the SIP UDP transport binds to
    // Address advertised in rewritten SDP and Contact headers (must be routable
    // by peers, never "0.0.0.0"). Sourced from Settings::sip.advertised_address,
    // falling back to Settings::sip.address if unset — see SbcApp::init_pjsip.
    std::string local_ip_ = "127.0.0.1";
    uint16_t sip_port_ = kDefaultSipPort;
    int pjsip_log_level_ = 0; // native PJSIP log verbosity (0 = disabled), see Settings::pjsip_log_level
    std::string identity_user_ = "sbc"; // user part of our own Contact/From URI, see Settings::sip_identity_user
    // How long to wait for a final response to an outbound INVITE before PJSIP
    // times out the transaction (surfaces as cause 408), see Settings::invite_timeout_ms.
    int invite_timeout_ms_ = kDefaultInviteTimeoutMs;
    int rtp_inactivity_timeout_s_ = kDefaultRtpInactivityTimeoutSeconds;
    int max_hold_duration_s_ = kDefaultMaxHoldDurationSeconds;
    SipHealthProbeSettings health_probe_{};

    // "<sip:{identity_user_}@{local_ip_}:{sip_port_}>" — the SBC's own reachable
    // address, used as Contact/From on legs it originates or answers.
    [[nodiscard]] std::string own_contact_uri() const;

    // "<sip:{user}@{local_ip_}:{sip_port_}>" (or `"{display_name}" <...>` when
    // display_name is non-empty) — used as From on the outbound leg towards a
    // callee, so the SBC stays transparent about caller identity while the
    // host part still resolves back to the SBC itself, not the caller's own
    // (possibly private/unreachable) address. Never used for Contact: that
    // must stay own_contact_uri() so in-dialog requests keep routing through
    // the SBC.
    [[nodiscard]] std::string caller_facing_from_uri(const std::string& display_name, const std::string& user) const;
};

// RAII wrapper around the low-level PJSIP C stack.
//
// Owns the endpoint, caching pool, UDP transport and our receive modules.
// The stack runs single-threaded: run() drives pjsip_endpt_handle_events() on
// the calling thread, and all SIP callbacks (and therefore all state-machine
// access) happen on that thread.
class PjsipStack {
public:
    PjsipStack() = default;
    ~PjsipStack();

    PjsipStack(const PjsipStack&) = delete;
    PjsipStack& operator=(const PjsipStack&) = delete;
    PjsipStack(PjsipStack&&) = delete;
    PjsipStack& operator=(PjsipStack&&) = delete;

    // Bring up PJLib, the endpoint, the UDP transport and the SIP modules.
    VoidResult init(const PjsipConfig& config, const SipSourceRateLimitSettings& source_limits = {});

    // Drive the SIP event loop until stop() is called (blocking).
    void run(RoutesStore& routes);

    // Ask run() to return. Only safe to call from the same thread that calls run()
    // (e.g. a signal handler installed via std::signal on that thread) -- it clears
    // router_ without synchronization against run()'s and the PJSIP callbacks' reads
    // of it, so a genuinely cross-thread caller would race those reads.
    void stop();

    // Tear the stack down. Called automatically by the destructor.
    void shutdown();

    [[nodiscard]] SipIngressHandler& ingress_handler() { return ingress_handler_; }

    [[nodiscard]] OptionsProbe& options_probe() { return options_probe_; }

    void set_router(MessageRouter* router) { router_ = router; }

    [[nodiscard]] pjsip_endpoint* endpt() const { return endpt_; }
    [[nodiscard]] int module_id() const { return module_.id; }
    [[nodiscard]] pjsip_module* module() { return &module_; }
    [[nodiscard]] MessageRouter* router() const { return router_; }

private:
    VoidResult start_transport(const PjsipConfig& config);

    bool initialized_ = false;
    volatile bool running_ = false;

    pj_caching_pool caching_pool_{};
    pjsip_endpoint* endpt_ = nullptr;
    MessageRouter* router_ = nullptr;
    pjsip_module module_{};
    pjsip_module ingress_module_{};
    SipHealthProbeSettings health_probe_{};
    OptionsProbe options_probe_;
    SipIngressHandler ingress_handler_{nullptr, SipSourceRateLimitSettings{}};
};

} // namespace SbcEngine
