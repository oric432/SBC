# AGENTS.md

Guidance for coding agents (any LLM tool) working in this repo.

## What this is

SBC (Session Border Controller) project: a SIP B2BUA plus a web control plane for managing its
routing table. Three components:

| Component | Path | What it does |
| --- | --- | --- |
| Engine | `engine/` | C++26 B2BUA core (PJSIP + Boost.SML). Owns both SIP legs of every call, rewrites SDP, anchors RTP, and acts as a SIP registrar (RFC 3261) for phones on domains the control plane provisions. See `engine/README.md` and `engine/AGENTS.md`. |
| Control-plane backend | `control-plane/backend/` | Express/TypeScript API, owns the SIP route table, SIP user credentials and the registrations mirror in Postgres. Pushes all three to the engine over a websocket channel (`ws/engineChannel.ts`); the engine pushes registration and call-lifecycle events back the other way. See its own `AGENTS.md`. |
| Control-plane frontend | `control-plane/frontend/` | React/Vite SPA for managing routes, SIP users and viewing live registrations through the backend. See its own `AGENTS.md`. |

## Known Limitations

SIP features not currently supported by the engine: SIP forking, ICE, SRTP, WebRTC.

Partially supported -- know these before touching the area:
- **PRACK (100rel)**: PJSIP's 100rel module handles reliable provisionals independently on each
  leg (reliable 183 with early media is covered by the SIPp suite). The engine does not relay
  PRACK end to end.
- **REFER (RFC 3515)**: relayed, not terminated. An in-dialog REFER is accepted on the leg it
  arrives on, and a new REFER goes out on the opposite leg with `Replaces` translated to that
  leg's dialog identity and `Referred-By` kept; the transferee's `message/sipfrag` NOTIFYs are
  relayed back. The transferee's new INVITE is an independent call with its own `CallSession`.
  An INVITE that *carries* `Replaces` is not honored: it is accepted as a fresh call and the named
  dialog is left alone (#292).
- **Hold/resume**: handled as re-INVITE/UPDATE direction changes (`sendonly`/`recvonly`/
  `inactive`/`0.0.0.0`), which gate the relay per leg and pause RTP-inactivity detection while the
  call is held. A held call is ended after [sip] max_hold_duration_s consecutive seconds on hold (off by default); RTP-inactivity detection stays paused while held (#285).

REGISTER (#104) has its own caveats, since it's the first thing in this project that authenticates
anything:
- INVITE is still unauthenticated -- anything that can reach port 5060 gets routed. Admission
  control (trust = live bindings + the static route table's own destinations) is a deliberate
  follow-up, not bundled with REGISTER since it can change what inbound trunk calls are accepted.
- The control-plane websocket channel itself has no auth, yet carries HA1 hashes (password-
  equivalent material) and registration events. The control plane must not be reachable from an
  untrusted network.
- Digest only, no qop, and UDP only -- matches every target client today (Cisco desk phones, SIPp)
  but is worth revisiting before assuming any client works.
- Bindings live only in the engine's memory, not persisted: an engine restart means inbound calls
  to phones fail until each one's next REGISTER refresh (bounded by `[registrar] max_expires_s`).

Call history (#230): the engine reports `call_started`/`call_updated`/`call_terminated` over the same
channel and the backend's `calls` table is written only from them (`ended_at IS NULL` = active).
Unlike registration mirrors these are buffered across a disconnect and replayed on reconnect, so
every backend handler must stay idempotent. A clean engine shutdown flushes its final events, but a
crash can strand a row as active; the API flags any older than 6h as `stale` instead of deleting it.

## Commit conventions

Commit subject lines follow [Conventional Commits](https://www.conventionalcommits.org/):
`<type>[(scope)]: <subject>`, where `<type>` is one of `feat fix chore docs style refactor test
build ci perf`. Scope is freeform and optional (e.g. `feat(engine): ...`) — this is a monorepo
where a single PR can span components, so scope isn't validated against a fixed enum.

`just setup-all` configures `core.hooksPath` to `.githooks`, which blocks non-conforming commits
locally via `.githooks/commit-msg`. CI also checks every commit in a PR
(`scripts/check-commit-message.sh`) but only warns (a `::warning::` annotation) — the convention is
new, so it never blocks a PR, and pre-existing history isn't and won't be rewritten to conform.

## Engine architecture

This section covers the parts of the engine's design that aren't obvious from file names alone —
read it before touching `src/sip/` or `src/net/rtp/`. Build/style conventions live in
`engine/AGENTS.md`; this is architecture and invariants only.

### Layout (`engine/src/sip/`)

- `stack/` — PJSIP bring-up (`PjsipStack`) and stateless helpers over the C API: `Sdp` (parse,
  extract, rewrite) and `Inv` (the invite-session send/answer/end wrappers every adapter uses).
- `router/` — `MessageRouter`, the single entry point for PJSIP callbacks: dispatches
  out-of-dialog requests by method, and routes invite-session callbacks to the owning
  `CallSession`'s setup or dialog adapter depending on the setup machine's state.
- `sm/` — the Boost.SML machines (`setup_sm.hpp`, `dialog_sm.hpp`, `offer_answer_sm.hpp`,
  `options_sm.hpp`), their events, the `I*Actions` interface each machine drives, and `SmRunner`,
  the one pimpl owning a machine plus its logger (`*_sm_runner.hpp` are thin subclasses adding
  named state queries). Nothing in `sm/` touches PJSIP.
- `call/` — one call's state and its PJSIP adapters: `CallSession` (both legs, the `MediaBridge`,
  the two machines and their adapters), `SetupActions`, `OfferAnswerExchange` + `OfferAnswerActions`
  (the initial INVITE's offer/answer relay), and `DialogActions`, a facade over one handler per
  in-dialog method in `call/handlers/` (`ByeHandler`, `ReinviteHandler`, `UpdateHandler`,
  `ReferHandler`). `mid_dialog_offer` there holds the negotiation re-INVITE and UPDATE share. A new
  in-dialog method is a new handler plus a line in the facade.
- `route_table/` — the route snapshot fetched from the control plane.

### Routing policy

`RoutesStore` ranks matching rules by destination specificity, source specificity, lower
numeric priority, reject before route, and finally ascending lexical rule ID. All configured
source filters must match. An explicit reject or no match produces SIP 403. Setup captures the
winning route once and tries only that rule's ordered targets, so a snapshot update or an exhausted
target list cannot switch the call to a lower-ranked rule. See [Routing and setup failover](engine/README.md#routing-and-setup-failover)
for the full ordering and retry policy.

### Route schema and vector sync

- For route payload changes, regenerate the [route schemas](schemas/b2bua/) from the C++ protocol
  definitions. Update the hand-maintained backend `control-plane/backend/src/types/sipRoutes.ts`,
  route validation and Drizzle persistence, and frontend
  `control-plane/frontend/src/features/routes/types.ts` as applicable.
  See [Route schema generation](engine/AGENTS.md#route-schema-generation).
- For changes to matching or ranking, update the hand-maintained
  [shared vectors](schemas/b2bua/rule_match_vectors.json) and keep `RoutesStore` and the backend
  simulator aligned. Verify with the engine `sip_tests` CTest target and run
  `npm run simulator:test` from `control-plane/backend` to exercise the simulator directly and over HTTP.

### Threading model

- One thread runs the PJSIP poll loop (`PjsipStack::run()` calling `pjsip_endpt_handle_events()`
  in a loop). Every SM transition and `CallManager` mutation happens serialized on this thread.
  There are no PJSIP worker threads.
- A second thread runs a Boost.Asio `io_context`, used **only** for the RTP relay
  (`MediaBridge`).
- Cross-thread shared state is narrow and already protected — don't assume the rest of the
  codebase needs locking, and don't add new cross-thread shared mutable state without equivalent
  protection:
  - `MediaBridge::last_packet_time()` — written by the RTP thread, safely read by the SIP thread
    (see the comment in `media_bridge.hpp`).
  - `MediaBridge::set_error_handler()` is explicitly **not** thread-safe against a running relay
    loop — it must be called before `start_bridge_loop()`, never after.
  - `MediaBridge::configure_legs()` opens the codec session synchronously on the SIP thread and
    posts the swap to the RTP thread, so it is safe to call on a running relay loop.
  - `RoutesStore`'s route-snapshot swap is mutex-guarded.
  - `RtpInactivityTimer`'s scan-pending flag is atomic.

### State machines (`src/sip/sm/`)

Four Boost.SML machines, each templated on the `I*Actions` interface it drives:

- **`SetupSm`** — call setup: `Idle → Routing → Negotiating → Ringing → Established`, with
  `Cancelling` and `Failed → Done` off-ramps. Routing resolution and the exchange outcome arrive
  as events. An eligible failure in `Negotiating` queues `RetryRoute` to advance the target index
  through `Routing` and start a fresh `OfferAnswerSm` exchange. Successful progress relay queues
  `ProgressRelayed` and enters `Ringing`, where failure or timeout ends setup. Attempt timer
  events are generation-checked so a stale event cannot abort a replacement attempt.
- **`OfferAnswerSm`** — one initial-INVITE offer/answer relay, owned by `OfferAnswerExchange` for
  the duration of setup only: `Idle → AwaitingAnswer → RelayingAnswer → AwaitingAck → Committed`,
  or `RolledBack` / `Failed`, then `Done`. It publishes exactly one `ExchangeOutcome` to setup.
- **`DialogSm`** — the confirmed-dialog phase: `Active → Reinviting → Active` for re-INVITEs and
  UPDATEs (answered locally on the offering leg, never forwarded to the other leg; they share one
  call-wide lock, so a colliding re-INVITE gets 491 and a colliding UPDATE gets PJSIP's automatic
  488), `Active → Referring → Active` for REFER (a REFER while `Reinviting`/`Referring` gets 491;
  a BYE mid-REFER goes through `ReferringWhileTerminating`), and
  `Active → Terminating → Terminated → DialogDone` for BYE and errors. There is no offer/answer
  exchange in this phase. An UPDATE can also arrive before setup finishes, once the early answer is
  out (#211); `MessageRouter::on_rx_offer` then drives this machine ahead of `Established`.
- **`OptionsSm`** — stateless OPTIONS responder; `MessageRouter` keeps one runner and resets it per
  request.

**Self-fire pattern (all machines)**: when an action can deterministically know the next event
before external code does (e.g. a routing lookup's outcome), it does **not** re-entrantly call
`process_event()`. Instead it takes a `Sml::back::process<...>` queue parameter by value and calls
that; boost::sml drains this queue itself once the current `process_event()` returns
(`Sml::process_queue<std::queue>` on every machine). **Never call `process_event()` from inside an
action.**

### Ownership & lifetime

- `CallManager` owns every `CallSession` via `unordered_map<string, unique_ptr<CallSession>>`. A
  session **cannot delete itself from inside its own SM action** (the SM is still executing on the
  stack) — `CallManager::schedule_remove()` removes it from every lookup path immediately, and
  `purge_scheduled()` actually destroys it once PJSIP dispatch has returned. Don't replace this
  with an immediate `erase()`/`reset()` from inside a session's own action.
- In `CallSession`, `setup_actions_`/`dialog_actions_` are declared **before**
  `setup_sm_`/`dialog_sm_` — the runners hold references into the actions objects, so actions must
  outlive (and therefore precede) the runners. Don't reorder these members. The same
  outlive/precede pattern applies to `SmRunner`'s internal `SmLogger`.
- `MediaBridge` is `enable_shared_from_this` and held via `shared_ptr` because it does async
  self-referencing work on the RTP thread — don't casually change this to `unique_ptr` or a raw
  pointer.
- PJSIP-owned objects (`pjsip_inv_session*` on `CallSession`) are non-owning raw pointers — PJSIP,
  not `CallSession`, owns their lifetime.
- pjsip clears `inv->last_answer` once the initial INVITE transaction confirms, so any later
  response (every re-INVITE response) must be built from the request's own `rdata` via
  `Inv::answer_request()`; `pjsip_inv_answer()` asserts. `ReinviteHandler` holds that `rdata` only
  for the duration of the SM dispatch.

### RTP

`OfferAnswerActions` binds each leg's socket (`MediaBridge::bind_leg_a()`/`bind_leg_b()`), sets
each remote endpoint as that leg's SDP answer arrives, configures both legs' codecs
(`configure_legs()`, which is what transcodes when the two legs differ) and starts relaying
(`start_bridge_loop()`). Mid-dialog offers (re-INVITE and UPDATE) go through
`negotiate_mid_dialog_offer()`, which retargets a leg and reconfigures codecs live. An offerless
re-INVITE's answer arrives in the ACK and `ReinviteHandler::on_media_update` applies its endpoint,
codec/DTMF and direction the same way. `CallSession::apply_media_direction()` hands each leg's SDP
direction to `MediaBridge::set_leg_media_flow()`, which gates relay per direction (hold). From
`start_bridge_loop()` on, the relay runs on the `io_context` thread.

### Transfers

Two different things reach the engine as "a transfer":
- **A real REFER** (RFC 3515/5589), e.g. from SIP phones registered to the engine: `ReferHandler`
  relays it (see Known Limitations). A successful REFER does not itself end the transferor's call
  -- per RFC 5589 the parties end it with a BYE, so the original `CallSession` lives until that BYE.
  The transferred call is a separate session with its own `MediaBridge`.
- **CUCM never sends REFER on a trunk.** It joins two trunk calls with offerless re-INVITEs or
  UPDATEs that name the other party's media. The engine anchors media, so that address is its own
  relay port of the other call, and the two sessions end up chained (each caller leg relays into
  the other). Both stay alive, correctly, until the transferred call ends -- they are carrying it,
  so don't free them early. The engine logs `transfer: ... relayed through call [...]` when it sees
  this. Removing the double relay hop would need a media shortcut between the two sessions; it
  doesn't exist yet.

### Test coverage

Unit tests (`ctest`) cover the four machines with mocked actions (`src/sip/sm/tests/`), `Sdp`,
`extract_utils`, `RoutesManager`, the pure helpers in `mid_dialog_offer` (`media_changed`,
`caller_codec_changed`), and the RTP/transcoding classes (`src/net/rtp/tests/`). `PjsipStack`,
`MessageRouter`, and the per-call adapters and handlers have **no** unit coverage — verify changes
there with `just test-b2bua` (live SIPp calls, see `engine/tests/integration/b2bua/README.md`) or
add tests. Flows SIPp can't script, such as two concurrent calls or a callee that rejects, use the
hand-built UDP callers (`_RawCaller`/`_RawUas`) in `test_b2bua.py`; they assert on the engine's own
log, so they skip under `--live-engine`.

## Control-plane

See `control-plane/backend/AGENTS.md` and `control-plane/frontend/AGENTS.md` for the Express API
and React SPA respectively — both already document their response-envelope convention and
project structure in detail; not duplicated here.
