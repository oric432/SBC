# B2BUA integration tests

pytest + SIPp integration tests for the SBC's B2BUA call handling. See
`../README.md` for the shared engine-lifecycle fixtures this suite builds on.

## Running

```bash
just test-b2bua          # from engine/
just test-b2bua --show-engine-logs  # also stream the spawned engine's logs
just test-b2bua --demo  # run against local PostgreSQL + control plane
just test-b2bua --demo --interactive  # run the suite, then inspect its results in the UI
```

Install SIPp and build the engine with `just build-dev` before the first run.
`just test-b2bua` installs the Python dependencies from
`../../pyproject.toml` using the host network. For an unprivileged local run,
it then uses Linux user and network namespaces (`unshare` and `ip`) to run
the integration suite on an isolated loopback interface. The namespace
provides `CAP_NET_RAW` for SIPp playback.

The default run, including PR CI, covers REGISTER responses and lockout isolation.
It also loads a custom IP-wide lockout threshold from TOML and verifies that
REGISTER requests receive no response after lockout.
Run the longer-running silence, rolling-window, and lockout expiry scenarios with
`just test-b2bua -k register -m slow`. The production timers alone take about 16 minutes.

The suite automatically runs the four `rtp_source_latching` cases. They
cover source IP and port rejection, re-latching after inactive hold, and
SDP media IP changes through re-INVITE and UPDATE. The tests send probes
over UDP, check that accepted packets arrive from the expected relay socket,
and watch all probe sockets for unexpected packets.
To run just these cases, use `just test-b2bua -k rtp_source_latching -rs`.

If the host blocks unprivileged namespaces, the recipe falls back to the
host network. SIPp playback then requires `CAP_NET_RAW` on the SIPp
executable.

```bash
sudo setcap cap_net_raw+ep "$(readlink -f "$(command -v sipp)")"
```

RTP is streamed at realistic packet pacing (~30ms per packet) by both legs,
using `g711a.pcap` (G.711) unless a scenario's callee overrides it (see
`transcode_mismatched_codecs` below).

`--demo` starts PostgreSQL and Backend, then pytest provisions
the routes and SIP users and owns the SbcEngine process exactly as in the
default mode. It exits with pytest's status and cleans up its supporting
services. `--interactive` additionally starts the frontend and leaves all
demo services running after the suite, so you can inspect call history in the
printed UI; press Ctrl-C to stop them. Its cleanup runs `docker compose down
--volumes --remove-orphans`, which removes the demo database volume as well as
the containers and orphaned services. `--interactive` requires `--demo`.

The demo uses ports `5432` (PostgreSQL), `3001` (Backend), and `5173` (UI) by
default. Override any of them without changing local configuration, for
example:

```bash
SBC_DEMO_POSTGRES_PORT=15432 SBC_DEMO_BACKEND_PORT=13001 SBC_DEMO_FRONTEND_PORT=15173 \
  just test-b2bua --demo --interactive
```

To instead run against an `SbcEngine` + Backend you've already started
yourself in their own terminals (so you get their live logs and can attach a
debugger, rather than this suite's captured-and-only-shown-on-failure
output), add `--live-engine`. This uses the host network to reach both processes.

```bash
just test-b2bua --live-engine -k <name>
```

See `../README.md`'s `--live-engine` section for what this changes overall —
notably, that engine's routes must already match what a call scenario
expects, since nothing here seeds them in this mode.

The register scenarios are the exception: rather than requiring
`registered_user`/`other_registered_user` (`alice`/`bob`@`sbc-test.local`,
see `conftest.py`) to already exist on whatever real Backend the live engine
is connected to, `run_sipp_register` provisions them for real over that
Backend's REST API (`POST /api/sip-users`) at the start of the session and
deletes them again at the end (`_live_registered_users` in `conftest.py`).
`broadcastSnapshot()` (`control-plane/backend/src/ws/engineChannel.ts`) pushes
each create/delete to the already-connected engine live, so no restart is
needed. This only runs under `--live-engine`; point it at a non-default
Backend with `--live-backend-url` (default `http://127.0.0.1:3001`, matching
`settings-example.toml`'s `[control_plane].ws_url` port). If a prior
`--live-engine` run was interrupted before cleanup ran, the next run deletes
and recreates the leftover row rather than failing on the conflict.

The owned-engine fixture's control-plane stub sends a schema-v2 snapshot.
Its policy cases cover allowed, source-CIDR-rejected (`403`), dial-pattern,
and registered-user routes; they share the same engine fixture and use
separate dialed destinations so their state stays isolated.

## Scoped call caps

Run the call-cap scenarios from `engine/` with the default control-plane stub.

```bash
just test-b2bua -k call_cap
```

Both scoped tests require the `routes_stub_server` WebSocket fixture (`requires_stub`).
It supplies the route and user snapshots and captures call history so the tests can
check that each SIPp `503` rejection records `call-cap-exceeded`.

- `test_b2bua_rule_call_cap` holds a call pending on the first target. A second
  INVITE reaches neither target, another rule still works, and teardown frees the slot.
- `test_b2bua_user_call_cap` keeps Alice on a call and checks that her cap follows
  her across rules while Bob can still call. Alice and Bob register and send INVITEs
  from distinct loopback IPs because the engine selects one live registration per
  source IP. Different ports on a shared IP would map both callers to the same account.

## Setup failover policy and invariants

Route targets are tried in their configured order. Each target has an
independent deadline for setup progress. `timeout_ms` is expressed in milliseconds, and an
omitted or zero value uses the default of **4,000 ms**. A deadline that expires
before progress is relayed ends that B-leg with `408` and proceeds to the next
target, when one is available.

While setup is in `Negotiating`, a SIP target can fail over after a timeout,
transport failure, or a final `408`, `500`, `502`, `503`, or `504`. Other
final error responses end setup. Successful relay of provisional progress
to the caller, typically `180` or `183`, moves setup to `Ringing`, cancels
the route target deadline, and commits setup to the current target. That
target can keep ringing beyond `timeout_ms` and still provide the final
response. Registered targets are also non-failoverable. See
[Routing and setup failover](../../../README.md#routing-and-setup-failover)
for the state transitions and rule ranking.

Every retry is a fresh outbound attempt. The failed B-leg is detached and its
invite-session and dialog `mod_data` slots are cleared before a replacement
B-leg claims its own slots. The associated media bridge is closed and recreated
as well, so no RTP sockets, negotiated media state, or callbacks from the
failed leg can bleed into the next target. On final call teardown, both legs'
invite-session and dialog slots are cleared before the `CallSession` is
destroyed. These ownership rules keep PJSIP callbacks from recovering a
freed session through stale `mod_data` pointers.

## Health-aware routing

Setup captures the route and checks current health before each attempt. Down SIP targets
are skipped when another unattempted target is eligible; unknown or missing health and
registered targets remain eligible. If every remaining target is down, setup fails open
in configured order. Attempted targets are never retried. Normal failover restrictions still apply.

`test_b2bua_health_all_down_fail_open` covers:

- A, B, and C down: A returns `503`, B returns `502`, and C answers `200`;
  the INVITE attempts must occur in order A → B → C.
- One down target: it still receives the INVITE and establishes the call.
- A, B, and C down: `503`, `502`, then `504`; the caller receives `504`
  and the control-plane termination history records that final rejection.
- All down, A sends `180` then `503`: the caller receives both responses
  and neither B nor C receives an INVITE.

These cases use the existing raw UDP SIP peers to control OPTIONS and INVITE
independently. Every target stays bound and leaves OPTIONS unanswered,
including retransmissions. Before dialing, each case observes an OPTIONS
request and the engine's `unknown -> down` transition for every endpoint.
This synchronizes with actual health state rather than a fixed startup sleep.
The tests check other target sockets before releasing each attempt, compare
the received Request-URIs in order, and check every socket for extra INVITEs
after teardown. Successful calls complete ACK and BYE; failed calls check the
caller status and the control-plane stub's termination reason.

`test_b2bua_health_rechecked_on_captured_route` also covers skipping down targets,
registered targets, and recovery during an active call and fail-open to the remaining
target. These tests require the suite-owned engine and websocket
stub, so they are excluded from `--demo` and `--live-engine` runs.

The health-aware matrix also includes:

| Scenario | Expected behavior |
| --- | --- |
| Recovery (`health_recovery`) | A down/B up selects B; two successful probes recover A; the next call selects A. |
| False-negative probes (`health_false_negative_sipp`) | SIPp ignores OPTIONS but accepts INVITE; the all-down route establishes through fail-open. |
| Mixed health (`health_all_down_fail_open`, `mixed-*`) | Skip down A; B answers, sends 180 then 503, returns 486, or fails with 503 followed by C's 504 and fail-open to A. |
| Final failure | Caller receives 504 and termination history records C's rejection. |
| Registered target (`health_rechecked_on_captured_route`) | Selected registered target fails with 503; no successor is attempted. |
| Snapshot replacement (`health_rechecked_on_captured_route`) | Active setup retains its selected route; the next call uses the replacement route. |

The mixed-health and recovery helper services every target's probe socket
while waiting for actual transition logs. This matters because probes are
staggered: waiting on one socket first can let another endpoint's probe expire.
Recovery uses a success threshold of two; unit tests also verify that the first
success leaves a down endpoint excluded. Distinct probe transactions drive the
thresholds; retransmissions cannot count as additional successes.

Skipped targets remain bound throughout the call. The tests check their pending
messages and sockets for INVITEs before releasing each attempt and after teardown.
The SIPp false-negative case disables automatic OPTIONS replies and uses the
optional ignore branch in `callee.xml.j2`. Ignored probes end without a response;
the callee stays available for INVITEs without a scenario-count limit. The test
waits for the down transition before starting `caller.xml.j2`.
No additional SIPp templates are needed.

From `engine/`:

```bash
just build-dev
just test-b2bua -k health_all_down_fail_open -rs
just test-b2bua -k 'health_all_down_fail_open or health_rechecked_on_captured_route or health_recovery or health_false_negative_sipp' -rs
ctest --preset test-debug -R '^sip_tests$' --output-on-failure
```

## Adding a new scenario

Scenario XML lives in `templates/*.xml.j2` (Jinja2), rendered per test case by
the `render_scenario` fixture, and case data lives in `scenarios.py`. The
current cases (`bye_after_hold`, `sustained_rtp_relay`) are both expressed as
a single `holds_ms` list on the caller template — a new case that only needs
different timing doesn't need a new template, just a new `B2buaScenario`
entry.

A case that needs genuinely different SIP behavior (registration, a media
failure injected mid-call, etc.) should add a new template rather than
overloading the existing one, and should assert on engine-side behavior via
`sbc_engine.has_error_logs()` / `.log_lines` (see `../conftest.py`) rather
than relying solely on SIPp's own exit code, which only proves the scripted
message exchange completed — not that the engine actually behaved correctly
(e.g. tore down the `CallSession`).

`transcode_mismatched_codecs` is an example of this: `callee_transcode.xml.j2`
statically answers G722 even though the caller only ever offers PCMU (valid —
the SBC's callee-facing offer always includes G722 too, see
`Sdp::restrict_audio_codecs()`), forcing the two legs onto different codecs
and exercising `MediaBridge`'s transcode path (issue #177) instead of pure
passthrough. There's no dedicated success log line for this path — a clean
call (no crash, no media-relay error in the engine's own logs) is what
`has_error_logs()` is actually confirming here.

That scenario plays `g722.pcap` rather than `g711a.pcap` — it's genuinely
G.722-encoded, not just relabeled, so a manual listen (e.g. Wireshark's RTP
Player on a capture of the call) on the transcoded output actually verifies
audio correctness rather than only "did the decode/resample/encode path run
without crashing." `g722.pcap` is `g711a.pcap`'s *exact* audio content (same
SSRC, sequence numbers, RTP timestamps, and packet sizes — regenerated from
it, not an independent recording), so the two are directly comparable
sample-for-sample; only the RTP payload type byte and the encoded payload
bytes differ. Regenerated with:

```bash
ffmpeg -f alaw -ar 8000 -ac 1 -i g711a_rtp_payload.alaw -ar 16000 -c:a g722 -f g722 g711a.g722
```

(`g711a_rtp_payload.alaw` is `g711a.pcap`'s 236 RTP payloads concatenated in
sequence order; both G.711 and G.722 run at the same 64kbit/s wire rate, so
the encoded output re-slices back into the original 236 packets' 240-byte
payloads 1:1, with the RTP/UDP/IP headers otherwise untouched apart from the
payload type byte and a recomputed UDP checksum.)

`dtmf_pt_rewrite` exercises `MediaBridge`'s DTMF-PT-rewrite path (issue #177)
the same way: `caller_dtmf.xml.j2` offers `telephone-event` under PT 101,
`callee_dtmf.xml.j2` answers it under PT 100, and the caller plays
`dtmf.pcap` — PCMU audio with one RFC 4733 digit event under PT 101 — so a
correct engine must relay those event packets to the callee with the header
byte rewritten to 100 (payload and timestamp untouched). As with the
transcode scenario, `has_error_logs()` only confirms the call completed
cleanly; the actual rewrite is best confirmed by capturing the callee's
media port during a run (`tcpdump -i lo udp port 6006`) and checking the
relayed event packets carry PT 100, not 101.

`dtmf.pcap` is synthesized (not a real recording): PCMU silence, one RFC 4733
digit event under PT 101 (marker on the first packet, three duration-update
packets, three redundant end-marked packets at the final duration — all
sharing the event's start timestamp, per RFC 4733 §3.6 — then PCMU resumes),
built with `scapy` in a throwaway venv rather than a tool checked into the
suite's own dependencies (see `../../pyproject.toml`).

`early_media` (issue #214) exercises the SBC relaying the callee's early SDP
answer to the caller as a 183, with real RTP flowing before the 200 OK. As
with the transcode and DTMF scenarios, `has_error_logs()` only confirms the
protocol exchange completed cleanly, not that the relayed audio itself is
correct. After setting up the venv with `just test-b2bua`, run pytest directly
so the test and tcpdump share the host network.

```bash
sudo setcap cap_net_raw+ep "$(readlink -f "$(command -v tcpdump)")"  # once
tcpdump -i lo -n udp -w capture.pcap &
tests/.venv/bin/pytest tests/integration/b2bua -k test_b2bua_early_media
kill %1  # stop tcpdump once the run above finishes

# RTP relayed to the caller (port 6002), in sequence order:
tshark -r capture.pcap -d udp.port==6002,rtp -d udp.port==6006,rtp \
  -Y "rtp && udp.dstport==6002" -T fields -e rtp.seq -e rtp.payload \
  | sort -n | cut -f2 | tr -d '\n' | xxd -r -p > relayed.alaw
ffmpeg -f alaw -ar 8000 -ac 1 -i relayed.alaw relayed.wav
```

`relayed.wav` should be byte-identical, per packet, to `g711a.pcap`'s own
RTP payloads at the matching sequence numbers — this is a plain passthrough
(same codec on both legs, no transcode session), so nothing should differ.
`callee_early_media.xml.j2`'s pre-200-OK pause is only 500ms, which lands
entirely in `g711a.pcap`'s silent lead-in (`0xD5`, A-law's digital-silence
byte) — lengthen it locally (e.g. to 3000ms) to capture the fixture's
actual varying content instead.

`early_media_demo.wav` in this directory is exactly that: the pre-answer
segment relayed to the caller with the pause temporarily stretched to 3s,
confirmed byte-exact against `g711a.pcap` for all 168 packets relayed
during that run, including every packet sent before the 200 OK.

`update_early_media`, `update_early_media_prack` and `update_early_media_callee`
(issue #211) cover an offer-bearing UPDATE sent during early media, before the
call is Established -- on an unreliable caller leg, a reliable one, and on the
callee leg. Assertions are purely SDP-body `ereg`s (the new codec on the
UPDATE's own 200 OK, and either the INVITE's final 200 OK carrying that same
codec, or staying bodiless per RFC 3262 S5, depending on the leg); the
underlying transcode path is the same `MediaBridge::configure_legs()` already
covered above, so no separate audio capture is needed here.
