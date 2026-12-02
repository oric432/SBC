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

`db:push` creates the full schema from `src/db/schema.ts`, including both v2 tables. To bring a database initialized with the v2 push into the tracked migration history, run `npm run db:migrate`. The runner verifies both tables' columns, constraints, and indexes against migration `0000` before recording it as applied, then runs any pending migrations. A partial or mismatched v2 schema stops the migration with an error.

### Upgrade an existing database to v2 storage

For an existing backend database with the pre-v2 schema, point `DATABASE_URL` at that database and run:

```bash
npm run db:migrate
```

The [tracked migration](drizzle/0000_create_v2_route_storage.sql) creates `route_rules_v2` and `route_targets_v2` and depends on the existing `route_tables` table. Let the migration create the v2 tables by skipping `db:push` for this upgrade.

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
