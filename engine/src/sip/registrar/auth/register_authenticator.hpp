#pragma once

#include <chrono>
#include <cstddef>
#include <optional>
#include <string>

#include <boost/container_hash/hash.hpp>
#include <boost/multi_index/hashed_index.hpp>
#include <boost/multi_index/key.hpp>
#include <boost/multi_index/sequenced_index.hpp>
#include <boost/multi_index_container.hpp>

#include <pjsip.h>

#include "sip/registrar/auth/register_auth_lockout_tracker.hpp"

namespace SbcEngine {

struct PjContext;
struct RegistrarSettings;
class UsersStore;

// Verifies local REGISTER credentials and owns failure tracking on the SIP thread.
class RegisterAuthenticator {
public:
    RegisterAuthenticator(PjContext* ctx, UsersStore* users_store);
    void set_lockouts(const RegistrarSettings& settings);

    // Returns the authenticated AOR or sends the appropriate SIP response.
    [[nodiscard]] std::optional<std::string> authenticate(pjsip_rx_data* rdata);
    [[nodiscard]] bool is_locked_out(const pjsip_rx_data* rdata) const;
    void sweep(std::chrono::steady_clock::time_point now);

private:
    friend struct RegistrarActionsTestAccess;

    [[nodiscard]] std::optional<std::string> local_domain(const pjsip_rx_data* rdata) const;
    static pj_status_t verify(pjsip_rx_data* rdata, const std::string& realm, int* status_code);
    void record_auth_failure(pjsip_rx_data* rdata, const std::string& realm);
    void respond(pjsip_rx_data* rdata, int status_code, const std::string* challenge_realm = nullptr) const;

    struct FailedRegisterKey {
        RegisterAuthAccountKey account_;
        std::string transaction_key_;
        int cseq_;
        std::string digest_response_;

        bool operator==(const FailedRegisterKey&) const = default;
    };

    struct FailedRegisterKeyHash {
        std::size_t operator()(const FailedRegisterKey& key) const noexcept {
            std::size_t seed = RegisterAuthAccountKeyHash{}(key.account_);
            boost::hash_combine(seed, key.transaction_key_);
            boost::hash_combine(seed, key.cseq_);
            boost::hash_combine(seed, key.digest_response_);
            return seed;
        }
    };

    struct FailedRegister {
        FailedRegisterKey key_;
        std::chrono::steady_clock::time_point expires_at_;
    };

    using FailedRegisterKeyExtractor = boost::multi_index::key<&FailedRegister::key_>;
    using FailedRegisterExpiryIndex = boost::multi_index::sequenced<>;
    using FailedRegisterUniqueIndex =
        boost::multi_index::hashed_unique<FailedRegisterKeyExtractor, FailedRegisterKeyHash>;
    using FailedRegisterIndexes = boost::multi_index::indexed_by<FailedRegisterExpiryIndex, FailedRegisterUniqueIndex>;
    using FailedRegisterCache = boost::multi_index_container<FailedRegister, FailedRegisterIndexes>;

    PjContext* ctx_;
    UsersStore* users_store_;
    RegisterAuthLockoutTracker<std::string> ip_lockout_tracker_;
    RegisterAuthLockoutTracker<RegisterAuthAccountKey, RegisterAuthAccountKeyHash> account_lockout_tracker_;
    FailedRegisterCache failed_registers_;
    std::chrono::steady_clock::time_point next_lockout_sweep_{std::chrono::steady_clock::time_point::min()};
};

} // namespace SbcEngine
