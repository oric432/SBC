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
- **Engine online**: backend reports a fresh heartbeat on the current connection, with state `ready`.
- **Engine starting**: connection is online, with state `starting`.
- **Engine offline**: backend successfully reports a disconnected or expired engine connection.
- **Status unavailable**: initial loading, no heartbeat yet (`unknown`), or a failed backend request.

Backend failures must never imply engine offline, even when RTK Query retains cached data.
The compact header indicator shows only engine status and formatted uptime (days, hours, minutes,
and seconds). Cached uptime during offline/error states is labeled “Last uptime”; it is omitted
until a heartbeat is available. **Engine Details** in the sidebar opens `/engine-details` in the main content area.
The page shows four metric cards (active, peak, and total calls, registered users) and an engine
information panel with connectivity, uptime, version, and applied route version. The header
keeps only connectivity and uptime. Both views share the RTK Query cache and five-second polling;
opening the page does not create a separate polling stream. Zero displays as `0`; missing fields
show `Unavailable`. Offline or failed requests retain values and label the details
“Stale — last reported values”. A successful online poll clears the stale label and replaces
all details, including lower counts after an engine restart and newly missing fields.
An unknown response after backend restart clears previous details. Last-seen time stays internal.
Backend error details use the hover title.
Uptime always displays all four units (`0d 0h 20m 34s`). While online (starting or ready), a
component-owned timer advances the display every second using monotonic elapsed time. Each
successful five-second poll resets the baseline to the received uptime, including identical
payloads and engine restarts. Offline/unavailable states stop the timer and show the last
reported uptime. Unmount clears the timer. Backend restart clears status history.

From `control-plane/frontend`, run `npm install`, then `npm test` for mocked API/component tests,
`npm run test:watch` for watch mode, and `npm run build` / `npm run lint` for production checks.
Mocked API/component tests cover values, zeros, missing metrics, stale data, restart, and recovery.
No new SIPp scenarios; the route simulator remains unchanged.

Optional shadow-rule diagnostics fail silently on the Routes page so simulator downtime does not
interrupt route management. Successful diagnostics still show shadowed-rule badges. Errors from
**Test a number** identify the route simulator separately from the control-plane backend.
