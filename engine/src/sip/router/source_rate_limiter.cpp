#include "source_rate_limiter.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

#include <boost/asio/ip/network_v6.hpp>

#include "core/utils/log.hpp"

namespace SbcEngine {

namespace {

constexpr double kHardBurstMultiplier = 2.0;
// UDP spoofing can fill a method's table until a sweep finds a full, idle bucket.
constexpr auto kIdleTimeout = std::chrono::minutes{10};
constexpr auto kCapacitySweepInterval = std::chrono::seconds{1};
constexpr double kOverflowBurst = 10.0;
constexpr double kOverflowRate = 5.0;

std::vector<boost::asio::ip::network_v4> parse_exempt_ipv4(const std::vector<std::string>& cidrs) {
    std::vector<boost::asio::ip::network_v4> networks;
    networks.reserve(cidrs.size());
    for (const auto& cidr : cidrs) {
        boost::system::error_code error;
        const auto ipv4 = boost::asio::ip::make_network_v4(cidr, error);
        if (!error) {
            networks.push_back(ipv4.canonical());
            continue;
        }

        boost::asio::ip::make_network_v6(cidr, error);
        const std::string_view reason = error ? "invalid IP CIDR" : "IPv6 CIDRs are unsupported";
        Log::sip()->warn("Ignoring sip.source_rate_limit.exempt_cidrs entry '{}': {}", cidr, reason);
    }
    return networks;
}

} // namespace

double SourceRateLimiter::Limits::hard_capacity() const {
    return hard_burst_capacity_ ? static_cast<double>(*hard_burst_capacity_)
                                : static_cast<double>(burst_capacity_) * kHardBurstMultiplier;
}

SourceRateLimiter::SourceRateLimiter(const Config& config, std::function<std::chrono::steady_clock::time_point()> now)
    : invite_{.limits_ = config.invite_, .sources_ = {}, .overflow_ = {}}
    , register_{.limits_ = config.register_, .sources_ = {}, .overflow_ = {}}
    , exempt_ipv4_(parse_exempt_ipv4(config.exempt_cidrs_))
    , now_(std::move(now))
    , max_sources_per_method_(config.max_sources_per_method_) {}

bool SourceRateLimiter::is_exempt(const boost::asio::ip::address& source) const {
    if (!source.is_v4()) {
        return false;
    }

    const auto address = source.to_v4();
    return std::ranges::any_of(exempt_ipv4_, [address](const auto& exemption) {
        return boost::asio::ip::network_v4(address, exemption.prefix_length()).network() == exemption.address();
    });
}

void SourceRateLimiter::evict_idle(std::chrono::steady_clock::time_point now, bool needs_capacity) {
    if (!last_sweep_) {
        last_sweep_ = now;
        return;
    }
    const auto sweep_interval = needs_capacity ? kCapacitySweepInterval : kIdleTimeout;
    if (now - *last_sweep_ < sweep_interval) {
        return;
    }

    evict_refilled(invite_, now);
    evict_refilled(register_, now);
    last_sweep_ = now;
}

void SourceRateLimiter::evict_refilled(MethodBuckets& buckets, std::chrono::steady_clock::time_point now) {
    const auto requests_per_second = buckets.limits_.requests_per_second_;
    const auto hard_capacity = buckets.limits_.hard_capacity();
    std::erase_if(buckets.sources_, [now, hard_capacity, requests_per_second](const auto& entry) {
        const auto& bucket = entry.second;
        const auto elapsed = now - bucket.last_refill_;
        const auto hard_tokens =
            bucket.hard_tokens_ + (std::chrono::duration<double>(elapsed).count() * requests_per_second);
        return elapsed >= kIdleTimeout && hard_tokens >= hard_capacity;
    });
}

SourceRateLimiter::Decision SourceRateLimiter::decide_overflow(
    MethodBuckets& buckets,
    std::chrono::steady_clock::time_point now) {
    const auto& limits = buckets.limits_;
    const auto capacity =
        std::min({kOverflowBurst, static_cast<double>(limits.burst_capacity_), limits.hard_capacity()});
    if (!buckets.overflow_) {
        buckets.overflow_.emplace(OverflowBucket{.tokens_ = capacity, .last_refill_ = now});
    }
    auto& bucket = *buckets.overflow_;
    if (now > bucket.last_refill_) {
        const std::chrono::duration<double> elapsed = now - bucket.last_refill_;
        const auto rate = std::min(kOverflowRate, limits.requests_per_second_);
        const auto refill = elapsed.count() * rate;
        bucket.tokens_ = std::min(capacity, bucket.tokens_ + refill);
        bucket.last_refill_ = now;
    }

    if (bucket.tokens_ < 1.0) {
        // Avoid sending SIP responses to potentially spoofed sources when overflow is exhausted.
        return Decision::kDrop;
    }
    bucket.tokens_ -= 1.0;
    return Decision::kAllow;
}

SourceRateLimiter::Decision SourceRateLimiter::decide(const boost::asio::ip::address& source, MethodClass method) {
    if (is_exempt(source)) {
        return Decision::kAllow;
    }

    auto& method_buckets = method == MethodClass::kInvite ? invite_ : register_;
    const auto& limits = method_buckets.limits_;
    const auto burst_capacity = limits.burst_capacity_;
    const auto requests_per_second = limits.requests_per_second_;
    if (burst_capacity == 0 || !std::isfinite(requests_per_second) || requests_per_second < 0.0) {
        return Decision::kDrop;
    }

    const auto now = now_();
    auto& sources = method_buckets.sources_;
    const bool needs_capacity = sources.size() >= max_sources_per_method_ && !sources.contains(source);
    evict_idle(now, needs_capacity);
    const auto capacity = static_cast<double>(burst_capacity);
    const auto hard_capacity = limits.hard_capacity();
    auto entry = sources.find(source);
    if (entry == sources.end()) {
        if (sources.size() >= max_sources_per_method_) {
            // Admit some new sources during saturation without growing the table.
            return decide_overflow(method_buckets, now);
        }
        entry =
            sources.try_emplace(source, Bucket{.tokens_ = capacity, .hard_tokens_ = hard_capacity, .last_refill_ = now})
                .first;
    }
    auto& bucket = entry->second;
    if (now > bucket.last_refill_) {
        const std::chrono::duration<double> elapsed = now - bucket.last_refill_;
        const auto refill = elapsed.count() * requests_per_second;
        bucket.tokens_ = std::min(capacity, bucket.tokens_ + refill);
        bucket.hard_tokens_ = std::min(hard_capacity, bucket.hard_tokens_ + refill);
        bucket.last_refill_ = now;
    }

    if (bucket.hard_tokens_ < 1.0) {
        return Decision::kDrop;
    }
    bucket.hard_tokens_ -= 1.0;
    if (bucket.tokens_ < 1.0) {
        return Decision::kThrottle;
    }
    bucket.tokens_ -= 1.0;
    return Decision::kAllow;
}

} // namespace SbcEngine
