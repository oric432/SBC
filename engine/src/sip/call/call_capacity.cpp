#include "call_capacity.hpp"

#include <cassert>

namespace SbcEngine {

namespace {

bool has_scope_capacity(
    const std::unordered_map<std::string, std::size_t>& counts,
    const std::string& key,
    std::size_t limit) {
    if (limit == 0) {
        return true;
    }
    const auto count = counts.find(key);
    return count == counts.end() || count->second < limit;
}

void release_slot(std::unordered_map<std::string, std::size_t>& counts, const std::string& key) {
    const auto iter = counts.find(key);
    if (iter == counts.end() || iter->second == 0) {
        assert(false && "An active session must own a quota slot");
        return;
    }
    if (--iter->second == 0) {
        counts.erase(iter);
    }
}

} // namespace

bool CallCapacity::has_rule_capacity(const std::string& rule_id, std::size_t limit) const {
    return has_scope_capacity(active_calls_by_rule_, rule_id, limit);
}

bool CallCapacity::has_user_capacity(const std::string& aor, std::size_t limit) const {
    return has_scope_capacity(active_calls_by_aor_, aor, limit);
}

void CallCapacity::acquire(const CallAdmission& admission) {
    if (const auto& route = admission.selected_route_) {
        ++active_calls_by_rule_[route->id];
    }
    if (const auto& aor = admission.caller_aor_) {
        ++active_calls_by_aor_[*aor];
    }
}

void CallCapacity::release(const CallAdmission& admission) {
    if (const auto& route = admission.selected_route_) {
        release_slot(active_calls_by_rule_, route->id);
    }
    if (const auto& aor = admission.caller_aor_) {
        release_slot(active_calls_by_aor_, *aor);
    }
}

} // namespace SbcEngine
