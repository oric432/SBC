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
`npm test` compiles the backend and TypeScript tests, runs the backend tests, then runs the simulator tests.
Database-backed tests each create an isolated database and drop it afterward. Use `npm run backend:test`
to run only the tests in `tests/`; compiled tests are written to `dist/test-build/`.
The database tests load `tests/.env` automatically without overriding existing environment variables.
Copy `tests/.env.example` to `tests/.env` and adjust the connection URL for your development server.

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

The engine connects to `/ws/engine`. On connect and after a committed route or SIP user write, the backend
reads the current state and sends a `snapshot` message with `seq`, `routes_snapshot`, and
`users_snapshot`. The `routes_snapshot` has the same shape as the GET response’s `data`.
A REST success confirms the database commit. Websocket delivery runs asynchronously, and
reconnecting fetches the current full snapshot.

Route updates on this channel use full v2 snapshots. Sending the shared `SipRouteUpdate` delta
with `expected_version` would require a separate end-to-end change for engine delta application,
version mismatch handling, and full-snapshot recovery.

### Concurrent-call limits

Route rules and SIP users accept optional `max_calls`: an integer from `0` to
`2147483647`. Positive values configure a concurrent-call limit; `0` means unlimited.
Negative numbers, fractions, strings, and `null` are invalid. Creating a record without
`max_calls` stores `0`. Existing records upgraded by the migration default to unlimited.
Full `routes_snapshot` and `users_snapshot` payloads include positive caps and omit
`max_calls` for unlimited records, including older records with no cap.

The backend intentionally supports a smaller range than the engine's 64-bit
`std::size_t` contract (`0` to `18446744073709551615`). Its maximum of `2147483647`
is sufficient for concurrent-call limits and fits both PostgreSQL `integer` and
JavaScript's exact integer range. Values above this backend maximum are rejected
by API validation, even though the engine can represent them. Every cap accepted
by the backend is valid for the engine; the backend does not need to expose the
engine's entire numeric range. This keeps storage and JSON handling simple without
requiring `bigint` or lossless JSON parsing and serialization.

Route `PUT /:id` replaces the whole rule: omitting `max_calls` clears the previous cap
to unlimited. The `rule` object in `PATCH /:id/swap` has the same replacement semantics
for the source rule; the target rule keeps its cap when its priority changes.

SIP user updates at `PUT /api/sip-users/:id` are partial: omitting `max_calls` preserves
the current cap, including when changing only the password or enabled flag. Send
`{ "max_calls": 0 }` explicitly to clear a SIP user cap; `null` does not clear it.

The backend stores this configuration and delivers it through the existing sequenced
`snapshot` websocket envelope on connection, after mutations, and on reconnection.
The engine enforces concurrent-call limits and produces cap-related SIP failures.
A successful API write confirms configuration persistence, not call admission or enforcement.

The database-backed checks include migration, route and SIP user persistence, and real
engine-channel websocket delivery. Run them against a development Postgres role with
`CREATEDB` access (each test creates and drops an isolated database):

```bash
SBC_TEST_DATABASE_URL=postgresql://sbc:sbc@localhost:5432/postgres npm test
npm run lint
# Run migration and websocket checks directly after building:
npm run build && npx tsc -p tests/tsconfig.json
SBC_TEST_DATABASE_URL=postgresql://sbc:sbc@localhost:5432/postgres node --test dist/test-build/tests/upgradeLegacyRoutes.js dist/test-build/tests/engineCallCaps.js
```
