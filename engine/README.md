# engine

C++26 SBC.
High-level design and state-machine philosophy
are in the root [`AGENTS.md`](../AGENTS.md); this file covers the engine's own layout.

## SIP Replaces

`INVITE` with RFC 3891 `Replaces` is best-effort across the SBC's independent SIP legs, not an atomic call swap. The SBC translates the matched dialog identity to the destination leg and keeps the old `CallSession` until the replacement setup commits, so a destination rejection leaves the old call intact. Once the destination accepts, however, RFC 3891 permits it to end its own replaced dialog with BYE (or CANCEL for an eligible early dialog) before the caller-facing replacement leg confirms. If that latter leg fails or is never ACKed, the destination-side old dialog cannot be restored; this is normal SIP behavior rather than a rollback failure.

## Quick Start with Just

To see all available commands, simply run:
```bash
just
```
To quickly build and run in development mode:
```bash
just run-dev
```

## Configuration

Before running, copy `settings-example.toml` to `settings.toml` (repo root — the binary reads
`settings.toml` from its working directory) and fill in the placeholder `[IP_ADDRESS]` values.

| Section | Key | Default | Meaning |
| --- | --- | --- | --- |
| `[logging]` | `level` | `"info"` | App log verbosity (spdlog levels). |
| `[logging]` | `pjsip_level` | `"disabled"` | PJSIP's own log verbosity. `"disabled"` (or anything unrecognized) maps to `0`; otherwise it's parsed as a native PJSIP level `0`-`6` (see `pj_log_set_level`). |
| `[logging.categories]` | *(any of `app`/`sip`/`call`/`sm`/`rtp`/`pjsip`)* | *(inherits `level`)* | Per-category level override, e.g. `sip = "warn"` to quiet PJSIP-error noise while keeping `call` at `info`. Unknown category names or invalid levels are logged and ignored. |
| `[sip]` | `address` | `"127.0.0.1"` | IP the SIP transport binds to. Must be a real interface address, not `0.0.0.0`, if you want SDP-anchored RTP to reach this box from other hosts. |
| `[sip]` | `advertised_address` | `""` | Address advertised in rewritten SDP and Contact headers. Empty means "same as `address`"; set separately for NAT/reverse-proxy/multi-homed deployments. |
| `[sip]` | `port` | `5060` | Local SIP listening port. |
| `[sip]` | `identity_user` | `"sbc"` | User part of this SBC's own Contact/From URI. |
| `[sip]` | `invite_timeout_ms` | `32000` | How long to wait for a final response to an outbound INVITE before timing it out. |
| `[sip]` | `rtp_inactivity_timeout_s` | `60` | Ends an established call after this many seconds without RTP from either leg; paused while media is held. `0` disables the check. |
| `[sip]` | `max_hold_duration_s` | `0` | Ends an established call after this many consecutive seconds on hold, the hold timer is reset on hold / resume. `0` disables the limit. |
| `[control_plane]` | `ws_url` | `"ws://127.0.0.1:3001/ws/engine"` | Websocket URL the engine connects to for its route table and (once it lands) SIP user snapshots. Plaintext `ws://` only -- TLS is out of scope for the whole engine today. |
| `[control_plane]` | `connect_timeout_s` | `5` | Seconds to wait for each connect/handshake attempt before treating it as failed. |
| `[control_plane]` | `retry_interval_s` | `5` | Seconds to wait between reconnect attempts. |
| `[registrar]` | `min_expires_s` | `60` | Below this, a REGISTER is rejected with `423 Interval Too Brief` instead of granted a shorter expiry. |
| `[registrar]` | `max_expires_s` | `120` | Upper bound on a granted registration's expiry; also the default when a REGISTER specifies none. |
| `[registrar]` | `binding_sweep_interval_s` | `60` | How often to drop registrations that expired without an explicit de-register. `0` disables sweeping. |

## Route snapshot limits

Each snapshot can contain up to 512 rules. Each rule ID, dial pattern, optional source user,
and individual target address can be up to 256 bytes. A rule can include up to 16 source
IPv4 CIDRs with numeric prefixes from 0 to 32. A forwarding rule requires one to five
targets, and a reject rule requires zero targets. Pushed snapshots are subject to the 8 MiB
incoming WebSocket message limit. If a snapshot exceeds a limit, the engine keeps the last
accepted routing table.

## Build & test

From the repo root:

```bash
# Configure and build (debug preset automatically enables clang-tidy)
cd engine
cmake --preset debug
cmake --build --preset build-debug
cd ..

# Run unit tests
ctest --test-dir engine/build

# Run the SBC engine
./engine/build/SbcEngine
```

## Code Quality (Formatting & Linting)

This project strictly enforces code formatting and static analysis:

1. **Formatting**: Run the CMake `format` target to automatically format all source files using `clang-format`.
   ```bash
   cmake --build engine/build --target format
   ```
2. **Linting (`clang-tidy`)**: Static analysis is deeply integrated into the CMake build. It is automatically enabled when you configure using the `debug` or `relwithdebinfo` presets (which set `ENABLE_CLANG_TIDY=true`). Any clang-tidy warnings will appear as standard compiler warnings/errors during `cmake --build engine/build`.

Unit tests cover the state machines (mocked actions), `Sdp`, `extract_utils`, `RoutesManager`,
`ReinviteHandler::media_changed` and the RTP/transcoding classes under `src/net/rtp/`. `PjsipStack`,
`MessageRouter` and the per-call adapters/handlers have no unit coverage — verify changes there with
`just test-b2bua` (live SIPp calls, see `tests/integration/b2bua/README.md`).
