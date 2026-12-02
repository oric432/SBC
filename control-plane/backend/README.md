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

`db:push` creates the full schema from `src/db/schema.ts`, including both v2 tables. The seed writes to the legacy route table, so run it before the backfill if you want the sample route copied to v2. Use the schema-push upgrade path below to apply the backfill.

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

The later cutover release switches the routes API and the engine websocket snapshots to the v2 tables. After deploying it, verify that the API lists the converted routes and that the engine receives the v2 snapshot. Check representative calls before enabling route writes through the v2 API.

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
| 404 Not Found | Route with given priority (or the `default` route table) doesn't exist |
| 409 Conflict | Priority/target priority collision (Postgres class `23`, or swap target vanished mid-transaction) |
| 503 Service Unavailable | Database unreachable |
| 500 Internal Server Error | Unexpected error |

### `SipRouteRule`

```ts
{
  uri: string;
  sip_address: string;
  port: number;          // 1-65535
  codec?: string | null;
}
```

### Routes — `/api/b2bua/routes`

All routes operate on the single `default` route table.

#### `GET /api/b2bua/routes`

Returns the full route snapshot.

Response `data`:
```ts
{
  table_id: string;
  version: number;
  routes: Record<string /* priority */, SipRouteRule>;
}
```

#### `POST /api/b2bua/routes`

Create a route. Body:
```ts
{
  priority: number;      // >= 1
  uri: string;
  sip_address: string;
  port: number;          // 1-65535
  codec?: string | null;
}
```

Response: `201 Created`, `data` is the created `SipRouteRule`.

#### `PUT /api/b2bua/routes/:priority`

Replace the route at `:priority`. Body: same shape as `POST` (the body's `priority` may differ from the URL param to move the route to a new priority).

Response: `data` is the updated `SipRouteRule`. `404` if no route exists at `:priority`.

#### `PATCH /api/b2bua/routes/:priority/swap`

Swap the route at `:priority` with the route at `targetPriority`, applying new field values to the source route in the same call. Body:
```ts
{
  targetPriority: number; // >= 1
  uri: string;
  sip_address: string;
  port: number;           // 1-65535
  codec?: string | null;
}
```

Response: `data` is the updated `SipRouteRule` (now at `targetPriority`). `404` if `:priority` doesn't exist, `409` if `targetPriority` doesn't exist.

#### `DELETE /api/b2bua/routes/:priority`

Delete the route at `:priority`. Response: `data` is `undefined`. `404` if no route exists at `:priority`.
