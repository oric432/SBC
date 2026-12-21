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
constexpr std::size_t kOverflowSources = 10;

std::vector<boost::asio::ip::network_v4> parse_exempt_ipv4(const std::vector<std::string>& cidrs) {
    std::vector<boost::asio::ip::network_v4> networks;
    networks.reserve(cidrs.size());
    for (const auto& cidr : cidrs) {
        boost::system::error_code ipv4_error;
        const auto ipv4 = boost::asio::ip::make_network_v4(cidr, ipv4_error);
        if (!ipv4_error) {
            networks.push_back(ipv4.canonical());
            continue;
        }

        boost::system::error_code ipv6_error;
        boost::asio::ip::make_network_v6(cidr, ipv6_error);
        const std::string_view reason = ipv6_error ? "invalid IP CIDR" : "IPv6 CIDRs are unsupported";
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
    : invite_{.limits_ = config.invite_, .sources_ = {}}
    , register_{.limits_ = config.register_, .sources_ = {}}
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

bool SourceRateLimiter::try_sweep_idle(std::chrono::steady_clock::time_point now, bool needs_capacity) {
    if (!last_sweep_) {
        last_sweep_ = now;
        return false;
    }
    const bool has_overflow =
        invite_.sources_.size() > max_sources_per_method_ || register_.sources_.size() > max_sources_per_method_;
    const auto sweep_interval = needs_capacity || has_overflow ? kCapacitySweepInterval : kIdleTimeout;
    if (now - *last_sweep_ < sweep_interval) {
        return false;
    }

    evict_refilled(invite_, now, max_sources_per_method_);
    evict_refilled(register_, now, max_sources_per_method_);
    last_sweep_ = now;
    return true;
}

void SourceRateLimiter::evict_refilled(
    MethodBuckets& buckets,
    std::chrono::steady_clock::time_point now,
    std::size_t max_sources) {
    const auto requests_per_second = buckets.limits_.requests_per_second_;
    const auto capacity = static_cast<double>(buckets.limits_.burst_capacity_);
    const auto hard_capacity = buckets.limits_.hard_capacity();
    auto& sources = buckets.sources_;
    const bool had_overflow = sources.size() > max_sources;
    const auto evicted = std::erase_if(sources, [now, capacity, hard_capacity, requests_per_second](const auto& entry) {
        const auto& bucket = entry.second;
        const auto elapsed = now - bucket.last_refill_;
        if (elapsed < kIdleTimeout) {
            return false;
        }
        const auto refill = std::chrono::duration<double>(elapsed).count() * requests_per_second;
        return bucket.tokens_ + refill >= capacity && bucket.hard_tokens_ + refill >= hard_capacity;
    });
    if (evicted == 0 || !had_overflow) {
        return;
    }

    const auto regular_sources = static_cast<std::size_t>(
        std::ranges::count_if(sources, [](const auto& entry) { return !entry.second.overflow_; }));
    auto free_slots = max_sources - regular_sources;
    for (auto& [source, bucket] : sources) {
        if (free_slots == 0) {
            break;
        }
        if (bucket.overflow_) {
            bucket.overflow_ = false;
            --free_slots;
        }
    }
}

SourceRateLimiter::Decision SourceRateLimiter::decide(const boost::asio::ip::address& source, MethodClass method) {
    if (is_exempt(source)) {
        return Decision::kAllow;
    }

    auto& method_buckets = method == MethodClass::kInvite ? invite_ : register_;
    const auto& limits = method_buckets.limits_;
    const auto requests_per_second = limits.requests_per_second_;
    if (limits.burst_capacity_ == 0 || !std::isfinite(requests_per_second) || requests_per_second < 0.0) {
        return Decision::kDrop;
    }

    const auto now = now_();
    auto& sources = method_buckets.sources_;
    auto entry = sources.find(source);
    const bool needs_capacity = sources.size() >= max_sources_per_method_ && entry == sources.end();
    if (try_sweep_idle(now, needs_capacity)) {
        // The sweep may have erased the source and invalidated its iterator.
        entry = sources.find(source);
    }
    if (entry != sources.end()) {
        return entry->second.consume(limits, now);
    }

    const bool overflow = sources.size() >= max_sources_per_method_;
    if (overflow && sources.size() - max_sources_per_method_ >= kOverflowSources) {
        return Decision::kDrop;
    }

    const Bucket initial{
        .tokens_ = static_cast<double>(limits.burst_capacity_),
        .hard_tokens_ = limits.hard_capacity(),
        .last_refill_ = now,
        .overflow_ = overflow,
    };
    auto& bucket = sources.try_emplace(source, initial).first->second;
    return bucket.consume(limits, now);
}

SourceRateLimiter::Decision SourceRateLimiter::Bucket::consume(
    const Limits& limits,
    std::chrono::steady_clock::time_point now) {
    if (now > last_refill_) {
        const std::chrono::duration<double> elapsed = now - last_refill_;
        const auto refill = elapsed.count() * limits.requests_per_second_;
        tokens_ = std::min(static_cast<double>(limits.burst_capacity_), tokens_ + refill);
        hard_tokens_ = std::min(limits.hard_capacity(), hard_tokens_ + refill);
        last_refill_ = now;
    }

    if (hard_tokens_ < 1.0) {
        return Decision::kDrop;
    }
    hard_tokens_ -= 1.0;
    if (tokens_ < 1.0) {
        return overflow_ ? Decision::kDrop : Decision::kThrottle;
    }
    tokens_ -= 1.0;
    return Decision::kAllow;
}

} // namespace SbcEngine
