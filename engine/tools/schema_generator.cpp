#include <exception>
#include <iostream>
#include <filesystem>
#include <glaze/glaze.hpp>
#include <print>
#include "protocols/control_plane_ws.hpp"
#include "protocols/sip_routes.hpp"

using namespace ::SbcEngine::Protocols;
namespace Fs = std::filesystem;


namespace {

template <typename T>
void export_schema(const Fs::path& output_path) {
    Fs::create_directories(output_path.parent_path());

    constexpr auto kopts = glz::opts{.prettify = true, .error_on_missing_keys = true};

    auto schema_result = glz::write_json_schema<T, kopts>();

    if (schema_result) {
        std::ofstream file(output_path);
        file << schema_result.value() << "\n";
        std::cout << "[SUCCESS] Wrote formatted schema to: " << output_path.string() << "\n";
    }
    else {
        std::cerr << "[FAILED] Could not generate schema for " << output_path.string() << "\n";
    }
}
} // namespace

int main() {
    try {
        const Fs::path output_directory = "schemas/b2bua";

        export_schema<SipRouteRule>(output_directory / "sip_route_rule.json");
        export_schema<SipRouteSnapshot>(output_directory / "sip_route_snapshot.json");
        export_schema<SipRouteUpdate>(output_directory / "sip_route_update.json");

        const Fs::path api_output_directory = "schemas/api";
        export_schema<ApiError>(api_output_directory / "api_error.json");
        export_schema<ApiResponse<glz::raw_json>>(api_output_directory / "api_response.json");

        const Fs::path ws_output_directory = "schemas/ws";
        export_schema<WsEnvelope>(ws_output_directory / "ws_envelope.json");
        export_schema<SipUser>(ws_output_directory / "sip_user.json");
        export_schema<SipUserSnapshot>(ws_output_directory / "sip_user_snapshot.json");
        export_schema<RegistrationEvent>(ws_output_directory / "registration_event.json");
        export_schema<CallStarted>(ws_output_directory / "call_started.json");
        export_schema<CallUpdated>(ws_output_directory / "call_updated.json");
        export_schema<CallTerminated>(ws_output_directory / "call_terminated.json");
        export_schema<EngineStatus>(ws_output_directory / "engine_status.json");

    } catch (const std::exception& err) {
        std::println("Failed to generate schemas {}", err.what());
    }

    return 0;
}
