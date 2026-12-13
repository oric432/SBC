#pragma once

#include <chrono>
#include <map>
#include <optional>
#include <string>
#include <utility>

#include <pjsip.h>

#include "sip/registrar/register_auth_lockout_tracker.hpp"

namespace SbcEngine {

struct PjContext;
class UsersStore;

class RegisterAuthenticator {
public:
    RegisterAuthenticator(PjContext* ctx, UsersStore* users_store);

    // Returns the authenticated AOR or sends the appropriate SIP response.
    [[nodiscard]] std::optional<std::string> authenticate(pjsip_rx_data* rdata);
    void sweep();

private:
    friend struct RegistrarActionsTestAccess;

    [[nodiscard]] std::optional<std::string> local_domain(pjsip_rx_data* rdata) const;
    static pj_status_t verify(pjsip_rx_data* rdata, const std::string& realm, int* status_code);
    static std::optional<std::string> authenticated_username(pjsip_rx_data* rdata);
    void record_auth_failure(pjsip_rx_data* rdata, const std::string& realm);
    void respond(pjsip_rx_data* rdata, int status_code, const std::string* challenge_realm = nullptr) const;

    PjContext* ctx_;
    UsersStore* users_store_;
    RegisterAuthLockoutTracker auth_lockout_tracker_;
    std::map<std::pair<std::string, int>, std::chrono::steady_clock::time_point> failed_registers_;
    std::chrono::steady_clock::time_point next_auth_sweep_{std::chrono::steady_clock::time_point::min()};
};

} // namespace SbcEngine
