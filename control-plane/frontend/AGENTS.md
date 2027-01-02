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
