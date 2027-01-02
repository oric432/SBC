#pragma once

#include <array>
#include <optional>
#include <string>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/udp.hpp>
#include <catch2/catch_test_macros.hpp>

#include "metrics/call_metrics.hpp"
#include "metrics/registration_metrics.hpp"
#include "sip/call/call_manager.hpp"
#include "sip/call/i_call_event_sink.hpp"
#include "sip/registrar/users_store.hpp"
#include "sip/router/message_router.hpp"
#include "sip/stack/pjsip_init.hpp"

namespace SbcEngine {

class CallStartCounter final : public ICallEventSink {
public:
    void send_call_started(Protocols::CallStarted /*event*/) override { ++started_; }
    void send_call_updated(Protocols::CallUpdated /*event*/) override {}
    void send_call_terminated(Protocols::CallTerminated /*event*/) override {}

    unsigned started_ = 0;
};

struct SipUdpTest {
    explicit SipUdpTest(const SipSourceRateLimitSettings& limits = {})
        : peer_(io_context_, {boost::asio::ip::address_v4::loopback(), 0})
        , manager_(metrics_) {
        const PjsipConfig config{.bind_ip_ = "127.0.0.1", .sip_port_ = 0, .identity_user_ = "health-sbc"};
        REQUIRE(stack_.init(config, limits));
        context_ = {
            .endpt_ = stack_.endpt(),
            .config_ = config,
            .module_id_ = stack_.module_id(),
            .module_ = stack_.module(),
            .call_events_ = &calls_,
        };
        manager_.set_module_id(context_.module_id_);
        users_.set_snapshot(
            {.users = {{.username = "bob", .realm = "127.0.0.1", .ha1 = "d57d64789440163c3141fca252a7d1b7"}}});
        const EngineStores stores{.routes_ = nullptr, .users_ = &users_, .bindings_ = nullptr};
        router_.emplace(&context_, &manager_, stores, &registrar_, io_context_.get_executor(), registration_metrics_);
        stack_.set_router(&*router_);

        peer_.non_blocking(true);
        const auto peer_port = peer_.local_endpoint().port();
        pj_sockaddr_in remote{};
        REQUIRE(pj_sockaddr_in_init(&remote, nullptr, peer_port) == PJ_SUCCESS);
        pjsip_transport* transport = nullptr;
        REQUIRE(
            pjsip_endpt_acquire_transport(
                stack_.endpt(),
                PJSIP_TRANSPORT_UDP,
                &remote,
                sizeof(remote),
                nullptr,
                &transport) == PJ_SUCCESS);
        sip_port_ = static_cast<unsigned short>(transport->local_name.port);
        REQUIRE(pjsip_transport_dec_ref(transport) == PJ_SUCCESS);
        context_.config_.sip_port_ = sip_port_;
    }

    SipUdpTest(const SipUdpTest&) = delete;
    SipUdpTest& operator=(const SipUdpTest&) = delete;
    SipUdpTest(SipUdpTest&&) = delete;
    SipUdpTest& operator=(SipUdpTest&&) = delete;

    ~SipUdpTest() {
        stack_.set_router(nullptr);
        manager_.purge_scheduled();
    }

    static std::string receive_response(boost::asio::ip::udp::socket& receiver) {
        std::array<char, PJSIP_MAX_PKT_LEN> packet{};
        boost::asio::ip::udp::endpoint sender;
        boost::system::error_code error;
        const auto size = receiver.receive_from(boost::asio::buffer(packet), sender, 0, error);
        if (error == boost::asio::error::would_block || error == boost::asio::error::try_again) {
            return std::string{};
        }
        REQUIRE(!error);
        return {packet.data(), size};
    }

    void send_request(boost::asio::ip::udp::socket& sender, const std::string& request) {
        REQUIRE(
            sender.send_to(boost::asio::buffer(request), {boost::asio::ip::address_v4::loopback(), sip_port_}) ==
            request.size());
        const pj_time_val timeout{.sec = 0, .msec = 50};
        unsigned events = 0;
        REQUIRE(pjsip_endpt_handle_events2(stack_.endpt(), &timeout, &events) == PJ_SUCCESS);
        REQUIRE(events > 0);
    }

    boost::asio::io_context io_context_;
    boost::asio::ip::udp::socket peer_;
    CallStartCounter calls_;

protected:
    void register_observer() {
        transaction_observer_.name = pj_str(observer_name_.data());
        transaction_observer_.id = -1;
        // Equal priority puts this later-registered observer immediately after the ingress guard.
        transaction_observer_.priority = PJSIP_MOD_PRIORITY_TSX_LAYER - 1;
        REQUIRE(pjsip_endpt_register_module(stack_.endpt(), &transaction_observer_) == PJ_SUCCESS);
    }

    std::string observer_name_ = "mod-test-transaction-observer";
    pjsip_module transaction_observer_{};
    PjsipStack stack_;

private:
    PjContext context_{};
    CallMetrics metrics_;
    RegistrationMetrics registration_metrics_;
    CallManager manager_;
    RegistrarConfig registrar_{};
    UsersStore users_;
    std::optional<MessageRouter> router_;
    unsigned short sip_port_ = 0;
};

} // namespace SbcEngine
