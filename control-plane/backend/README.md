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

Migration [0001](drizzle/0001_backfill_legacy_routes.sql) is a one-time copy from `route_rules` into `route_rules_v2` and `route_targets_v2`. Each legacy row becomes a rule with its original priority and one SIP target with the original address, port, and codec. An exact URI becomes a literal destination user and `*` becomes the catch-all pattern `_.`. The legacy rows remain in place.

#### Resolve preflight errors

The migration reports the affected `route_rules.id` values before inserting any v2 rows. Inspect those legacy rows and make the appropriate corrections as part of the maintenance window.

| Error | Resolution |
| --- | --- |
| No extractable SIP user | Correct the URI to a supported `sip:user@host` or `sips:user@host` form. Use `*` if the route is intended as a catch-all. |
| SIP user starts with `_` | Choose a destination user without a leading underscore and coordinate the change with callers. V2 interprets a leading underscore as pattern syntax. |
| Distinct same-table URIs share a SIP user | Review the affected routes together. Consolidate them if they should share a destination, or assign distinct users if they must route separately. Changing only the URI host or scheme still leaves the same destination user. |

After correcting the reported rows, rerun `npm run db:migrate` before deploying the cutover.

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
| `DELETE /:id` | Deletes the rule and its targets. |

The edit, delete, and swap paths now use rule IDs where they previously used priorities.
Clients that use the legacy priority-keyed API need to adopt the v2 request and response shapes.
The websocket sends the same v2 route snapshot on connect and after committed route changes.
