#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <thread>

#include "net/dns_resolver.hpp"

namespace SbcEngine {

namespace {

constexpr std::uint16_t kTestPort = 5060;

} // namespace

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 expands assertions into control flow.
TEST_CASE("DNS resolver completes numeric addresses synchronously", "[dns_resolver]") {
    const std::string host = GENERATE("127.0.0.1", "::1", "[::1]");
    DnsResolver resolver;
    constexpr auto kTimeout = std::chrono::seconds{1};
    bool completed = false;
    resolver.resolve(host, kTestPort, kTimeout, [&](const auto& error, const auto& endpoints, auto remaining) {
        REQUIRE_FALSE(error);
        REQUIRE(endpoints.size() == 1);
        CHECK(endpoints.front().port() == kTestPort);
        CHECK(endpoints.front().address().is_loopback());
        CHECK(remaining == kTimeout);
        completed = true;
    });
    CHECK(completed);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 expands assertions into control flow.
TEST_CASE("DNS resolver resolves localhost within the deadline", "[dns_resolver]") {
    DnsResolver resolver;
    constexpr auto kTimeout = std::chrono::seconds{2};
    bool completed = false;
    resolver.resolve("localhost", kTestPort, kTimeout, [&](const auto& error, const auto& endpoints, auto remaining) {
        REQUIRE_FALSE(error);
        REQUIRE_FALSE(endpoints.empty());
        CHECK(endpoints.front().port() == kTestPort);
        CHECK(remaining > std::chrono::milliseconds::zero());
        CHECK(remaining <= kTimeout);
        completed = true;
    });
    CHECK_FALSE(completed);
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    while (!completed && std::chrono::steady_clock::now() < deadline) {
        resolver.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    REQUIRE(completed);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 expands assertions into control flow.
TEST_CASE("DNS resolver rejects invalid inputs once", "[dns_resolver]") {
    std::string host = "127.0.0.1";
    auto port = kTestPort;
    std::chrono::milliseconds timeout = std::chrono::seconds{1};

    SECTION("Empty hostname") {
        host.clear();
    }
    SECTION("Zero port") {
        port = 0;
    }
    SECTION("Zero timeout") {
        timeout = std::chrono::milliseconds::zero();
    }
    SECTION("Negative timeout") {
        timeout = std::chrono::milliseconds{-1};
    }

    std::size_t completions = 0;
    DnsResolver resolver;
    resolver.resolve(host, port, timeout, [&](const auto& error, const auto& endpoints, auto remaining) {
        CHECK(error == boost::asio::error::invalid_argument);
        CHECK(endpoints.empty());
        CHECK(remaining == std::chrono::milliseconds::zero());
        ++completions;
    });
    CHECK(completions == 1);
    resolver.cancel_all();
    resolver.poll();
    CHECK(completions == 1);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 expands assertions into control flow.
TEST_CASE("DNS resolver completes expired and cancelled lookups once", "[dns_resolver]") {
    const bool cancel = GENERATE(true, false);
    DnsResolver resolver;
    std::size_t completions = 0;
    resolver.resolve(
        "localhost",
        kTestPort,
        std::chrono::milliseconds{1},
        [&](const auto& error, const auto& endpoints, auto remaining) {
            CHECK(error == (cancel ? boost::asio::error::operation_aborted : boost::asio::error::timed_out));
            CHECK(endpoints.empty());
            CHECK(remaining == std::chrono::milliseconds::zero());
            ++completions;
        });
    if (cancel) {
        resolver.cancel_all();
    }
    else {
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
        resolver.poll();
    }
    CHECK(completions == 1);
    resolver.cancel_all();
    resolver.poll();
    CHECK(completions == 1);
}

} // namespace SbcEngine
