# AGENTS.md — control-plane/backend

Guidance to LLM when working in this directory. Read together with:
- `SBC/AGENTS.md` — the overall SBC project (the C++ B2BUA engine this backend manages)
- `SBC/control-plane/backend/README.md` — backend setup/dev docs
- `SBC/control-plane/frontend/README.md` — frontend setup/dev docs

## What this is

Express/TypeScript API backing the SBC control-plane web UI. It owns the SIP route table (the
B2BUA routing config the C++ engine reads) in Postgres, and exposes it to the frontend over REST.
It does not talk to the engine directly (no shared process, no RPC) — it is the source of truth
the engine's config loader/route table is expected to read from, matching the schemas below.

## Stack

Express 4, TypeScript (NodeNext modules), Drizzle ORM, `pg`, Zod validation, `http-status-codes`.

## API response envelope

Every endpoint returns one of these two shapes — always use `sendSuccess`/`sendError` from
`src/utils/apiResponse.ts`, never call `res.json()` directly:

```ts
{ success: true,  data: T }
{ success: false, error: { message: string, details?: unknown } }
```

Status codes always come from `http-status-codes` (`StatusCodes.OK`, `StatusCodes.NOT_FOUND`,
...) — never hardcode a numeric status. `NotFoundError` / `BadRequestError` / `UnauthorizedError`
/ `ServiceUnavailableError` (in `src/errors/`) each carry their own `statusCode`; `throw` them
from a controller and `errorHandlerMiddleware` turns them into the envelope automatically.

## Error handling

- `express-async-errors` is imported once in `app.ts` — plain `async` route handlers that throw
  are automatically forwarded to `errorHandlerMiddleware`. Don't add manual try/catch or a
  wrapper around controllers for this; it's already handled.
- `errorHandlerMiddleware` special-cases DB connectivity errors (raw `ECONNREFUSED`/`ENOTFOUND`/
  `ETIMEDOUT`, or the same wrapped inside a Drizzle `DrizzleQueryError.cause`) into a clean
  `503 Database unavailable` instead of leaking a stack trace to the client.
- `db/client.ts` has a `pool.on('error', ...)` guard — without it, an idle client's async error
  event is an uncaught exception that kills the process. Don't remove it.
- `checkDbConnection()` runs once at startup (non-fatal) to log whether Postgres is reachable.

## Database

- Schema: `src/db/schema.ts` (Drizzle). Routing uses `route_tables` for versioning,
  `route_rules` for rules, and `route_targets` for ordered failover targets.

## Protocol / schema source of truth

The route payload shape (`SipRouteRule`, `SipRouteSnapshot`) is defined by the JSON Schema files in
`schemas/b2bua/*.json` (`sip_route_rule.json`, `sip_route_snapshot.json`, `sip_route_update.json`).
Shared route-match behavior is specified by `schemas/b2bua/rule_match_vectors.json`; engine and backend
tests must consume it.
`src/types/sipRoutes.ts` hand-mirrors those schemas — there is no codegen step, so if
`schemas/b2bua/*.json` changes, update `src/types/sipRoutes.ts` (and the Drizzle schema / frontend
`features/routes/types.ts`) to match by hand. Check `schemas/b2bua/*.json` when in doubt about
field names, optionality, or int ranges.

## Conventions

- Single quotes, 2-space indent, 120-col width (`.prettierrc`) — run `npm run format`.
- `strictNullChecks` + `noImplicitAny` on; `any` is allowed by lint config (`no-explicit-any` is
  off) but prefer typed where easy.
- Controllers stay thin: query via `db`, map rows to the response type, `sendSuccess`/throw an
  error class. Business logic doesn't belong in route files.

## Engine status contract

Optional `engine_status.metrics` contains `calls_active`, `calls_peak`, `calls_total`,
and `registered_users`. Omission means unavailable; zero is valid. When present, all four
fields are required nonnegative integers, and `calls_peak >= calls_active`.
The backend validates this strict nested object and rejects null, incomplete objects,
invalid numbers, and unknown fields. Backend stored and returned status values own copies
of metrics. The engine aggregator now populates all four fields, including zeros.
Each component is internally consistent; collection uses separate brief reads without
nested locks and does not represent one atomic instant across components. Registration
counts are published by the SIP thread; call peak and total persist for the process lifetime.
Each heartbeat replaces previous values without ACK. UI rendering, polling, and ACK handling remain unchanged.

The shared contract is `engine/src/protocols/control_plane_ws.hpp` and
`control-plane/backend/src/types/controlPlaneWs.ts` (repository-relative). Keep both definitions,
validation, tests, and documentation synchronized by hand whenever the contract changes.

```json
{"type":"engine_status","engine_status":{"engine_id":"engine-01","boot_id":"unique-per-process-start","version":"2","uptime_seconds":1234,"state":"ready","route_snapshot_version":42,"metrics":{"calls_active":0,"calls_peak":2,"calls_total":10,"registered_users":3}}}
```

IDs are nonempty strings; uptime is a nonnegative integer. `boot_id` stays unchanged across
reconnects and changes on process restart. State supports only `starting` and `ready`. Ready
means startup completed and the engine can accept SIP traffic. `route_snapshot_version` is
an optional integer, omitted until a valid route snapshot is applied. JSON `null` is rejected.
Status receives no application ACK and is never replayed. Call and registration ACK behavior stays unchanged;
call events retain reconnect replay. `engineStatusSchema` and `engineStatusEnvelopeSchema` in `src/types/controlPlaneWs.ts`
validate the payload and complete envelope with Zod, reject unknown properties, and do not
access the database. `EngineStatus` is inferred from the payload schema. The websocket channel
validates status before storing it, independently of database-backed call and registration
processing. Run
`npm run test:unit` to exercise validation without Postgres.

`src/ws/engineStatusStore.ts` exports the process-local `engineStatusStore` and an isolated
`EngineStatusStore` class for tests. Configure a unique, nonempty `engine_id` for each deployment
and keep it stable across restarts. Each known engine retains its own owned status, backend UTC
receive timestamp, monotonic receive time, and owning socket. The first valid status binds a
socket to one engine ID; invalid status never binds a socket or refreshes heartbeat age.
Identity changes on a bound socket are ignored.

A new socket's first valid status with a duplicate ID replaces only that engine's owner and
status, including lower uptime after restart. The superseded socket cannot reclaim ownership,
change identity, or refresh the record. Its closure cannot mark the replacement offline.
Other engine records and connectivity remain independent. Opening an unidentified connection
has no effect on known engines; replacement happens only on valid status.

`get(engineId)` returns an owned status and `received_at` (ISO-8601 UTC).
`snapshot(engineId)` and `connectivity(engineId)` compute that engine's connectivity; unknown
IDs return `unknown`. Socket references and monotonic timestamps stay internal, with ownership
checked via `isOwnedBy`. Offline records retain the latest payload and timestamp until backend
restart; there is no persistence or sharing between backend processes. The existing no-argument
readers select the engine with the most recently accepted heartbeat. REST and Prometheus use the collection reader.
`snapshots()` returns owned snapshots of all known engines, sorted by ascending engine ID
using JavaScript string ordering, including offline records.

`GET /api/engine/status` returns:
```json
{"success":true,"data":{"engines":[{"status":"online","last_seen_at":"2026-12-31T10:00:00.000Z","engine_status":{"engine_id":"engine-01","boot_id":"boot-01","version":"2","uptime_seconds":1234,"state":"ready"}}]}}
```
The collection is sorted by ascending engine ID using JavaScript string ordering. Before any
valid heartbeat, it returns `{ "success": true, "data": { "engines": [] } }`.
Offline records retain their latest payload and receive timestamp until backend restart;
there is no expiry eviction or persistence. Each response owns its records and nested metrics.
This replaces the single-engine REST response: coordinate deployment with the frontend commit
that consumes `data.engines`. The engine-to-backend WebSocket payload is unchanged.
The engine sends status on connection and every 5 seconds. For each engine, `online` requires
its owning socket to be open and its latest valid heartbeat to be less than 10 seconds old.
At exactly 10 seconds or on owner disconnect it is `offline`, retaining its last status.
The 10-second timeout spans two 5-second heartbeat intervals: it gives a delayed heartbeat
an extra interval to arrive while reporting silent connections sooner than a 20-second timeout.
A 5-second timeout would expire when the next heartbeat is due, leaving no margin for network
or scheduling delays. At the 10-second boundary, a late heartbeat can still cause a brief offline
report; the next valid heartbeat restores online status. Socket closure is reported immediately.
Elapsed time uses a monotonic clock; `last_seen_at` is the backend UTC receive timestamp.
Only an engine's owning socket may refresh its status; superseded socket messages and closure
cannot affect its replacement. Backend restart clears all records, returning the REST collection to an empty array.
Online means control-plane connectivity, not SIP readiness. Prometheus export remains separate;
offline reasons and additional details are deferred.

The event channel supports concurrent engine connections. Every connection receives an initial
snapshot, and snapshot broadcasts reach all open sockets. Call and registration events from
all connections share ordered processing; each event receives its ACK on its originating socket
when open. Disconnecting one engine does not interrupt another engine's events or snapshots.
Status ownership must never globally gate event reception, queued processing, or ACK delivery.
Per-engine socket ownership applies only to status tracking.

**Status messages must not enter the call-event ACK chain.** Valid and invalid status
messages receive no ACK; invalid status leaves the stored payload and receive timestamp unchanged.

Status describes the engine now; it is not an event that needs reliable delivery. If an update
is lost, the next heartbeat replaces it. Replaying old status could incorrectly make an engine
appear healthy.

The existing ACK protocol tracks one outstanding call or registration event without a message
ID. An ACK for status could accidentally acknowledge that event. Putting status in the same
queue would avoid that ambiguity but make heartbeats wait behind database processing.

The chosen design preserves the existing generic ACK structure for call and registration
events. The engine sends periodic `engine_status` messages without waiting for an ACK,
adding them to the event retry/replay queue, or changing the outstanding event ACK state.
The backend validates and stores status immediately, outside database-backed event processing,
and sends no response for valid or invalid status. No message IDs, status ACKs, or redesign
of the engine event-delivery mechanism are required. Connectivity uses the latest valid heartbeat received by the backend.

Run `npm run test:unit` from `control-plane/backend` for schema, store, and fake-engine
WebSocket tests without Postgres. `tests/engineChannel.ts` verifies the initial snapshot,
valid status storage, invalid status preserving backend freshness, and exactly one ACK per
call or registration event. Controlled handler promises prove status updates while event
processing is pending; ping/pong barriers and bounded waits avoid arbitrary sleeps. Test
sockets close gracefully and server shutdown is awaited.

Preserve these ACK-isolation tests when changing channel dispatch. Run
`npm run simulator:test` for fake-engine simulation coverage and the existing route
simulator regressions.


## Prometheus snapshot export

`GET /metrics` returns Prometheus text using `@prometheus-io/client`, outside the JSON API
envelope. Scrapes read owned process-local snapshots of every known engine, with no database queries.
Configure Prometheus to scrape the backend HTTP port at `/metrics`.

| Metric | Type | Meaning |
| --- | --- | --- |
| `sbc_engine_connected` | gauge | 1 for a fresh owning connection; 0 for a known offline engine. |
| `sbc_engine_last_received_timestamp_seconds` | gauge | Backend UTC heartbeat receive time in Unix seconds; absent before first heartbeat, retained offline. |
| `sbc_engine_calls_active` | gauge | Absolute live logical sessions, including setup. |
| `sbc_engine_calls_peak` | gauge | Process lifetime peak live sessions. |
| `sbc_engine_calls_total` | counter | Absolute process lifetime logical sessions created. |
| `sbc_engine_registered_users` | gauge | Live registered AOR count. |
| `sbc_engine_uptime_seconds` | gauge | Latest reported whole-second uptime. |
| `sbc_engine_info` | gauge | 1 with a `version` label. |
| `sbc_engine_route_snapshot_version` | gauge | Applied route version, omitted until available. |

All engine metrics require an `engine_id` label, including connectivity and last-received
timestamp; info also carries `version`. Each engine exports its own absolute values without
aggregation. Before any valid heartbeat there are no engine series.
Connectivity is zero for known offline engines and their last-received timestamps remain available.
Business samples are omitted when that engine reaches the monotonic 10-second heartbeat timeout
or its owner closes. Prometheus marks those business series stale after a successful scrape;
they are not exported as zero. Missing optional values are omitted; valid online zeros are exposed.

Example samples for two known engines:

```text
sbc_engine_connected{engine_id="engine-01"} 1
sbc_engine_connected{engine_id="engine-02"} 0
sbc_engine_last_received_timestamp_seconds{engine_id="engine-01"} 1798711200
sbc_engine_last_received_timestamp_seconds{engine_id="engine-02"} 1798711190
sbc_engine_calls_total{engine_id="engine-01"} 10
```

Starting engines can be connected. Uptime is not extrapolated between heartbeats.

An isolated registry per scrape exposes absolute totals: repeated snapshots and concurrent or
repeated scrapes never add calls. Engine restart may lower the counter on the same engine series;
Prometheus reset handling applies (`rate`/`increase`). Old version labels disappear at the next
scrape. Backend restart clears status history. Engine transport remains exclusively WebSocket.

Prometheus `up` measures backend scrape availability, which differs from engine connectivity:
a successful scrape may report `sbc_engine_connected{engine_id="engine-01"} 0`. A failed scrape cannot establish engine
offline status. Prometheus stores history; the backend retains only the latest snapshot per engine.

Run `npm run test:unit` and `npm run simulator:test` for exposition and fake-engine coverage.
Reuse the SIPp call and REGISTER scenarios for full-stack verification; scrape after a heartbeat
to check call totals and live registrations, including deregistration and expiry.

The full-stack assertions reuse the existing SIPp templates. Against an isolated, configured
engine/backend pair (route `service` to the suite's callee on port 5061), run from `engine/`:

```sh
tests/.venv/bin/pytest tests/integration/b2bua --live-engine -k prometheus --live-backend-url http://127.0.0.1:3001
```

The tests expect no concurrent traffic: they verify one new call, stable repeated scrapes,
REGISTER, refresh without double counting, and deregistration. Live mode provisions test SIP
users through the existing harness. These cases are excluded from stub-only runs.


## Optional local scraping

Keep Prometheus in the Compose `observability` profile, with no engine/backend dependency
on it. Scrape backend `/metrics`, never the engine. Keep the image version pinned, the
configuration mount read-only, the UI bound to `127.0.0.1:9090`, and history in its own volume.
The host backend target is `host.docker.internal:3001` with Linux `host-gateway` mapping;
backend port changes require updating that target. Do not expose the unauthenticated backend
to untrusted networks to make scraping work.

Run `just prometheus-check` (`promtool check config` in the pinned service image) after
configuration changes. Run `npm run build`, `npm run test:unit`, and `npm run simulator:test`
without Prometheus. For live SIPp history checks, set `SBC_TEST_PROMETHEUS_URL` as documented
in README's "Optional local Prometheus history" section. Preserve standalone test behavior.
That section documents startup, queries, retention, resets, and Docker network access.
Never delete the Postgres volume when resetting Prometheus history; data deletion needs approval.


## Concurrent engine lifecycle verification

From `control-plane/backend`, run:

```sh
npm run build
npm run test:unit
npm run simulator:test
SBC_TEST_DATABASE_URL=postgresql://user:password@127.0.0.1:5432/test_database npm run simulator:test
```

The database-free run exercises real WebSocket, REST, and Prometheus paths with event handlers
stubbed. The database-enabled run must also pass the “concurrent engine lifecycle with PostgreSQL
persistence” case without skipping it for final acceptance. Use a test PostgreSQL database and a
role allowed to connect and create temporary tables. This scenario uses the real call and
registration controllers with one session's temporary `calls` and `sip_registrations` tables;
it does not migrate or write permanent application tables. Route/user reads use shared fixtures,
so this verifies broadcast delivery rather than route/user database mutation.

Acceptance requires all of the following in one lifecycle:

1. Connect two distinct engine IDs, publish different metrics, and verify both sorted REST records
   and independent Prometheus label sets. Status messages receive no ACK.
2. Deliver identical nonempty route/user snapshots and the same broadcast sequence to both sockets,
   including after replacement. Every connection also receives its initial shared snapshot.
3. Send call and registration events from both sockets. Each event gets exactly one successful ACK
   on its originating socket only. In the database-enabled run, verify both engines' rows in SQL.
4. Disconnect one engine: retain its offline REST record, export its connectivity as zero, omit its
   business metrics, and keep the other engine online and processing events.
5. Reconnect the same ID with a new boot ID and lower uptime. Replace it again while its prior
   connection is still open, then send a late status and close that superseded connection.
   Neither action may change the replacement payload, freshness timestamp, or connectivity.
6. Confirm broadcasts, event ACKs, persistence, and both metric series still work after recovery.

The helper owns peer socket cleanup and awaits HTTP server shutdown. Tests use bounded frame
waits and ping/pong barriers rather than arbitrary sleeps. Temporary SQL tables last only for
their database session. Keep this coverage when changing status ownership or channel dispatch.

Routing and user snapshots remain shared across engines. This work does **not** introduce per-site
routing, tenant isolation, or database record attribution to engines. Calls still use their existing
SIP call IDs; registration records still use AOR/contact identity. Distinct test IDs avoid collisions;
per-engine status ownership does not partition event processing or database keys.
