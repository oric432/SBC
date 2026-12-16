#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/network_v4.hpp>

namespace SbcEngine {

// Limits SIP INVITE and REGISTER traffic per IP.
class SourceRateLimiter {
public:
    enum class MethodClass : std::uint8_t { kInvite, kRegister };

    enum class Decision : std::uint8_t { kAllow, kThrottle, kDrop };

    struct Limits {
        std::size_t burst_capacity_{};
        double requests_per_second_{};
        std::optional<std::size_t> hard_burst_capacity_;

        [[nodiscard]] double hard_capacity() const;
    };

    struct Config {
        static constexpr std::size_t kDefaultMaxSourcesPerMethod = 4096;

        Limits invite_;
        Limits register_;
        std::vector<std::string> exempt_cidrs_;
        std::size_t max_sources_per_method_{kDefaultMaxSourcesPerMethod};
    };

    explicit SourceRateLimiter(
        const Config& config,
        std::function<std::chrono::steady_clock::time_point()> now = std::chrono::steady_clock::now);

    [[nodiscard]] Decision decide(const boost::asio::ip::address& source, MethodClass method);

private:
    struct Bucket {
        double tokens_{};
        double hard_tokens_{};
        std::chrono::steady_clock::time_point last_refill_;
    };

    struct OverflowBucket {
        double tokens_{};
        std::chrono::steady_clock::time_point last_refill_;
    };

    struct MethodBuckets {
        Limits limits_;
        std::unordered_map<boost::asio::ip::address, Bucket> sources_;
        std::optional<OverflowBucket> overflow_;
    };

    [[nodiscard]] bool is_exempt(const boost::asio::ip::address& source) const;
    static Decision decide_overflow(MethodBuckets& buckets, std::chrono::steady_clock::time_point now);
    void evict_idle(std::chrono::steady_clock::time_point now, bool needs_capacity);
    static void evict_refilled(MethodBuckets& buckets, std::chrono::steady_clock::time_point now);

    MethodBuckets invite_;
    MethodBuckets register_;
    std::vector<boost::asio::ip::network_v4> exempt_ipv4_;
    std::function<std::chrono::steady_clock::time_point()> now_;
    std::size_t max_sources_per_method_;
    std::optional<std::chrono::steady_clock::time_point> last_sweep_;
};

} // namespace SbcEngine
