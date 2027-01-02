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
captured at setup start. Its targets are tried serially in configured order. Each attempt has
its own `timeout_ms` deadline, defaulting to 4,000 ms when omitted or zero.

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
| `[sip]` | `max_concurrent_calls` | `0` | Maximum number of concurrent calls across the engine. Non-positive values disable the limit. |
| `[control_plane]` | `ws_url` | `"ws://127.0.0.1:3001/ws/engine"` | Websocket URL the engine connects to for its route table and (once it lands) SIP user snapshots. Plaintext `ws://` only -- TLS is out of scope for the whole engine today. |
| `[control_plane]` | `connect_timeout_s` | `5` | Seconds to wait for each connect/handshake attempt before treating it as failed. |
| `[control_plane]` | `retry_interval_s` | `5` | Seconds to wait between reconnect attempts. |
| `[registrar]` | `min_expires_s` | `60` | Below this, a REGISTER is rejected with `423 Interval Too Brief` instead of granted a shorter expiry. |
| `[registrar]` | `max_expires_s` | `120` | Upper bound on a granted registration's expiry; also the default when a REGISTER specifies none. |
| `[registrar]` | `binding_sweep_interval_s` | `60` | How often to drop registrations that expired without an explicit de-register. `0` disables sweeping. |

## Process identity and status snapshots

The shared core header `src/core/engine_version.hpp` defines the authoritative compile-time engine
version. The `metrics` library in `src/metrics` provides the `Metrics` aggregator.
`SbcApp` owns `Metrics`, which owns `EngineStatusSource`, `RoutingMetrics`, `CallMetrics`, and `RegistrationMetrics`; `Metrics::snapshot()` is the collection
entry point and returns the existing `Protocols::EngineStatus` payload. The engine and unit tests
link the same static library target.

`Metrics` must outlive its consumers, including the
control-plane client and `CallManager`. Initialize the aggregator before starting consumers
and stop consumers before destroying it.

Set the required nonempty top-level `engine_id` in `settings.toml`. Keep it stable across
restarts and use distinct values for distinct engines. Each application lifetime gets a fresh
boot identity and a fixed steady-clock startup time. Uptime is nonnegative whole seconds.

`SbcApp::status_snapshot()` returns owned values after `init()` has completed. Readiness
becomes `ready` after startup wiring completes and SIP traffic can be accepted, and clears
on shutdown. Reconnects preserve readiness, boot identity, uptime, and the last valid route
version. The route version is absent until a valid snapshot is applied, including an empty
snapshot; rejected snapshots preserve the previous version. `ControlPlaneClient` publishes the
version to `RoutingMetrics` only after successful route snapshot application. Collection combines
owned component snapshots and never reads routing tables.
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

## Engine status contract

Optional `engine_status.metrics` contains `calls_active`, `calls_peak`, `calls_total`,
and `registered_users`. Omission means unavailable; zero is valid. When present, all four
fields are required nonnegative integers, and `calls_peak >= calls_active`.
The backend validates this strict nested object and rejects null, incomplete objects,
invalid numbers, and unknown fields. Backend stored and returned status values own copies
of metrics. `Metrics::snapshot()` always populates all four fields, including zeros.
UI rendering, polling, ACK handling, and Prometheus export remain unchanged.

The shared WebSocket contract lives in `src/protocols/control_plane_ws.hpp` and
`../control-plane/backend/src/types/controlPlaneWs.ts`. Update both definitions, validation,
tests, and documentation together whenever the contract changes; there is no code generation.

`engine_status` carries `engine_status: { engine_id, boot_id, version: "2", uptime_seconds,
state, route_snapshot_version, metrics }`. IDs are nonempty strings; uptime is a nonnegative integer.
`boot_id` identifies one process start: it stays unchanged across reconnects and changes on restart.
State supports only `starting` and `ready`; ready means startup completed and the engine can
accept SIP traffic. `route_snapshot_version` is an optional integer, omitted until a valid
route snapshot is applied; JSON `null` is not accepted. Status receives no application ACK and is never replayed.
Call and registration ACK behavior stays unchanged; calls retain their reconnect replay behavior.
The engine sends a fresh status immediately after connecting and every **5 seconds** afterward.
Delivery is best-effort: one pending engine-side status is replaced by the newest snapshot
before submission to Glaze. Glaze owns transport buffering and serializes outgoing frames.
Status shares the serialized WebSocket write path with events, but bypasses the application ACK queue, so an event awaiting ACK does not block heartbeats. Disconnect
and stop cancel the timer; reconnect discards pending status and takes a fresh snapshot.
Status uses the existing Glaze transport and JSON helpers without expecting a response.

Status is a replaceable snapshot: if one is missed, the next supplies fresh data.
Retrying or replaying an old snapshot adds little value and can delay newer information.
The backend uses heartbeat freshness and marks an engine offline after **10 seconds**
without a valid status.

Call lifecycle events require application ACKs because losing an event can leave incorrect
database state. WebSocket/TCP already provides ordered, reliable transport while the
connection is healthy. An application ACK for status would confirm backend processing
of each snapshot, which this feature does not require.

```json
{"type":"engine_status","engine_status":{"engine_id":"engine-01","boot_id":"unique-per-process-start","version":"2","uptime_seconds":1234,"state":"ready","route_snapshot_version":42,"metrics":{"calls_active":0,"calls_peak":2,"calls_total":10,"registered_users":3}}}
```

## Call metric storage

`SbcApp` owns `Metrics`, which owns `CallMetrics` and exposes it through `calls()`.
Call storage is independent of serialization and transport; backend Prometheus export
is separate from engine metric storage. `CallManager` borrows `CallMetrics&`; the aggregator
must outlive the manager. Active counts live logical sessions, including setup, until
`schedule_remove()` retires them. Only successful new-session creation increments active
and total. Duplicate creation, SIP legs, retransmissions, failover attempts, and destruction
of retired sessions do not affect counts.

`session_created()` increments unsigned active and total counts and updates peak.
`session_removed()` decrements only active and does nothing at zero. One mutex protects
all updates and coherent, owned `snapshot()` copies, preserving `peak >= active`.
Peak and total persist for the process lifetime across removals and reads; only a new
instance resets them to zero. Call snapshots do not change the WebSocket contract.

## Live registration counting

`BindingStore::count_registered_users(now)` counts distinct AORs with at least one
contact whose `expires_at_ > now`. Multiple contacts count once; expired contacts
do not count, even before the next sweep. Refresh and deregistration affect the
count through the existing bindings without changing cleanup scheduling.
All BindingStore access, including counting, belongs exclusively to the SIP thread.

## Complete status aggregation

`EngineStatusSource::snapshot()` returns an owned internal `EngineSnapshot` containing
engine ID, boot ID, version, uptime, and boolean readiness, with no WebSocket DTO dependency.
`RoutingMetrics::snapshot()`, `CallMetrics::snapshot()`, and `RegistrationMetrics::snapshot()`
return owned `RoutingSnapshot`, `CallSnapshot`, and `RegistrationSnapshot` values respectively.
All component snapshot structs are internal and independent of the WebSocket status DTO. `Metrics::snapshot()` collects these owned
engine, routing, call, and registration snapshots and constructs one complete
`Protocols::EngineStatus`, mapping readiness to protocol state and aggregating business metrics.
Uptime uses the fixed startup time and existing steady clock. Call counts are copied
under one lock, routing status under its separate lock, and readiness and the published
registration count are atomic. Reads are brief and locks are never nested. Each component
is internally consistent; the combined snapshot does not represent one atomic instant
across components. Call peak and total survive removals and reads for the process lifetime.

`Metrics` owns `RegistrationMetrics` and exposes it through `registrations()`.
`RegistrarActions` borrows a reference and publishes the live AOR count only through
`refresh_metrics(now)`, throttled to once per second.
`MessageRouter::process_pending_media_events()` calls it on the SIP thread even when
expiry cleanup is disabled. Contact updates, wildcard removal, and binding sweeps do
not publish metrics. `SbcApp` only wires ownership and references. Status reads owned
`RegistrationSnapshot` values through relaxed atomics, without touching bindings or
acquiring another lock. The aggregator outlives registrar processing and status readers.
Registration changes and silent expiry can take up to one second to appear in metrics,
plus SIP event-loop scheduling delay. WebSocket visibility additionally depends on the
existing five-second status sampling interval.

## Status serialization dependencies

`Metrics::serialize_status()` collects a fresh snapshot, builds the existing `engine_status`
envelope, and returns `Result<std::string>` using the shared Glaze helpers in
`src/protocols/ws_serialization.hpp`. `ControlPlaneClient` borrows a non-owning `Metrics&`
and only schedules serialization and hands successful payloads to `WsConnection::write_status()`.
Serialization failures are logged and the next periodic send is still scheduled.

The CMake dependency map is `control_plane -> metrics -> protocols -> sbc_core`,
with `control_plane -> protocols` for reliable event serialization. `protocols` owns
the shared envelope helpers and depends on Glaze; it has no dependency on the metrics
library or control-plane transport. The compile-time engine version constant lives in
`src/core/engine_version.hpp`, shared through `sbc_core`.
`SbcApp` initializes the aggregator before starting the client and keeps it alive until
the client and its asynchronous work have stopped. Timer, replacement, reconnect, and ACK
queue responsibilities remain in the client and transport.
