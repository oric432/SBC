# AGENTS.md

Guidance for coding agents (any LLM tool) working in the `engine` component of the SBC project.

## Paths
- All code for this component resides inside the `engine/` directory (relative to the workspace root). Treat this directory as the root for all engine-related changes.

## External Libraries and Build Directory (MANDATORY)

The `build/` directory is excluded by `.gitignore`. Local changes to dependency code inside it are therefore absent from commits and unavailable to other developers and CI. Fresh builds fetch clean dependencies, which can cause build failures, API/ABI mismatches, and inconsistent behavior between environments. All fixes must be reproducible from the tracked engine source and its declared dependencies.

- NEVER modify third-party library source code, headers, or other dependency files, including vendored, downloaded, installed, and CMake-fetched dependencies.
- NEVER manually create, modify, or patch code inside `build/` or any other build output directory. Standard build and configuration commands may generate and update build artifacts normally.
- NEVER inject C or C++ code into external libraries through `CMakeLists.txt`, other CMake scripts, or build hooks. This includes generating replacement source files, patching dependency files during configuration or compilation, and adding injected sources or forced-include headers to dependency targets.
- Apply fixes in engine-owned source code using the libraries' supported APIs and configuration options. If a fix requires changing a dependency itself, report the blocker to the user.
- These restrictions apply throughout implementation, compilation, testing, and error resolution, and take precedence over the standard edit/fix workflow.

## Workflow Tips

### General Workflow
- **Graphify for Architecture**: For architectural questions, cross-component changes, unfamiliar code paths, or complex feature implementations, start with Graphify — `graphify query "<question>"` or `graphify explain "<path>::<symbol>"` against the graph at `../graphify-out/graph.json` (one level above `engine/`, at the workspace root) — to locate symbol relationships and dependencies before searching manually. Graphify narrows down what to inspect; always verify its edges by reading the actual source files it names before acting on them.
- **User Guidance**: Proactively communicate your plan and the reason for each step.
- **File Creation Pre-check**: Before creating any new file, you MUST first perform a thorough search for existing files that can be modified or extended. This is especially critical for tests; never create a new test file if one already exists for the component in question. Always add new tests to the existing test file.
- **Read Before Write/Edit**: ALWAYS read the entire file content immediately before writing or editing.
- **File Deletion**: NEVER perform actions that might delete files (either directly via e.g., `rm` or indirectly via e.g., `git clean`) without first asking the user for permission.
- **Commit/PR Attribution**: Commit messages and PR descriptions carry no AI attribution — no `Co-Authored-By` trailer, no "Generated with Claude Code" (or similar) footer. Write them as if authored solely by the developer.

### Standard Edit/Fix Workflow
**IMPORTANT**: This workflow takes precedence over all other coding instructions. Read and follow everything strictly without skipping steps whenever code editing is involved. Any skipping requires a proactive message to the user about the reason to skip.

1. **Comprehensive Code and Task Understanding (MANDATORY FIRST STEP)**: Before writing or modifying any code, you MUST perform the following analysis to ensure comprehensive understanding of the relevant code and the task. This is a non-negotiable prerequisite for all coding tasks.
    a. **Identify the Core Files**: Locate the files that are most relevant to the user's request. For architectural or cross-component work, use Graphify first (see General Workflow above) to find candidates. All analysis starts from these files.
    b. **Conduct a Full Audit**: 
        i. Read the full source of EVERY core file. 
        ii. For each core file, summarize the control flow and ownership semantics. State the intended purpose of the core file.
    c. **State Your Understanding**: After completing the audit, you should briefly state the core files you have reviewed, confirming your understanding of the data flow and component interactions before proposing a plan.
    d. **Anti-Patterns to AVOID**:
        - NEVER assume the behavior of a function or class from its name or from usage in other files. ALWAYS read the source implementation.
        - ALWAYS check at least one call-site for a function or class to understand its usage. The context is as important as the implementation.

2. **Make Change**: After a comprehensive code and task understanding, apply the edit or write the file.
    - When making code edits, focus ONLY on code edits that directly solve the task prompted by the user.

3. **Write/Update Tests**:
    - First, search for existing tests related to the modified code and update them as needed to reflect the changes.
    - If no relevant tests exist, write new unit tests or integration tests if it's reasonable and beneficial for the change made.
    - If tests are deemed not applicable for a specific change (e.g., a trivial comment update), explicitly state this and the reason why before moving to the next step.

4. **Build**: ALWAYS build relevant targets after making edits.
    - **Read the README**: ALWAYS check the project `README.md` (e.g., `engine/README.md`) before building to understand the build commands and how the project is configured.
    - **Use CMake Presets**: You MUST build using CMake presets. Check the `CMakePresets.json` file to find the available configure and build presets, and select the appropriate one (do not use generic cmake build commands without a preset).

5. **Fix compile errors**: ALWAYS follow these steps to fix compile errors.
    - ALWAYS take the time to fully understand the problem before making any fixes.
    - ALWAYS read at least one new file for each compile error.
    - ALWAYS find, read, and understand ALL files related to each compile error. For example, if an error is related to a missing member of a class, find the file that defines the interface for the class, read the whole file, and then create a high-level summary of the file that outlines all core concepts. Come up with a plan to fix the error.
    - ALWAYS check the conversation history to see if this same error occurred earlier, and analyze previous solutions to see why they didn't work.
    - NEVER make speculative fixes. You should be confident before applying any fix that it will work. If you are not confident, read more files.
    - NEVER ignore compiler warnings for the currently modified code. If during the build you see warnings related to other parts of the codebase, explicitly state it to the user.

6. **Test**: ALWAYS run relevant tests after a successful build. 
    - If you cannot find any relevant test files, you may prompt the user to ask how this change should be tested.

7. **Fix test errors**:
    - ALWAYS take the time to fully understand the problem before making any fixes.

8. **Iterate**: Repeat building and testing using the above steps until all are successful.

### Post-Change Checklist
After making any code changes, you MUST complete the following checklist before considering the task complete:
- [ ] **Run Format**: Run `make format` or `./format.sh` (or apply `clang-format` directly) to ensure the code complies with the project's formatting standard.
- [ ] **Run Static Analysis**: Run `clang-tidy` on the modified files to ensure no new warnings or errors are introduced.

### Coding Standards & Style
- **C++ Standard**: The project uses **C++26**, as defined in the `CMakeLists.txt`. Ensure all newly written code leverages modern C++26 features appropriately and remains compliant with it.
- **Class/Struct Definitions**: Each **class** must be defined in its own single file (one class per file). **Structs**, however, are fine to declare multiple in the same file.
- **Interface Naming**: All **interfaces** must start with the prefix `I` (e.g., `IRouter`, `IHandler`).
- **Configuration Updates**: If you make any changes to the configuration settings in the code, ALWAYS make sure to update the corresponding example configuration file (e.g., `settings-example.toml`) to keep it in sync.
- **Type Aliases**:
    - ONLY define type aliases if explicitly requested by the user. Do not proactively suggest or create them.
    - If requested, ALWAYS ask the user before creating any new type alias files for submodules/subcomponents.
    - Centralize type aliases in a file within a subcomponent ONLY when the alias is used across multiple components or files. Otherwise, keep them local to where they are defined.
    - Type alias naming should use `CamelCase` as defined in the `.clang-tidy` configuration.
- **Namespaces**: All newly defined types (classes, structs, type aliases) and functions MUST be placed inside the `SbcEngine` namespace. Do not pollute the global namespace.
- **Comments**: One short line, only when the WHY is non-obvious (a hidden constraint, a workaround for a specific bug, a surprising invariant). Never restate what the code already says via naming, and never write multi-line or paragraph comment blocks.

### Boost.SML Dispatch
- Never call `process_event()` on a state machine from one of that same machine's actions; use `Sml::back::process<...>` so SML drains the follow-up event after the current transition returns.
- An action may call `process_event()` on a different state machine only for an explicit, non-reentrant handoff. Confirm that the target machine cannot synchronously re-enter the source machine or invalidate the caller's state while its action is on the stack.

## Route schema generation

- Update [the C++ route protocol definitions](src/protocols/sip_routes.hpp) when changing the
  route payload. From the repository root, run `(cd engine && just generate-schemas)` to build
  the generator, then `./engine/build/tools/schema_generator` to write the checked-in schemas
  under `schemas/`. The generator writes relative to its working directory, and the Just recipe
  runs it from `engine/build`.
- Run the engine `sip_tests` CTest target to verify matcher changes against the shared vectors.

## Error Handling Guidelines

When writing or modifying C++ code in the engine, adhere to the following error handling practices:

- **Prefer Error Codes**: Always prefer using APIs that return error codes instead of throwing exceptions. If an existing API does not provide an error code interface (e.g., it throws), wrap it in an error-code-style return type.
- **Use Project Standard**: Prefer the project-specific error types defined in `utils/error.hpp`.
- **Extend `std::error_code`**: If the code can generate errors that should be handled programmatically, extend the custom `std::error_code` category if one exists.
- **Consult the User for New Categories**: If a custom `std::error_code` category does not exist for the current domain and the code has many potential errors, ask the user before creating a new custom `std::error_code` category.
- **Consult the User for New Codes**: Ask the user for permission before adding new error enum values to an existing `std::error_category`.
- **Informative Unrecoverable Errors**: If errors are not recoverable but you want to provide more information, use `std::string_view` strictly for statically allocated string literals (e.g., as the error type in `std::expected<T, std::string_view>`). Do not use `std::string_view` for dynamically formatted strings to avoid dangling pointers.

## Engine status contract

Optional `engine_status.metrics` contains `calls_active`, `calls_peak`, `calls_total`,
and `registered_users`. Omission means unavailable; zero is valid. When present, all four
fields are required nonnegative integers, and `calls_peak >= calls_active`.
The backend validates this strict nested object and rejects null, incomplete objects,
invalid numbers, and unknown fields. Backend stored and returned status values own copies
of metrics. `Metrics::snapshot()` always populates all four fields, including zeros.
UI rendering, polling, ACK handling, and Prometheus export remain unchanged.

The shared WebSocket contract lives in `src/protocols/control_plane_ws.hpp` and
`../control-plane/backend/src/types/controlPlaneWs.ts`. Update both definitions, validation,
tests, and documentation together whenever the contract changes; there is no code generation.

`engine_status` carries `engine_status: { engine_id, boot_id, version: "2", uptime_seconds,
state, route_snapshot_version, metrics }`. IDs are nonempty strings; uptime is a nonnegative integer.
`boot_id` identifies one process start: it stays unchanged across reconnects and changes on restart.
State supports only `starting` and `ready`; ready means startup completed and the engine can
accept SIP traffic. `route_snapshot_version` is an optional integer, omitted until a valid
route snapshot is applied; JSON `null` is not accepted. Status receives no application ACK and is never replayed.
Call and registration ACK behavior stays unchanged; calls retain their reconnect replay behavior.
The engine publishes status on connection and every 5 seconds; the backend validates and stores it without ACK.

## Status ownership and clock requirements

- Configure a nonempty top-level `engine_id` once per deployment and retain it across restarts.
- `SbcApp` owns `Metrics`, which owns `EngineStatusSource`, `RoutingMetrics`, `CallMetrics`, and `RegistrationMetrics`. `Metrics` must outlive its consumers, including `ControlPlaneClient`. Complete aggregator initialization before starting consumers, and app initialization before exposing the app to status readers.
- Keep boot identity and steady-clock startup time fixed for the application lifetime, including reconnects.
- Use `core/engine_version.hpp` as the engine version source.
- Return owned status values; readiness is atomic and routing status is copied under its own metrics lock.
- Publish route version to `RoutingMetrics` only after successful snapshot application; rejection preserves the previous version. Collection never reads routing tables.
- Injected clocks must share the startup time's steady-clock epoch, be nondecreasing, and support concurrent calls. Uptime is nonnegative whole seconds.
- Publish ready only after startup wiring completes and SIP traffic can be accepted. Reconnects preserve readiness and route version; shutdown clears readiness.

## Periodic WebSocket status delivery

- Send a fresh status on every successful connection and every 5 seconds afterward.
- Status is best-effort: keep at most one pending engine-side snapshot and replace it with the newest;
  discard pending status on disconnect and never replay it after reconnect.
- All event and status frames use the existing Glaze send path, which serializes outgoing
  frames. Glaze owns transport buffering; do not add a parallel socket-write path.
- Status bypasses the application ACK queue. Sending or completing a status write must not
  consume an event ACK, change its timeout generation, or wait for its ACK.
- Cancel the status timer on stop and disconnect. Use weak ownership and generation checks
  so stale timer callbacks cannot send, rearm, or keep a stopped client alive.
- The client borrows `Metrics*`, which must outlive it; serialization returns an owned string safe for its executor.

## Call metric storage

`SbcApp` owns `Metrics`, which owns `CallMetrics` and exposes it through `calls()`.
Call storage is independent of serialization and transport; backend Prometheus export
is separate from engine metric storage. `CallManager` borrows `CallMetrics&`; the aggregator
must outlive the manager. Active counts live logical sessions, including setup. Count only
successful new-session creation and removal from the live map in `schedule_remove()`,
never duplicate creation, SIP legs, retransmissions, failover attempts, or retired-object destruction.

`session_created()` increments unsigned active and total counts and updates peak.
`session_removed()` decrements only active and does nothing at zero. One mutex protects
all updates and coherent, owned `snapshot()` copies, preserving `peak >= active`.
Peak and total persist for the process lifetime across removals and reads; only a new
instance resets them to zero. Call snapshots do not change the WebSocket contract.

## Live registration counting

`BindingStore::count_registered_users(now)` counts distinct AORs with at least one
contact whose `expires_at_ > now`. Multiple contacts count once; expired contacts
do not count, even before the next sweep. Refresh and deregistration affect the
count through the existing bindings without changing cleanup scheduling.
All BindingStore access, including counting, belongs exclusively to the SIP thread.

## Complete status aggregation

`EngineStatusSource::snapshot()` returns an owned internal `EngineSnapshot` containing
engine ID, boot ID, version, uptime, and boolean readiness, with no WebSocket DTO dependency.
`RoutingMetrics::snapshot()`, `CallMetrics::snapshot()`, and `RegistrationMetrics::snapshot()`
return owned `RoutingSnapshot`, `CallSnapshot`, and `RegistrationSnapshot` values respectively.
All component snapshot structs are internal and independent of the WebSocket status DTO. `Metrics::snapshot()` collects these owned
engine, routing, call, and registration snapshots and constructs one complete
`Protocols::EngineStatus`, mapping readiness to protocol state and aggregating business metrics.
Uptime uses the fixed startup time and existing steady clock. Call counts are copied
under one lock, routing status under its separate lock, and readiness and the published
registration count are atomic. Reads are brief and locks are never nested. Each component
is internally consistent; the combined snapshot does not represent one atomic instant
across components. Call peak and total survive removals and reads for the process lifetime.

`Metrics` owns `RegistrationMetrics` and exposes it through `registrations()`.
`RegistrarActions` borrows a reference and publishes the live AOR count only through
`refresh_metrics(now)`, throttled to once per second.
`MessageRouter::process_pending_media_events()` calls it on the SIP thread even when
expiry cleanup is disabled. Contact updates, wildcard removal, and binding sweeps do
not publish metrics. `SbcApp` only wires ownership and references. Status reads owned
`RegistrationSnapshot` values through relaxed atomics, without touching bindings or
acquiring another lock. The aggregator outlives registrar processing and status readers.
Registration changes and silent expiry can take up to one second to appear in metrics,
plus SIP event-loop scheduling delay. WebSocket visibility additionally depends on the
existing five-second status sampling interval.

## Status serialization dependencies

`Metrics::serialize_status()` collects a fresh snapshot, builds the existing `engine_status`
envelope, and returns `Result<std::string>` using the shared Glaze helpers in
`src/protocols/ws_serialization.hpp`. `ControlPlaneClient` borrows a non-owning `Metrics*`
and only schedules serialization and hands successful payloads to `WsConnection::write_status()`.
Serialization failures are logged and the next periodic send is still scheduled.

The CMake dependency map is `control_plane -> metrics -> protocols -> sbc_core`,
with `control_plane -> protocols` for reliable event serialization. `protocols` owns
the shared envelope helpers and depends on Glaze; it has no dependency on the metrics
library or control-plane transport. The compile-time engine version constant lives in
`src/core/engine_version.hpp`, shared through `sbc_core`.
`SbcApp` initializes the aggregator before starting the client and keeps it alive until
the client and its asynchronous work have stopped. Timer, replacement, reconnect, and ACK
queue responsibilities remain in the client and transport.
