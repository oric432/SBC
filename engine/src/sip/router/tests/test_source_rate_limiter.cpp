#include "sip/router/source_rate_limiter.hpp"

#include <chrono>

#include <catch2/catch_test_macros.hpp>

namespace SbcEngine {

namespace {

using namespace std::chrono_literals;
constexpr auto kInvite = SourceRateLimiter::MethodClass::kInvite;
constexpr auto kRegistration = SourceRateLimiter::MethodClass::kRegister;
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

    REQUIRE(limiter.allow(source, kInvite));
    REQUIRE_FALSE(limiter.allow(source, kInvite));
    REQUIRE(limiter.allow(other_source, kInvite));
    REQUIRE(limiter.allow(source, kRegistration));
    REQUIRE(limiter.allow(source, kRegistration));
    REQUIRE_FALSE(limiter.allow(source, kRegistration));
}

TEST_CASE("Source rate limiter refills each method at its configured rate", "[sip][rate-limiter]") {
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(kLimits, [&now] { return now; });
    const boost::asio::ip::address source = boost::asio::ip::address_v4::loopback();

    REQUIRE(limiter.allow(source, kInvite));
    REQUIRE(limiter.allow(source, kRegistration));
    REQUIRE(limiter.allow(source, kRegistration));

    now += 500ms;
    REQUIRE(limiter.allow(source, kInvite));
    REQUIRE_FALSE(limiter.allow(source, kRegistration));

    now += 500ms;
    REQUIRE(limiter.allow(source, kRegistration));
}

TEST_CASE("Source rate limiter keeps fractional credit after spending a token", "[sip][rate-limiter]") {
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(kLimits, [&now] { return now; });
    const boost::asio::ip::address source = boost::asio::ip::address_v4::loopback();

    REQUIRE(limiter.allow(source, kRegistration));
    now += 250ms;
    REQUIRE(limiter.allow(source, kRegistration));
    REQUIRE_FALSE(limiter.allow(source, kRegistration));

    now += 750ms;
    REQUIRE(limiter.allow(source, kRegistration));
}

TEST_CASE("Source rate limiter caps refill at burst capacity", "[sip][rate-limiter]") {
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(kLimits, [&now] { return now; });
    const boost::asio::ip::address source = boost::asio::ip::address_v4::loopback();

    REQUIRE(limiter.allow(source, kInvite));
    now += 10s;
    REQUIRE(limiter.allow(source, kInvite));
    REQUIRE_FALSE(limiter.allow(source, kInvite));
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
        REQUIRE(limiter.allow(source, kInvite));
        REQUIRE(limiter.allow(source, kInvite));
        REQUIRE(limiter.allow(source, kRegistration));
    }
    REQUIRE(clock_reads == 0);
}

TEST_CASE("Source rate limiter caps each method independently", "[sip][rate-limiter]") {
    auto config = kLimits;
    config.max_sources_per_method_ = 1;
    SourceRateLimiter limiter(config, [] { return std::chrono::steady_clock::time_point{}; });
    const boost::asio::ip::address tracked = boost::asio::ip::address_v4::loopback();
    const boost::asio::ip::address newcomer = boost::asio::ip::address_v6::loopback();

    REQUIRE(limiter.allow(tracked, kInvite));
    REQUIRE_FALSE(limiter.allow(newcomer, kInvite));
    REQUIRE_FALSE(limiter.allow(tracked, kInvite));
    REQUIRE(limiter.allow(newcomer, kRegistration));
    REQUIRE_FALSE(limiter.allow(tracked, kRegistration));
}

TEST_CASE("Source rate limiter throttles capacity sweeps and reclaims idle buckets", "[sip][rate-limiter]") {
    auto config = kLimits;
    config.max_sources_per_method_ = 1;
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(config, [&now] { return now; });
    const boost::asio::ip::address tracked = boost::asio::ip::address_v4::loopback();
    const boost::asio::ip::address newcomer = boost::asio::ip::address_v6::loopback();

    REQUIRE(limiter.allow(newcomer, kRegistration));
    now += 500ms;
    REQUIRE(limiter.allow(tracked, kInvite));

    now += 10min - 500ms;
    REQUIRE_FALSE(limiter.allow(newcomer, kInvite));
    now += 500ms;
    REQUIRE_FALSE(limiter.allow(newcomer, kInvite));
    now += 500ms;
    REQUIRE(limiter.allow(newcomer, kInvite));
}

TEST_CASE("Source rate limiter retains idle buckets until they would refill", "[sip][rate-limiter]") {
    auto config = kLimits;
    config.invite_.requests_per_second_ = 1.0 / std::chrono::duration<double>(20min).count();
    config.max_sources_per_method_ = 1;
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(config, [&now] { return now; });
    const boost::asio::ip::address tracked = boost::asio::ip::address_v4::loopback();
    const boost::asio::ip::address newcomer = boost::asio::ip::address_v6::loopback();

    REQUIRE(limiter.allow(tracked, kInvite));
    now += 10min;
    REQUIRE_FALSE(limiter.allow(tracked, kInvite));
    REQUIRE_FALSE(limiter.allow(newcomer, kInvite));
    now += 10min;
    REQUIRE(limiter.allow(newcomer, kInvite));
}

TEST_CASE("Source rate limiter retains depleted zero-refill buckets", "[sip][rate-limiter]") {
    auto config = kLimits;
    config.invite_ = {.burst_capacity_ = 1, .requests_per_second_ = 0.0};
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(config, [&now] { return now; });
    const boost::asio::ip::address source = boost::asio::ip::address_v4::loopback();

    REQUIRE(limiter.allow(source, kInvite));
    now += 20min;
    REQUIRE_FALSE(limiter.allow(source, kInvite));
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
        REQUIRE(limiter.allow(source, kInvite));
        REQUIRE_FALSE(limiter.allow(source, kInvite));
    }
}

} // namespace SbcEngine
