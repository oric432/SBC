#include <chrono>
#include <format>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <glaze/toml/read.hpp>

#include "core/settings.hpp"
#include "sip/call/call_capacity.hpp"

#include "call_session_test_access.hpp"
#include "ingress_test.hpp"
#include "sip_test_utils.hpp"

namespace SbcEngine {

namespace {

struct CallCapacityTest : IngressTest {
    static constexpr std::string_view kUri = "sip:123@127.0.0.1";
    static constexpr std::string_view kOtherUri = "sip:456@127.0.0.1";
    static constexpr auto kBobAor = "bob@example.com";
    static constexpr int kCapacity = 2;

    CallCapacityTest()
        : IngressTest(true)
        , caller_(io_context_, {boost::asio::ip::make_address_v4("127.0.0.3"), 0})
        , destination_(io_context_, {boost::asio::ip::address_v4::loopback(), 0}) {
        caller_.non_blocking(true);
        destination_.non_blocking(true);
        manager_.set_max_concurrent_calls(kCapacity);
        REQUIRE(media_.init());
        context_.pjmedia_endpoint_ = &media_;
        configure_routes();
    }

    void configure_routes(
        // NOLINTNEXTLINE(bugprone-easily-swappable-parameters) -- Cap and destination port configure separate scopes.
        std::size_t limit = 0,
        int failover_port = 0,
        std::optional<std::string> source_user = std::nullopt) {
        const Protocols::SipRouteTarget target{
            .kind = Protocols::SipRouteTargetKind::kSip,
            .address = "127.0.0.1",
            .port = destination_.local_endpoint().port(),
            .codec = std::nullopt,
        };
        Protocols::SipRouteRule primary{
            .id = "test-route",
            .match = {.dest_pattern = "123", .source_cidr = {}, .source_user = std::move(source_user)},
            .action = Protocols::SipRouteAction::kRoute,
            .targets = {target},
            .max_calls = limit,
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
                 {.id = "blocked",
                  .match = {.dest_pattern = "789", .source_cidr = {}, .source_user = std::nullopt},
                  .action = Protocols::SipRouteAction::kReject,
                  .targets = {}},
                 {.id = "lower-ranked",
                  .match = {.dest_pattern = "123", .source_cidr = {}, .source_user = std::nullopt},
                  .action = Protocols::SipRouteAction::kRoute,
                  .priority = 1,
                  .targets = {target}},
                 {.id = "other-route",
                  .match = {.dest_pattern = "456", .source_cidr = {}, .source_user = std::nullopt},
                  .action = Protocols::SipRouteAction::kRoute,
                  .targets = {target},
                  .max_calls = 1}}}));
    }

    static Protocols::SipUser
    account(std::string username = "bob", std::string realm = "example.com", std::size_t limit = 1) {
        return {.username = std::move(username), .realm = std::move(realm), .ha1 = {}, .max_calls = limit};
    }

    static Binding contact(const boost::asio::ip::udp::socket& sender) {
        const auto source = sender.local_endpoint();
        const auto now = std::chrono::steady_clock::now();
        return {
            .contact_uri_ = std::format("sip:device@{}:{}", source.address().to_string(), source.port()),
            .source_address_ = source.address().to_string(),
            .source_port_ = source.port(),
            .call_id_ = "registration",
            .cseq_ = 1,
            .expires_at_ = now + std::chrono::minutes(1),
            .refreshed_at_ = now,
            .mirrored_at_ = {},
        };
    }

    void bind(const std::string& aor, const Binding& binding) {
        REQUIRE(bindings_.apply_contacts(aor, {binding}) == BindingStore::ApplyResult::kApplied);
    }

    void reject_call(boost::asio::ip::udp::socket& sender, std::string_view call_id, std::string_view uri = kUri) {
        const auto before = concurrent_calls();
        send_invite_from(sender, call_id, uri);
        REQUIRE(receive_response(sender).starts_with("SIP/2.0 503 "));
        CHECK(concurrent_calls() == before);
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
        return admit_call_from(caller_, call_id, uri);
    }

    std::string
    admit_call_from(boost::asio::ip::udp::socket& sender, std::string_view call_id, std::string_view uri = kUri) {
        const auto before = concurrent_calls();
        send_invite_from(sender, call_id, uri);
        REQUIRE(receive_response(sender).starts_with("SIP/2.0 100 "));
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

TEST_CASE_METHOD(CallCapacityTest, "A username containing @ selects the capped source rule", "[sip][capacity]") {
    constexpr auto kAor = "alice@sales@example.com";
    configure_routes(1, 0, "alice@sales");
    users_.set_snapshot({.users = {account("alice@sales", "example.com", 0)}});
    bind(kAor, contact(caller_));

    admit_call("first");
    const auto* session = manager_.find_by_call_id("first");
    REQUIRE(session != nullptr);
    const auto& route = session->selected_route();
    CHECK((route && route->id == "test-route"));
    CHECK(session->caller_aor() == kAor);
    reject_call(caller_, "rule-full");
}

TEST_CASE_METHOD(CallCapacityTest, "Routing rejects destinations even when the caller is at quota", "[sip][capacity]") {
    users_.set_snapshot({.users = {account()}});
    bind(kBobAor, contact(caller_));
    admit_call("first");

    SECTION("explicit rejection") {
        send_invite_from(caller_, "blocked", "sip:789@127.0.0.1");
    }
    SECTION("no matching rule") {
        send_invite_from(caller_, "unmatched", "sip:999@127.0.0.1");
    }

    REQUIRE(receive_response(caller_).starts_with("SIP/2.0 100 "));
    CHECK(receive_response(caller_).starts_with("SIP/2.0 403 "));
    CHECK(concurrent_calls() == 1);
}

TEST_CASE_METHOD(CallCapacityTest, "An account shares capacity across routing rules", "[sip][capacity]") {
    users_.set_snapshot({.users = {account(), account("carol")}});
    bind(kBobAor, contact(caller_));
    bind("carol@example.com", contact(peer_));

    admit_call("bob-first");
    reject_call(caller_, "bob-other-rule", kOtherUri);
    admit_call_from(peer_, "carol-other-rule", kOtherUri);
}

TEST_CASE_METHOD(CallCapacityTest, "Call limits follow enabled accounts across snapshots", "[sip][capacity]") {
    auto disabled = account("carol");
    disabled.enabled = false;
    auto bob = account();
    bob.ha1 = "first";
    users_.set_snapshot({.users = {disabled, bob, account("bob", "example.com", 3), account("bob", "other", 0)}});

    CHECK_FALSE(users_.find_call_limit("carol", "example.com"));
    CHECK_FALSE(users_.find_call_limit("Bob", "example.com"));
    const auto limited = users_.find_call_limit("bob", "example.com");
    CHECK((limited && *limited == 1));
    const auto user = users_.find("bob", "example.com");
    CHECK((user && user->ha1 == "first"));
    const auto unlimited = users_.find_call_limit("bob", "other");
    CHECK((unlimited && *unlimited == 0));

    users_.set_snapshot({.users = {account("carol")}});
    CHECK_FALSE(users_.find_call_limit("bob", "example.com"));
    CHECK_FALSE(users_.find("bob", "other"));
    CHECK(users_.find_call_limit("carol", "example.com"));
}

TEST_CASE_METHOD(CallCapacityTest, "User call capacity is tracked by full AOR", "[sip][capacity]") {
    users_.set_snapshot({.users = {account(), account("bob", "other.example.com")}});
    bind(kBobAor, contact(caller_));
    admit_call("first");

    SECTION("two contacts share the same account quota") {
        bind(kBobAor, contact(peer_));
        reject_call(peer_, "second-contact");
    }

    SECTION("the same username in a different realm has a separate quota") {
        bind("bob@other.example.com", contact(peer_));
        admit_call_from(peer_, "other-realm");
    }
}

TEST_CASE_METHOD(CallCapacityTest, "User capacity follows the shared-IP binding tie-break", "[sip][capacity]") {
    users_.set_snapshot({.users = {account(), account("alice", "127.0.0.1"), account("carol")}});
    auto binding = contact(caller_);
    bind("carol@example.com", binding);
    bind(kBobAor, binding);
    const auto invite = admit_call("first");
    REQUIRE(invite.contains("sip:alice@127.0.0.1"));
    constexpr std::size_t kLimit = 1;
    CHECK_FALSE(manager_.has_user_capacity(kBobAor, kLimit));
    CHECK(manager_.has_user_capacity("alice@127.0.0.1", kLimit));
    reject_call(caller_, "same-source");

    ++binding.cseq_;
    binding.refreshed_at_ += std::chrono::milliseconds(1);
    bind("carol@example.com", binding);
    admit_call("after-refresh");
    CHECK_FALSE(manager_.has_user_capacity("carol@example.com", kLimit));
}

TEST_CASE_METHOD(CallCapacityTest, "User capacity requires a live binding and an enabled account", "[sip][capacity]") {
    auto bob = account();
    users_.set_snapshot({.users = {bob}});
    auto binding = contact(caller_);
    bind(kBobAor, binding);
    admit_call("registered");

    SECTION("expired binding") {
        ++binding.cseq_;
        binding.expires_at_ = binding.refreshed_at_ - std::chrono::seconds(1);
        binding.refreshed_at_ -= std::chrono::seconds(2);
        bind(kBobAor, binding);
    }
    SECTION("disabled account") {
        bob.enabled = false;
        users_.set_snapshot({.users = {bob}});
    }
    SECTION("missing account") {
        users_.set_snapshot({});
    }

    admit_call("unattributed", kOtherUri);
    const auto* session = manager_.find_by_call_id("unattributed");
    REQUIRE(session != nullptr);
    CHECK_FALSE(session->caller_aor());
    manager_.set_max_concurrent_calls(0);
    reject_call(caller_, "rule-full", kOtherUri);
    manager_.set_max_concurrent_calls(kCapacity);
    reject_call(caller_, "global-full");
}

TEST_CASE_METHOD(
    CallCapacityTest,
    "Each call limit rejects independently without consuming capacity",
    "[sip][capacity]") {
    auto bob = account("bob", "example.com", 2);
    std::size_t rule_limit = 2;
    SECTION("global cap") {
        manager_.set_max_concurrent_calls(1);
    }
    SECTION("rule cap") {
        rule_limit = 1;
    }
    SECTION("user cap") {
        bob.max_calls = 1;
    }

    configure_routes(rule_limit);
    users_.set_snapshot({.users = {bob}});
    bind(kBobAor, contact(caller_));
    const auto invite = admit_call("first");
    reject_call(caller_, "rejected");

    answer_invite(destination_, invite, false);
    REQUIRE(receive_response(destination_).starts_with("ACK "));
    REQUIRE(receive_response(caller_).starts_with("SIP/2.0 486 "));
    REQUIRE(concurrent_calls() == 0);

    configure_routes(1);
    manager_.set_max_concurrent_calls(1);
    users_.set_snapshot({.users = {account()}});
    admit_call("next");
}

TEST_CASE_METHOD(CallCapacityTest, "User slots survive registration changes until call teardown", "[sip][capacity]") {
    users_.set_snapshot({.users = {account()}});
    auto binding = contact(caller_);
    bind(kBobAor, binding);
    const auto answer = establish_dialog(admit_call("first"));

    SECTION("registration expires") {
        ++binding.cseq_;
        binding.expires_at_ = binding.refreshed_at_ - std::chrono::seconds(1);
        binding.refreshed_at_ -= std::chrono::seconds(2);
        bind(kBobAor, binding);
    }
    SECTION("registration is removed") {
        bindings_.remove_all(kBobAor);
    }

    CHECK_FALSE(manager_.has_user_capacity(kBobAor, 1));
    send_dialog_request(caller_, answer, "BYE", 2);
    REQUIRE(receive_response(caller_).starts_with("SIP/2.0 200 "));
    const auto bye = receive_response(destination_);
    REQUIRE(bye.starts_with("BYE "));
    respond_to_request(destination_, bye, "200 OK");

    auto renewed = contact(caller_);
    renewed.cseq_ = binding.cseq_ + 1;
    bind(kBobAor, renewed);
    admit_call("next");
}

TEST_CASE_METHOD(CallCapacityTest, "Adding a user cap counts a call already in progress", "[sip][capacity]") {
    users_.set_snapshot({.users = {account("bob", "example.com", 0)}});
    bind(kBobAor, contact(caller_));
    admit_call("first");
    users_.set_snapshot({.users = {account()}});
    reject_call(caller_, "over-new-cap", kOtherUri);
}

TEST_CASE("CallCapacity keeps rule and user scopes independent", "[call_capacity][capacity]") {
    CallCapacity capacity;
    const std::string key = "bob@example.com";
    const CallAdmission rule_only{
        .selected_route_ = Protocols::SipRouteRule{.id = key, .targets = {}},
        .caller_aor_ = std::nullopt};
    const CallAdmission user_only{.selected_route_ = std::nullopt, .caller_aor_ = key};

    capacity.acquire(rule_only);
    CHECK_FALSE(capacity.has_rule_capacity(key, 1));
    CHECK(capacity.has_user_capacity(key, 1));
    CHECK(capacity.has_rule_capacity("other-rule", 1));
    CHECK(capacity.has_rule_capacity(key, 0));

    capacity.acquire(user_only);
    capacity.acquire(user_only);
    CHECK_FALSE(capacity.has_user_capacity(key, 2));
    CHECK(capacity.has_user_capacity(key, 0));
    CHECK(capacity.has_user_capacity("other@example.com", 1));

    capacity.release(rule_only);
    CHECK(capacity.has_rule_capacity(key, 1));
    CHECK_FALSE(capacity.has_user_capacity(key, 2));
    capacity.release(user_only);
    CHECK_FALSE(capacity.has_user_capacity(key, 1));
    CHECK(capacity.has_user_capacity(key, 2));
    capacity.release(user_only);
    CHECK(capacity.has_user_capacity(key, 1));
}

TEST_CASE("CallCapacity accepts admissions without scoped slots", "[call_capacity][capacity]") {
    CallCapacity capacity;
    capacity.acquire({});
    capacity.release({});
    CHECK(capacity.has_rule_capacity("rule", 1));
    CHECK(capacity.has_user_capacity("bob@example.com", 1));
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE("CallManager tracks capacity throughout the session lifecycle", "[call_manager][capacity]") {
    boost::asio::io_context ioc;
    const ScopedPool pool;
    PjContext context;
    context.endpt_ = pool.endpoint();
    CallManager manager;
    manager.set_max_concurrent_calls(2);
    auto request = parse_rdata(pool.get(), kInviteWithSdp);

    const std::string aor = "bob@example.com";
    const Protocols::SipRouteRule rule{.id = "test-route", .targets = {}};
    const auto create = [&](const std::string& call_id) {
        return manager.create_session(
            call_id,
            &context,
            EngineStores{},
            ioc.get_executor(),
            &request,
            CallAdmission{.selected_route_ = rule, .caller_aor_ = aor});
    };
    const auto check_capacity = [&](std::size_t active) {
        CHECK(manager.concurrent_call_count() == active);
        CHECK(manager.has_capacity() == (active < 2));
        CHECK(manager.has_rule_capacity(rule.id, {}));
        CHECK(manager.has_user_capacity(aor, {}));
        for (const std::size_t limit : {1UZ, 2UZ}) {
            const bool available = std::cmp_less(active, limit);
            CHECK(manager.has_rule_capacity(rule.id, limit) == available);
            CHECK(manager.has_user_capacity(aor, limit) == available);
        }
    };

    check_capacity(0);
    auto* first = create("call-a");
    REQUIRE(first != nullptr);
    CallSessionTestAccess::negotiate(*first);
    check_capacity(1);
    CHECK(create("call-a") == first);
    check_capacity(1);

    REQUIRE(create("call-b") != nullptr);
    check_capacity(2);

    REQUIRE(first->setup_sm().process_event(Setup::ExchangeFinished{ExchangeOutcome::kCommitted}));
    REQUIRE(first->setup_sm().is_established());
    check_capacity(2);

    manager.schedule_remove("call-a");
    check_capacity(1);
    CHECK(first->setup_sm().is_established());
    manager.schedule_remove("call-a");
    check_capacity(1);

    REQUIRE(create("call-c") != nullptr);
    check_capacity(2);
    manager.purge_scheduled();
    check_capacity(2);
    manager.schedule_remove("call-b");
    manager.schedule_remove("call-c");
    check_capacity(0);
    manager.purge_scheduled();
}

TEST_CASE("Global call cap settings use unsigned size limits", "[capacity][settings]") {
    SipSettings settings;
    CHECK(settings.max_concurrent_calls == 0);
    const auto limit = GENERATE(0UZ, 1UZ, std::numeric_limits<std::size_t>::max());
    const auto toml = std::format("max_concurrent_calls = {}", limit);
    REQUIRE_FALSE(glz::read_toml(settings, toml));
    CHECK(settings.max_concurrent_calls == limit);
}

TEST_CASE("Global call cap settings reject invalid unsigned values", "[capacity][settings]") {
    SipSettings settings;
    const auto* const invalid = GENERATE("-1", "18446744073709551616", "1.5", "true", R"("1")");
    const auto toml = std::format("max_concurrent_calls = {}", invalid);
    CHECK(glz::read_toml(settings, toml));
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
        REQUIRE(
            manager.create_session(std::to_string(index), &context, EngineStores{}, ioc.get_executor(), &request, {}));
    }
    CHECK(manager.concurrent_call_count() == 3);
    manager.set_max_concurrent_calls(1);
    CHECK_FALSE(manager.has_capacity());
    manager.set_max_concurrent_calls(0);
    CHECK(manager.has_capacity());
}

} // namespace SbcEngine
