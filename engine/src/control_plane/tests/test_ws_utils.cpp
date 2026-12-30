// NOLINTBEGIN(bugprone-unchecked-optional-access)

#include <catch2/catch_test_macros.hpp>

#include "control_plane/ws_utils.hpp"
#include "core/utils/error.hpp"
#include "metrics/metrics.hpp"

namespace SbcEngine {

TEST_CASE("parse_ws_url parses host, port and target") {
    const auto result = parse_ws_url("ws://127.0.0.1:3001/ws/engine");

    REQUIRE(result.has_value());
    CHECK(result->host_ == "127.0.0.1");
    CHECK(result->port_ == "3001");
    CHECK(result->target_ == "/ws/engine");
}

TEST_CASE("parse_ws_url defaults target to / when none is given") {
    const auto result = parse_ws_url("ws://127.0.0.1:3001");

    REQUIRE(result.has_value());
    CHECK(result->host_ == "127.0.0.1");
    CHECK(result->port_ == "3001");
    CHECK(result->target_ == "/");
}

TEST_CASE("parse_ws_url rejects a non-ws scheme") {
    const auto result = parse_ws_url("wss://127.0.0.1:3001/ws/engine");

    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().message().contains("must start with \"ws://\""));
}

TEST_CASE("parse_ws_url rejects a missing port") {
    const auto result = parse_ws_url("ws://127.0.0.1/ws/engine");

    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().message().contains("missing a port"));
}

TEST_CASE("parse_envelope parses a snapshot envelope") {
    const auto result = parse_envelope(R"({
        "type": "snapshot",
        "routes_snapshot": {
            "schema_version": 2,
            "table_id": "main-routes",
            "version": 3,
            "routes": [{
                "id": "alice-route",
                "match": {"dest_pattern": "sip:alice@example.com", "source_cidr": []},
                "action": "route",
                "priority": 10,
                "targets": [{"kind": "sip", "address": "192.168.1.10", "port": 5060, "codec": "PCMA", "timeout_ms": 1000}],
                "rewrite": {}
            }]
        }
    })");

    REQUIRE(result.has_value());
    CHECK(result->type == "snapshot");
    REQUIRE(result->routes_snapshot.has_value());
    CHECK(result->routes_snapshot->table_id == "main-routes");
    CHECK(result->routes_snapshot->version == 3);
    REQUIRE(result->routes_snapshot->routes.size() == 1);
    CHECK(result->routes_snapshot->routes.front().match.dest_pattern == "sip:alice@example.com");
}

TEST_CASE("parse_envelope defaults an omitted route target timeout to four seconds") {
    const auto result = parse_envelope(R"({
        "type": "snapshot",
        "routes_snapshot": {
            "schema_version": 2,
            "table_id": "main-routes",
            "version": 3,
            "routes": [{
                "id": "alice-route",
                "match": {"dest_pattern": "sip:alice@example.com", "source_cidr": []},
                "action": "route",
                "priority": 10,
                "targets": [{"kind": "sip", "address": "192.168.1.10", "port": 5060}],
                "rewrite": {}
            }]
        }
    })");

    REQUIRE(result.has_value());
    REQUIRE(result->routes_snapshot.has_value());
    REQUIRE(result->routes_snapshot->routes.size() == 1);
    CHECK(result->routes_snapshot->routes.front().targets.front().timeout_ms == 4000);
}

TEST_CASE("parse_envelope parses a seq field when present") {
    const auto result = parse_envelope(R"({"type": "snapshot", "seq": 7})");

    REQUIRE(result.has_value());
    REQUIRE(result->seq.has_value());
    CHECK(*result->seq == 7);
}

TEST_CASE("parse_envelope leaves seq unset when absent") {
    const auto result = parse_envelope(R"({"type": "registration"})");

    REQUIRE(result.has_value());
    CHECK_FALSE(result->seq.has_value());
}

TEST_CASE("parse_incoming_message parses snapshots and acknowledgement outcomes") {
    const auto snapshot = parse_incoming_message(R"({"type":"snapshot","seq":7})");
    const auto success = parse_incoming_message(R"({"type":"ack","success":true})");
    const auto failure = parse_incoming_message(R"({"type":"ack","success":false})");

    REQUIRE(snapshot.has_value());
    REQUIRE(std::holds_alternative<Protocols::WsEnvelope>(*snapshot));
    CHECK(std::get<Protocols::WsEnvelope>(*snapshot).seq == 7);
    REQUIRE(success.has_value());
    REQUIRE(std::holds_alternative<Protocols::WsAck>(*success));
    CHECK(std::get<Protocols::WsAck>(*success).success);
    REQUIRE(failure.has_value());
    REQUIRE(std::holds_alternative<Protocols::WsAck>(*failure));
    CHECK_FALSE(std::get<Protocols::WsAck>(*failure).success);
}

TEST_CASE("parse_envelope parses a seq value beyond int32 range") {
    // A long-running backend's counter isn't bounded at 2^31 (see WsEnvelope::seq's
    // own doc comment) -- seq has to be wide enough that this doesn't fail the
    // whole envelope's parse.
    const auto result = parse_envelope(R"({"type": "snapshot", "seq": 3000000000})");

    REQUIRE(result.has_value());
    REQUIRE(result->seq.has_value());
    CHECK(*result->seq == 3000000000);
}

TEST_CASE("parse_envelope parses an unrecognized message type without failing") {
    const auto result = parse_envelope(R"({"type": "something_new"})");

    REQUIRE(result.has_value());
    CHECK(result->type == "something_new");
    CHECK_FALSE(result->routes_snapshot.has_value());
}

TEST_CASE("make_envelope sets each message's type and payload field") {
    CHECK(make_envelope(Protocols::RegistrationEvent{}).type == "registration");
    CHECK(make_envelope(Protocols::RegistrationEvent{}).registration.has_value());
    CHECK(make_envelope(Protocols::CallStarted{}).type == "call_started");
    CHECK(make_envelope(Protocols::CallStarted{}).call_started.has_value());
    CHECK(make_envelope(Protocols::CallUpdated{}).type == "call_updated");
    CHECK(make_envelope(Protocols::CallUpdated{}).call_updated.has_value());
    CHECK(make_envelope(Protocols::CallTerminated{}).type == "call_terminated");
    CHECK(make_envelope(Protocols::CallTerminated{}).call_terminated.has_value());
}

TEST_CASE("serialize_envelope round-trips a call_terminated event and omits unset optionals") {
    constexpr int kDurationSeconds = 42;
    const auto envelope = make_envelope(
        Protocols::CallTerminated{
            .sip_call_id = "abc@host",
            .status = std::string(Protocols::CallStatus::kSuccess),
            .failure_reason = std::nullopt,
            .ended_at = "2026-09-20T10:00:00.000Z",
            .duration_seconds = kDurationSeconds,
        });

    const auto json = serialize_envelope(envelope);
    REQUIRE(json.has_value());
    CHECK_FALSE(json->contains("failure_reason"));
    CHECK_FALSE(json->contains("call_started"));
    CHECK_FALSE(json->contains("engine_status"));

    const auto parsed = parse_envelope(*json);
    REQUIRE(parsed.has_value());
    CHECK(parsed->type == "call_terminated");
    REQUIRE(parsed->call_terminated.has_value());
    CHECK(parsed->call_terminated->sip_call_id == "abc@host");
    CHECK(parsed->call_terminated->status == "Success");
    CHECK(parsed->call_terminated->duration_seconds == kDurationSeconds);
}

TEST_CASE("engine status serializes both startup states and optional route version") {
    constexpr std::uint64_t kUptimeSeconds = 1234;
    Protocols::EngineStatus status{.engine_id = "engine-01", .boot_id = "process-01", .uptime_seconds = kUptimeSeconds};
    const auto state = GENERATE(Protocols::EngineState::Starting, Protocols::EngineState::Ready);
    status.state = state;
    const auto route_version = GENERATE(std::optional<std::int64_t>{}, std::optional<std::int64_t>{42});
    status.route_snapshot_version = route_version;
    const auto json = serialize_envelope(make_envelope(status));
    REQUIRE(json.has_value());
    CHECK(json->contains(R"("version":"2")"));
    CHECK(json->contains(state == Protocols::EngineState::Starting ? R"("state":"starting")" : R"("state":"ready")"));
    CHECK(json->contains("route_snapshot_version") == route_version.has_value());
    CHECK_FALSE(json->contains(R"("route_snapshot_version":null)"));
    CHECK_FALSE(json->contains("metrics"));
    CHECK_FALSE(json->contains("registration"));
    CHECK_FALSE(json->contains("seq"));
    const auto parsed = parse_envelope(*json);
    REQUIRE(parsed.has_value());
    CHECK(parsed->type == "engine_status");
    REQUIRE(parsed->engine_status.has_value());
    CHECK(parsed->engine_status->engine_id == status.engine_id);
    CHECK(parsed->engine_status->boot_id == status.boot_id);
    CHECK(parsed->engine_status->version == "2");
    CHECK(parsed->engine_status->uptime_seconds == kUptimeSeconds);
    CHECK(parsed->engine_status->state == state);
    CHECK(parsed->engine_status->route_snapshot_version == route_version);
}

TEST_CASE("engine status round-trips populated and zero business metrics") {
    const auto metrics = GENERATE(
        Protocols::EngineBusinessMetrics{},
        (Protocols::EngineBusinessMetrics{
            .calls_active = 3,
            .calls_peak = 7,
            .calls_total = 12,
            .registered_users = 5}));
    const Protocols::EngineStatus status{
        .engine_id = "engine-01",
        .boot_id = "process-01",
        .metrics = metrics,
    };
    const auto json = serialize_envelope(make_envelope(status));
    REQUIRE(json.has_value());
    CHECK(json->contains(R"("metrics":{)"));
    CHECK(json->contains("calls_active"));
    CHECK(json->contains("calls_peak"));
    CHECK(json->contains("calls_total"));
    CHECK(json->contains("registered_users"));
    const auto parsed = parse_envelope(*json);
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->engine_status.has_value());
    REQUIRE(parsed->engine_status->metrics.has_value());
    const auto& actual = *parsed->engine_status->metrics;
    CHECK(actual.calls_active == metrics.calls_active);
    CHECK(actual.calls_peak == metrics.calls_peak);
    CHECK(actual.calls_total == metrics.calls_total);
    CHECK(actual.registered_users == metrics.registered_users);
}

TEST_CASE("Metrics serializes complete owned status envelopes with fresh values") {
    const auto startup = std::chrono::steady_clock::time_point{};
    auto now = startup;
    Metrics metrics("engine-\"01", "boot-01", startup, [&] { return now; });
    const auto initial = metrics.serialize_status();
    REQUIRE(initial);
    CHECK(
        *initial ==
        R"({"type":"engine_status","engine_status":{"engine_id":"engine-\"01","boot_id":"boot-01","version":"2","uptime_seconds":0,"state":"starting","metrics":{"calls_active":0,"calls_peak":0,"calls_total":0,"registered_users":0}}})");
    metrics.set_ready(true);
    metrics.routing().publish_applied_version(0);
    metrics.calls().session_created();
    metrics.calls().session_created();
    metrics.calls().session_removed();
    metrics.registrations().publish_registered_users(3);
    constexpr std::chrono::seconds kElapsed{12};
    now += kElapsed;
    const auto updated = metrics.serialize_status();
    REQUIRE(updated);
    CHECK(
        *updated ==
        R"({"type":"engine_status","engine_status":{"engine_id":"engine-\"01","boot_id":"boot-01","version":"2","uptime_seconds":12,"state":"ready","route_snapshot_version":0,"metrics":{"calls_active":1,"calls_peak":2,"calls_total":2,"registered_users":3}}})");
    CHECK(initial->contains(R"("calls_active":0)"));
}

TEST_CASE("engine status rejects unsupported state") {
    CHECK_FALSE(parse_envelope(R"({"type":"engine_status","engine_status":{"state":"stopping"}})"));
}

TEST_CASE("parse_envelope rejects malformed JSON") {
    const auto result = parse_envelope(R"({"type": )");

    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().message().contains("failed to parse websocket message"));
}

} // namespace SbcEngine

// NOLINTEND(bugprone-unchecked-optional-access)
