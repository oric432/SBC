#pragma once

#include <chrono>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <utility>

#include <pjsip.h>

#include "sip/registrar/register_auth_lockout_tracker.hpp"

namespace SbcEngine {

struct PjContext;
class UsersStore;

// Verifies local REGISTER credentials and owns failure tracking on the SIP thread.
class RegisterAuthenticator {
public:
    RegisterAuthenticator(PjContext* ctx, UsersStore* users_store);

    // Returns the authenticated AOR or sends the appropriate SIP response.
    [[nodiscard]] std::optional<std::string> authenticate(pjsip_rx_data* rdata);
    [[nodiscard]] bool is_locked_out(const pjsip_rx_data* rdata) const;
    void sweep(std::chrono::steady_clock::time_point now);

private:
    friend struct RegistrarActionsTestAccess;

    [[nodiscard]] std::optional<std::string> local_domain(const pjsip_rx_data* rdata) const;
    static pj_status_t verify(pjsip_rx_data* rdata, const std::string& realm, int* status_code);
    static std::optional<std::string> authenticated_username(pjsip_rx_data* rdata);
    void record_auth_failure(pjsip_rx_data* rdata, const std::string& realm);
    void respond(pjsip_rx_data* rdata, int status_code, const std::string* challenge_realm = nullptr) const;

    PjContext* ctx_;
    UsersStore* users_store_;
    RegisterAuthLockoutTracker auth_lockout_tracker_;
    std::map<std::pair<std::string, int>, std::chrono::steady_clock::time_point> failed_registers_;
    std::deque<std::pair<std::string, int>> failed_register_expiry_order_;
    std::chrono::steady_clock::time_point next_lockout_sweep_{std::chrono::steady_clock::time_point::min()};
};

} // namespace SbcEngine
