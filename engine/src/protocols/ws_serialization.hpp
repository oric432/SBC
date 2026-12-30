#pragma once

#include <string>
#include <string_view>

#include "core/utils/error.hpp"
#include "control_plane_ws.hpp"

namespace SbcEngine {

Result<Protocols::WsEnvelope> parse_envelope(std::string_view raw);
Result<Protocols::WsIncomingMessage> parse_incoming_message(std::string_view raw);
Result<std::string> serialize_envelope(const Protocols::WsEnvelope& envelope);

// One overload per engine -> control plane message type: sets `type` and the
// matching payload field, so a caller can't pair them wrongly.
Protocols::WsEnvelope make_envelope(Protocols::EngineStatus event);
Protocols::WsEnvelope make_envelope(Protocols::RegistrationEvent event);
Protocols::WsEnvelope make_envelope(Protocols::CallStarted event);
Protocols::WsEnvelope make_envelope(Protocols::CallUpdated event);
Protocols::WsEnvelope make_envelope(Protocols::CallTerminated event);

} // namespace SbcEngine
