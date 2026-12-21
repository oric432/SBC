#include <catch2/catch_test_macros.hpp>

#include <array>
#include <map>
#include <optional>
#include <string_view>
#include <unordered_set>
#include <vector>

#include <glaze/glaze.hpp>
#include <glaze/toml/read.hpp>

#include "core/settings.hpp"

#include "sip/route_table/dial_pattern.hpp"
#include "sip/route_table/routes_store.hpp"
#include "sip/route_table/target_health_tracker.hpp"
#include "sip/route_table/target_health_monitor.hpp"

namespace SbcEngine {

struct RuleMatchVectorSource {
    std::string address;
    std::optional<std::string> user;
};

struct RuleMatchVectorExpected {
    Protocols::SipRouteAction action;
    std::optional<std::string> rule_id;
};

struct RuleMatchVectorCase {
    std::string name;
    std::string dialed_number;
    RuleMatchVectorSource source;
    RuleMatchVectorExpected expected;
};

struct RuleMatchVectors {
    int schema_version{};
    std::map<std::string, std::string> matching;
    std::vector<Protocols::SipRouteRule> rules;
    std::vector<RuleMatchVectorCase> cases;
};

namespace {

constexpr int kTestPort = 5060;

Protocols::SipRouteSnapshot make_snapshot(std::string table_id, int version, std::string catch_all_address) {
    Protocols::SipRouteSnapshot snapshot;
    snapshot.schema_version = 2;
    snapshot.table_id = std::move(table_id);
    snapshot.version = version;
    snapshot.routes.emplace_back(
        Protocols::SipRouteRule{
            .id = "catch-all",
            .match = {.dest_pattern = "_.", .source_cidr = {}, .source_user = std::nullopt},
            .action = Protocols::SipRouteAction::kRoute,
            .priority = 1,
            .targets = {Protocols::SipRouteTarget{
                .kind = Protocols::SipRouteTargetKind::kSip,
                .address = std::move(catch_all_address),
                .port = kTestPort,
                .codec = std::nullopt}},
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

} // namespace

TEST_CASE("DialPattern matches exact and Asterisk-style patterns", "[dial_pattern]") {
    struct MatchCase {
        std::string_view pattern_;
        std::string_view match_;
        std::string_view non_match_;
    };
    constexpr std::array kCases{
        MatchCase{.pattern_ = "120", .match_ = "120", .non_match_ = "1205"},
        MatchCase{.pattern_ = "X", .match_ = "X", .non_match_ = "0"},
        MatchCase{.pattern_ = "_X", .match_ = "0", .non_match_ = "x"},
        MatchCase{.pattern_ = "_N", .match_ = "2", .non_match_ = "1"},
        MatchCase{.pattern_ = "_Z", .match_ = "1", .non_match_ = "0"},
        MatchCase{.pattern_ = "_[1-35-7]", .match_ = "5", .non_match_ = "4"},
        MatchCase{.pattern_ = "_12[0-35-7]NZ.", .match_ = "12329x", .non_match_ = "12429x"},
        MatchCase{.pattern_ = "_X.", .match_ = "7a", .non_match_ = "7"},
    };

    for (const MatchCase& test_case : kCases) {
        const auto pattern = DialPattern::create(test_case.pattern_);
        REQUIRE(pattern.has_value());
        CHECK(pattern->matches(test_case.match_));
        CHECK_FALSE(pattern->matches(test_case.non_match_));
    }
}

TEST_CASE("DialPattern reports invalid syntax with an error code", "[dial_pattern]") {
    constexpr std::array kInvalidPatterns{"", "_", "_[]", "_[1", "_[a]", "_[5-1]", "_[1-]", "_12.3", "_*"};

    for (const std::string_view pattern : kInvalidPatterns) {
        const auto invalid = DialPattern::create(pattern);
        REQUIRE_FALSE(invalid.has_value());
        CHECK(invalid.error().code() == std::errc::invalid_argument);
    }
}

TEST_CASE("DialPattern matches and ranks a catch-all Asterisk pattern", "[dial_pattern]") {
    const auto catch_all_pattern = DialPattern::create("_.");
    const auto prefix_pattern = DialPattern::create("_120.");

    REQUIRE(catch_all_pattern.has_value());
    REQUIRE(prefix_pattern.has_value());
    CHECK(catch_all_pattern->matches("anything"));
    CHECK(DialPattern::compare(*prefix_pattern, *catch_all_pattern) == std::strong_ordering::less);
}

TEST_CASE("DialPattern applies the shared destination-specificity vector", "[dial_pattern]") {
    // The shared schema's prefix patterns use this class's equivalent Asterisk syntax.
    const auto prefix_1 = DialPattern::create("_1.");
    const auto prefix_120 = DialPattern::create("_120.");

    REQUIRE(prefix_1.has_value());
    REQUIRE(prefix_120.has_value());
    CHECK(prefix_1->matches("1205555"));
    CHECK(prefix_120->matches("1205555"));
    CHECK(DialPattern::compare(*prefix_120, *prefix_1) == std::strong_ordering::less);
}

TEST_CASE("DialPattern ranks the most specific digit set first", "[dial_pattern]") {
    const auto exact_digit = DialPattern::create("_12[3]X");
    const auto range = DialPattern::create("_12[3-5]X");
    const auto any_digit = DialPattern::create("_12XX");

    REQUIRE(exact_digit.has_value());
    REQUIRE(range.has_value());
    REQUIRE(any_digit.has_value());
    CHECK(DialPattern::compare(*exact_digit, *range) == std::strong_ordering::less);
    CHECK(DialPattern::compare(*range, *any_digit) == std::strong_ordering::less);
}

TEST_CASE("RoutesStore collects distinct SIP targets across rules", "[routes_store]") {
    constexpr int kAlternatePort = 5070;
    constexpr int kAlternateTimeoutMs = 2000;
    RoutesStore routes;
    auto snapshot = make_snapshot("default", 1, "192.0.2.1");
    auto second_rule = snapshot.routes.front();
    second_rule.id = "second";
    second_rule.match.dest_pattern = "100";
    second_rule.targets.front().codec = "PCMU";
    second_rule.targets.front().timeout_ms = kAlternateTimeoutMs;
    second_rule.targets.push_back(
        Protocols::SipRouteTarget{
            .kind = Protocols::SipRouteTargetKind::kSip,
            .address = "192.0.2.1",
            .port = kAlternatePort,
            .codec = std::nullopt,
        });
    second_rule.targets.push_back(
        Protocols::SipRouteTarget{
            .kind = Protocols::SipRouteTargetKind::kSip,
            .address = "192.0.2.2",
            .port = kTestPort,
            .codec = std::nullopt,
        });
    second_rule.targets.push_back(
        Protocols::SipRouteTarget{
            .kind = Protocols::SipRouteTargetKind::kRegistered,
            .address = "alice",
            .codec = std::nullopt,
        });
    snapshot.routes.push_back(std::move(second_rule));

    const auto result = routes.set_snapshot(std::move(snapshot));
    REQUIRE(result);
    CHECK(
        routes.sip_targets() == std::unordered_set<SipTarget, SipTargetHash>{
                                    {.address_ = "192.0.2.1", .port_ = kTestPort},
                                    {.address_ = "192.0.2.1", .port_ = kAlternatePort},
                                    {.address_ = "192.0.2.2", .port_ = kTestPort}});
}

TEST_CASE("RoutesStore refreshes SIP targets for each valid snapshot", "[routes_store]") {
    RoutesStore routes;
    CHECK(routes.sip_targets() == std::nullopt);
    REQUIRE(routes.set_snapshot(make_snapshot("default", 1, "192.0.2.1")));
    CHECK(
        routes.sip_targets() ==
        std::unordered_set<SipTarget, SipTargetHash>{{.address_ = "192.0.2.1", .port_ = kTestPort}});

    const int replacement_version = GENERATE(1, 2);
    REQUIRE(routes.set_snapshot(make_snapshot("default", replacement_version, "192.0.2.2")));
    CHECK(
        routes.sip_targets() ==
        std::unordered_set<SipTarget, SipTargetHash>{{.address_ = "192.0.2.2", .port_ = kTestPort}});

    auto empty = make_snapshot("default", replacement_version, "192.0.2.3");
    empty.routes.clear();
    const auto result = routes.set_snapshot(std::move(empty));
    REQUIRE(result);
    CHECK(routes.sip_targets() == std::unordered_set<SipTarget, SipTargetHash>{});
}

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
}

TEST_CASE("TargetHealthTracker uses default thresholds for nonpositive settings", "[target_health]") {
    const int invalid = GENERATE(0, -1);
    TargetHealthTracker tracker(SipHealthProbeSettings{.failure_threshold = invalid, .success_threshold = invalid});
    const SipTarget target{.address_ = "192.0.2.1", .port_ = kTestPort};
    REQUIRE(tracker.discover_target(target));
    REQUIRE(tracker.record_probe_result(target, false));
    REQUIRE(tracker.record_probe_result(target, false));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kUnknown);
    REQUIRE(tracker.record_probe_result(target, false));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kDown);
    REQUIRE(tracker.record_probe_result(target, true));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kDown);
    REQUIRE(tracker.record_probe_result(target, true));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kUp);
}

TEST_CASE("TargetHealthTracker applies custom thresholds", "[target_health]") {
    TargetHealthTracker tracker(SipHealthProbeSettings{.failure_threshold = 1, .success_threshold = 3});
    const SipTarget target{.address_ = "192.0.2.1", .port_ = kTestPort};
    REQUIRE(tracker.discover_target(target));
    REQUIRE(tracker.record_probe_result(target, false));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kDown);
    REQUIRE(tracker.record_probe_result(target, true));
    REQUIRE(tracker.record_probe_result(target, true));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kDown);
    REQUIRE(tracker.record_probe_result(target, true));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kUp);
}

TEST_CASE("Health monitoring uses the default interval for nonpositive settings", "[target_health]") {
    const int invalid = GENERATE(0, -1);
    RoutesStore routes;
    REQUIRE(routes.set_snapshot(make_snapshot("default", 1, "192.0.2.1")));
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
    TargetHealthTracker tracker;
    const SipTarget target{.address_ = "192.0.2.1", .port_ = kTestPort};
    CHECK_FALSE(tracker.health(target).has_value());
    REQUIRE(tracker.discover_target(target));
    const auto health = require_health(tracker, target);
    CHECK(health.state_ == TargetHealthState::kUnknown);
    CHECK(health.consecutive_successes_ == 0);
    CHECK(health.consecutive_failures_ == 0);
}

TEST_CASE("TargetHealthTracker rejects results for undiscovered targets", "[target_health]") {
    TargetHealthTracker tracker;
    const SipTarget target{.address_ = "192.0.2.1", .port_ = kTestPort};
    const bool success = GENERATE(true, false);
    CHECK_FALSE(tracker.record_probe_result(target, success));
    CHECK_FALSE(tracker.health(target).has_value());
    REQUIRE(tracker.discover_target(target));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kUnknown);
}

TEST_CASE("TargetHealthTracker applies hysteresis to established targets", "[target_health]") {
    TargetHealthTracker tracker;
    const SipTarget target{.address_ = "192.0.2.1", .port_ = kTestPort};
    REQUIRE(tracker.discover_target(target));
    REQUIRE(tracker.record_probe_result(target, true));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kUnknown);
    REQUIRE(tracker.record_probe_result(target, true));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kUp);
    REQUIRE(tracker.record_probe_result(target, false));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kUp);
    REQUIRE(tracker.record_probe_result(target, false));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kUp);
    REQUIRE(tracker.record_probe_result(target, false));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kDown);
    REQUIRE(tracker.record_probe_result(target, true));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kDown);
    REQUIRE(tracker.record_probe_result(target, true));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kUp);
}

TEST_CASE("TargetHealthTracker marks an unknown target down after three failures", "[target_health]") {
    TargetHealthTracker tracker;
    const SipTarget target{.address_ = "192.0.2.1", .port_ = kTestPort};
    REQUIRE(tracker.discover_target(target));
    REQUIRE(tracker.record_probe_result(target, false));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kUnknown);
    REQUIRE(tracker.record_probe_result(target, false));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kUnknown);
    REQUIRE(tracker.record_probe_result(target, false));
    CHECK(require_health(tracker, target).state_ == TargetHealthState::kDown);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 expands assertions into control flow.
TEST_CASE("TargetHealthTracker resets consecutive counters after opposite results", "[target_health]") {
    TargetHealthTracker tracker;
    const SipTarget target{.address_ = "192.0.2.1", .port_ = kTestPort};
    REQUIRE(tracker.discover_target(target));
    constexpr std::array kResults{true, false, true, false, true, false};
    for (const bool success : kResults) {
        REQUIRE(tracker.record_probe_result(target, success));
        const auto health = require_health(tracker, target);
        CHECK(health.state_ == TargetHealthState::kUnknown);
        CHECK(health.consecutive_successes_ == (success ? std::size_t{1} : std::size_t{0}));
        CHECK(health.consecutive_failures_ == (success ? std::size_t{0} : std::size_t{1}));
    }
}

TEST_CASE("TargetHealthTracker maintains independent endpoint health", "[target_health]") {
    constexpr int kAlternatePort = 5070;
    TargetHealthTracker tracker;
    const SipTarget first{.address_ = "192.0.2.1", .port_ = kTestPort};
    const SipTarget second{.address_ = "192.0.2.1", .port_ = kAlternatePort};
    const SipTarget third{.address_ = "192.0.2.2", .port_ = kTestPort};
    REQUIRE(tracker.discover_target(first));
    REQUIRE(tracker.discover_target(second));
    REQUIRE(tracker.discover_target(third));
    REQUIRE(tracker.record_probe_result(first, true));
    REQUIRE(tracker.record_probe_result(second, false));
    REQUIRE(tracker.record_probe_result(first, true));
    REQUIRE(tracker.record_probe_result(second, false));
    REQUIRE(tracker.record_probe_result(second, false));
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
        REQUIRE(routes_.set_snapshot(make_snapshot("default", 1, target_.address_)));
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
        auto snapshot = make_snapshot("default", 1, target_.address_);
        snapshot.routes.clear();
        const auto result = routes_.set_snapshot(std::move(snapshot));
        REQUIRE(result);
        monitor_.poll();
    }
};

} // namespace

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
    auto snapshot = make_snapshot("default", 1, target_.address_);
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

    auto snapshot = make_snapshot("default", 1, target_.address_);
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
    auto empty = make_snapshot("default", 1, target_.address_);
    empty.routes.clear();
    const auto result = routes_.set_snapshot(std::move(empty));
    REQUIRE(result);
    REQUIRE(routes_.set_snapshot(make_snapshot("default", 1, target_.address_)));
    finish(0, true);
    CHECK(health().consecutive_successes_ == 0);
    advance(kInterval);
    REQUIRE(probes_.size() == 2);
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

TEST_CASE("RoutesStore applies the first snapshot unconditionally", "[routes_store]") {
    RoutesStore routes;
    REQUIRE(routes.set_snapshot(make_snapshot("default", 1, "192.0.2.1")));
    REQUIRE(routes.version() == 1);
    const auto decision = routes.decide(
        RouteQuery{.destination_ = "anything", .source_address_ = "192.0.2.1", .source_user_ = std::nullopt});
    REQUIRE(decision.rule_.has_value());
    // The has_value() check above is hidden from clang-tidy's dataflow
    // inside Catch2's REQUIRE macro expansion.
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
    REQUIRE(decision.rule_->targets.front().address == "192.0.2.1");
}

TEST_CASE("RoutesStore applies a newer version for the same table", "[routes_store]") {
    RoutesStore routes;
    REQUIRE(routes.set_snapshot(make_snapshot("default", 1, "192.0.2.1")));
    REQUIRE(routes.set_snapshot(make_snapshot("default", 2, "192.0.2.2")));
    REQUIRE(routes.version() == 2);
    const auto decision = routes.decide(
        RouteQuery{.destination_ = "anything", .source_address_ = "192.0.2.1", .source_user_ = std::nullopt});
    REQUIRE(decision.rule_.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access) -- see above.
    REQUIRE(decision.rule_->targets.front().address == "192.0.2.2");
}

TEST_CASE(
    "RoutesStore applies a snapshot unconditionally even at a non-increasing version for the same table",
    "[routes_store]") {
    // Out-of-order delivery is guarded upstream now, by WsEnvelope::seq (see
    // ControlPlaneClient::on_read()) -- RoutesStore itself no longer filters.
    RoutesStore routes;
    REQUIRE(routes.set_snapshot(make_snapshot("default", 2, "192.0.2.2")));
    REQUIRE(routes.set_snapshot(make_snapshot("default", 1, "192.0.2.1")));
    REQUIRE(routes.version() == 1);
    const auto decision = routes.decide(
        RouteQuery{.destination_ = "anything", .source_address_ = "192.0.2.1", .source_user_ = std::nullopt});
    REQUIRE(decision.rule_.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access) -- see above.
    REQUIRE(decision.rule_->targets.front().address == "192.0.2.1");
}

TEST_CASE("RoutesStore applies a snapshot for a different table regardless of version", "[routes_store]") {
    constexpr int kHigherVersion = 5;
    RoutesStore routes;
    REQUIRE(routes.set_snapshot(make_snapshot("default", kHigherVersion, "192.0.2.2")));
    REQUIRE(routes.set_snapshot(make_snapshot("other", 1, "192.0.2.3")));
    REQUIRE(routes.version() == 1);
    const auto decision = routes.decide(
        RouteQuery{.destination_ = "anything", .source_address_ = "192.0.2.1", .source_user_ = std::nullopt});
    REQUIRE(decision.rule_.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access) -- see above.
    REQUIRE(decision.rule_->targets.front().address == "192.0.2.3");
}

TEST_CASE("RoutesStore rejects an invalid snapshot without replacing the active route", "[routes_store]") {
    RoutesStore routes;
    REQUIRE(routes.set_snapshot(make_snapshot("default", 1, "192.0.2.1")));

    auto invalid = make_snapshot("default", 2, "192.0.2.2");
    auto invalid_rule = invalid.routes.front();
    invalid_rule.id = "invalid";
    invalid_rule.match.dest_pattern = "_[]";
    invalid.routes.push_back(std::move(invalid_rule));
    const auto result = routes.set_snapshot(std::move(invalid));
    REQUIRE_FALSE(result);

    CHECK(routes.version() == 1);
    CHECK(
        routes.sip_targets() ==
        std::unordered_set<SipTarget, SipTargetHash>{{.address_ = "192.0.2.1", .port_ = kTestPort}});
    const auto decision = routes.decide(
        RouteQuery{.destination_ = "anything", .source_address_ = "192.0.2.1", .source_user_ = std::nullopt});
    REQUIRE(decision.rule_.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access) -- see above.
    CHECK(decision.rule_->targets.front().address == "192.0.2.1");
}

TEST_CASE("RoutesStore rejects malformed CIDRs and invalid action-target combinations", "[routes_store]") {
    RoutesStore routes;

    auto malformed_cidr = make_snapshot("default", 1, "192.0.2.1");
    malformed_cidr.routes.front().match.source_cidr = {"192.0.2.0/not-a-prefix"};
    REQUIRE_FALSE(routes.set_snapshot(std::move(malformed_cidr)));

    auto reject_with_target = make_snapshot("default", 1, "192.0.2.1");
    reject_with_target.routes.front().action = Protocols::SipRouteAction::kReject;
    REQUIRE_FALSE(routes.set_snapshot(std::move(reject_with_target)));
}

TEST_CASE("RoutesStore rejects reserved From and To rewrites", "[routes_store]") {
    RoutesStore routes;

    auto from_rewrite = make_snapshot("default", 1, "192.0.2.1");
    from_rewrite.routes.front().rewrite.from_rewrite = "caller";
    REQUIRE_FALSE(routes.set_snapshot(std::move(from_rewrite)));

    auto to_rewrite = make_snapshot("default", 1, "192.0.2.1");
    to_rewrite.routes.front().rewrite.to_rewrite = "recipient";
    REQUIRE_FALSE(routes.set_snapshot(std::move(to_rewrite)));
}

TEST_CASE("RoutesStore rejects invalid SIP user rewrite prefixes", "[routes_store]") {
    const auto* const prefix = GENERATE("12@", "12;", "12>", "12 3", "12\t", "12\n", "12:", "12%", "12%2", "12%GG");
    CAPTURE(prefix);
    RoutesStore routes;
    REQUIRE(routes.set_snapshot(make_snapshot("default", 1, "192.0.2.1")));
    auto snapshot = make_snapshot("default", 2, "192.0.2.2");
    auto& rewrite = snapshot.routes.front().rewrite;

    SECTION("strip prefix") {
        rewrite.strip_prefix = prefix;
    }
    SECTION("add prefix") {
        rewrite.add_prefix = prefix;
    }

    const auto result = routes.set_snapshot(std::move(snapshot));
    if (!result) {
        CHECK(result.error().code() == std::errc::invalid_argument);
    }
    REQUIRE_FALSE(result);
    CHECK(routes.version() == 1);
}

TEST_CASE("RoutesStore accepts valid SIP user rewrite prefixes", "[routes_store]") {
    const auto* const prefix = GENERATE("", "+120", "*9", "sales-team_", "a%2Bb");
    CAPTURE(prefix);
    RoutesStore routes;
    auto snapshot = make_snapshot("default", 1, "192.0.2.1");
    auto& rewrite = snapshot.routes.front().rewrite;
    rewrite.strip_prefix = prefix;
    rewrite.add_prefix = prefix;
    const auto result = routes.set_snapshot(std::move(snapshot));
    REQUIRE(result);
}

TEST_CASE("RoutesStore accepts target failover timeout defaults and rejects negative values", "[routes_store]") {
    RoutesStore routes;
    auto snapshot = make_snapshot("default", 1, "192.0.2.1");

    REQUIRE(snapshot.routes.front().targets.front().timeout_ms == 4000);
    REQUIRE(routes.set_snapshot(snapshot));

    auto zero_timeout = snapshot;
    zero_timeout.routes.front().targets.front().timeout_ms = 0;
    REQUIRE(routes.set_snapshot(std::move(zero_timeout)));

    auto negative_timeout = std::move(snapshot);
    negative_timeout.routes.front().targets.front().timeout_ms = -1;
    REQUIRE_FALSE(routes.set_snapshot(std::move(negative_timeout)));
}

TEST_CASE("SipRouteTarget derives its effective failover timeout", "[sip_routes]") {
    Protocols::SipRouteTarget target;

    CHECK(Protocols::effective_timeout(target) == Protocols::kDefaultTargetTimeoutMs);
    target.timeout_ms = 2500;
    CHECK(Protocols::effective_timeout(target) == 2500);
    target.timeout_ms = 0;
    CHECK(Protocols::effective_timeout(target) == Protocols::kDefaultTargetTimeoutMs);
    target.timeout_ms = -1;
    CHECK(Protocols::effective_timeout(target) == Protocols::kDefaultTargetTimeoutMs);
}

TEST_CASE("RoutesStore rejects an unsupported snapshot schema version", "[routes_store]") {
    RoutesStore routes;
    auto unsupported = make_snapshot("default", 1, "192.0.2.1");
    unsupported.schema_version = 3;

    REQUIRE_FALSE(routes.set_snapshot(std::move(unsupported)));
}

TEST_CASE("RoutesStore rejects duplicate rule IDs", "[routes_store]") {
    RoutesStore routes;
    auto duplicate_ids = make_snapshot("default", 1, "192.0.2.1");
    duplicate_ids.routes.push_back(duplicate_ids.routes.front());

    REQUIRE_FALSE(routes.set_snapshot(duplicate_ids));
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 expands each section into control flow.
TEST_CASE("RoutesStore enforces each snapshot size limit independently", "[routes_store]") {
    constexpr std::size_t kRuleCount = 512;
    constexpr std::size_t kFieldBytes = 256;
    constexpr std::size_t kCidrCount = 16;
    constexpr std::size_t kTargetCount = 5;
    const auto excess = GENERATE(std::size_t{0}, std::size_t{1});
    CAPTURE(excess);

    RoutesStore routes;
    REQUIRE(routes.set_snapshot(make_snapshot("default", 1, "192.0.2.1")));
    auto snapshot = make_snapshot("default", 2, "192.0.2.2");
    auto& rule = snapshot.routes.front();

    SECTION("rules per snapshot") {
        const auto template_rule = rule;
        for (std::size_t index = 1; index < kRuleCount + excess; ++index) {
            auto extra_rule = template_rule;
            extra_rule.id += std::to_string(index);
            snapshot.routes.push_back(std::move(extra_rule));
        }
    }
    SECTION("bytes per rule ID") {
        rule.id.assign(kFieldBytes + excess, 'r');
    }
    SECTION("bytes per dial pattern") {
        rule.match.dest_pattern.assign(kFieldBytes + excess, '1');
    }
    SECTION("bytes per source user") {
        rule.match.source_user = std::string(kFieldBytes + excess, 'u');
    }
    SECTION("bytes per target address") {
        rule.targets.front().address.assign(kFieldBytes + excess, 'a');
    }
    SECTION("source CIDRs per rule") {
        rule.match.source_cidr.assign(kCidrCount + excess, "192.0.2.0/24");
    }
    SECTION("targets per rule") {
        rule.targets.resize(kTargetCount + excess, rule.targets.front());
    }

    const auto result = routes.set_snapshot(std::move(snapshot));
    if (excess == 0) {
        REQUIRE(result);
        CHECK(routes.version() == 2);
    }
    else {
        REQUIRE_FALSE(result);
        // Catch2's REQUIRE_FALSE does not expose the check to clang-tidy.
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
        CHECK(result.error().code() == std::errc::invalid_argument);
        CHECK(routes.version() == 1);
        const auto decision = routes.decide(
            RouteQuery{.destination_ = "anything", .source_address_ = "192.0.2.1", .source_user_ = std::nullopt});
        CHECK(decision.kind_ == RouteDecision::Kind::kRoute);
        REQUIRE(decision.rule_.has_value());
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
        CHECK(decision.rule_->targets.front().address == "192.0.2.1");
    }
}

TEST_CASE("RoutesStore validates IPv4 CIDRs by address and prefix", "[routes_store]") {
    RoutesStore routes;
    auto snapshot = make_snapshot("default", 1, "192.0.2.1");

    SECTION("equivalent prefixes match the same host") {
        const auto* const cidr = GENERATE("255.255.255.255/32", "255.255.255.255/032");
        snapshot.routes.front().match.source_cidr = {cidr};
        REQUIRE(routes.set_snapshot(snapshot));

        const RouteQuery query{
            .destination_ = "anything",
            .source_address_ = "255.255.255.255",
            .source_user_ = std::nullopt,
        };
        CHECK(routes.decide(query).kind_ == RouteDecision::Kind::kRoute);
        auto other_host = query;
        other_host.source_address_ = "255.255.255.254";
        CHECK(routes.decide(other_host).kind_ == RouteDecision::Kind::kReject);
    }
    SECTION("invalid addresses and prefixes are rejected") {
        const auto* const cidr = GENERATE("256.255.255.255/32", "255.255.255.255/", "255.255.255.255/033");
        CAPTURE(cidr);
        snapshot.routes.front().match.source_cidr = {cidr};
        CHECK_FALSE(routes.set_snapshot(snapshot));
    }
}

TEST_CASE("RoutesStore follows shared v2 route-ranking vectors", "[routes_store]") {
    RuleMatchVectors vectors;
    std::string buffer;
    REQUIRE_FALSE(glz::read_file_json(vectors, SBC_RULE_MATCH_VECTORS_PATH, buffer));
    REQUIRE(vectors.schema_version == 1);
    RoutesStore routes;
    REQUIRE(routes.set_snapshot(
        Protocols::SipRouteSnapshot{
            .schema_version = 2,
            .table_id = "shared-vectors",
            .version = 1,
            .routes = std::move(vectors.rules),
        }));
    for (const RuleMatchVectorCase& test_case : vectors.cases) {
        DYNAMIC_SECTION(test_case.name) {
            const auto decision = routes.decide(
                RouteQuery{
                    .destination_ = test_case.dialed_number,
                    .source_address_ = test_case.source.address,
                    .source_user_ = test_case.source.user,
                });
            const auto expected_kind = test_case.expected.action == Protocols::SipRouteAction::kRoute
                                           ? RouteDecision::Kind::kRoute
                                           : RouteDecision::Kind::kReject;
            REQUIRE(decision.kind_ == expected_kind);
            REQUIRE(decision.rule_.has_value() == test_case.expected.rule_id.has_value());
            if (test_case.expected.rule_id) {
                // NOLINTNEXTLINE(bugprone-unchecked-optional-access) -- checked above.
                CHECK(decision.rule_->id == *test_case.expected.rule_id);
            }
        }
    }
}

TEST_CASE("RoutesStore rejects an unmatched route query", "[routes_store]") {
    RoutesStore routes;
    REQUIRE(routes.set_snapshot(make_snapshot("default", 1, "192.0.2.1")));
    const auto decision = routes.decide(
        RouteQuery{.destination_ = "unmatched", .source_address_ = "192.0.2.1", .source_user_ = std::nullopt});
    REQUIRE(decision.kind_ == RouteDecision::Kind::kRoute);

    auto no_match = make_snapshot("default", 2, "192.0.2.1");
    no_match.routes.front().match.dest_pattern = "100";
    REQUIRE(routes.set_snapshot(no_match));
    const auto rejected =
        routes.decide(RouteQuery{.destination_ = "200", .source_address_ = "192.0.2.1", .source_user_ = std::nullopt});
    CHECK(rejected.kind_ == RouteDecision::Kind::kReject);
    CHECK_FALSE(rejected.rule_.has_value());
}

} // namespace SbcEngine
