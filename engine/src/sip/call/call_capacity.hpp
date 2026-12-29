#pragma once

#include <cstddef>
#include <string>
#include <unordered_map>

#include "sip/call/call_admission.hpp"

namespace SbcEngine {

// Counts unlimited scopes too so later cap changes include calls already in progress.
class CallCapacity {
public:
    [[nodiscard]] bool has_rule_capacity(const std::string& rule_id, std::size_t limit) const;
    [[nodiscard]] bool has_user_capacity(const std::string& aor, std::size_t limit) const;
    void acquire(const CallAdmission& admission);
    void release(const CallAdmission& admission);

private:
    std::unordered_map<std::string, std::size_t> active_calls_by_rule_;
    std::unordered_map<std::string, std::size_t> active_calls_by_aor_;
};

} // namespace SbcEngine
