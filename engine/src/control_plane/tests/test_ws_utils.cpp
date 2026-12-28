// NOLINTBEGIN(bugprone-unchecked-optional-access)

#include <format>
#include <limits>
#include <utility>
#include <catch2/catch_test_macros.hpp>

#include "control_plane/ws_utils.hpp"
#include "core/utils/error.hpp"
#include "sip/registrar/users_store.hpp"
#include "sip/route_table/routes_store.hpp"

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

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- Catch2 assertions expand to control flow.
TEST_CASE("Snapshot max_calls is optional and invalid pushes preserve active policy") {
    constexpr std::string_view kSnapshot = R"({{
        "type": "snapshot",
        "routes_snapshot": {{
            "schema_version": 2, "table_id": "main", "version": 1,
            "routes": [{{
                "id": "route", "match": {{"dest_pattern": "123", "source_cidr": []}},
                "action": "route", "targets": [{{"kind": "sip", "address": "192.0.2.1", "port": 5060}}],
                "priority": 1, "rewrite": {{}} {}
            }}]
        }},
        "users_snapshot": {{"users": [{{"username": "alice", "realm": "sbc.local", "ha1": "", "enabled": true {}}}]}}
    }})";

    RoutesStore routes;
    UsersStore users;
    const auto apply = [&](std::string_view route_field, std::string_view user_field) {
        auto message = parse_incoming_message(std::format(kSnapshot, route_field, user_field));
        if (!message) {
            return false;
        }
        auto& snapshot = std::get<Protocols::WsEnvelope>(*message);
        REQUIRE(routes.set_snapshot(std::move(*snapshot.routes_snapshot)));
        users.set_snapshot(std::move(*snapshot.users_snapshot));
        return true;
    };
    const RouteQuery query{.destination_ = "123", .source_address_ = "192.0.2.2", .source_user_ = std::nullopt};
    REQUIRE(apply("", ""));
    CHECK(routes.decide(query).rule_.value().max_calls == 0);
    CHECK(users.find("alice", "sbc.local").value().max_calls == 0);

    constexpr std::string_view kUnlimited = R"(, "max_calls": 0)";
    REQUIRE(apply(kUnlimited, kUnlimited));
    CHECK(routes.decide(query).rule_.value().max_calls == 0);
    CHECK(users.find("alice", "sbc.local").value().max_calls == 0);

    constexpr auto kLargestLimit = std::numeric_limits<std::size_t>::max();
    const auto largest_field = std::format(R"(, "max_calls": {})", kLargestLimit);
    REQUIRE(apply(largest_field, largest_field));
    CHECK(routes.decide(query).rule_.value().max_calls == kLargestLimit);
    CHECK(users.find("alice", "sbc.local").value().max_calls == kLargestLimit);

    constexpr std::string_view kLimit = R"(, "max_calls": 1)";
    REQUIRE(apply(kLimit, kLimit));

    const auto* const invalid = GENERATE("-1", "18446744073709551616", "null", "true", "1.5", R"("1")");
    CAPTURE(invalid);
    const auto invalid_field = std::format(R"(, "max_calls": {})", invalid);
    CHECK_FALSE(apply(invalid_field, ""));
    CHECK_FALSE(apply("", invalid_field));
    CHECK(routes.decide(query).rule_.value().max_calls == 1);
    CHECK(users.find("alice", "sbc.local").value().max_calls == 1);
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
            .duration_seconds = kDurationSeconds});

    const auto json = serialize_envelope(envelope);
    REQUIRE(json.has_value());
    CHECK_FALSE(json->contains("failure_reason"));
    CHECK_FALSE(json->contains("call_started"));

    const auto parsed = parse_envelope(*json);
    REQUIRE(parsed.has_value());
    CHECK(parsed->type == "call_terminated");
    REQUIRE(parsed->call_terminated.has_value());
    CHECK(parsed->call_terminated->sip_call_id == "abc@host");
    CHECK(parsed->call_terminated->status == "Success");
    CHECK(parsed->call_terminated->duration_seconds == kDurationSeconds);
}

TEST_CASE("parse_envelope rejects malformed JSON") {
    const auto result = parse_envelope(R"({"type": )");

    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().message().contains("failed to parse websocket message"));
}

} // namespace SbcEngine

// NOLINTEND(bugprone-unchecked-optional-access)
