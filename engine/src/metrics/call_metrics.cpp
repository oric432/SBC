#include "call_metrics.hpp"

#include <algorithm>

#include "core/utils/log.hpp"

namespace SbcEngine {

void CallMetrics::session_created() {
    const std::scoped_lock lock(mutex_);
    ++active_;
    ++total_;
    peak_ = std::max(peak_, active_);
}

void CallMetrics::session_removed() {
    const std::scoped_lock lock(mutex_);
    if (active_ > 0) {
        --active_;
    }
    else {
        Log::call()->warn("CallMetrics::session_removed() called with no active sessions; unmatched removal ignored");
    }
}

CallSnapshot CallMetrics::snapshot() const {
    const std::scoped_lock lock(mutex_);
    return {.active_ = active_, .peak_ = peak_, .total_ = total_};
}

} // namespace SbcEngine
