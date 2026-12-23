#include "sip/ingress/source_rate_limiter.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <memory>
#include <optional>
#include <string_view>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/udp.hpp>

#include <catch2/catch_test_macros.hpp>
#include <spdlog/sinks/ringbuffer_sink.h>

#include "core/utils/log.hpp"
#include "sip/call/call_manager.hpp"
#include "recording_call_event_sink.hpp"
#include "sip/ingress/sip_request_validation.hpp"
#include "sip/registrar/users_store.hpp"
#include "sip/route_table/routes_store.hpp"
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

constexpr std::string_view kBadDigest =
    "Authorization: Digest username=\"bob\", realm=\"127.0.0.1\", nonce=\"test\", uri=\"sip:127.0.0.1\", "
    "response=\"00000000000000000000000000000000\", algorithm=MD5\r\n";

struct IngressTest {
    static constexpr int kRetryAfter = 7;
    static constexpr int kHardBurst = 3;
    static constexpr std::string_view kOffer =
        "v=0\r\no=alice 1 1 IN IP4 127.0.0.1\r\ns=-\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n"
        "m=audio 4000 RTP/AVP 0\r\n";

    IngressTest()
        : peer_(io_context_, {boost::asio::ip::address_v4::loopback(), 0}) {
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
        router_.emplace(&context_, &manager_, stores, &registrar_, io_context_.get_executor());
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

    void configure_capacity(int limit, const boost::asio::ip::udp::socket& destination) {
        manager_.set_max_concurrent_calls(limit);
        REQUIRE(media_.init());
        context_.pjmedia_endpoint_ = &media_;
        REQUIRE(routes_.set_snapshot(
            {.schema_version = 2,
             .table_id = "capacity-test",
             .version = 1,
             .routes = {
                 {.id = "test-route",
                  .match = {.dest_pattern = "123", .source_cidr = {}, .source_user = std::nullopt},
                  .action = Protocols::SipRouteAction::kRoute,
                  .targets = {
                      {.kind = Protocols::SipRouteTargetKind::kSip,
                       .address = "127.0.0.1",
                       .port = destination.local_endpoint().port(),
                       .codec = std::nullopt}}}}}));
    }

    [[nodiscard]] std::size_t concurrent_calls() const { return manager_.concurrent_call_count(); }
    void disable_call_events() { context_.call_events_ = nullptr; }

    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
    static std::string_view header_value(std::string_view message, std::string_view name) {
        const auto prefix = std::format("\r\n{}: ", name);
        const auto position = message.find(prefix);
        REQUIRE(position != std::string_view::npos);
        const auto start = position + prefix.size();
        return message.substr(start, message.find("\r\n", start) - start);
    }

    void answer_invite(boost::asio::ip::udp::socket& sender, std::string_view invite, bool accept) {
        const auto offer = accept ? kOffer : std::string_view{};
        send_request(
            sender,
            std::format(
                "SIP/2.0 {}\r\nVia: {}\r\nFrom: {}\r\nTo: {};tag=destination\r\n"
                "Call-ID: {}\r\nCSeq: {}\r\nContact: <sip:bob@127.0.0.1:{}>\r\n"
                "Content-Type: application/sdp\r\nContent-Length: {}\r\n\r\n{}",
                accept ? "200 OK" : "486 Busy Here",
                header_value(invite, "Via"),
                header_value(invite, "From"),
                header_value(invite, "To"),
                header_value(invite, "Call-ID"),
                header_value(invite, "CSeq"),
                sender.local_endpoint().port(),
                offer.size(),
                offer));
    }

    void send_dialog_request(
        boost::asio::ip::udp::socket& sender,
        std::string_view response,
        std::string_view method,
        int cseq,
        std::string_view offer = {}) {
        const auto source = sender.local_endpoint();
        send_request(
            sender,
            std::format(
                "{} sip:sbc@127.0.0.1:{} SIP/2.0\r\nVia: SIP/2.0/UDP {}:{};branch=z9hG4bK-dialog-{}-{};rport\r\n"
                "From: {}\r\nTo: {}\r\nCall-ID: {}\r\nCSeq: {} {}\r\nMax-Forwards: 70\r\n"
                "Contact: <sip:alice@{}:{}>\r\nContent-Type: application/sdp\r\nContent-Length: {}\r\n\r\n{}",
                method,
                sip_port_,
                source.address().to_string(),
                source.port(),
                method,
                cseq,
                header_value(response, "From"),
                header_value(response, "To"),
                header_value(response, "Call-ID"),
                cseq,
                method,
                source.address().to_string(),
                source.port(),
                offer.size(),
                offer));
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

private:
    std::string observer_name_ = "mod-test-transaction-observer";
    pjsip_module transaction_observer_{};
    PjsipStack stack_;
    PjContext context_{};
    PjmediaEndpoint media_;
    CallManager manager_;
    RegistrarConfig registrar_{};
    UsersStore users_;
    RoutesStore routes_;
    std::optional<MessageRouter> router_;
    unsigned short sip_port_ = 0;
};

struct CallCapacityTest : IngressTest {
    static constexpr std::string_view kUri = "sip:123@127.0.0.1";
    static constexpr int kCapacity = 2;

    CallCapacityTest()
        : caller_(io_context_, {boost::asio::ip::make_address_v4("127.0.0.3"), 0})
        , destination_(io_context_, {boost::asio::ip::address_v4::loopback(), 0}) {
        caller_.non_blocking(true);
        destination_.non_blocking(true);
        configure_capacity(kCapacity, destination_);
    }

    std::string admit_call(std::string_view call_id) {
        const auto before = concurrent_calls();
        send_invite_from(caller_, call_id, kUri);
        REQUIRE(receive_response(caller_).starts_with("SIP/2.0 100 "));
        auto invite = receive_response(destination_);
        REQUIRE(invite.starts_with("INVITE "));
        REQUIRE(concurrent_calls() == before + 1);
        return invite;
    }

    std::string establish_dialog(std::string_view invite) {
        answer_invite(destination_, invite, true);
        REQUIRE(receive_response(destination_).starts_with("ACK "));
        auto answer = receive_response(caller_);
        REQUIRE(answer.starts_with("SIP/2.0 200 "));
        send_dialog_request(caller_, answer, "ACK", 1);
        return answer;
    }

    boost::asio::ip::udp::socket caller_;
    boost::asio::ip::udp::socket destination_;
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

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE("Source rate limiter caps each method independently", "[sip][rate-limiter]") {
    auto config = kLimits;
    config.max_sources_per_method_ = 1;
    config.exempt_cidrs_ = {"192.0.2.0/24"};
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(config, [&now] { return now; });
    const boost::asio::ip::address tracked = boost::asio::ip::address_v4::loopback();
    const boost::asio::ip::address newcomer = boost::asio::ip::address_v6::loopback();
    const auto other = boost::asio::ip::make_address("198.51.100.1");

    REQUIRE(limiter.decide(tracked, kInvite) == kAllow);
    REQUIRE(limiter.decide(newcomer, kInvite) == kAllow);
    REQUIRE(limiter.decide(other, kInvite) == kAllow);
    REQUIRE(limiter.decide(tracked, kInvite) == kThrottle);
    REQUIRE(limiter.decide(tracked, kInvite) == kDrop);
    REQUIRE(limiter.decide(boost::asio::ip::make_address("192.0.2.1"), kInvite) == kAllow);
    REQUIRE(limiter.decide(newcomer, kRegistration) == kAllow);
    REQUIRE(limiter.decide(tracked, kRegistration) == kAllow);
    REQUIRE(limiter.decide(other, kRegistration) == kAllow);
    REQUIRE(limiter.decide(tracked, kRegistration) == kAllow);
    now += 250ms;
    REQUIRE(limiter.decide(other, kInvite) == kDrop);
    now += 250ms;
    REQUIRE(limiter.decide(other, kInvite) == kAllow);
    REQUIRE(limiter.decide(newcomer, kInvite) == kAllow);
    REQUIRE(limiter.decide(other, kRegistration) == kAllow);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE("Source rate limiter throttles capacity sweeps and reclaims idle buckets", "[sip][rate-limiter]") {
    auto config = kLimits;
    config.max_sources_per_method_ = 1;
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(config, [&now] { return now; });
    const boost::asio::ip::address tracked = boost::asio::ip::address_v4::loopback();
    const boost::asio::ip::address untracked = boost::asio::ip::address_v6::loopback();

    REQUIRE(limiter.decide(tracked, kRegistration) == kAllow);
    now += 500ms;
    REQUIRE(limiter.decide(tracked, kInvite) == kAllow);

    now += 10min - 500ms;
    constexpr int kOverflowSlots = 10;
    for (int host = 1; host <= kOverflowSlots; ++host) {
        const auto source = boost::asio::ip::make_address(std::format("192.0.2.{}", host));
        REQUIRE(limiter.decide(source, kInvite) == kAllow);
    }

    now += 999ms;
    REQUIRE(limiter.decide(untracked, kInvite) == kDrop);
    now += 1ms;
    REQUIRE(limiter.decide(untracked, kInvite) == kAllow);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE("Source rate limiter promotes active overflow buckets without resetting tokens", "[sip][rate-limiter]") {
    auto config = kLimits;
    config.max_sources_per_method_ = 1;
    config.invite_.hard_burst_capacity_ = 3;
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(config, [&now] { return now; });
    const auto idle = boost::asio::ip::make_address("192.0.2.1");
    const auto active = boost::asio::ip::make_address("192.0.2.2");

    REQUIRE(limiter.decide(active, kRegistration) == kAllow);
    now += 250ms;
    REQUIRE(limiter.decide(idle, kInvite) == kAllow);
    REQUIRE(limiter.decide(active, kInvite) == kAllow);
    now += 10min - 250ms;
    REQUIRE(limiter.decide(active, kInvite) == kAllow);
    REQUIRE(limiter.decide(active, kInvite) == kDrop);

    now += 750ms;
    REQUIRE(limiter.decide(active, kInvite) == kAllow);
    REQUIRE(limiter.decide(active, kInvite) == kDrop);

    now += 250ms;
    REQUIRE(limiter.decide(active, kInvite) == kThrottle);
    REQUIRE(limiter.decide(active, kInvite) == kDrop);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE("Source rate limiter reclaims idle overflow buckets without promoting active ones", "[sip][rate-limiter]") {
    auto config = kLimits;
    config.max_sources_per_method_ = 1;
    config.invite_.hard_burst_capacity_ = 2;
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(config, [&now] { return now; });
    const auto regular = boost::asio::ip::make_address("192.0.2.1");
    const auto idle_overflow = boost::asio::ip::make_address("192.0.2.2");
    const auto newcomer = boost::asio::ip::make_address("192.0.2.12");
    constexpr std::size_t kActiveOverflowCount = 9;
    std::array<boost::asio::ip::address, kActiveOverflowCount> active_overflow;

    REQUIRE(limiter.decide(regular, kInvite) == kAllow);
    REQUIRE(limiter.decide(idle_overflow, kInvite) == kAllow);
    for (std::size_t index = 0; index < active_overflow.size(); ++index) {
        auto& source = active_overflow.at(index);
        source = boost::asio::ip::make_address(std::format("192.0.2.{}", index + 3));
        REQUIRE(limiter.decide(source, kInvite) == kAllow);
    }

    now += 10min - 1s;
    REQUIRE(limiter.decide(regular, kInvite) == kAllow);
    for (const auto& source : active_overflow) {
        REQUIRE(limiter.decide(source, kInvite) == kAllow);
    }
    REQUIRE(limiter.decide(newcomer, kInvite) == kDrop);

    now += 1s;
    REQUIRE(limiter.decide(newcomer, kInvite) == kAllow);
    for (const auto& source : active_overflow) {
        REQUIRE(limiter.decide(source, kInvite) == kAllow);
        REQUIRE(limiter.decide(source, kInvite) == kDrop);
    }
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
    REQUIRE(limiter.decide(newcomer, kInvite) == kAllow);
    now += 10min;
    REQUIRE(limiter.decide(newcomer, kInvite) == kDrop);
    now += 20min;
    REQUIRE(limiter.decide(newcomer, kInvite) == kAllow);
    REQUIRE(limiter.decide(newcomer, kInvite) == kDrop);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE("Source rate limiter keeps independent overflow budgets", "[sip][rate-limiter]") {
    auto config = kLimits;
    config.max_sources_per_method_ = 1;
    auto now = std::chrono::steady_clock::time_point{};
    SourceRateLimiter limiter(config, [&now] { return now; });
    const auto tracked = boost::asio::ip::make_address("192.0.2.1");
    const auto newcomer = boost::asio::ip::make_address("192.0.2.2");

    REQUIRE(limiter.decide(tracked, kRegistration) == kAllow);
    REQUIRE(limiter.decide(newcomer, kRegistration) == kAllow);
    REQUIRE(limiter.decide(newcomer, kRegistration) == kAllow);
    REQUIRE(limiter.decide(newcomer, kRegistration) == kDrop);

    constexpr int kLastOverflowHost = 11;
    for (int host = 3; host <= kLastOverflowHost; ++host) {
        const auto source = boost::asio::ip::make_address(std::format("192.0.2.{}", host));
        REQUIRE(limiter.decide(source, kRegistration) == kAllow);
    }
    const auto untracked = boost::asio::ip::make_address("192.0.2.12");
    REQUIRE(limiter.decide(untracked, kRegistration) == kDrop);

    now += 1s;
    REQUIRE(limiter.decide(newcomer, kRegistration) == kAllow);
    REQUIRE(limiter.decide(untracked, kRegistration) == kDrop);

    now += 10min;
    REQUIRE(limiter.decide(tracked, kRegistration) == kAllow);
    REQUIRE(limiter.decide(tracked, kRegistration) == kAllow);
    REQUIRE(limiter.decide(tracked, kRegistration) == kThrottle);
    REQUIRE(limiter.decide(untracked, kRegistration) == kAllow);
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
        pj_list_init(&request.msg_info.parse_err);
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
    pj_list_init(&allowed.msg_info.parse_err);
    REQUIRE(pjsip_parse_rdata(at_limit.data(), at_limit.size(), &allowed) != nullptr);
    CHECK(stack.ingress_handler().on_rx_request(&allowed) == PJ_FALSE);

    wire += "X-Test: a\r\n\r\n";
    pjsip_rx_data over_limit{};
    over_limit.tp_info.pool = pool.get();
    pj_list_init(&over_limit.msg_info.parse_err);
    REQUIRE(pjsip_parse_rdata(wire.data(), wire.size(), &over_limit) != nullptr);
    CHECK(stack.ingress_handler().on_rx_request(&over_limit) == PJ_TRUE);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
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
        std::pair{"i: other-id", "Call-ID"},
        std::pair{"CSeq: 2 OPTIONS", "CSeq"},
        std::pair{"f: <sip:alice@127.0.0.1>;tag=other", "From"},
        std::pair{"t: <sip:bob@127.0.0.1>", "To"},
        std::pair{"Max-Forwards: 69", "Max-Forwards"},
        std::pair{"s: other subject", "Subject"},
        std::pair{"Subject: other subject", "Subject"},
        std::pair{"l: 0", "Content-Length"},
        std::pair{"v: SIP/2.0/UDP 192.0.2.1;branch=z9hG4bK-proxy", ""},
    };
    for (const auto& [extra_header, duplicate_name] : kCases) {
        CAPTURE(extra_header);
        auto wire = std::format("{}{}\r\n\r\n", kRequest, extra_header);
        pjsip_rx_data request{};
        request.tp_info.pool = pool.get();
        pj_list_init(&request.msg_info.parse_err);
        REQUIRE(pjsip_parse_rdata(wire.data(), wire.size(), &request) != nullptr);
        const auto duplicate = std::string_view{duplicate_name};
        const auto result = validate_singleton_headers(&request);
        REQUIRE(result.has_value() == duplicate.empty());
        if (!result) {
            CHECK(result.error().code_ == PJSIP_SC_NULL);
            CHECK(result.error().message_ == std::format("Dropping SIP request with duplicate {} header", duplicate));
        }
        CHECK(stack.ingress_handler().on_rx_request(&request) == (duplicate.empty() ? PJ_FALSE : PJ_TRUE));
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
    pj_list_init(&request.msg_info.parse_err);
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
    REQUIRE(pjsip_parse_rdata(overflow_wire.data(), overflow_wire.size(), &overflow) != nullptr);
    CHECK(overflow.msg_info.cseq == nullptr);
    const auto overflow_error = validate_parse_errors(&overflow);
    REQUIRE_FALSE(overflow_error.has_value());
    CHECK(overflow_error.error().message_.contains("in header 'CSeq' at line 6, column"));
    CHECK(stack.ingress_handler().on_rx_request(&overflow) == PJ_TRUE);

    auto malformed_wire = wire;
    malformed_wire.insert(malformed_wire.find("Content-Length:"), "Expires: invalid\r\n");
    pjsip_rx_data malformed{};
    malformed.tp_info.pool = pool.get();
    pj_list_init(&malformed.msg_info.parse_err);
    REQUIRE(pjsip_parse_rdata(malformed_wire.data(), malformed_wire.size(), &malformed) != nullptr);
    const auto malformed_error = validate_parse_errors(&malformed);
    REQUIRE_FALSE(malformed_error.has_value());
    CHECK(malformed_error.error().code_ == PJSIP_SC_BAD_REQUEST);
    CHECK(malformed_error.error().message_.contains("in header 'Expires' at line 8, column"));
    CHECK(stack.ingress_handler().on_rx_request(&malformed) == PJ_TRUE);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE_METHOD(IngressTest, "SIP ingress enforces the inbound message byte limit", "[sip][ingress]") {
    constexpr std::size_t kLimit = 1500;
    const auto logger = Log::sip();
    constexpr std::size_t kLogCapacity = 8;
    const auto sink = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(kLogCapacity);
    logger->sinks().push_back(sink);
    const auto detach_sink = [&logger](spdlog::sinks::sink*) { logger->sinks().pop_back(); };
    const std::unique_ptr<spdlog::sinks::sink, decltype(detach_sink)> sink_guard(sink.get(), detach_sink);

    const auto prefix = std::format(
        "OPTIONS sip:bob@127.0.0.1 SIP/2.0\r\n"
        "Via: SIP/2.0/UDP 127.0.0.1:{};branch=z9hG4bK-size;rport\r\n"
        "From: <sip:alice@127.0.0.1>;tag=caller\r\n"
        "To: <sip:bob@127.0.0.1>\r\n"
        "Call-ID: size-test\r\n"
        "CSeq: 1 OPTIONS\r\n"
        "Max-Forwards: 70\r\n"
        "Content-Length: 0\r\nX-Padding: ",
        peer_.local_endpoint().port());
    const auto make_message = [&](std::size_t size) {
        return prefix + std::string(size - prefix.size() - 4, 'a') + "\r\n\r\n";
    };
    send_request(peer_, make_message(kLimit + 1));
    CHECK(transaction_dispatches_ == 0);
    CHECK(pjsip_tsx_layer_get_tsx_count() == 0);
    CHECK(receive_response(peer_).empty());
    const auto logs = sink->last_formatted();
    REQUIRE(logs.size() == 1);
    CHECK(logs.back().contains("exceeding the 1500-byte limit (1501 bytes)"));

    send_request(peer_, make_message(kLimit - 1));
    send_request(peer_, make_message(kLimit));
    CHECK(transaction_dispatches_ == 2);
    CHECK(receive_response(peer_).starts_with("SIP/2.0 200 OK"));
    CHECK(receive_response(peer_).starts_with("SIP/2.0 200 OK"));
}

TEST_CASE_METHOD(IngressTest, "Oversized INVITE is dropped before transaction dispatch", "[sip][ingress]") {
    constexpr std::size_t kPaddingBytes = 1500;
    const auto headers = "Max-Forwards: 70\r\nX-Padding: " + std::string(kPaddingBytes, 'a') + "\r\n";
    send_invite("oversized", "sip:bob@127.0.0.1", headers);
    CHECK(receive_response(peer_).empty());
    CHECK(transaction_dispatches_ == 0);
    CHECK(pjsip_tsx_layer_get_tsx_count() == 0);
    CHECK(calls_.started_count() == 0);

    send_invite("normal");
    CHECK(transaction_dispatches_ == 1);
    CHECK(calls_.started_count() == 1);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE_METHOD(IngressTest, "SIP ingress bounds rejection logging and reports counts", "[sip][ingress]") {
    REQUIRE(pj_log_get_level() == 0);
    const auto logger = Log::sip();
    constexpr std::size_t kLogCapacity = 8;
    const auto sink = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(kLogCapacity);
    logger->sinks().push_back(sink);
    const auto detach_sink = [&logger](spdlog::sinks::sink*) { logger->sinks().pop_back(); };
    const std::unique_ptr<spdlog::sinks::sink, decltype(detach_sink)> sink_guard(sink.get(), detach_sink);

    const std::string headers = "From: <sip:alice@127.0.0.1>;tag=caller\r\n"
                                "To: <sip:bob@127.0.0.1>\r\n"
                                "Call-ID: malformed-test\r\n"
                                "CSeq: 1 OPTIONS\r\n"
                                "Content-Length: 0\r\n\r\n";
    send_request(peer_, "\r\nOPTIONS sip:bob@127.0.0.1 SIP/2.0\r\n" + headers);
    send_request(peer_, "Invalid SIP start line\r\n" + headers);

    constexpr int kFloodCount = 20;
    for (int attempt = 0; attempt < kFloodCount; ++attempt) {
        send_request(peer_, "Invalid SIP start line\r\n" + headers);
        send_invite("invalid", "sip:bob@127.0.0.1", "");
        CHECK(receive_response(peer_).starts_with("SIP/2.0 400 "));
    }

    const auto now = std::chrono::steady_clock::now();
    poll_ingress_logs(now);
    const auto logs = sink->last_formatted();
    REQUIRE(logs.size() == 2);
    CHECK(logs.at(0).contains("Missing required header(s)"));
    CHECK(logs.at(1).contains("missing Max-Forwards"));
    CHECK(transaction_dispatches_ == 0);
    CHECK(receive_response(peer_).empty());

    const auto next_window = now + 1min;
    poll_ingress_logs(next_window);
    REQUIRE(sink->last_formatted().size() == 3);
    CHECK(sink->last_formatted().back().contains("validation=20, parser=22, failed responses=0"));

    poll_ingress_logs(next_window + 1min);
    CHECK(sink->last_formatted().size() == 3);
    send_request(peer_, "Invalid SIP start line\r\n" + headers);
    REQUIRE(sink->last_formatted().size() == 4);
    CHECK(sink->last_formatted().back().contains("Invalid message/syntax error"));
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE_METHOD(IngressTest, "SIP ingress rejects recovered parser errors", "[sip][ingress]") {
    const auto logger = Log::sip();
    constexpr std::size_t kLogCapacity = 8;
    const auto sink = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(kLogCapacity);
    logger->sinks().push_back(sink);
    const auto detach_sink = [&logger](spdlog::sinks::sink*) { logger->sinks().pop_back(); };
    const std::unique_ptr<spdlog::sinks::sink, decltype(detach_sink)> sink_guard(sink.get(), detach_sink);

    send_invite("malformed-duplicate", "sip:bob@127.0.0.1", "Max-Forwards: 70\r\nMax-Forwards: invalid\r\n", "OPTIONS");
    CHECK(receive_response(peer_).empty());
    send_invite("malformed-expires", "sip:bob@127.0.0.1", "Max-Forwards: 70\r\nExpires: invalid\r\n", "OPTIONS");
    CHECK(receive_response(peer_).empty());
    CHECK(transaction_dispatches_ == 0);
    const auto logs = sink->last_formatted();
    REQUIRE(logs.size() == 1);
    CHECK(logs.back().contains("Invalid message/syntax error"));

    send_invite("valid-expires", "sip:bob@127.0.0.1", "Max-Forwards: 70\r\nExpires: 120\r\n", "OPTIONS");
    CHECK(receive_response(peer_).starts_with("SIP/2.0 200 OK"));
    CHECK(transaction_dispatches_ == 1);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE_METHOD(IngressTest, "SIP ingress validates Max-Forwards without integer overflow", "[sip][ingress]") {
    for (const auto* value : {"256", "4294967296", "4294967297", "18446744073709551617"}) {
        CAPTURE(value);
        send_invite(value, "sip:bob@127.0.0.1", std::format("Max-Forwards: {}\r\n", value), "OPTIONS");
        CHECK(receive_response(peer_).starts_with("SIP/2.0 400 "));
    }
    CHECK(transaction_dispatches_ == 0);

    for (const auto* value : {"0", "1", "255", "000000000000000000000255"}) {
        CAPTURE(value);
        send_invite(value, "sip:bob@127.0.0.1", std::format("Max-Forwards: {}\r\n", value), "OPTIONS");
        CHECK(receive_response(peer_).starts_with("SIP/2.0 200 OK"));
    }
    CHECK(transaction_dispatches_ == 4);

    send_invite("folded-overflow", "sip:bob@127.0.0.1", "mAx-FoRwArDs :\r\n\t4294967296\r\n", "OPTIONS");
    CHECK(receive_response(peer_).starts_with("SIP/2.0 400 "));
    send_invite("folded-valid", "sip:bob@127.0.0.1", "mAx-FoRwArDs :\r\n\t255\r\n", "OPTIONS");
    CHECK(receive_response(peer_).starts_with("SIP/2.0 200 OK"));
    CHECK(transaction_dispatches_ == 5);
}

TEST_CASE_METHOD(IngressTest, "SIP ingress validates Request-URI host syntax", "[sip][ingress]") {
    unsigned sequence = 0;
    for (const auto* uri : {
             "sip:bob@example..com",
             "sip:bob@-bad.example",
             "sip:bob@bad-.example",
             "sip:bob@bad_example.com",
             "sip:bob@.example.com",
             "sip:bob@example.com..",
             "sip:bob@example.123",
             "sip:bob@example.1com",
             "sip:bob@123",
             "sip:bob@.",
             "sip:bob@999.0.0.1",
             "sip:bob@[2001:::1]",
             "sips:bob@bad_example.com",
         }) {
        CAPTURE(uri);
        send_invite(std::format("host-{}", ++sequence), uri, "Max-Forwards: 70\r\n", "OPTIONS");
        CHECK(receive_response(peer_).starts_with("SIP/2.0 400 "));
    }
    CHECK(transaction_dispatches_ == 0);

    constexpr std::array kValidUris{
        "sip:bob@example.com",
        "sip:bob@localhost",
        "sip:bob@3.example",
        "sip:bob@A-b.Example9.",
        "sip:bob@a",
        "sip:bob@127.0.0.1",
        "sip:bob@[2001:db8::1]",
        "sip:bob@[::ffff:192.0.2.1]",
        "sips:bob@example.com",
    };
    for (const auto* uri : kValidUris) {
        CAPTURE(uri);
        send_invite(std::format("host-{}", ++sequence), uri, "Max-Forwards: 70\r\n", "OPTIONS");
        CHECK(receive_response(peer_).starts_with("SIP/2.0 200 OK"));
    }
    CHECK(transaction_dispatches_ == kValidUris.size());
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE_METHOD(
    IngressTest,
    "SIP ingress rejections do not create transactions or calls",
    "[sip][ingress][rate-limiter]") {
    send_invite("missing-max-forwards", "sip:bob@127.0.0.1", "");
    CHECK(receive_response(peer_).starts_with("SIP/2.0 400 "));
    send_invite("malformed-uri", "sip:bob@[2001:::1]");
    CHECK(receive_response(peer_).starts_with("SIP/2.0 400 "));
    send_invite("unsupported-uri", "tel:+15550100");
    CHECK(receive_response(peer_).starts_with("SIP/2.0 416 "));
    constexpr std::string_view kExhaustedHops = "Max-Forwards: 0\r\n";
    send_invite("exhausted-invite", "sip:bob@127.0.0.1", kExhaustedHops);
    CHECK(receive_response(peer_).starts_with("SIP/2.0 483 Too Many Hops"));
    CHECK(transaction_dispatches_ == 0);
    CHECK(pjsip_tsx_layer_get_tsx_count() == 0);
    CHECK(calls_.started_count() == 0);

    send_invite("admitted", "sip:bob@127.0.0.1", "Max-Forwards: 1\r\n");
    REQUIRE(calls_.started_count() == 1);

    const auto transaction_count = pjsip_tsx_layer_get_tsx_count();
    REQUIRE(transaction_count > 0);
    REQUIRE(receive_response(peer_).starts_with("SIP/2.0 100 "));
    REQUIRE(!receive_response(peer_).empty());

    send_invite("admitted", "sip:bob@127.0.0.1", "Max-Forwards: 1\r\n");
    REQUIRE(!receive_response(peer_).empty());
    REQUIRE(transaction_dispatches_ == 2);
    for (const auto* call_id : {"throttled-first", "throttled-second"}) {
        send_invite(call_id);
        const auto response = receive_response(peer_);

        CHECK(response.starts_with("SIP/2.0 503 "));
        CHECK(response.contains(std::format("Retry-After: {}\r\n", kRetryAfter)));
        CHECK(pjsip_tsx_layer_get_tsx_count() == transaction_count);
        CHECK(calls_.started_count() == 1);
        CHECK(transaction_dispatches_ == 2);
    }

    send_invite("dropped");
    CHECK(receive_response(peer_).empty());

    CHECK(pjsip_tsx_layer_get_tsx_count() == transaction_count);
    CHECK(calls_.started_count() == 1);
    CHECK(transaction_dispatches_ == 2);
    send_invite("exhausted-options", "sip:bob@127.0.0.1", kExhaustedHops, "OPTIONS");
    CHECK(receive_response(peer_).starts_with("SIP/2.0 200 OK"));
    CHECK(pjsip_tsx_layer_get_tsx_count() == transaction_count);
    CHECK(calls_.started_count() == 1);
}

TEST_CASE_METHOD(CallCapacityTest, "Initial INVITEs enforce global call capacity", "[sip][capacity]") {
    admit_call("first");
    admit_call("second");
    REQUIRE(concurrent_calls() == kCapacity);

    const auto transaction_count = pjsip_tsx_layer_get_tsx_count();
    send_invite_from(caller_, "rejected", kUri);
    CHECK(receive_response(caller_).starts_with("SIP/2.0 503 "));
    CHECK(pjsip_tsx_layer_get_tsx_count() == transaction_count + 1);
    CHECK(concurrent_calls() == kCapacity);

    send_invite("other-source", kUri);
    CHECK(receive_response(peer_).starts_with("SIP/2.0 503 "));
    send_invite_from(caller_, "invalid", kUri, "Max-Forwards: 70\r\n", "INVITE", false);
    CHECK(receive_response(caller_).starts_with("SIP/2.0 400 "));
    CHECK(concurrent_calls() == kCapacity);
    CHECK(calls_.started_count() == 4);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE_METHOD(CallCapacityTest, "Capacity rejections generate call history events", "[sip][capacity]") {
    admit_call("first");
    admit_call("second");
    REQUIRE(calls_.lifecycle_.size() == 2);

    const auto before_rejection =
        std::format("{:%FT%TZ}", std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now()));
    send_invite_from(caller_, "rejected", kUri);
    REQUIRE(receive_response(caller_).starts_with("SIP/2.0 503 "));

    CHECK(calls_.started_count() == 3);
    REQUIRE(calls_.lifecycle_.size() == 4);
    REQUIRE(std::holds_alternative<Protocols::CallStarted>(calls_.lifecycle_.at(2)));
    REQUIRE(std::holds_alternative<Protocols::CallTerminated>(calls_.lifecycle_.at(3)));
    const auto& started = std::get<Protocols::CallStarted>(calls_.lifecycle_.at(2));
    const auto& terminated = std::get<Protocols::CallTerminated>(calls_.lifecycle_.at(3));
    CHECK(started.sip_call_id == "rejected");
    CHECK(started.caller == "<sip:alice@127.0.0.1>");
    CHECK(started.callee == kUri);
    CHECK(started.started_at >= before_rejection);
    CHECK(started.started_at.ends_with('Z'));
    CHECK(terminated.sip_call_id == started.sip_call_id);
    CHECK(terminated.status == "Failed");
    CHECK(terminated.failure_reason == "call-cap-exceeded");
    CHECK(terminated.ended_at >= started.started_at);
    CHECK(terminated.ended_at.ends_with('Z'));
    CHECK_FALSE(terminated.duration_seconds.has_value());
    CHECK(calls_.updates_.empty());
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE_METHOD(CallCapacityTest, "INVITE retransmissions preserve admission decisions", "[sip][capacity]") {
    admit_call("first");
    const auto second_invite = admit_call("second");

    send_invite_from(caller_, "first", kUri);
    CHECK(receive_response(caller_).starts_with("SIP/2.0 100 "));
    CHECK(concurrent_calls() == kCapacity);
    CHECK(calls_.started_count() == 2);

    const auto transaction_count = pjsip_tsx_layer_get_tsx_count();
    send_invite_from(caller_, "rejected", kUri);
    const auto rejection = receive_response(caller_);
    REQUIRE(rejection.starts_with("SIP/2.0 503 "));
    REQUIRE(pjsip_tsx_layer_get_tsx_count() == transaction_count + 1);
    REQUIRE(calls_.lifecycle_.size() == 4);

    send_invite_from(caller_, "rejected", kUri);
    CHECK(receive_response(caller_) == rejection);
    CHECK(pjsip_tsx_layer_get_tsx_count() == transaction_count + 1);
    CHECK(concurrent_calls() == kCapacity);
    CHECK(calls_.lifecycle_.size() == 4);

    answer_invite(destination_, second_invite, false);
    REQUIRE(receive_response(destination_).starts_with("ACK "));
    REQUIRE(receive_response(caller_).starts_with("SIP/2.0 486 "));
    REQUIRE(concurrent_calls() == 1);

    const auto event_count = calls_.lifecycle_.size();
    send_invite_from(caller_, "rejected", kUri);
    CHECK(receive_response(caller_) == rejection);
    CHECK(concurrent_calls() == 1);
    CHECK(calls_.lifecycle_.size() == event_count);
}

TEST_CASE_METHOD(CallCapacityTest, "Existing dialogs remain operational at capacity", "[sip][capacity]") {
    const auto first_invite = admit_call("first");
    admit_call("second");
    const auto first_answer = establish_dialog(first_invite);
    REQUIRE(concurrent_calls() == kCapacity);

    send_dialog_request(caller_, first_answer, "INVITE", 2, kOffer);
    const auto reinvite_answer = receive_response(caller_);
    REQUIRE(reinvite_answer.starts_with("SIP/2.0 200 "));
    send_dialog_request(caller_, reinvite_answer, "ACK", 2);
    CHECK(concurrent_calls() == kCapacity);
}

TEST_CASE_METHOD(CallCapacityTest, "Replacement INVITEs respect capacity", "[sip][capacity]") {
    const auto first_invite = admit_call("first");
    admit_call("second");
    const auto first_answer = establish_dialog(first_invite);
    REQUIRE(concurrent_calls() == kCapacity);

    const auto to_header = header_value(first_answer, "To");
    constexpr std::string_view kTagPrefix = ";tag=";
    const auto tag_position = to_header.find(kTagPrefix);
    REQUIRE(tag_position != std::string_view::npos);
    const auto replaces = std::format(
        "Max-Forwards: 70\r\nReplaces: first;to-tag={};from-tag=caller\r\n",
        to_header.substr(tag_position + kTagPrefix.size()));
    send_invite_from(caller_, "replacement", kUri, replaces);
    CHECK(receive_response(caller_).starts_with("SIP/2.0 503 "));
    CHECK(concurrent_calls() == kCapacity);
    CHECK(calls_.started_count() == 3);
}

TEST_CASE_METHOD(CallCapacityTest, "Capacity becomes available after failure", "[sip][capacity]") {
    admit_call("first");
    const auto second_invite = admit_call("second");
    REQUIRE(concurrent_calls() == kCapacity);

    answer_invite(destination_, second_invite, false);
    REQUIRE(receive_response(destination_).starts_with("ACK "));
    REQUIRE(receive_response(caller_).starts_with("SIP/2.0 486 "));
    REQUIRE(concurrent_calls() == 1);

    admit_call("new");
    CHECK(concurrent_calls() == kCapacity);
    CHECK(calls_.started_count() == 3);
}

TEST_CASE_METHOD(CallCapacityTest, "Capacity rejection works without an event sink", "[sip][capacity]") {
    admit_call("first");
    admit_call("second");
    REQUIRE(concurrent_calls() == kCapacity);

    disable_call_events();
    const auto events_before_rejection = calls_.lifecycle_.size();
    send_invite_from(caller_, "no-event-sink", kUri);
    CHECK(receive_response(caller_).starts_with("SIP/2.0 503 "));
    CHECK(concurrent_calls() == kCapacity);
    CHECK(calls_.lifecycle_.size() == events_before_rejection);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE_METHOD(
    IngressTest,
    "Ingress drops REGISTERs for a locked account before validation and rate limiting",
    "[sip][rate-limiter]") {
    const auto initial_transaction_count = pjsip_tsx_layer_get_tsx_count();
    constexpr int kFailuresUntilAccountLockout = 5;
    for (int attempt = 1; attempt <= kFailuresUntilAccountLockout; ++attempt) {
        send_register(peer_, std::format("failed-register-{}", attempt), "bob", kBadDigest);
        REQUIRE(receive_response(peer_).starts_with("SIP/2.0 403 "));
    }

    send_register(peer_, "locked-digest", "alice", kBadDigest);
    CHECK(receive_response(peer_).empty());
    send_register(peer_, "locked-digest-missing-max-forwards", "alice", kBadDigest, "");
    CHECK(receive_response(peer_).empty());
    send_register(peer_, "locked-digest-exhausted-hops", "alice", kBadDigest, "Max-Forwards: 0\r\n");
    CHECK(receive_response(peer_).empty());
    send_register(peer_, "challenge-after-account-lockout", "alice", {});
    CHECK(receive_response(peer_).starts_with("SIP/2.0 401 "));
    send_register(peer_, "throttled-register", "bob", {});
    CHECK(receive_response(peer_).starts_with("SIP/2.0 503 "));
    CHECK(transaction_dispatches_ == 6);
    CHECK(pjsip_tsx_layer_get_tsx_count() == initial_transaction_count);

    boost::asio::ip::udp::socket other_peer(io_context_, {boost::asio::ip::make_address_v4("127.0.0.2"), 0});
    other_peer.non_blocking(true);
    send_register(other_peer, "unlocked-ip", "bob", {});
    CHECK(receive_response(other_peer).starts_with("SIP/2.0 401 "));
    CHECK(transaction_dispatches_ == 7);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE_METHOD(IngressTest, "Ingress drops all REGISTERs from a locked IP", "[sip][rate-limiter]") {
    boost::asio::ip::udp::socket ip_lockout_peer(io_context_, {boost::asio::ip::make_address_v4("127.0.0.3"), 0});
    ip_lockout_peer.non_blocking(true);
    const auto initial_transaction_count = pjsip_tsx_layer_get_tsx_count();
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

    const auto dispatches_before_locked_registers = transaction_dispatches_;
    send_register(ip_lockout_peer, "challenge-blocked-by-ip", "bob", {});
    CHECK(receive_response(ip_lockout_peer).empty());
    send_register(ip_lockout_peer, "digest-blocked-by-ip", "bob", kBadDigest);
    CHECK(receive_response(ip_lockout_peer).empty());
    send_register(ip_lockout_peer, "missing-max-forwards-blocked-by-ip", "bob", {}, "");
    CHECK(receive_response(ip_lockout_peer).empty());
    send_register(ip_lockout_peer, "exhausted-hops-blocked-by-ip", "bob", {}, "Max-Forwards: 0\r\n");
    CHECK(receive_response(ip_lockout_peer).empty());
    CHECK(transaction_dispatches_ == dispatches_before_locked_registers);

    boost::asio::ip::udp::socket other_peer(io_context_, {boost::asio::ip::make_address_v4("127.0.0.2"), 0});
    other_peer.non_blocking(true);
    send_register(other_peer, "missing-max-forwards-from-unlocked-ip", "bob", {}, "");
    CHECK(receive_response(other_peer).starts_with("SIP/2.0 400 "));
    send_register(other_peer, "exhausted-hops-from-unlocked-ip", "bob", {}, "Max-Forwards: 0\r\n");
    CHECK(receive_response(other_peer).starts_with("SIP/2.0 483 "));
    send_register(other_peer, "challenge-from-unlocked-ip", "bob", {});
    CHECK(receive_response(other_peer).starts_with("SIP/2.0 401 "));
    CHECK(pjsip_tsx_layer_get_tsx_count() == initial_transaction_count);
}

} // namespace SbcEngine
