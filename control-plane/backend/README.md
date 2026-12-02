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

Set `DATABASE_URL` for the database you want to use, then follow the matching workflow below.

### Fresh development database

```bash
docker compose up -d        # start local Postgres
npm run db:push
npm run db:seed             # seed default route
```

`db:push` creates the full schema from `src/db/schema.ts`, including both v2 tables. The seed creates the default table and adds the `sample-callee` rule directly to v2. Rerunning it leaves an existing rule with that ID in place.

### Upgrade and cut over to v2 routing

Schedule the backfill and the API/websocket cutover in the same maintenance window. Pause legacy route writes from all sources before running the backfill. Keep them paused through cutover and verification. Changes to legacy routes after the copy will be absent from v2.

Point `DATABASE_URL` at the existing backend database and run the following from this directory for either initialization path.

```bash
npm run db:migrate
```

- **Pre-v2 schema.** Run `npm run db:migrate` directly. Migration [0000](drizzle/0000_create_v2_route_storage.sql) uses the existing `route_tables` table to create the v2 schema, then migration 0001 backfills it.
- **Schema initialized with v2 `db:push`.** Run `npm run db:migrate` after the push. The runner verifies the two v2 tables against migration 0000 before recording it as applied, then applies migration 0001. If it reports a partial or mismatched schema, reconcile the v2 tables with the 0000 DDL while preserving any existing data, then retry.

Migration [0001](drizzle/0001_backfill_legacy_routes.sql) is a one-time copy from `route_rules` into `route_rules_v2` and `route_targets_v2`. Each legacy row becomes a rule with its original priority and one SIP target with the original address, port, and codec. An exact URI becomes a literal destination user and `*` becomes the catch-all pattern `_.`.
A URI such as `sips:*@example.test` becomes the literal user `*`. User extraction preserves case
and handles SIP/SIPS scheme casing, bracketed IPv6 hosts, ports, and URI parameters. The legacy
rows remain in place.

#### Resolve preflight errors

The migration reports the affected `route_rules.id` values before inserting any v2 rows. Inspect those legacy rows and make the appropriate corrections as part of the maintenance window.

| Error | Resolution |
| --- | --- |
| No extractable SIP user | Correct the URI to a supported `sip:user@host` or `sips:user@host` form. Use `*` if the route is intended as a catch-all. |
| SIP user starts with `_` | Choose a destination user without a leading underscore and coordinate the change with callers. V2 interprets a leading underscore as pattern syntax. |
| Distinct same-table URIs share a SIP user | Review the affected routes together. Consolidate them if they should share a destination, or assign distinct users if they must route separately. Changing only the URI host or scheme still leaves the same destination user. |

Repeating the same URI within one table is allowed, as is reusing a user in another table. A
preflight failure rolls back the backfill. After correcting the reported rows, rerun
`npm run db:migrate` before deploying the cutover.

#### Verify routing at cutover

After deploying the v2 backend and engine, verify that the API lists the converted routes and that the engine receives the v2 snapshot. Check representative calls before enabling route writes through the v2 API.

V2 matches literal routes by destination user, so a URI with the same user and a different host can now match. Destination specificity and then source ranking take precedence over numeric priority. Backfilled rules have no source restrictions, so priority breaks ties between equally specific matches. For example, if a legacy catch-all at priority 1 won over an exact route for `sip:123@example.com` at priority 10, the converted literal `123` wins over `_.` for that user. Review overlapping routes and test both literal and catch-all destinations during cutover.

## Development

```bash
npm run dev      # build + run
npm run lint
npm run format
npm start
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
- `npm run db:generate` — generate a migration file from schema changes in `src/db/schema.ts`
- `npm run db:seed` — seed the default route table (requires schema already applied via `db:push` or `db:migrate`)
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

### Routes — `/api/b2bua/routes`

All endpoints use the `default` table. The API accepts v2 rules with `id`, `priority`, `match`,
`action`, `targets`, and `rewrite` as defined in the shared
[rule schema](../../schemas/b2bua/sip_route_rule.json). Use a nonempty, URL-encoded rule ID in
paths. Backfilled rules keep their `legacy-<id>` IDs. Multiple rules can share a priority.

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
| `rewrite` | Required object. `strip_prefix` and `add_prefix` are optional strings or `null`. `from_rewrite` and `to_rewrite` accept only omission or `null`. |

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
