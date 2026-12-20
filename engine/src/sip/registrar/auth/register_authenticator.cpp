#include "register_authenticator.hpp"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <utility>

#include <pj/ctype.h>

#include "core/settings.hpp"
#include "core/utils/log.hpp"
#include "sip/call/pj_context.hpp"
#include "sip/registrar/users_store.hpp"
#include "sip/router/extract_utils.hpp"

namespace SbcEngine {

namespace {

constexpr auto kFailedRegisterWindow = std::chrono::seconds{60};
constexpr std::size_t kMaxFailedRegisters = 16384;
constexpr std::size_t kLockoutCapacity = 4096;

RegisterAuthLockoutPolicy make_lockout_policy(const RegisterAuthLockoutSettings& settings) {
    return {
        .failure_limit_ = static_cast<std::size_t>(std::max(0, settings.failure_limit)),
        .lockout_duration_ = std::chrono::seconds{std::max(0, settings.lockout_duration_s)},
        .capacity_ = kLockoutCapacity,
    };
}

std::string to_std_string(const pj_str_t& str) {
    return {str.ptr, static_cast<std::size_t>(str.slen)};
}

// PJSIP's lookup2 callback has no user-data slot for the registrar's UsersStore.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
UsersStore* g_users_store = nullptr;

pj_status_t lookup_credential(pj_pool_t* pool, const pjsip_auth_lookup_cred_param* param, pjsip_cred_info* cred_info) {
    const std::string username = to_std_string(param->acc_name);
    const std::string realm = to_std_string(param->realm);

    const auto user = g_users_store->find(username, realm);
    if (!user) {
        return PJSIP_EAUTHACCNOTFOUND;
    }

    pj_bzero(cred_info, sizeof(*cred_info));
    pj_strdup2(pool, &cred_info->realm, realm.c_str());
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast) — PJSIP C API (pj_str never mutates the buffer)
    cred_info->scheme = pj_str(const_cast<char*>("Digest"));
    pj_strdup2(pool, &cred_info->username, username.c_str());
    cred_info->data_type = PJSIP_CRED_DATA_DIGEST;
    pj_strdup2(pool, &cred_info->data, user->ha1.c_str());
    cred_info->algorithm_type = PJSIP_AUTH_ALGORITHM_MD5;
    return PJ_SUCCESS;
}

pj_status_t init_auth_server(pj_pool_t* pool, pjsip_auth_srv& auth_srv, const std::string& realm) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast) — PJSIP C API (pj_str never mutates the buffer)
    const pj_str_t realm_str = pj_str(const_cast<char*>(realm.c_str()));
    const pjsip_auth_srv_init_param init_param{
        .realm = &realm_str,
        .lookup2 = &lookup_credential,
        .options = 0,
    };
    return pjsip_auth_srv_init2(pool, &auth_srv, &init_param);
}

const pjsip_digest_credential* digest_credentials(const pjsip_msg* msg, const std::string& realm) {
    for (const auto* auth =
             static_cast<const pjsip_authorization_hdr*>(pjsip_msg_find_hdr(msg, PJSIP_H_AUTHORIZATION, nullptr));
         auth != nullptr;
         auth =
             static_cast<const pjsip_authorization_hdr*>(pjsip_msg_find_hdr(msg, PJSIP_H_AUTHORIZATION, auth->next))) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access) — PJSIP C API
        if (pj_stricmp2(&auth->credential.common.realm, realm.c_str()) == 0) {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access) — PJSIP C API
            return pj_stricmp2(&auth->scheme, "Digest") == 0 ? &auth->credential.digest : nullptr;
        }
    }
    return nullptr;
}

} // namespace

RegisterAuthenticator::RegisterAuthenticator(PjContext* ctx, UsersStore* users_store)
    : ctx_(ctx)
    , users_store_(users_store)
    , ip_lockout_tracker_(make_lockout_policy(RegistrarSettings{}.ip_lockout))
    , account_lockout_tracker_(make_lockout_policy(RegistrarSettings{}.account_lockout)) {
    g_users_store = users_store;
}

void RegisterAuthenticator::set_lockouts(const RegistrarSettings& settings) {
    ip_lockout_tracker_ = RegisterAuthLockoutTracker<std::string>{make_lockout_policy(settings.ip_lockout)};
    account_lockout_tracker_ = RegisterAuthLockoutTracker<RegisterAuthAccountKey, RegisterAuthAccountKeyHash>{
        make_lockout_policy(settings.account_lockout)};
}

std::optional<std::string> RegisterAuthenticator::authenticate(pjsip_rx_data* rdata) {
    const auto realm = local_domain(rdata);
    if (!realm) {
        respond(rdata, PJSIP_SC_NOT_FOUND);
        return std::nullopt;
    }

    int status_code = PJSIP_SC_OK;
    const pj_status_t status = verify(rdata, *realm, &status_code);
    if (status == PJ_SUCCESS) {
        const auto* to_uri = static_cast<pjsip_sip_uri*>(pjsip_uri_get_uri(rdata->msg_info.to->uri));
        const std::string to_user = to_std_string(to_uri->user);
        // A valid Digest must authorize the AOR being registered.
        const auto* credentials = digest_credentials(rdata->msg_info.msg, *realm);
        if (credentials == nullptr || to_std_string(credentials->username) != to_user) {
            respond(rdata, PJSIP_SC_FORBIDDEN);
            return std::nullopt;
        }
        account_lockout_tracker_.clear(
            {.source_ip_ = extract_source_address(rdata), .digest_username_ = to_user, .realm_ = *realm});
        return make_aor(to_user, *realm);
    }
    if (status == PJSIP_EAUTHNOAUTH) {
        respond(rdata, PJSIP_SC_UNAUTHORIZED, &*realm);
        return std::nullopt;
    }
    if (status_code == PJSIP_SC_FORBIDDEN && (status == PJSIP_EAUTHINVALIDDIGEST || status == PJSIP_EAUTHACCNOTFOUND)) {
        record_auth_failure(rdata, *realm);
    }
    // PJSIP leaves the SIP status at 200 when the algorithm is unsupported.
    respond(rdata, status_code >= PJSIP_SC_BAD_REQUEST ? status_code : PJSIP_SC_FORBIDDEN);
    return std::nullopt;
}

bool RegisterAuthenticator::is_locked_out(const pjsip_rx_data* rdata) const {
    auto source_ip = extract_source_address(rdata);
    if (source_ip.empty()) {
        return false;
    }
    const auto now = std::chrono::steady_clock::now();
    if (ip_lockout_tracker_.is_blocked(source_ip, now)) {
        return true;
    }

    const auto realm = local_domain(rdata);
    const auto* credentials = realm ? digest_credentials(rdata->msg_info.msg, *realm) : nullptr;
    return realm && credentials != nullptr && credentials->username.slen > 0 &&
           account_lockout_tracker_.is_blocked(
               {
                   .source_ip_ = std::move(source_ip),
                   .digest_username_ = to_std_string(credentials->username),
                   .realm_ = *realm,
               },
               now);
}

void RegisterAuthenticator::record_auth_failure(pjsip_rx_data* rdata, const std::string& realm) {
    const auto* credentials = digest_credentials(rdata->msg_info.msg, realm);
    auto source_ip = extract_source_address(rdata);
    if (credentials == nullptr || source_ip.empty() || rdata->msg_info.cseq == nullptr ||
        rdata->msg_info.via == nullptr) {
        return;
    }

    const auto* cseq = rdata->msg_info.cseq;
    pj_str_t key{};
    if (pjsip_tsx_create_key(rdata->tp_info.pool, &key, PJSIP_ROLE_UAS, &cseq->method, rdata) != PJ_SUCCESS) {
        return;
    }
    auto owned_key = to_std_string(key);
    // PJSIP's transaction table compares keys case-insensitively.
    std::ranges::transform(owned_key, owned_key.begin(), [](unsigned char byte) {
        return static_cast<char>(pj_tolower(byte));
    });

    auto digest_response = credentials->response.slen > 0 ? to_std_string(credentials->response) : std::string{};
    std::ranges::transform(digest_response, digest_response.begin(), [](unsigned char byte) {
        return static_cast<char>(pj_tolower(byte));
    });

    const auto now = std::chrono::steady_clock::now();
    sweep(now);
    // With stateless replies, cache failed REGISTERs so retransmitted requests count only once toward lockout.
    auto [entry, inserted] = failed_registers_.push_back(
        FailedRegister{
            .key_ =
                {
                    .account_ =
                        {
                            .source_ip_ = std::move(source_ip),
                            .digest_username_ =
                                credentials->username.slen > 0 ? to_std_string(credentials->username) : std::string{},
                            .realm_ = realm,
                        },
                    .transaction_key_ = std::move(owned_key),
                    .cseq_ = cseq->cseq,
                    .digest_response_ = std::move(digest_response),
                },
            .expires_at_ = now + kFailedRegisterWindow,
        });
    if (!inserted) {
        return;
    }
    if (failed_registers_.size() > kMaxFailedRegisters) {
        failed_registers_.pop_front();
    }
    const auto& account = entry->key_.account_;
    const auto& failed_source_ip = account.source_ip_;
    if (ip_lockout_tracker_.record_failure(failed_source_ip, now)) {
        Log::sip()->warn("REGISTER authentication lockout started for source IP {}", failed_source_ip);
    }
    if (!account.digest_username_.empty() && account_lockout_tracker_.record_failure(account, now)) {
        Log::sip()->warn("REGISTER authentication lockout started for an account at source IP {}", failed_source_ip);
    }
}

std::optional<std::string> RegisterAuthenticator::local_domain(const pjsip_rx_data* rdata) const {
    if (users_store_ == nullptr || rdata->msg_info.to == nullptr) {
        return std::nullopt;
    }
    const auto* to_uri = static_cast<pjsip_uri*>(pjsip_uri_get_uri(rdata->msg_info.to->uri));
    if (!PJSIP_URI_SCHEME_IS_SIP(to_uri)) {
        return std::nullopt;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) — PJSIP C API
    std::string host = to_std_string(reinterpret_cast<const pjsip_sip_uri*>(to_uri)->host);
    if (!users_store_->is_local_domain(host)) {
        return std::nullopt;
    }
    return host;
}

pj_status_t RegisterAuthenticator::verify(pjsip_rx_data* rdata, const std::string& realm, int* status_code) {
    pjsip_auth_srv auth_srv;
    if (init_auth_server(rdata->tp_info.pool, auth_srv, realm) != PJ_SUCCESS) {
        *status_code = PJSIP_SC_INTERNAL_SERVER_ERROR;
        return PJSIP_EAUTHACCNOTFOUND;
    }

    *status_code = PJSIP_SC_OK;
    return pjsip_auth_srv_verify(&auth_srv, rdata, status_code);
}

void RegisterAuthenticator::respond(pjsip_rx_data* rdata, int status_code, const std::string* challenge_realm) const {
    if (ctx_ == nullptr || ctx_->endpt_ == nullptr) {
        Log::sip()->error("REGISTER auth response: no endpoint");
        return;
    }
    pjsip_tx_data* tdata = nullptr;
    const pj_status_t create_status = pjsip_endpt_create_response(ctx_->endpt_, rdata, status_code, nullptr, &tdata);
    if (create_status != PJ_SUCCESS) {
        Log::sip()->error("REGISTER auth response: pjsip_endpt_create_response failed ({})", create_status);
        return;
    }
    if (challenge_realm != nullptr) {
        pjsip_auth_srv auth_srv;
        const pj_status_t init_status = init_auth_server(tdata->pool, auth_srv, *challenge_realm);
        if (init_status != PJ_SUCCESS) {
            Log::sip()->error("send_challenge: pjsip_auth_srv_init2 failed ({})", init_status);
            pjsip_tx_data_dec_ref(tdata);
            return;
        }
        // Target clients support Digest without qop.
        pjsip_auth_srv_challenge(&auth_srv, nullptr, nullptr, nullptr, PJ_FALSE, tdata);
    }

    pjsip_response_addr res_addr;
    const pj_status_t addr_status = pjsip_get_response_addr(tdata->pool, rdata, &res_addr);
    if (addr_status != PJ_SUCCESS) {
        Log::sip()->error("REGISTER auth response: pjsip_get_response_addr failed ({})", addr_status);
        pjsip_tx_data_dec_ref(tdata);
        return;
    }
    pjsip_endpt_send_response(ctx_->endpt_, &res_addr, tdata, nullptr, nullptr);
}

void RegisterAuthenticator::sweep(std::chrono::steady_clock::time_point now) {
    // A fixed retention interval keeps insertion order identical to expiration order.
    while (!failed_registers_.empty() && now >= failed_registers_.front().expires_at_) {
        failed_registers_.pop_front();
    }

    // Throttle the full tracker scan because the SIP loop calls this on every poll.
    if (now >= next_lockout_sweep_) {
        ip_lockout_tracker_.sweep(now);
        account_lockout_tracker_.sweep(now);
        next_lockout_sweep_ = now + kFailedRegisterWindow;
    }
}

} // namespace SbcEngine
