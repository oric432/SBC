#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <vector>

#include <pjlib-util.h>
#include <pjsip.h>
#include <pjsip-ua/sip_replaces.h>

#include "sip/router/extract_utils.hpp"
#include "sip/router/sip_request_actions.hpp"
#include "sip/call/call_manager.hpp"
#include "sip/call/i_call_event_sink.hpp"
#include "sip/call/call_session.hpp"
#include "sip/call/offer_answer_actions.hpp"
#include "sip/registrar/binding_store.hpp"
#include "sip/registrar/users_store.hpp"
#include "sip/route_table/routes_store.hpp"
#include "sm/setup_sm.hpp"

namespace SbcEngine {

struct CallSessionTestAccess {
    static void establish(CallSession& session) { session.setup_sm_.set_state_for_test_only<Setup::Established>(); }
    static void negotiate(CallSession& session) { session.setup_sm_.set_state_for_test_only<Setup::Negotiating>(); }

    static std::optional<std::chrono::steady_clock::time_point>& hold_started_at(CallSession& session) {
        return session.hold_started_at_;
    }

    static std::size_t outbound_attempt_timeout_count(const CallSession& session) {
        return session.outbound_attempt_timer_.timeout_count_;
    }
};

struct SipRequestActionsTestAccess {
    static std::optional<int> replacement_rejection_code(const pjsip_inv_session& invite, bool early_only) {
        return SipRequestActions::replacement_rejection_code(&invite, early_only);
    }

    static ReplacementTarget make_replacement_target() {
        std::string call_id_s = "destination-call";
        std::string local_tag_s = "local-tag";
        std::string remote_tag_s = "remote-tag";
        std::string target_uri_s = "sip:destination@example.com:5070;transport=udp";
        const pj_str_t call_id = pj_str(call_id_s.data());
        const pj_str_t local_tag = pj_str(local_tag_s.data());
        const pj_str_t remote_tag = pj_str(remote_tag_s.data());
        const pj_str_t target_uri = pj_str(target_uri_s.data());
        return SipRequestActions::make_replacement_target(call_id, local_tag, remote_tag, target_uri, true);
    }
};

struct OfferAnswerActionsTestAccess {
    static void require_replaces(pjsip_msg* message, pj_pool_t* pool) {
        OfferAnswerActions::require_replaces(message, pool);
    }
};

namespace {

constexpr pj_size_t kPoolInitial = 4096;
constexpr pj_size_t kPoolIncrement = 4096;

// The parser needs a live endpoint, and PJSIP shares module objects across endpoints.
class PjEndpoint {
public:
    PjEndpoint() noexcept {
        pj_init();
        pjlib_util_init();
        pj_caching_pool_init(&caching_pool_, &pj_pool_factory_default_policy, 0);
        pjsip_endpt_create(&caching_pool_.factory, "extract_utils_test", &endpt_);
        pjsip_replaces_init_module(endpt_);
    }
    ~PjEndpoint() {
        if (endpt_ != nullptr) {
            pjsip_endpt_destroy(endpt_);
        }
        pj_caching_pool_destroy(&caching_pool_);
        pj_shutdown();
    }
    PjEndpoint(const PjEndpoint&) = delete;
    PjEndpoint& operator=(const PjEndpoint&) = delete;
    PjEndpoint(PjEndpoint&&) = delete;
    PjEndpoint& operator=(PjEndpoint&&) = delete;

    [[nodiscard]] pjsip_endpoint* get() const { return endpt_; }

private:
    pj_caching_pool caching_pool_{};
    pjsip_endpoint* endpt_ = nullptr;
};

class ScopedPool {
public:
    ScopedPool()
        : pool_(pjsip_endpt_create_pool(endpoint_.get(), "extract_utils_test_pool", kPoolInitial, kPoolIncrement)) {}
    ~ScopedPool() { pjsip_endpt_release_pool(endpoint_.get(), pool_); }
    ScopedPool(const ScopedPool&) = delete;
    ScopedPool& operator=(const ScopedPool&) = delete;
    ScopedPool(ScopedPool&&) = delete;
    ScopedPool& operator=(ScopedPool&&) = delete;

    [[nodiscard]] pj_pool_t* get() const { return pool_; }
    [[nodiscard]] pjsip_endpoint* endpoint() const { return endpoint_.get(); }

private:
    PjEndpoint endpoint_;
    pj_pool_t* pool_;
};

class RecordingCallEventSink final : public ICallEventSink {
public:
    void send_call_started(Protocols::CallStarted) override {}
    void send_call_updated(Protocols::CallUpdated event) override { updates_.push_back(std::move(event)); }
    void send_call_terminated(Protocols::CallTerminated) override {}

    std::vector<Protocols::CallUpdated> updates_;
};

// Parses a raw SIP message into a real rx_data the same way PJSIP's transport
// layer does. The transport sets msg_buf/len before pjsip_parse_rdata(), which
// then populates msg_info.cid/max_fwd/etc.
//
// The parser stores header/body fields as pj_str_t views directly into the
// buffer it was given (zero-copy), so that buffer must outlive the returned
// rdata — copy it into `pool` (same lifetime as the parsed message) rather
// than handing in a stack/temporary buffer.
pjsip_rx_data parse_rdata(pj_pool_t* pool, const std::string& raw) {
    pjsip_rx_data rdata{};
    rdata.tp_info.pool = pool;
    auto* buf = static_cast<char*>(pj_pool_alloc(pool, raw.size() + 1));
    std::memcpy(buf, raw.c_str(), raw.size() + 1);
    rdata.msg_info.msg_buf = buf;
    rdata.msg_info.len = static_cast<int>(raw.size());
    pjsip_parse_rdata(buf, raw.size(), &rdata);
    return rdata;
}

constexpr const char* kInviteWithSdp = "INVITE sip:bob@example.com SIP/2.0\r\n"
                                       "Via: SIP/2.0/UDP 127.0.0.1:5060;branch=z9hG4bKabc123\r\n"
                                       "Max-Forwards: 70\r\n"
                                       "To: <sip:bob@example.com>\r\n"
                                       "From: <sip:alice@example.com>;tag=abc\r\n"
                                       "Call-ID: abc123@127.0.0.1\r\n"
                                       "CSeq: 1 INVITE\r\n"
                                       "Content-Type: application/sdp\r\n"
                                       "Content-Length: 5\r\n"
                                       "\r\n"
                                       "v=0\r\n";

constexpr const char* kInviteWithDisplayName = "INVITE sip:bob@example.com SIP/2.0\r\n"
                                               "Via: SIP/2.0/UDP 127.0.0.1:5060;branch=z9hG4bKabc123\r\n"
                                               "Max-Forwards: 70\r\n"
                                               "To: <sip:bob@example.com>\r\n"
                                               "From: Alice <sip:alice@example.com>;tag=abc\r\n"
                                               "Call-ID: abc123@127.0.0.1\r\n"
                                               "CSeq: 1 INVITE\r\n"
                                               "Content-Length: 0\r\n"
                                               "\r\n";

constexpr const char* kInviteNoBody = "INVITE sip:bob@example.com SIP/2.0\r\n"
                                      "Via: SIP/2.0/UDP 127.0.0.1:5060;branch=z9hG4bKabc123\r\n"
                                      "Max-Forwards: 70\r\n"
                                      "To: <sip:bob@example.com>\r\n"
                                      "From: <sip:alice@example.com>;tag=abc\r\n"
                                      "Call-ID: abc123@127.0.0.1\r\n"
                                      "CSeq: 1 INVITE\r\n"
                                      "Content-Length: 0\r\n"
                                      "\r\n";

constexpr const char* kByeWithReplaces = "BYE sip:bob@example.com SIP/2.0\r\n"
                                         "Via: SIP/2.0/UDP 127.0.0.1:5060;branch=z9hG4bKabc123\r\n"
                                         "Max-Forwards: 70\r\n"
                                         "To: <sip:bob@example.com>;tag=def\r\n"
                                         "From: <sip:alice@example.com>;tag=abc\r\n"
                                         "Call-ID: abc123@127.0.0.1\r\n"
                                         "CSeq: 2 BYE\r\n"
                                         "Replaces: target@example.com;to-tag=target-to;from-tag=target-from\r\n"
                                         "Content-Length: 0\r\n"
                                         "\r\n";

} // namespace

TEST_CASE("extract_method returns empty for null rx_data", "[extract_utils]") {
    CHECK(extract_method(nullptr).empty());
}

TEST_CASE("extract_method returns empty when msg is null", "[extract_utils]") {
    pjsip_rx_data rdata{};
    CHECK(extract_method(&rdata).empty());
}

TEST_CASE("extract_method reads the request method", "[extract_utils]") {
    const ScopedPool pool;
    auto rdata = parse_rdata(pool.get(), kInviteWithSdp);
    CHECK(extract_method(&rdata) == "INVITE");
}

TEST_CASE("has_replaces_header is null-safe", "[extract_utils]") {
    pjsip_rx_data rdata{};
    CHECK_FALSE(has_replaces_header(nullptr));
    CHECK_FALSE(has_replaces_header(&rdata));
}

TEST_CASE("has_replaces_header detects Replaces independently of the request method", "[extract_utils]") {
    const ScopedPool pool;
    auto rdata = parse_rdata(pool.get(), kByeWithReplaces);
    CHECK(has_replaces_header(&rdata));
}

TEST_CASE("has_replaces_header returns false when Replaces is absent", "[extract_utils]") {
    const ScopedPool pool;
    auto rdata = parse_rdata(pool.get(), kInviteNoBody);
    CHECK_FALSE(has_replaces_header(&rdata));
}

TEST_CASE("Replaces contains exactly one to-tag and one from-tag", "[extract_utils]") {
    const auto make_invite = [](std::string_view replaces) {
        return std::format(
            "INVITE sip:bob@example.com SIP/2.0\r\n"
            "Via: SIP/2.0/UDP 127.0.0.1:5060;branch=z9hG4bKtags\r\n"
            "To: <sip:bob@example.com>\r\n"
            "From: <sip:alice@example.com>;tag=abc\r\n"
            "Call-ID: tags@127.0.0.1\r\n"
            "CSeq: 1 INVITE\r\n"
            "Replaces: {}\r\n"
            "Content-Length: 0\r\n\r\n",
            replaces);
    };

    const ScopedPool pool;

    SECTION("accepts one tag of each kind") {
        auto rdata = parse_rdata(pool.get(), make_invite("target;to-tag=one;from-tag=two"));
        CHECK(replaces_has_single_dialog_tags(&rdata));
    }
    SECTION("matches tag names case-insensitively") {
        auto rdata = parse_rdata(pool.get(), make_invite("target;TO-TAG=one;From-Tag=two"));
        CHECK(replaces_has_single_dialog_tags(&rdata));
    }
    SECTION("rejects a missing to-tag") {
        auto rdata = parse_rdata(pool.get(), make_invite("target;from-tag=two"));
        CHECK_FALSE(replaces_has_single_dialog_tags(&rdata));
    }
    SECTION("rejects a missing from-tag") {
        auto rdata = parse_rdata(pool.get(), make_invite("target;to-tag=one"));
        CHECK_FALSE(replaces_has_single_dialog_tags(&rdata));
    }
    SECTION("rejects duplicate to-tag parameters") {
        auto rdata = parse_rdata(pool.get(), make_invite("target;to-tag=one;from-tag=two;to-tag=three"));
        CHECK_FALSE(replaces_has_single_dialog_tags(&rdata));
    }
    SECTION("rejects duplicate from-tag parameters") {
        auto rdata = parse_rdata(pool.get(), make_invite("target;to-tag=one;from-tag=two;FROM-TAG=three"));
        CHECK_FALSE(replaces_has_single_dialog_tags(&rdata));
    }
    SECTION("does not count tag-like text inside a quoted generic parameter") {
        auto rdata = parse_rdata(
            pool.get(),
            make_invite("target;note=\"ignored;to-tag=fake;from-tag=fake\";to-tag=one;from-tag=two"));
        CHECK(replaces_has_single_dialog_tags(&rdata));
    }
}

TEST_CASE("extract_sdp returns empty for null rx_data", "[extract_utils]") {
    CHECK(extract_sdp(nullptr).empty());
}

TEST_CASE("extract_sdp returns empty when there is no body", "[extract_utils]") {
    const ScopedPool pool;
    auto rdata = parse_rdata(pool.get(), kInviteNoBody);
    CHECK(extract_sdp(&rdata).empty());
}

TEST_CASE("extract_sdp returns the raw message body", "[extract_utils]") {
    const ScopedPool pool;
    auto rdata = parse_rdata(pool.get(), kInviteWithSdp);
    CHECK(extract_sdp(&rdata) == "v=0\r\n");
}

TEST_CASE("extract_call_id returns empty for null rx_data", "[extract_utils]") {
    CHECK(extract_call_id(nullptr).empty());
}

TEST_CASE("extract_call_id returns empty when the Call-ID header is absent", "[extract_utils]") {
    pjsip_rx_data rdata{};
    CHECK(extract_call_id(&rdata).empty());
}

TEST_CASE("extract_call_id reads the Call-ID header", "[extract_utils]") {
    const ScopedPool pool;
    auto rdata = parse_rdata(pool.get(), kInviteWithSdp);
    CHECK(extract_call_id(&rdata) == "abc123@127.0.0.1");
}

TEST_CASE("extract_request_uri returns empty for null rx_data", "[extract_utils]") {
    CHECK(extract_request_uri(nullptr).empty());
}

TEST_CASE("extract_request_uri returns empty when msg is null", "[extract_utils]") {
    pjsip_rx_data rdata{};
    CHECK(extract_request_uri(&rdata).empty());
}

TEST_CASE("extract_request_uri formats the request-URI", "[extract_utils]") {
    const ScopedPool pool;
    auto rdata = parse_rdata(pool.get(), kInviteWithSdp);
    CHECK(extract_request_uri(&rdata) == "sip:bob@example.com");
}

TEST_CASE("extract_from_display_name returns empty for null rx_data", "[extract_utils]") {
    CHECK(extract_from_display_name(nullptr).empty());
}

TEST_CASE("extract_from_display_name returns empty when the From header has no display name", "[extract_utils]") {
    const ScopedPool pool;
    auto rdata = parse_rdata(pool.get(), kInviteWithSdp);
    CHECK(extract_from_display_name(&rdata).empty());
}

TEST_CASE("extract_from_display_name reads the From header's display name", "[extract_utils]") {
    const ScopedPool pool;
    auto rdata = parse_rdata(pool.get(), kInviteWithDisplayName);
    CHECK(extract_from_display_name(&rdata) == "Alice");
}

TEST_CASE("resolve_replacement propagates bad INVITE data", "[sip_request_actions]") {
    boost::asio::io_context ioc;
    CallManager manager;
    SipRequestActions actions{nullptr, &manager, EngineStores{}, ioc.get_executor()};

    CHECK_FALSE(actions.resolve_replacement(nullptr).has_value());
}

TEST_CASE("resolve_replacement returns no target when Replaces is absent", "[sip_request_actions]") {
    boost::asio::io_context ioc;
    CallManager manager;
    SipRequestActions actions{nullptr, &manager, EngineStores{}, ioc.get_executor()};
    const ScopedPool pool;
    auto rdata = parse_rdata(pool.get(), kInviteNoBody);

    const auto result = actions.resolve_replacement(&rdata);
    REQUIRE(result.has_value());
    CHECK_FALSE(result->has_value());
}

TEST_CASE("destination Replaces validation follows RFC 3891 state rules", "[sip_request_actions]") {
    pjsip_inv_session invite{};

    SECTION("disconnected dialogs are declined") {
        invite.state = PJSIP_INV_STATE_DISCONNECTED;
        invite.role = PJSIP_ROLE_UAC;
        CHECK(SipRequestActionsTestAccess::replacement_rejection_code(invite, true) == PJSIP_SC_DECLINE);
    }

    SECTION("early-only rejects an established dialog as busy") {
        invite.state = PJSIP_INV_STATE_CONNECTING;
        invite.role = PJSIP_ROLE_UAC;
        CHECK(SipRequestActionsTestAccess::replacement_rejection_code(invite, true) == PJSIP_SC_BUSY_HERE);
    }

    SECTION("confirmed dialogs are replaceable without early-only") {
        invite.state = PJSIP_INV_STATE_CONFIRMED;
        invite.role = PJSIP_ROLE_UAS;
        CHECK_FALSE(SipRequestActionsTestAccess::replacement_rejection_code(invite, false).has_value());
    }

    SECTION("an early dialog originated by the destination peer is replaceable") {
        invite.state = PJSIP_INV_STATE_EARLY;
        invite.role = PJSIP_ROLE_UAS;
        CHECK_FALSE(SipRequestActionsTestAccess::replacement_rejection_code(invite, true).has_value());
    }

    SECTION("an early dialog originated by the SBC is not replaceable remotely") {
        invite.state = PJSIP_INV_STATE_EARLY;
        invite.role = PJSIP_ROLE_UAC;
        CHECK(
            SipRequestActionsTestAccess::replacement_rejection_code(invite, false) == PJSIP_SC_CALL_TSX_DOES_NOT_EXIST);
    }

    SECTION("pre-early dialogs do not qualify") {
        invite.state = PJSIP_INV_STATE_INCOMING;
        invite.role = PJSIP_ROLE_UAS;
        CHECK(
            SipRequestActionsTestAccess::replacement_rejection_code(invite, false) == PJSIP_SC_CALL_TSX_DOES_NOT_EXIST);
    }
}

TEST_CASE("translated Replaces tags use the destination peer's dialog view", "[sip_request_actions]") {
    const auto target = SipRequestActionsTestAccess::make_replacement_target();
    CHECK(target.call_id_ == "destination-call");
    CHECK(target.to_tag_ == "remote-tag");
    CHECK(target.from_tag_ == "local-tag");
    CHECK(target.target_uri_ == "sip:destination@example.com:5070;transport=udp");
    CHECK(target.early_only_);
    CHECK_FALSE(target.matched_dialog_is_uac_);
}

TEST_CASE("outbound Replaces requires extension support", "[sip_request_actions]") {
    const ScopedPool pool;
    pjsip_msg* message = pjsip_msg_create(pool.get(), PJSIP_REQUEST_MSG);

    OfferAnswerActionsTestAccess::require_replaces(message, pool.get());
    OfferAnswerActionsTestAccess::require_replaces(message, pool.get());

    const auto* require = static_cast<const pjsip_require_hdr*>(pjsip_msg_find_hdr(message, PJSIP_H_REQUIRE, nullptr));
    REQUIRE(require != nullptr);
    REQUIRE(require->count == 1);
    CHECK(pj_stricmp2(&require->values[0], kReplacesName.data()) == 0);
}

TEST_CASE("replacement teardown runs after the replacement transition", "[sip_request_actions][call_session]") {
    boost::asio::io_context ioc;
    const ScopedPool pool;
    PjContext context;
    context.endpt_ = pool.endpoint();
    CallManager manager;
    auto request = parse_rdata(pool.get(), kInviteWithSdp);
    auto* old_session = manager.create_session("old-call", &context, EngineStores{}, ioc.get_executor(), &request);

    SECTION("early UAS old session remains active") {
        CallSessionTestAccess::negotiate(*old_session);
        manager.queue_replaced_session("old-call", false);
        CHECK(manager.find_by_call_id("old-call") == old_session);
        manager.process_pending_replacements();
        CHECK(manager.find_by_call_id("old-call") == old_session);
        CHECK(old_session->dialog_sm().is_active());
    }

    SECTION("early UAC old session is cancelled") {
        CallSessionTestAccess::negotiate(*old_session);
        manager.queue_replaced_session("old-call", true);
        CHECK(manager.find_by_call_id("old-call") == old_session);
        manager.process_pending_replacements();
        CHECK(manager.find_by_call_id("old-call") == nullptr);
    }

    SECTION("confirmed old session enters BYE termination") {
        CallSessionTestAccess::establish(*old_session);
        manager.queue_replaced_session("old-call", false);
        CHECK(old_session->dialog_sm().is_active());
        manager.process_pending_replacements();
        CHECK(old_session->dialog_sm().is_terminating());
    }

    manager.schedule_remove("old-call");
    manager.purge_scheduled();
}

TEST_CASE("extract_uri_user extracts the user part of a sip URI", "[extract_utils]") {
    CHECK(extract_uri_user("sip:alice@10.0.0.1:5060") == "alice");
}

TEST_CASE("extract_uri_user returns empty when there is no scheme separator", "[extract_utils]") {
    CHECK(extract_uri_user("alice@10.0.0.1:5060").empty());
}

TEST_CASE("extract_uri_user returns empty when there is no user part", "[extract_utils]") {
    CHECK(extract_uri_user("sip:10.0.0.1:5060").empty());
}

TEST_CASE("extract_uri_user returns empty when '@' precedes the scheme separator", "[extract_utils]") {
    // Malformed input: an '@' that appears before any ':' must not be
    // mistaken for a user delimiter.
    CHECK(extract_uri_user("weird@uri:without:colon:first").empty());
}

TEST_CASE("extract_uri_user returns empty for an empty string", "[extract_utils]") {
    CHECK(extract_uri_user("").empty());
}

TEST_CASE("extract_uri_host extracts the host after the user part", "[extract_utils]") {
    CHECK(extract_uri_host("sip:alice@sbc.local") == "sbc.local");
}

TEST_CASE("extract_uri_host extracts the host from a bare host URI with no user part", "[extract_utils]") {
    CHECK(extract_uri_host("sip:10.0.0.1:5060") == "10.0.0.1");
}

TEST_CASE("extract_uri_host stops at the port colon", "[extract_utils]") {
    CHECK(extract_uri_host("sip:alice@sbc.local:5060") == "sbc.local");
}

TEST_CASE("extract_uri_host stops at a URI parameter", "[extract_utils]") {
    // A Cisco phone's outbound Request-URI commonly carries ";transport=udp" --
    // without stopping here, UsersStore::is_local_domain() would miss this
    // exact domain and fall through to the static route table.
    CHECK(extract_uri_host("sip:alice@sbc.local;transport=udp") == "sbc.local");
}

TEST_CASE("extract_uri_host stops at a URI header", "[extract_utils]") {
    CHECK(extract_uri_host("sip:alice@sbc.local?Subject=test") == "sbc.local");
}

TEST_CASE("extract_uri_host stops at the first of a port, a parameter, or a header", "[extract_utils]") {
    CHECK(extract_uri_host("sip:alice@sbc.local:5060;transport=udp?Subject=test") == "sbc.local");
}

TEST_CASE(
    "extract_uri_host returns empty for a bare host with no scheme separator and no user part",
    "[extract_utils]") {
    CHECK(extract_uri_host("sbc.local").empty());
}

TEST_CASE("extract_uri_host strips brackets from an IPv6 literal with a port", "[extract_utils]") {
    CHECK(extract_uri_host("sip:alice@[2001:db8::1]:5060") == "2001:db8::1");
}

TEST_CASE("extract_uri_host strips brackets from an IPv6 literal with no port", "[extract_utils]") {
    CHECK(extract_uri_host("sip:alice@[2001:db8::1]") == "2001:db8::1");
}

TEST_CASE("extract_uri_host strips brackets from a bare IPv6 host URI with no user part", "[extract_utils]") {
    CHECK(extract_uri_host("sip:[2001:db8::1]:5060") == "2001:db8::1");
}

TEST_CASE("extract_uri_host stops at a URI parameter after a bracketed IPv6 literal", "[extract_utils]") {
    CHECK(extract_uri_host("sip:alice@[2001:db8::1]:5060;transport=udp") == "2001:db8::1");
}

TEST_CASE("make_aor composes user@host", "[extract_utils]") {
    CHECK(make_aor("alice", "sbc.local") == "alice@sbc.local");
}

TEST_CASE("extract_user_from_aor extracts the user from a bare AOR", "[extract_utils]") {
    CHECK(extract_user_from_aor("alice@sbc.local") == "alice");
    CHECK(extract_user_from_aor("sbc.local").empty());
    CHECK(extract_user_from_aor("@sbc.local").empty());
}

TEST_CASE("SetupActions matches a route source user from a registered AOR", "[setup_actions]") {
    constexpr int kRoutePort = 5070;
    constexpr char kSourceAddress[] = "198.51.100.25";
    boost::asio::io_context ioc;
    const ScopedPool pool;
    PjContext context;
    context.endpt_ = pool.endpoint();
    RoutesStore routes;
    Protocols::SipRouteSnapshot snapshot{.schema_version = 2, .table_id = "test", .version = 1, .routes = {}};
    snapshot.routes.emplace_back(
        Protocols::SipRouteRule{
            .id = "alice-source",
            .match = {.dest_pattern = "bob", .source_cidr = {}, .source_user = "alice"},
            .action = Protocols::SipRouteAction::kRoute,
            .priority = 1,
            .targets =
                {
                    {
                        .kind = Protocols::SipRouteTargetKind::kSip,
                        .address = "203.0.113.10",
                        .port = kRoutePort,
                        .codec = std::nullopt,
                    },
                    {
                        .kind = Protocols::SipRouteTargetKind::kSip,
                        .address = "203.0.113.11",
                        .port = kRoutePort,
                        .codec = std::nullopt,
                    },
                },
        });
    REQUIRE(routes.set_snapshot(std::move(snapshot)));
    UsersStore users;
    BindingStore bindings;
    const auto now = std::chrono::steady_clock::now();
    REQUIRE(
        bindings.apply_contacts(
            "alice@sbc.local",
            {Binding{
                .contact_uri_ = "sip:alice@192.0.2.25",
                .source_address_ = kSourceAddress,
                .source_port_ = 5060,
                .transport_ = "udp",
                .call_id_ = "register-1",
                .cseq_ = 1,
                .expires_at_ = now + std::chrono::minutes(1),
                .refreshed_at_ = now,
                .mirrored_at_ = {},
            }}) == BindingStore::ApplyResult::kApplied);
    CallManager manager;
    auto request = parse_rdata(pool.get(), kInviteWithSdp);
    std::memcpy(request.pkt_info.src_name, kSourceAddress, sizeof(kSourceAddress));
    auto* session = manager.create_session(
        "source-user-route",
        &context,
        EngineStores{.routes_ = &routes, .users_ = &users, .bindings_ = &bindings},
        ioc.get_executor(),
        &request);

    session->setup_actions().begin_setup();
    const auto resolution = session->setup_actions().resolve_next_route();

    CHECK(resolution.kind_ == RouteResolution::Kind::kFound);
    CHECK(resolution.attempt_.destination_ == "sip:bob@203.0.113.10:5070");
    session->clear_rdata();
    const auto successor = session->setup_actions().resolve_next_route();
    CHECK(successor.kind_ == RouteResolution::Kind::kFound);
    CHECK(successor.attempt_.destination_ == "sip:bob@203.0.113.11:5070");
    manager.schedule_remove("source-user-route");
    manager.purge_scheduled();
}

TEST_CASE("Health lookup preserves its endpoint and optional result", "[setup_actions]") {
    const SipTarget endpoint{.address_ = "203.0.113.10", .port_ = 5070};
    const SipTarget* received = nullptr;
    std::optional<TargetHealth> health =
        TargetHealth{.state_ = TargetHealthState::kDown, .consecutive_successes_ = 2, .consecutive_failures_ = 3};
    const std::function<std::optional<TargetHealth>(const SipTarget&)> lookup = [&](const SipTarget& target) {
        received = &target;
        return health;
    };
    const auto result = lookup(endpoint);
    CHECK(received == &endpoint);
    REQUIRE(result);
    const auto actual = result.value_or(TargetHealth{});
    CHECK(actual.state_ == TargetHealthState::kDown);
    CHECK(actual.consecutive_successes_ == 2);
    CHECK(actual.consecutive_failures_ == 3);
    health.reset();
    CHECK_FALSE(lookup(endpoint));
}

TEST_CASE("Call construction retains its optional health lookup by value", "[call_session][setup_actions]") {
    boost::asio::io_context ioc;
    const ScopedPool pool;
    PjContext context;
    context.endpt_ = pool.endpoint();
    CallManager manager;
    auto* unknown = manager.create_session("unknown-health", &context, EngineStores{}, ioc.get_executor(), nullptr);
    CHECK(unknown->setup_actions().resolve_next_route().kind_ == RouteResolution::Kind::kRejected);

    auto health = std::make_shared<TargetHealth>();
    const std::weak_ptr<TargetHealth> retained = health;
    std::function<std::optional<TargetHealth>(const SipTarget&)> lookup = [health](const SipTarget&) {
        return std::optional{*health};
    };
    auto* session =
        manager.create_session("known-health", &context, EngineStores{}, ioc.get_executor(), nullptr, lookup);
    lookup = {};
    health.reset();
    CHECK_FALSE(retained.expired());
    CHECK(session->setup_actions().resolve_next_route().kind_ == RouteResolution::Kind::kRejected);
    manager.schedule_remove("known-health");
    CHECK_FALSE(retained.expired());
    manager.purge_scheduled();
    CHECK(retained.expired());
}

TEST_CASE("SetupActions rechecks health between ordered attempts on the captured route", "[setup_actions]") {
    constexpr int kFirstPort = 5070;
    constexpr int kSecondPort = 5080;
    constexpr int kThirdPort = 5090;
    constexpr int kPortStep = 10;
    constexpr int kFirstTimeoutMs = 2500;
    boost::asio::io_context ioc;
    const ScopedPool pool;
    PjContext context;
    context.endpt_ = pool.endpoint();
    RoutesStore routes;
    Protocols::SipRouteSnapshot snapshot{.schema_version = 2, .table_id = "test", .version = 1, .routes = {}};
    snapshot.routes.emplace_back(
        Protocols::SipRouteRule{
            .id = "ordered-targets",
            .match = {.dest_pattern = "bob", .source_cidr = {}, .source_user = std::nullopt},
            .action = Protocols::SipRouteAction::kRoute,
            .priority = 1,
            .targets =
                {
                    {
                        .kind = Protocols::SipRouteTargetKind::kSip,
                        .address = "203.0.113.10",
                        .port = kFirstPort,
                        .codec = std::nullopt,
                        .timeout_ms = kFirstTimeoutMs,
                    },
                    {
                        .kind = Protocols::SipRouteTargetKind::kSip,
                        .address = "203.0.113.11",
                        .port = kSecondPort,
                        .codec = std::nullopt,
                        .timeout_ms = 0,
                    },
                    {
                        .kind = Protocols::SipRouteTargetKind::kSip,
                        .address = "203.0.113.12",
                        .port = kThirdPort,
                        .codec = std::nullopt,
                    },
                },
            .rewrite =
                {.strip_prefix = "b", .add_prefix = "9", .from_rewrite = std::nullopt, .to_rewrite = std::nullopt},
        });
    REQUIRE(routes.set_snapshot(snapshot));
    UsersStore users;
    BindingStore bindings;
    CallManager manager;
    auto request = parse_rdata(pool.get(), kInviteWithSdp);
    const int scenario = GENERATE(0, 1, 2, 3);
    std::vector<TargetHealthState> health(3, TargetHealthState::kUp);
    if (scenario == 0) {
        health.at(0) = TargetHealthState::kDown;
    }
    if (scenario == 3) {
        std::ranges::fill(health, TargetHealthState::kDown);
    }
    std::function<std::optional<TargetHealth>(const SipTarget&)> lookup =
        [&](const SipTarget& target) -> std::optional<TargetHealth> {
        const auto index = static_cast<std::size_t>((target.port_ - kFirstPort) / kPortStep);
        return TargetHealth{.state_ = health.at(index)};
    };
    auto* session = manager.create_session(
        "ordered-route",
        &context,
        EngineStores{.routes_ = &routes, .users_ = &users, .bindings_ = &bindings},
        ioc.get_executor(),
        &request,
        std::move(lookup));

    session->setup_actions().begin_setup();
    const auto first = session->setup_actions().resolve_next_route();
    REQUIRE(first.kind_ == RouteResolution::Kind::kFound);
    CHECK(first.attempt_.destination_ == (scenario == 0 ? "sip:9ob@203.0.113.11:5080" : "sip:9ob@203.0.113.10:5070"));
    CHECK(first.attempt_.timeout_ms_ == (scenario == 0 ? 4000 : kFirstTimeoutMs));
    CHECK(first.attempt_.has_successor_);
    CHECK(first.attempt_.failoverable_);

    snapshot.routes.front().targets.front().address = "192.0.2.99";
    snapshot.routes.front().rewrite.add_prefix = "8";
    REQUIRE(routes.set_snapshot(snapshot));
    session->clear_rdata();
    if (scenario == 0) {
        health.at(0) = TargetHealthState::kUp;
    }
    else if (scenario == 1) {
        health.at(1) = TargetHealthState::kDown;
    }
    else if (scenario == 2) {
        std::ranges::fill(health, TargetHealthState::kDown);
    }
    const auto second = session->setup_actions().resolve_next_route();
    REQUIRE(second.kind_ == RouteResolution::Kind::kFound);
    const std::vector<std::string> second_destinations{
        "sip:9ob@203.0.113.10:5070",
        "sip:9ob@203.0.113.12:5090",
        "sip:9ob@203.0.113.11:5080",
        "sip:9ob@203.0.113.11:5080",
    };
    CHECK(second.attempt_.destination_ == second_destinations.at(static_cast<std::size_t>(scenario)));
    CHECK(second.attempt_.has_successor_);
    const auto third = session->setup_actions().resolve_next_route();
    REQUIRE(third.kind_ == RouteResolution::Kind::kFound);
    CHECK(third.attempt_.destination_ == (scenario == 1 ? "sip:9ob@203.0.113.11:5080" : "sip:9ob@203.0.113.12:5090"));
    CHECK_FALSE(third.attempt_.has_successor_);
    std::ranges::fill(health, TargetHealthState::kUp);
    CHECK(session->setup_actions().resolve_next_route().kind_ == RouteResolution::Kind::kFailed);
    CHECK(session->setup_actions().resolve_next_route().kind_ == RouteResolution::Kind::kFailed);
    manager.schedule_remove("ordered-route");
    manager.purge_scheduled();
}

TEST_CASE("SetupActions applies route user rewrites only to outbound requests", "[setup_actions]") {
    const auto resolve_destination = [](Protocols::SipRouteRewrite rewrite) {
        boost::asio::io_context ioc;
        const ScopedPool pool;
        PjContext context;
        context.endpt_ = pool.endpoint();
        RoutesStore routes;
        Protocols::SipRouteSnapshot snapshot{.schema_version = 2, .table_id = "test", .version = 1, .routes = {}};
        snapshot.routes.emplace_back(
            Protocols::SipRouteRule{
                .id = "rewrite",
                .match = {.dest_pattern = "bob", .source_cidr = {}, .source_user = std::nullopt},
                .action = Protocols::SipRouteAction::kRoute,
                .priority = 1,
                .targets =
                    {{.kind = Protocols::SipRouteTargetKind::kSip,
                      .address = "203.0.113.10",
                      .port = 5070,
                      .codec = std::nullopt}},
                .rewrite = std::move(rewrite),
            });
        REQUIRE(routes.set_snapshot(std::move(snapshot)));
        UsersStore users;
        BindingStore bindings;
        CallManager manager;
        auto request = parse_rdata(pool.get(), kInviteWithSdp);
        auto* session = manager.create_session(
            "rewrite-route",
            &context,
            EngineStores{.routes_ = &routes, .users_ = &users, .bindings_ = &bindings},
            ioc.get_executor(),
            &request);

        session->setup_actions().begin_setup();
        const auto resolution = session->setup_actions().resolve_next_route();
        REQUIRE(resolution.kind_ == RouteResolution::Kind::kFound);
        manager.schedule_remove("rewrite-route");
        manager.purge_scheduled();
        return resolution.attempt_.destination_;
    };

    SECTION("a nonmatching strip prefix leaves the user intact before adding") {
        CHECK(
            resolve_destination(
                {.strip_prefix = "x", .add_prefix = "9", .from_rewrite = std::nullopt, .to_rewrite = std::nullopt}) ==
            "sip:9bob@203.0.113.10:5070");
    }
    SECTION("absent rewrites preserve the inbound user") {
        CHECK(resolve_destination({}) == "sip:bob@203.0.113.10:5070");
    }
    SECTION("empty rewrite values preserve the inbound user") {
        CHECK(
            resolve_destination(
                {.strip_prefix = "", .add_prefix = "", .from_rewrite = std::nullopt, .to_rewrite = std::nullopt}) ==
            "sip:bob@203.0.113.10:5070");
    }
}

TEST_CASE("SetupActions resolves a registered route target through its live binding", "[setup_actions]") {
    constexpr int kRegisteredPort = 5070;
    boost::asio::io_context ioc;
    const ScopedPool pool;
    PjContext context;
    context.endpt_ = pool.endpoint();
    RoutesStore routes;
    Protocols::SipRouteSnapshot snapshot{.schema_version = 2, .table_id = "test", .version = 1, .routes = {}};
    snapshot.routes.emplace_back(
        Protocols::SipRouteRule{
            .id = "registered-alice",
            .match = {.dest_pattern = "bob", .source_cidr = {}, .source_user = std::nullopt},
            .action = Protocols::SipRouteAction::kRoute,
            .priority = 1,
            .targets = {Protocols::SipRouteTarget{
                .kind = Protocols::SipRouteTargetKind::kRegistered,
                .address = "alice@sbc.local",
                .codec = std::nullopt,
            }},
        });
    REQUIRE(routes.set_snapshot(std::move(snapshot)));
    UsersStore users;
    BindingStore bindings;
    const auto now = std::chrono::steady_clock::now();
    REQUIRE(
        bindings.apply_contacts(
            "alice@sbc.local",
            {Binding{
                .contact_uri_ = "sip:alice@192.0.2.25",
                .source_address_ = "198.51.100.25",
                .source_port_ = kRegisteredPort,
                .transport_ = "udp",
                .call_id_ = "register-1",
                .cseq_ = 1,
                .expires_at_ = now + std::chrono::minutes(1),
                .refreshed_at_ = now,
                .mirrored_at_ = {},
            }}) == BindingStore::ApplyResult::kApplied);
    CallManager manager;
    auto request = parse_rdata(pool.get(), kInviteWithSdp);
    auto* session = manager.create_session(
        "registered-route",
        &context,
        EngineStores{.routes_ = &routes, .users_ = &users, .bindings_ = &bindings},
        ioc.get_executor(),
        &request);

    session->setup_actions().begin_setup();
    const auto resolution = session->setup_actions().resolve_next_route();

    CHECK(resolution.kind_ == RouteResolution::Kind::kFound);
    CHECK(resolution.attempt_.target_kind_ == Protocols::SipRouteTargetKind::kRegistered);
    CHECK(resolution.attempt_.timeout_ms_ == 4000);
    CHECK(resolution.attempt_.destination_ == "sip:bob@198.51.100.25:5070");
    CHECK_FALSE(resolution.attempt_.failoverable_);
    manager.schedule_remove("registered-route");
    manager.purge_scheduled();
}

TEST_CASE("SetupActions fails registered route targets without a live binding", "[setup_actions]") {
    boost::asio::io_context ioc;
    const ScopedPool pool;
    PjContext context;
    context.endpt_ = pool.endpoint();
    RoutesStore routes;
    Protocols::SipRouteSnapshot snapshot{.schema_version = 2, .table_id = "test", .version = 1, .routes = {}};
    snapshot.routes.emplace_back(
        Protocols::SipRouteRule{
            .id = "registered-alice",
            .match = {.dest_pattern = "bob", .source_cidr = {}, .source_user = std::nullopt},
            .action = Protocols::SipRouteAction::kRoute,
            .priority = 1,
            .targets = {Protocols::SipRouteTarget{
                .kind = Protocols::SipRouteTargetKind::kRegistered,
                .address = "alice@sbc.local",
                .codec = std::nullopt,
            }},
        });
    REQUIRE(routes.set_snapshot(std::move(snapshot)));
    UsersStore users;
    BindingStore bindings;
    CallManager manager;
    auto request = parse_rdata(pool.get(), kInviteWithSdp);
    auto* session = manager.create_session(
        "expired-registered-route",
        &context,
        EngineStores{.routes_ = &routes, .users_ = &users, .bindings_ = &bindings},
        ioc.get_executor(),
        &request);

    session->setup_actions().begin_setup();
    const auto missing_resolution = session->setup_actions().resolve_next_route();
    CHECK(missing_resolution.kind_ == RouteResolution::Kind::kFailed);

    const auto now = std::chrono::steady_clock::now();
    REQUIRE(
        bindings.apply_contacts(
            "alice@sbc.local",
            {Binding{
                .contact_uri_ = "sip:alice@192.0.2.25",
                .source_address_ = "198.51.100.25",
                .source_port_ = 5070,
                .transport_ = "udp",
                .call_id_ = "register-1",
                .cseq_ = 1,
                .expires_at_ = now - std::chrono::seconds(1),
                .refreshed_at_ = now - std::chrono::minutes(1),
                .mirrored_at_ = {},
            }}) == BindingStore::ApplyResult::kApplied);
    const auto expired_resolution = session->setup_actions().resolve_next_route();

    CHECK(expired_resolution.kind_ == RouteResolution::Kind::kFailed);
    manager.schedule_remove("expired-registered-route");
    manager.purge_scheduled();
}

TEST_CASE("CallSession retires a rejected exchange after dispatch", "[setup_sm][call_session]") {
    constexpr int kTestRoutePort = 5060;
    boost::asio::io_context ioc;
    const ScopedPool pool;
    PjContext context;
    context.endpt_ = pool.endpoint();
    RoutesStore routes;
    Protocols::SipRouteSnapshot snapshot;
    snapshot.schema_version = 2;
    snapshot.routes.emplace_back(
        Protocols::SipRouteRule{
            .id = "catch-all",
            .match = {.dest_pattern = "_.", .source_cidr = {}, .source_user = std::nullopt},
            .action = Protocols::SipRouteAction::kRoute,
            .priority = 1,
            .targets =
                {
                    Protocols::SipRouteTarget{
                        .kind = Protocols::SipRouteTargetKind::kSip,
                        .address = "192.0.2.1",
                        .port = kTestRoutePort,
                        .codec = std::nullopt,
                    },
                },
        });
    REQUIRE(routes.set_snapshot(std::move(snapshot)));
    UsersStore users;
    BindingStore bindings;
    CallManager manager;
    auto request = parse_rdata(pool.get(), kInviteWithSdp);
    // No signaling legs are installed: the malformed offer must be rejected
    // before outbound creation. This exercises the synchronous exchange-result handling,
    // real exchange actions, both runners, and deferred session retirement.
    auto* session = manager.create_session(
        "exchange-reject",
        &context,
        EngineStores{.routes_ = &routes, .users_ = &users, .bindings_ = &bindings},
        ioc.get_executor(),
        &request);
    session->setup_sm().process_event(Setup::Requested{});
    REQUIRE(session->setup_sm().is_done());
    REQUIRE_FALSE(session->setup_sm().is_established());
    REQUIRE_FALSE(session->has_exchange());
    REQUIRE(session->negotiated_offer().empty());
    REQUIRE(session->negotiated_answer().empty());
    REQUIRE(manager.find_by_call_id("exchange-reject") == nullptr);
    // Retired session remains alive until the event pump purges it. Late
    // callbacks cannot revive its released exchange or publish a commit.
    REQUIRE_FALSE(session->setup_sm().process_event(Setup::ExchangeFinished{ExchangeOutcome::kCommitted}));
    REQUIRE_FALSE(session->has_exchange());
    REQUIRE_FALSE(session->setup_sm().is_established());
    manager.purge_scheduled();
}

TEST_CASE("CallSession releases a leg's mod_data slot on destruction", "[call_session]") {
    boost::asio::io_context ioc;
    const ScopedPool pool;
    PjContext context;
    context.endpt_ = pool.endpoint();
    context.module_id_ = 0;
    RoutesStore routes;
    UsersStore users;
    BindingStore bindings;
    CallManager manager;
    auto request = parse_rdata(pool.get(), kInviteWithSdp);

    // Plain zero-initialized PJSIP structs are enough to exercise both lookup
    // slots without constructing full invite sessions or dialogs.
    pjsip_dialog caller_dialog{};
    pjsip_dialog callee_dialog{};
    pjsip_inv_session caller_inv{};
    pjsip_inv_session callee_inv{};
    caller_inv.dlg = &caller_dialog;
    callee_inv.dlg = &callee_dialog;

    auto* session = manager.create_session(
        "mod-data-release",
        &context,
        EngineStores{.routes_ = &routes, .users_ = &users, .bindings_ = &bindings},
        ioc.get_executor(),
        &request);
    session->set_inv_caller(&caller_inv);
    session->set_inv_callee(&callee_inv);
    REQUIRE(caller_inv.mod_data[0] == session);
    REQUIRE(callee_inv.mod_data[0] == session);
    REQUIRE(caller_dialog.mod_data[0] == session);
    REQUIRE(callee_dialog.mod_data[0] == session);

    manager.schedule_remove("mod-data-release");
    manager.purge_scheduled();

    // A stale invite session -- e.g. the other leg's own BYE completing after
    // this call was already torn down -- must not resolve back to the freed
    // CallSession via mod_data (see the RTP-inactivity teardown use-after-free).
    CHECK(caller_inv.mod_data[0] == nullptr);
    CHECK(callee_inv.mod_data[0] == nullptr);
    CHECK(caller_dialog.mod_data[0] == nullptr);
    CHECK(callee_dialog.mod_data[0] == nullptr);
}

TEST_CASE("CallSession detaches an outbound attempt before replacing it", "[call_session]") {
    boost::asio::io_context ioc;
    const ScopedPool pool;
    PjContext context;
    context.endpt_ = pool.endpoint();
    context.module_id_ = 0;
    RoutesStore routes;
    UsersStore users;
    BindingStore bindings;
    CallManager manager;
    auto request = parse_rdata(pool.get(), kInviteWithSdp);

    pjsip_dialog caller_dialog{};
    pjsip_dialog old_callee_dialog{};
    pjsip_dialog replacement_callee_dialog{};
    pjsip_inv_session caller_inv{};
    pjsip_inv_session old_callee_inv{};
    pjsip_inv_session replacement_callee_inv{};
    caller_inv.dlg = &caller_dialog;
    old_callee_inv.dlg = &old_callee_dialog;
    replacement_callee_inv.dlg = &replacement_callee_dialog;

    auto* session = manager.create_session(
        "mod-data-attempt-replacement",
        &context,
        EngineStores{.routes_ = &routes, .users_ = &users, .bindings_ = &bindings},
        ioc.get_executor(),
        &request);
    session->set_inv_caller(&caller_inv);
    session->set_inv_callee(&old_callee_inv);
    session->leg(Leg::kCallee).disconnected_ = true;
    session->leg(Leg::kCallee).codec_ = Sdp::AudioCodecInfo{.payload_type_ = 0, .name_ = "PCMU", .clock_rate_ = 8000};
    session->leg(Leg::kCallee).dtmf_pt_ = 101;
    session->apply_media_direction(Leg::kCallee, Sdp::MediaDirection::kInactive);

    session->discard_outbound_attempt();

    CHECK(caller_inv.mod_data[0] == session);
    CHECK(caller_dialog.mod_data[0] == session);
    CHECK(old_callee_inv.mod_data[0] == nullptr);
    CHECK(old_callee_dialog.mod_data[0] == nullptr);
    CHECK(session->inv_callee() == nullptr);
    CHECK(session->leg(Leg::kCallee).dialog_ == nullptr);
    CHECK_FALSE(session->leg(Leg::kCallee).disconnected_);
    CHECK_FALSE(session->leg(Leg::kCallee).codec_.has_value());
    CHECK_FALSE(session->leg(Leg::kCallee).dtmf_pt_.has_value());
    CHECK(session->leg(Leg::kCallee).media_direction_ == Sdp::MediaDirection::kSendRecv);

    session->discard_outbound_attempt();
    CHECK(old_callee_inv.mod_data[0] == nullptr);
    CHECK(old_callee_dialog.mod_data[0] == nullptr);

    session->set_inv_callee(&replacement_callee_inv);
    CHECK(replacement_callee_inv.mod_data[0] == session);
    CHECK(replacement_callee_dialog.mod_data[0] == session);

    manager.schedule_remove("mod-data-attempt-replacement");
    manager.purge_scheduled();

    CHECK(caller_inv.mod_data[0] == nullptr);
    CHECK(caller_dialog.mod_data[0] == nullptr);
    CHECK(replacement_callee_inv.mod_data[0] == nullptr);
    CHECK(replacement_callee_dialog.mod_data[0] == nullptr);
}

TEST_CASE("CallSession invalidates replaced outbound attempt generations", "[call_session]") {
    boost::asio::io_context ioc;
    const ScopedPool pool;
    PjContext context;
    context.endpt_ = pool.endpoint();
    RoutesStore routes;
    UsersStore users;
    BindingStore bindings;
    CallManager manager;
    auto request = parse_rdata(pool.get(), kInviteWithSdp);
    auto* session = manager.create_session(
        "attempt-generation",
        &context,
        EngineStores{.routes_ = &routes, .users_ = &users, .bindings_ = &bindings},
        ioc.get_executor(),
        &request);

    using namespace std::chrono_literals;

    const auto first_generation = session->outbound_attempt_timer().arm(1s);
    REQUIRE(first_generation == 1);
    CHECK(session->outbound_attempt_timer().is_current(first_generation.value_or(0)));

    session->discard_outbound_attempt();
    CHECK_FALSE(session->outbound_attempt_timer().is_current(first_generation.value_or(0)));

    const auto second_generation = session->outbound_attempt_timer().arm(1s);
    REQUIRE(second_generation == first_generation.value_or(0) + 1);
    CHECK_FALSE(session->outbound_attempt_timer().is_current(first_generation.value_or(0)));
    CHECK(session->outbound_attempt_timer().is_current(second_generation.value_or(0)));

    session->outbound_attempt_timer().cancel();
    CHECK_FALSE(session->outbound_attempt_timer().is_current(second_generation.value_or(0)));

    manager.schedule_remove("attempt-generation");
    manager.purge_scheduled();
}

TEST_CASE("CallSession reports only active outbound attempt deadlines", "[call_session]") {
    boost::asio::io_context ioc;
    const ScopedPool pool;
    PjContext context;
    context.endpt_ = pool.endpoint();
    RoutesStore routes;
    UsersStore users;
    BindingStore bindings;
    CallManager manager;
    auto request = parse_rdata(pool.get(), kInviteWithSdp);
    auto* session = manager.create_session(
        "attempt-deadline",
        &context,
        EngineStores{.routes_ = &routes, .users_ = &users, .bindings_ = &bindings},
        ioc.get_executor(),
        &request);

    using namespace std::chrono_literals;
    const pj_time_val no_wait{};
    const auto superseded = session->outbound_attempt_timer().arm(0ms);
    REQUIRE(superseded);
    const auto generation = session->outbound_attempt_timer().arm(0ms);
    REQUIRE(generation == superseded.value_or(0) + 1);
    CHECK(session->outbound_attempt_timer().is_current(generation.value_or(0)));
    REQUIRE(pjsip_endpt_handle_events(context.endpt_, &no_wait) == PJ_SUCCESS);
    CHECK(CallSessionTestAccess::outbound_attempt_timeout_count(*session) == 1);

    const auto replacement = session->outbound_attempt_timer().arm(0ms);
    REQUIRE(replacement);
    session->discard_outbound_attempt();
    REQUIRE(pjsip_endpt_handle_events(context.endpt_, &no_wait) == PJ_SUCCESS);
    CHECK_FALSE(session->outbound_attempt_timer().is_current(replacement.value_or(0)));
    CHECK(CallSessionTestAccess::outbound_attempt_timeout_count(*session) == 1);

    const auto cancelled = session->outbound_attempt_timer().arm(0ms);
    REQUIRE(cancelled);
    session->outbound_attempt_timer().cancel();
    REQUIRE(pjsip_endpt_handle_events(context.endpt_, &no_wait) == PJ_SUCCESS);
    CHECK_FALSE(session->outbound_attempt_timer().is_current(cancelled.value_or(0)));
    CHECK(CallSessionTestAccess::outbound_attempt_timeout_count(*session) == 1);

    const auto timer_count = pj_timer_heap_count(pjsip_endpt_get_timer_heap(context.endpt_));
    REQUIRE(session->outbound_attempt_timer().arm(0ms));
    manager.schedule_remove("attempt-deadline");
    manager.purge_scheduled();
    CHECK(pj_timer_heap_count(pjsip_endpt_get_timer_heap(context.endpt_)) == timer_count);
}

TEST_CASE("CallSession pauses RTP inactivity during hold and restarts it on resume", "[call_session][hold]") {
    boost::asio::io_context ioc;
    const ScopedPool pool;
    PjContext context;
    context.endpt_ = pool.endpoint();
    RoutesStore routes;
    UsersStore users;
    BindingStore bindings;
    CallManager manager;
    auto request = parse_rdata(pool.get(), kInviteWithSdp);

    auto* session = manager.create_session(
        "hold-inactivity",
        &context,
        EngineStores{.routes_ = &routes, .users_ = &users, .bindings_ = &bindings},
        ioc.get_executor(),
        &request);

    using namespace std::chrono_literals;
    constexpr auto timeout = 60s;
    const auto stale_time = session->media_bridge()->last_packet_time() + 61s;

    CHECK_FALSE(session->media_is_held());
    CHECK(session->rtp_inactivity_expired(stale_time, timeout));
    session->apply_media_direction(Leg::kCaller, Sdp::MediaDirection::kSendOnly);
    CHECK(session->media_is_held());
    CHECK_FALSE(session->rtp_inactivity_expired(stale_time, timeout));
    session->apply_media_direction(Leg::kCallee, Sdp::MediaDirection::kInactive);
    CHECK(session->media_is_held());
    CHECK_FALSE(session->rtp_inactivity_expired(stale_time, timeout));

    session->apply_media_direction(Leg::kCaller, Sdp::MediaDirection::kSendRecv);
    CHECK(session->media_is_held());
    const auto before_resume = session->media_bridge()->last_packet_time();
    session->apply_media_direction(Leg::kCallee, Sdp::MediaDirection::kSendRecv);
    CHECK_FALSE(session->media_is_held());
    CHECK(session->media_bridge()->last_packet_time() >= before_resume);
    const auto resume_time = session->media_bridge()->last_packet_time();
    CHECK_FALSE(session->rtp_inactivity_expired(resume_time + 59s, timeout));
    CHECK(session->rtp_inactivity_expired(resume_time + timeout, timeout));

    session->apply_media_direction(Leg::kCaller, Sdp::MediaDirection::kRecvOnly);
    CHECK_FALSE(session->media_is_held());
    session->apply_media_direction(Leg::kCallee, Sdp::MediaDirection::kRecvOnly);
    CHECK(session->media_is_held());
    CHECK_FALSE(session->rtp_inactivity_expired(stale_time, timeout));

    const auto before_recvonly_resume = session->media_bridge()->last_packet_time();
    session->apply_media_direction(Leg::kCaller, Sdp::MediaDirection::kSendRecv);
    CHECK_FALSE(session->media_is_held());
    CHECK(session->media_bridge()->last_packet_time() >= before_recvonly_resume);
    const auto recvonly_resume_time = session->media_bridge()->last_packet_time();
    CHECK_FALSE(session->rtp_inactivity_expired(recvonly_resume_time + 59s, timeout));
    CHECK(session->rtp_inactivity_expired(recvonly_resume_time + timeout, timeout));

    manager.schedule_remove("hold-inactivity");
    manager.purge_scheduled();
}

TEST_CASE("CallSession tracks consecutive hold periods and cancels expiry on termination", "[call_session][hold]") {
    boost::asio::io_context ioc;
    const ScopedPool pool;
    PjContext context;
    context.endpt_ = pool.endpoint();
    constexpr int kHoldLimitSeconds = 60;
    context.config_.max_hold_duration_s_ = kHoldLimitSeconds;
    RoutesStore routes;
    UsersStore users;
    BindingStore bindings;
    CallManager manager;
    auto request = parse_rdata(pool.get(), kInviteWithSdp);
    auto* session = manager.create_session(
        "hold-timeout",
        &context,
        EngineStores{.routes_ = &routes, .users_ = &users, .bindings_ = &bindings},
        ioc.get_executor(),
        &request);

    using namespace std::chrono_literals;
    auto& hold_started_at = CallSessionTestAccess::hold_started_at(*session);
    const auto expired_start = std::chrono::steady_clock::now() - 2min;

    CallSessionTestAccess::negotiate(*session);
    REQUIRE_FALSE(session->setup_sm().is_established());
    session->apply_media_direction(Leg::kCaller, Sdp::MediaDirection::kSendOnly);
    CHECK_FALSE(hold_started_at.has_value());
    CHECK_FALSE(session->hold_timeout_expired());

    const auto before_establishment = std::chrono::steady_clock::now();
    REQUIRE(session->setup_sm().process_event(Setup::ExchangeFinished{ExchangeOutcome::kCommitted}));
    REQUIRE(session->setup_sm().is_established());
    CHECK(session->media_is_held());
    REQUIRE(hold_started_at.value_or(expired_start) >= before_establishment);
    CHECK_FALSE(session->hold_timeout_expired());

    SECTION("expiry persists until resume and a new hold gets a fresh deadline") {
        hold_started_at = expired_start;
        CHECK(session->hold_timeout_expired());
        CHECK(session->hold_timeout_expired());

        session->apply_media_direction(Leg::kCallee, Sdp::MediaDirection::kInactive);
        CHECK(session->hold_timeout_expired());
        session->apply_media_direction(Leg::kCaller, Sdp::MediaDirection::kSendRecv);
        CHECK(session->hold_timeout_expired());
        session->apply_media_direction(Leg::kCallee, Sdp::MediaDirection::kSendRecv);
        CHECK_FALSE(hold_started_at.has_value());
        CHECK_FALSE(session->hold_timeout_expired());

        session->apply_media_direction(Leg::kCallee, Sdp::MediaDirection::kSendOnly);
        REQUIRE(hold_started_at.has_value());
        CHECK(*hold_started_at > expired_start);
        CHECK_FALSE(session->hold_timeout_expired());
        hold_started_at = expired_start;
        CHECK(session->hold_timeout_expired());
        session->report_call_terminated(Protocols::CallStatus::kSuccess, std::nullopt);
        CHECK_FALSE(hold_started_at.has_value());
        CHECK_FALSE(session->hold_timeout_expired());
    }

    SECTION("termination cancels a hold before its deadline") {
        session->report_call_terminated(Protocols::CallStatus::kSuccess, std::nullopt);
        CHECK_FALSE(hold_started_at.has_value());
        CHECK_FALSE(session->hold_timeout_expired());
    }

    SECTION("resuming before expiry cancels the deadline") {
        session->apply_media_direction(Leg::kCaller, Sdp::MediaDirection::kSendRecv);
        CHECK_FALSE(hold_started_at.has_value());
        CHECK_FALSE(session->hold_timeout_expired());
    }

    SECTION("a zero limit disables expiry for a held call") {
        context.config_.max_hold_duration_s_ = 0;
        hold_started_at = expired_start;
        CHECK(session->media_is_held());
        CHECK_FALSE(session->hold_timeout_expired());
    }

    manager.schedule_remove("hold-timeout");
    manager.purge_scheduled();
    ioc.restart();
    ioc.run();
}

TEST_CASE("CallSession reports media-peer changes before answer", "[call_session][call_events]") {
    boost::asio::io_context ioc;
    RecordingCallEventSink events;
    const ScopedPool pool;
    PjContext context;
    context.endpt_ = pool.endpoint();
    context.call_events_ = &events;
    CallManager manager;
    auto request = parse_rdata(pool.get(), kInviteWithSdp);
    auto* session = manager.create_session("call-a", &context, EngineStores{}, ioc.get_executor(), &request);

    session->report_media_peer("call-b");
    REQUIRE(events.updates_.size() == 1);
    CHECK(events.updates_.front().media_peer_call_id == "call-b");

    session->report_call_answered();
    REQUIRE(events.updates_.size() == 2);
    CHECK(events.updates_.back().sip_call_id == "call-a");
    CHECK(events.updates_.back().media_peer_call_id == "call-b");

    session->report_media_peer("call-b");
    CHECK(events.updates_.size() == 2);

    session->report_media_peer(std::nullopt);
    REQUIRE(events.updates_.size() == 3);
    CHECK_FALSE(events.updates_.back().media_peer_call_id.has_value());

    manager.schedule_remove("call-a");
    manager.purge_scheduled();
}

TEST_CASE("CallManager links reciprocal media peers", "[call_manager][call_events]") {
    boost::asio::io_context ioc;
    RecordingCallEventSink events;
    const ScopedPool pool;
    PjContext context;
    context.endpt_ = pool.endpoint();
    context.call_events_ = &events;
    CallManager manager;
    auto request = parse_rdata(pool.get(), kInviteWithSdp);
    auto* first = manager.create_session("call-a", &context, EngineStores{}, ioc.get_executor(), &request);
    auto* second = manager.create_session("call-b", &context, EngineStores{}, ioc.get_executor(), &request);

    first->report_call_answered();
    second->report_call_answered();
    events.updates_.clear();

    manager.link_media_peers(*first, *second);

    REQUIRE(events.updates_.size() == 2);
    CHECK(events.updates_[0].sip_call_id == "call-a");
    CHECK(events.updates_[0].media_peer_call_id == "call-b");
    CHECK(events.updates_[1].sip_call_id == "call-b");
    CHECK(events.updates_[1].media_peer_call_id == "call-a");

    events.updates_.clear();
    manager.schedule_remove("call-b");
    REQUIRE(events.updates_.size() == 1);
    CHECK(events.updates_.front().sip_call_id == "call-a");
    CHECK_FALSE(events.updates_.front().media_peer_call_id.has_value());

    manager.schedule_remove("call-a");
    manager.purge_scheduled();
}

} // namespace SbcEngine
