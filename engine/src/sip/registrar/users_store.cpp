#include "users_store.hpp"

#include <mutex>

namespace SbcEngine {

void UsersStore::set_snapshot(const Protocols::SipUserSnapshot& snapshot) {
    decltype(users_by_realm_) users_by_realm;
    for (const auto& user : snapshot.users) {
        if (user.enabled) {
            users_by_realm[user.realm].try_emplace(user.username, user);
        }
    }

    const std::unique_lock lock(mutex_);
    users_by_realm_.swap(users_by_realm);
}

bool UsersStore::is_local_domain(const std::string& realm) const {
    const std::shared_lock lock(mutex_);
    return users_by_realm_.contains(realm);
}

const Protocols::SipUser* UsersStore::find_locked(UserKey key) const {
    const auto domain = users_by_realm_.find(key.realm_);
    if (domain == users_by_realm_.end()) {
        return nullptr;
    }
    const auto user = domain->second.find(key.username_);
    return user == domain->second.end() ? nullptr : &user->second;
}

std::optional<Protocols::SipUser> UsersStore::find(const std::string& username, const std::string& realm) const {
    const std::shared_lock lock(mutex_);
    const auto* user = find_locked({.username_ = username, .realm_ = realm});
    return user != nullptr ? std::optional{*user} : std::nullopt;
}

std::optional<Protocols::MaxCalls> UsersStore::find_call_limit(const std::string& username, const std::string& realm)
    const {
    const std::shared_lock lock(mutex_);
    const auto* user = find_locked({.username_ = username, .realm_ = realm});
    return user != nullptr ? std::optional{user->max_calls} : std::nullopt;
}

} // namespace SbcEngine
