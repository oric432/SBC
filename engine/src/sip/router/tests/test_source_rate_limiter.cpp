#include "sip/router/source_rate_limiter.hpp"

#include <chrono>

#include <catch2/catch_test_macros.hpp>

namespace SbcEngine {

namespace {

using namespace std::chrono_literals;
constexpr auto kInvite = SourceRateLimiter::MethodClass::kInvite;
constexpr auto kRegistration = SourceRateLimiter::MethodClass::kRegister;
constexpr auto kAllow = SourceRateLimiter::Decision::kAllow;
constexpr auto kThrottle = SourceRateLimiter::Decision::kThrottle;
constexpr auto kDrop = SourceRateLimiter::Decision::kDrop;
constexpr double kInviteRate = 2.0;
constexpr SourceRateLimiter::Config kLimits{
    .invite_ = {.burst_capacity_ = 1, .requests_per_second_ = kInviteRate},
    .register_ = {.burst_capacity_ = 2, .requests_per_second_ = 1.0},
    .exempt_cidrs_ = {},
};

} // namespace

TEST_CASE("Source rate limiter tracks bursts by IP and method", "[sip][rate-limiter]") {
    SourceRateLimiter limiter(kLimits, [] { return std::chrono::steady_clock::time_point{}; });
    const boost::asio::ip::address source = boost::asio::ip::address_v4::loopback();
    const boost::asio::ip::address other_source = boost::asio::ip::address_v6::loopback();

    REQUIRE(limiter.decide(source, kInvite) == kAllow);
    REQUIRE(limiter.decide(source, kInvite) == kThrottle);
    REQUIRE(limiter.decide(source, kInvite) == kDrop);
    REQUIRE(limiter.decide(other_source, kInvite) == kAllow);
    REQUIRE(limiter.decide(source, kRegistration) == kAllow);
    REQUIRE(limiter.decide(source, kRegistration) == kAllow);
    REQUIRE(limiter.decide(source, kRegistration) == kThrottle);
    REQUIRE(limiter.decide(source, kRegistration) == kThrottle);
    REQUIRE(limiter.decide(source, kRegistration) == kDrop);
}

TEST_CASE("Source rate limiter refills each method at its configured rate", "[sip][rate-limiter]") {
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(kLimits, [&now] { return now; });
    const boost::asio::ip::address source = boost::asio::ip::address_v4::loopback();

    REQUIRE(limiter.decide(source, kInvite) == kAllow);
    REQUIRE(limiter.decide(source, kRegistration) == kAllow);
    REQUIRE(limiter.decide(source, kRegistration) == kAllow);

    now += 500ms;
    REQUIRE(limiter.decide(source, kInvite) == kAllow);
    REQUIRE(limiter.decide(source, kRegistration) == kThrottle);

    now += 500ms;
    REQUIRE(limiter.decide(source, kRegistration) == kAllow);
}

TEST_CASE("Source rate limiter recovers after a hard drop", "[sip][rate-limiter]") {
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(kLimits, [&now] { return now; });
    const boost::asio::ip::address source = boost::asio::ip::address_v4::loopback();

    REQUIRE(limiter.decide(source, kInvite) == kAllow);
    REQUIRE(limiter.decide(source, kInvite) == kThrottle);
    REQUIRE(limiter.decide(source, kInvite) == kDrop);

    now += 250ms;
    REQUIRE(limiter.decide(source, kInvite) == kDrop);
    now += 250ms;
    REQUIRE(limiter.decide(source, kInvite) == kAllow);
    REQUIRE(limiter.decide(source, kInvite) == kDrop);

    now += 1s;
    REQUIRE(limiter.decide(source, kInvite) == kAllow);
    REQUIRE(limiter.decide(source, kInvite) == kThrottle);
    REQUIRE(limiter.decide(source, kInvite) == kDrop);
}

TEST_CASE("Source rate limiter keeps fractional credit after spending a token", "[sip][rate-limiter]") {
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(kLimits, [&now] { return now; });
    const boost::asio::ip::address source = boost::asio::ip::address_v4::loopback();

    REQUIRE(limiter.decide(source, kRegistration) == kAllow);
    now += 250ms;
    REQUIRE(limiter.decide(source, kRegistration) == kAllow);
    REQUIRE(limiter.decide(source, kRegistration) == kThrottle);

    now += 750ms;
    REQUIRE(limiter.decide(source, kRegistration) == kAllow);
}

TEST_CASE("Source rate limiter caps refill at burst capacity", "[sip][rate-limiter]") {
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(kLimits, [&now] { return now; });
    const boost::asio::ip::address source = boost::asio::ip::address_v4::loopback();

    REQUIRE(limiter.decide(source, kInvite) == kAllow);
    now += 10s;
    REQUIRE(limiter.decide(source, kInvite) == kAllow);
    REQUIRE(limiter.decide(source, kInvite) == kThrottle);
}

TEST_CASE("Source rate limiter bypasses buckets for exempt CIDRs", "[sip][rate-limiter]") {
    auto config = kLimits;
    config.exempt_cidrs_ = {
        "192.0.2.7/24",
        "198.51.100.1/32",
    };
    int clock_reads = 0;
    SourceRateLimiter limiter(config, [&clock_reads] {
        ++clock_reads;
        return std::chrono::steady_clock::time_point{};
    });

    for (const auto* address : {"192.0.2.254", "198.51.100.1"}) {
        const auto source = boost::asio::ip::make_address(address);
        REQUIRE(limiter.decide(source, kInvite) == kAllow);
        REQUIRE(limiter.decide(source, kInvite) == kAllow);
        REQUIRE(limiter.decide(source, kRegistration) == kAllow);
    }
    REQUIRE(clock_reads == 0);
}

TEST_CASE("Source rate limiter caps each method independently", "[sip][rate-limiter]") {
    auto config = kLimits;
    config.max_sources_per_method_ = 1;
    config.exempt_cidrs_ = {"192.0.2.0/24"};
    SourceRateLimiter limiter(config, [] { return std::chrono::steady_clock::time_point{}; });
    const boost::asio::ip::address tracked = boost::asio::ip::address_v4::loopback();
    const boost::asio::ip::address newcomer = boost::asio::ip::address_v6::loopback();

    REQUIRE(limiter.decide(tracked, kInvite) == kAllow);
    REQUIRE(limiter.decide(newcomer, kInvite) == kDrop);
    REQUIRE(limiter.decide(tracked, kInvite) == kThrottle);
    REQUIRE(limiter.decide(tracked, kInvite) == kDrop);
    REQUIRE(limiter.decide(boost::asio::ip::make_address("192.0.2.1"), kInvite) == kAllow);
    REQUIRE(limiter.decide(newcomer, kRegistration) == kAllow);
    REQUIRE(limiter.decide(tracked, kRegistration) == kDrop);
}

TEST_CASE("Source rate limiter throttles capacity sweeps and reclaims idle buckets", "[sip][rate-limiter]") {
    auto config = kLimits;
    config.max_sources_per_method_ = 1;
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(config, [&now] { return now; });
    const boost::asio::ip::address tracked = boost::asio::ip::address_v4::loopback();
    const boost::asio::ip::address newcomer = boost::asio::ip::address_v6::loopback();

    REQUIRE(limiter.decide(newcomer, kRegistration) == kAllow);
    now += 500ms;
    REQUIRE(limiter.decide(tracked, kInvite) == kAllow);

    now += 10min - 500ms;
    REQUIRE(limiter.decide(newcomer, kInvite) == kDrop);
    now += 500ms;
    REQUIRE(limiter.decide(newcomer, kInvite) == kDrop);
    now += 500ms;
    REQUIRE(limiter.decide(newcomer, kInvite) == kAllow);
}

TEST_CASE("Source rate limiter retains idle buckets until they would refill", "[sip][rate-limiter]") {
    auto config = kLimits;
    config.invite_.requests_per_second_ = 1.0 / std::chrono::duration<double>(20min).count();
    config.max_sources_per_method_ = 1;
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(config, [&now] { return now; });
    const boost::asio::ip::address tracked = boost::asio::ip::address_v4::loopback();
    const boost::asio::ip::address newcomer = boost::asio::ip::address_v6::loopback();

    REQUIRE(limiter.decide(tracked, kInvite) == kAllow);
    now += 10min;
    REQUIRE(limiter.decide(tracked, kInvite) == kThrottle);
    REQUIRE(limiter.decide(newcomer, kInvite) == kDrop);
    now += 10min;
    REQUIRE(limiter.decide(newcomer, kInvite) == kDrop);
    now += 20min;
    REQUIRE(limiter.decide(newcomer, kInvite) == kAllow);
}

TEST_CASE("Source rate limiter retains depleted zero-refill buckets", "[sip][rate-limiter]") {
    auto config = kLimits;
    config.invite_ = {.burst_capacity_ = 1, .requests_per_second_ = 0.0};
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(config, [&now] { return now; });
    const boost::asio::ip::address source = boost::asio::ip::address_v4::loopback();

    REQUIRE(limiter.decide(source, kInvite) == kAllow);
    REQUIRE(limiter.decide(source, kInvite) == kThrottle);
    now += 20min;
    REQUIRE(limiter.decide(source, kInvite) == kDrop);
}

TEST_CASE("Source rate limiter applies limits outside valid IPv4 CIDRs", "[sip][rate-limiter]") {
    auto config = kLimits;
    config.exempt_cidrs_ = {
        "192.0.2.7/24",
        "2001:db8::7/64",
        "192.0.3.0/33",
        "invalid",
    };
    SourceRateLimiter limiter(config, [] { return std::chrono::steady_clock::time_point{}; });

    for (const auto* address : {"192.0.3.0", "2001:db8::ffff"}) {
        const auto source = boost::asio::ip::make_address(address);
        REQUIRE(limiter.decide(source, kInvite) == kAllow);
        REQUIRE(limiter.decide(source, kInvite) == kThrottle);
    }
}

} // namespace SbcEngine
