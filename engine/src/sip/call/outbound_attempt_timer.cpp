#include "outbound_attempt_timer.hpp"

#include "core/utils/log.hpp"

namespace SbcEngine {

OutboundAttemptTimer::OutboundAttemptTimer(
    const boost::asio::any_io_executor& executor,
    std::string call_id,
    TimeoutCallback timeout_callback)
    : timer_(executor)
    , deadline_(
          std::make_shared<DeadlineState>(
              DeadlineState{.active_generation_ = std::nullopt, .timeout_callback_ = std::move(timeout_callback)}))
    , call_id_(std::move(call_id)) {}

OutboundAttemptTimer::~OutboundAttemptTimer() {
    deadline_->active_generation_.reset();
}

std::uint64_t OutboundAttemptTimer::arm(std::chrono::steady_clock::duration timeout) {
    const std::uint64_t generation = ++generation_;
    deadline_->active_generation_ = generation;
    timer_.expires_after(timeout);
    timer_.async_wait([deadline = deadline_, call_id = call_id_, generation](const boost::system::error_code& error) {
        if (error || deadline->active_generation_ != generation) {
            return;
        }
        ++deadline->timeout_count_;
        Log::call()->warn("[{}] outbound attempt {} timed out", call_id, generation);
        deadline->timeout_callback_(generation);
    });
    return generation;
}

void OutboundAttemptTimer::cancel() {
    deadline_->active_generation_.reset();
    timer_.cancel();
}

bool OutboundAttemptTimer::is_current(std::uint64_t generation) const {
    return deadline_->active_generation_ && *deadline_->active_generation_ == generation;
}

} // namespace SbcEngine
