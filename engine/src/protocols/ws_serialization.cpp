#include "ws_serialization.hpp"

#include <utility>
#include <glaze/glaze.hpp>

namespace SbcEngine {

Result<Protocols::WsEnvelope> parse_envelope(std::string_view raw) {
    Protocols::WsEnvelope envelope;
    const auto errc = glz::read_json(envelope, raw);
    if (errc) {
        return std::unexpected(Error("failed to parse websocket message: {}", glz::format_error(errc, raw)));
    }
    return envelope;
}

Result<Protocols::WsIncomingMessage> parse_incoming_message(std::string_view raw) {
    Protocols::WsIncomingMessage message;
    const auto errc = glz::read_json(message, raw);
    if (errc) {
        return std::unexpected(Error("failed to parse websocket message: {}", glz::format_error(errc, raw)));
    }
    return message;
}

Result<std::string> serialize_envelope(const Protocols::WsEnvelope& envelope) {
    const auto json = glz::write_json(envelope);
    if (!json) {
        return std::unexpected(
            Error("failed to serialize {} message: {}", envelope.type, glz::format_error(json.error())));
    }
    return json.value();
}

namespace {
template <typename Event>
Protocols::WsEnvelope
build_envelope(std::string_view type, std::optional<Event> Protocols::WsEnvelope::* field, Event event) {
    Protocols::WsEnvelope envelope;
    envelope.type = std::string(type);
    envelope.*field = std::move(event);
    return envelope;
}
} // namespace

Protocols::WsEnvelope make_envelope(Protocols::EngineStatus event) {
    return build_envelope(
        Protocols::WsMessageType::kEngineStatus,
        &Protocols::WsEnvelope::engine_status,
        std::move(event));
}

Protocols::WsEnvelope make_envelope(Protocols::RegistrationEvent event) {
    return build_envelope(
        Protocols::WsMessageType::kRegistration,
        &Protocols::WsEnvelope::registration,
        std::move(event));
}

Protocols::WsEnvelope make_envelope(Protocols::CallStarted event) {
    return build_envelope(
        Protocols::WsMessageType::kCallStarted,
        &Protocols::WsEnvelope::call_started,
        std::move(event));
}

Protocols::WsEnvelope make_envelope(Protocols::CallUpdated event) {
    return build_envelope(
        Protocols::WsMessageType::kCallUpdated,
        &Protocols::WsEnvelope::call_updated,
        std::move(event));
}

Protocols::WsEnvelope make_envelope(Protocols::CallTerminated event) {
    return build_envelope(
        Protocols::WsMessageType::kCallTerminated,
        &Protocols::WsEnvelope::call_terminated,
        std::move(event));
}

} // namespace SbcEngine
