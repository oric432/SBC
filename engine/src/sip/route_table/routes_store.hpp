#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/utils/error.hpp"
#include "protocols/sip_routes.hpp"

namespace SbcEngine {

struct RouteDecision {
    enum class Kind : std::uint8_t { kRoute, kReject };

    Kind kind_ = Kind::kReject;
    std::optional<Protocols::SipRouteRule> rule_;
};

struct RouteQuery {
    std::string destination_;
    std::string source_address_;
    std::optional<std::string> source_user_;
};

struct SipTarget {
    std::string address_;
    int port_{};

    bool operator==(const SipTarget&) const = default;
};

struct SipTargetHash {
    std::size_t operator()(const SipTarget& target) const noexcept;
};

struct SipTargetsSnapshot {
    std::uint64_t generation_{};
    std::shared_ptr<std::unordered_map<SipTarget, std::uint64_t, SipTargetHash>> targets_;
};

enum class TargetHealthState : std::uint8_t;

// Preserves original indices in order, excluding only explicitly down SIP targets.
// Up, unknown, missing health and registered targets remain eligible; registered targets bypass lookup.
// Evaluates the whole route once and returns every original index if all targets are down; empty stays empty.
[[nodiscard]] std::vector<std::size_t> select_route_candidates(
    std::span<const Protocols::SipRouteTarget> targets,
    const std::function<std::optional<TargetHealthState>(const SipTarget&)>& health_lookup);

// Thread-safe in-memory holder for the current SIP routing table snapshot.
// Populated once at startup from the control plane; a future stage may swap
// set_snapshot() calls onto a refresh path (Redis, push update, ...) without
// callers of decide() changing.
class RoutesStore {
public:
    // Validates before taking the lock, so a rejected control-plane payload
    // never replaces the last known-good routing state.
    [[nodiscard]] VoidResult set_snapshot(Protocols::SipRouteSnapshot snapshot);

    // Fully tied rules use ascending lexical rule ID.
    [[nodiscard]] RouteDecision decide(const RouteQuery& query) const;

    [[nodiscard]] int version() const;
    [[nodiscard]] std::optional<SipTargetsSnapshot> sip_targets_snapshot(std::uint64_t generation) const;

private:
    struct PreparedSnapshot;
    [[nodiscard]] static Result<std::shared_ptr<PreparedSnapshot>> prepare_snapshot(
        const Protocols::SipRouteSnapshot& snapshot);

    mutable std::shared_mutex mutex_;
    Protocols::SipRouteSnapshot snapshot_;
    std::shared_ptr<PreparedSnapshot> prepared_snapshot_;
    std::uint64_t snapshot_generation_{};
};

} // namespace SbcEngine
