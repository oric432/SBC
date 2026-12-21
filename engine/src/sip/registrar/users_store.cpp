#include "users_store.hpp"

#include <algorithm>
#include <mutex>
#include <utility>

namespace SbcEngine {

void UsersStore::set_snapshot(Protocols::SipUserSnapshot snapshot) {
    std::unordered_set<std::string> local_realms;
    for (const auto& user : snapshot.users) {
        if (user.enabled) {
            local_realms.insert(user.realm);
        }
    }

    const std::unique_lock lock(mutex_);
    snapshot_ = std::move(snapshot);
    local_realms_ = std::move(local_realms);
}

bool UsersStore::is_local_domain(const std::string& realm) const {
    const std::shared_lock lock(mutex_);
    return local_realms_.contains(realm);
}

std::optional<Protocols::SipUser> UsersStore::find(const std::string& username, const std::string& realm) const {
    const std::shared_lock lock(mutex_);
    const auto iter = std::ranges::find_if(snapshot_.users, [&](const auto& user) {
        return user.enabled && user.username == username && user.realm == realm;
    });
    if (iter == snapshot_.users.end()) {
        return std::nullopt;
    }
    return *iter;
}

} // namespace SbcEngine
