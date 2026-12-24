#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "protocols/sip_registrar.hpp"

#include <boost/asio/any_io_executor.hpp>
#include <pjsip.h>

#include "sip/call/call_session.hpp"
#include "sip/call/pj_context.hpp"
#include "sip/engine_stores.hpp"

namespace SbcEngine {
class CallManager;

// SIP request admission and responses that do not belong to a live call.
// Creates signaling legs, but leaves lifecycle activation to MessageRouter.
class SipRequestActions {
public:
    SipRequestActions(
        PjContext* ctx,
        CallManager* manager,
        const EngineStores& stores,
        boost::asio::any_io_executor executor)
        : ctx_(ctx)
        , call_manager_(manager)
        , stores_(stores)
        , executor_(std::move(executor)) {}

    CallSession* create_call(pjsip_rx_data* rx_data);
    [[nodiscard]] std::expected<std::optional<ReplacementTarget>, std::string> resolve_replacement(
        pjsip_rx_data* rx_data);
    void handle_unmatched_dialog_request(pjsip_rx_data* rx_data);
    void handle_unmatched_ack(pjsip_rx_data* rx_data);
    void reject_bad_request(pjsip_rx_data* rx_data);
    void reject_unsupported_method(pjsip_rx_data* rx_data);
    void reject_out_of_dialog_refer(pjsip_rx_data* rx_data);

private:
    friend struct SipRequestActionsTestAccess;

    [[nodiscard]] static std::optional<int> replacement_rejection_code(
        const pjsip_inv_session* invite,
        bool early_only);
    [[nodiscard]] static ReplacementTarget make_replacement_target(
        const pj_str_t& call_id,
        const pj_str_t& local_tag,
        const pj_str_t& remote_tag,
        const pj_str_t& target_uri,
        bool early_only);
    struct RouteSelection {
        std::optional<Protocols::SipRouteRule> rule_;
        std::optional<std::string> source_aor_;
    };

    [[nodiscard]] RouteSelection select_route(pjsip_rx_data* rx_data) const;
    [[nodiscard]] std::optional<Protocols::SipUser> find_caller(const std::optional<std::string>& source_aor) const;
    void reject_at_capacity(pjsip_rx_data* rx_data, const std::string& call_id, std::string_view scope);
    void respond_stateless(pjsip_rx_data* rx_data, int code);
    void respond_stateful(pjsip_rx_data* rx_data, int code);

    PjContext* ctx_;
    CallManager* call_manager_;
    EngineStores stores_;
    boost::asio::any_io_executor executor_;
};
} // namespace SbcEngine
