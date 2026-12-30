#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <barrier>
#include <thread>
#include <format>
#include <memory>
#include <string_view>

#include <boost/asio/io_context.hpp>
#include <pjlib-util.h>

#include "core/settings.hpp"
#include "sip/registrar/auth/register_auth_lockout_tracker.hpp"
#include "sip/registrar/registrar_actions.hpp"
#include "sip/registrar/users_store.hpp"

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,bugprone-unchecked-optional-access)

namespace SbcEngine {

struct RegistrarActionsTestAccess {
    static const RegisterAuthLockoutTracker<std::string>& tracker(const RegistrarActions& actions) {
        return actions.authenticator_.ip_lockout_tracker_;
    }

    static bool account_blocked_at(const RegistrarActions& actions, std::chrono::steady_clock::time_point now) {
        return actions.authenticator_.account_lockout_tracker_.is_blocked(
            {.source_ip_ = "192.0.2.1", .digest_username_ = "Alice", .realm_ = "example.com"},
            now);
    }

    static std::chrono::steady_clock::time_point latest_failure_expiry(const RegistrarActions& actions) {
        return actions.authenticator_.failed_registers_.back().expires_at_;
    }

    static std::size_t cached_digest_response_count() {
        RegisterAuthenticator::FailedRegisterCache cache;
        const RegisterAuthenticator::FailedRegister entry{
            .key_ =
                {
                    .account_ = {.source_ip_ = "192.0.2.1", .digest_username_ = "Alice", .realm_ = "example.com"},
                    .transaction_key_ = "transaction",
                    .cseq_ = 1,
                    .digest_response_ = "first",
                },
            .expires_at_ = {},
        };
        cache.push_back(entry);
        auto second = entry;
        second.key_.digest_response_ = "second";
        cache.push_back(second);
        cache.push_back(entry);
        cache.push_back(second);
        return cache.size();
    }

    static std::size_t failure_count(const RegistrarActions& actions) {
        return actions.authenticator_.failed_registers_.size();
    }
};

namespace {

constexpr auto kEpoch = std::chrono::steady_clock::time_point{};
constexpr RegisterAuthLockoutPolicy kIpLockoutPolicy{
    .failure_limit_ = 5,
    .lockout_duration_ = std::chrono::minutes{5},
    .capacity_ = 4096,
};

Binding make_binding(
    std::chrono::steady_clock::time_point refreshed_at,
    std::chrono::seconds granted,
    std::chrono::steady_clock::time_point mirrored_at) {
    return Binding{
        .contact_uri_ = "sip:alice@10.0.0.1:5060",
        .source_address_ = "10.0.0.1",
        .source_port_ = 5060,
        .transport_ = "udp",
        .call_id_ = "call-1",
        .cseq_ = 1,
        .expires_at_ = refreshed_at + granted,
        .refreshed_at_ = refreshed_at,
        .mirrored_at_ = mirrored_at};
}

constexpr std::string_view kSourceIp = "192.0.2.1";
constexpr std::string_view kWrongDigest = "00000000000000000000000000000000";
constexpr std::string_view kValidDigest = "b82f15ad271d0baf70bc639d3a26243b";
constexpr std::string_view kOtherRealmValidDigest = "31a8dafd6ed6ca73cf8e55b503cb022d";

std::string authorization(
    std::string_view username,
    std::string_view realm,
    std::string_view digest,
    std::string_view algorithm = "MD5") {
    return std::format(
        "Authorization: Digest username=\"{}\", realm=\"{}\", nonce=\"nonce\", uri=\"sip:example.com\", "
        "response=\"{}\", algorithm={}\r\n",
        username,
        realm,
        digest,
        algorithm);
}

// Owns a PJSIP parser and registrar for exercising REGISTER handling without network I/O.
class RegistrarAuthFixture {
public:
    RegistrarAuthFixture() {
        REQUIRE(pj_init() == PJ_SUCCESS);
        REQUIRE(pjlib_util_init() == PJ_SUCCESS);
        pj_caching_pool_init(&caching_pool_, &pj_pool_factory_default_policy, 0);
        REQUIRE(pjsip_endpt_create(&caching_pool_.factory, "registrar_test", &endpoint_) == PJ_SUCCESS);
        users_.set_snapshot({
            .users =
                {
                    {.username = "Alice", .realm = "example.com", .ha1 = "d57d64789440163c3141fca252a7d1b7"},
                    {.username = "Alice", .realm = "other.example", .ha1 = "5c394352531a1712226c6fc34a27bcdc"},
                },
        });
    }

    ~RegistrarAuthFixture() {
        pjsip_endpt_destroy(endpoint_);
        pj_caching_pool_destroy(&caching_pool_);
        pj_shutdown();
    }

    RegistrarAuthFixture(const RegistrarAuthFixture&) = delete;
    RegistrarAuthFixture& operator=(const RegistrarAuthFixture&) = delete;
    RegistrarAuthFixture(RegistrarAuthFixture&&) = delete;
    RegistrarAuthFixture& operator=(RegistrarAuthFixture&&) = delete;

    bool handle(
        std::string_view branch,
        int cseq,
        std::string_view headers,
        std::string_view to_aor = "Alice@example.com",
        int source_port = 5060,
        std::string_view source_ip = kSourceIp) {
        auto request = std::format(
            "REGISTER sip:example.com SIP/2.0\r\n"
            "Via: SIP/2.0/UDP 127.0.0.1:5060;branch=z9hG4bK{}\r\n"
            "To: <sip:{}>\r\n"
            "From: <sip:Alice@example.com>;tag=from-tag\r\n"
            "Call-ID: registrar-test\r\n"
            "CSeq: {} REGISTER\r\n"
            "{}Content-Length: 0\r\n\r\n",
            branch,
            to_aor,
            cseq,
            headers);
        const auto release_pool = [this](pj_pool_t* pool) { pjsip_endpt_release_pool(endpoint_, pool); };
        std::unique_ptr<pj_pool_t, decltype(release_pool)> pool(
            pjsip_endpt_create_pool(endpoint_, "register", 4096, 4096),
            release_pool);
        REQUIRE(pool != nullptr);
        pjsip_rx_data rdata{};
        rdata.tp_info.pool = pool.get();
        rdata.msg_info.msg_buf = request.data();
        rdata.msg_info.len = static_cast<int>(request.size());
        std::ranges::copy(source_ip, std::begin(rdata.pkt_info.src_name));
        rdata.pkt_info.src_port = source_port;
        REQUIRE(pjsip_parse_rdata(request.data(), request.size(), &rdata) != nullptr);
        const bool blocked = actions_.is_locked_out(&rdata);
        if (!blocked) {
            actions_.handle(&rdata);
        }
        return blocked;
    }

    [[nodiscard]] bool ip_blocked(std::string_view source_ip = kSourceIp) const {
        return RegistrarActionsTestAccess::tracker(actions_).is_blocked(
            std::string(source_ip),
            std::chrono::steady_clock::now());
    }

    [[nodiscard]] std::uint64_t registered_users() const { return registration_metrics_.snapshot().registered_users_; }

    void refresh_metrics(std::chrono::steady_clock::time_point now) { actions_.refresh_metrics(now); }

    void set_lockouts(const RegistrarSettings& settings) { actions_.set_lockouts(settings); }

    [[nodiscard]] bool account_blocked_at(std::chrono::steady_clock::time_point now) const {
        return RegistrarActionsTestAccess::account_blocked_at(actions_, now);
    }

    [[nodiscard]] bool ip_blocked_at(std::chrono::steady_clock::time_point now) const {
        return RegistrarActionsTestAccess::tracker(actions_).is_blocked(std::string(kSourceIp), now);
    }

    [[nodiscard]] std::size_t failure_count() const { return RegistrarActionsTestAccess::failure_count(actions_); }

    [[nodiscard]] std::chrono::steady_clock::time_point latest_failure_expiry() const {
        return RegistrarActionsTestAccess::latest_failure_expiry(actions_);
    }

    void sweep_authentication(std::chrono::steady_clock::time_point now) { actions_.sweep_authentication(now); }

    [[nodiscard]] std::vector<Binding> live_bindings(const std::string& aor) const {
        return bindings_.find_live(aor, std::chrono::steady_clock::now());
    }

private:
    pj_caching_pool caching_pool_{};
    pjsip_endpoint* endpoint_ = nullptr;
    UsersStore users_;
    RegistrationMetrics registration_metrics_;
    BindingStore bindings_;
    RegistrarConfig config_{.min_expires_s_ = 60, .max_expires_s_ = 120, .binding_sweep_interval_s_ = 0};
    RegistrarActions actions_{nullptr, &users_, &bindings_, &config_, registration_metrics_};
};

} // namespace

TEST_CASE("UsersStore tracks enabled realms across snapshot replacements", "[registrar_actions]") {
    UsersStore users;
    CHECK_FALSE(users.is_local_domain("example.com"));
    users.set_snapshot({
        .users =
            {
                {.username = "Alice", .realm = "example.com", .ha1 = {}, .enabled = false},
                {.username = "Bob", .realm = "example.com", .ha1 = {}},
                {.username = "Carol", .realm = "removed.example", .ha1 = {}},
            },
    });
    CHECK(users.is_local_domain("example.com"));
    CHECK(users.is_local_domain("removed.example"));

    users.set_snapshot({
        .users =
            {
                {.username = "Bob", .realm = "example.com", .ha1 = {}, .enabled = false},
                {.username = "Carol", .realm = "new.example", .ha1 = {}},
            },
    });
    CHECK_FALSE(users.is_local_domain("example.com"));
    CHECK_FALSE(users.is_local_domain("removed.example"));
    CHECK(users.is_local_domain("new.example"));
}

TEST_CASE("RegistrarActions::should_mirror always mirrors a brand new binding", "[registrar_actions]") {
    const auto now = kEpoch + std::chrono::seconds(1000);
    const auto incoming = make_binding(now, std::chrono::seconds(3600), kEpoch);
    CHECK(RegistrarActions::should_mirror(std::nullopt, incoming, /*removed=*/false, now));
}

TEST_CASE("RegistrarActions::should_mirror always mirrors a removed binding", "[registrar_actions]") {
    const auto now = kEpoch + std::chrono::seconds(1000);
    const auto previous =
        make_binding(now - std::chrono::seconds(30), std::chrono::seconds(3600), now - std::chrono::seconds(30));
    const auto incoming = make_binding(now, std::chrono::seconds(3600), kEpoch);
    CHECK(RegistrarActions::should_mirror(previous, incoming, /*removed=*/true, now));
}

TEST_CASE(
    "RegistrarActions::should_mirror mirrors when the source address/port/transport changed",
    "[registrar_actions]") {
    const auto now = kEpoch + std::chrono::seconds(1000);
    auto previous =
        make_binding(now - std::chrono::seconds(30), std::chrono::seconds(3600), now - std::chrono::seconds(30));
    auto incoming = make_binding(now, std::chrono::seconds(3600), kEpoch);
    incoming.source_port_ = 5061;
    CHECK(RegistrarActions::should_mirror(previous, incoming, /*removed=*/false, now));
}

TEST_CASE(
    "RegistrarActions::should_mirror skips a plain refresh mirrored well within half the granted lifetime",
    "[registrar_actions]") {
    const auto now = kEpoch + std::chrono::seconds(1000);
    // Mirrored 30s ago, granted 3600s -- nowhere near the 1800s half-lifetime floor.
    const auto previous =
        make_binding(now - std::chrono::seconds(30), std::chrono::seconds(3600), now - std::chrono::seconds(30));
    const auto incoming = make_binding(now, std::chrono::seconds(3600), kEpoch);
    CHECK_FALSE(RegistrarActions::should_mirror(previous, incoming, /*removed=*/false, now));
}

TEST_CASE(
    "RegistrarActions::should_mirror mirrors a plain refresh once the prior mirror is over half the granted "
    "lifetime old",
    "[registrar_actions]") {
    const auto now = kEpoch + std::chrono::seconds(1000);
    // Mirrored 1900s ago, granted 3600s -- past the 1800s half-lifetime floor.
    const auto previous =
        make_binding(now - std::chrono::seconds(1900), std::chrono::seconds(3600), now - std::chrono::seconds(1900));
    const auto incoming = make_binding(now, std::chrono::seconds(3600), kEpoch);
    CHECK(RegistrarActions::should_mirror(previous, incoming, /*removed=*/false, now));
}

// Regression test for issue #247: BindingStore::sweep() was implemented but
// never wired up to run periodically anywhere in production. find_live()
// filters expired contacts out at read time regardless of whether sweep()
// ever ran, so this can't just check find_live() -- instead it relies on
// apply_contacts()'s own Call-ID/CSeq conflict check, which only fires while
// the swept-out AOR's old binding is still in the store.
TEST_CASE("RegistrarActions binding-sweep timer drops an expired binding once it fires", "[registrar_actions]") {
    boost::asio::io_context ioc;
    RegistrationMetrics registration_metrics;
    BindingStore store;
    RegistrarConfig config{.min_expires_s_ = 60, .max_expires_s_ = 120, .binding_sweep_interval_s_ = 0};
    RegistrarActions actions(nullptr, nullptr, &store, &config, registration_metrics);

    const std::string aor = "sip:alice@example.com";
    const auto now = std::chrono::steady_clock::now();
    store.apply_contacts(
        aor,
        {Binding{
            .contact_uri_ = "sip:alice@10.0.0.1:5060",
            .source_address_ = "10.0.0.1",
            .source_port_ = 5060,
            .transport_ = "udp",
            .call_id_ = "call-1",
            .cseq_ = 5,
            .expires_at_ = now + std::chrono::milliseconds(10),
            .refreshed_at_ = now,
            .mirrored_at_ = {}}});

    actions.refresh_metrics(now);
    REQUIRE(registration_metrics.snapshot().registered_users_ == 1);

    actions.start_binding_sweep_timer(ioc.get_executor(), std::chrono::milliseconds(20));
    ioc.run_for(std::chrono::milliseconds(150));
    actions.process_pending_binding_sweep();
    CHECK(registration_metrics.snapshot().registered_users_ == 1);
    actions.refresh_metrics(now + std::chrono::seconds(1));
    CHECK(registration_metrics.snapshot().registered_users_ == 0);

    // Same Call-ID, a lower CSeq than the swept binding's -- apply_contacts()
    // would reject this as a conflict (RFC 3261 10.3 step 7) if the old
    // binding were still in the store, since existing_contacts would be
    // non-null and conflicts() would trip on the non-increasing CSeq.
    const auto later = std::chrono::steady_clock::now();
    const auto result = store.apply_contacts(
        aor,
        {Binding{
            .contact_uri_ = "sip:alice@10.0.0.1:5060",
            .source_address_ = "10.0.0.1",
            .source_port_ = 5060,
            .transport_ = "udp",
            .call_id_ = "call-1",
            .cseq_ = 1,
            .expires_at_ = later + std::chrono::seconds(60),
            .refreshed_at_ = later,
            .mirrored_at_ = {}}});
    CHECK(result == BindingStore::ApplyResult::kApplied);
}

TEST_CASE("RegistrarActions tracks only failed local Digest credentials", "[registrar_actions]") {
    RegistrarAuthFixture registrar;
    registrar.handle("challenge", 1, "");
    registrar.handle("wrong-realm", 1, authorization("Alice", "remote.example", kWrongDigest));
    registrar.handle("nonlocal", 1, authorization("Alice", "example.com", kWrongDigest), "Alice@remote.example");
    registrar.handle("unsupported-algorithm", 1, authorization("Alice", "example.com", kWrongDigest, "unsupported"));
    registrar.handle("aor-mismatch", 1, authorization("Alice", "example.com", kValidDigest), "Bob@example.com");
    REQUIRE(registrar.failure_count() == 0);

    const auto wrong_realm = authorization("Bob", "remote.example", kWrongDigest);
    const auto invalid_digest = authorization("Alice", "example.com", kWrongDigest);
    for (int cseq = 1; cseq <= 4; ++cseq) {
        registrar.handle("invalid-digest", cseq, wrong_realm + invalid_digest);
    }
    REQUIRE(registrar.failure_count() == 4);
    CHECK_FALSE(registrar.ip_blocked());
    registrar.handle("unknown-account", 1, authorization("Carol", "example.com", kWrongDigest));
    CHECK(registrar.failure_count() == 5);
    CHECK_FALSE(registrar.ip_blocked());
}

TEST_CASE("RegistrarActions applies custom REGISTER lockout policies", "[registrar_actions]") {
    using namespace std::chrono_literals;
    RegistrarAuthFixture registrar;
    registrar.set_lockouts({
        .ip_lockout = {.failure_limit = 3, .lockout_duration_s = 45},
        .account_lockout = {.failure_limit = 2, .lockout_duration_s = 20},
    });

    const auto alice = authorization("Alice", "example.com", kWrongDigest);
    CHECK_FALSE(registrar.handle("alice", 1, alice));
    CHECK_FALSE(registrar.handle("alice", 2, alice));
    CHECK(registrar.handle("alice", 3, alice));
    CHECK_FALSE(registrar.ip_blocked());
    CHECK_FALSE(registrar.handle("bob", 1, authorization("Bob", "example.com", kWrongDigest)));
    CHECK(registrar.handle("challenge", 1, ""));

    const auto now = std::chrono::steady_clock::now();
    CHECK(registrar.account_blocked_at(now + 10s));
    CHECK_FALSE(registrar.account_blocked_at(now + 20s));
    CHECK(registrar.ip_blocked_at(now + 30s));
    CHECK_FALSE(registrar.ip_blocked_at(now + 45s));
}

TEST_CASE("RegistrarActions clamps negative REGISTER lockout settings to zero", "[registrar_actions]") {
    RegistrarAuthFixture registrar;
    registrar.set_lockouts({
        .ip_lockout = {.failure_limit = -1, .lockout_duration_s = 45},
        .account_lockout = {.failure_limit = 1, .lockout_duration_s = -1},
    });

    CHECK_FALSE(registrar.handle("alice", 1, authorization("Alice", "example.com", kWrongDigest)));
    CHECK(registrar.ip_blocked());
    CHECK_FALSE(registrar.account_blocked_at(std::chrono::steady_clock::now()));
}

TEST_CASE("RegistrarActions updates bindings for the authenticated AOR", "[registrar_actions]") {
    RegistrarAuthFixture registrar;
    registrar.handle(
        "register",
        1,
        authorization("Alice", "example.com", kValidDigest) + "Contact: <sip:Alice@192.0.2.1>\r\n");

    const auto bindings = registrar.live_bindings("Alice@example.com");
    REQUIRE(bindings.size() == 1);
    CHECK(bindings.front().contact_uri_ == "<sip:Alice@192.0.2.1>");
    CHECK(registrar.failure_count() == 0);
}

TEST_CASE("RegistrarActions selects the Digest username for the local realm", "[registrar_actions]") {
    RegistrarAuthFixture registrar;
    const auto remote_credentials = authorization("Bob", "remote.example", kWrongDigest);
    const auto local_credentials = authorization("Alice", "example.com", kValidDigest);
    registrar.handle("register", 1, remote_credentials + local_credentials + "Contact: <sip:Alice@192.0.2.1>\r\n");

    CHECK(registrar.live_bindings("Alice@example.com").size() == 1);
}

TEST_CASE("RegistrarActions accepts valid credentials after four failed REGISTERs", "[registrar_actions]") {
    RegistrarAuthFixture registrar;
    const auto wrong_credentials = authorization("Alice", "example.com", kWrongDigest);
    for (int cseq = 1; cseq <= 4; ++cseq) {
        registrar.handle("wrong-credentials", cseq, wrong_credentials);
    }
    REQUIRE(registrar.failure_count() == 4);
    REQUIRE_FALSE(registrar.ip_blocked());

    registrar.handle(
        "correct-credentials",
        5,
        authorization("Alice", "example.com", kValidDigest) + "Contact: <sip:Alice@192.0.2.1>\r\n");

    CHECK(registrar.live_bindings("Alice@example.com").size() == 1);
    CHECK(registrar.failure_count() == 4);
    CHECK_FALSE(registrar.ip_blocked());
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE("REGISTER success clears only its pair history and preserves failure deduplication", "[registrar_actions]") {
    RegistrarAuthFixture registrar;
    const auto wrong_credentials = authorization("Alice", "example.com", kWrongDigest);
    for (int cseq = 1; cseq <= 4; ++cseq) {
        CHECK_FALSE(registrar.handle("wrong", cseq, wrong_credentials));
    }
    CHECK_FALSE(registrar.handle("correct", 1, authorization("Alice", "example.com", kValidDigest)));
    CHECK_FALSE(registrar.handle("wrong", 1, wrong_credentials));
    REQUIRE(registrar.failure_count() == 4);

    for (int cseq = 5; cseq <= 9; ++cseq) {
        CHECK_FALSE(registrar.handle("wrong", cseq, wrong_credentials));
    }
    CHECK(registrar.handle("wrong", 10, wrong_credentials));

    for (int cseq = 10; cseq <= 29; ++cseq) {
        CHECK_FALSE(registrar.handle("other", cseq, authorization(std::to_string(cseq), "example.com", kWrongDigest)));
    }
    CHECK_FALSE(registrar.ip_blocked());
    CHECK_FALSE(registrar.handle("challenge", 1, ""));
    CHECK_FALSE(registrar.handle("other", 30, authorization("Bob", "example.com", kWrongDigest)));
    CHECK(registrar.ip_blocked());
    CHECK(registrar.handle("challenge", 2, ""));
    CHECK(registrar.handle("correct", 2, authorization("Alice", "example.com", kValidDigest)));
    CHECK(registrar.failure_count() == 30);
}

TEST_CASE("REGISTER lockout and successful authentication are scoped to the account realm", "[registrar_actions]") {
    RegistrarAuthFixture registrar;
    const auto wrong_credentials = authorization("Alice", "example.com", kWrongDigest);
    const auto other_realm_registration =
        authorization("Alice", "other.example", kOtherRealmValidDigest) + "Contact: <sip:Alice@192.0.2.1>\r\n";
    for (int cseq = 1; cseq <= 4; ++cseq) {
        registrar.handle("wrong", cseq, wrong_credentials);
    }

    registrar.handle("other-realm", 1, other_realm_registration, "Alice@other.example");
    CHECK(registrar.live_bindings("Alice@other.example").size() == 1);

    registrar.handle("wrong", 5, wrong_credentials);
    CHECK(registrar.handle("locked", 1, authorization("Alice", "example.com", kValidDigest)));
    CHECK_FALSE(registrar.handle("other-realm", 2, other_realm_registration, "Alice@other.example"));
    const auto bindings = registrar.live_bindings("Alice@other.example");
    REQUIRE(bindings.size() == 1);
    CHECK(bindings.front().cseq_ == 2);
}

TEST_CASE("RegistrarActions excludes challenges and AOR mismatches from the failure threshold", "[registrar_actions]") {
    RegistrarAuthFixture registrar;
    const std::string contact = "Contact: <sip:Alice@192.0.2.1>\r\n";
    const auto valid_credentials = authorization("Alice", "example.com", kValidDigest);
    for (int cseq = 1; cseq <= 5; ++cseq) {
        registrar.handle("challenge-only", cseq, contact);
        registrar.handle("aor-mismatch", cseq, valid_credentials + contact, "Bob@example.com");
    }

    CHECK(registrar.failure_count() == 0);
    CHECK_FALSE(registrar.ip_blocked());
    CHECK(registrar.live_bindings("Alice@example.com").empty());
    CHECK(registrar.live_bindings("Bob@example.com").empty());
}

TEST_CASE("REGISTER failure cache distinguishes Digest responses", "[registrar_actions]") {
    CHECK(RegistrarActionsTestAccess::cached_digest_response_count() == 2);
}

TEST_CASE("REGISTER failure cache distinguishes Digest usernames and local realms", "[registrar_actions]") {
    RegistrarAuthFixture registrar;
    registrar.handle("shared", 1, authorization("Alice", "example.com", kWrongDigest));
    registrar.handle("shared", 1, authorization("alice", "example.com", kWrongDigest));
    registrar.handle("shared", 1, authorization("Alice", "other.example", kWrongDigest), "Alice@other.example");

    CHECK(registrar.failure_count() == 3);
}

TEST_CASE("REGISTER failure cache ignores Digest response casing", "[registrar_actions]") {
    RegistrarAuthFixture registrar;
    registrar.handle("shared", 1, authorization("Alice", "example.com", "abcdef00000000000000000000000000"));
    registrar.handle("shared", 1, authorization("Alice", "example.com", "ABCDEF00000000000000000000000000"));

    CHECK(registrar.failure_count() == 1);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE("RegistrarActions deduplicates failed REGISTERs by UAS key and CSeq", "[registrar_actions]") {
    RegistrarAuthFixture registrar;
    const auto headers = authorization("Alice", "example.com", kWrongDigest);
    for (int port = 5060; port < 5065; ++port) {
        registrar.handle("original", 1, headers, "Alice@example.com", port);
    }
    registrar.handle("ORIGINAL", 1, headers);
    REQUIRE(registrar.failure_count() == 1);
    CHECK_FALSE(registrar.ip_blocked());

    registrar.handle("original", 2, headers);
    registrar.handle("other", 1, headers);
    registrar.handle("other", 2, headers);
    CHECK(registrar.failure_count() == 4);
    CHECK_FALSE(registrar.ip_blocked());
    registrar.handle("other", 3, headers);
    CHECK(registrar.failure_count() == 5);
    CHECK(registrar.handle("blocked", 1, headers, "Alice@example.com", 5070));
    CHECK_FALSE(registrar.handle("challenge-after-pair-lock", 1, ""));
    CHECK_FALSE(registrar.handle("case-sensitive", 1, authorization("alice", "example.com", kWrongDigest)));
    CHECK(registrar.failure_count() == 6);
    CHECK_FALSE(registrar.ip_blocked());
}

TEST_CASE("RegistrarActions counts matching failed REGISTERs separately per source IP", "[registrar_actions]") {
    RegistrarAuthFixture registrar;
    constexpr std::string_view kSecondIp = "192.0.2.2";
    const auto headers = authorization("Alice", "example.com", kWrongDigest);
    for (int cseq = 1; cseq <= 4; ++cseq) {
        registrar.handle("shared", cseq, headers);
        registrar.handle("shared", cseq, headers, "Alice@example.com", 5060, kSecondIp);
    }

    CHECK_FALSE(registrar.ip_blocked());
    CHECK_FALSE(registrar.ip_blocked(kSecondIp));

    registrar.handle("shared", 5, headers);
    CHECK(registrar.handle("pair-probe", 1, headers));
    CHECK_FALSE(registrar.ip_blocked(kSecondIp));

    registrar.handle("shared", 5, headers, "Alice@example.com", 5060, kSecondIp);
    CHECK(registrar.handle("pair-probe", 1, headers, "Alice@example.com", 5060, kSecondIp));
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE("RegistrarActions expires failed REGISTERs with binding sweeping disabled", "[registrar_actions]") {
    RegistrarAuthFixture registrar;
    const auto headers = authorization("Alice", "example.com", kWrongDigest);
    for (int cseq = 1; cseq <= 5; ++cseq) {
        registrar.handle("old", cseq, headers);
    }
    REQUIRE(registrar.failure_count() == 5);
    REQUIRE(registrar.handle("pair-probe", 1, headers));
    const auto expiry = registrar.latest_failure_expiry();

    registrar.handle("recent", 1, authorization("Bob", "example.com", kWrongDigest));
    const auto recent_expiry = registrar.latest_failure_expiry();
    REQUIRE(recent_expiry > expiry);

    registrar.sweep_authentication(expiry - std::chrono::steady_clock::duration{1});
    CHECK(registrar.failure_count() >= 2);
    registrar.sweep_authentication(expiry);
    CHECK(registrar.failure_count() == 1);
    CHECK(registrar.handle("pair-probe", 1, headers));

    registrar.handle("recent", 1, authorization("Bob", "example.com", kWrongDigest));
    CHECK(registrar.latest_failure_expiry() == recent_expiry);
    registrar.sweep_authentication(recent_expiry);
    CHECK(registrar.failure_count() == 0);
    CHECK(registrar.handle("pair-probe", 1, headers));
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE("RegistrarActions evicts the oldest failed REGISTER when the cache is full", "[registrar_actions]") {
    RegistrarAuthFixture registrar;
    constexpr int kCapacity = 16384;
    const auto headers = authorization("Alice", "example.com", kWrongDigest);
    for (int cseq = 1; cseq <= kCapacity; ++cseq) {
        registrar.handle("failure", cseq, headers, "Alice@example.com", 5060, std::format("2001:db8::{:x}", cseq));
    }
    REQUIRE(registrar.failure_count() == kCapacity);
    const auto last_expiry = registrar.latest_failure_expiry();
    registrar.handle("failure", 1, headers, "Alice@example.com", 5060, "2001:db8::1");
    CHECK(registrar.latest_failure_expiry() == last_expiry);

    registrar.handle("failure", kCapacity + 1, headers);
    const auto overflow_expiry = registrar.latest_failure_expiry();
    REQUIRE(overflow_expiry > last_expiry);
    CHECK(registrar.failure_count() == kCapacity);

    registrar.handle("failure", 1, headers, "Alice@example.com", 5060, "2001:db8::1");
    CHECK(registrar.latest_failure_expiry() > overflow_expiry);
    registrar.sweep_authentication(overflow_expiry);
    CHECK(registrar.failure_count() == 1);
    registrar.sweep_authentication(registrar.latest_failure_expiry());
    CHECK(registrar.failure_count() == 0);
}

TEST_CASE("REGISTER auth capacity preserves existing histories and reclaims expired slots", "[register_auth_lockout]") {
    RegisterAuthLockoutTracker<std::string> tracker(kIpLockoutPolicy);
    for (int failure = 0; failure < 5; ++failure) {
        tracker.record_failure("192.0.2.1", kEpoch);
    }
    for (int source = 0; source < 4095; ++source) {
        tracker.record_failure(std::format("2001:db8::{:x}", source), kEpoch);
    }
    for (int failure = 0; failure < 5; ++failure) {
        tracker.record_failure("192.0.2.2", kEpoch);
    }
    CHECK_FALSE(tracker.is_blocked("192.0.2.2", kEpoch));
    for (int failure = 0; failure < 4; ++failure) {
        tracker.record_failure("2001:db8::0", kEpoch);
    }
    CHECK(tracker.is_blocked("2001:db8::0", kEpoch));

    const auto window_end = kEpoch + std::chrono::seconds{60};
    for (int failure = 0; failure < 5; ++failure) {
        tracker.record_failure("192.0.2.2", window_end);
    }
    CHECK(tracker.is_blocked("192.0.2.2", window_end));
    CHECK(tracker.is_blocked("192.0.2.1", window_end));
}

TEST_CASE("REGISTER auth ignores failures under a zero-duration policy", "[register_auth_lockout]") {
    RegisterAuthLockoutTracker<std::string> tracker({.failure_limit_ = 1, .lockout_duration_ = {}, .capacity_ = 2});
    for (const auto* source_ip : {"192.0.2.1", "192.0.2.2"}) {
        CHECK_FALSE(tracker.record_failure(source_ip, kEpoch));
        CHECK_FALSE(tracker.is_blocked(source_ip, kEpoch));
    }
}

TEST_CASE("REGISTER auth lockout starts on the fifth failure and lasts five minutes", "[register_auth_lockout]") {
    RegisterAuthLockoutTracker<std::string> tracker(kIpLockoutPolicy);
    for (int failure = 0; failure < 4; ++failure) {
        tracker.record_failure("192.0.2.1", kEpoch);
        CHECK_FALSE(tracker.is_blocked("192.0.2.1", kEpoch));
    }

    const auto fifth_failure = kEpoch + std::chrono::seconds{59};
    tracker.record_failure("192.0.2.1", fifth_failure);
    CHECK(tracker.is_blocked("192.0.2.1", fifth_failure));
    const auto deadline = fifth_failure + std::chrono::minutes{5};
    CHECK(tracker.is_blocked("192.0.2.1", deadline - std::chrono::steady_clock::duration{1}));
    CHECK_FALSE(tracker.is_blocked("192.0.2.1", deadline));
}

TEST_CASE(
    "REGISTER auth retries during lockout preserve the deadline and fresh failure count",
    "[register_auth_lockout]") {
    RegisterAuthLockoutTracker<std::string> tracker(kIpLockoutPolicy);
    for (int failure = 0; failure < 5; ++failure) {
        tracker.record_failure("192.0.2.1", kEpoch);
    }

    const auto deadline = kEpoch + std::chrono::minutes{5};
    const auto before_deadline = deadline - std::chrono::steady_clock::duration{1};
    for (int failure = 0; failure < 5; ++failure) {
        tracker.record_failure("192.0.2.1", before_deadline);
    }

    CHECK(tracker.is_blocked("192.0.2.1", before_deadline));
    CHECK_FALSE(tracker.is_blocked("192.0.2.1", deadline));
    for (int failure = 0; failure < 4; ++failure) {
        tracker.record_failure("192.0.2.1", deadline);
    }

    CHECK_FALSE(tracker.is_blocked("192.0.2.1", deadline));
    tracker.record_failure("192.0.2.1", deadline);
    CHECK(tracker.is_blocked("192.0.2.1", deadline));
}

TEST_CASE("REGISTER auth failures age out at exactly 60 seconds", "[register_auth_lockout]") {
    RegisterAuthLockoutTracker<std::string> tracker(kIpLockoutPolicy);
    tracker.record_failure("192.0.2.1", kEpoch);
    const auto window_end = kEpoch + std::chrono::seconds{60};
    for (int failure = 0; failure < 4; ++failure) {
        tracker.record_failure("192.0.2.1", window_end);
    }

    CHECK_FALSE(tracker.is_blocked("192.0.2.1", window_end));
    tracker.record_failure("192.0.2.1", window_end);
    CHECK(tracker.is_blocked("192.0.2.1", window_end));
    CHECK_FALSE(tracker.is_blocked("192.0.2.2", window_end));
}

TEST_CASE("REGISTER auth failure counts are independent for source IPs", "[register_auth_lockout]") {
    RegisterAuthLockoutTracker<std::string> tracker(kIpLockoutPolicy);
    for (const auto* source_ip : {"192.0.2.1", "192.0.2.2", "192.0.2.3", "192.0.2.4", "192.0.2.5"}) {
        tracker.record_failure(source_ip, kEpoch);
    }

    CHECK_FALSE(tracker.is_blocked("192.0.2.5", kEpoch));
}

TEST_CASE("REGISTER auth sweep preserves active lockouts and recent failures", "[register_auth_lockout]") {
    RegisterAuthLockoutTracker<std::string> tracker(kIpLockoutPolicy);
    const auto sweep_at = kEpoch + std::chrono::seconds{60};
    for (int failure = 0; failure < 5; ++failure) {
        tracker.record_failure("192.0.2.1", kEpoch);
    }
    tracker.record_failure("192.0.2.2", kEpoch);
    tracker.record_failure("192.0.2.2", sweep_at - std::chrono::seconds{1});

    tracker.sweep(sweep_at);

    CHECK(tracker.is_blocked("192.0.2.1", sweep_at));
    for (int failure = 0; failure < 3; ++failure) {
        tracker.record_failure("192.0.2.2", sweep_at);
    }
    CHECK_FALSE(tracker.is_blocked("192.0.2.2", sweep_at));
    tracker.record_failure("192.0.2.2", sweep_at);
    CHECK(tracker.is_blocked("192.0.2.2", sweep_at));
}

TEST_CASE("REGISTER auth sweep allows expired keys to start fresh", "[register_auth_lockout]") {
    RegisterAuthLockoutTracker<std::string> tracker(kIpLockoutPolicy);
    const auto sweep_at = kEpoch + std::chrono::minutes{5};
    for (int failure = 0; failure < 5; ++failure) {
        tracker.record_failure("192.0.2.1", kEpoch);
    }
    for (int failure = 0; failure < 4; ++failure) {
        tracker.record_failure("192.0.2.2", sweep_at - std::chrono::seconds{60});
    }

    tracker.sweep(sweep_at);

    for (const auto* source_ip : {"192.0.2.1", "192.0.2.2"}) {
        CHECK_FALSE(tracker.is_blocked(source_ip, sweep_at));
        for (int failure = 0; failure < 4; ++failure) {
            tracker.record_failure(source_ip, sweep_at);
        }
        CHECK_FALSE(tracker.is_blocked(source_ip, sweep_at));
        tracker.record_failure(source_ip, sweep_at);
        CHECK(tracker.is_blocked(source_ip, sweep_at));
    }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE("REGISTER auth tracks Digest usernames independently within each source IP", "[register_auth_lockout]") {
    RegisterAuthLockoutTracker<std::string> ips(kIpLockoutPolicy);
    RegisterAuthLockoutTracker<RegisterAuthAccountKey, RegisterAuthAccountKeyHash> accounts(
        {.failure_limit_ = 2, .lockout_duration_ = std::chrono::seconds{30}, .capacity_ = 3});
    const RegisterAuthAccountKey alice{.source_ip_ = "192.0.2.1", .digest_username_ = "Alice", .realm_ = "example.com"};
    const RegisterAuthAccountKey bob{.source_ip_ = "192.0.2.1", .digest_username_ = "Bob", .realm_ = "example.com"};
    const RegisterAuthAccountKey remote_alice{
        .source_ip_ = "192.0.2.2",
        .digest_username_ = "Alice",
        .realm_ = "example.com",
    };

    for (const auto& key : {alice, bob, remote_alice}) {
        CHECK_FALSE(accounts.record_failure(key, kEpoch));
        CHECK_FALSE(ips.record_failure(key.source_ip_, kEpoch));
    }
    CHECK(accounts.record_failure(alice, kEpoch));
    CHECK_FALSE(accounts.is_blocked(bob, kEpoch));
    CHECK_FALSE(accounts.is_blocked(remote_alice, kEpoch));
    CHECK_FALSE(ips.is_blocked(alice.source_ip_, kEpoch));

    const auto deadline = kEpoch + std::chrono::seconds{30};
    const auto before_deadline = deadline - std::chrono::steady_clock::duration{1};
    CHECK_FALSE(accounts.record_failure(alice, before_deadline));
    CHECK(accounts.is_blocked(alice, before_deadline));
    CHECK_FALSE(accounts.is_blocked(alice, deadline));
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) — Catch assertions expand to branches
TEST_CASE("REGISTER auth pair and IP lockouts keep independent deadlines", "[register_auth_lockout]") {
    using namespace std::chrono_literals;
    RegisterAuthLockoutTracker<std::string> ips({.failure_limit_ = 30, .lockout_duration_ = 10min, .capacity_ = 1});
    RegisterAuthLockoutTracker<RegisterAuthAccountKey, RegisterAuthAccountKeyHash> pairs(
        {.failure_limit_ = 5, .lockout_duration_ = 5min, .capacity_ = 1});
    const RegisterAuthAccountKey alice{.source_ip_ = "192.0.2.1", .digest_username_ = "alice", .realm_ = "example.com"};
    const RegisterAuthAccountKey bob{.source_ip_ = "192.0.2.1", .digest_username_ = "bob", .realm_ = "example.com"};

    for (int failure = 0; failure < 5; ++failure) {
        pairs.record_failure(alice, kEpoch);
        ips.record_failure(alice.source_ip_, kEpoch);
    }
    const auto ip_lockout_start = kEpoch + 1s;
    for (int failure = 5; failure < 30; ++failure) {
        ips.record_failure(alice.source_ip_, ip_lockout_start);
    }

    const auto tick = std::chrono::steady_clock::duration{1};
    const auto pair_deadline = kEpoch + 5min;
    const auto ip_deadline = ip_lockout_start + 10min;
    CHECK_FALSE(pairs.record_failure(alice, pair_deadline - tick));
    CHECK(pairs.is_blocked(alice, pair_deadline - tick));
    CHECK_FALSE(pairs.is_blocked(alice, pair_deadline));
    CHECK(ips.is_blocked(alice.source_ip_, pair_deadline));

    for (int failure = 0; failure < 5; ++failure) {
        pairs.record_failure(bob, pair_deadline);
    }
    CHECK(pairs.is_blocked(bob, pair_deadline));
    CHECK_FALSE(ips.record_failure(alice.source_ip_, ip_deadline - tick));
    CHECK(ips.is_blocked(alice.source_ip_, ip_deadline - tick));
    CHECK_FALSE(ips.is_blocked(alice.source_ip_, ip_deadline));
}

TEST_CASE("REGISTER auth clears only the specified key", "[register_auth_lockout]") {
    RegisterAuthLockoutTracker<RegisterAuthAccountKey, RegisterAuthAccountKeyHash> tracker(
        {.failure_limit_ = 2, .lockout_duration_ = std::chrono::minutes{1}, .capacity_ = 2});
    const RegisterAuthAccountKey alice{.source_ip_ = "192.0.2.1", .digest_username_ = "Alice", .realm_ = "example.com"};
    const RegisterAuthAccountKey bob{.source_ip_ = "192.0.2.1", .digest_username_ = "Bob", .realm_ = "example.com"};
    tracker.record_failure(alice, kEpoch);
    tracker.record_failure(bob, kEpoch);

    tracker.clear(alice);
    CHECK_FALSE(tracker.record_failure(alice, kEpoch));
    CHECK(tracker.record_failure(bob, kEpoch));
    CHECK(tracker.record_failure(alice, kEpoch));

    tracker.clear(alice);
    CHECK_FALSE(tracker.is_blocked(alice, kEpoch));
    CHECK(tracker.is_blocked(bob, kEpoch));
}

TEST_CASE(
    "REGISTER auth capacity reclaims a lockout that expires before the failure window",
    "[register_auth_lockout]") {
    RegisterAuthLockoutTracker<RegisterAuthAccountKey, RegisterAuthAccountKeyHash> tracker(
        {.failure_limit_ = 2, .lockout_duration_ = std::chrono::seconds{10}, .capacity_ = 2});
    const RegisterAuthAccountKey alice{.source_ip_ = "192.0.2.1", .digest_username_ = "Alice", .realm_ = "example.com"};
    const RegisterAuthAccountKey bob{.source_ip_ = "192.0.2.1", .digest_username_ = "Bob", .realm_ = "example.com"};
    const RegisterAuthAccountKey carol{.source_ip_ = "192.0.2.1", .digest_username_ = "Carol", .realm_ = "example.com"};
    tracker.record_failure(alice, kEpoch);
    tracker.record_failure(bob, kEpoch);
    tracker.sweep(kEpoch);

    CHECK(tracker.record_failure(alice, kEpoch));
    const auto later = kEpoch + std::chrono::seconds{1};
    CHECK(tracker.record_failure(bob, later));
    tracker.record_failure(carol, later);
    CHECK_FALSE(tracker.is_blocked(carol, later));

    const auto deadline = kEpoch + std::chrono::seconds{10};
    CHECK_FALSE(tracker.record_failure(carol, deadline));
    CHECK(tracker.record_failure(carol, deadline));
    CHECK(tracker.is_blocked(bob, deadline));
}

TEST_CASE("RegistrationMetrics returns independent owned snapshots", "[registration_metrics]") {
    RegistrationMetrics metrics;
    CHECK(metrics.snapshot().registered_users_ == 0);
    metrics.publish_registered_users(3);
    const auto saved = metrics.snapshot();
    metrics.publish_registered_users(0);
    CHECK(metrics.snapshot().registered_users_ == 0);
    CHECK(saved.registered_users_ == 3);
    const RegistrationMetrics other;
    CHECK(other.snapshot().registered_users_ == 0);
}

TEST_CASE("RegistrationMetrics supports SIP publication and concurrent status reads", "[registration_metrics]") {
    RegistrationMetrics metrics;
    std::barrier phase(2);
    constexpr std::uint64_t kRounds = 1000;
    const std::jthread publisher([&] {
        for (std::uint64_t count = 0; count < kRounds; ++count) {
            metrics.publish_registered_users(count);
            phase.arrive_and_wait();
            phase.arrive_and_wait();
        }
    });
    for (std::uint64_t count = 0; count < kRounds; ++count) {
        const auto during_publication = metrics.snapshot();
        phase.arrive_and_wait();
        CHECK(metrics.snapshot().registered_users_ == count);
        CHECK(during_publication.registered_users_ < kRounds);
        phase.arrive_and_wait();
    }
}

TEST_CASE(
    "RegistrarActions publishes successful REGISTER mutations only on periodic refresh",
    "[registration_metrics]") {
    RegistrarAuthFixture registrar;
    const auto credentials = authorization("Alice", "example.com", kValidDigest);
    const std::string first = "Contact: <sip:Alice@192.0.2.1>\r\n";
    const std::string second = "Contact: <sip:Alice@192.0.2.2>\r\n";
    const auto first_refresh = std::chrono::steady_clock::now();
    registrar.refresh_metrics(first_refresh);
    CHECK(registrar.registered_users() == 0);
    registrar.handle("create", 1, credentials + first + second);
    REQUIRE(registrar.live_bindings("Alice@example.com").size() == 2);
    CHECK(registrar.registered_users() == 0);
    registrar.refresh_metrics(first_refresh + std::chrono::milliseconds(999));
    CHECK(registrar.registered_users() == 0);
    registrar.refresh_metrics(first_refresh + std::chrono::seconds(1));
    CHECK(registrar.registered_users() == 1);

    registrar.handle("refresh", 2, credentials + first);
    CHECK(registrar.registered_users() == 1);
    registrar.handle("conflict", 2, credentials + "Contact: <sip:Alice@192.0.2.1>;expires=0\r\n");
    CHECK(registrar.live_bindings("Alice@example.com").size() == 2);
    CHECK(registrar.registered_users() == 1);
    registrar.handle("remove-one", 3, credentials + "Contact: <sip:Alice@192.0.2.1>;expires=0\r\n");
    CHECK(registrar.live_bindings("Alice@example.com").size() == 1);
    CHECK(registrar.registered_users() == 1);

    SECTION("last contact removal") {
        registrar.handle("remove-last", 4, credentials + "Contact: <sip:Alice@192.0.2.2>;expires=0\r\n");
    }
    SECTION("wildcard removal") {
        registrar.handle("wildcard", 4, credentials + "Contact: *\r\nExpires: 0\r\n");
    }
    CHECK(registrar.live_bindings("Alice@example.com").empty());
    CHECK(registrar.registered_users() == 1);
    registrar.refresh_metrics(first_refresh + std::chrono::milliseconds(1999));
    CHECK(registrar.registered_users() == 1);
    registrar.refresh_metrics(first_refresh + std::chrono::seconds(2));
    CHECK(registrar.registered_users() == 0);
}

TEST_CASE("RegistrarActions throttles silent expiry refreshes with cleanup disabled", "[registration_metrics]") {
    RegistrationMetrics metrics;
    BindingStore store;
    RegistrarConfig config{};
    RegistrarActions actions(nullptr, nullptr, &store, &config, metrics);
    REQUIRE(
        store.apply_contacts("alice@sbc.local", {make_binding(kEpoch, std::chrono::seconds(1), kEpoch)}) ==
        BindingStore::ApplyResult::kApplied);
    REQUIRE(
        store.apply_contacts("bob@sbc.local", {make_binding(kEpoch, std::chrono::seconds(2), kEpoch)}) ==
        BindingStore::ApplyResult::kApplied);
    const auto first_refresh = kEpoch + std::chrono::milliseconds(500);
    actions.refresh_metrics(first_refresh);
    CHECK(metrics.snapshot().registered_users_ == 2);
    actions.refresh_metrics(kEpoch + std::chrono::seconds(1));
    CHECK(store.count_registered_users(kEpoch + std::chrono::seconds(1)) == 1);
    CHECK(metrics.snapshot().registered_users_ == 2);
    actions.refresh_metrics(first_refresh + std::chrono::milliseconds(999));
    CHECK(metrics.snapshot().registered_users_ == 2);
    actions.refresh_metrics(first_refresh + std::chrono::seconds(1));
    CHECK(metrics.snapshot().registered_users_ == 1);
    actions.refresh_metrics(kEpoch + std::chrono::seconds(2));
    CHECK(metrics.snapshot().registered_users_ == 1);
    actions.process_pending_binding_sweep();
    actions.refresh_metrics(first_refresh + std::chrono::seconds(2));
    CHECK(metrics.snapshot().registered_users_ == 0);
    CHECK(
        store.apply_contacts("alice@sbc.local", {make_binding(kEpoch, std::chrono::seconds(1), kEpoch)}) ==
        BindingStore::ApplyResult::kCallIdCseqConflict);
}

TEST_CASE("RegistrarActions refresh publishes at the steady clock epoch", "[registration_metrics]") {
    RegistrationMetrics metrics;
    BindingStore store;
    RegistrarConfig config{};
    RegistrarActions actions(nullptr, nullptr, &store, &config, metrics);
    metrics.publish_registered_users(3);
    actions.refresh_metrics(kEpoch);
    CHECK(metrics.snapshot().registered_users_ == 0);
}

} // namespace SbcEngine

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,bugprone-unchecked-optional-access)
