#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <barrier>
#include <thread>
#include <map>
#include <optional>
#include <string_view>
#include <vector>

#include <glaze/glaze.hpp>

#include "metrics/metrics.hpp"
#include "sip/route_table/dial_pattern.hpp"
#include "sip/route_table/routes_store.hpp"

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
    invalid.routes.front().match.dest_pattern = "_[]";
    REQUIRE_FALSE(routes.set_snapshot(std::move(invalid)));

    CHECK(routes.version() == 1);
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

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertions expand into control flow.
TEST_CASE("Metrics aggregates process identity and engine state", "[engine_status]") {
    RoutesStore routes;
    const auto startup = std::chrono::steady_clock::time_point{};
    auto now = startup;
    const auto boot = create_boot_id();
    const auto next_boot = create_boot_id();
    REQUIRE(boot.has_value());
    REQUIRE(next_boot.has_value());
    CHECK_FALSE(boot.value().empty());
    CHECK(boot.value() != next_boot.value());
    Metrics status("engine-test", boot.value(), startup, [&now] { return now; });
    CHECK(status.snapshot().boot_id == boot.value());
    CHECK(status.snapshot().engine_id == "engine-test");
    CHECK(status.snapshot().version == kEngineVersion);
    CHECK(status.snapshot().version == "2");
    CHECK(status.snapshot().uptime_seconds == 0);
    CHECK(status.snapshot().state == Protocols::EngineState::Starting);
    CHECK_FALSE(status.snapshot().route_snapshot_version.has_value());
    constexpr std::chrono::milliseconds kElapsed{1999};
    now += kElapsed;
    status.set_ready(true);
    const auto ready = status.snapshot();
    CHECK(ready.uptime_seconds == 1);
    CHECK(ready.state == Protocols::EngineState::Ready);
    CHECK(ready.engine_id == "engine-test");
    CHECK(ready.boot_id == boot.value());
    CHECK(ready.version == "2");
    REQUIRE(routes.set_snapshot(make_snapshot("default", 0, "192.0.2.1")));
    CHECK_FALSE(status.snapshot().route_snapshot_version.has_value());
    status.routing().publish_applied_version(0);
    CHECK(status.snapshot().route_snapshot_version == 0);
    const auto serialized = glz::write_json(status.snapshot());
    REQUIRE(serialized);
    CHECK(
        *serialized ==
        "{\"engine_id\":\"engine-test\",\"boot_id\":\"" + boot.value() +
            "\",\"version\":\"2\",\"uptime_seconds\":1,\"state\":\"ready\",\"route_snapshot_version\":0,\"metrics\":{"
            "\"calls_active\":0,\"calls_peak\":0,\"calls_total\":0,\"registered_users\":0}}");
    auto invalid = make_snapshot("default", 2, "192.0.2.2");
    invalid.schema_version = 3;
    const auto rejected = routes.set_snapshot(std::move(invalid));
    REQUIRE_FALSE(rejected);
    CHECK(status.snapshot().route_snapshot_version == 0);
    status.set_ready(false);
    CHECK(status.snapshot().state == Protocols::EngineState::Starting);
    CHECK(status.snapshot().boot_id == ready.boot_id);

    const Metrics restarted("engine-test", next_boot.value(), now, [&now] { return now; });
    CHECK(restarted.snapshot().engine_id == ready.engine_id);
    CHECK(restarted.snapshot().boot_id != ready.boot_id);
    CHECK(restarted.snapshot().uptime_seconds == 0);
    CHECK(restarted.snapshot().state == Protocols::EngineState::Starting);
    CHECK_FALSE(restarted.snapshot().route_snapshot_version.has_value());
    CHECK(status.snapshot().route_snapshot_version == 0);
    CHECK_FALSE(ready.route_snapshot_version.has_value());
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
