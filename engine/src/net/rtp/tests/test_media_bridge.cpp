#define CATCH_CONFIG_MAIN
#include <catch2/catch_test_macros.hpp>

#include "core/utils/log.hpp"
#include "net/rtp/codec_session.hpp"
#include "net/rtp/media_bridge.hpp"
#include "net/rtp/rtp_inactivity_timer.hpp"
#include "net/rtp/tests/codec_test_utils.hpp"
#include <algorithm>
#include <array>
#include <boost/asio.hpp>
#include <cstdint>
#include <span>
#include <spdlog/sinks/ringbuffer_sink.h>
#include <vector>

using namespace SbcEngine;
using namespace boost::asio;
using namespace boost::asio::ip;
using namespace std::chrono_literals;
using SbcEngine::TestPcm::write_sample;

namespace {
constexpr auto kRelayRunWindow = 250ms;
constexpr std::size_t kReceiveBufferSize = 2048;
constexpr unsigned short kUnreachableTestPort = 12345;
constexpr auto kShortInactivityTimeout = 20ms;
constexpr auto kExpiryRunWindow = 60ms;
constexpr auto kActivityDelay = 25ms;
// Version 2, no padding/extension/CSRC (RFC 3550 5.1) -- the rest of the
// dummy packet's content doesn't matter for these relay tests.
constexpr std::uint8_t kRtpVersion2FirstByte = 0x80;

// Builds a raw RTP packet's wire bytes by hand — matches how every other
// test in this file exercises MediaBridge as a black box over real sockets,
// rather than pulling RtpCpp.hpp (which MediaBridge.hpp deliberately keeps
// hidden behind its PIMPL) into this test file.
std::vector<std::uint8_t> build_rtp_packet(
    std::uint8_t payload_type,
    std::uint16_t seq,
    std::uint32_t timestamp,
    std::uint32_t ssrc,
    bool marker,
    std::span<const std::uint8_t> payload) {
    std::vector<std::uint8_t> pkt(12 + payload.size());
    pkt[0] = 0x80; // version 2, no padding/extension/csrc
    pkt[1] = static_cast<std::uint8_t>((marker ? 0x80 : 0x00) | (payload_type & 0x7F));
    pkt[2] = static_cast<std::uint8_t>(seq >> 8);
    pkt[3] = static_cast<std::uint8_t>(seq & 0xFF);
    pkt[4] = static_cast<std::uint8_t>(timestamp >> 24);
    pkt[5] = static_cast<std::uint8_t>(timestamp >> 16);
    pkt[6] = static_cast<std::uint8_t>(timestamp >> 8);
    pkt[7] = static_cast<std::uint8_t>(timestamp & 0xFF);
    pkt[8] = static_cast<std::uint8_t>(ssrc >> 24);
    pkt[9] = static_cast<std::uint8_t>(ssrc >> 16);
    pkt[10] = static_cast<std::uint8_t>(ssrc >> 8);
    pkt[11] = static_cast<std::uint8_t>(ssrc & 0xFF);
    std::ranges::copy(payload, pkt.begin() + 12);
    return pkt;
}

std::uint8_t packet_payload_type(std::span<const std::uint8_t> pkt) {
    return pkt[1] & 0x7F;
}

bool packet_marker(std::span<const std::uint8_t> pkt) {
    return (pkt[1] & 0x80) != 0;
}

std::uint32_t packet_ssrc(std::span<const std::uint8_t> pkt) {
    return (static_cast<std::uint32_t>(pkt[8]) << 24) | (static_cast<std::uint32_t>(pkt[9]) << 16) |
           (static_cast<std::uint32_t>(pkt[10]) << 8) | static_cast<std::uint32_t>(pkt[11]);
}
} // namespace

// NOLINTNEXTLINE(readability-function-cognitive-complexity) Catch2 assertions expand to control flow.
TEST_CASE("MediaBridge relays both packets from each announced source in passthrough", "[MediaBridge]") {
    io_context ioc;
    const auto bridge = std::make_shared<MediaBridge>(ioc.get_executor());
    const auto leg_a_port = bridge->bind_leg_a();
    const auto leg_b_port = bridge->bind_leg_b();
    REQUIRE(leg_a_port.has_value());
    REQUIRE(leg_b_port.has_value());

    const auto caller_ip = make_address("127.0.0.1");
    const auto callee_ip = make_address("127.0.0.2");
    udp::socket caller(ioc, udp::endpoint(caller_ip, 0));
    udp::socket callee(ioc, udp::endpoint(callee_ip, 0));
    caller.non_blocking(true);
    callee.non_blocking(true);

    bridge->set_remote_leg_a(caller_ip.to_string(), caller.local_endpoint().port());
    bridge->set_remote_leg_b(callee_ip.to_string(), callee.local_endpoint().port());
    const auto* pcmu = Protocols::find_supported_codec_by_name("PCMU");
    REQUIRE(pcmu != nullptr);
    const LegCodec codec{.audio_ = *pcmu, .dtmf_pt_ = std::nullopt};
    REQUIRE(bridge->configure_legs(shared_test_pjmedia_endpoint(), codec, codec).has_value());
    bridge->start_bridge_loop();

    const udp::endpoint leg_a(caller_ip, *leg_a_port);
    const udp::endpoint leg_b(caller_ip, *leg_b_port);
    for (std::uint16_t sequence = 1; sequence <= 2; ++sequence) {
        const auto from_caller =
            build_rtp_packet(0, sequence, sequence * 160U, 1, false, std::array<std::uint8_t, 2>{'a', 'b'});
        const auto from_callee =
            build_rtp_packet(0, sequence, sequence * 160U, 2, false, std::array<std::uint8_t, 2>{'c', 'd'});
        caller.send_to(buffer(from_caller), leg_a);
        callee.send_to(buffer(from_callee), leg_b);
        ioc.run_for(kRelayRunWindow);
        ioc.restart();

        const auto check_relay = [](udp::socket& receiver, const auto& expected, const udp::endpoint& relay) {
            std::array<std::uint8_t, kReceiveBufferSize> received{};
            udp::endpoint source;
            boost::system::error_code error;
            const auto size = receiver.receive_from(buffer(received), source, 0, error);
            REQUIRE_FALSE(error);
            CHECK(source == relay);
            CHECK(std::ranges::equal(expected, std::span(received).first(size)));
        };
        check_relay(callee, from_caller, leg_b);
        check_relay(caller, from_callee, leg_a);
    }

    for (const auto leg : {RelayLeg::kLegA, RelayLeg::kLegB}) {
        const auto counters = bridge->source_validation_counters(leg);
        CHECK(counters.ip_mismatches_ == 0);
        CHECK(counters.port_mismatches_ == 0);
    }

    bridge->close();
    ioc.run();
}

TEST_CASE("MediaBridge relays only the sending leg's announced IP", "[MediaBridge]") {
    io_context ioc;
    auto bridge = std::make_shared<MediaBridge>(ioc.get_executor());
    const auto leg_a_port = bridge->bind_leg_a();
    REQUIRE(leg_a_port.has_value());
    REQUIRE(bridge->bind_leg_b().has_value());

    const auto loopback = make_address("127.0.0.1");
    const auto other_loopback = make_address("127.0.0.2");
    udp::socket caller(ioc, udp::endpoint(loopback, 0));
    udp::socket new_caller(ioc, udp::endpoint(other_loopback, 0));
    udp::socket callee(ioc, udp::endpoint(loopback, 0));
    callee.non_blocking(true);

    bridge->set_remote_leg_b("127.0.0.1", callee.local_endpoint().port());
    bridge->start_bridge_loop();

    const udp::endpoint bridge_ep(loopback, *leg_a_port);
    const auto packet = build_rtp_packet(0, 1, 0, 1, false, std::array<std::uint8_t, 1>{'a'});
    std::uint64_t expected_ip_mismatches = 0;
    const auto check_relay = [&](udp::socket& sender, bool should_relay) {
        const auto activity_before = bridge->last_packet_time();
        sender.send_to(buffer(packet), bridge_ep);
        ioc.run_for(kRelayRunWindow);
        ioc.restart();

        std::array<std::uint8_t, kReceiveBufferSize> received{};
        udp::endpoint source;
        boost::system::error_code error;
        const auto size = callee.receive_from(buffer(received), source, 0, error);
        if (should_relay) {
            REQUIRE_FALSE(error);
            CHECK(std::ranges::equal(packet, std::span(received).first(size)));
        }
        else {
            CHECK(error == boost::asio::error::would_block);
            CHECK(bridge->last_packet_time() == activity_before);
            ++expected_ip_mismatches;
        }
        const auto leg_a_counts = bridge->source_validation_counters(RelayLeg::kLegA);
        const auto leg_b_counts = bridge->source_validation_counters(RelayLeg::kLegB);
        CHECK(leg_a_counts.ip_mismatches_ == expected_ip_mismatches);
        CHECK(leg_a_counts.port_mismatches_ == 0);
        CHECK(leg_b_counts.ip_mismatches_ == 0);
        CHECK(leg_b_counts.port_mismatches_ == 0);
    };

    check_relay(caller, false);
    bridge->set_remote_leg_a("0.0.0.0", caller.local_endpoint().port());
    check_relay(caller, false);
    bridge->set_remote_leg_a("127.0.0.1", caller.local_endpoint().port());
    check_relay(new_caller, false);
    check_relay(caller, true);
    check_relay(new_caller, false);

    bridge->retarget_remote_leg_a("127.0.0.2", new_caller.local_endpoint().port());
    check_relay(caller, false);
    check_relay(new_caller, true);
}

TEST_CASE("MediaBridge latches each leg's first accepted source port", "[MediaBridge]") {
    io_context ioc;
    auto bridge = std::make_shared<MediaBridge>(ioc.get_executor());
    const auto leg_a_port = bridge->bind_leg_a();
    const auto leg_b_port = bridge->bind_leg_b();
    REQUIRE(leg_a_port.has_value());
    REQUIRE(leg_b_port.has_value());

    const auto loopback = make_address("127.0.0.1");
    const udp::endpoint leg_a(loopback, *leg_a_port);
    const udp::endpoint leg_b(loopback, *leg_b_port);
    udp::socket caller(ioc, udp::endpoint(loopback, 0));
    udp::socket callee(ioc, udp::endpoint(loopback, 0));
    udp::socket alternate(ioc, udp::endpoint(loopback, 0));
    const auto caller_port = caller.local_endpoint().port();
    caller.non_blocking(true);
    callee.non_blocking(true);
    alternate.non_blocking(true);

    bridge->set_negotiated_leg_media(RelayLeg::kLegA, "127.0.0.1", caller_port, LegFlow{});
    bridge->set_remote_leg_b("127.0.0.1", callee.local_endpoint().port());
    int receive_errors = 0;
    bridge->set_error_handler([&receive_errors](RelayLeg leg, RelayOp operation, std::error_code error) {
        CHECK(leg == RelayLeg::kLegA);
        CHECK(operation == RelayOp::kReceive);
        CHECK(error);
        ++receive_errors;
    });
    bridge->start_bridge_loop();

    const auto packet = build_rtp_packet(0, 1, 0, 1, false, std::array<std::uint8_t, 1>{'a'});
    const auto check_relay = [&](udp::socket& sender,
                                 const udp::endpoint& ingress,
                                 udp::socket& destination,
                                 bool should_relay,
                                 bool port_mismatch,
                                 bool ip_mismatch = false) {
        const auto activity_before = bridge->last_packet_time();
        const auto leg_a_before = bridge->source_validation_counters(RelayLeg::kLegA);
        const auto leg_b_before = bridge->source_validation_counters(RelayLeg::kLegB);
        sender.send_to(buffer(packet), ingress);
        ioc.restart();
        ioc.run_for(kRelayRunWindow);

        std::array<std::uint8_t, kReceiveBufferSize> received{};
        udp::endpoint source;
        boost::system::error_code error;
        const auto size = destination.receive_from(buffer(received), source, 0, error);
        const auto expected_error = should_relay ? boost::system::error_code{}
                                                 : boost::asio::error::make_error_code(boost::asio::error::would_block);
        CHECK(error == expected_error);
        const bool expected_packet_or_no_activity = should_relay
                                                        ? std::ranges::equal(packet, std::span(received).first(size))
                                                        : bridge->last_packet_time() == activity_before;
        CHECK(expected_packet_or_no_activity);

        const auto leg_a_counts = bridge->source_validation_counters(RelayLeg::kLegA);
        const auto leg_b_counts = bridge->source_validation_counters(RelayLeg::kLegB);
        CHECK(leg_a_counts.ip_mismatches_ == leg_a_before.ip_mismatches_ + (ip_mismatch && ingress == leg_a));
        CHECK(leg_b_counts.ip_mismatches_ == leg_b_before.ip_mismatches_ + (ip_mismatch && ingress == leg_b));
        CHECK(leg_a_counts.port_mismatches_ == leg_a_before.port_mismatches_ + (port_mismatch && ingress == leg_a));
        CHECK(leg_b_counts.port_mismatches_ == leg_b_before.port_mismatches_ + (port_mismatch && ingress == leg_b));
    };

    alternate.send_to(buffer(std::array<std::uint8_t, 1>{0}), leg_a);
    ioc.run_for(kRelayRunWindow);
    CHECK(receive_errors == 1);
    CHECK(bridge->source_validation_counters(RelayLeg::kLegA).port_mismatches_ == 0);
    CHECK(bridge->source_validation_counters(RelayLeg::kLegB).port_mismatches_ == 0);
    check_relay(callee, leg_a, callee, true, false);
    check_relay(alternate, leg_b, caller, true, false);
    check_relay(caller, leg_a, callee, false, true);
    check_relay(callee, leg_b, caller, false, true);

    bridge->set_negotiated_leg_media(RelayLeg::kLegA, "127.0.0.1", caller_port, LegFlow{});
    check_relay(alternate, leg_a, callee, false, true);
    check_relay(callee, leg_a, callee, true, false);

    const auto updated_port = alternate.local_endpoint().port();
    bridge->set_negotiated_leg_media(RelayLeg::kLegA, "127.0.0.1", updated_port, LegFlow{});
    check_relay(caller, leg_a, callee, true, false);
    check_relay(callee, leg_a, callee, false, true);
    check_relay(callee, leg_b, alternate, false, true);
    check_relay(alternate, leg_b, alternate, true, false);

    bridge->set_negotiated_leg_media(RelayLeg::kLegA, "127.0.0.1", updated_port, LegFlow{}, /*codec_changed=*/true);
    check_relay(alternate, leg_a, callee, true, false);
    check_relay(caller, leg_a, callee, false, true);

    const LegFlow inactive{.can_send_ = false, .can_receive_ = false};
    bridge->set_negotiated_leg_media(RelayLeg::kLegA, "127.0.0.1", updated_port, inactive);
    check_relay(alternate, leg_a, callee, false, false);
    bridge->set_negotiated_leg_media(RelayLeg::kLegA, "127.0.0.1", updated_port, LegFlow{});
    check_relay(callee, leg_a, callee, true, false);
    check_relay(alternate, leg_a, callee, false, true);

    bridge->set_negotiated_leg_media(RelayLeg::kLegA, "0.0.0.0", updated_port, inactive);
    check_relay(callee, leg_a, callee, false, false, true);
    bridge->set_negotiated_leg_media(RelayLeg::kLegA, "127.0.0.1", updated_port, LegFlow{});
    check_relay(alternate, leg_a, callee, true, false);
    check_relay(callee, leg_a, callee, false, true);

    bridge->set_negotiated_leg_media(RelayLeg::kLegA, "media.example.test", updated_port, LegFlow{});
    CHECK_FALSE(bridge->remote_leg_a().has_value());
    check_relay(alternate, leg_a, callee, false, false, true);
    check_relay(alternate, leg_b, alternate, false, false);
    bridge->set_negotiated_leg_media(RelayLeg::kLegA, "127.0.0.1", updated_port, LegFlow{});
    check_relay(callee, leg_a, callee, true, false);
    check_relay(alternate, leg_b, alternate, true, false);

    bridge->set_negotiated_leg_media(RelayLeg::kLegA, "", 0, inactive);
    check_relay(callee, leg_a, callee, false, false, true);
    bridge->set_negotiated_leg_media(RelayLeg::kLegA, "127.0.0.1", updated_port, LegFlow{});
    check_relay(callee, leg_a, callee, true, false);
    check_relay(alternate, leg_a, callee, false, true);

    bridge->close();
    ioc.run_for(kRelayRunWindow);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) Catch2 assertions expand to control flow.
TEST_CASE("MediaBridge rate-limits cumulative source rejection logs per leg", "[MediaBridge]") {
    io_context ioc;
    const auto bridge = std::make_shared<MediaBridge>(ioc.get_executor());
    const auto leg_a_port = bridge->bind_leg_a();
    const auto leg_b_port = bridge->bind_leg_b();
    REQUIRE(leg_a_port.has_value());
    REQUIRE(leg_b_port.has_value());

    const auto loopback = make_address("127.0.0.1");
    const udp::endpoint leg_a(loopback, *leg_a_port);
    const udp::endpoint leg_b(loopback, *leg_b_port);
    udp::socket accepted(ioc, udp::endpoint(loopback, 0));
    udp::socket wrong_port(ioc, udp::endpoint(loopback, 0));
    udp::socket wrong_ip(ioc, udp::endpoint(make_address("127.0.0.2"), 0));
    bridge->set_remote_leg_a("127.0.0.1", accepted.local_endpoint().port());
    bridge->set_remote_leg_b("127.0.0.1", accepted.local_endpoint().port());
    int relay_errors = 0;
    bridge->set_error_handler([&relay_errors](RelayLeg, RelayOp, std::error_code) { ++relay_errors; });
    bridge->start_bridge_loop();

    auto logger = Log::rtp();
    constexpr std::size_t kLogCapacity = 16;
    const auto sink = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(kLogCapacity);
    logger->sinks().push_back(sink);
    const auto detach_sink = [&logger](spdlog::sinks::sink*) { logger->sinks().pop_back(); };
    const std::unique_ptr<spdlog::sinks::sink, decltype(detach_sink)> sink_guard(sink.get(), detach_sink);

    const auto packet = build_rtp_packet(0, 1, 0, 1, false, std::array<std::uint8_t, 1>{'a'});
    const std::array<std::uint8_t, 1> malformed{0};
    const auto send = [&](udp::socket& sender, const udp::endpoint& ingress, std::span<const std::uint8_t> bytes) {
        sender.send_to(buffer(bytes.data(), bytes.size()), ingress);
        ioc.poll();
    };

    send(accepted, leg_a, packet);
    CHECK(sink->last_formatted().empty());

    send(wrong_ip, leg_a, malformed);
    send(wrong_ip, leg_a, packet);
    send(wrong_port, leg_a, malformed);
    send(wrong_port, leg_a, malformed);
    send(wrong_ip, leg_b, malformed);
    send(wrong_ip, leg_b, malformed);

    const std::array<std::string_view, 2> expected_logs{
        "leg_a (IP mismatches: 1, port mismatches: 0)",
        "leg_b (IP mismatches: 1, port mismatches: 0)"};
    CHECK(std::ranges::equal(sink->last_formatted(), expected_logs, [](const auto& log, auto expected) {
        return log.contains(expected);
    }));

    const auto leg_a_counts = bridge->source_validation_counters(RelayLeg::kLegA);
    CHECK(leg_a_counts.ip_mismatches_ == 2);
    CHECK(leg_a_counts.port_mismatches_ == 2);
    CHECK(bridge->source_validation_counters(RelayLeg::kLegB).ip_mismatches_ == 2);

    ioc.run_for(1s);
    CHECK(sink->last_formatted().size() == expected_logs.size());

    send(wrong_port, leg_a, malformed);
    send(wrong_ip, leg_b, malformed);

    const auto logs = sink->last_formatted();
    REQUIRE(logs.size() == 4);
    CHECK(logs.at(2).contains("leg_a (IP mismatches: 2, port mismatches: 3)"));
    CHECK(logs.at(3).contains("leg_b (IP mismatches: 3, port mismatches: 0)"));
    CHECK(relay_errors == 0);

    bridge->close();
    ioc.run();
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) Catch2 assertions expand to control flow.
TEST_CASE("MediaBridge latches a retargeted source during sendonly hold", "[MediaBridge][hold]") {
    io_context ioc;
    const auto bridge = std::make_shared<MediaBridge>(ioc.get_executor());
    REQUIRE(bridge->bind_leg_a().has_value());
    const auto leg_b_port = bridge->bind_leg_b();
    REQUIRE(leg_b_port.has_value());

    const auto loopback = make_address("127.0.0.1");
    const udp::endpoint leg_b(loopback, *leg_b_port);
    udp::socket caller(ioc, udp::endpoint(loopback, 0));
    udp::socket callee(ioc, udp::endpoint(loopback, 0));
    udp::socket retargeted_callee(ioc, udp::endpoint(loopback, 0));
    caller.non_blocking(true);

    bridge->set_remote_leg_a("127.0.0.1", caller.local_endpoint().port());
    bridge->set_remote_leg_b("127.0.0.1", callee.local_endpoint().port());
    bridge->start_bridge_loop();

    const auto packet = build_rtp_packet(0, 1, 0, 1, false, std::array<std::uint8_t, 1>{'a'});
    const auto probe = [&](udp::socket& sender, bool should_relay) {
        sender.send_to(buffer(packet), leg_b);
        ioc.run_for(kRelayRunWindow);

        std::array<std::uint8_t, kReceiveBufferSize> received{};
        udp::endpoint source;
        boost::system::error_code error;
        const auto size = caller.receive_from(buffer(received), source, 0, error);
        if (should_relay) {
            REQUIRE_FALSE(error);
            CHECK(std::ranges::equal(packet, std::span(received).first(size)));
        }
        else {
            CHECK(error == boost::asio::error::would_block);
        }
    };

    probe(callee, true);
    bridge->set_leg_media_flow(RelayLeg::kLegA, LegFlow{.can_send_ = true, .can_receive_ = false});
    bridge->retarget_remote_leg_b("127.0.0.1", retargeted_callee.local_endpoint().port());
    probe(retargeted_callee, false);

    bridge->set_leg_media_flow(RelayLeg::kLegA, LegFlow{});
    probe(callee, false);
    probe(retargeted_callee, true);

    bridge->close();
    ioc.run();
}

TEST_CASE("MediaBridge applies sendonly hold and resumes sendrecv media", "[MediaBridge][hold]") {
    io_context ioc;
    auto bridge = std::make_shared<MediaBridge>(ioc.get_executor());

    const auto leg_a_port = bridge->bind_leg_a();
    const auto leg_b_port = bridge->bind_leg_b();

    REQUIRE(leg_a_port.has_value());
    REQUIRE(leg_b_port.has_value());

    udp::socket caller_sock(ioc, udp::endpoint(make_address("127.0.0.1"), 0));
    udp::socket callee_sock(ioc, udp::endpoint(make_address("127.0.0.1"), 0));

    const auto caller_ep = caller_sock.local_endpoint();
    const auto callee_ep = callee_sock.local_endpoint();

    bridge->set_negotiated_leg_media(
        RelayLeg::kLegA,
        "127.0.0.1",
        caller_ep.port(),
        LegFlow{.can_send_ = true, .can_receive_ = false});
    bridge->set_negotiated_leg_media(RelayLeg::kLegB, "127.0.0.1", callee_ep.port(), LegFlow{});
    bridge->start_bridge_loop();

    const std::vector<std::uint8_t>
        caller_packet{kRtpVersion2FirstByte, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 'h', 'o', 'l', 'd'};
    const std::vector<std::uint8_t>
        callee_packet{kRtpVersion2FirstByte, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 2, 'r', 't', 'p'};

    std::vector<std::uint8_t> callee_rx(kReceiveBufferSize);
    std::vector<std::uint8_t> caller_rx(kReceiveBufferSize);

    udp::endpoint caller_source;
    udp::endpoint callee_source;

    bool caller_to_callee_received = false;
    bool held_phone_received = false;

    callee_sock.async_receive_from(
        buffer(callee_rx),
        callee_source,
        [&](const boost::system::error_code& err, std::size_t size) {
            REQUIRE_FALSE(err);
            callee_rx.resize(size);
            caller_to_callee_received = true;
        });

    // Expected behavior is that held_phone_received = false
    caller_sock.async_receive_from(
        buffer(caller_rx),
        caller_source,
        [&](const boost::system::error_code& err, std::size_t size) {
            if (!err) {
                caller_rx.resize(size);
                held_phone_received = true;
            }
        });

    caller_sock.send_to(buffer(caller_packet), udp::endpoint(make_address("127.0.0.1"), leg_a_port.value()));
    callee_sock.send_to(buffer(callee_packet), udp::endpoint(make_address("127.0.0.1"), leg_b_port.value()));
    ioc.run_for(kRelayRunWindow);

    CHECK(caller_to_callee_received);
    CHECK_FALSE(held_phone_received);
    CHECK(callee_rx == caller_packet);

    CHECK_NOTHROW(caller_sock.cancel());
    ioc.restart();
    ioc.poll();

    const auto last_relayed_packet_time = bridge->last_packet_time();
    ioc.restart();
    callee_sock.send_to(buffer(callee_packet), udp::endpoint(make_address("127.0.0.1"), leg_b_port.value()));
    ioc.run_for(kRelayRunWindow);
    CHECK(bridge->last_packet_time() == last_relayed_packet_time);

    udp::socket resumed_sock(ioc, udp::endpoint(make_address("127.0.0.2"), 0));
    const auto resumed_ep = resumed_sock.local_endpoint();
    bridge->set_negotiated_leg_media(RelayLeg::kLegA, "127.0.0.2", resumed_ep.port(), LegFlow{});
    CHECK(bridge->remote_leg_a() == resumed_ep);
    ioc.restart();

    bool resumed_packet_received = false;

    resumed_sock.async_receive_from(
        buffer(caller_rx),
        caller_source,
        [&](const boost::system::error_code& err, std::size_t size) {
            REQUIRE_FALSE(err);
            caller_rx.resize(size);
            resumed_packet_received = true;
        });

    callee_sock.send_to(buffer(callee_packet), udp::endpoint(make_address("127.0.0.1"), leg_b_port.value()));
    ioc.run_for(kRelayRunWindow);

    CHECK(resumed_packet_received);
    CHECK(caller_rx == callee_packet);
    bridge->close();
    ioc.restart();
    ioc.run_for(kRelayRunWindow);
}

TEST_CASE("MediaBridge retarget_remote_leg_a/b update the live relay target", "[MediaBridge]") {
    io_context ioc;

    auto bridge = std::make_shared<MediaBridge>(ioc.get_executor());

    auto leg_a_port = bridge->bind_leg_a();
    REQUIRE(leg_a_port.has_value());
    auto leg_b_port = bridge->bind_leg_b();
    REQUIRE(leg_b_port.has_value());

    udp::socket caller_sock(ioc, udp::endpoint(make_address("127.0.0.1"), 0));
    udp::socket callee_sock(ioc, udp::endpoint(make_address("127.0.0.1"), 0));
    udp::socket stale_callee_sock(ioc, udp::endpoint(make_address("127.0.0.1"), 0));

    auto caller_ep = caller_sock.local_endpoint();
    auto callee_ep = callee_sock.local_endpoint();
    auto stale_ep = stale_callee_sock.local_endpoint();

    // Before the loop starts, retarget_remote_leg_a behaves just like
    // set_remote_leg_a -- exercised here via the live-safe entry point.
    bridge->retarget_remote_leg_a("127.0.0.1", caller_ep.port());
    bridge->set_remote_leg_b("127.0.0.1", stale_ep.port());

    bridge->start_bridge_loop();

    // Retarget leg B's destination while the relay loop is already running --
    // the specific cross-thread race this method exists to avoid.
    bridge->retarget_remote_leg_b("127.0.0.1", callee_ep.port());

    const std::vector<uint8_t> dummy_packet =
        {kRtpVersion2FirstByte, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 'H', 'i'};
    const udp::endpoint bridge_leg_a_ep(make_address("127.0.0.1"), leg_a_port.value());
    caller_sock.send_to(buffer(dummy_packet), bridge_leg_a_ep);

    bool received = false;
    boost::system::error_code recv_errc;
    std::size_t recv_bytes = 0;
    std::vector<uint8_t> recv_buf(kReceiveBufferSize);
    udp::endpoint recv_ep;
    callee_sock.async_receive_from(
        buffer(recv_buf),
        recv_ep,
        [&](const boost::system::error_code& errc, std::size_t bytes_recvd) {
            recv_errc = errc;
            recv_bytes = bytes_recvd;
            received = true;
        });

    bool stale_received = false;
    stale_callee_sock.async_receive_from(
        buffer(recv_buf),
        recv_ep,
        [&]([[maybe_unused]] const boost::system::error_code& errc, std::size_t) { stale_received = true; });

    ioc.run_for(kRelayRunWindow);

    REQUIRE(received == true);
    REQUIRE(!recv_errc);
    REQUIRE(recv_bytes == dummy_packet.size());
    REQUIRE_FALSE(stale_received);
    REQUIRE(bridge->remote_leg_a()->port() == caller_ep.port());
    REQUIRE(bridge->remote_leg_b()->port() == callee_ep.port());
}

// Regression test for issue #247: if leg A's destination is still unknown
// (e.g. the caller's offer had no usable c= line) when start_bridge_loop()
// first runs, leg B's receive direction (callee -> caller, which needs
// dest_a_) must not be permanently skipped -- a later retarget_remote_leg_a
// has to arm it.
TEST_CASE(
    "MediaBridge arms a leg's receive direction once its destination is retargeted in, even after start_bridge_loop",
    "[MediaBridge]") {
    io_context ioc;

    auto bridge = std::make_shared<MediaBridge>(ioc.get_executor());

    auto leg_a_port = bridge->bind_leg_a();
    REQUIRE(leg_a_port.has_value());
    auto leg_b_port = bridge->bind_leg_b();
    REQUIRE(leg_b_port.has_value());

    udp::socket caller_sock(ioc, udp::endpoint(make_address("127.0.0.1"), 0));
    udp::socket callee_sock(ioc, udp::endpoint(make_address("127.0.0.1"), 0));
    auto caller_ep = caller_sock.local_endpoint();
    auto callee_ep = callee_sock.local_endpoint();

    // Only leg B's destination is known when the loop starts -- leg A's
    // destination (the caller) is still unset.
    bridge->set_remote_leg_b("127.0.0.1", callee_ep.port());
    bridge->start_bridge_loop();

    // The caller's destination arrives later, e.g. once a re-INVITE supplies
    // a usable address.
    bridge->retarget_remote_leg_a("127.0.0.1", caller_ep.port());

    const std::vector<uint8_t> dummy_packet =
        {kRtpVersion2FirstByte, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 'H', 'i'};
    const udp::endpoint bridge_leg_b_ep(make_address("127.0.0.1"), leg_b_port.value());
    callee_sock.send_to(buffer(dummy_packet), bridge_leg_b_ep);

    bool received = false;
    boost::system::error_code recv_errc;
    std::size_t recv_bytes = 0;
    std::vector<uint8_t> recv_buf(kReceiveBufferSize);
    udp::endpoint recv_ep;
    caller_sock.async_receive_from(
        buffer(recv_buf),
        recv_ep,
        [&](const boost::system::error_code& errc, std::size_t bytes_recvd) {
            recv_errc = errc;
            recv_bytes = bytes_recvd;
            received = true;
        });

    ioc.run_for(kRelayRunWindow);

    REQUIRE(received == true);
    REQUIRE(!recv_errc);
    REQUIRE(recv_bytes == dummy_packet.size());
}

// Regression test for issue #214: early media arms the bridge on the
// callee's 183, and the following 200 OK arms it again through the same
// call site -- start_bridge_loop() must treat the repeat as a no-op rather
// than a second outstanding receive on either socket.
TEST_CASE("MediaBridge start_bridge_loop is idempotent", "[MediaBridge]") {
    io_context ioc;

    auto bridge = std::make_shared<MediaBridge>(ioc.get_executor());

    auto leg_a_port = bridge->bind_leg_a();
    REQUIRE(leg_a_port.has_value());
    auto leg_b_port = bridge->bind_leg_b();
    REQUIRE(leg_b_port.has_value());

    udp::socket caller_sock(ioc, udp::endpoint(make_address("127.0.0.1"), 0));
    udp::socket callee_sock(ioc, udp::endpoint(make_address("127.0.0.1"), 0));
    auto caller_ep = caller_sock.local_endpoint();
    auto callee_ep = callee_sock.local_endpoint();

    bridge->set_remote_leg_a("127.0.0.1", caller_ep.port());
    bridge->set_remote_leg_b("127.0.0.1", callee_ep.port());

    bridge->start_bridge_loop();
    bridge->start_bridge_loop();
    bridge->start_bridge_loop();

    const std::vector<uint8_t> dummy_packet =
        {kRtpVersion2FirstByte, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 'H', 'i'};
    const udp::endpoint bridge_leg_a_ep(make_address("127.0.0.1"), leg_a_port.value());
    caller_sock.send_to(buffer(dummy_packet), bridge_leg_a_ep);

    int receive_count = 0;
    boost::system::error_code recv_errc;
    std::size_t recv_bytes = 0;
    std::vector<uint8_t> recv_buf(kReceiveBufferSize);
    udp::endpoint recv_ep;
    callee_sock.async_receive_from(
        buffer(recv_buf),
        recv_ep,
        [&](const boost::system::error_code& errc, std::size_t bytes_recvd) {
            recv_errc = errc;
            recv_bytes = bytes_recvd;
            ++receive_count;
        });

    ioc.run_for(kRelayRunWindow);

    // Exactly one relayed copy with the payload intact -- a double-armed
    // loop risks corrupting it via two reads sharing one receive buffer.
    REQUIRE(receive_count == 1);
    REQUIRE(!recv_errc);
    REQUIRE(recv_bytes == dummy_packet.size());
    REQUIRE(std::equal(dummy_packet.begin(), dummy_packet.end(), recv_buf.begin()));
}

TEST_CASE("MediaBridge close() is safe when neither leg was ever bound", "[MediaBridge]") {
    // A call rejected before ever dialing out (no route, routing loop, codec
    // mismatch) tears down its MediaBridge without either bind_leg_* ever
    // having been called — close() must not crash or report a
    // bad-file-descriptor error for a socket that was simply never opened.
    io_context ioc;
    auto bridge = std::make_shared<MediaBridge>(ioc.get_executor());

    bridge->close();
    ioc.run_for(kRelayRunWindow);
}

// Regression test for issue #208: async_receive_pkt() on an already-closed
// socket fails synchronously with bad_descriptor (not operation_aborted),
// so listen() calling it again after close() — start_bridge_loop() here, a
// send/receive completion re-arming it in production — must not spin
// forever reporting and re-arming.
TEST_CASE("MediaBridge does not spin re-arming the relay after close()", "[MediaBridge]") {
    io_context ioc;
    auto bridge = std::make_shared<MediaBridge>(ioc.get_executor());

    REQUIRE(bridge->bind_leg_a().has_value());
    REQUIRE(bridge->bind_leg_b().has_value());
    bridge->set_remote_leg_a("127.0.0.1", 1);
    bridge->set_remote_leg_b("127.0.0.1", 1);

    int error_count = 0;
    bridge->set_error_handler(
        [&error_count](RelayLeg /*leg*/, RelayOp /*operation*/, std::error_code /*error*/) { ++error_count; });

    bridge->close();
    ioc.run_for(kRelayRunWindow);
    // io_context::run_for() only processes work while there is any; once it
    // goes idle (as it just did — nothing left but the close task), a later
    // run_for() call is a no-op until restart() is called first.
    ioc.restart();

    bridge->start_bridge_loop();
    ioc.run_for(kRelayRunWindow);

    CHECK(error_count == 0);
}

// A destination address of a different family than the bound socket (IPv4)
// fails the underlying async_send_to deterministically and portably — no
// real network I/O or timing dependency, unlike most other ways to induce a
// genuine socket error in a test.
TEST_CASE("MediaBridge reports relay send errors via the error handler", "[MediaBridge]") {
    io_context ioc;

    auto bridge = std::make_shared<MediaBridge>(ioc.get_executor());

    auto leg_a_port = bridge->bind_leg_a();
    REQUIRE(leg_a_port.has_value());
    auto leg_b_port = bridge->bind_leg_b();
    REQUIRE(leg_b_port.has_value());

    std::vector<std::tuple<RelayLeg, RelayOp, std::error_code>> reported_errors;
    bridge->set_error_handler([&reported_errors](RelayLeg leg, RelayOp operation, std::error_code error) {
        reported_errors.emplace_back(leg, operation, error);
    });

    udp::socket caller_sock(ioc, udp::endpoint(make_address("127.0.0.1"), 0));
    auto caller_ep = caller_sock.local_endpoint();

    // Leg A's relay target is IPv6 while its bound socket is IPv4-only, so the
    // relay's send to leg B fails immediately once a packet arrives on leg A.
    bridge->set_remote_leg_a("127.0.0.1", caller_ep.port());
    bridge->set_remote_leg_b("::1", kUnreachableTestPort);

    bridge->start_bridge_loop();

    const std::vector<uint8_t> dummy_packet = {
        kRtpVersion2FirstByte,
        0x00,
        0x00,
        0x01,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        'H',
        'e',
        'l',
        'l',
        'o'};
    const udp::endpoint bridge_leg_a_ep(make_address("127.0.0.1"), leg_a_port.value());
    caller_sock.send_to(buffer(dummy_packet), bridge_leg_a_ep);

    ioc.run_for(kRelayRunWindow);

    REQUIRE_FALSE(reported_errors.empty());
    const auto& [leg, operation, error] = reported_errors.front();
    CHECK(leg == RelayLeg::kLegB);
    CHECK(operation == RelayOp::kSend);
    CHECK(error);
}

TEST_CASE(
    "MediaBridge transcodes audio and rewrites DTMF PT when legs' codecs/DTMF PTs differ",
    "[MediaBridge][transcode]") {
    io_context ioc;
    auto bridge = std::make_shared<MediaBridge>(ioc.get_executor());

    auto leg_a_port = bridge->bind_leg_a();
    REQUIRE(leg_a_port.has_value());
    auto leg_b_port = bridge->bind_leg_b();
    REQUIRE(leg_b_port.has_value());

    udp::socket caller_sock(ioc, udp::endpoint(make_address("127.0.0.1"), 0));
    udp::socket callee_sock(ioc, udp::endpoint(make_address("127.0.0.1"), 0));
    auto caller_ep = caller_sock.local_endpoint();
    auto callee_ep = callee_sock.local_endpoint();

    bridge->set_remote_leg_a("127.0.0.1", caller_ep.port());
    bridge->set_remote_leg_b("127.0.0.1", callee_ep.port());

    const auto* pcmu = Protocols::find_supported_codec_by_name("PCMU");
    const auto* g722 = Protocols::find_supported_codec_by_name("G722");
    REQUIRE(pcmu != nullptr);
    REQUIRE(g722 != nullptr);

    // Legs negotiated different audio codecs (forces transcoding) and
    // different telephone-event PTs (forces the DTMF-PT rewrite) — the two
    // corrections issue #177 made to this design.
    constexpr std::uint8_t kLegADtmfPt = 101;
    constexpr std::uint8_t kLegBDtmfPt = 100;

    auto configure_res = bridge->configure_legs(
        shared_test_pjmedia_endpoint(),
        LegCodec{.audio_ = *pcmu, .dtmf_pt_ = kLegADtmfPt},
        LegCodec{.audio_ = *g722, .dtmf_pt_ = kLegBDtmfPt});
    REQUIRE(configure_res.has_value());

    bridge->start_bridge_loop();
    udp::endpoint bridge_leg_a_ep(make_address("127.0.0.1"), leg_a_port.value());

    SECTION("audio is decoded/resampled/re-encoded for the other leg, with a fresh RTP identity") {
        auto pcmu_codec = CodecSession::open(shared_test_pjmedia_endpoint(), pcmu->payload_type_);
        REQUIRE(pcmu_codec.has_value());

        std::vector<std::uint8_t> pcm_in(pcmu_codec->pcm_frame_samples() * 2);
        for (unsigned i = 0; i < pcmu_codec->pcm_frame_samples(); ++i) {
            write_sample(pcm_in, i, static_cast<std::int16_t>(1000 + (20 * static_cast<int>(i))));
        }
        std::vector<std::uint8_t> encoded(pcmu_codec->encoded_frame_bytes());
        auto enc = pcmu_codec->encode(pcm_in, encoded);
        REQUIRE(enc.has_value());

        constexpr std::uint32_t kSourceSsrc = 0x1234'5678;
        auto packet = build_rtp_packet(pcmu->payload_type_, 1, 8000, kSourceSsrc, false, encoded);
        caller_sock.send_to(buffer(packet), bridge_leg_a_ep);

        bool received = false;
        std::vector<std::uint8_t> recv_buf(kReceiveBufferSize);
        udp::endpoint recv_ep;
        callee_sock.async_receive_from(
            buffer(recv_buf),
            recv_ep,
            [&](const boost::system::error_code& errc, std::size_t bytes_recvd) {
                REQUIRE(!errc);
                REQUIRE(bytes_recvd > 12);
                recv_buf.resize(bytes_recvd);
                received = true;
            });

        ioc.run_for(kRelayRunWindow);
        REQUIRE(received);

        // Relayed under G722's PT, under a synthesized identity (never the
        // source packet's own SSRC) — see issue #177.
        CHECK(packet_payload_type(recv_buf) == g722->payload_type_);
        CHECK(packet_ssrc(recv_buf) != kSourceSsrc);

        auto g722_codec = CodecSession::open(shared_test_pjmedia_endpoint(), g722->payload_type_);
        REQUIRE(g722_codec.has_value());
        std::vector<std::uint8_t> decoded(g722_codec->pcm_frame_samples() * 2);
        auto dec = g722_codec->decode(std::span(recv_buf).subspan(12), decoded);
        REQUIRE(dec.has_value());
        CHECK(*dec == decoded.size());
    }

    SECTION("telephone-event packets bypass transcoding — only the PT byte is rewritten") {
        // event=1 ('1'), end-of-event bit clear, volume=10, duration=160 samples.
        const std::array<std::uint8_t, 4> dtmf_payload{1, 10, 0, 160};
        constexpr std::uint32_t kSourceSsrc = 0xAABB'CCDD;
        auto packet = build_rtp_packet(kLegADtmfPt, 5, 8000, kSourceSsrc, true, dtmf_payload);
        caller_sock.send_to(buffer(packet), bridge_leg_a_ep);

        bool received = false;
        std::vector<std::uint8_t> recv_buf(kReceiveBufferSize);
        udp::endpoint recv_ep;
        callee_sock.async_receive_from(
            buffer(recv_buf),
            recv_ep,
            [&](const boost::system::error_code& errc, std::size_t bytes_recvd) {
                REQUIRE(!errc);
                recv_buf.resize(bytes_recvd);
                received = true;
            });

        ioc.run_for(kRelayRunWindow);
        REQUIRE(received);

        REQUIRE(recv_buf.size() == 12 + dtmf_payload.size());
        CHECK(packet_payload_type(recv_buf) == kLegBDtmfPt);
        CHECK(packet_marker(recv_buf));
        CHECK(std::equal(dtmf_payload.begin(), dtmf_payload.end(), recv_buf.begin() + 12));
    }
}

TEST_CASE(
    "MediaBridge configure_legs swaps transcoding on and off under a running relay loop",
    "[MediaBridge][transcode]") {
    io_context ioc;
    auto bridge = std::make_shared<MediaBridge>(ioc.get_executor());

    auto leg_a_port = bridge->bind_leg_a();
    REQUIRE(leg_a_port.has_value());
    REQUIRE(bridge->bind_leg_b().has_value());

    udp::socket caller_sock(ioc, udp::endpoint(make_address("127.0.0.1"), 0));
    udp::socket callee_sock(ioc, udp::endpoint(make_address("127.0.0.1"), 0));
    bridge->set_remote_leg_a("127.0.0.1", caller_sock.local_endpoint().port());
    bridge->set_remote_leg_b("127.0.0.1", callee_sock.local_endpoint().port());

    const auto* pcmu = Protocols::find_supported_codec_by_name("PCMU");
    const auto* g722 = Protocols::find_supported_codec_by_name("G722");
    REQUIRE(pcmu != nullptr);
    REQUIRE(g722 != nullptr);
    const LegCodec pcmu_leg{.audio_ = *pcmu, .dtmf_pt_ = std::nullopt};
    const LegCodec g722_leg{.audio_ = *g722, .dtmf_pt_ = std::nullopt};

    REQUIRE(bridge->configure_legs(shared_test_pjmedia_endpoint(), pcmu_leg, pcmu_leg).has_value());
    bridge->start_bridge_loop();
    const udp::endpoint bridge_leg_a_ep(make_address("127.0.0.1"), leg_a_port.value());

    auto pcmu_codec = CodecSession::open(shared_test_pjmedia_endpoint(), pcmu->payload_type_);
    REQUIRE(pcmu_codec.has_value());
    std::vector<std::uint8_t> pcm_in(pcmu_codec->pcm_frame_samples() * 2);
    for (unsigned i = 0; i < pcmu_codec->pcm_frame_samples(); ++i) {
        write_sample(pcm_in, i, static_cast<std::int16_t>(500 + (10 * static_cast<int>(i))));
    }
    std::vector<std::uint8_t> encoded(pcmu_codec->encoded_frame_bytes());
    REQUIRE(pcmu_codec->encode(pcm_in, encoded).has_value());

    constexpr std::uint32_t kSourceSsrc = 0x0BAD'F00D;
    std::uint16_t seq = 1;
    const auto relay_one = [&]() {
        auto packet = build_rtp_packet(pcmu->payload_type_, seq++, 8000, kSourceSsrc, false, encoded);
        caller_sock.send_to(buffer(packet), bridge_leg_a_ep);
        std::vector<std::uint8_t> recv_buf(kReceiveBufferSize);
        udp::endpoint recv_ep;
        bool received = false;
        callee_sock.async_receive_from(
            buffer(recv_buf),
            recv_ep,
            [&](const boost::system::error_code& errc, std::size_t bytes_recvd) {
                REQUIRE(!errc);
                recv_buf.resize(bytes_recvd);
                received = true;
            });
        ioc.run_for(kRelayRunWindow);
        ioc.restart();
        REQUIRE(received);
        return recv_buf;
    };

    auto passthrough = relay_one();
    CHECK(packet_payload_type(passthrough) == pcmu->payload_type_);
    CHECK(packet_ssrc(passthrough) == kSourceSsrc);

    // Same call sites a re-INVITE codec change uses: the loop is live now.
    REQUIRE(bridge->configure_legs(shared_test_pjmedia_endpoint(), pcmu_leg, g722_leg).has_value());
    auto transcoded = relay_one();
    CHECK(packet_payload_type(transcoded) == g722->payload_type_);
    CHECK(packet_ssrc(transcoded) != kSourceSsrc);

    REQUIRE(bridge->configure_legs(shared_test_pjmedia_endpoint(), pcmu_leg, pcmu_leg).has_value());
    auto passthrough_again = relay_one();
    CHECK(packet_payload_type(passthrough_again) == pcmu->payload_type_);
    CHECK(packet_ssrc(passthrough_again) == kSourceSsrc);
}

TEST_CASE("RtpInactivityTimer exposes a pending periodic scan", "[RtpInactivityTimer]") {
    io_context ioc;
    int scan_count = 0;
    auto timer = std::make_shared<RtpInactivityTimer>(ioc.get_executor(), kShortInactivityTimeout);

    timer->start();
    ioc.run_for(kExpiryRunWindow);
    timer->run_pending_scan([&scan_count](auto) { ++scan_count; });
    timer->run_pending_scan([&scan_count](auto) { ++scan_count; });

    CHECK(scan_count == 1);
}

TEST_CASE("RtpInactivityTimer stops future ticks", "[RtpInactivityTimer]") {
    io_context ioc;
    int scan_count = 0;
    auto timer = std::make_shared<RtpInactivityTimer>(ioc.get_executor(), kShortInactivityTimeout);

    timer->start();
    ioc.run_for(kActivityDelay);
    timer->run_pending_scan([&scan_count](auto) { ++scan_count; });
    timer->stop();
    ioc.restart();
    ioc.run_for(kExpiryRunWindow);
    timer->run_pending_scan([&scan_count](auto) { ++scan_count; });

    CHECK(scan_count == 1);
}

TEST_CASE("MediaBridge records the last RTP activity time", "[MediaBridge]") {
    io_context ioc;
    auto bridge = std::make_shared<MediaBridge>(ioc.get_executor());

    const auto before_start = std::chrono::steady_clock::now();
    bridge->start_bridge_loop();

    CHECK(bridge->last_packet_time() >= before_start);
}
