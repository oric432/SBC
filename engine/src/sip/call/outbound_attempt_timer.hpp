#pragma once

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/steady_timer.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace SbcEngine {

// Owns the deadline for the current outbound B-leg attempt.
class OutboundAttemptTimer {
public:
    using TimeoutCallback = std::function<void(std::uint64_t)>;

    OutboundAttemptTimer(
        const boost::asio::any_io_executor& executor,
        std::string call_id,
        TimeoutCallback timeout_callback);
    ~OutboundAttemptTimer();

    OutboundAttemptTimer(const OutboundAttemptTimer&) = delete;
    OutboundAttemptTimer& operator=(const OutboundAttemptTimer&) = delete;
    OutboundAttemptTimer(OutboundAttemptTimer&&) = delete;
    OutboundAttemptTimer& operator=(OutboundAttemptTimer&&) = delete;

    [[nodiscard]] std::uint64_t arm(std::chrono::steady_clock::duration timeout);
    void cancel();
    [[nodiscard]] bool is_current(std::uint64_t generation) const;

private:
    friend struct CallSessionTestAccess;

    struct DeadlineState {
        std::optional<std::uint64_t> active_generation_;
        TimeoutCallback timeout_callback_;
        std::size_t timeout_count_ = 0;
    };

    boost::asio::steady_timer timer_;
    std::shared_ptr<DeadlineState> deadline_;
    std::string call_id_;
    std::uint64_t generation_ = 0;
};

} // namespace SbcEngine
