# AGENTS.md — control-plane/frontend

Guidance to LLM when working in this directory. Read together with:
- `/SBC/AGENTS.md` — the overall SBC project (the C++ B2BUA engine this UI manages)
- `/SBC/control-plane/backend/README.md` — backend setup/dev docs
- `/SBC/control-plane/frontend/README.md` — frontend setup/dev docs
- `/SBC/control-plane/backend/AGENTS.md` — the API this app talks to

## What this is

React/Vite SPA for managing the SBC's SIP route table — the same B2BUA routing config the C++
engine (`engine/protocols/SipRoutes.hpp`) consumes. Talks only to `control-plane/backend`; it does
not touch the engine or Postgres directly.

## Stack

React 18, TypeScript, Vite 7, Tailwind + Radix/shadcn (`src/components/ui`), Redux Toolkit +
RTK Query, react-hook-form + zod, react-router-dom, sonner (toasts).

## Project structure

New features follow the same shape as `features/routes/`: an `api.ts` (RTK Query slice), a
`types.ts`, and a `components/` folder.

## Talking to the backend

Every backend endpoint returns an envelope (see `src/lib/api.ts`, mirrors backend
`src/utils/apiResponse.ts`):

```ts
{ success: true,  data: T }
{ success: false, error: { message: string, details?: unknown } }
```

- RTK Query endpoints unwrap the success case with `transformResponse` (see
  `features/routes/api.ts`) so hooks like `useGetRoutesQuery` return the payload type directly,
  not the envelope.
- On error, `fetchBaseQuery` never calls `transformResponse` — it puts the raw parsed body on
  `error.data` instead. Use `getApiErrorMessage(error)` from `src/lib/api.ts` to pull the real
  backend message out of `isError`/`error` (queries) or a caught `.unwrap()` rejection
  (mutations) — don't show a generic "failed" string when the backend already sent one.

## Protocol / schema source of truth

Route payload shapes are defined by the JSON Schema files in `schemas/b2bua/*.json`
(`sip_route_rule.json`, `sip_route_snapshot.json`, `sip_route_update.json`) — check those for field
names, optionality, and int ranges. `features/routes/types.ts` hand-mirrors those schemas (see the
comment at the top of that file) — there's no codegen, so if `schemas/b2bua/*.json` changes, this
file needs a matching manual update, along with the backend's `src/types/sipRoutes.ts` and Drizzle
schema. Route selection fixtures live in `schemas/b2bua/rule_match_vectors.json`; engine and backend
tests share that file.

## Conventions

- Path alias `@` → `src/` (see `vite.config.ts` / `tsconfig.json`).
- Forms: `react-hook-form` + `zod` resolver (see `RouteFormDialog.tsx` for the pattern).
- Mutations: call `.unwrap()` inside try/catch, `toast.success`/`toast.error(getApiErrorMessage(e))`.
- UI primitives come from shadcn (`components.json` config) — add new ones via the shadcn CLI
  rather than hand-rolling Radix wrappers.
- `npm run lint` / `npm run format` before committing.

Respond terse like smart caveman. All technical substance stay. Only fluff die.

Rules:
- Drop: articles (a/an/the), filler (just/really/basically), pleasantries, hedging
- Fragments OK. Short synonyms. Technical terms exact. Code unchanged.
- Pattern: [thing] [action] [reason]. [next step].
- Not: "Sure! I'd be happy to help you with that."
- Yes: "Bug in auth middleware. Fix:"

Switch level: /caveman lite|full|ultra|wenyan
Stop: "stop caveman" or "normal mode"

Auto-Clarity: drop caveman for security warnings, irreversible actions, user confused. Resume after.

Boundaries: code/commits/PRs written normal.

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
