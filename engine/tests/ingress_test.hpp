#pragma once

#include <array>
#include <chrono>
#include <format>
#include <optional>
#include <string>
#include <string_view>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/udp.hpp>
#include <catch2/catch_test_macros.hpp>

#include "recording_call_event_sink.hpp"
#include "metrics/call_metrics.hpp"
#include "metrics/registration_metrics.hpp"
#include "sip/call/call_manager.hpp"
#include "sip/registrar/users_store.hpp"
#include "sip/route_table/routes_store.hpp"
#include "sip/router/message_router.hpp"

namespace SbcEngine {

struct IngressTest {
    static constexpr int kRetryAfter = 7;
    static constexpr int kHardBurst = 3;
    static constexpr std::string_view kOffer =
        "v=0\r\no=alice 1 1 IN IP4 127.0.0.1\r\ns=-\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n"
        "m=audio 4000 RTP/AVP 0\r\n";

    IngressTest()
        : peer_(io_context_, {boost::asio::ip::address_v4::loopback(), 0})
        , manager_(metrics_) {
        const PjsipConfig config{.bind_ip_ = "127.0.0.1", .sip_port_ = 0};
        REQUIRE(stack_.init(
            config,
            {.retry_after_s = kRetryAfter,
             .exempt_cidrs = {"127.0.0.3/32"},
             .invite = {.burst_capacity = 1, .requests_per_second = 0.0, .hard_burst_capacity = kHardBurst},
             .registration = {.burst_capacity = 6, .requests_per_second = 0.0, .hard_burst_capacity = 9}}));

        transaction_dispatches_ = 0;
        transaction_observer_.name = pj_str(observer_name_.data());
        transaction_observer_.id = -1;
        // Equal priority puts this later-registered observer immediately after the ingress guard.
        transaction_observer_.priority = PJSIP_MOD_PRIORITY_TSX_LAYER - 1;
        transaction_observer_.on_rx_request = [](pjsip_rx_data*) -> pj_bool_t {
            ++transaction_dispatches_;
            return PJ_FALSE;
        };
        REQUIRE(pjsip_endpt_register_module(stack_.endpt(), &transaction_observer_) == PJ_SUCCESS);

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
        const EngineStores stores{.routes_ = &routes_, .users_ = &users_, .bindings_ = nullptr};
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

    IngressTest(const IngressTest&) = delete;
    IngressTest& operator=(const IngressTest&) = delete;
    IngressTest(IngressTest&&) = delete;
    IngressTest& operator=(IngressTest&&) = delete;

    ~IngressTest() {
        stack_.set_router(nullptr);
        manager_.purge_scheduled();
    }

    void send_invite(
        std::string_view call_id,
        std::string_view uri = "sip:bob@127.0.0.1",
        std::string_view max_forwards = "Max-Forwards: 70\r\n",
        std::string_view method = "INVITE") {
        send_invite_from(peer_, call_id, uri, max_forwards, method);
    }

    void send_invite_from(
        boost::asio::ip::udp::socket& sender,
        std::string_view call_id,
        std::string_view uri = "sip:bob@127.0.0.1",
        std::string_view max_forwards = "Max-Forwards: 70\r\n",
        std::string_view method = "INVITE",
        bool include_offer = true) {
        const auto source = sender.local_endpoint();
        const auto offer = include_offer ? kOffer : std::string_view{};
        const auto request = std::format(
            "{} {} SIP/2.0\r\n"
            "Via: SIP/2.0/UDP {}:{};branch=z9hG4bK-{};rport\r\n"
            "From: <sip:alice@127.0.0.1>;tag=caller\r\n"
            "To: <sip:bob@127.0.0.1>\r\n"
            "Call-ID: {}\r\n"
            "CSeq: 1 {}\r\n"
            "Contact: <sip:alice@{}:{}>\r\n"
            "{}"
            "Content-Type: application/sdp\r\nContent-Length: {}\r\n\r\n{}",
            method,
            uri,
            source.address().to_string(),
            source.port(),
            call_id,
            call_id,
            method,
            source.address().to_string(),
            source.port(),
            max_forwards,
            offer.size(),
            offer);
        send_request(sender, request);
    }

    void send_register(
        boost::asio::ip::udp::socket& sender,
        std::string_view call_id,
        std::string_view to_user,
        std::string_view authorization,
        std::string_view max_forwards = "Max-Forwards: 70\r\n") {
        const auto source = sender.local_endpoint();
        const auto request = std::format(
            "REGISTER sip:127.0.0.1 SIP/2.0\r\n"
            "Via: SIP/2.0/UDP {}:{};branch=z9hG4bK-{};rport\r\n"
            "From: <sip:bob@127.0.0.1>;tag=registrant\r\n"
            "To: <sip:{}@127.0.0.1>\r\n"
            "Call-ID: {}\r\n"
            "CSeq: 1 REGISTER\r\n"
            "{}"
            "{}Content-Length: 0\r\n\r\n",
            source.address().to_string(),
            source.port(),
            call_id,
            to_user,
            call_id,
            max_forwards,
            authorization);
        send_request(sender, request);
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

    // NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) — PJSIP callback has no user-data slot
    inline static unsigned transaction_dispatches_ = 0;

    boost::asio::io_context io_context_;
    boost::asio::ip::udp::socket peer_;
    RecordingCallEventSink calls_;

    void poll_ingress_logs(std::chrono::steady_clock::time_point now) {
        stack_.ingress_handler().log_ingress_counts(now);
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

protected:
    std::string observer_name_ = "mod-test-transaction-observer";
    pjsip_module transaction_observer_{};
    PjsipStack stack_;
    PjContext context_{};
    PjmediaEndpoint media_;
    CallMetrics metrics_;
    RegistrationMetrics registration_metrics_;
    CallManager manager_;
    RegistrarConfig registrar_{};
    UsersStore users_;
    RoutesStore routes_;
    std::optional<MessageRouter> router_;
    unsigned short sip_port_ = 0;
};

} // namespace SbcEngine
