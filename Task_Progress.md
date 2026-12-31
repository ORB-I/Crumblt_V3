# Task Progress

Autonomous execution log for Task.md (scripting expansion + Addenda A/B/C).
Repo: C:\Users\User\Desktop\Crumblt-Copy, branch master.

## Backups
- 20261230-225236: git bundle of HEAD 7059776 (verified), rooms/, room_state.json, supabase.json. Local only (backups/ is gitignored; may contain secrets).
- Rule: timestamped backup under backups/YYYYMMDD-HHMMSS/ before any destructive/irreversible action; verify readable; never delete the backup just made.

## Milestones
| Milestone | Status | Notes |
|---|---|---|
| M0 Foundations | DONE | capabilities table/contexts, manifest v1, ABI v2, errors, structured logs, limits, tests, docs |
| M1 Runtime/scheduling | pending | |
| M2 Remote/event hardening | pending | |
| M3 Animated avatar loader + core math | pending | |
| M4 Avatar rendering + replication + state machine + Studio inspector | pending | |
| M5 GUI core + renderer + input | pending | |
| M6 GUI world-space + Studio editor | pending | |
| M7 Polish/stretch/docs/release prep | pending | |

## M0 Foundations (done)
### Shipped
- Canonical capability table (32 caps incl. gui_*/input/camera/avatar_*/raycast/audio/datastore) + context rules (ClientMachine caps on client-capable contexts; datastore server-only; Replicated/Module decided by on_client_machine). Legacy 7-cap defaults preserved; untrusted baseline; deny-wins; per-script rules (allow list replaces defaults, untrusted baseline, deny-inherit) with exact-then-longest-suffix key match.
- Manifest parser shared by server + Studio: legacy manifests (no "version") stay lenient; `version: 1` strict (unknown top-level keys, unknown caps in capabilities/deny/rules, bad types, unknown limits keys, unsupported versions rejected). New manifest fields: deny, scripts{capabilities,deny,untrusted}, limits{luau_instruction_budget, wasm_fuel_limit, wasm_tick_fuel, memory_limit_bytes, spawn_limit, log_lines_per_sec, max_module_depth, max_tick_callbacks, max_payload_bytes, max_scripts_per_room} (all clamped).
- Host ABI v2: WASM env.log(level, ptr, len) + env.api_version() -> 2; optional exported abi_version() handshake (1..2 accepted, else ERR_LOAD incompatible ABI version); unknown imports/type mismatch -> ERR_LOAD at load; Luau env.api_version=2, env.has_capability/env.can/env.list_capabilities on read-only env table (null caps => canonical caps only).
- Error taxonomy ERR_PARSE..ERR_INTERNAL + structured log line `[script:<name>/<context>] <level>: <message> (entity=<id> tick=<n>)`; log sanitize/truncate (1 KiB); per-script LogRateLimiter default 64 lines/sec with dropped summary (fixed double-count bug found by tests); first denial of a capability logged once per script instance via HostContext::note_capability_denial.
- Runtime limits plumbed into server, Studio Play embedded server + client runtime (Luau budget/memory/spawn, WASM fuel/memory/spawn, log limiter).
- ctest working directory fixed to repo root in tests/CMakeLists.txt (crumblt-tests fixture lookup).

### Decisions
- Client scripts are ownership-scoped for set_transform (no separate "client authority" grant); legacy 7 caps are all Scope::Any so existing client-script tests/Play keep working.
- gui_*/input/camera require client-capable context (Client/Editor locally, Replicated/Module only on a client machine); datastore server-only (Server/Editor locally, Replicated/Module off-client only). Unknown caps always denied.
- Legacy v0 manifests keep unknown caps dropped (warning), v1 rejects them.
- Studio Play with no manifest / empty caps keeps legacy fallback to the 7 default caps and writes resolved caps back into the session manifest snapshot.
- Legacy Luau has_object_capability fallback (missing caps -> full trust) left as-is for compatibility; documented.
- Logs: script display name = host-provided script_name, else script_id; WASM/Luau both route through HostContext::emit_log.

### Files
- New: src/core/include/crumblt/core/{capabilities.hpp, script_errors.hpp}, src/core/src/{capabilities.cpp, script_errors.cpp}
- Modified: src/core/CMakeLists.txt; src/core include/{client_script_runtime,wasm_host_abi,wasm_sandbox}.hpp; src/core src/{client_script_runtime,luau_sandbox,wasm_host_abi,wasm_sandbox}.cpp; src/server/src/{main.cpp,server_helpers.cpp,server_helpers.hpp}; src/studio/src/{studio_types.hpp,studio_project.hpp,studio_project.cpp,studio_play.cpp}; tests/{CMakeLists.txt,tests.cpp}; Specifications/Scripting_API.md; .gitignore (backups/)

### Tests run / results
- Build (MinGW/Ninja Release, build/): crumblt-core, crumblt-server, crumblt-tests, crumblt-studio-legacy, crumblt-client-legacy all link cleanly.
- build\\tests\\crumblt-tests.exe (repo root): all tests passed (incl. new M0 block: capability table/context rules, limits clamp, legacy+v1 manifest parse/reject, rule resolution, error taxonomy/format/limiter, WASM ABI v2/log/rate-limit/bad-ABI/bad-import, Luau env helpers/denial-once/readonly env).
- ctest --test-dir build --output-on-failure: 1/1 passed.
- Studio headless (crumblt-studio.exe --headless): default world load, Play Mode start/stop, inline Luau script run, jump/reconcile animations checks, local avatar checks all report ok (process stays in message loop; killed after 8s).
- Not rerun in M0: client gravity self-test, tunnel/handshake/limits scripts (no transport changes; rerun at M7 regression or when touching net).

### Metrics (M0)
- Script tick cost / GUI cost / 16 skinned avatars / memory budgets: baseline not yet instrumented (scheduled with M1/M5 perf budgets against C5 targets).
- Log rate limiter: O(1) per line, fixed window.

### Open issues
- Pre-existing: crumblt-server --run-self-tests Wasmtime panic "object used with the wrong store" (isolated, not blocking; revisit M7).
- Legacy Luau has_object_capability fallback (full trust when caps missing) retained for compatibility.

## Sub-agent assignments
- M0: 3 read-only scouts (scripting/capabilities, avatar/assets/render, build/tests/GUI-input) completed; implementation done by lead (≤4 concurrent rule respected).
- M1+: to be assigned per milestone (disjoint file ownership, scouts → implementation → QA → docs/release).

## Commits
- M0: (pending commit) Scripting API foundations: capability table, manifest v1, ABI v2, error taxonomy, structured logs, limits.

## Open issues / blockers
- Pre-existing: crumblt-server --run-self-tests Wasmtime panic (confirmed pre-existing; M7).
