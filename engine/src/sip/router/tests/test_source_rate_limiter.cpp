#include "sip/router/source_rate_limiter.hpp"

#include <array>
#include <chrono>
#include <format>
#include <memory>
#include <optional>
#include <string_view>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/udp.hpp>

#include <catch2/catch_test_macros.hpp>

#include "sip/call/call_manager.hpp"
#include "sip/call/i_call_event_sink.hpp"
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
TEST_CASE("SIP ingress consumes requests that cannot be answered", "[sip][ingress]") {
    const PjsipConfig config{.bind_ip_ = "127.0.0.1", .sip_port_ = 0};
    PjsipStack stack;
    REQUIRE(stack.init(config));

    constexpr std::array<std::string_view, 6> kHeaders{
        "Via: SIP/2.0/UDP 127.0.0.1;branch=z9hG4bK-test\r\n",
        "From: <sip:alice@127.0.0.1>;tag=caller\r\n",
        "To: <sip:bob@127.0.0.1>\r\n",
        "Call-ID: missing-header-test\r\n",
        "CSeq: 1 OPTIONS\r\n",
        "Max-Forwards: 70\r\n",
    };
    constexpr unsigned kPoolSize = 4096;
    auto pool = std::unique_ptr<pj_pool_t, decltype(&pj_pool_release)>(
        pjsip_endpt_create_pool(stack.endpt(), "missing-header-test", kPoolSize, kPoolSize),
        &pj_pool_release);
    REQUIRE(pool != nullptr);

    for (const auto omitted : kHeaders) {
        CAPTURE(omitted);
        std::string wire = "OPTIONS sip:bob@127.0.0.1 SIP/2.0\r\n";
        for (const auto header : kHeaders) {
            if (header != omitted) {
                wire += header;
            }
        }
        wire += "Content-Length: 0\r\n\r\n";

        pjsip_rx_data request{};
        request.tp_info.pool = pool.get();
        REQUIRE(pjsip_parse_rdata(wire.data(), wire.size(), &request) != nullptr);
        CHECK(stack.ingress_handler().on_rx_request(&request) == PJ_TRUE);

        if (omitted.starts_with("Via:")) {
            request.msg_info.via = pjsip_via_hdr_create(pool.get());
            CHECK(stack.ingress_handler().on_rx_request(&request) == PJ_TRUE);
        }
    }
}

TEST_CASE("SIP ingress enforces the parsed request header limit", "[sip][ingress]") {
    const PjsipConfig config{.bind_ip_ = "127.0.0.1", .sip_port_ = 0};
    PjsipStack stack;
    REQUIRE(stack.init(config));

    constexpr unsigned kPoolSize = 4096;
    auto pool = std::unique_ptr<pj_pool_t, decltype(&pj_pool_release)>(
        pjsip_endpt_create_pool(stack.endpt(), "header-limit-test", kPoolSize, kPoolSize),
        &pj_pool_release);
    REQUIRE(pool != nullptr);

    std::string wire = "OPTIONS sip:bob@127.0.0.1 SIP/2.0\r\n"
                       "Via: SIP/2.0/UDP 127.0.0.1;branch=z9hG4bK-test\r\n"
                       "From: <sip:alice@127.0.0.1>;tag=caller\r\n"
                       "To: <sip:bob@127.0.0.1>\r\n"
                       "Call-ID: header-limit-test\r\n"
                       "CSeq: 1 OPTIONS\r\n"
                       "Max-Forwards: 70\r\n"
                       "Content-Length: 0\r\n";
    constexpr unsigned kBaseHeaderCount = 7;
    constexpr unsigned kHeaderLimit = 64;
    for (unsigned count = kBaseHeaderCount; count < kHeaderLimit; ++count) {
        wire += "X-Test: a\r\n";
    }

    auto at_limit = wire + "\r\n";
    pjsip_rx_data allowed{};
    allowed.tp_info.pool = pool.get();
    REQUIRE(pjsip_parse_rdata(at_limit.data(), at_limit.size(), &allowed) != nullptr);
    CHECK(stack.ingress_handler().on_rx_request(&allowed) == PJ_FALSE);

    wire += "X-Test: a\r\n\r\n";
    pjsip_rx_data over_limit{};
    over_limit.tp_info.pool = pool.get();
    REQUIRE(pjsip_parse_rdata(wire.data(), wire.size(), &over_limit) != nullptr);
    CHECK(stack.ingress_handler().on_rx_request(&over_limit) == PJ_TRUE);
}

TEST_CASE("SIP ingress rejects duplicate singleton headers and allows repeated Via", "[sip][ingress]") {
    const PjsipConfig config{.bind_ip_ = "127.0.0.1", .sip_port_ = 0};
    PjsipStack stack;
    REQUIRE(stack.init(config));

    constexpr unsigned kPoolSize = 4096;
    auto pool = std::unique_ptr<pj_pool_t, decltype(&pj_pool_release)>(
        pjsip_endpt_create_pool(stack.endpt(), "singleton-header-test", kPoolSize, kPoolSize),
        &pj_pool_release);
    REQUIRE(pool != nullptr);

    constexpr std::string_view kRequest = "OPTIONS sip:bob@127.0.0.1 SIP/2.0\r\n"
                                          "Via: SIP/2.0/UDP 127.0.0.1;branch=z9hG4bK-test\r\n"
                                          "From: <sip:alice@127.0.0.1>;tag=caller\r\n"
                                          "To: <sip:bob@127.0.0.1>\r\n"
                                          "Call-ID: singleton-header-test\r\n"
                                          "CSeq: 1 OPTIONS\r\n"
                                          "Max-Forwards: 70\r\n"
                                          "Subject: test\r\n"
                                          "Content-Length: 0\r\n";
    constexpr std::array kCases{
        std::pair{"i: other-id", PJ_TRUE},
        std::pair{"CSeq: 2 OPTIONS", PJ_TRUE},
        std::pair{"f: <sip:alice@127.0.0.1>;tag=other", PJ_TRUE},
        std::pair{"t: <sip:bob@127.0.0.1>", PJ_TRUE},
        std::pair{"Max-Forwards: 69", PJ_TRUE},
        std::pair{"s: other subject", PJ_TRUE},
        std::pair{"v: SIP/2.0/UDP 192.0.2.1;branch=z9hG4bK-proxy", PJ_FALSE},
    };
    for (const auto& [extra_header, expected] : kCases) {
        CAPTURE(extra_header);
        auto wire = std::format("{}{}\r\n\r\n", kRequest, extra_header);
        pjsip_rx_data request{};
        request.tp_info.pool = pool.get();
        REQUIRE(pjsip_parse_rdata(wire.data(), wire.size(), &request) != nullptr);
        CHECK(stack.ingress_handler().on_rx_request(&request) == expected);
    }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE("SIP ingress validates CSeq before transaction lookup", "[sip][ingress]") {
    const PjsipConfig config{.bind_ip_ = "127.0.0.1", .sip_port_ = 0};
    PjsipStack stack;
    REQUIRE(stack.init(config, {.exempt_cidrs = {"127.0.0.1/32"}}));

    constexpr unsigned kPoolSize = 4096;
    auto pool = std::unique_ptr<pj_pool_t, decltype(&pj_pool_release)>(
        pjsip_endpt_create_pool(stack.endpt(), "cseq-test", kPoolSize, kPoolSize),
        &pj_pool_release);
    REQUIRE(pool != nullptr);

    std::string wire = "INVITE sip:bob@127.0.0.1 SIP/2.0\r\n"
                       "Via: SIP/2.0/UDP 127.0.0.1;branch=z9hG4bK-cseq\r\n"
                       "From: <sip:alice@127.0.0.1>;tag=caller\r\n"
                       "To: <sip:bob@127.0.0.1>\r\n"
                       "Call-ID: cseq-test\r\n"
                       "CSeq: 2147483647 INVITE\r\n"
                       "Max-Forwards: 70\r\n"
                       "Content-Length: 0\r\n\r\n";

    pjsip_rx_data request{};
    request.tp_info.pool = pool.get();
    std::ranges::copy("127.0.0.1", std::data(request.pkt_info.src_name));
    REQUIRE(pjsip_parse_rdata(wire.data(), wire.size(), &request) != nullptr);
    auto* cseq = request.msg_info.cseq;
    REQUIRE(cseq != nullptr);

    // Building a transaction lookup key allocates from the receive pool.
    const auto before_lookup = pj_pool_get_used_size(pool.get());
    CHECK(stack.ingress_handler().on_rx_request(&request) == PJ_FALSE);
    REQUIRE(pj_pool_get_used_size(pool.get()) > before_lookup);

    const auto before_rejection = pj_pool_get_used_size(pool.get());
    pjsip_method_set(&cseq->method, PJSIP_OPTIONS_METHOD);
    CHECK(stack.ingress_handler().on_rx_request(&request) == PJ_TRUE);
    CHECK(pj_pool_get_used_size(pool.get()) == before_rejection);

    constexpr std::string_view kMaxSequence = "2147483647";
    auto overflow_wire = wire;
    overflow_wire.replace(overflow_wire.find(kMaxSequence), kMaxSequence.size(), "2147483648");
    pjsip_rx_data overflow{};
    overflow.tp_info.pool = pool.get();
    pj_list_init(&overflow.msg_info.parse_err);
    CHECK(pjsip_parse_rdata(overflow_wire.data(), overflow_wire.size(), &overflow) == nullptr);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE("SIP ingress rejections do not create transactions or calls", "[sip][ingress][rate-limiter]") {
    constexpr int kRetryAfter = 7;
    constexpr int kHardBurst = 3;
    const PjsipConfig config{.bind_ip_ = "127.0.0.1", .sip_port_ = 0};
    std::string observer_name = "mod-test-transaction-observer";
    pjsip_module transaction_observer{};
    PjsipStack stack;
    REQUIRE(stack.init(
        config,
        {.retry_after_s = kRetryAfter,
         .exempt_cidrs = {},
         .invite = {.burst_capacity = 1, .requests_per_second = 0.0, .hard_burst_capacity = kHardBurst}}));

    // NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) — PJSIP callback has no user-data slot
    static unsigned transaction_dispatches = 0;
    transaction_dispatches = 0;
    transaction_observer.name = pj_str(observer_name.data());
    transaction_observer.id = -1;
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
    MessageRouter router(&context, &manager, EngineStores{}, &registrar, io_context.get_executor());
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

    const auto send_request = [&](std::string_view call_id,
                                  std::string_view uri = "sip:bob@127.0.0.1",
                                  std::string_view max_forwards = "Max-Forwards: 70\r\n",
                                  std::string_view method = "INVITE") {
        constexpr std::string_view kOffer =
            "v=0\r\no=alice 1 1 IN IP4 127.0.0.1\r\ns=-\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n"
            "m=audio 4000 RTP/AVP 0\r\n";
        const auto request = std::format(
            "{} {} SIP/2.0\r\n"
            "Via: SIP/2.0/UDP 127.0.0.1:{};branch=z9hG4bK-{};rport\r\n"
            "From: <sip:alice@127.0.0.1>;tag=caller\r\n"
            "To: <sip:bob@127.0.0.1>\r\n"
            "Call-ID: {}\r\n"
            "CSeq: 1 {}\r\n"
            "Contact: <sip:alice@127.0.0.1:{}>\r\n"
            "{}"
            "Content-Type: application/sdp\r\nContent-Length: {}\r\n\r\n{}",
            method,
            uri,
            peer_port,
            call_id,
            call_id,
            method,
            peer_port,
            max_forwards,
            kOffer.size(),
            kOffer);
        REQUIRE(peer.send_to(boost::asio::buffer(request), {loopback, sip_port}) == request.size());
        const pj_time_val timeout{.sec = 0, .msec = 50};
        unsigned events = 0;
        REQUIRE(pjsip_endpt_handle_events2(stack.endpt(), &timeout, &events) == PJ_SUCCESS);
        REQUIRE(events > 0);
    };

    const auto receive_response = [&] {
        std::array<char, PJSIP_MAX_PKT_LEN> packet{};
        boost::asio::ip::udp::endpoint sender;
        boost::system::error_code error;
        const auto size = peer.receive_from(boost::asio::buffer(packet), sender, 0, error);
        if (error == boost::asio::error::would_block || error == boost::asio::error::try_again) {
            return std::string{};
        }
        REQUIRE(!error);
        return std::string(packet.data(), size);
    };

    send_request("missing-max-forwards", "sip:bob@127.0.0.1", "");
    CHECK(receive_response().starts_with("SIP/2.0 400 "));
    send_request("malformed-uri", "sip:bob@[2001:::1]");
    CHECK(receive_response().starts_with("SIP/2.0 400 "));
    send_request("unsupported-uri", "tel:+15550100");
    CHECK(receive_response().starts_with("SIP/2.0 416 "));
    constexpr std::string_view kExhaustedHops = "Max-Forwards: 0\r\n";
    send_request("exhausted-invite", "sip:bob@127.0.0.1", kExhaustedHops);
    CHECK(receive_response().starts_with("SIP/2.0 483 Too Many Hops"));
    CHECK(transaction_dispatches == 0);
    CHECK(pjsip_tsx_layer_get_tsx_count() == 0);
    CHECK(calls.started_ == 0);

    send_request("admitted", "sip:bob@127.0.0.1", "Max-Forwards: 1\r\n");
    REQUIRE(calls.started_ == 1);
    const auto transaction_count = pjsip_tsx_layer_get_tsx_count();
    REQUIRE(transaction_count > 0);
    REQUIRE(receive_response().starts_with("SIP/2.0 100 "));
    REQUIRE(!receive_response().empty());

    send_request("admitted", "sip:bob@127.0.0.1", "Max-Forwards: 1\r\n");
    REQUIRE(!receive_response().empty());
    REQUIRE(transaction_dispatches == 2);
    for (const auto* call_id : {"throttled-first", "throttled-second"}) {
        send_request(call_id);
        const auto response = receive_response();
        CHECK(response.starts_with("SIP/2.0 503 "));
        CHECK(response.contains(std::format("Retry-After: {}\r\n", kRetryAfter)));
        CHECK(pjsip_tsx_layer_get_tsx_count() == transaction_count);
        CHECK(calls.started_ == 1);
        CHECK(transaction_dispatches == 2);
    }

    send_request("dropped");
    CHECK(receive_response().empty());
    CHECK(pjsip_tsx_layer_get_tsx_count() == transaction_count);
    CHECK(calls.started_ == 1);
    CHECK(transaction_dispatches == 2);

    send_request("exhausted-options", "sip:bob@127.0.0.1", kExhaustedHops, "OPTIONS");
    CHECK(receive_response().starts_with("SIP/2.0 200 OK"));
    CHECK(pjsip_tsx_layer_get_tsx_count() == transaction_count);
    CHECK(calls.started_ == 1);

    stack.set_router(nullptr);
    manager.purge_scheduled();
}

} // namespace SbcEngine
