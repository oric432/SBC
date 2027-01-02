#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <thread>
#include <vector>

#include <glaze/glaze.hpp>

#include "core/engine_version.hpp"
#include "metrics/metrics.hpp"

namespace SbcEngine {

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertions expand into control flow.
TEST_CASE("EngineStatusSource snapshots process identity and readiness", "[engine_status]") {
    const auto startup = std::chrono::steady_clock::time_point{};
    auto now = startup;
    const auto boot = create_boot_id();
    const auto next_boot = create_boot_id();
    REQUIRE(boot.has_value());
    REQUIRE(next_boot.has_value());
    CHECK_FALSE(boot.value().empty());
    CHECK(boot.value() != next_boot.value());
    EngineStatusSource status("engine-test", boot.value(), startup, [&now] { return now; });
    CHECK(status.snapshot().boot_id_ == boot.value());
    CHECK(status.snapshot().engine_id_ == "engine-test");
    CHECK(status.snapshot().version_ == kEngineVersion);
    CHECK(status.snapshot().version_ == "2");
    CHECK(status.snapshot().uptime_seconds_ == 0);
    CHECK_FALSE(status.snapshot().ready_);
    CHECK(status.boot_id() == boot.value());
    CHECK(status.startup_time() == startup);
    constexpr std::chrono::milliseconds kElapsed{1999};
    now += kElapsed;
    status.set_ready(true);
    const auto ready = status.snapshot();
    CHECK(ready.uptime_seconds_ == 1);
    CHECK(ready.ready_);
    CHECK(ready.engine_id_ == "engine-test");
    CHECK(ready.boot_id_ == boot.value());
    CHECK(ready.version_ == "2");
    status.set_ready(false);
    CHECK_FALSE(status.snapshot().ready_);
    CHECK(status.snapshot().boot_id_ == ready.boot_id_);

    CHECK(ready.ready_);
    CHECK(ready.uptime_seconds_ == 1);

    const EngineStatusSource restarted("engine-test", next_boot.value(), now, [&now] { return now; });
    CHECK(restarted.snapshot().engine_id_ == ready.engine_id_);
    CHECK(restarted.snapshot().boot_id_ != ready.boot_id_);
    CHECK(restarted.snapshot().uptime_seconds_ == 0);
    CHECK_FALSE(restarted.snapshot().ready_);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertions expand into control flow.
TEST_CASE("CallMetrics retains coherent lifetime counts", "[call_metrics]") {
    CallMetrics calls;
    const auto initial = calls.snapshot();
    CHECK(initial.active_ == 0);
    CHECK(initial.peak_ == 0);
    CHECK(initial.total_ == 0);
    calls.session_removed();
    CHECK(calls.snapshot().active_ == 0);

    calls.session_created();
    const auto first = calls.snapshot();
    CHECK(first.active_ == 1);
    CHECK(first.peak_ == 1);
    CHECK(first.total_ == 1);
    calls.session_created();
    calls.session_removed();
    calls.session_created();
    const auto overlapping = calls.snapshot();
    CHECK(overlapping.active_ == 2);
    CHECK(overlapping.peak_ == 2);
    CHECK(overlapping.total_ == 3);
    calls.session_removed();
    const auto removed = calls.snapshot();
    CHECK(removed.active_ == 1);
    CHECK(removed.peak_ == 2);
    CHECK(removed.total_ == 3);
    calls.session_removed();
    calls.session_removed();
    for (int read = 0; read < 3; ++read) {
        const auto empty = calls.snapshot();
        CHECK(empty.active_ == 0);
        CHECK(empty.peak_ == 2);
        CHECK(empty.total_ == 3);
    }
    CHECK(first.active_ == 1);
    CHECK(first.total_ == 1);
    const CallMetrics restarted;
    CHECK(restarted.snapshot().active_ == 0);
    CHECK(restarted.snapshot().peak_ == 0);
    CHECK(restarted.snapshot().total_ == 0);
}

TEST_CASE("RoutingMetrics returns owned snapshots of the applied version", "[routing_metrics]") {
    constexpr std::int64_t kRouteVersion = 7;
    RoutingMetrics routing;
    const RoutingSnapshot initial = routing.snapshot();
    CHECK_FALSE(initial.route_snapshot_version_.has_value());
    routing.publish_applied_version(0);
    const RoutingSnapshot first = routing.snapshot();
    CHECK(first.route_snapshot_version_ == 0);
    routing.publish_applied_version(kRouteVersion);
    CHECK(routing.snapshot().route_snapshot_version_ == kRouteVersion);
    CHECK(first.route_snapshot_version_ == 0);
    CHECK_FALSE(initial.route_snapshot_version_.has_value());
}

TEST_CASE("RegistrationMetrics returns owned snapshots of the published count", "[registration_metrics]") {
    RegistrationMetrics registrations;
    const RegistrationSnapshot initial = registrations.snapshot();
    CHECK(initial.registered_users_ == 0);
    registrations.publish_registered_users(3);
    const RegistrationSnapshot published = registrations.snapshot();
    CHECK(published.registered_users_ == 3);
    registrations.publish_registered_users(0);
    CHECK(registrations.snapshot().registered_users_ == 0);
    CHECK(published.registered_users_ == 3);
    CHECK(initial.registered_users_ == 0);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertions expand into control flow.
TEST_CASE("Metrics aggregates independent owned component snapshots", "[engine_status]") {
    constexpr std::int64_t kRouteVersion = 7;
    constexpr std::chrono::milliseconds kElapsed{2999};
    const auto startup = std::chrono::steady_clock::time_point{};
    auto now = startup;
    Metrics metrics("engine", "boot", startup, [&now] { return now; });
    const auto initial = metrics.snapshot();
    REQUIRE(initial.metrics.has_value());
    const auto initial_metrics = initial.metrics.value_or(Protocols::EngineBusinessMetrics{});
    CHECK(initial_metrics.calls_active == 0);
    CHECK(initial_metrics.calls_peak == 0);
    CHECK(initial_metrics.calls_total == 0);
    CHECK(initial_metrics.registered_users == 0);

    metrics.calls().session_created();
    metrics.calls().session_created();
    const auto calls = metrics.snapshot();
    REQUIRE(calls.metrics.has_value());
    const auto calls_metrics = calls.metrics.value_or(Protocols::EngineBusinessMetrics{});
    CHECK(calls_metrics.calls_active == 2);
    CHECK(calls_metrics.calls_peak == 2);
    CHECK(calls_metrics.calls_total == 2);
    CHECK(calls_metrics.registered_users == 0);
    CHECK_FALSE(calls.route_snapshot_version.has_value());
    CHECK(calls.state == Protocols::EngineState::Starting);

    metrics.registrations().publish_registered_users(3);
    metrics.routing().publish_applied_version(kRouteVersion);
    metrics.set_ready(true);
    now += kElapsed;
    const auto complete = metrics.snapshot();
    REQUIRE(complete.metrics.has_value());
    const auto complete_metrics = complete.metrics.value_or(Protocols::EngineBusinessMetrics{});
    CHECK(complete.engine_id == "engine");
    CHECK(complete.boot_id == "boot");
    CHECK(complete.version == kEngineVersion);
    CHECK(complete.uptime_seconds == 2);
    CHECK(complete.state == Protocols::EngineState::Ready);
    CHECK(complete.route_snapshot_version == kRouteVersion);
    CHECK(complete_metrics.calls_active == 2);
    CHECK(complete_metrics.calls_peak == 2);
    CHECK(complete_metrics.calls_total == 2);
    CHECK(complete_metrics.registered_users == 3);
    const auto serialized = metrics.serialize_status();
    REQUIRE(serialized.has_value());
    CHECK(
        *serialized ==
        "{\"type\":\"engine_status\",\"engine_status\":{\"engine_id\":\"engine\",\"boot_id\":\"boot\","
        "\"version\":\"2\",\"uptime_seconds\":2,\"state\":\"ready\",\"route_snapshot_version\":7,\"metrics\":{"
        "\"calls_active\":2,\"calls_peak\":2,\"calls_total\":2,\"registered_users\":3}}}");

    metrics.calls().session_removed();
    metrics.calls().session_removed();
    const auto ended = metrics.snapshot();
    REQUIRE(ended.metrics.has_value());
    const auto ended_metrics = ended.metrics.value_or(Protocols::EngineBusinessMetrics{});
    CHECK(ended_metrics.calls_active == 0);
    CHECK(ended_metrics.calls_peak == 2);
    CHECK(ended_metrics.calls_total == 2);
    CHECK(ended_metrics.registered_users == 3);
    CHECK(ended.route_snapshot_version == kRouteVersion);
    metrics.registrations().publish_registered_users(0);
    const auto deregistered = metrics.snapshot();
    REQUIRE(deregistered.metrics.has_value());
    const auto deregistered_metrics = deregistered.metrics.value_or(Protocols::EngineBusinessMetrics{});
    CHECK(deregistered_metrics.registered_users == 0);
    CHECK(deregistered_metrics.calls_total == 2);
    CHECK(deregistered_metrics.calls_peak == 2);
    CHECK(complete_metrics.registered_users == 3);
    CHECK(complete_metrics.calls_active == 2);
    CHECK(initial_metrics.calls_total == 0);
    CHECK(calls_metrics.registered_users == 0);
}

TEST_CASE("Metrics owns independent call storage", "[call_metrics]") {
    Metrics metrics("engine-test", "boot-test", std::chrono::steady_clock::now());
    metrics.calls().session_created();
    const Metrics& reader = metrics;
    CHECK(reader.calls().snapshot().active_ == 1);
    CHECK(reader.calls().snapshot().total_ == 1);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertions expand into control flow.
TEST_CASE("CallMetrics supports concurrent updates and coherent reads", "[call_metrics]") {
    constexpr int kWorkers = 4;
    constexpr int kRounds = 1000;
    CallMetrics calls;
    std::barrier phase(kWorkers + 1);
    std::atomic<bool> consistent{true};
    std::vector<std::jthread> workers;
    workers.reserve(kWorkers);
    for (int worker = 0; worker < kWorkers; ++worker) {
        workers.emplace_back([&] {
            for (int round = 0; round < kRounds; ++round) {
                phase.arrive_and_wait();
                calls.session_created();
                phase.arrive_and_wait();
                phase.arrive_and_wait();
                calls.session_removed();
                phase.arrive_and_wait();
            }
        });
    }
    std::jthread reader([&] {
        CallSnapshot previous;
        for (int round = 0; round < kRounds; ++round) {
            phase.arrive_and_wait();
            for (int read = 0; read < kWorkers; ++read) {
                const auto current = calls.snapshot();
                if (current.peak_ < current.active_ || current.total_ < current.peak_ ||
                    current.total_ < previous.total_ || current.peak_ < previous.peak_ || current.active_ > kWorkers) {
                    consistent.store(false);
                }
                previous = current;
            }
            phase.arrive_and_wait();
            const auto full = calls.snapshot();
            if (full.active_ != kWorkers || full.peak_ != kWorkers ||
                full.total_ != (static_cast<std::uint64_t>(round) + 1) * kWorkers) {
                consistent.store(false);
            }
            phase.arrive_and_wait();
            for (int read = 0; read < kWorkers; ++read) {
                const auto current = calls.snapshot();
                if (current.peak_ != kWorkers || current.active_ > current.peak_ || current.total_ != full.total_) {
                    consistent.store(false);
                }
            }
            phase.arrive_and_wait();
        }
    });
    reader.join();
    for (auto& worker : workers) {
        worker.join();
    }
    CHECK(consistent.load());
    const auto final = calls.snapshot();
    CHECK(final.active_ == 0);
    CHECK(final.peak_ == kWorkers);
    CHECK(final.total_ == std::uint64_t{kWorkers} * kRounds);
}

} // namespace SbcEngine
