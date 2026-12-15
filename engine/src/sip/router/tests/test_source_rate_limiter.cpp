#include "sip/router/source_rate_limiter.hpp"

#include <array>
#include <chrono>
#include <format>
#include <optional>
#include <string_view>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/udp.hpp>

#include <catch2/catch_test_macros.hpp>

#include "sip/call/call_manager.hpp"
#include "sip/call/i_call_event_sink.hpp"
#include "sip/registrar/users_store.hpp"
#include "sip/router/message_router.hpp"

namespace SbcEngine {

namespace {

using namespace std::chrono_literals;
constexpr auto kInvite = SourceRateLimiter::MethodClass::kInvite;
constexpr auto kRegistration = SourceRateLimiter::MethodClass::kRegister;
constexpr auto kAllow = SourceRateLimiter::Decision::kAllow;
constexpr auto kThrottle = SourceRateLimiter::Decision::kThrottle;
constexpr auto kDrop = SourceRateLimiter::Decision::kDrop;
constexpr double kInviteRate = 2.0;
constexpr SourceRateLimiter::Config kLimits{
    .invite_ = {.burst_capacity_ = 1, .requests_per_second_ = kInviteRate, .hard_burst_capacity_ = std::nullopt},
    .register_ = {.burst_capacity_ = 2, .requests_per_second_ = 1.0, .hard_burst_capacity_ = std::nullopt},
    .exempt_cidrs_ = {},
};

class CallStartCounter final : public ICallEventSink {
public:
    void send_call_started(Protocols::CallStarted /*event*/) override { ++started_; }
    void send_call_updated(Protocols::CallUpdated /*event*/) override {}
    void send_call_terminated(Protocols::CallTerminated /*event*/) override {}

    unsigned started_ = 0;
};

} // namespace

TEST_CASE("Source rate limiter tracks bursts by IP and method", "[sip][rate-limiter]") {
    SourceRateLimiter limiter(kLimits, [] { return std::chrono::steady_clock::time_point{}; });
    const boost::asio::ip::address source = boost::asio::ip::address_v4::loopback();
    const boost::asio::ip::address other_source = boost::asio::ip::address_v6::loopback();

    REQUIRE(limiter.decide(source, kInvite) == kAllow);
    REQUIRE(limiter.decide(source, kInvite) == kThrottle);
    REQUIRE(limiter.decide(source, kInvite) == kDrop);
    REQUIRE(limiter.decide(other_source, kInvite) == kAllow);
    REQUIRE(limiter.decide(source, kRegistration) == kAllow);
    REQUIRE(limiter.decide(source, kRegistration) == kAllow);
    REQUIRE(limiter.decide(source, kRegistration) == kThrottle);
    REQUIRE(limiter.decide(source, kRegistration) == kThrottle);
    REQUIRE(limiter.decide(source, kRegistration) == kDrop);
}

TEST_CASE("Source rate limiter refills each method at its configured rate", "[sip][rate-limiter]") {
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(kLimits, [&now] { return now; });
    const boost::asio::ip::address source = boost::asio::ip::address_v4::loopback();

    REQUIRE(limiter.decide(source, kInvite) == kAllow);
    REQUIRE(limiter.decide(source, kRegistration) == kAllow);
    REQUIRE(limiter.decide(source, kRegistration) == kAllow);

    now += 500ms;
    REQUIRE(limiter.decide(source, kInvite) == kAllow);
    REQUIRE(limiter.decide(source, kRegistration) == kThrottle);

    now += 500ms;
    REQUIRE(limiter.decide(source, kRegistration) == kAllow);
}

TEST_CASE("Source rate limiter recovers after a hard drop", "[sip][rate-limiter]") {
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(kLimits, [&now] { return now; });
    const boost::asio::ip::address source = boost::asio::ip::address_v4::loopback();

    REQUIRE(limiter.decide(source, kInvite) == kAllow);
    REQUIRE(limiter.decide(source, kInvite) == kThrottle);
    REQUIRE(limiter.decide(source, kInvite) == kDrop);

    now += 250ms;
    REQUIRE(limiter.decide(source, kInvite) == kDrop);
    now += 250ms;
    REQUIRE(limiter.decide(source, kInvite) == kAllow);
    REQUIRE(limiter.decide(source, kInvite) == kDrop);

    now += 1s;
    REQUIRE(limiter.decide(source, kInvite) == kAllow);
    REQUIRE(limiter.decide(source, kInvite) == kThrottle);
    REQUIRE(limiter.decide(source, kInvite) == kDrop);
}

TEST_CASE("Source rate limiter keeps fractional credit after spending a token", "[sip][rate-limiter]") {
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(kLimits, [&now] { return now; });
    const boost::asio::ip::address source = boost::asio::ip::address_v4::loopback();

    REQUIRE(limiter.decide(source, kRegistration) == kAllow);
    now += 250ms;
    REQUIRE(limiter.decide(source, kRegistration) == kAllow);
    REQUIRE(limiter.decide(source, kRegistration) == kThrottle);

    now += 750ms;
    REQUIRE(limiter.decide(source, kRegistration) == kAllow);
}

TEST_CASE("Source rate limiter caps refill at burst capacity", "[sip][rate-limiter]") {
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(kLimits, [&now] { return now; });
    const boost::asio::ip::address source = boost::asio::ip::address_v4::loopback();

    REQUIRE(limiter.decide(source, kInvite) == kAllow);
    now += 10s;
    REQUIRE(limiter.decide(source, kInvite) == kAllow);
    REQUIRE(limiter.decide(source, kInvite) == kThrottle);
}

TEST_CASE("Source rate limiter bypasses buckets for exempt CIDRs", "[sip][rate-limiter]") {
    auto config = kLimits;
    config.exempt_cidrs_ = {
        "192.0.2.7/24",
        "198.51.100.1/32",
    };
    int clock_reads = 0;
    SourceRateLimiter limiter(config, [&clock_reads] {
        ++clock_reads;
        return std::chrono::steady_clock::time_point{};
    });

    for (const auto* address : {"192.0.2.254", "198.51.100.1"}) {
        const auto source = boost::asio::ip::make_address(address);
        REQUIRE(limiter.decide(source, kInvite) == kAllow);
        REQUIRE(limiter.decide(source, kInvite) == kAllow);
        REQUIRE(limiter.decide(source, kRegistration) == kAllow);
    }
    REQUIRE(clock_reads == 0);
}

TEST_CASE("Source rate limiter caps each method independently", "[sip][rate-limiter]") {
    auto config = kLimits;
    config.max_sources_per_method_ = 1;
    config.exempt_cidrs_ = {"192.0.2.0/24"};
    SourceRateLimiter limiter(config, [] { return std::chrono::steady_clock::time_point{}; });
    const boost::asio::ip::address tracked = boost::asio::ip::address_v4::loopback();
    const boost::asio::ip::address newcomer = boost::asio::ip::address_v6::loopback();

    REQUIRE(limiter.decide(tracked, kInvite) == kAllow);
    REQUIRE(limiter.decide(newcomer, kInvite) == kDrop);
    REQUIRE(limiter.decide(tracked, kInvite) == kThrottle);
    REQUIRE(limiter.decide(tracked, kInvite) == kDrop);
    REQUIRE(limiter.decide(boost::asio::ip::make_address("192.0.2.1"), kInvite) == kAllow);
    REQUIRE(limiter.decide(newcomer, kRegistration) == kAllow);
    REQUIRE(limiter.decide(tracked, kRegistration) == kDrop);
}

TEST_CASE("Source rate limiter throttles capacity sweeps and reclaims idle buckets", "[sip][rate-limiter]") {
    auto config = kLimits;
    config.max_sources_per_method_ = 1;
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(config, [&now] { return now; });
    const boost::asio::ip::address tracked = boost::asio::ip::address_v4::loopback();
    const boost::asio::ip::address newcomer = boost::asio::ip::address_v6::loopback();

    REQUIRE(limiter.decide(newcomer, kRegistration) == kAllow);
    now += 500ms;
    REQUIRE(limiter.decide(tracked, kInvite) == kAllow);

    now += 10min - 500ms;
    REQUIRE(limiter.decide(newcomer, kInvite) == kDrop);
    now += 500ms;
    REQUIRE(limiter.decide(newcomer, kInvite) == kDrop);
    now += 500ms;
    REQUIRE(limiter.decide(newcomer, kInvite) == kAllow);
}

TEST_CASE("Source rate limiter retains idle buckets until they would refill", "[sip][rate-limiter]") {
    auto config = kLimits;
    config.invite_.requests_per_second_ = 1.0 / std::chrono::duration<double>(20min).count();
    config.max_sources_per_method_ = 1;
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(config, [&now] { return now; });
    const boost::asio::ip::address tracked = boost::asio::ip::address_v4::loopback();
    const boost::asio::ip::address newcomer = boost::asio::ip::address_v6::loopback();

    REQUIRE(limiter.decide(tracked, kInvite) == kAllow);
    now += 10min;
    REQUIRE(limiter.decide(tracked, kInvite) == kThrottle);
    REQUIRE(limiter.decide(newcomer, kInvite) == kDrop);
    now += 10min;
    REQUIRE(limiter.decide(newcomer, kInvite) == kDrop);
    now += 20min;
    REQUIRE(limiter.decide(newcomer, kInvite) == kAllow);
}

TEST_CASE("Source rate limiter retains depleted zero-refill buckets", "[sip][rate-limiter]") {
    auto config = kLimits;
    config.invite_ = {.burst_capacity_ = 1, .requests_per_second_ = 0.0, .hard_burst_capacity_ = std::nullopt};
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(config, [&now] { return now; });
    const boost::asio::ip::address source = boost::asio::ip::address_v4::loopback();

    REQUIRE(limiter.decide(source, kInvite) == kAllow);
    REQUIRE(limiter.decide(source, kInvite) == kThrottle);
    now += 20min;
    REQUIRE(limiter.decide(source, kInvite) == kDrop);
}

TEST_CASE("Source rate limiter applies limits outside valid IPv4 CIDRs", "[sip][rate-limiter]") {
    auto config = kLimits;
    config.exempt_cidrs_ = {
        "192.0.2.7/24",
        "2001:db8::7/64",
        "192.0.3.0/33",
        "invalid",
    };
    SourceRateLimiter limiter(config, [] { return std::chrono::steady_clock::time_point{}; });

    for (const auto* address : {"192.0.3.0", "2001:db8::ffff"}) {
        const auto source = boost::asio::ip::make_address(address);
        REQUIRE(limiter.decide(source, kInvite) == kAllow);
        REQUIRE(limiter.decide(source, kInvite) == kThrottle);
    }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE("Ingress rejections do not create transactions or calls", "[sip][rate-limiter]") {
    constexpr int kRetryAfter = 7;
    constexpr int kHardBurst = 3;
    const PjsipConfig config{.bind_ip_ = "127.0.0.1", .sip_port_ = 0};
    std::string observer_name = "mod-test-transaction-observer";
    pjsip_module transaction_observer{};
    PjsipStack stack;
    REQUIRE(stack.init(
        config,
        {.retry_after_s = kRetryAfter,
         .exempt_cidrs = {"127.0.0.3/32"},
         .invite = {.burst_capacity = 1, .requests_per_second = 0.0, .hard_burst_capacity = kHardBurst},
         .registration = {.burst_capacity = 6, .requests_per_second = 0.0, .hard_burst_capacity = 9}}));

    // NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) — PJSIP callback has no user-data slot
    static unsigned transaction_dispatches = 0;
    transaction_dispatches = 0;
    transaction_observer.name = pj_str(observer_name.data());
    transaction_observer.id = -1;
    // Equal priority puts this later-registered observer immediately after the ingress guard.
    transaction_observer.priority = PJSIP_MOD_PRIORITY_TSX_LAYER - 1;
    transaction_observer.on_rx_request = [](pjsip_rx_data*) -> pj_bool_t {
        ++transaction_dispatches;
        return PJ_FALSE;
    };
    REQUIRE(pjsip_endpt_register_module(stack.endpt(), &transaction_observer) == PJ_SUCCESS);

    boost::asio::io_context io_context;
    CallStartCounter calls;
    PjContext context{
        .endpt_ = stack.endpt(),
        .config_ = config,
        .module_id_ = stack.module_id(),
        .module_ = stack.module(),
        .call_events_ = &calls,
    };
    CallManager manager;
    manager.set_module_id(context.module_id_);
    RegistrarConfig registrar{};
    UsersStore users;
    users.set_snapshot(
        {.users = {{.username = "bob", .realm = "127.0.0.1", .ha1 = "d57d64789440163c3141fca252a7d1b7"}}});
    const EngineStores stores{.routes_ = nullptr, .users_ = &users, .bindings_ = nullptr};
    MessageRouter router(&context, &manager, stores, &registrar, io_context.get_executor());
    stack.set_router(&router);

    const auto loopback = boost::asio::ip::address_v4::loopback();
    boost::asio::ip::udp::socket peer(io_context, {loopback, 0});
    peer.non_blocking(true);
    const auto peer_port = peer.local_endpoint().port();
    pj_sockaddr_in remote{};
    REQUIRE(pj_sockaddr_in_init(&remote, nullptr, peer_port) == PJ_SUCCESS);
    pjsip_transport* transport = nullptr;
    REQUIRE(
        pjsip_endpt_acquire_transport(
            stack.endpt(),
            PJSIP_TRANSPORT_UDP,
            &remote,
            sizeof(remote),
            nullptr,
            &transport) == PJ_SUCCESS);
    const auto sip_port = static_cast<unsigned short>(transport->local_name.port);
    REQUIRE(pjsip_transport_dec_ref(transport) == PJ_SUCCESS);
    context.config_.sip_port_ = sip_port;

    const auto send_request = [&](boost::asio::ip::udp::socket& sender, const std::string& request) {
        REQUIRE(sender.send_to(boost::asio::buffer(request), {loopback, sip_port}) == request.size());
        const pj_time_val timeout{.sec = 0, .msec = 50};
        unsigned events = 0;
        REQUIRE(pjsip_endpt_handle_events2(stack.endpt(), &timeout, &events) == PJ_SUCCESS);
        REQUIRE(events > 0);
    };

    const auto send_invite = [&](std::string_view call_id) {
        constexpr std::string_view kOffer =
            "v=0\r\no=alice 1 1 IN IP4 127.0.0.1\r\ns=-\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n"
            "m=audio 4000 RTP/AVP 0\r\n";
        const auto request = std::format(
            "INVITE sip:bob@127.0.0.1 SIP/2.0\r\n"
            "Via: SIP/2.0/UDP 127.0.0.1:{};branch=z9hG4bK-{};rport\r\n"
            "From: <sip:alice@127.0.0.1>;tag=caller\r\n"
            "To: <sip:bob@127.0.0.1>\r\n"
            "Call-ID: {}\r\n"
            "CSeq: 1 INVITE\r\n"
            "Contact: <sip:alice@127.0.0.1:{}>\r\n"
            "Max-Forwards: 70\r\n"
            "Content-Type: application/sdp\r\nContent-Length: {}\r\n\r\n{}",
            peer_port,
            call_id,
            call_id,
            peer_port,
            kOffer.size(),
            kOffer);
        send_request(peer, request);
    };

    const auto send_register = [&send_request](
                                   boost::asio::ip::udp::socket& sender,
                                   std::string_view call_id,
                                   std::string_view to_user,
                                   std::string_view authorization) {
        const auto source = sender.local_endpoint();
        const auto request = std::format(
            "REGISTER sip:127.0.0.1 SIP/2.0\r\n"
            "Via: SIP/2.0/UDP {}:{};branch=z9hG4bK-{};rport\r\n"
            "From: <sip:bob@127.0.0.1>;tag=registrant\r\n"
            "To: <sip:{}@127.0.0.1>\r\n"
            "Call-ID: {}\r\n"
            "CSeq: 1 REGISTER\r\n"
            "Max-Forwards: 70\r\n"
            "{}Content-Length: 0\r\n\r\n",
            source.address().to_string(),
            source.port(),
            call_id,
            to_user,
            call_id,
            authorization);
        send_request(sender, request);
    };

    const auto receive_response = [](boost::asio::ip::udp::socket& receiver) {
        std::array<char, PJSIP_MAX_PKT_LEN> packet{};
        boost::asio::ip::udp::endpoint sender;
        boost::system::error_code error;
        const auto size = receiver.receive_from(boost::asio::buffer(packet), sender, 0, error);
        if (error == boost::asio::error::would_block || error == boost::asio::error::try_again) {
            return std::string{};
        }
        REQUIRE(!error);
        return std::string(packet.data(), size);
    };

    constexpr std::string_view kBadDigest =
        "Authorization: Digest username=\"bob\", realm=\"127.0.0.1\", nonce=\"test\", uri=\"sip:127.0.0.1\", "
        "response=\"00000000000000000000000000000000\", algorithm=MD5\r\n";
    const auto initial_transaction_count = pjsip_tsx_layer_get_tsx_count();
    constexpr int kFailuresUntilPairLockout = 5;
    for (int attempt = 1; attempt <= kFailuresUntilPairLockout; ++attempt) {
        send_register(peer, std::format("failed-register-{}", attempt), "bob", kBadDigest);
        REQUIRE(receive_response(peer).starts_with("SIP/2.0 403 "));
    }

    send_register(peer, "locked-digest", "alice", kBadDigest);
    CHECK(receive_response(peer).empty());
    send_register(peer, "challenge-after-pair-lock", "alice", {});
    CHECK(receive_response(peer).starts_with("SIP/2.0 401 "));
    send_register(peer, "throttled-register", "bob", {});
    CHECK(receive_response(peer).starts_with("SIP/2.0 503 "));
    CHECK(transaction_dispatches == 6);
    CHECK(pjsip_tsx_layer_get_tsx_count() == initial_transaction_count);

    boost::asio::ip::udp::socket other_peer(io_context, {boost::asio::ip::make_address_v4("127.0.0.2"), 0});
    other_peer.non_blocking(true);
    send_register(other_peer, "unlocked-ip", "bob", {});
    CHECK(receive_response(other_peer).starts_with("SIP/2.0 401 "));
    CHECK(transaction_dispatches == 7);

    send_invite("admitted");
    REQUIRE(calls.started_ == 1);
    const auto transaction_count = pjsip_tsx_layer_get_tsx_count();
    REQUIRE(transaction_count > 0);
    REQUIRE(receive_response(peer).starts_with("SIP/2.0 100 "));
    REQUIRE(!receive_response(peer).empty());

    send_invite("admitted");
    REQUIRE(!receive_response(peer).empty());
    REQUIRE(transaction_dispatches == 9);
    for (const auto* call_id : {"throttled-first", "throttled-second"}) {
        send_invite(call_id);
        const auto response = receive_response(peer);
        CHECK(response.starts_with("SIP/2.0 503 "));
        CHECK(response.contains(std::format("Retry-After: {}\r\n", kRetryAfter)));
        CHECK(pjsip_tsx_layer_get_tsx_count() == transaction_count);
        CHECK(calls.started_ == 1);
        CHECK(transaction_dispatches == 9);
    }

    send_invite("dropped");
    CHECK(receive_response(peer).empty());
    CHECK(pjsip_tsx_layer_get_tsx_count() == transaction_count);
    CHECK(calls.started_ == 1);
    CHECK(transaction_dispatches == 9);

    boost::asio::ip::udp::socket ip_lockout_peer(io_context, {boost::asio::ip::make_address_v4("127.0.0.3"), 0});
    ip_lockout_peer.non_blocking(true);
    constexpr int kFailuresUntilIpLockout = 30;
    const auto send_failed_register = [&](int attempt) {
        const auto user = std::format("unknown-{}", attempt);
        const auto authorization = std::format(
            "Authorization: Digest username=\"{}\", realm=\"127.0.0.1\", nonce=\"test\", uri=\"sip:127.0.0.1\", "
            "response=\"00000000000000000000000000000000\", algorithm=MD5\r\n",
            user);
        send_register(ip_lockout_peer, std::format("ip-failure-{}", attempt), user, authorization);
        REQUIRE(receive_response(ip_lockout_peer).starts_with("SIP/2.0 403 "));
    };
    for (int attempt = 1; attempt < kFailuresUntilIpLockout; ++attempt) {
        send_failed_register(attempt);
    }
    send_register(ip_lockout_peer, "challenge-before-ip-lockout", "bob", {});
    REQUIRE(receive_response(ip_lockout_peer).starts_with("SIP/2.0 401 "));
    send_failed_register(kFailuresUntilIpLockout);

    const auto dispatches_before_locked_registers = transaction_dispatches;
    send_register(ip_lockout_peer, "challenge-blocked-by-ip", "bob", {});
    CHECK(receive_response(ip_lockout_peer).empty());
    send_register(ip_lockout_peer, "digest-blocked-by-ip", "bob", kBadDigest);
    CHECK(receive_response(ip_lockout_peer).empty());
    CHECK(transaction_dispatches == dispatches_before_locked_registers);

    send_register(other_peer, "challenge-from-unlocked-ip", "bob", {});
    CHECK(receive_response(other_peer).starts_with("SIP/2.0 401 "));

    stack.set_router(nullptr);
    manager.purge_scheduled();
}

} // namespace SbcEngine
