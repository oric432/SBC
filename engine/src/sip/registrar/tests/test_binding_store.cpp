#include <catch2/catch_test_macros.hpp>

#include <barrier>
#include <thread>

#include "sip/registrar/binding_store.hpp"

// NOLINTBEGIN(bugprone-unchecked-optional-access,cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,readability-identifier-length)

namespace SbcEngine {

namespace {

constexpr auto kEpoch = std::chrono::steady_clock::time_point{};

Binding make_binding(
    std::string contact_uri,
    std::string call_id,
    int cseq,
    std::chrono::steady_clock::time_point now,
    std::chrono::seconds expires_in) {
    return Binding{
        .contact_uri_ = std::move(contact_uri),
        .source_address_ = "10.0.0.1",
        .source_port_ = 5060,
        .transport_ = "udp",
        .call_id_ = std::move(call_id),
        .cseq_ = cseq,
        .expires_at_ = now + expires_in,
        .refreshed_at_ = now,
        .mirrored_at_ = {}};
}

} // namespace

TEST_CASE("BindingStore applies a fresh binding") {
    RegistrationMetrics registration_metrics;
    BindingStore store{registration_metrics};
    const auto now = kEpoch + std::chrono::seconds(100);

    const auto result = store.apply_contacts(
        "alice@sbc.local",
        {make_binding("sip:alice@1.1.1.1", "call-1", 1, now, std::chrono::seconds(60))});

    REQUIRE(result == BindingStore::ApplyResult::kApplied);
    const auto preferred = store.find_preferred("alice@sbc.local", now);
    REQUIRE(preferred.has_value());
    CHECK(preferred->contact_uri_ == "sip:alice@1.1.1.1");
}

TEST_CASE("BindingStore refresh with a higher CSeq extends expiry") {
    RegistrationMetrics registration_metrics;
    BindingStore store{registration_metrics};
    const auto t0 = kEpoch;
    store.apply_contacts(
        "alice@sbc.local",
        {make_binding("sip:alice@1.1.1.1", "call-1", 1, t0, std::chrono::seconds(60))});

    const auto t1 = t0 + std::chrono::seconds(50);
    const auto result = store.apply_contacts(
        "alice@sbc.local",
        {make_binding("sip:alice@1.1.1.1", "call-1", 2, t1, std::chrono::seconds(60))});

    REQUIRE(result == BindingStore::ApplyResult::kApplied);
    // Still live at t0 + 60 (the *original* expiry) because the refresh at
    // t1 pushed it out to t1 + 60.
    const auto live = store.find_live("alice@sbc.local", t0 + std::chrono::seconds(60));
    REQUIRE(live.size() == 1);
    CHECK(live.front().cseq_ == 2);
}

TEST_CASE("BindingStore a differing Call-ID replaces the binding unconditionally") {
    RegistrationMetrics registration_metrics;
    BindingStore store{registration_metrics};
    const auto t0 = kEpoch;
    store.apply_contacts(
        "alice@sbc.local",
        {make_binding("sip:alice@1.1.1.1", "call-1", 5, t0, std::chrono::seconds(60))});

    // A lower CSeq would normally conflict, but a different Call-ID means a
    // different UA instance re-registering, so it's always allowed.
    const auto t1 = t0 + std::chrono::seconds(10);
    const auto result = store.apply_contacts(
        "alice@sbc.local",
        {make_binding("sip:alice@1.1.1.1", "call-2", 1, t1, std::chrono::seconds(60))});

    REQUIRE(result == BindingStore::ApplyResult::kApplied);
    const auto preferred = store.find_preferred("alice@sbc.local", t1);
    REQUIRE(preferred.has_value());
    CHECK(preferred->call_id_ == "call-2");
}

TEST_CASE("BindingStore rejects a non-increasing CSeq on the same Call-ID") {
    RegistrationMetrics registration_metrics;
    BindingStore store{registration_metrics};
    const auto t0 = kEpoch;
    store.apply_contacts(
        "alice@sbc.local",
        {make_binding("sip:alice@1.1.1.1", "call-1", 5, t0, std::chrono::seconds(60))});

    const auto t1 = t0 + std::chrono::seconds(10);
    const auto result = store.apply_contacts(
        "alice@sbc.local",
        {make_binding("sip:alice@1.1.1.1", "call-1", 5, t1, std::chrono::seconds(60))});

    REQUIRE(result == BindingStore::ApplyResult::kCallIdCseqConflict);
    // Rejected atomically -- the original binding (cseq 5, t0+60 expiry) is untouched.
    const auto live = store.find_live("alice@sbc.local", t0 + std::chrono::seconds(60) - std::chrono::seconds(1));
    REQUIRE(live.size() == 1);
    CHECK(live.front().refreshed_at_ == t0);
}

TEST_CASE("BindingStore a conflicting contact rejects the whole batch atomically") {
    RegistrationMetrics registration_metrics;
    BindingStore store{registration_metrics};
    const auto t0 = kEpoch;
    store.apply_contacts(
        "alice@sbc.local",
        {make_binding("sip:alice@1.1.1.1", "call-1", 5, t0, std::chrono::seconds(60)),
         make_binding("sip:alice@2.2.2.2", "call-1", 5, t0, std::chrono::seconds(60))});

    const auto t1 = t0 + std::chrono::seconds(10);
    // The second contact's CSeq doesn't advance -> the whole REGISTER fails,
    // including the first (otherwise-fine) contact.
    const auto result = store.apply_contacts(
        "alice@sbc.local",
        {make_binding("sip:alice@1.1.1.1", "call-1", 6, t1, std::chrono::seconds(120)),
         make_binding("sip:alice@2.2.2.2", "call-1", 5, t1, std::chrono::seconds(120))});

    REQUIRE(result == BindingStore::ApplyResult::kCallIdCseqConflict);
    const auto live = store.find_live("alice@sbc.local", t0 + std::chrono::seconds(60) - std::chrono::seconds(1));
    REQUIRE(live.size() == 2);
    for (const auto& binding : live) {
        CHECK(binding.cseq_ == 5);
    }
}

TEST_CASE("BindingStore Expires: 0 removes one contact") {
    RegistrationMetrics registration_metrics;
    BindingStore store{registration_metrics};
    const auto t0 = kEpoch;
    store.apply_contacts(
        "alice@sbc.local",
        {make_binding("sip:alice@1.1.1.1", "call-1", 1, t0, std::chrono::seconds(60)),
         make_binding("sip:alice@2.2.2.2", "call-1", 1, t0, std::chrono::seconds(60))});

    const auto t1 = t0 + std::chrono::seconds(10);
    const auto result = store.apply_contacts(
        "alice@sbc.local",
        {make_binding("sip:alice@1.1.1.1", "call-1", 2, t1, std::chrono::seconds(0))});

    REQUIRE(result == BindingStore::ApplyResult::kApplied);
    const auto live = store.find_live("alice@sbc.local", t1);
    REQUIRE(live.size() == 1);
    CHECK(live.front().contact_uri_ == "sip:alice@2.2.2.2");
}

TEST_CASE("BindingStore Contact: * removes every contact unconditionally") {
    RegistrationMetrics registration_metrics;
    BindingStore store{registration_metrics};
    const auto t0 = kEpoch;
    store.apply_contacts(
        "alice@sbc.local",
        {make_binding("sip:alice@1.1.1.1", "call-1", 99, t0, std::chrono::seconds(60)),
         make_binding("sip:alice@2.2.2.2", "call-2", 99, t0, std::chrono::seconds(60))});

    store.remove_all("alice@sbc.local");

    CHECK(store.find_live("alice@sbc.local", t0).empty());
    CHECK_FALSE(store.find_preferred("alice@sbc.local", t0).has_value());
}

TEST_CASE("BindingStore sweep drops expired contacts") {
    RegistrationMetrics registration_metrics;
    BindingStore store{registration_metrics};
    const auto t0 = kEpoch;
    store.apply_contacts(
        "alice@sbc.local",
        {make_binding("sip:alice@1.1.1.1", "call-1", 1, t0, std::chrono::seconds(60))});

    const auto after_expiry = t0 + std::chrono::seconds(120);
    store.sweep(after_expiry);

    CHECK(store.find_live("alice@sbc.local", after_expiry).empty());
    CHECK_FALSE(store.find_preferred("alice@sbc.local", after_expiry).has_value());
}

TEST_CASE("BindingStore find_preferred returns the most recently refreshed contact") {
    RegistrationMetrics registration_metrics;
    BindingStore store{registration_metrics};
    const auto t0 = kEpoch;
    store.apply_contacts(
        "alice@sbc.local",
        {make_binding("sip:alice@1.1.1.1", "call-1", 1, t0, std::chrono::seconds(60))});

    const auto t1 = t0 + std::chrono::seconds(5);
    store.apply_contacts(
        "alice@sbc.local",
        {make_binding("sip:alice@2.2.2.2", "call-2", 1, t1, std::chrono::seconds(60))});

    const auto preferred = store.find_preferred("alice@sbc.local", t1);
    REQUIRE(preferred.has_value());
    CHECK(preferred->contact_uri_ == "sip:alice@2.2.2.2");
}

TEST_CASE("BindingStore find_preferred is nullopt for an unknown AOR") {
    RegistrationMetrics registration_metrics;
    const BindingStore store{registration_metrics};
    CHECK_FALSE(store.find_preferred("nobody@sbc.local", kEpoch).has_value());
}

TEST_CASE("BindingStore counts distinct live AORs before and after sweeping") {
    RegistrationMetrics registration_metrics;
    BindingStore store{registration_metrics};
    CHECK(store.count_registered_users(kEpoch) == 0);

    REQUIRE(
        store.apply_contacts(
            "alice@sbc.local",
            {make_binding("sip:alice@1.1.1.1", "call-1", 1, kEpoch, std::chrono::seconds(30)),
             make_binding("sip:alice@2.2.2.2", "call-2", 1, kEpoch, std::chrono::seconds(60))}) ==
        BindingStore::ApplyResult::kApplied);
    REQUIRE(
        store.apply_contacts(
            "bob@sbc.local",
            {make_binding("sip:bob@1.1.1.1", "call-3", 1, kEpoch, std::chrono::seconds(90))}) ==
        BindingStore::ApplyResult::kApplied);

    CHECK(store.count_registered_users(kEpoch) == 2);
    CHECK(store.count_registered_users(kEpoch + std::chrono::seconds(30)) == 2);
    CHECK(store.count_registered_users(kEpoch + std::chrono::seconds(59)) == 2);
    CHECK(store.count_registered_users(kEpoch + std::chrono::seconds(60)) == 1);
    store.sweep(kEpoch + std::chrono::seconds(60));
    CHECK(store.count_registered_users(kEpoch + std::chrono::seconds(60)) == 1);
    CHECK(store.count_registered_users(kEpoch + std::chrono::seconds(90)) == 0);
    store.sweep(kEpoch + std::chrono::seconds(90));
    CHECK(store.count_registered_users(kEpoch + std::chrono::seconds(90)) == 0);
}

TEST_CASE("BindingStore registered user count follows refreshed expiry") {
    RegistrationMetrics registration_metrics;
    BindingStore store{registration_metrics};
    REQUIRE(
        store.apply_contacts(
            "alice@sbc.local",
            {make_binding("sip:alice@1.1.1.1", "call-1", 1, kEpoch, std::chrono::seconds(60))}) ==
        BindingStore::ApplyResult::kApplied);
    const auto refreshed = kEpoch + std::chrono::seconds(50);
    REQUIRE(
        store.apply_contacts(
            "alice@sbc.local",
            {make_binding("sip:alice@1.1.1.1", "call-1", 2, refreshed, std::chrono::seconds(60))}) ==
        BindingStore::ApplyResult::kApplied);

    CHECK(store.count_registered_users(refreshed) == 1);
    CHECK(store.count_registered_users(kEpoch + std::chrono::seconds(60)) == 1);
    CHECK(store.count_registered_users(kEpoch + std::chrono::seconds(110)) == 0);
}

TEST_CASE("BindingStore registered user count follows contact and wildcard deregistration") {
    RegistrationMetrics registration_metrics;
    BindingStore store{registration_metrics};
    REQUIRE(
        store.apply_contacts(
            "alice@sbc.local",
            {make_binding("sip:alice@1.1.1.1", "call-1", 1, kEpoch, std::chrono::seconds(60)),
             make_binding("sip:alice@2.2.2.2", "call-2", 1, kEpoch, std::chrono::seconds(60))}) ==
        BindingStore::ApplyResult::kApplied);
    const auto now = kEpoch + std::chrono::seconds(10);

    REQUIRE(
        store.apply_contacts(
            "alice@sbc.local",
            {make_binding("sip:alice@1.1.1.1", "call-1", 2, now, std::chrono::seconds(0))}) ==
        BindingStore::ApplyResult::kApplied);
    CHECK(store.count_registered_users(now) == 1);

    SECTION("Removing the last contact clears the count") {
        REQUIRE(
            store.apply_contacts(
                "alice@sbc.local",
                {make_binding("sip:alice@2.2.2.2", "call-2", 2, now, std::chrono::seconds(0))}) ==
            BindingStore::ApplyResult::kApplied);
    }
    SECTION("Wildcard deregistration clears the count") {
        store.remove_all("alice@sbc.local");
    }
    CHECK(store.count_registered_users(now) == 0);
}

TEST_CASE("BindingStore resolves an AOR from a live binding source address") {
    RegistrationMetrics registration_metrics;
    BindingStore store{registration_metrics};
    const auto now = kEpoch;
    auto binding = make_binding("sip:alice@1.1.1.1", "call-1", 1, now, std::chrono::seconds(60));
    binding.source_address_ = "10.0.0.2";
    store.apply_contacts("alice@sbc.local", {binding});

    CHECK(store.find_aor_by_source_address("10.0.0.2", now) == "alice@sbc.local");
}

TEST_CASE("BindingStore does not resolve an expired binding source address") {
    RegistrationMetrics registration_metrics;
    BindingStore store{registration_metrics};
    const auto now = kEpoch;
    auto binding = make_binding("sip:alice@1.1.1.1", "call-1", 1, now, std::chrono::seconds(60));
    binding.source_address_ = "10.0.0.2";
    store.apply_contacts("alice@sbc.local", {binding});

    CHECK_FALSE(store.find_aor_by_source_address("10.0.0.2", now + std::chrono::seconds(60)).has_value());
}

TEST_CASE("BindingStore does not resolve an unknown binding source address") {
    RegistrationMetrics registration_metrics;
    const BindingStore store{registration_metrics};

    CHECK_FALSE(store.find_aor_by_source_address("10.0.0.2", kEpoch).has_value());
}

TEST_CASE("BindingStore resolves shared source addresses by recency then AOR") {
    RegistrationMetrics registration_metrics;
    BindingStore store{registration_metrics};
    const auto t0 = kEpoch;
    auto alice = make_binding("sip:alice@1.1.1.1", "call-1", 1, t0, std::chrono::seconds(60));
    alice.source_address_ = "10.0.0.2";
    store.apply_contacts("alice@sbc.local", {alice});

    const auto t1 = t0 + std::chrono::seconds(5);
    auto bob = make_binding("sip:bob@1.1.1.2", "call-2", 1, t1, std::chrono::seconds(60));
    bob.source_address_ = "10.0.0.2";
    store.apply_contacts("bob@sbc.local", {bob});
    CHECK(store.find_aor_by_source_address("10.0.0.2", t1) == "bob@sbc.local");

    auto aaron = make_binding("sip:aaron@1.1.1.3", "call-3", 1, t1, std::chrono::seconds(60));
    aaron.source_address_ = "10.0.0.2";
    store.apply_contacts("aaron@sbc.local", {aaron});
    CHECK(store.find_aor_by_source_address("10.0.0.2", t1) == "aaron@sbc.local");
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

TEST_CASE("BindingStore publishes successful updates and expiry through borrowed metrics", "[registration_metrics]") {
    RegistrationMetrics metrics;
    BindingStore store(metrics);
    const auto now = std::chrono::steady_clock::now();
    const auto first = make_binding("sip:alice@1.1.1.1", "first", 1, now, std::chrono::seconds(60));
    auto second = make_binding("sip:alice@2.2.2.2", "second", 1, now, std::chrono::seconds(120));
    REQUIRE(store.apply_contacts("alice@sbc.local", {first, second}) == BindingStore::ApplyResult::kApplied);
    CHECK(metrics.snapshot().registered_users_ == 1);
    REQUIRE(store.apply_contacts("alice@sbc.local", {first}) == BindingStore::ApplyResult::kCallIdCseqConflict);
    CHECK(metrics.snapshot().registered_users_ == 1);
    const auto bob = make_binding("sip:bob@1.1.1.1", "bob", 1, now, std::chrono::seconds(90));
    REQUIRE(store.apply_contacts("bob@sbc.local", {bob}) == BindingStore::ApplyResult::kApplied);
    CHECK(metrics.snapshot().registered_users_ == 2);

    second.cseq_ = 2;
    second.expires_at_ = now + std::chrono::seconds(180);
    REQUIRE(store.apply_contacts("alice@sbc.local", {second}) == BindingStore::ApplyResult::kApplied);
    store.refresh_metrics(now + std::chrono::seconds(120));
    CHECK(metrics.snapshot().registered_users_ == 1);
    CHECK(store.find_live("alice@sbc.local", now + std::chrono::seconds(120)).size() == 1);
    store.refresh_metrics(now + std::chrono::seconds(180));
    CHECK(metrics.snapshot().registered_users_ == 0);
    store.sweep(now + std::chrono::seconds(180));
    CHECK(metrics.snapshot().registered_users_ == 0);
}

TEST_CASE("BindingStore throttles silent expiry refreshes to one second", "[registration_metrics]") {
    RegistrationMetrics metrics;
    BindingStore store(metrics);
    REQUIRE(
        store.apply_contacts(
            "alice@sbc.local",
            {make_binding("sip:alice@1.1.1.1", "alice", 1, kEpoch, std::chrono::seconds(1))}) ==
        BindingStore::ApplyResult::kApplied);
    REQUIRE(
        store.apply_contacts(
            "bob@sbc.local",
            {make_binding("sip:bob@1.1.1.1", "bob", 1, kEpoch, std::chrono::seconds(2))}) ==
        BindingStore::ApplyResult::kApplied);
    const auto first_refresh = kEpoch + std::chrono::milliseconds(500);
    store.refresh_metrics(first_refresh);
    CHECK(metrics.snapshot().registered_users_ == 2);
    store.refresh_metrics(kEpoch + std::chrono::seconds(1));
    CHECK(store.count_registered_users(kEpoch + std::chrono::seconds(1)) == 1);
    CHECK(metrics.snapshot().registered_users_ == 2);
    store.refresh_metrics(first_refresh + std::chrono::milliseconds(999));
    CHECK(metrics.snapshot().registered_users_ == 2);
    store.refresh_metrics(first_refresh + std::chrono::seconds(1));
    CHECK(metrics.snapshot().registered_users_ == 1);
    store.refresh_metrics(kEpoch + std::chrono::seconds(2));
    CHECK(metrics.snapshot().registered_users_ == 1);
    store.refresh_metrics(first_refresh + std::chrono::seconds(2));
    CHECK(metrics.snapshot().registered_users_ == 0);
}

TEST_CASE("BindingStore refresh publishes at the steady clock epoch", "[registration_metrics]") {
    RegistrationMetrics metrics;
    BindingStore store(metrics);
    metrics.publish_registered_users(3);
    store.refresh_metrics(kEpoch);
    CHECK(metrics.snapshot().registered_users_ == 0);
}

TEST_CASE("BindingStore publishes contact and wildcard removal", "[registration_metrics]") {
    RegistrationMetrics metrics;
    BindingStore store(metrics);
    const auto now = std::chrono::steady_clock::now();
    auto first = make_binding("sip:alice@1.1.1.1", "first", 1, now, std::chrono::seconds(60));
    auto second = make_binding("sip:alice@2.2.2.2", "second", 1, now, std::chrono::seconds(60));
    REQUIRE(store.apply_contacts("alice@sbc.local", {first, second}) == BindingStore::ApplyResult::kApplied);
    store.refresh_metrics(now);
    first.cseq_ = 2;
    first.expires_at_ = now;
    REQUIRE(store.apply_contacts("alice@sbc.local", {first}) == BindingStore::ApplyResult::kApplied);
    CHECK(metrics.snapshot().registered_users_ == 1);
    SECTION("last contact") {
        second.cseq_ = 2;
        second.expires_at_ = now;
        REQUIRE(store.apply_contacts("alice@sbc.local", {second}) == BindingStore::ApplyResult::kApplied);
    }
    SECTION("wildcard") {
        store.remove_all("alice@sbc.local");
    }
    CHECK(metrics.snapshot().registered_users_ == 0);
}

} // namespace SbcEngine

// NOLINTEND(bugprone-unchecked-optional-access,cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,readability-identifier-length)
