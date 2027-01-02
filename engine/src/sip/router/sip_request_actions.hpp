#pragma once

#include <optional>
#include <functional>
#include <string>
#include <string_view>

#include <boost/asio/any_io_executor.hpp>
#include <pjsip.h>

#include "sip/call/call_session.hpp"
#include "sip/call/pj_context.hpp"
#include "sip/engine_stores.hpp"
#include "sip/router/extract_utils.hpp"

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
        boost::asio::any_io_executor executor,
        std::function<std::optional<TargetHealthState>(const SipTarget&)> health_lookup = {})
        : ctx_(ctx)
        , call_manager_(manager)
        , stores_(stores)
        , executor_(std::move(executor))
        , health_lookup_(std::move(health_lookup)) {}

    void set_health_lookup(std::function<std::optional<TargetHealthState>(const SipTarget&)> lookup) {
        health_lookup_ = std::move(lookup);
    }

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
    struct RegisteredSource {
        std::string aor_;
        AorParts parts_;
    };

    struct RouteSelection {
        std::optional<Protocols::SipRouteRule> rule_;
        std::optional<RegisteredSource> source_;
    };

    [[nodiscard]] RouteSelection select_route(pjsip_rx_data* rx_data) const;
    void reject_at_capacity(pjsip_rx_data* rx_data, const std::string& call_id, std::string_view scope);
    void respond_stateless(pjsip_rx_data* rx_data, int code);
    void respond_stateful(pjsip_rx_data* rx_data, int code);

    PjContext* ctx_;
    CallManager* call_manager_;
    EngineStores stores_;
    boost::asio::any_io_executor executor_;
    std::function<std::optional<TargetHealthState>(const SipTarget&)> health_lookup_;
};
} // namespace SbcEngine
