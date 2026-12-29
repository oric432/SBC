#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <format>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include <glaze/toml/read.hpp>

#include "core/settings.hpp"
#include "sip/route_health/target_health_monitor.hpp"
#include "sip/route_health/target_health_tracker.hpp"
#include "sip/route_table/routes_store.hpp"
#include "sip_udp_test.hpp"

namespace SbcEngine {

namespace {

constexpr int kTestPort = 5060;

Protocols::SipRouteSnapshot make_snapshot(std::string catch_all_address) {
    Protocols::SipRouteSnapshot snapshot;
    snapshot.schema_version = 2;
    snapshot.table_id = "default";
    snapshot.version = 1;
    snapshot.routes.emplace_back(
        Protocols::SipRouteRule{
            .id = "catch-all",
            .match = {.dest_pattern = "_.", .source_cidr = {}, .source_user = std::nullopt},
            .action = Protocols::SipRouteAction::kRoute,
            .priority = 1,
            .targets =
                {
                    Protocols::SipRouteTarget{
                        .kind = Protocols::SipRouteTargetKind::kSip,
                        .address = std::move(catch_all_address),
                        .port = kTestPort,
                        .codec = std::nullopt,
                    },
                },
        });
    return snapshot;
}

TargetHealth require_health(const TargetHealthTracker& tracker, const SipTarget& target) {
    if (const auto health = tracker.health(target)) {
        return *health;
    }
    FAIL("Expected a discovered SIP target");
    return {};
}

void check_transition(
    const std::optional<TargetHealthTransition>& transition,
    TargetHealthState previous,
    TargetHealthState current) {
    if (!transition) {
        FAIL("Expected a health transition");
        return;
    }
    CHECK(transition->previous_ == previous);
    CHECK(transition->current_ == current);
}

} // namespace

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 expands assertions into control flow.
TEST_CASE("Health probe settings default for existing TOML files", "[target_health][settings]") {
    Settings settings;
    const std::string_view toml = GENERATE("", "[sip]\nport = 5070\n", "[sip.health_probe]\ninterval_s = 30\n");
    if (!toml.empty()) {
        REQUIRE_FALSE(glz::read_toml(settings, toml));
    }
    const auto& probe = settings.sip.health_probe;
    CHECK(probe.interval_s == 30);
    CHECK(probe.timeout_ms == 5000);
    CHECK(probe.failure_threshold == 3);
    CHECK(probe.success_threshold == 2);
}

TEST_CASE("Health probe settings accept custom TOML values", "[target_health][settings]") {
    Settings settings;
    const std::string_view toml = R"(
[sip.health_probe]
interval_s = 2
timeout_ms = 750
failure_threshold = 1
success_threshold = 4
)";
    REQUIRE_FALSE(glz::read_toml(settings, toml));
    const auto& probe = settings.sip.health_probe;
    CHECK(probe.interval_s == 2);
    CHECK(probe.timeout_ms == 750);
    CHECK(probe.failure_threshold == 1);
    CHECK(probe.success_threshold == 4);
    CHECK(probe.effective_interval() == std::chrono::seconds{2});
    CHECK(probe.effective_timeout() == std::chrono::milliseconds{750});
    CHECK(probe.effective_failure_threshold() == 1);
    CHECK(probe.effective_success_threshold() == 4);
}

TEST_CASE("Health probe settings use defaults for nonpositive values", "[target_health][settings]") {
    const int invalid = GENERATE(0, -1);
    const SipHealthProbeSettings probe{
        .interval_s = invalid,
        .timeout_ms = invalid,
        .failure_threshold = invalid,
        .success_threshold = invalid,
    };
    CHECK(probe.effective_interval() == std::chrono::seconds{SettingsDefaults::kHealthProbeIntervalSeconds});
    CHECK(probe.effective_timeout() == std::chrono::milliseconds{SettingsDefaults::kHealthProbeTimeoutMs});
    CHECK(probe.effective_failure_threshold() == SettingsDefaults::kHealthProbeFailureThreshold);
    CHECK(probe.effective_success_threshold() == SettingsDefaults::kHealthProbeSuccessThreshold);
}

TEST_CASE("TargetHealthTracker uses default thresholds for nonpositive settings", "[target_health]") {
    const int invalid = GENERATE(0, -1);
    TargetHealthTracker tracker(SipHealthProbeSettings{.failure_threshold = invalid, .success_threshold = invalid});
    const SipTarget target{.address_ = "192.0.2.1", .port_ = kTestPort};
    REQUIRE(tracker.discover_target(target));
    CHECK_FALSE(tracker.record_probe_result(target, false));
    CHECK_FALSE(tracker.record_probe_result(target, false));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kUnknown);
    check_transition(tracker.record_probe_result(target, false), TargetHealthState::kUnknown, TargetHealthState::kDown);
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kDown);
    CHECK_FALSE(tracker.record_probe_result(target, true));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kDown);
    check_transition(tracker.record_probe_result(target, true), TargetHealthState::kDown, TargetHealthState::kUp);
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kUp);
}

TEST_CASE("TargetHealthTracker applies custom thresholds", "[target_health]") {
    TargetHealthTracker tracker(SipHealthProbeSettings{.failure_threshold = 1, .success_threshold = 3});
    const SipTarget target{.address_ = "192.0.2.1", .port_ = kTestPort};
    REQUIRE(tracker.discover_target(target));
    check_transition(tracker.record_probe_result(target, false), TargetHealthState::kUnknown, TargetHealthState::kDown);
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kDown);
    CHECK_FALSE(tracker.record_probe_result(target, true));
    CHECK_FALSE(tracker.record_probe_result(target, true));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kDown);
    check_transition(tracker.record_probe_result(target, true), TargetHealthState::kDown, TargetHealthState::kUp);
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kUp);
}

TEST_CASE("Health monitoring uses the default interval for nonpositive settings", "[target_health]") {
    const int invalid = GENERATE(0, -1);
    RoutesStore routes;
    REQUIRE(routes.set_snapshot(make_snapshot("192.0.2.1")));
    std::chrono::steady_clock::time_point now;
    std::size_t probes = 0;
    TargetHealthMonitor monitor(
        routes,
        [&probes](const SipTarget&, const std::function<void(bool)>&) { ++probes; },
        SipHealthProbeSettings{.interval_s = invalid},
        [&now] { return now; });
    monitor.poll();
    CHECK(probes == 0);
    now += std::chrono::seconds{SettingsDefaults::kHealthProbeIntervalSeconds - 1};
    monitor.poll();
    CHECK(probes == 0);
    now += std::chrono::seconds{1};
    monitor.poll();
    CHECK(probes == 1);
}

TEST_CASE("TargetHealthTracker discovers targets in the unknown state", "[target_health]") {
    TargetHealthTracker tracker{SipHealthProbeSettings{}};
    const SipTarget target{.address_ = "192.0.2.1", .port_ = kTestPort};
    CHECK_FALSE(tracker.health(target).has_value());
    REQUIRE(tracker.discover_target(target));
    const auto health = require_health(tracker, target);
    CHECK(health.state_ == TargetHealthState::kUnknown);
    CHECK(health.consecutive_successes_ == 0);
    CHECK(health.consecutive_failures_ == 0);
}

TEST_CASE("TargetHealthTracker rejects results for undiscovered targets", "[target_health]") {
    TargetHealthTracker tracker{SipHealthProbeSettings{}};
    const SipTarget target{.address_ = "192.0.2.1", .port_ = kTestPort};
    const bool success = GENERATE(true, false);
    CHECK_FALSE(tracker.record_probe_result(target, success));
    CHECK_FALSE(tracker.health(target).has_value());
    REQUIRE(tracker.discover_target(target));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kUnknown);
}

TEST_CASE("TargetHealthTracker applies hysteresis to established targets", "[target_health]") {
    TargetHealthTracker tracker{SipHealthProbeSettings{}};
    const SipTarget target{.address_ = "192.0.2.1", .port_ = kTestPort};
    REQUIRE(tracker.discover_target(target));
    CHECK_FALSE(tracker.record_probe_result(target, true));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kUnknown);
    check_transition(tracker.record_probe_result(target, true), TargetHealthState::kUnknown, TargetHealthState::kUp);
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kUp);
    CHECK_FALSE(tracker.record_probe_result(target, false));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kUp);
    CHECK_FALSE(tracker.record_probe_result(target, false));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kUp);
    check_transition(tracker.record_probe_result(target, false), TargetHealthState::kUp, TargetHealthState::kDown);
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kDown);
    CHECK_FALSE(tracker.record_probe_result(target, false));
    CHECK(require_health(tracker, target).consecutive_failures_ == 4);
    CHECK_FALSE(tracker.record_probe_result(target, true));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kDown);
    check_transition(tracker.record_probe_result(target, true), TargetHealthState::kDown, TargetHealthState::kUp);
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kUp);
    CHECK_FALSE(tracker.record_probe_result(target, true));
    CHECK(require_health(tracker, target).consecutive_successes_ == 3);
}

TEST_CASE("TargetHealthTracker marks an unknown target down after three failures", "[target_health]") {
    TargetHealthTracker tracker{SipHealthProbeSettings{}};
    const SipTarget target{.address_ = "192.0.2.1", .port_ = kTestPort};
    REQUIRE(tracker.discover_target(target));
    CHECK_FALSE(tracker.record_probe_result(target, false));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kUnknown);
    CHECK_FALSE(tracker.record_probe_result(target, false));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kUnknown);
    check_transition(tracker.record_probe_result(target, false), TargetHealthState::kUnknown, TargetHealthState::kDown);
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kDown);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 expands assertions into control flow.
TEST_CASE("TargetHealthTracker resets consecutive counters after opposite results", "[target_health]") {
    TargetHealthTracker tracker{SipHealthProbeSettings{}};
    const SipTarget target{.address_ = "192.0.2.1", .port_ = kTestPort};
    REQUIRE(tracker.discover_target(target));
    constexpr std::array kResults{true, false, true, false, true, false};
    for (const bool success : kResults) {
        CHECK_FALSE(tracker.record_probe_result(target, success));
        const auto health = require_health(tracker, target);
        CHECK(health.state_ == TargetHealthState::kUnknown);
        CHECK(health.consecutive_successes_ == (success ? std::size_t{1} : std::size_t{0}));
        CHECK(health.consecutive_failures_ == (success ? std::size_t{0} : std::size_t{1}));
    }
}

TEST_CASE("TargetHealthTracker maintains independent endpoint health", "[target_health]") {
    constexpr int kAlternatePort = 5070;
    TargetHealthTracker tracker{SipHealthProbeSettings{}};
    const SipTarget first{.address_ = "192.0.2.1", .port_ = kTestPort};
    const SipTarget second{.address_ = "192.0.2.1", .port_ = kAlternatePort};
    const SipTarget third{.address_ = "192.0.2.2", .port_ = kTestPort};
    REQUIRE(tracker.discover_target(first));
    REQUIRE(tracker.discover_target(second));
    REQUIRE(tracker.discover_target(third));
    CHECK_FALSE(tracker.record_probe_result(first, true));
    CHECK_FALSE(tracker.record_probe_result(second, false));
    check_transition(tracker.record_probe_result(first, true), TargetHealthState::kUnknown, TargetHealthState::kUp);
    CHECK_FALSE(tracker.record_probe_result(second, false));
    check_transition(tracker.record_probe_result(second, false), TargetHealthState::kUnknown, TargetHealthState::kDown);
    CHECK_FALSE(tracker.discover_target(first));
    CHECK(require_health(tracker, first).state_ == TargetHealthState::kUp);
    CHECK(require_health(tracker, first).consecutive_successes_ == 2);
    CHECK(require_health(tracker, second).state_ == TargetHealthState::kDown);
    CHECK(require_health(tracker, second).consecutive_failures_ == 3);
    CHECK(require_health(tracker, third).state_ == TargetHealthState::kUnknown);
}

namespace {

struct MonitorFixture {
    static constexpr auto kInterval = std::chrono::seconds{2};
    RoutesStore routes_;
    std::chrono::steady_clock::time_point now_;
    std::vector<std::pair<SipTarget, std::function<void(bool)>>> probes_;
    TargetHealthMonitor monitor_{
        routes_,
        [this](const SipTarget& target, std::function<void(bool)> done) {
            probes_.emplace_back(target, std::move(done));
        },
        SipHealthProbeSettings{.interval_s = static_cast<int>(kInterval.count())},
        [this] { return now_; }};
    SipTarget target_{.address_ = "192.0.2.1", .port_ = kTestPort};

    void apply_snapshot() {
        REQUIRE(routes_.set_snapshot(make_snapshot(target_.address_)));
        monitor_.poll();
    }

    void advance(std::chrono::milliseconds elapsed) {
        now_ += elapsed;
        monitor_.poll();
    }

    void finish(std::size_t index, bool success) {
        const auto done = std::move(probes_.at(index).second);
        done(success);
    }

    TargetHealth health() const {
        if (const auto value = monitor_.health(target_)) {
            return *value;
        }
        FAIL("Expected a monitored SIP target");
        return {};
    }

    void remove_targets() {
        auto snapshot = make_snapshot(target_.address_);
        snapshot.routes.clear();
        const auto result = routes_.set_snapshot(std::move(snapshot));
        REQUIRE(result);
        monitor_.poll();
    }
};

} // namespace

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 expands assertions into control flow.
TEST_CASE_METHOD(
    MonitorFixture,
    "Health monitor lookup returns live endpoint health without changing counters",
    "[target_health]") {
    const SipTarget other{.address_ = target_.address_, .port_ = kTestPort + 1};
    CHECK_FALSE(monitor_.health(target_));
    auto snapshot = make_snapshot(target_.address_);
    auto alternate = snapshot.routes.front().targets.front();
    alternate.port = other.port_;
    snapshot.routes.front().targets.push_back(alternate);
    const auto result = routes_.set_snapshot(std::move(snapshot));
    REQUIRE(result);
    monitor_.poll();
    CHECK(health().state_ == TargetHealthState::kUnknown);
    CHECK_FALSE(monitor_.health({.address_ = "192.0.2.2", .port_ = kTestPort}));

    for (std::size_t round = 0; round < 3; ++round) {
        advance(kInterval);
        REQUIRE(probes_.size() == (round + 1) * 2);
        for (std::size_t index = round * 2; index < probes_.size(); ++index) {
            finish(index, probes_.at(index).first == target_);
        }
    }
    for (int read = 0; read < 3; ++read) {
        const auto healthy = monitor_.health(target_);
        const auto unhealthy = monitor_.health(other);
        if (!healthy || !unhealthy) {
            FAIL("Expected both monitored endpoints");
            return;
        }
        CHECK(healthy->state_ == TargetHealthState::kUp);
        CHECK(healthy->consecutive_successes_ == 3);
        CHECK(healthy->consecutive_failures_ == 0);
        CHECK(unhealthy->state_ == TargetHealthState::kDown);
        CHECK(unhealthy->consecutive_successes_ == 0);
        CHECK(unhealthy->consecutive_failures_ == 3);
    }
    remove_targets();
    CHECK_FALSE(monitor_.health(target_));
    CHECK_FALSE(monitor_.health(other));
}

TEST_CASE_METHOD(
    MonitorFixture,
    "Health monitor respects due times and prevents overlapping probes",
    "[target_health]") {
    apply_snapshot();
    CHECK(probes_.empty());
    advance(kInterval / 2);
    CHECK(probes_.empty());
    advance(kInterval / 2);
    REQUIRE(probes_.size() == 1);
    advance(kInterval);
    CHECK(probes_.size() == 1);
    finish(0, true);
    monitor_.poll();
    REQUIRE(probes_.size() == 2);
    finish(1, true);
    CHECK(health().state_ == TargetHealthState::kUp);
    advance(kInterval / 2);
    CHECK(probes_.size() == 2);
    advance(kInterval / 2);
    CHECK(probes_.size() == 3);
}

TEST_CASE_METHOD(MonitorFixture, "Health monitor staggers and schedules targets independently", "[target_health]") {
    auto snapshot = make_snapshot(target_.address_);
    auto other = snapshot.routes.front().targets.front();
    other.address = "192.0.2.2";
    snapshot.routes.front().targets.push_back(other);
    const auto result = routes_.set_snapshot(std::move(snapshot));
    REQUIRE(result);
    monitor_.poll();
    advance(kInterval / 2);
    REQUIRE(probes_.size() == 1);
    advance(kInterval / 2);
    REQUIRE(probes_.size() == 2);
    CHECK(probes_.at(0).first != probes_.at(1).first);
    finish(1, true);
    advance(kInterval);
    REQUIRE(probes_.size() == 3);
    CHECK(probes_.at(2).first == probes_.at(1).first);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 expands assertions into control flow.
TEST_CASE("Health monitor schedules a full route table in bounded batches", "[target_health]") {
    constexpr int kRuleCount = 512;
    constexpr int kTargetsPerRule = 5;
    constexpr auto kTargetCount = static_cast<std::size_t>(kRuleCount) * static_cast<std::size_t>(kTargetsPerRule);
    constexpr std::size_t kBatchSize = 64;
    constexpr auto kInterval = std::chrono::seconds{1};
    constexpr auto kPollInterval = std::chrono::milliseconds{10};
    auto snapshot = make_snapshot("192.0.2.1");
    const auto prototype = snapshot.routes.front();
    snapshot.routes.clear();
    for (int index = 0; index < kRuleCount; ++index) {
        auto rule = prototype;
        rule.id = std::to_string(index);
        rule.targets.resize(kTargetsPerRule, prototype.targets.front());
        for (int offset = 0; offset < kTargetsPerRule; ++offset) {
            rule.targets.at(static_cast<std::size_t>(offset)).port = kTestPort + (index * kTargetsPerRule) + offset;
        }
        snapshot.routes.push_back(std::move(rule));
    }
    RoutesStore routes;
    const auto result = routes.set_snapshot(std::move(snapshot));
    REQUIRE(result);
    std::chrono::steady_clock::time_point now;
    std::unordered_set<SipTarget, SipTargetHash> probed;
    TargetHealthMonitor monitor(
        routes,
        [&probed](const SipTarget& target, const std::function<void(bool)>& done) {
            CHECK(probed.insert(target).second);
            done(false);
        },
        SipHealthProbeSettings{.interval_s = static_cast<int>(kInterval.count())},
        [&now] { return now; });

    monitor.poll();
    CHECK(probed.empty());
    for (auto elapsed = kPollInterval; elapsed <= kInterval; elapsed += kPollInterval) {
        now += kPollInterval;
        monitor.poll();
    }
    REQUIRE(probed.size() == kTargetCount);

    probed.clear();
    now += kInterval;
    for (std::size_t count = kBatchSize; count <= kTargetCount; count += kBatchSize) {
        monitor.poll();
        REQUIRE(probed.size() == count);
    }
    monitor.poll();
    CHECK(probed.size() == kTargetCount);
}

TEST_CASE_METHOD(MonitorFixture, "Health monitor retains health and deadlines across snapshots", "[target_health]") {
    apply_snapshot();
    advance(kInterval);
    REQUIRE(probes_.size() == 1);
    finish(0, true);
    advance(kInterval / 2);
    apply_snapshot();
    CHECK(health().consecutive_successes_ == 1);
    CHECK(probes_.size() == 1);
    advance(kInterval / 2);
    REQUIRE(probes_.size() == 2);
    finish(1, true);
    CHECK(health().state_ == TargetHealthState::kUp);
}

TEST_CASE_METHOD(MonitorFixture, "Health monitor adds targets while preserving retained health", "[target_health]") {
    apply_snapshot();
    advance(kInterval);
    REQUIRE(probes_.size() == 1);
    finish(0, true);

    auto snapshot = make_snapshot(target_.address_);
    auto other = snapshot.routes.front().targets.front();
    other.address = "192.0.2.2";
    snapshot.routes.front().targets.push_back(other);
    const auto result = routes_.set_snapshot(std::move(snapshot));
    REQUIRE(result);
    monitor_.poll();
    advance(kInterval / 2);
    REQUIRE(probes_.size() == 2);
    CHECK(probes_.at(1).first.address_ == other.address);
    CHECK(health().consecutive_successes_ == 1);
    finish(1, false);
    advance(kInterval / 2);
    REQUIRE(probes_.size() == 3);
    CHECK(probes_.at(2).first == target_);
}

TEST_CASE_METHOD(MonitorFixture, "Health monitor ignores removed targets and stale re-add results", "[target_health]") {
    apply_snapshot();
    advance(kInterval);
    REQUIRE(probes_.size() == 1);
    remove_targets();
    CHECK_FALSE(monitor_.health(target_));
    advance(kInterval);
    CHECK(probes_.size() == 1);
    apply_snapshot();
    advance(kInterval);
    CHECK(probes_.size() == 1);
    finish(0, true);
    CHECK(health().consecutive_successes_ == 0);
    monitor_.poll();
    REQUIRE(probes_.size() == 2);
    remove_targets();
    finish(1, true);
    CHECK_FALSE(monitor_.health(target_));
    advance(kInterval);
    CHECK(probes_.size() == 2);
}

TEST_CASE_METHOD(MonitorFixture, "Health monitor detects removal and re-add between polls", "[target_health]") {
    apply_snapshot();
    advance(kInterval);
    REQUIRE(probes_.size() == 1);
    auto empty = make_snapshot(target_.address_);
    empty.routes.clear();
    const auto result = routes_.set_snapshot(std::move(empty));
    REQUIRE(result);
    REQUIRE(routes_.set_snapshot(make_snapshot(target_.address_)));
    finish(0, true);
    CHECK(health().consecutive_successes_ == 0);
    advance(kInterval);
    REQUIRE(probes_.size() == 2);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 expands assertions into control flow.
TEST_CASE_METHOD(MonitorFixture, "Rediscovered endpoints discard established health", "[target_health]") {
    const bool success = GENERATE(true, false);
    apply_snapshot();
    for (std::size_t index = 0; index < 3; ++index) {
        advance(kInterval);
        REQUIRE(probes_.size() == index + 1);
        finish(index, success);
    }
    CHECK(health().state_ == (success ? TargetHealthState::kUp : TargetHealthState::kDown));
    remove_targets();
    apply_snapshot();
    CHECK(health().state_ == TargetHealthState::kUnknown);
    CHECK(health().consecutive_successes_ == 0);
    CHECK(health().consecutive_failures_ == 0);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 expands assertions into control flow.
TEST_CASE_METHOD(MonitorFixture, "Rules sharing an endpoint share health and recovery", "[target_health]") {
    auto snapshot = make_snapshot(target_.address_);
    auto second = snapshot.routes.front();
    second.id = "second";
    second.match.dest_pattern = "100";
    snapshot.routes.push_back(second);
    const auto result = routes_.set_snapshot(snapshot);
    REQUIRE(result);
    monitor_.poll();
    for (auto& rule : snapshot.routes) {
        auto backup = rule.targets.front();
        backup.address = "192.0.2.2";
        rule.targets.push_back(backup);
    }
    const auto lookup = [this](const SipTarget& target) -> std::optional<TargetHealthState> {
        const auto value = monitor_.health(target);
        return value ? std::optional{value->state_} : std::nullopt;
    };
    constexpr std::size_t kProbeCount = 5;
    for (std::size_t index = 0; index < kProbeCount; ++index) {
        advance(kInterval);
        REQUIRE(probes_.size() == index + 1);
        finish(index, index >= 3);
        if (index == 2 || index == 3) {
            CHECK(health().state_ == TargetHealthState::kDown);
            for (const auto& rule : snapshot.routes) {
                CHECK(select_route_candidates(rule.targets, lookup) == std::vector<std::size_t>{1});
            }
        }
    }
    CHECK(health().state_ == TargetHealthState::kUp);
    for (const auto& rule : snapshot.routes) {
        CHECK(select_route_candidates(rule.targets, lookup) == std::vector<std::size_t>{0, 1});
    }
    CHECK(health().consecutive_successes_ == 2);
}

TEST_CASE_METHOD(MonitorFixture, "Health monitor stops scheduling and ignores outstanding results", "[target_health]") {
    apply_snapshot();
    advance(kInterval);
    REQUIRE(probes_.size() == 1);
    monitor_.stop();
    finish(0, true);
    advance(kInterval);
    CHECK(probes_.size() == 1);
    CHECK_FALSE(monitor_.health(target_));
}

namespace {

using namespace std::chrono_literals;

struct OptionsProbeFixture : SipUdpTest {
    OptionsProbeFixture() {
        reject_outbound_ = false;
        transaction_observer_.on_tx_request = [](pjsip_tx_data*) -> pj_status_t {
            return reject_outbound_ ? PJ_EINVAL : PJ_SUCCESS;
        };
        register_observer();
    }

    OptionsProbeFixture(const OptionsProbeFixture&) = delete;
    OptionsProbeFixture& operator=(const OptionsProbeFixture&) = delete;
    OptionsProbeFixture(OptionsProbeFixture&&) = delete;
    OptionsProbeFixture& operator=(OptionsProbeFixture&&) = delete;

    ~OptionsProbeFixture() { shutdown_stack(); }

    void start_probe(std::chrono::milliseconds timeout = kTargetProbeTimeout, std::string address = "127.0.0.1") {
        stack_.options_probe().send(
            {.address_ = std::move(address), .port_ = peer_.local_endpoint().port()},
            [this](bool success) { probe_results_.push_back(success); },
            timeout);
    }

    static void reject_outbound_requests() { reject_outbound_ = true; }

    void poll(std::chrono::milliseconds duration) {
        const auto deadline = std::chrono::steady_clock::now() + duration;
        while (std::chrono::steady_clock::now() < deadline) {
            stack_.options_probe().poll();
            const pj_time_val timeout{.sec = 0, .msec = 10};
            REQUIRE(pjsip_endpt_handle_events(stack_.endpt(), &timeout) == PJ_SUCCESS);
        }
    }

    void reply_to_probe(const std::string& request, std::string_view status) {
        std::string response = std::format("SIP/2.0 {}\r\n", status);
        for (const std::string_view header : {"Via:", "From:", "To:", "Call-ID:", "CSeq:"}) {
            const auto start = request.find(header);
            REQUIRE(start != std::string::npos);
            const auto end = request.find("\r\n", start);
            REQUIRE(end != std::string::npos);
            response += request.substr(start, end - start);
            if (header == "To:") {
                response += ";tag=peer";
            }
            response += "\r\n";
        }
        response += "Content-Length: 0\r\n\r\n";
        send_request(peer_, response);
    }

    void send_inbound_options() {
        const auto request = std::format(
            "OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
            "Via: SIP/2.0/UDP 127.0.0.1:{};branch=z9hG4bK-inbound-options;rport\r\n"
            "From: <sip:peer@127.0.0.1>;tag=peer\r\n"
            "To: <sip:127.0.0.1>\r\n"
            "Call-ID: inbound-options\r\n"
            "CSeq: 1 OPTIONS\r\n"
            "Max-Forwards: 70\r\nContent-Length: 0\r\n\r\n",
            peer_.local_endpoint().port());
        send_request(peer_, request);
    }

    void shutdown_stack() { stack_.shutdown(); }

    std::vector<bool> probe_results_;

private:
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) — PJSIP callback has no user-data slot
    inline static bool reject_outbound_ = false;
};

} // namespace

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE_METHOD(
    OptionsProbeFixture,
    "Outbound OPTIONS completes once for any final response",
    "[sip][target_health][options-probe]") {
    start_probe();
    auto request = receive_response(peer_);
    REQUIRE(request.starts_with(std::format("OPTIONS sip:127.0.0.1:{} SIP/2.0", peer_.local_endpoint().port())));
    CHECK(request.contains("From: <sip:health-sbc@127.0.0.1"));
    CHECK(request.contains("Contact: <sip:health-sbc@127.0.0.1"));
    reply_to_probe(request, "100 Trying");
    CHECK(probe_results_.empty());

    send_inbound_options();
    CHECK(receive_response(peer_).starts_with("SIP/2.0 200 "));
    CHECK(probe_results_.empty());

    reply_to_probe(request, "200 OK");
    REQUIRE(probe_results_ == std::vector<bool>{true});
    reply_to_probe(request, "200 OK");
    CHECK(probe_results_ == std::vector<bool>{true});

    for (const auto* status : {"401 Unauthorized", "404 Not Found", "408 Request Timeout", "503 Service Unavailable"}) {
        start_probe();
        request = receive_response(peer_);
        REQUIRE(!request.empty());
        reply_to_probe(request, status);
    }
    CHECK(probe_results_ == std::vector<bool>{true, true, true, true, true});
}

TEST_CASE_METHOD(
    OptionsProbeFixture,
    "Outbound OPTIONS fails after its deadline",
    "[sip][target_health][options-probe]") {
    start_probe(200ms);
    const auto request = receive_response(peer_);
    REQUIRE(!request.empty());
    SECTION("Silent peer") {}
    SECTION("Provisional response only") {
        reply_to_probe(request, "100 Trying");
    }
    CHECK(probe_results_.empty());
    poll(300ms);
    REQUIRE(probe_results_ == std::vector<bool>{false});
    reply_to_probe(request, "200 OK");
    CHECK(probe_results_ == std::vector<bool>{false});
}

TEST_CASE_METHOD(
    OptionsProbeFixture,
    "Outbound OPTIONS handles PJSIP transaction timeout",
    "[sip][target_health][options-probe]") {
    constexpr unsigned kTransactionTimeoutMs = 50;
    pjsip_tsx_set_timers(0, 0, 0, kTransactionTimeoutMs);
    start_probe();
    REQUIRE(!receive_response(peer_).empty());
    poll(100ms);
    CHECK(probe_results_ == std::vector<bool>{false});
}

TEST_CASE_METHOD(
    OptionsProbeFixture,
    "Outbound OPTIONS reports failed sends once",
    "[sip][target_health][options-probe]") {
    reject_outbound_requests();
    start_probe();
    REQUIRE(probe_results_ == std::vector<bool>{false});
    poll(50ms);
    CHECK(probe_results_ == std::vector<bool>{false});
    CHECK(receive_response(peer_).empty());
}

TEST_CASE_METHOD(
    OptionsProbeFixture,
    "Stack shutdown completes pending OPTIONS probes",
    "[sip][target_health][options-probe]") {
    start_probe();
    start_probe();
    start_probe(kTargetProbeTimeout, "localhost");
    CHECK(probe_results_.empty());
    shutdown_stack();
    CHECK(probe_results_ == std::vector<bool>{false, false, false});
}

TEST_CASE_METHOD(
    OptionsProbeFixture,
    "Hostname OPTIONS resolves asynchronously",
    "[sip][target_health][options-probe]") {
    start_probe(kTargetProbeTimeout, "localhost");
    CHECK(receive_response(peer_).empty());
    send_inbound_options();
    CHECK(receive_response(peer_).starts_with("SIP/2.0 200 "));
    poll(200ms);
    const auto request = receive_response(peer_);
    REQUIRE(request.starts_with(std::format("OPTIONS sip:localhost:{} SIP/2.0", peer_.local_endpoint().port())));
    reply_to_probe(request, "200 OK");
    CHECK(probe_results_ == std::vector<bool>{true});
}

TEST_CASE_METHOD(
    OptionsProbeFixture,
    "Hostname OPTIONS includes resolution in its deadline",
    "[sip][target_health][options-probe]") {
    start_probe(1ms, "localhost");
    send_inbound_options();
    CHECK(receive_response(peer_).starts_with("SIP/2.0 200 "));
    poll(100ms);
    CHECK(probe_results_ == std::vector<bool>{false});
    CHECK(receive_response(peer_).empty());
}

TEST_CASE("Hostname OPTIONS processes DNS completions in bounded batches", "[sip][target_health][options-probe]") {
    constexpr std::size_t kBatchSize = 64;
    constexpr std::size_t kProbeCount = kBatchSize + 1;
    constexpr int kProbePort = 5060;
    std::vector<bool> results;
    PjsipStack stack;
    REQUIRE(stack.init(PjsipConfig{.bind_ip_ = "127.0.0.1", .sip_port_ = 0}));

    for (std::size_t index = 0; index < kProbeCount; ++index) {
        stack.options_probe().send(
            {.address_ = "localhost", .port_ = kProbePort},
            [&results](bool success) { results.push_back(success); },
            1ms);
    }
    std::this_thread::sleep_for(10ms);
    stack.options_probe().poll();
    REQUIRE(results.size() <= kBatchSize);

    for (std::size_t index = 0; index < kProbeCount; ++index) {
        stack.options_probe().poll();
    }
    CHECK(results == std::vector<bool>(kProbeCount, false));
}

} // namespace SbcEngine
