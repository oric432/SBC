# Control Plane Backend

## Quick Start with Just

To see all available commands, simply run:
```bash
just
```
To quickly start the development server:
```bash
just run-dev
```

## Setup

```bash
npm install
cp .env-example .env        # adjust DATABASE_URL if needed
```

Set `DATABASE_URL` to a fresh database.

```bash
docker compose up -d        # start local Postgres
npm run db:push
npm run db:seed             # seed default route
```

`db:push` creates the schema in `src/db/schema.ts`, including `route_rules` and
`route_targets`. The seed creates the default route table and adds the `sample-callee` rule.
Rerunning the seed preserves any existing rule with that ID.

### Upgrade legacy routing

For a populated database, pause route writes and set `DATABASE_URL` in the backend's `.env` or
shell environment to point at that database. From `control-plane/backend`, run this command
before starting the current backend:

```bash
npm run db:migrate
```

The migration renames the legacy table to `route_rules_legacy` and creates the current
`route_rules` and `route_targets` tables
in the same transaction as the backfill. Rerunning the command after it succeeds is safe.
For a database already initialized with the current `db:push` schema, the runner verifies the
two routing tables and records the migrations. Databases with intermediate `route_rules_v2` or
`route_targets_v2` tables require reconciliation before running the upgrade.

Each legacy rule keeps its priority and gets one SIP target with the original address, port,
and codec. The legacy wildcard `*` becomes `_.`. An exact SIP or SIPS URI becomes a
case-preserving literal destination user. URIs with a percent-escaped user or a password
require manual review because PJSIP can print a different user string for them. Table IDs and versions are preserved.

If preflight fails, the transaction rolls back and the error lists the original
`route_rules.id` values. Correct the legacy rows and rerun the migration.

| Preflight error | Resolution |
| --- | --- |
| No extractable SIP user | Supply a SIP or SIPS URI with a user, or use `*` for a catch-all. |
| SIP user starts with `_` | Coordinate a new user with callers because v2 treats a leading underscore as pattern syntax. |
| Distinct URIs share a user within a table | Consolidate the routes or assign distinct users. Changing the host alone leaves the collision in place. |

After cutover, verify representative calls. Literal matches now rank ahead of the catch-all,
and different hosts with the same destination user match the same literal rule.

## Development

```bash
npm run dev      # build + run
npm run lint
npm run format
npm start
```

The migration regression test requires a PostgreSQL role with `CREATEDB`. Point
`SBC_TEST_DATABASE_URL` at an existing database on a development PostgreSQL server.
`npm test` builds the backend, creates a fresh test database, and drops it after the test.

```bash
SBC_TEST_DATABASE_URL=postgresql://sbc:sbc@localhost:5432/postgres npm test
```

## Environment Variables

Copy `.env-example` to `.env` and configure the following:

- `DATABASE_URL`: PostgreSQL connection string.
- `PORT`: Port the server runs on (defaults to `3001`).
- `NODE_ENV`: Application environment (`development`, `production`, `test`).
- `FRONTEND_URL`: Frontend server URL for CORS validation.
- `LOG_LEVEL`: Log severity threshold (`error`, `warn`, `info`, `http`, `verbose`, `debug`, `silly`). Stack traces are printed only for `verbose` and `debug` levels.
- `CALL_HISTORY_RETENTION_DAYS`: How many days of terminated calls to keep before the nightly cleanup job (`src/jobs/callHistoryCleanup.ts`) deletes them (defaults to `30`). Active calls are never deleted.

## Database (Postgres + Drizzle ORM)

- `docker compose up -d` / `docker compose down` — start/stop local Postgres (creds in `docker-compose.yml`: `sbc`/`sbc`/`sbc_control_plane`, port 5432)
- `npm run db:push` — apply the schema to the configured database
- `npm run db:migrate` — upgrade an existing routing schema
- `npm run db:generate` — generate a migration file from schema changes in `src/db/schema.ts`
- `npm run db:seed` — seed the default route table (requires schema already applied via `db:push`)
- `npm run db:studio` — open Drizzle Studio to browse tables

Schema lives in `src/db/schema.ts`. Migration files and their metadata live in `drizzle/`.

## API Reference

Base URL: `http://localhost:<PORT>` (`PORT` defaults to `3001`).

### Response envelope

All endpoints return JSON in one of two shapes:

```jsonc
// success
{ "success": true, "data": <T> }

// error
{ "success": false, "error": { "message": "...", "details": <optional> } }
```

### Errors

| Status | Meaning |
|---|---|
| 400 Bad Request | Body/param failed schema validation, or invalid data (Postgres class `22`) |
| 404 Not Found | Rule ID or default route table is missing |
| 409 Conflict | Duplicate rule ID, missing swap target, or the 512-rule limit |
| 503 Service Unavailable | Database unreachable |
| 500 Internal Server Error | Unexpected error |

The optional [route simulator](simulator/README.md) runs as a separate local program.

### Routes — `/api/b2bua/routes`

All endpoints use the `default` table. The API accepts v2 rules with `id`, `priority`, `match`,
`action`, `targets`, and `rewrite` as defined in the shared
[rule schema](../../schemas/b2bua/sip_route_rule.json). Use a nonempty, URL-encoded rule ID in
paths. Multiple rules can share a priority.

| Method and path | Request and response |
| --- | --- |
| `GET /` | Returns `{ schema_version: 2, table_id, version, routes }`. The `routes` array contains full rules and each rule lists its targets in failover order. |
| `POST /` | Accepts a full v2 rule with a unique ID. Returns the created rule with status 201. |
| `PUT /:id` | Replaces the rule, including its targets. The body has the same shape as POST and its ID must equal the path ID. Returns the updated rule. |
| `PATCH /:id/swap` | Accepts `{ target_id, rule }`, where `rule` contains the source rule’s `match`, `action`, `targets`, and `rewrite`. Exchanges the two rules’ priorities, applies the source edits, and returns the updated source rule. |
| `DELETE /:id` | Deletes the rule and its targets. Returns status 200 with `{ "success": true }`. |

The edit, delete, and swap paths now use rule IDs where they previously used priorities.
Clients that use the legacy priority-keyed API need to adopt the v2 request and response shapes.
For example, send this body to `POST /api/b2bua/routes` or `PUT /api/b2bua/routes/office`.

```json
{
  "id": "office",
  "priority": 10,
  "match": {
    "dest_pattern": "_9NXX",
    "source_cidr": ["192.0.2.0/24"],
    "source_user": "alice"
  },
  "action": "route",
  "targets": [
    { "kind": "sip", "address": "trunk.example.test", "port": 5060, "codec": "PCMA", "timeout_ms": 2000 },
    { "kind": "registered", "address": "desk@example.test", "port": 0 }
  ],
  "rewrite": { "strip_prefix": "9" }
}
```

To swap its priority with `backup` and change `office` into a reject rule, send this body to
`PATCH /api/b2bua/routes/office/swap`.

```json
{
  "target_id": "backup",
  "rule": {
    "match": { "dest_pattern": "9000", "source_cidr": [] },
    "action": "reject",
    "targets": [],
    "rewrite": {}
  }
}
```

#### Validation

| Field | Accepted values |
| --- | --- |
| `id`, `target_id` | Nonempty strings up to 256 UTF-8 bytes. A swap requires two different IDs. |
| `priority` | Signed 32-bit integer. Lower values win when destination and source specificity tie. At equal priority, reject wins over route, and rules with the same action tie-break by lexical ID. |
| `match.dest_pattern` | Nonempty string up to 256 UTF-8 bytes. A leading `_` introduces a pattern that can use digits, `X` (0–9), `Z` (1–9), `N` (2–9), bracketed digit sets and ascending ranges such as `[2-57]`, and an optional final `.` matching one or more characters. Other strings match literally. |
| `match.source_cidr` | Required array of up to 16 IPv4 CIDRs, each at most 64 UTF-8 bytes with a prefix length from 0 to 32. An empty array leaves the source IP unrestricted. |
| `match.source_user` | Exact source user up to 256 UTF-8 bytes. Omit it or use `null` to leave the user unrestricted. This condition also applies when the CIDR array is empty. |
| `action` and `targets` | `route` requires 1–5 targets in failover order. `reject` requires an empty array. Each target needs a nonempty address up to 256 UTF-8 bytes. A `sip` target requires a port from 1 to 65535. A `registered` target uses the address as a registrar lookup key and takes its signaling port from the binding. Supply a signed 32-bit integer for its payload port, conventionally `0`. |
| Target `codec` and `timeout_ms` | Codec may be omitted, `null`, `G722`, `PCMU`, or `PCMA`. Timeout is an optional nonnegative signed 32-bit integer. Omission or `0` uses the engine’s 4,000 ms default. |
| `rewrite` | Required object. `strip_prefix` and `add_prefix` accept omission, `null`, the empty string, or a literal SIP URI user prefix. `from_rewrite` and `to_rewrite` accept only omission or `null`. |

Rewrite prefixes can contain ASCII letters, digits, and `-_.!~*'()&=+$,?/`. A `*` is preserved
literally. Whitespace, `#`, and percent escapes are rejected. Invalid prefixes return HTTP 400
with `rewrite.strip_prefix` or `rewrite.add_prefix` in `error.details[].field`. Swap requests
include the `rule.` prefix in those paths.

The API rejects unknown properties. The default table holds up to 512 rules.

#### Snapshots

A successful write commits its rule and target changes together with one table version increment.
GET returns a consistent snapshot ordered by priority and ID, with targets in failover order.
An empty table returns a snapshot such as the following.

```json
{ "success": true, "data": { "schema_version": 2, "table_id": "default", "version": 12, "routes": [] } }
```

The engine connects to `/ws/engine`. On connect and after a committed route write, the backend
reads the current state and sends a `snapshot` message with `seq`, `routes_snapshot`, and
`users_snapshot`. The `routes_snapshot` has the same shape as the GET response’s `data`.
A REST success confirms the database commit. Websocket delivery runs asynchronously, and
reconnecting fetches the current full snapshot.

Route updates on this channel use full v2 snapshots. Sending the shared `SipRouteUpdate` delta
with `expected_version` would require a separate end-to-end change for engine delta application,
version mismatch handling, and full-snapshot recovery.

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
Online means control-plane connectivity. The heartbeat state distinguishes `starting` from SIP-ready
`ready`; Prometheus export remains separate.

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

Each REST collection record includes `engine_status`: its latest validated heartbeat payload.
Offline records retain the last payload as historical information. This exposes readiness, version, uptime and optional route snapshot version without
Prometheus; the WebSocket contract is unchanged. Backend request failure is status unavailable
in the frontend, never proof that the engine is offline.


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


## Optional local Prometheus history

The existing Compose file includes a pinned Prometheus service under the `observability`
profile. Plain `docker compose up -d` still starts only Postgres. The engine, backend,
and simulator do not depend on Prometheus and keep operating if it is stopped.

After starting the backend on its default port 3001 and the engine normally, run from
`control-plane/backend`:

```sh
just prometheus-check
docker compose --profile observability up -d prometheus
curl -fsS http://127.0.0.1:3001/metrics
curl -fsS --get http://127.0.0.1:9090/api/v1/query --data-urlencode 'query=up{job="sbc-backend"}'
```

Open <http://127.0.0.1:9090> for queries and `/targets` for scrape errors. The configuration
scrapes backend `/metrics` every 5 seconds with a 4-second timeout. Allow a heartbeat plus
a scrape (about 10 seconds) for changes to appear. Short calls or registrations between
samples may never appear in active gauges; cumulative call totals still include short calls.

The container reaches the host backend at `host.docker.internal:3001`. The Compose
`host-gateway` mapping supports Linux Docker Engine; Docker Desktop provides host access
through the same hostname. The backend must listen on an interface reachable from Docker
(it currently listens on all interfaces). A backend bound only to host loopback cannot be
scraped this way on Linux. If `PORT` changes, update the target in `prometheus.yml` and
restart Prometheus. Permit the Docker bridge to reach that HTTP port through the host firewall.
Prometheus's UI/API is published only on host `127.0.0.1:9090`; `/metrics` shares the backend's
HTTP port and has no authentication. Keep backend access restricted to trusted local networks;
the localhost Prometheus binding does not restrict backend access.

Useful PromQL queries (select a time range in the graph UI):

| Query | Meaning |
| --- | --- |
| `up{job="sbc-backend"}` | Backend scrape succeeded (1) or failed (0). |
| `sbc_engine_connected{job="sbc-backend",engine_id="engine-01"}` | Engine heartbeat freshness, independent of scrape health. |
| `sbc_engine_calls_active{job="sbc-backend",engine_id="engine-01"}` | Live logical calls at sampling time. |
| `sbc_engine_calls_peak{job="sbc-backend",engine_id="engine-01"}` | Process lifetime peak calls. |
| `increase(sbc_engine_calls_total{job="sbc-backend",engine_id="engine-01"}[5m])` | Calls created over five minutes, accounting for observed counter resets. |
| `sbc_engine_registered_users{job="sbc-backend",engine_id="engine-01"}` | Live registered AORs at sampling time. |

Prometheus retains 15 days in its `prometheus_data` named volume. Container restart or
`docker compose --profile observability stop prometheus` preserves stored samples. Engine
restart resets call peak, total, uptime, and in-memory registrations; retain `engine_id` so
Prometheus can handle counter resets on the same series. Backend restart clears only its latest
snapshot until the next heartbeat; it does not clear Prometheus history. Offline business
series become absent rather than zero. Scraping downtime is a history gap and cannot be backfilled.

To reset only Prometheus history, first stop and remove its container, then explicitly remove
its named volume and start it again. Use `docker volume ls` to identify the Compose-project
prefixed `prometheus_data` volume. This is destructive: obtain approval before deleting data.
Avoid `docker compose down -v`, which also deletes the local Postgres volume.

Validation from `control-plane/backend`:

```sh
# Works without starting the backend, engine, or Prometheus server:
just prometheus-check
# Equivalent configuration validation:
docker compose --profile observability config --quiet
docker compose --profile observability run --rm --no-deps --entrypoint promtool prometheus check config /etc/prometheus/prometheus.yml
# Existing suites run with Prometheus stopped:
npm run build
npm run test:unit
npm run simulator:test
```

For end-to-end history validation, use an isolated engine/backend pair with no concurrent
traffic and route `service` to `127.0.0.1:5061`. Start Prometheus as above, then from `engine/`:

```sh
SBC_TEST_PROMETHEUS_URL=http://127.0.0.1:9090 tests/.venv/bin/pytest tests/integration/b2bua --live-engine -k prometheus --live-backend-url http://127.0.0.1:3001
```

The existing call and REGISTER tests then poll both backend exposition and Prometheus's query
API for call totals, registration, refresh, and deregistration. Without
`SBC_TEST_PROMETHEUS_URL`, they continue checking backend exposition alone.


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
