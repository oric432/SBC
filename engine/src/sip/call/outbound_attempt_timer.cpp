#include "outbound_attempt_timer.hpp"

#include <utility>

#include "core/utils/log.hpp"

namespace SbcEngine {

OutboundAttemptTimer::OutboundAttemptTimer(
    pjsip_endpoint* endpoint,
    std::string call_id,
    TimeoutCallback timeout_callback)
    : endpoint_(endpoint)
    , timeout_callback_(std::move(timeout_callback))
    , call_id_(std::move(call_id)) {
    pj_timer_entry_init(&timer_, 0, this, &OutboundAttemptTimer::on_expiry);
}

OutboundAttemptTimer::~OutboundAttemptTimer() {
    cancel();
}

std::optional<std::uint64_t> OutboundAttemptTimer::arm(std::chrono::milliseconds timeout) {
    cancel();
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(timeout);
    const pj_time_val delay = {
        .sec = static_cast<long>(seconds.count()),
        .msec = static_cast<long>((timeout - seconds).count()),
    };
    const auto status = pjsip_endpt_schedule_timer(endpoint_, &timer_, &delay);
    if (status != PJ_SUCCESS) {
        Log::sip()->error("[{}] scheduling outbound attempt timer failed ({})", call_id_, status);
        return std::nullopt;
    }
    active_generation_ = ++generation_;
    return active_generation_;
}

void OutboundAttemptTimer::cancel() {
    if (pj_timer_entry_running(&timer_) != PJ_FALSE) {
        pjsip_endpt_cancel_timer(endpoint_, &timer_);
    }
    active_generation_.reset();
}

bool OutboundAttemptTimer::is_current(std::uint64_t generation) const {
    return active_generation_ == generation;
}

void OutboundAttemptTimer::on_expiry(pj_timer_heap_t* /*heap*/, pj_timer_entry* entry) {
    auto& timer = *static_cast<OutboundAttemptTimer*>(entry->user_data);
    if (!timer.active_generation_) {
        return;
    }
    const auto generation = *timer.active_generation_;
    ++timer.timeout_count_;
    Log::call()->warn("[{}] outbound attempt {} timed out", timer.call_id_, generation);
    timer.timeout_callback_(generation);
}

} // namespace SbcEngine
