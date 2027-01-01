// clang-format off
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <glaze/glaze.hpp>
#include "core/engine_version.hpp"
#include "call_event.hpp"
#include "sip_registrar.hpp"
#include "sip_routes.hpp"

// NOLINTBEGIN(readability-identifier-naming)

namespace SbcEngine::Protocols {

// Message discriminators for WsEnvelope::type.
namespace WsMessageType {
// Control plane -> engine: routes_snapshot and/or users_snapshot, sent as
// the first message on every connect or reconnect, and again whenever
// either table changes.
constexpr std::string_view kSnapshot = "snapshot";
// Control plane -> engine: reports whether the current outbound event was applied.
constexpr std::string_view kAck = "ack";
// Engine -> control plane: one registration mirror update.
constexpr std::string_view kRegistration = "registration";
constexpr std::string_view kEngineStatus = "engine_status";
// Engine -> control plane: call lifecycle events. Unlike a registration
// mirror update these are buffered across a disconnect and replayed on
// reconnect, since a lost "terminated" is never retried by anything.
constexpr std::string_view kCallStarted = "call_started";
constexpr std::string_view kCallUpdated = "call_updated";
constexpr std::string_view kCallTerminated = "call_terminated";
} // namespace WsMessageType

enum class EngineState : std::uint8_t { Starting, Ready };

struct EngineBusinessMetrics {
    std::uint64_t calls_active{};
    std::uint64_t calls_peak{};
    std::uint64_t calls_total{};
    std::uint64_t registered_users{};

    struct glaze_json_schema {
        glz::schema calls_active{.description = "Number of active logical call sessions"};
        glz::schema calls_peak{.description = "Highest number of active logical call sessions in this process"};
        glz::schema calls_total{.description = "Total logical call sessions created by this process"};
        glz::schema registered_users{.description = "Number of AORs with at least one unexpired contact"};
    };
};

struct EngineStatus {
    std::string engine_id;
    std::string boot_id;
    std::string version{kEngineVersion};
    std::uint64_t uptime_seconds{};
    EngineState state{EngineState::Starting};
    std::optional<std::int64_t> route_snapshot_version = std::nullopt;
    std::optional<EngineBusinessMetrics> metrics = std::nullopt;

    struct glaze_json_schema {
        glz::schema engine_id{.description = "Stable identifier for the engine deployment"};
        glz::schema boot_id{.description = "Identifier for this engine process start"};
        glz::schema version{.description = "Engine status contract version"};
        glz::schema uptime_seconds{.description = "Whole seconds elapsed since this process started"};
        glz::schema state{.description = "Engine readiness state: starting or ready"};
        glz::schema route_snapshot_version{.description = "Version of the last successfully applied route snapshot"};
        glz::schema metrics{.description = "Optional business metrics snapshot"};
    };
};

struct WsAck {
    std::string type;
    bool success;
};

// Tagged envelope for every message on the control-plane websocket channel.
// Exactly one payload field is populated per `type`. Adding a message type
// means one more `type` value and one more optional field here. Incoming
// messages are parsed through WsIncomingMessage below, so an unknown type
// fails to parse until it is added to that tagged variant. The engine sends
// one call or registration event at a time awaiting ACK; status has no ACK or replay.
struct WsEnvelope {
    std::string type;
    std::optional<SipRouteSnapshot> routes_snapshot;
    std::optional<SipUserSnapshot> users_snapshot;
    std::optional<RegistrationEvent> registration;
    std::optional<CallStarted> call_started;
    std::optional<CallUpdated> call_updated;
    std::optional<CallTerminated> call_terminated;
    std::optional<EngineStatus> engine_status;
    // Monotonically increasing per backend process, stamped on every snapshot
    // so ControlPlaneClient can drop one
    // that arrives out of order (see its on_read()). int64_t rather than
    // int32: a 32-bit counter is reachable by a long-running backend process
    // (JS numbers don't overflow at 2^31, but glaze rejects an out-of-range
    // int32 outright, failing the whole envelope's parse rather than just
    // this field). Optional because the engine -> control-plane registration
    // direction and acks don't sequence -- glaze's default skip_null_members omits
    // it on write rather than writing "seq: null". Absent on read means
    // unsequenced, i.e. accepted unconditionally.
    std::optional<std::int64_t> seq;

    struct glaze_json_schema {
        glz::schema type{.description = R"(Message discriminator: "snapshot", "ack", "registration", "call_started", "call_updated", "call_terminated" or "engine_status")"};
        glz::schema routes_snapshot{.description = "Full route table, part of a \"snapshot\" message"};
        glz::schema users_snapshot{.description = "Full SIP user table, part of a \"snapshot\" message"};
        glz::schema registration{.description = "One registration mirror update, sent as a \"registration\" message"};
        glz::schema call_started{.description = "A call was accepted for setup, sent as a \"call_started\" message"};
        glz::schema call_updated{.description = "A call's route/codec became known or changed, sent as a \"call_updated\" message"};
        glz::schema call_terminated{.description = "A call ended, sent as a \"call_terminated\" message"};
        glz::schema engine_status{.description = "Process status; no application ACK and never replayed"};
        glz::schema seq{
            .description = "Monotonically increasing sequence number, set on snapshot messages only"};
    };
};

using WsIncomingMessage = std::variant<WsEnvelope, WsAck>;

} // namespace SbcEngine::Protocols

template <>
struct glz::meta<SbcEngine::Protocols::EngineState> {
    using enum SbcEngine::Protocols::EngineState;
    static constexpr auto value = glz::enumerate("starting", Starting, "ready", Ready);
};

template <>
struct glz::meta<SbcEngine::Protocols::WsIncomingMessage> {
    static constexpr std::string_view tag = "type";
    static constexpr auto ids = std::array{"snapshot", "ack"};
};

// NOLINTEND(readability-identifier-naming)
