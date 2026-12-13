#pragma once

#include <chrono>
#include <cstddef>
#include <deque>
#include <optional>
#include <string>
#include <unordered_map>

#include <boost/container_hash/hash.hpp>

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
    void evict_oldest_failed_register();
    void respond(pjsip_rx_data* rdata, int status_code, const std::string* challenge_realm = nullptr) const;

    struct FailedRegisterKey {
        std::string source_ip_;
        std::string transaction_key_;
        int cseq_;

        bool operator==(const FailedRegisterKey&) const = default;
    };

    struct FailedRegisterKeyHash {
        std::size_t operator()(const FailedRegisterKey& key) const noexcept {
            std::size_t seed = 0;
            boost::hash_combine(seed, key.source_ip_);
            boost::hash_combine(seed, key.transaction_key_);
            boost::hash_combine(seed, key.cseq_);
            return seed;
        }
    };

    PjContext* ctx_;
    UsersStore* users_store_;
    RegisterAuthLockoutTracker auth_lockout_tracker_;
    std::unordered_map<FailedRegisterKey, std::chrono::steady_clock::time_point, FailedRegisterKeyHash>
        failed_registers_;
    std::deque<FailedRegisterKey> failed_register_expiry_order_;
    std::chrono::steady_clock::time_point next_lockout_sweep_{std::chrono::steady_clock::time_point::min()};
};

} // namespace SbcEngine
