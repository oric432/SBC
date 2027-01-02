#pragma once

#include <cstddef>
#include <string>
#include <cstdint>
#include <optional>

#include "protocols/sip_routes.hpp"
#include "protocols/supported_codecs.hpp"
#include "sip/sm/leg.hpp"

namespace SbcEngine {

enum class ExchangeOutcome : std::uint8_t { kPending, kCommitted, kRolledBack, kFailed, kRetryableTransportFailure };

// Fully resolved target data for one outbound setup attempt.
struct RouteAttempt {
    Protocols::SipRouteTargetKind target_kind_ = Protocols::SipRouteTargetKind::kSip;
    int timeout_ms_ = Protocols::kDefaultTargetTimeoutMs;
    std::string destination_;
    std::optional<Protocols::SupportedCodec> required_codec_;
    bool failoverable_ = true;
    bool has_successor_ = false;
};

// Protocol-independent setup lifecycle and exchange outcomes.
namespace Setup {
struct Requested {};
struct RouteFound {
    RouteAttempt attempt_;
};
struct RetryRoute {};
struct RouteFailed {};
struct RouteRejected {};
struct LoopDetected {};
struct CodecMismatch {};
struct ProgressReceived {
    int status_code_ = 0;
    bool has_early_answer_ = false;
};
struct ProgressRelayed {};
struct ExchangeFinished {
    ExchangeOutcome outcome_;
};
struct AttemptTimedOut {
    std::uint64_t generation_ = 0;
};
struct CancelRequested {};
struct CancellationCompleted {};
struct Cleanup {};
} // namespace Setup

struct Cleanup {};

// Dialog SM Events
namespace Dialog {
struct ExchangeFinished {
    ExchangeOutcome outcome_;
};
} // namespace Dialog

struct ByeReceived {
    Leg leg_ = Leg::kCaller;
};

struct ReinviteReceived {
    std::string sdp_;
    Leg leg_ = Leg::kCaller;
};

struct UpdateReceived {
    std::string sdp_;
    Leg leg_ = Leg::kCaller;
};

struct ReferReceived {
    Leg leg_ = Leg::kCaller;
};

enum class ReferOutcome : std::uint8_t { kSucceeded, kFailed };

struct ReferCompleted {
    ReferOutcome outcome_;
};

enum class TerminationReason : std::uint8_t {
    kEngineRequested,
    kReplaced,
    kHoldTimeout,
    kRtpInactivity,
    kMediaNegotiationFailed
};

struct CallReplaced {};

struct CallError {
    TerminationReason reason_ = TerminationReason::kEngineRequested;
};

struct CallTimedOut {
    TerminationReason reason_ = TerminationReason::kHoldTimeout;
};

struct CallEnded {};

// Stateless/Simple Message SM Events
struct MessageReceived {};

struct ResponseSent {};

} // namespace SbcEngine
