# SBC Control Plane

Web control plane for SBC: React/Vite frontend + Express/Postgres backend for managing SIP routes.

## Stack

- **Frontend**: React 18, TypeScript, Vite 7, Tailwind, Radix/shadcn, Redux Toolkit, React Router
- **Backend**: Express, TypeScript, Drizzle ORM, PostgreSQL, Socket.IO
- **DB**: Postgres 16 (via Docker Compose)

## Prerequisites

- **Node.js >= 20.19** (Vite 7 requirement; Node 22 LTS recommended)
- **npm** (bundled with Node)
- **Docker** + Docker Compose (for local Postgres)

## Project Structure

```
control-plane/
├── backend/     # Express API, Drizzle ORM, Postgres
└── frontend/    # React + Vite SPA
```

## Quick Start with Just

To see all available commands, simply run:
```bash
just
```
To quickly start the Vite development server:
```bash
just run-dev
```

## Setup

### Backend

```bash
cd backend
npm install
cp .env-example .env        # adjust DATABASE_URL if needed
docker compose up -d        # start Postgres (port 5432)
npm run db:migrate          # apply schema
npm run db:seed             # seed default route
npm run dev                 # build + run on http://localhost:3001
```

### Frontend

```bash
cd frontend
npm install
npm run dev                 # http://localhost:5173
```

### Standalone Route Simulator

The **Test a number** dialog and route shadow warnings are available in development builds and
require the standalone simulator. After backend setup, open a separate terminal and run these
commands from `control-plane/backend`:

```bash
npx tsc -p simulator
node ./simulator/dist/simulator/app.js
```

| Variable | Where to set it | Purpose |
|----------|-----------------|---------|
| `DATABASE_URL` | Simulator shell or `backend/.env` | Use the same PostgreSQL connection string as the backend to test saved routes and show warnings for that table. If unset, the simulator uses shared route fixtures. |
| `SBC_SIMULATOR_PORT` | Simulator shell or `backend/.env` | Optional listener port. Defaults to `3002`. For a custom port, also export the same value in the frontend shell before starting Vite. |

Vite forwards `POST /api/b2bua/routes/simulate` to the simulator at `http://127.0.0.1:3002`
by default. Other `/api` requests go to the backend at `http://localhost:3001` by default.
See the [simulator README](../backend/simulator/README.md) for direct HTTP examples.

## Development

| Location | Command | Description |
|----------|---------|-------------|
| backend  | `npm run dev` | build + run |
| backend  | `npm start` | build + run (prod-style) |
| backend  | `npm run lint` / `npm run format` | ESLint check / fix |
| frontend | `npm run dev` | Vite dev server |
| frontend | `npm run build` | typecheck + production build |
| frontend | `npm run preview` | preview production build |
| frontend | `npm run lint` | ESLint |
| frontend | `npm run format` | Prettier |

## Backend Database (Postgres + Drizzle ORM)

- `docker compose up -d` / `docker compose down` — start/stop local Postgres (creds in `backend/docker-compose.yml`)
- `npm run db:generate` — generate a migration from `backend/src/db/schema.ts` after changing it
- `npm run db:migrate` — apply pending migrations
- `npm run db:push` — push schema directly without a migration file (dev only)
- `npm run db:seed` — seed the default route table
- `npm run db:studio` — open Drizzle Studio to browse tables

Schema lives in `backend/src/db/schema.ts`; generated migrations land in `backend/drizzle/`.

## Backend Environment Variables (`backend/.env`)

| Variable | Default | Description |
|----------|---------|-------------|
| `DATABASE_URL` | `postgresql://sbc:sbc@localhost:5432/sbc_control_plane` | Postgres connection string |
| `PORT` | `3001` | API server port |
| `NODE_ENV` | `development` | Node environment |
| `FRONTEND_URL` | `http://localhost:5173` | Allowed CORS origin |

## Frontend Notes

- Path alias `@` -> `frontend/src`
- UI: Tailwind + Radix/shadcn components in `src/components/ui`
- State: Redux Toolkit; forms: react-hook-form + zod; API: axios; toasts: sonner

## Engine connectivity indicator

Optional `engine_status.metrics` contains `calls_active`, `calls_peak`, `calls_total`,
and `registered_users`. Omission means unavailable; zero is valid. When present, all four
fields are required nonnegative integers, and `calls_peak >= calls_active`.
The backend validates this strict nested object and rejects null, incomplete objects,
invalid numbers, and unknown fields. Backend stored and returned status values own copies
of metrics. The engine supplies all four metrics, including zeros. Missing metrics remain supported.
ACK handling and Prometheus export remain unchanged.

The application shell polls `GET /api/engine/status` every 5 seconds, independently of Prometheus.
The response is `{ success: true, data: { engines: [...] } }`. Each record contains
`status`, `last_seen_at`, and its owned `engine_status` payload. An empty collection means
no engines have reported since backend startup; the page displays “No engines have reported yet.”
Offline engines remain in the collection until backend restart.

**Engine Details** in the sidebar opens `/engine-details`. The page renders one section per
engine, ordered by ascending engine ID (JavaScript string ordering), with engine ID, connectivity,
uptime, version, applied route version, active/peak/total calls, and registered users.
Use `engine_id` as the React key; never array index or `boot_id`. A process restart changes
`boot_id` while retaining deployment identity and the section's React identity.
Zero displays as `0`; missing metrics and route versions display `Unavailable`.
A funnel button beside the heading toggles the engine ID search box and focuses it on open.
Filtering is case-insensitive; closing the box preserves the query and highlights the funnel.
Escape closes the box and returns focus to the button; Clear filter restores all engines.

Each engine's connectivity and stale values are independent. Offline sections retain their own
last reported values, label them “Stale — last reported values”, and freeze reported uptime.
A backend request failure means “Status unavailable”, never proof of an engine outage.
During backend request failures and pending retries after a failure, show only the standard
backend error panel below the page heading; hide all engine sections and stale values. A successful poll replaces all values, including lower counts after restart
or newly omitted metrics. A successful empty collection clears prior sections.

Online uptime (starting or ready) advances every second using monotonic elapsed time and displays
all four units (`0d 0h 20m 34s`). Each engine keeps its own baseline keyed by `engine_id`,
with `boot_id` identifying the process and `last_seen_at` identifying the heartbeat.
Repeated heartbeats preserve elapsed time. Fresh heartbeats synchronize the baseline without
moving online uptime backward within the same boot. A changed `boot_id` resets to reported uptime.
Other engines' updates and restarts leave that engine's timer unchanged.
Offline engines show “Last uptime” from that engine's payload. Unmount clears timers.
Last-seen time stays internal. The header links to Engine Details and shows online/offline counts for known engines
(e.g. “1 engine online · 0 engines offline”), and never shows uptime.
An empty collection shows “No engines reported” with a gray dot and neutral text. All online uses green text and dot.
Mixed connectivity uses green online text, red offline text, and an amber dot.
All offline uses red text and dot. Loading/error states show “Status unavailable” with a gray dot.
An engine outage requires a successful backend response reporting offline engines. Backend failure
means connectivity is unavailable; pending retries retain that state until a successful response,
without briefly presenting cached engines as healthy.
The header and page share the RTK Query collection cache and five-second polling.

From `control-plane/frontend`, run `npm install`, then `npm test` for mocked API/component tests,
`npm run test:watch` for watch mode, and `npm run build` / `npm run lint` for production checks.
Mocked API/component tests cover values, zeros, missing metrics, stale data, restart, and recovery.
No new SIPp scenarios; the route simulator remains unchanged.

Optional shadow-rule diagnostics fail silently on the Routes page so simulator downtime does not
interrupt route management. Successful diagnostics still show shadowed-rule badges. Errors from
**Test a number** identify the route simulator separately from the control-plane backend.
