#include <chrono>
#include <format>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "call_session_test_access.hpp"
#include "ingress_test.hpp"
#include "sip_test_utils.hpp"

namespace SbcEngine {

namespace {

struct CallCapacityTest : IngressTest {
    static constexpr std::string_view kUri = "sip:123@127.0.0.1";
    static constexpr int kCapacity = 2;

    CallCapacityTest()
        : caller_(io_context_, {boost::asio::ip::make_address_v4("127.0.0.3"), 0})
        , destination_(io_context_, {boost::asio::ip::address_v4::loopback(), 0}) {
        caller_.non_blocking(true);
        destination_.non_blocking(true);
        manager_.set_max_concurrent_calls(kCapacity);
        REQUIRE(media_.init());
        context_.pjmedia_endpoint_ = &media_;
        configure_routes();
    }

    void configure_routes(std::optional<int> limit = std::nullopt, int failover_port = 0) {
        const Protocols::SipRouteTarget target{
            .kind = Protocols::SipRouteTargetKind::kSip,
            .address = "127.0.0.1",
            .port = destination_.local_endpoint().port(),
            .codec = std::nullopt,
        };
        Protocols::SipRouteRule primary{
            .id = "test-route",
            .match = {.dest_pattern = "123", .source_cidr = {}, .source_user = std::nullopt},
            .action = Protocols::SipRouteAction::kRoute,
            .targets = {target},
            .max_calls = {.value_ = limit},
        };
        if (failover_port > 0) {
            auto successor = target;
            successor.port = failover_port;
            primary.targets.push_back(successor);
        }
        REQUIRE(routes_.set_snapshot(
            {.schema_version = 2,
             .table_id = "capacity-test",
             .version = routes_.version() + 1,
             .routes = {
                 primary,
                 {.id = "lower-ranked",
                  .match = {.dest_pattern = "123", .source_cidr = {}, .source_user = std::nullopt},
                  .action = Protocols::SipRouteAction::kRoute,
                  .priority = 1,
                  .targets = {target}},
                 {.id = "other-route",
                  .match = {.dest_pattern = "456", .source_cidr = {}, .source_user = std::nullopt},
                  .action = Protocols::SipRouteAction::kRoute,
                  .targets = {target},
                  .max_calls = {.value_ = 1}}}}));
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
        respond_to_request(sender, invite, accept ? "200 OK" : "486 Busy Here", accept ? kOffer : std::string_view{});
    }

    void respond_to_request(
        boost::asio::ip::udp::socket& sender,
        std::string_view request,
        std::string_view status,
        std::string_view offer = {}) {
        const auto to_header = header_value(request, "To");
        const std::string_view tag = to_header.contains(";tag=") ? "" : ";tag=destination";
        send_request(
            sender,
            std::format(
                "SIP/2.0 {}\r\nVia: {}\r\nFrom: {}\r\nTo: {}{}\r\n"
                "Call-ID: {}\r\nCSeq: {}\r\nContact: <sip:bob@127.0.0.1:{}>\r\n"
                "Content-Type: application/sdp\r\nContent-Length: {}\r\n\r\n{}",
                status,
                header_value(request, "Via"),
                header_value(request, "From"),
                to_header,
                tag,
                header_value(request, "Call-ID"),
                header_value(request, "CSeq"),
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

    std::string admit_call(std::string_view call_id, std::string_view uri = kUri) {
        const auto before = concurrent_calls();
        send_invite_from(caller_, call_id, uri);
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

TEST_CASE_METHOD(CallCapacityTest, "Only the winning route may admit an INVITE", "[sip][capacity]") {
    configure_routes(1);
    admit_call("first");

    send_invite_from(caller_, "rejected", kUri);
    CHECK(receive_response(caller_).starts_with("SIP/2.0 503 "));
    REQUIRE(calls_.lifecycle_.size() == 3);
    const auto* terminated = std::get_if<Protocols::CallTerminated>(&calls_.lifecycle_.at(2));
    REQUIRE(terminated != nullptr);
    CHECK(terminated->sip_call_id == "rejected");
    CHECK(terminated->failure_reason == "call-cap-exceeded");

    admit_call("other", "sip:456@127.0.0.1");
}

TEST_CASE_METHOD(CallCapacityTest, "Route failover keeps exactly one slot under the original rule", "[sip][capacity]") {
    boost::asio::ip::udp::socket successor(io_context_, {boost::asio::ip::address_v4::loopback(), 0});
    successor.non_blocking(true);
    configure_routes(1, successor.local_endpoint().port());
    const auto invite = admit_call("first");

    configure_routes(1);
    respond_to_request(destination_, invite, "503 Service Unavailable");
    REQUIRE(receive_response(destination_).starts_with("ACK "));
    REQUIRE(receive_response(successor).starts_with("INVITE "));

    send_invite_from(caller_, "full", kUri);
    REQUIRE(receive_response(caller_).starts_with("SIP/2.0 503 "));

    configure_routes(2);
    admit_call("second");
}

TEST_CASE_METHOD(CallCapacityTest, "A route slot is released when its call ends", "[sip][capacity]") {
    configure_routes(1);
    const auto invite = admit_call("first");

    SECTION("setup failure releases the slot and the rejected transaction stays rejected") {
        send_invite_from(caller_, "rejected", kUri);
        const auto rejection = receive_response(caller_);
        REQUIRE(rejection.starts_with("SIP/2.0 503 "));
        REQUIRE(calls_.lifecycle_.size() == 3);

        answer_invite(destination_, invite, false);
        REQUIRE(receive_response(destination_).starts_with("ACK "));
        REQUIRE(receive_response(caller_).starts_with("SIP/2.0 486 "));

        const auto event_count = calls_.lifecycle_.size();
        send_invite_from(caller_, "rejected", kUri);
        CHECK(receive_response(caller_) == rejection);
        CHECK(calls_.lifecycle_.size() == event_count);
    }

    SECTION("CANCEL releases the slot after the outbound attempt ends") {
        respond_to_request(destination_, invite, "100 Trying");
        send_invite_from(caller_, "first", kUri, "Max-Forwards: 70\r\n", "CANCEL", false);
        REQUIRE(receive_response(caller_).starts_with("SIP/2.0 200 "));
        REQUIRE(receive_response(caller_).starts_with("SIP/2.0 487 "));
        const auto cancel = receive_response(destination_);
        REQUIRE(cancel.starts_with("CANCEL "));
        respond_to_request(destination_, cancel, "200 OK");
        respond_to_request(destination_, invite, "487 Request Terminated");
        REQUIRE(receive_response(destination_).starts_with("ACK "));
    }

    SECTION("established teardown releases the slot") {
        const auto answer = establish_dialog(invite);
        send_invite_from(caller_, "full", kUri);
        REQUIRE(receive_response(caller_).starts_with("SIP/2.0 503 "));

        send_dialog_request(caller_, answer, "BYE", 2);
        REQUIRE(receive_response(caller_).starts_with("SIP/2.0 200 "));
        const auto bye = receive_response(destination_);
        REQUIRE(bye.starts_with("BYE "));
        respond_to_request(destination_, bye, "200 OK");
    }

    REQUIRE(concurrent_calls() == 0);
    admit_call("next");
}

TEST_CASE_METHOD(CallCapacityTest, "Live route cap changes count calls already in progress", "[sip][capacity]") {
    manager_.set_max_concurrent_calls(0);

    SECTION("adding a cap") {
        configure_routes();
    }
    SECTION("lowering a cap") {
        configure_routes(2);
    }

    const auto invite = admit_call("first");
    configure_routes(1);
    send_invite_from(caller_, "full", kUri);
    REQUIRE(receive_response(caller_).starts_with("SIP/2.0 503 "));
    REQUIRE(concurrent_calls() == 1);

    const auto answer = establish_dialog(invite);
    send_dialog_request(caller_, answer, "BYE", 2);
    REQUIRE(receive_response(caller_).starts_with("SIP/2.0 200 "));
    const auto bye = receive_response(destination_);
    REQUIRE(bye.starts_with("BYE "));
    respond_to_request(destination_, bye, "200 OK");
    REQUIRE(concurrent_calls() == 0);
    admit_call("next");
}

TEST_CASE("CallManager tracks capacity throughout the session lifecycle", "[call_manager][capacity]") {
    boost::asio::io_context ioc;
    const ScopedPool pool;
    PjContext context;
    context.endpt_ = pool.endpoint();
    CallManager manager;
    manager.set_max_concurrent_calls(2);
    auto request = parse_rdata(pool.get(), kInviteWithSdp);

    CHECK(manager.concurrent_call_count() == 0);
    CHECK(manager.has_capacity());

    auto* first = manager.create_session("call-a", &context, EngineStores{}, ioc.get_executor(), &request);
    REQUIRE(first != nullptr);
    CallSessionTestAccess::negotiate(*first);
    CHECK(manager.concurrent_call_count() == 1);
    CHECK(manager.has_capacity());

    auto* second = manager.create_session("call-b", &context, EngineStores{}, ioc.get_executor(), &request);
    REQUIRE(second != nullptr);
    CHECK(manager.concurrent_call_count() == 2);
    CHECK_FALSE(manager.has_capacity());
    CHECK(manager.create_session("call-a", &context, EngineStores{}, ioc.get_executor(), &request) == first);
    CHECK(manager.concurrent_call_count() == 2);

    REQUIRE(first->setup_sm().process_event(Setup::ExchangeFinished{ExchangeOutcome::kCommitted}));
    REQUIRE(first->setup_sm().is_established());
    CHECK(manager.concurrent_call_count() == 2);
    CHECK_FALSE(manager.has_capacity());

    manager.schedule_remove("call-a");
    CHECK(manager.concurrent_call_count() == 1);
    CHECK(manager.has_capacity());
    CHECK(first->setup_sm().is_established());
    manager.schedule_remove("call-a");
    CHECK(manager.concurrent_call_count() == 1);

    REQUIRE(manager.create_session("call-c", &context, EngineStores{}, ioc.get_executor(), &request) != nullptr);
    CHECK_FALSE(manager.has_capacity());
    manager.purge_scheduled();
    CHECK(manager.concurrent_call_count() == 2);
    manager.schedule_remove("call-b");
    manager.schedule_remove("call-c");
    CHECK(manager.concurrent_call_count() == 0);
    manager.purge_scheduled();
}

TEST_CASE("CallManager supports unlimited capacity", "[call_manager][capacity]") {
    boost::asio::io_context ioc;
    const ScopedPool pool;
    PjContext context;
    context.endpt_ = pool.endpoint();
    CallManager manager;
    auto request = parse_rdata(pool.get(), kInviteWithSdp);

    for (int index = 0; index < 3; ++index) {
        CHECK(manager.has_capacity());
        REQUIRE(manager.create_session(std::to_string(index), &context, EngineStores{}, ioc.get_executor(), &request));
    }
    CHECK(manager.concurrent_call_count() == 3);
    manager.set_max_concurrent_calls(1);
    CHECK_FALSE(manager.has_capacity());
    manager.set_max_concurrent_calls(-1);
    CHECK(manager.has_capacity());
}

} // namespace SbcEngine
