# engine

C++26 SBC.
High-level design and state-machine philosophy
are in the root [`AGENTS.md`](../AGENTS.md); this file covers the engine's own layout.

## Routing and setup failover

The engine matches the inbound Request-URI user against `dest_pattern`. It uses the packet's
source IP for IPv4 CIDR filters and derives `source_user` from the active registration binding
associated with that IP. If a rule specifies both filters, both must match. A CIDR list matches
when at least one entry contains the source IP.

Matching rules are ranked in this order, with each step breaking ties from the previous one.

1. Exact destinations outrank patterns. Patterns start with `_` and are compared token by token
   from left to right. A digit token outranks terminal `.`, which consumes one or more characters.
   For digit tokens, fewer distinct accepted digits wins. For sets of equal size, the set
   containing the lowest digit where membership differs wins. If all shared tokens tie, fewer
   tokens wins.
2. A source user filter outranks a CIDR-only filter, which outranks an unrestricted source.
   Within the same source rank, the longest matching CIDR prefix wins when prefix lengths differ.
3. Lower numeric `priority` wins.
4. `reject` wins over `route`.
5. Lower rule ID (ascending lexical order) wins.

A winning `reject` rule or an unmatched call receives SIP 403. A winning `route` rule is
captured at setup start. Before each attempt, current health is checked for the unattempted
targets in configured order. Explicitly down SIP targets are skipped when another remaining target
is eligible; up, unknown, missing-health, and registered targets remain eligible. If every remaining
target is down, they are tried in configured order as a fallback. Attempted targets are never retried.
Existing failover restrictions still apply. Each attempt has its own `timeout_ms` deadline,
defaulting to 4,000 ms when omitted or zero.

Control-plane route updates apply to new calls after the engine accepts the snapshot. Calls
already in setup retain their captured rule, including target order, rewrites, codec constraints,
and timeout settings, so retries remain consistent even if the route is edited or deleted.
Removing a target from the control plane does not prevent an already-started call from trying
that target. Target health is rechecked before each attempt against the captured route; a
previously skipped target can become eligible after recovery, and a newly down target can be
skipped while another remaining target is eligible.

While `SetupSm` is in `Negotiating`, a SIP target can fail over after a deadline, a transport
failure, or a final SIP 408, 500, 502, 503, or 504. `RetryRoute` advances the target index in
`Routing`, and `RouteFound` starts a fresh exchange in `Negotiating`. Exhausting the list
returns the last attempt's failure status (408 for deadline expiry and 503 for local transport
failure). Other final SIP errors and failures on registered targets end setup. A target
resolution error, such as a direct routing loop, an unsatisfied codec constraint, or a missing
registration binding, also ends setup.

Successful relay of provisional progress to the caller, typically 180 or 183, moves setup
to `Ringing`, cancels the route target deadline, and closes the retry path.
Caller cancellation enters `Cancelling` and stops the active attempt. A committed offer/answer
exchange enters `Established`.

Retry discards the old B-leg and its media bridge, clears the leg's callback associations, and
starts a new exchange and deadline. Timer generations protect the new attempt from stale
expiry events. If an abandoned outbound INVITE confirms after a timeout, PJSIP ACKs it and
the router sends BYE on that dialog.

See [Route schema and vector sync](../AGENTS.md#route-schema-and-vector-sync) for the cross-component
contract and [B2BUA integration tests](tests/integration/b2bua/README.md#setup-failover-policy-and-invariants)
for live SIP coverage.

## Scoped call caps

Set `max_calls` on a routing rule or SIP user in the control-plane snapshot to limit concurrent
calls for that rule or account. Omit it or set it to `0` to leave that scope unlimited. Caps use `std::size_t`; a nonzero
value must be at least `1`. Negative values are rejected. The engine-wide
`max_concurrent_calls` setting in `[sip]` also defaults to `0` for unlimited calls.

This entry in `routes_snapshot.routes` allows four calls across both targets combined.

```json
{
  "id": "support",
  "match": {"dest_pattern": "123", "source_cidr": []},
  "action": "route",
  "priority": 1,
  "max_calls": 4,
  "targets": [
    {"kind": "sip", "address": "192.0.2.10", "port": 5060},
    {"kind": "sip", "address": "192.0.2.11", "port": 5060}
  ],
  "rewrite": {}
}
```

This entry in `users_snapshot.users` limits Alice to two outgoing calls across all rules.

```json
{
  "username": "alice",
  "realm": "sbc.example",
  "ha1": "0123456789abcdef0123456789abcdef",
  "enabled": true,
  "max_calls": 2
}
```

The engine looks up the initial INVITE's source IP in its live registration bindings.
The most recently refreshed matching binding supplies the caller's address of record
(`username@realm`). The engine uses that full address to look up the enabled account and
track its calls. A later registration change leaves existing calls assigned to their original account.

When the engine creates a session for an admitted INVITE, it counts one call against the
winning rule ID and one against the caller's account, if identified. The same slots cover
setup, target retries, ringing, and the established call. The engine releases them when it
removes the session after failure, cancellation, or hangup.

The engine tracks calls even when a scope is unlimited. Adding or lowering a cap lets
existing calls continue. The engine rejects new calls in that scope while its count is at
or above the new limit.

If any applicable cap is full, the engine rejects the INVITE with **503 Service Unavailable**
and records `call-cap-exceeded` as the call history failure reason. The engine selects
the winning rule before checking its quota. Because all targets share that quota, a full
rule ends admission before the first outbound attempt. The engine neither tries another
target nor considers a lower-ranked rule.

## SIP Replaces

`INVITE` with RFC 3891 `Replaces` is best-effort across the SBC's independent SIP legs, not an atomic call swap. The SBC translates the matched dialog identity to the destination leg and keeps the old `CallSession` until the replacement setup commits, so a destination rejection leaves the old call intact. Once the destination accepts, however, RFC 3891 permits it to end its own replaced dialog with BYE (or CANCEL for an eligible early dialog) before the caller-facing replacement leg confirms. If that latter leg fails or is never ACKed, the destination-side old dialog cannot be restored; this is normal SIP behavior rather than a rollback failure.

## Quick Start with Just

To see all available commands, simply run:
```bash
just
```
To quickly build and run in development mode:
```bash
just run-dev
```

## Configuration

Before running, copy `settings-example.toml` to `settings.toml` (repo root — the binary reads
`settings.toml` from its working directory) and fill in the placeholder `[IP_ADDRESS]` values.

| Section | Key | Default | Meaning |
| --- | --- | --- | --- |
| `[logging]` | `level` | `"info"` | App log verbosity (spdlog levels). |
| `[logging]` | `pjsip_level` | `"disabled"` | PJSIP's own log verbosity. `"disabled"` (or anything unrecognized) maps to `0`; otherwise it's parsed as a native PJSIP level `0`-`6` (see `pj_log_set_level`). |
| `[logging.categories]` | *(any of `app`/`sip`/`call`/`sm`/`rtp`/`pjsip`)* | *(inherits `level`)* | Per-category level override, e.g. `sip = "warn"` to quiet PJSIP-error noise while keeping `call` at `info`. Unknown category names or invalid levels are logged and ignored. |
| `[sip]` | `address` | `"127.0.0.1"` | IP the SIP transport binds to. Must be a real interface address, not `0.0.0.0`, if you want SDP-anchored RTP to reach this box from other hosts. |
| `[sip]` | `advertised_address` | `""` | Address advertised in rewritten SDP and Contact headers. Empty means "same as `address`"; set separately for NAT/reverse-proxy/multi-homed deployments. |
| `[sip]` | `port` | `5060` | Local SIP listening port. |
| `[sip]` | `identity_user` | `"sbc"` | User part of this SBC's own Contact/From URI. |
| `[sip]` | `invite_timeout_ms` | `32000` | How long to wait for a final response to an outbound INVITE before timing it out. |
| `[sip]` | `rtp_inactivity_timeout_s` | `60` | Ends an established call after this many seconds without RTP from either leg; paused while media is held. `0` disables the check. |
| `[sip]` | `max_hold_duration_s` | `0` | Ends an established call after this many consecutive seconds on hold, the hold timer is reset on hold / resume. `0` disables the limit. |
| `[sip]` | `max_concurrent_calls` | `0` | Maximum number of concurrent calls across the engine. Zero disables the limit; negative values are rejected. |
| `[control_plane]` | `ws_url` | `"ws://127.0.0.1:3001/ws/engine"` | WebSocket URL for route and SIP user snapshots. Plaintext `ws://` only -- TLS is out of scope for the whole engine today. |
| `[control_plane]` | `connect_timeout_s` | `5` | Seconds to wait for each connect/handshake attempt before treating it as failed. |
| `[control_plane]` | `retry_interval_s` | `5` | Seconds to wait between reconnect attempts. |
| `[registrar]` | `min_expires_s` | `60` | Below this, a REGISTER is rejected with `423 Interval Too Brief` instead of granted a shorter expiry. |
| `[registrar]` | `max_expires_s` | `120` | Upper bound on a granted registration's expiry; also the default when a REGISTER specifies none. |
| `[registrar]` | `binding_sweep_interval_s` | `60` | How often to drop registrations that expired without an explicit de-register. `0` disables sweeping. |

## SIP target health monitoring

The engine sends SIP OPTIONS to each distinct SIP route endpoint (address and port).
Registered-user targets are excluded. Probes are staggered across endpoints, with at
most one outstanding probe per endpoint. Any final SIP response counts as a success.
A timeout or transaction failure counts as a failure. Targets start unknown and
become down or up after the configured number of consecutive failures or successes.
Opposite results reset the consecutive count. Health transitions are logged.

The optional `[sip.health_probe]` section defaults to the following settings.

| Key | Default | Meaning |
| --- | --- | --- |
| `interval_s` | `30` | Seconds between probe starts for an endpoint. |
| `timeout_ms` | `5000` | Maximum wait for a final response, in milliseconds. A transaction may fail sooner. |
| `failure_threshold` | `3` | Consecutive failures required to mark an endpoint down. |
| `success_threshold` | `2` | Consecutive successes required to mark an endpoint up. |

Zero or negative values use their corresponding defaults at runtime. Existing settings files inherit the defaults.

## SIP source rate limits

SIP ingress applies separate per-IP rate limits to INVITEs without a `To` tag and to REGISTER requests.
Any INVITE with a nonempty `To` tag bypasses the limiter. Dialog validation happens later.
Requests that match an existing server transaction also bypass the limiter.

Each method tracks up to 4,096 regular sources plus 10 overflow sources. Overflow sources
have independent token buckets with the same burst and refill settings as regular sources.
If all overflow slots are occupied after any sweep, requests from additional new sources
are silently dropped.

A regular source that exceeds its soft limit receives `503 Service Unavailable` with
`Retry-After` while its hard budget permits a response. Requests from overflow sources are
silently dropped when either limit is exhausted.

A bucket can be reclaimed after at least 10 minutes of inactivity, once both token balances
would be full. While overflow exists, incoming traffic can trigger a sweep at most once per
second. When regular slots become available, remaining overflow sources are promoted in
unspecified order, regardless of relative activity. Promoted sources keep their current
token balances.

## REGISTER authentication lockout

The registrar tracks failed REGISTER authentication in a sliding 60-second window.
Set `failure_limit` and `lockout_duration_s` in `[registrar.account_lockout]` and
`[registrar.ip_lockout]` to override the defaults. Negative values are treated as zero.
A zero failure limit triggers on the first failure. `lockout_duration_s = 0` disables that lockout policy.
By default, five failures for the same source IP, case-sensitive Digest username, and local realm
trigger a five-minute lockout for that account at that IP. Thirty failures from one
source IP trigger a ten-minute lockout for all REGISTERs from that IP. The engine
silently drops locked requests before source rate limiting. A credential-free REGISTER from an unlocked IP can still receive a Digest
challenge. The `[sip.source_rate_limit]` setting `exempt_cidrs` bypasses rate limiting only.

Each tracker holds up to 4,096 keys. When a tracker is full, failures for new keys begin
counting once an expired entry frees a slot. Credential checks still apply to untracked
sources and accounts, and existing lockouts remain in effect until they expire.

The default SIP unit suite (`sip_tests`) covers the five-failure account threshold
and the thirty-failure IP-wide threshold. To verify the five- and ten-minute lockout
expiry timers against a running engine, see the [opt-in SIPp tests](tests/integration/b2bua/README.md#running).

## Route snapshot limits

Each snapshot can contain up to 512 rules. Each rule ID, dial pattern, optional source user,
and individual target address can be up to 256 bytes. A rule can include up to 16 source
IPv4 CIDRs with numeric prefixes from 0 to 32. A forwarding rule requires one to five
targets, and a reject rule requires zero targets. Pushed snapshots are subject to the 8 MiB
incoming WebSocket message limit. If a snapshot exceeds a limit, the engine keeps the last
accepted routing table.

## Build & test

From the repo root:

```bash
# Configure and build (debug preset automatically enables clang-tidy)
cd engine
cmake --preset debug
cmake --build --preset build-debug
cd ..

# Run unit tests
ctest --test-dir engine/build

# Run the SBC engine
./engine/build/SbcEngine
```

## Code Quality (Formatting & Linting)

This project strictly enforces code formatting and static analysis:

1. **Formatting**: Run the CMake `format` target to automatically format all source files using `clang-format`.
   ```bash
   cmake --build engine/build --target format
   ```
2. **Linting (`clang-tidy`)**: Static analysis is deeply integrated into the CMake build. It is automatically enabled when you configure using the `debug` or `relwithdebinfo` presets (which set `ENABLE_CLANG_TIDY=true`). Any clang-tidy warnings will appear as standard compiler warnings/errors during `cmake --build engine/build`.

Unit tests cover the state machines (mocked actions), `Sdp`, `extract_utils`, `RoutesManager`,
`ReinviteHandler::media_changed` and the RTP/transcoding classes under `src/net/rtp/`. `PjsipStack`,
`MessageRouter` and the per-call adapters/handlers have no unit coverage — verify changes there with
`just test-b2bua` (live SIPp calls, see `tests/integration/b2bua/README.md`).
