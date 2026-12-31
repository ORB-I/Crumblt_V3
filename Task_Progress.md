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
| M1 Runtime/scheduling | DONE | clock, Luau stdlib/JSON/RNG/task scheduler/signals/bindables/TweenService/services/child events, shared-world raycast, WASM parity imports; tests + docs |
| M2 Remote/event hardening | DONE | RemoteEvent/RemoteFunction entities, payload validation, rate limits, reliable/unreliable hints, Luau + WASM remote APIs, server/client/Studio Play wiring, tests 8a–8i, API docs §9 |
| M3 Animated avatar loader + core math | DONE | rig loader/import/hash/cache, skinning + animation sampling, 12-joint rig, tests 9a–9i, API §10 |
| M4 Avatar rendering + replication + state machine + Studio inspector | DONE | ECS/snapshot/replication, state machine, GL skinning renderer, Luau+WASM APIs, Studio inspector/console/package, tests 10–11, API §11 |
| M5 GUI core + renderer + input | DONE | core 8d06655 + tests 12a–12g; scripting host ca56587 + 12h; WASM ABI 04d9fab + 13a; Luau API d97ce53 + 13b; room `ui`/PlayerGui + renderer/input b46a8d2; Studio console/Play da13d4f; Qt GUI Editor dock/preview/Play input 4c9dfd1; remaining full-A8 polish + visual inspection tracked in M5 notes |
| M6 GUI world-space + Studio editor | DONE | BillboardGui/SurfaceGui model + props + layout/canvas + FBO world pass + Luau enums + client/Studio passes + editor palette/inspector/Adornee picker + console validation + tests 15a–15d + docs; display-only (no world input), no FBO caching yet |
| M7 Polish/stretch/docs/release prep | DONE | DataStore (file-backed server store + in-memory Studio Play, Luau `datastore`), generated API reference + capability matrix, benchmarks 16c, soak room options, migration notes; audio/camera/gamepad/ViewportFrame/avatar attachments/WASM DataStore explicitly deferred with rationale |
| M8 Studio plugins | DONE | Addendum D: package/manifest validation + deterministic `.crumblt-plugin` archives, 8 Studio-only capabilities + consent/re-consent, per-plugin Luau sandbox with `studio`/`plugin` API, declarative widget panels, undo-grouped scene access, Play write blocking, budgets/quarantine, hot reload, Qt Plugins dock/panels/dialogs, legacy Plugins list, console commands, tests 17 + 17b, headless checks, 3 examples, docs |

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

## M1 Runtime/scheduling (done)
### Shipped
- Deterministic injectable script clock: `HostContext::clock_seconds`; server = `room.tick / 20.0`, Studio embedded server = `server_tick / 20.0`, client runtime accumulates positive `dt` (`ClientScriptRuntime::tick(double)`); Studio client scripts wired to `session.play_world`. Luau `time()`/`tick()`/`os.clock()` agree with it (`os` only exposes `clock`).
- Luau runtime library: `Vector3`, `Vector2`, `Color3`, `CFrame`, `UDim`, `UDim2`, `Enum` (EasingStyle/EasingDirection/KeyCode/UserInputType/RaycastFilterType/Material/Font/HumanoidStateType/NormalId), `TweenInfo`, `RaycastParams`, `Random`, `Instance` (BindableEvent/BindableFunction) with read-only fields and constructors/operators.
- `JSONEncode`/`JSONDecode` (compact canonical JSON, sorted object keys, arrays, null→nil; 64 KiB input/output cap, depth 32, non-finite rejection → `ERR_SERIALIZE`) and WASM parity imports `env.json_encode`/`env.json_decode` (same limits, `-1` on failure, canonicalise).
- Per-script deterministic RNG: `math.random` seeded from `(script_id, instance_generation)`; `math.randomseed` removed; `Random.new(seed)` independent generator (`NextNumber`, `NextInteger`, `NextUnitVector`, `Clone`, `Shuffle`).
- `task` scheduler: `task.wait([s])` (coroutine-only, returns elapsed host time), `task.spawn`, `task.delay`, `task.defer`; pump runs every tick after `on_tick` (also for scripts without `on_tick`); bounds: 64 resumes/tick, 128 suspended/scheduled coroutines/script (`ERR_LIMIT_SPAWN`), per-resume instruction budget, all coroutines cancelled on unload/reload.
- Signals & bindables: unified signal API `:Connect`, `:Once`, `:Wait([timeout])`, `:Fire(...)`; `Connection:Disconnect()`, read-only `Connection.Connected`, tostring `Connection`; `Fire` wakes all waiters with the same args; timeout resumes with single nil. `Instance.new("BindableEvent")` (`.Event`, `Fire` ≤8 args) and `Instance.new("BindableFunction")` (`OnInvoke`, `Invoke`); destroyed-object errors; unsupported classes rejected with CreateChild hint.
- Services consistency: `services` table aliases + display names (World, Atmosphere, Shared, ServerVault, ServerModules, Players, StarterGui, StarterPlayer, PlayerGui); `game:GetService` returns identical nodes for the same service list + `TweenService`; unknown/non-string service errors; `Players.LocalPlayer` wired to host local user entity (`execute_on_user_enter`).
- `TweenService`: `Create(target, TweenInfo, goals)` for Position/Scale (Transform), Light/Mesh/Sun/PostEffect/Space props; `Play/Pause/Cancel/Destroy`, `Completed` signal, `PlaybackState` (`Idle/Playing/Paused/Completed/Cancelled`); delay/reverse/repeat honoured; validation errors; Position/Scale gated by `set_transform` + ownership, other props by `hierarchy_write`, plus `hierarchy_read`; tweens advance in the per-tick pump after `on_tick` (observed next tick).
- Instance child events: `ChildAdded`/`ChildRemoved`/`DescendantAdded`/`DescendantRemoved` with children-before-parents destroy notification; `WaitForChild(name[, timeout])`; bridge propagation of node events to peer sandboxes; rate limit 64 listened events/script/tick with one warning `instance event rate limit exceeded (64 per tick)`; unobserved events don't consume budget.
- Shared-world raycast: `PhysicsWorld::raycast(origin, direction, max_distance=1000, ignore_entities) -> optional<RaycastHit>` (Jolt static/dynamic bodies, avatars excluded, invalid/zero-direction input rejected, unmapped body → miss); Luau `Workspace:Raycast(origin, direction, RaycastParams)` + `env.raycast(...)` → `{instance, position, normal, distance}`, capability `raycast`, max 1000; WASM `env.raycast(origin_ptr, dir_ptr, max_distance, ignore_entity, out_ptr) -> i32` (32-byte hit record); sandbox `host_ctx.physics_world` wired in server + Studio Play.
- WASM clock imports `env.clock_ms() -> i64`, `env.clock_seconds() -> f64`.
- Fixed `register_type` in `luau_stdlib.cpp`: it stored `def.name` string under the metatable registry key instead of the metatable, breaking all Luau type metatables; now stores the metatable (`lua_pushvalue`/`lua_setfield`).

### Decisions
- Instance event rate budget is consumed only when the event reaches at least one listener; unobserved `DescendantAdded` notifications no longer starve listened events (single warning per tick still emitted when the limit is hit).
- `Signal:Fire`/event hub `Fire` wakes all waiters on that key with the same arguments; waiters time out with a single `nil`.
- Node events fire synchronously from `CreateChild`/`Destroy`; `Destroy` notifies children before parents.
- TweenService tweens and scheduler woken coroutines run in the post-`on_tick` pump, so scripts observe their effects on the following tick's `on_tick`.
- TweenService:Create checks `hierarchy_read` always, `set_transform` (ownership-scoped) for Position/Scale, `hierarchy_write` for other supported properties; all property values must be finite.
- `Instance.new` in M1 is limited to BindableEvent/BindableFunction; scene objects are created with `node:CreateChild(class, props)`.
- Legacy `has_object_capability` fallback retained: capability sets containing none of hierarchy_read/hierarchy_write/call_scripts keep legacy full-trust behaviour for object APIs.
- Raycast `Include` filter is approximated by ignoring every entity not in the filter list; avatars excluded; max distance clamped 0..1000.

### Files
- Stage 1 commits: client_world.cpp; core {CMakeLists, client_script_runtime.{hpp,cpp}, physics.{hpp,cpp}, wasm_host_abi.{hpp,cpp}, wasm_sandbox.{hpp,cpp}, luau_sandbox.{hpp,cpp}, luau_stdlib.{hpp,cpp}}; server/main.cpp; studio_play.cpp; tests/tests.cpp.
- Stage 2 (this commit): luau_sandbox.hpp, luau_stdlib.hpp, luau_sandbox.cpp, luau_stdlib.cpp, tests/tests.cpp; docs Specifications/Scripting_API.md, Task_Progress.md, Spike_Findings.md.

### Tests run / results
- Build (MinGW/Ninja Release build/): full `cmake --build build` — crumblt-core, server, studio-legacy, client-legacy, crumblt-tests all link cleanly.
- `build\tests\crumblt-tests.exe` from repo root: exit 0, 0 FAIL, "all tests passed" (~0.15 s). New M1 tests: stage 1 (types/constructors, JSON incl. limits/errors, clock, RNG determinism, task scheduler incl. 128-cap `ERR_LIMIT_SPAWN` + no-on_tick pump, shared-world raycast + capability denial + WASM clock/JSON/raycast fixtures); stage 2 (signals/Once/Wait/Disconnect/Connected, BindableEvent/BindableFunction + destroyed errors, Signal:Wait delivery/timeout + BindableEvent:Wait via task.delay, TweenService Position/Scale/Completed/PlaybackState/Destroy/validation, Tween pause/resume/cancel states, services/game:GetService/LocalPlayer consistency, WaitForChild + child add/remove/destroy ordering, 64/tick rate limit with single warning, bridge peer propagation, TweenService capability denial).
- `ctest --test-dir build --output-on-failure`: 1/1 passed.
- Studio headless (`crumblt-studio.exe --headless`, ~8 s then killed): Play Mode started, script materialized/loaded, owner trap contained, persist-across-reload checks ok; modified `scripts/script_manifest.json` restored to HEAD.
- Not rerun: client gravity self-test, tunnel/handshake/limits scripts (no transport changes; M7 regression or when touching net).

### Metrics (M1)
- Enforced budgets: 64 scheduler resumes/tick; 128 suspended/scheduled coroutines/script; 64 listened instance events/script/tick; JSON 64 KiB and depth 32; raycast max distance 1000.
- Whole crumblt-tests suite (incl. Luau/WASM sandbox tests): ~0.15–0.2 s wall on the dev machine; full C5 tick-cost benchmark harness (20-script p95 etc.) is scheduled with M7 per Task.md.
- Scheduler pump is O(N) scan over ≤128 entries per resume (≤64 resumes/tick); instance event budget check O(1) per event.

### Open issues
- Pre-existing Wasmtime `--run-self-tests` panic (deferred to M7).
- `Instance.new` scene classes remain unsupported in M1 (use CreateChild); documented in Scripting_API.md §8.
## M2 Remote/event hardening (done)
### Shipped
- Core `crumblt::remotes::RemoteRuntime` (new `src/core/include/crumblt/core/remotes.hpp` + `src/core/src/remotes.cpp`): client/server runtime with injectable clock, hooks (`on_event`, `on_invoke`, `on_result`, `on_error`), transport callbacks (send to server/client, peer provider, peer position, remote resolver), explicit remote registry, correlation-id tracking for pending invokes (cap 64) and shared `find_remote_entity_in_registry`.
- Typed `RemoteEvent` / `RemoteFunction` entities: ClassTag replicated in snapshots/deltas via a JSON `class_name` field and binary class mask bit (`kEntityFieldClass = 1 << 13`, `to_binary(include_class)`); deltas drop the bit for legacy peers; snapshot capture/apply/parse carry ClassTag-only entities. Join handshake negotiates `@"remotes": 1`; legacy peers never receive the new mask bit; v1.5.0 rooms/snapshots still load.
- Payload validation: compact canonical JSON, soft cap 16 KiB, hard cap 64 KiB (incl. envelope), depth 8, ≤256 entries, ≤16 KiB per string, non-finite numbers rejected (`ERR_SERIALIZE`/`ERR_INVALID_ARG`).
- Rate limits: per-player 30/s burst 60, per-entity 10/s burst 20 (token buckets; player bucket checked first, player tokens not consumed on entity rejection), pending invoke cap 64, hard-cap packet drop before parsing (`ERR_LIMIT_RATE`).
- Channels: reliable vs unreliable hints (ENet channel 0 / 1); client→server ordering and correlation ids; server fan-out `FireAllClients`/`FireClient`/`FireClientsInRadius`; server→client invoke.
- Luau API: RemoteEvent signals `OnServerEvent`/`OnClientEvent`, RemoteFunction callbacks `OnServerInvoke`/`OnClientInvoke`, methods `FireServer`/`InvokeServer`/`FireClient`/`FireAllClients`/`FireClientsInRadius`/`InvokeClient`, `CreateChild("RemoteEvent"|"RemoteFunction", {Name=...})` under ReplicatedStorage (requires only `remotes`), yielding `InvokeServer`/`InvokeClient` with resume-on-result and cancellation on cleanup; global `on_remote_event`/`on_remote_invoke` fallbacks; capability `remotes` enforced (also for `CreateChild`).
- WASM ABI: env imports `connect`, `disconnect`, `fire`, `invoke`, `invoke_server`, `invoke_client`; optional exports `on_remote_event`, `on_remote_invoke` (returns ptr/len JSON), `on_remote_result`; server `connect` creates entities under ReplicatedStorage; ownership/capability traps and deferred-call flush.
- Host wiring: server (join opt-in, packet routing, script runtime pointers, binary snapshot class inclusion per session), client (`ClientScriptRuntime` transport/routing/disconnect), Studio Play loopback server + local client (all receive loops), edit preview detaches transport (`ERR_NOT_CONNECTED`).
- `ClientScriptRuntime`: default options include `remotes`; `set_remote_transport`, `on_remote_packet`, `on_disconnect`, `remotes()`; disconnect fails pending invokes with `ERR_DISCONNECT`.
- Docs: `Specifications/Scripting_API.md` capability row, WASM imports/exports, error taxonomy, new §9 Remotes.

### Decisions
- `remotes` capability is opt-in for manifests (not in legacy 7 defaults or untrusted baseline); `ClientScriptRuntime` default options include it so client scripts keep working.
- Remote entities are ordinary snapshot entities with ClassTag; replication of the class is capability-gated (`remotes` in join request) instead of a new unconditional mask bit.
- Rate limiting applies to incoming server `remote_call` packets per caller player and per remote entity; unreliable is a transport-channel hint only (no ordering guarantee).
- Core `server_fire_radius` accepts radius 0 (exact center match) and rejects negative/non-finite; Luau/WASM `FireClientsInRadius` require a finite positive radius.
- Server→client invoke rejects target player id ≤ 0 as `ERR_INVALID_ARG invalid target player`.

### Files
- New: src/core/include/crumblt/core/remotes.hpp, src/core/src/remotes.cpp
- Modified: src/core/CMakeLists.txt; src/core/include/crumblt/core/{client_script_runtime,ecs/snapshot,luau_sandbox,wasm_host_abi,wasm_sandbox}.hpp; src/core/src/{client_script_runtime,luau_sandbox,snapshot,snapshot_binary,snapshot_parse,snapshot_write,wasm_host_abi,wasm_sandbox}.cpp; src/server/src/{main.cpp,server_peer.hpp}; src/client/src/{client_session.cpp,client_world.cpp}; src/studio/src/{main.cpp,studio_headless.cpp,studio_play.cpp,studio_play.hpp,studio_qt_window.cpp}; tests/tests.cpp; Specifications/Scripting_API.md

### Tests run / results
- Build (MinGW/Ninja Release, build/): crumblt-core, crumblt-server, crumblt-client-legacy, crumblt-studio-legacy, crumblt-tests all link cleanly.
- build\tests\crumblt-tests.exe from repo root: exit 0, 0 FAIL (stdout + stderr), "all tests passed". M2 tests: 8a payload validation; 8b loopback pair; 8c no-handler/unknown remote errors; 8d rate limits; 8e fan-out + server→client invoke + disconnects; 8f snapshot ClassTag JSON/binary/delta/legacy; 8g Luau two-sandbox loopback (CreateChild, FireServer/InvokeServer yield, FireAllClients, capability denial); 8h WASM fixtures (server/client connect, fire, invoke, invoke_server, on_remote_event/invoke/result, ownership + capability traps); 8i ClientScriptRuntime wiring (transport, on_remote_packet, pending invoke resolution, on_disconnect ERR_DISCONNECT, output sink).
- ctest --test-dir build --output-on-failure: 1/1 passed.
- Studio headless (crumblt-studio.exe --headless, 8 s then killed): default world load, Play Mode start/stop, inline Luau script load/run, jump/reconcile, local avatar, ServerModules survival, gravity checks all ok; scripts/script_manifest.json restored to HEAD hash 291493DA9E01A5F4AA08E7DD161F2D233F1D758C068CB8C9661F1392CEF76700.
- Not rerun: client gravity self-test, tunnel/handshake/limits scripts (no wire-format change on those paths beyond capability-gated ClassTag; M7 regression).

### Metrics (M2)
- Limits: payload soft 16 KiB / hard 64 KiB, depth 8, 256 entries/value, 16 KiB strings; rate limits 30/s player (burst 60), 10/s entity (burst 20); 64 pending invokes/sandbox; 256-entry WASM deferred remote call queue; 128-byte remote name.
- C5 tick-cost benchmark (≤8 ms p95 server / ≤4 ms p95 client) still scheduled with M7; no new per-tick work beyond pointer wiring and clock update.
- Full test suite wall time ~0.07–0.15 s.

### Open issues
- Pre-existing Wasmtime `--run-self-tests` panic (deferred to M7).
- Luau `OnClientInvoke` handler uses the same callback table as `OnServerInvoke` (tested) but has no dedicated integration test yet; server→client invoke is covered via core/WASM hooks.

## M3 Animated avatar loader + core math (done)
### Shipped
- New core module `crumblt::avatar` (`src/core/include/crumblt/core/avatar_model.hpp`, `src/core/src/avatar_model.cpp`): skinned GLB/glTF loader (node hierarchy + local TRS, skins/joints with inverse bind matrices, per-primitive vertex/index buffers with JOINTS_0/WEIGHTS_0, materials/textures reused, animation clips with LINEAR/STEP/CUBICSPLINE channels), skeleton/palette/pose sampling, CPU skinning baseline, posed bounds, joint world queries, root-motion policy, `Animator` state machine with crossfade/loop/events, and bounded thread-safe `ModelCache`.
- Loader hardening: rejects external URLs/schemes, absolute paths, `..` escapes, query/fragment URIs, oversized data URIs, missing/zero skins, duplicate joint names, JOINTS_1 (>4 influences), non-finite/negative/zero-sum weights (off-sum renormalized with warning), out-of-range joint indices/accessors, non-monotonic times (stable-sorted), zero-length clips, negative times, NaNs, unsupported interpolation; enforces file/buffer/data-URI/node/joint/vertex/triangle/clip/duration/channel/texture caps; never crashes; deterministic and thread-safe.
- Asset import (`assets.hpp/.cpp`): skinned detection, `compute_model_asset_hash` (GLB raw SHA-256; .gltf framed JSON + sorted external buffer/image contents), `AssetImportInfo`, dedupe under `<root>/models`, dependency copy, copied-hash verification and reload, deterministic `<stem>_<hash12>` folder when a different asset collides by name, `load_texture_from_memory_limited` pre-decode dimension check.
- Rig asset copied byte-exact to `assets/models/avatar/avatar_animated_v3.glb` (745,192 bytes, SHA-256 `5ef075108be3e425aba0ebe6dcbad3239ca37912c5343605d701ddbdc3e68e9f`); provenance/license notice in `assets/models/avatar/avatar_animated_v3.NOTICE.txt` and `docs/self-hosting-third-party.txt`. Runtime does not reference `third_party/assets`.
- CMake: `src/core/CMakeLists.txt` registers the new module. No rendering/replication changes yet (M4).

### Decisions
- Provided rig actual clip durations are `Idle` 4.0 s, `Walk` 0.7 s, `Run` 0.6 s, `Jump` 0.9 s, `Fall` 0.9 s (14 channels each); Task.md B11's "each 4.0 s" is inaccurate for this file — loader uses the real max keyframe times.
- Rig provenance/license unverified (source GLB has no extras/copyright/license file); recorded as an open issue to confirm before public release or replace the rig.
- Root motion defaults to `IgnoreHorizontal` (Hips local X/Z zeroed, Y kept); `Allow` preserves all translation; `root_motion` clip flag available.
- Model cache default cap 256 MiB; key = path + composite content hash.
- New/copied assets never overwrite a different existing asset with the same stem (content-hash folder suffix).

### Files
- New: src/core/include/crumblt/core/avatar_model.hpp; src/core/src/avatar_model.cpp; assets/models/avatar/avatar_animated_v3.glb; assets/models/avatar/avatar_animated_v3.NOTICE.txt
- Modified: src/core/CMakeLists.txt; src/core/include/crumblt/core/assets.hpp; src/core/src/assets.cpp; tests/tests.cpp; docs/self-hosting-third-party.txt; Specifications/Scripting_API.md; Task_Progress.md; Spike_Findings.md

### Tests run / results
- Build (MinGW/Ninja Release, build/): crumblt-core, crumblt-tests, crumblt-server, crumblt-client-legacy, crumblt-studio-legacy all compile and link cleanly (only pre-existing shader_gl/shadow_gl cast warnings and studio_scene unused-function warning).
- build\tests\crumblt-tests.exe from repo root: exit 0, 0 FAIL (stdout + stderr), "all tests passed". M3 tests: 9a rig structure/joints/clips/durations/weights/IBM inverse/rest skinning/bounds/skin_model/root policy/palette/joint query; 9b synthetic skinning (rotate/blend/unaffected joint); 9c LINEAR/STEP/CUBICSPLINE + rotation slerp sampling; 9d loop wrap vs clamp, root policy, scale, non-joint channel; 9e non-humanoid rig; 9f Animator play/missing/events/crossfade/pause/stop; 9g mini glTF + rejection variants (missing skin, zero joints, duplicate joint names, missing input, zero-length, negative time, NaN, negative weight, JOINTS_1, http URI, `..` escape, data-URI cap, file/joint/vertex/triangle/clip caps, non-skinned file, missing file) + limited texture decode + rig texture-dimension cap warning; 9h hash/copy/dedupe/unique folder/GLB import/in-place/static/invalid import; 9i ModelCache hit/miss/dependency-change invalidation/max-bytes eviction/evict_path/clear/concurrent loads + concurrent loader calls.
- ctest --test-dir build --output-on-failure: 1/1 passed.
- Studio headless (crumblt-studio.exe --headless, 8 s then killed): Play Mode started, scripts loaded, Owner trap contained; scripts/script_manifest.json restored to HEAD hash 291493DA9E01A5F4AA08E7DD161F2D233F1D758C068CB8C9661F1392CEF76700.
- Not rerun: client gravity self-test, tunnel/handshake/limits scripts (no transport/render changes in M3; M7 regression).

### Metrics (M3)
- Rig: 18 nodes (12 joints, 6 skinned mesh nodes), 1 skin, 6 meshes/primitives, 9,457 vertices, 9,528 triangles, 4 embedded PNG textures (1024x1024 + 3x8x8), 4 materials, 5 clips (Idle 4.0 s, Walk 0.7 s, Run 0.6 s, Jump 0.9 s, Fall 0.9 s), 745,192 bytes.
- Limits: file 64 MiB, external buffer total 128 MiB, data URI 16 MiB, nodes 1024, joints 64, vertices 50k, triangles 100k, clips 32, clip duration 60 s, channels/clip 512, textures 16, texture dim 4096, weight tolerance 1e-3, max 4 influences, animator states 8, cache 256 MiB default.
- Pose storage fixed-size (no per-frame heap allocation in sampling/pose evaluation).

### Open issues
- Pre-existing Wasmtime `--run-self-tests` panic (deferred to M7).
- Rig license/provenance unverified — confirm before public release or replace the rig.
- Task.md B11 clip-duration discrepancy documented above.
- Rendering, replication, state machine wiring and Studio inspector remain M4.

## M4 Avatar rendering, replication, state machine, Studio inspector (done)
### Shipped
- ECS + wire: `AvatarAppearance` (model_asset/model_hash/scale/height/tint/body/shirt/pants, defaults from the M3 rig) and `AvatarAnimator` (clip override, one-shot queue/seq, speed, loop, paused, crossfade, playback_authority, locomotion_state, per-state clip overrides). Snapshot JSON keys `avatar_appearance`/`avatar_animator`; binary field bits 14/15; binary snapshot kinds 1-3 unchanged, kinds 4/5/6 carry the avatar extension (kinds 5/6 add `locomotion_clips`). Deltas capture/merge/remove both components.
- Compatibility gates: server enables `room_avatar_anim_enabled` for fresh rooms/Play Mode and for loaded rooms that contain an avatar `model_asset`; join handshake echoes `avatar_anim_v1`/`gui_v1` only when sent; `filtered_for` strips avatar fields from non-opted-in sessions. v1.5.0 snapshots/rooms load as capsule fallback (Avatar without appearance/animator).
- State machine (`avatar_animation.hpp/.cpp`): Idle/Walk/Run/Jump/Fall from grounded speed (0.15 / 4.0 m/s) and upward velocity (0.5 m/s); playback scaling Walk speed/2.0, Run speed/6.0 clamped 0.5-1.5x; crossfades 0.15 s locomotion, 0.10 s air/one-shot; case-insensitive clip lookup; one-shot queue cap 8; precedence replicated intent > API override > locomotion with one-shots layered; one-shot alignment via `one_shot_seq`/ticks; events started/finished/looped; missing clips warn once and keep current animation.
- Renderer (`avatar_render.hpp/.cpp`): fixed-function GL skinned avatar renderer with per-entity runtime cache, model hash verify/load failure/unskinned fallback to capsule (single stderr warning), 64 live skinned cap with 4 ms Color-pass budget, shadow pass reuses last pose, part color mapping, bone overlay; static model helpers; CPU benchmark.
- Client/Studio/Play rendering: client world + Studio viewport/Play draw avatars with shadows, hide first-person local avatar, RT-tier raster overlay for avatars; Studio seeds default appearance/animator in Play Mode; client and Studio Play dispatch animation events from `animation_event_name`/`animation_event_payload_json`.
- Scripting: Luau node methods PlayAnimation/StopAnimation/QueueAnimation/SetLocomotionClip/GetClips/HasClip/GetJointNames/GetJointPosition; component proxies for AvatarAppearance/AvatarAnimator (appearance writes validate rig load/hash); WASM `env.avatar_*` imports (read/write/animate); capabilities `avatar_read`/`avatar_write`/`avatar_animate`/`avatar_events`; per-entity rate limit 10 calls/s; events via `services.Shared.Events.animation_started|finished|looped` payload `{entity_id, clip}`.
- Authority/ownership: server writes authority 0, client-context writes authority 1; client scripts may only animate/modify the local avatar or entities they own via `UgcOwner` (same script + generation or persist_across_reload). Plain/remote avatars are server-authoritative (ERR_OWNERSHIP).
- Studio: Avatar inspector card in ImGui and Qt Studio, Add Avatar / Add Dummy (`create_avatar_entity`, unique names), avatar preview state (runtime-only toggles do not dirty the room), console commands `avatar info|clips|play|stop|bones` and `room package [name]` (room JSON + copied rigs + `package_manifest.json` with sha256/bytes), `upload_room_json` validates every recorded (asset, hash) pair locally before network work with `avatar asset validation failed for <asset>: <reason>`.
- Packaging: `package_release.ps1` verifies the rig SHA-256 (`5ef07510...3e68e9f`) and stages `avatar_animated_v3.glb` + NOTICE into client/studio; `package_selfhost.ps1` documents the rig as client-only (not in selfhost zip).
- Docs: `Specifications/Scripting_API.md` `11 (M4 avatars: components, replication, state machine, Luau/WASM API, events, safety/authoring, Studio).

### Decisions
- Qt build fix: `LuauSandbox` member `signals` collided with Qt's `signals` macro; renamed to `signal_states` (both legacy and Qt builds green).
- `crumblt-core` links `OpenGL::GL` PUBLIC so the renderer and tests resolve GL entry points.
- Asset validation keys by (asset, recorded hash) so every avatar's hash is checked; package copying dedupes by logical asset path. Upload rejects missing/unsafe paths, non-skinned rigs and hash mismatches before any network call.
- Avatar preview pins in Studio use runtime-only `AvatarPreviewState`; `avatar play` sets the animator override + preview pin and dirties the project; `avatar stop` clears the override and resets preview to Idle; `avatar bones` toggles the overlay without dirtying.
- No backups were needed in M4 (no destructive/irreversible actions).

### Files
- New: `src/core/include/crumblt/core/avatar_animation.hpp`, `avatar_render.hpp`; `src/core/src/avatar_animation.cpp`, `avatar_render.cpp`.
- Modified: `src/core/CMakeLists.txt`; core ECS/snapshot (`ecs/components.hpp`, `ecs/snapshot.hpp`, `snapshot.cpp`, `snapshot_binary.cpp`, `snapshot_parse.cpp`, `snapshot_write.*`, `room_schema.cpp`); scripting (`luau_sandbox.*`, `wasm_host_abi.*`, `wasm_sandbox.*`, `client_script_runtime.hpp`); `src/server/src/main.cpp`, `server_peer.hpp`; `src/client/src/client_session.cpp`, `client_world.cpp`; Studio (`studio_types.hpp`, `studio_scene.*`, `studio_play.*`, `studio_play.cpp`, `studio_ui.cpp`, `studio_qt_panels.cpp`, `studio_qt_viewport.cpp`, `studio_qt_window.*`, `studio_console.cpp`, `studio_publish.*`, `studio_headless.cpp`, `main.cpp`); `package_release.ps1`, `package_selfhost.ps1`; `tests/tests.cpp`; docs.

### Tests run / results
- Legacy build (MinGW/Ninja Release, `build/`): all targets (core, tests, server, client, studio-legacy, supervisor, launchers) build and link cleanly (only pre-existing shader_gl/shadow_gl cast warnings).
- Qt build (`build/qt/`): `crumblt-studio` and `crumblt-client` build and link cleanly.
- `build\tests\crumblt-tests.exe` from repo root: `all tests passed`, 0 FAIL in stdout and 0 FAIL in stderr. New blocks: 10a state machine (thresholds, rate scaling, fades, one-shots, override precedence), 10b snapshot JSON+binary round-trip/legacy strip/room schema, 10c delta capture/merge/remove; 11a Luau avatar scripting (methods, component fields, rate limit, missing-clip warnings, events, capability denial, client ownership), 11b WASM avatar ABI + capability trap, 11c event names/payload/runtime events, 11d model safety (hash/asset errors, malformed GLB corpus, vertex-limit rejection, legacy snapshot capsule fallback, defaults), 11e skinning benchmark.
- `ctest --test-dir build`: 1/1 passed.
- Studio `crumblt-studio.exe --headless`: full run completes with `[Studio] Headless verification complete.`; `[Studio] Avatar console/packaging: commands=ok, package/upload=ok (pkg=1 mismatch=1 upload=1)` (avatar clips/info/play/stop/bones, unique names, room package files + manifest sha256, mismatched-hash rejection, `upload_room_json` local rejection). `scripts/script_manifest.json` unchanged (SHA-256 `291493DA...F76700`).
- Not rerun: client gravity self-test, tunnel/handshake/limits scripts (no transport/auth changes in M4; M7 regression).

### Metrics (M4)
- CPU skinning benchmark: 16 avatars x 60 frames, avg ~4.4 ms/frame, max ~5.2-8.7 ms/frame, 9,457 vertices/avatar (headless reference; Color pass has a 4 ms budget and falls back/stops updating beyond 64 live skinned avatars).
- Avatar script rate limit: 10 calls/s per entity (fixed 1 s window). One-shot queue cap 8. Event/log limits unchanged (64 log lines/s).
- Snapshot wire: JSON + binary kinds 4/5/6 (legacy 1-3 read unchanged); avatar fields gated by `avatar_anim_v1`.

### Open issues
- Pre-existing Wasmtime `--run-self-tests` panic (deferred to M7).
- Rig license/provenance unverified - confirm before public release or replace the rig.
- Avatar rendering/interaction visuals were verified by build + headless self-tests and the CPU skin benchmark; interactive GL frames (client/Studio window) were not manually inspected in this run - verify visually when launching client/Studio.
- Task.md B11 clip-duration claim still inaccurate (actual durations from M3 docs).

## M5 GUI core + renderer + input (done; remaining full-A8 polish noted below)

### Shipped (stage 1: core — 8d06655)
- `crumblt::gui` core in `src/core/include/crumblt/core/gui.hpp` + `src/core/src/gui.cpp` (no GL dependencies):
  - UI document/model: `GuiClass` enum (PlayerGui, StarterGui, ScreenGui, Frame, ScrollingFrame, CanvasGroup, ViewportFrame, TextLabel, TextButton, TextBox, ImageLabel, ImageButton, UIListLayout, UIGridLayout, UIPadding, UIAspectRatioConstraint, UISizeConstraint, UIScale), ~90 properties in a shared master table (`gui_property_id`/`gui_property_name_by_id`), typed `GuiValue` (Bool/Number/String/UDim/UDim2/Vector2/Color3), stable enum ints.
  - Validation/normalisation: non-finite values rejected `ERR_NON_FINITE`; enums range-checked `ERR_RANGE`; FontSize clamped ≤256 (>0); transparency/colour clamped [0,1]; UDim scale ±1000 / offset ±1e6; Vector2 ±1e6; per-element and total text caps (`ERR_TEXT_TOTAL`); image path whitelist (no URL scheme, no traversal, no leading slash, charset `[A-Za-z0-9_./-]`, ≤512 bytes → `ERR_INVALID_IMAGE`); per-ScreenGui distinct image asset cap (`ERR_LIMIT`); text sanitised (C0/C1 stripped, invalid UTF-8 → '?', truncated to max text bytes with truncated flag).
  - Parenting rules: ScreenGui only under root (PlayerGui/StarterGui), elements under ScreenGui/elements, layout modifiers under elements only; roots protected (`ERR_PROTECTED`); cycle/depth/limits checks; `destroy_owned_by` removes owned subtrees and returns removed node count; ids never reused (`next_id` persisted).
  - Layout engine: base virtual 1600×900 scaled uniformly `min(w/1600,h/900)*clamp(ui_scale,0.25,8)` and letterboxed/centred; deterministic pre-order entries; UDim2 Position/Size, AnchorPoint, PivotOffset + rotation hit-test (clockwise about absolute pivot); ScreenGui `ScreenPadding`; ClipsDescendants nested clip rects; `MouseFilter` (Stop/Pass/Ignore); draw order stable-sorted by DisplayOrder, ZIndex, pre-order index; negative sizes clamp to 0, >100% sizes allowed, huge offsets clamp to ±1e6; `UIPadding`; `UISizeConstraint` (MaxSize wins when MinSize > MaxSize); `UIAspectRatioConstraint` (FitWithinMaxSize / ScaleWithParentSize + DominantAxis); `UIScale` compounding; text `AutomaticSize` (X/Y/XY); `UIListLayout` (vertical/horizontal, Padding, alignment relative to container, SortOrder LayoutOrder/Name/Index, Wraps, LayoutOrder); `UIGridLayout` (CellSize/CellPadding, FillDirection, alignment, SortOrder, MaxEntries); `ScrollingFrame` (CanvasSize, AutomaticCanvasSize stored, CanvasPosition clamped to content extent, children shifted by -canvas); container `AutomaticSize` post-pass.
  - Text helpers: `sanitize_gui_text`, `utf8_codepoints`, `truncate_text_graphemes`, `measure_text_size` (deterministic 0.55em ASCII / 1.0em non-ASCII advance, 1.2em line height × LineHeight, word-aware wrap), `parse_hex_color`, `parse_gui_color_name`, `parse_rich_text` (`<b>/<i>/<u>/<color=#hex|name>/<br/>/<font=…>`; strict rejects malformed/unclosed/unmatched, non-strict keeps literal + first error; '<' followed by whitespace is literal text).
  - `GuiRuntime`: 4096-event bounded queue (oldest dropped, `dropped_events()`), tick stamping; pointer move hover transitions (mouse_left/mouse_entered); pointer_down/up → mouse_down/mouse_up + activated for TextButton/ImageButton only when released on same node+button and Interactable; wheel → nearest enabled ScrollingFrame ancestor, canvas move clamped, canvas_position_changed + scroll; TextBox focus (click or focus_node), key_char/key_backspace/key_text (sanitised, single-line strips newlines, TextEditable respected, max bytes), key_submit (text_submitted + focus_lost), key_escape, ClearTextOnFocus, placeholder/selection state stored; viewport clamp [1,16384].
  - JSON serialization: `{"version":1,"next_id":N,"root_class":…,"root":{id,class,owner_script?,props,children}}`, typed by schema, deterministic (sorted object keys, exact float round-trip), validation on load, caps via `GuiLimits` (defaults 2000 elements, depth 32, 4096 text bytes/element, 64 KiB total text, 64 image assets, 32 ScreenGuis, 256 per-script elements, 2 MiB document).
- Tests 12a–12g in `tests/tests.cpp` (schema/properties/validation, parenting/ownership, limits/adversarial, text/rich-text, layout/hit-test/clip/z-order/list/grid/padding/constraints/scale/autosize/deep nesting, runtime events/focus/typing/scrolling/queue/viewport, JSON round-trip/error cases).

### Shipped (stage 2: scripting host — ca56587)
- `crumblt::gui::GuiScriptHost` in `src/core/include/crumblt/core/gui_script.hpp` + `src/core/src/gui_script.cpp`: per-script scripting facade over `GuiRuntime`.
  - Opaque i32 handles `(generation << 12) | slot` (12 slot bits, slot 0 reserved, generation increments on release), per-host introspective `node_of`; stale/cross-host handles `ERR_INVALID_HANDLE`; `GuiScriptError` enum + `gui_script_error_name`/`gui_script_error_from_string` with `ERR_*` strings.
  - Return convention: handle-returning `> 0` / `-code`; ops `0` / `-code`; counts/children `>= 0` / `-code`.
  - APIs: `root_handle`, `create`, `destroy`, `clone`, `set_parent`, `intern_node`, typed `set_*`/`get_*` (value/number/bool/int/string/color/vec2/udim/udim2), `class_name`, `child_count`, `child`, `find_child`, `parent_handle`, `connect`/`disconnect`, `capture_focus`/`release_focus`/`is_focused`, `tween_value`/`tween_number`/`tween_color`, `advance(dt)`, `deliver_event`, `pop_event`, `begin_tick`, `forget_node`, `bind`, `set_limits`.
  - Ownership: writes/destroy/clone/tween require `node.owner_script == owner_script` (nonzero, non-root); root `ERR_PROTECTED`; reads allowed with `gui_read` on any valid handle.
  - Capabilities `gui_create/gui_read/gui_write/gui_events/gui_focus/gui_tween` (nullptr set = all allowed); per-tick limits copied from document limits at `bind` (`mutations_per_script_per_tick`, `events_per_script_per_tick`, `max_listeners_per_script`, `max_tweens_per_script` → `ERR_RATE_LIMIT`/`ERR_LIMIT`); event queue capped (1024 pending, `dropped_events()`); `set_value` emits `property_changed`; tweens only Number/Color3/Vector2/UDim/UDim2, replace per (node, prop), 0-duration immediate; destroy cleans handles/listeners/tweens for subtree.
- Tests 12h in `tests/tests.cpp` (handles/creation/props/queries/ownership/stale handles, clone, caps, limits, focus, cleanup).

### Shipped (stage 3: WASM GUI ABI — 04d9fab)
- `env.gui_*` imports in `src/core/src/wasm_sandbox.cpp` + `src/core/src/wasm_host_abi.cpp`, backed by a per-guest `GuiScriptHost` exposed on `HostContext::gui_runtime`/`gui_host`.
  - `WasmSandbox::bind_gui(runtime, owner_script)` / `unbind_gui()` / `pump_gui(tick, dt)` (begin_tick + advance + drain runtime events → host `deliver_event`); `cleanup()` unbinds. All imports are bound unconditionally; an unbound guest gets `-ERR_INVALID_STATE` from handle operations while `gui_abi_version()` still answers.
  - Imports (i32 results except `gui_get_f32`): `gui_abi_version`, `gui_class_id`, `gui_prop_id`, `gui_root`, `gui_create`, `gui_destroy`, `gui_clone`, `gui_set_parent`, `gui_set_{f32,i32,bool,color,vec2,udim2,string}`, `gui_get_{f32,i32,bool,color,vec2,udim2,string,class_name}`, `gui_get_child_count`, `gui_get_child`, `gui_find_child`, `gui_get_parent`, `gui_connect_event`, `gui_disconnect_event`, `gui_capture_focus`, `gui_release_focus`, `gui_is_focused`, `gui_tween_{f32,color,udim2}`, `gui_poll_event`.
  - Errors are negative `-GuiScriptError` results (not traps); malformed ptr/len → `-ERR_INVALID_ARG`. `gui_poll_event(ptr, cap)` pops one pending event and writes JSON `{handle,name,button,x,y,scroll_delta,text,property,tick}`, returning bytes written (0 = empty queue) or `-ERR_LIMIT` when it does not fit the buffer.
  - New core helper `gui_property_id_any(name)` (class-agnostic property lookup used by the ABI).
- Tests 13a in `tests/tests.cpp` (WAT fixture: class/property ids, root/create/set_parent, set/get of all value types, child queries, connect/disconnect, poll_event JSON, invalid/bogus property and stale-handle errors, capability-denied host, unbound guest, host-level event delivery + pump).

### Shipped (stage 4: Luau GUI API — d97ce53)
- Luau GUI API in `src/core/src/luau_sandbox.cpp` (+ GUI fields/declarations in `luau_sandbox.hpp`, GUI enum types in `luau_stdlib.cpp`):
  - `Instance.new` for all GUI classes: PlayerGui/StarterGui return the bound root (class must match); ScreenGui defaults to the root parent; other classes require a GUI parent as arg 2; unbound sandboxes raise "Instance.new: GUI is not available".
  - GUI instance tables (cached per host handle under `node_refs["gui:<handle>"]`, raw `__crumblt_gui` / `__crumblt_gui_handle` / `__attributes`): `ClassName`, `Parent` (get/set GUI instance), typed property get/set through `gui_property_kind`; enum properties surface as `Enum.<Type>.<Item>` and only accept the matching enum type; unknown property → `ERR_UNKNOWN_PROPERTY`; value conversion accepts Color3/Vector2/UDim/UDim2 tables or userdata and EnumItems.
  - Signals: `Activated`, `MouseEnter`, `MouseLeave`, `MouseButton1Down`, `MouseButton1Up`, `Focused`, `FocusLost`, `TextChanged`, `TextSubmitted`, `Scrolled`, `SelectionChanged`, `CanvasPositionChanged`, `Destroying`, `Changed` (property_changed) with `Connect`/`Once`/`Disconnect`; one host connection per (handle, event), listener cap = `max_listeners_per_script` (counts `gui:` listeners); listener exceptions are isolated and reported as output lines (remaining listeners still run). Dispatch args: mouse_down/up → button, text_changed/submitted → text, scroll → delta, property_changed → property name. `GetPropertyChangedSignal(prop)` fires only for that property.
  - Methods: `Destroy` (ownership-checked, fires `destroying` on the live subtree, calls host destroy, drops handles/listeners/tweens/cached refs), `IsA` (exact class + GuiObject/GuiBase2d/UILayout), `FindFirstChild(name[, recursive])`, `GetChildren`, `GetDescendants`, `Clone`, `SetAttribute`/`GetAttribute` (raw Lua values stored on the instance table; nil removes; non-finite numbers/functions/threads rejected; requires ownership + gui_write), `GetPropertyChangedSignal`, `CaptureFocus`/`ReleaseFocus`/`IsFocused` (TextBox only), `GetFullName`.
  - `Players.LocalPlayer.PlayerGui` and `WaitForChild("PlayerGui")` resolve to the bound GUI root; `gui.get_player_gui()` convenience global.
  - `TweenService:Create(guiInstance, TweenInfo, goals)` → GUI Tween object (`Play`/`Pause`/`Cancel`/`Destroy`, `Completed` signal, `PlaybackState` = Idle/Playing/Paused/Completed/Cancelled); goals are validated/normalised through a scratch document copy (Bool/Number/Color3/Vector2/UDim/UDim2 only, non-empty table); active cap `max_tweens_per_script`; driven by `pump_gui` off the sandbox clock and shared easing math; property writes go through the host (mutation budget applies).
  - `LuauSandbox::bind_gui(runtime, owner_script)` / `unbind_gui()` / `pump_gui(tick, dt)`; `cleanup()` unbinds; GUI listener state, tweens and node refs are dropped on unbind.
- Tests 13b in `tests/tests.cpp` (creation/properties/enums/methods/attributes/clone/PlayerGui, signals + runtime pointer/focus/typing/text/property events + Once/Disconnect/listener isolation/Destroying/stale handles, TweenService interpolation/Completed/Cancel/validation, cross-script ownership errors, read-only capability denial, unbound sandbox).

### Shipped (stage 5a: room UI helpers + schema — a1917e5)
- `src/core/src/gui.cpp` + `src/core/include/crumblt/core/gui.hpp`: `gui_clone_subtree(src, src_id, dst, dst_parent, owner_script, error)` (recursive subtree clone with fresh ids, 0 owner for editor copies) and `gui_apply_starter_gui(starter, dst, respawn, error)` (removes owner_script==0 ScreenGui clones, copies StarterGui ScreenGuis into PlayerGui; respawn=true only clones ResetOnSpawn=true).
- Room document/schema: top-level optional `"ui"` = `{"version":1,"document":{...GuiDocument JSON...}}`; `room_schema.cpp` validates the optional `ui` section; old rooms without `ui` load unchanged. Tests 12i (room ui round-trip, schema validation/rejection, PlayerGui apply/respawn, clone subtree/limits).

### Shipped (stage 5b: room publish/serve/sync + PlayerGui binding — a1bdf04)
- Room package/serialization: `serialize_room_json` / `write_room_package` accept optional `const GuiDocument* ui`; server publishes StarterGui in the room package; old clients ignore the new section.
- Server: `ui_sync` message on channel 0 after `join_accepted` to clients that advertised `gui_v1` (handshake echo; non-opted-in sessions never receive GUI wire data or mask bits).
- Client: `apply_room_ui`, `respawn_player_gui`, `gui_runtime()`, `has_starter_gui()`; tick drains GUI events and fans them out to every bound client script via `pump_gui_events`; script failure path calls `destroy_owned_by`; stop cleans up runtime/PlayerGui.

### Shipped (stage 6a: 2D GUI renderer — 634dac6)
- `src/core/include/crumblt/core/gui_render.hpp` + `src/core/src/gui_render.cpp` (GL painter only; display-list builder is GL-free and unit-testable):
  - Embedded CC0 3x5 bitmap font + atlas + white cell; `gui_font_atlas_index`/glyph lookup; `build_gui_display_list(runtime, options)` emits `GuiPrimitive`s (Rect, RoundedRect, Border, Glyph, TextRule, Image, gradient) honouring layout order, clip rects/scissor, rotation/pivot, transparency, rich-text runs, TextBox caret at text end when focused, ImageLabel/ImageButton whitelisted assets and ScaleType, ImageColor3/tint.
  - `count_gui_draw_calls(list)` estimates batched GL draw calls; `GuiRenderer` (`set_asset_root`, `draw`, `draw_in_rect`, `draw_runtime`, `draw_runtime_in_rect`, `release`) batches into one vertex buffer + texture atlas + separate image textures, scissor clipping per clip rect, cached/missing image counters; `draw_in_rect`/`draw_runtime_in_rect` use `glViewport(offset_x, target_height - offset_y - height, width, height)` and offset scissor for viewport sub-rects.
  - Golden display list: `tests/golden/gui_display_list_basic.json` (regenerate with `CRUMBLT_UPDATE_GUI_GOLDEN=1`).
- Tests 14a: font atlas/rich text/glyph counts, display list ordering/clip/scroll/rounded/text/image/TextBox caret, draw-call count, golden compare, perf fixture 500 elements + 50 texts (display list avg ~0.29–0.46 ms, 1350 primitives, 1 draw call vs ≤2 ms/≤64 targets). Manual/visual checklist: `docs/gui-renderer-checklist.md`.

### Shipped (stage 6b: client input routing + legacy/Qt client draw — db93dd6, b46a8d2)
- `GuiRuntime::focus_next_text_box(forward)` (Tab/Shift+Tab traversal); `LuauSandbox::pump_gui_events(tick, dt)` multi-script fan-out; `WorldRuntime` GUI pointer/keyboard/wheel API.
- Legacy SDL client + Qt client route pointer/wheel/keyboard to the GUI runtime after host overlays; Play Mode in Studio/SDL accepts GUI input; existing Session/chat/join overlays remain above ScreenGui.
- Tests 14b (multi-script GUI event fanout, Tab traversal, TextBox typing/submit/escape, SDL-style input API, failure cleanup) + test fixes.

### Shipped (stage 7a: Studio M5 GUI console/Play integration — da13d4f)
- `studio_play.cpp`: `serialize_starter_gui`, `apply_starter_gui_json`, `reset_starter_gui`, `invalidate_gui_preview`, `ensure_gui_preview_runtime`, `sync_play_gui`, `play_set_gui_view`, `play_gui_keyboard_captured`, `play_gui_pointer_move/down/up/wheel`, `play_gui_char/backspace/submit/escape/tab_focus`, `gui_resolve_path` (skips root names StarterGui/PlayerGui/game/players/localplayer, supports `#id`/numeric), `gui_node_path` (dotted root-first, fallback class name).
- Renderer sub-rect overloads wired in the Studio 3D scene after post-process: Play draws live PlayerGui, edit mode draws Preview PlayerGui built from StarterGui.
- Console `gui tree [player] [--json]`, `gui inspect <path>`, `gui dump`, `gui click <player> <path>`, `gui type <player> <path> <text>`, `gui validate`; edit-mode click/type mirror into StarterGui; validation prints `StarterGui OK (...)` / `PlayerGui OK (...)` / `validation failed.`.
- `ProjectState` `starter_gui`, `gui_preview_runtime`, `gui_preview_dirty`, `gui_revision`, `gui_selected_node`; sidecar `<room>.ui.json` save/load/new reset via `studio_project.cpp`; `room package` and Qt publish pass `ui`; Play sync merges six `gui_*` caps for validation and client scripts, and calls `sync_play_gui` before `ClientScriptRuntime::sync` so top-level PlayerGui lookups resolve.
- `validate_script_file` (Luau) now validates GUI scripts against a scratch `GuiRuntime` seeded from `project->starter_gui` with `local_user_entity_id=1` and `sandbox.bind_gui`; `WaitForChild` added to GUI proxy methods.
- Headless GUI block passes (`[Studio] GUI console/Play: commands=ok, play=ok (...)`), manifest hash unchanged.

### Shipped (stage 7b: Qt Studio GUI Editor dock + guides + Play input — 4c9dfd1)
- `studio_qt_window.hpp/.cpp`, `studio_qt_panels.cpp`: GUI Editor dock (tabified with Inspector) — insert palette (ScreenGui/Frame/TextLabel/TextButton/TextBox/ImageLabel/ImageButton/ScrollingFrame/CanvasGroup/ViewportFrame/UIListLayout/UIGridLayout/UIPadding/UIAspectRatioConstraint/UISizeConstraint/UIScale); StarterGui tree with class/id/script-owned markers, drag-to-reparent (cycle/owner checks), Del/Dup/Copy/Paste/Up/Down/Undo/Redo (50-deep snapshot stack), clipboard subtree paste; property inspector grouped (Transform/Appearance/Text/Image/Behavior/Layout) with Bool checkbox, Number spin/Enum combo, Color3 hex + picker, String editors (Text/PlaceholderText multi-line, Image path + file picker, others line edit), Vector2, UDim, UDim2 four-field grid, overridden gold labels, per-property reset-to-default; script-owned nodes read-only.
- Device preset combo (16:9 1600x900, 4:3 1200x900, phone portrait 900x1600, 1080p, 1440p) + Guides toggle stored on `ProjectState` (`gui_device_w/h`, `gui_show_guides`).
- `render_scene_3d` edit overlay: device aspect frame (blue), 5% safe-area guide (green), selected element outline + anchor cross (gold) mapped from StarterGui to Preview PlayerGui.
- Qt viewport Play input routing: pointer down/move/up (device-pixel coords, buttons 1/2/3) and wheel → `play_gui_pointer_*`; cursor pointing hand over interactive GUI; keys: Esc releases capture, Tab/Shift+Tab focus traversal, Backspace, Enter submit, printable text via `play_gui_char` when TextBox captured, otherwise keys still feed character movement.

### Decisions (M5 core)
- `set_parent` checks cycles before parent-kind rules (so reparenting a ScreenGui under its own descendant reports `ERR_CYCLE`).
- ScreenGui counts as a GUI element toward `max_elements`; the root does not.
- `destroy_owned_by(script)` returns the number of nodes removed (whole subtrees).
- `GuiDocument::from_json` uses the target document's limits (caller can lower `max_document_bytes`).
- `from_json` on missing/invalid `version` reports `ERR_UNSUPPORTED_VERSION`.
- `UISizeConstraint` with MinSize > MaxSize clamps to MaxSize (deterministic upper bound).
- `UIListLayout` cross-axis alignment is relative to the container (per column/row when Wraps is on).
- Rich text: '<' followed by whitespace is treated as literal text (not a tag).
- Deterministic text metrics use a built-in metric heuristic instead of font glyph metrics so layout is identical headless and on every platform.

### Decisions (M5 renderer / integration / Studio)
- Font: embedded CC0 3x5 bitmap font + atlas (no external TTF/decoder dependency); redistributable notice included in `legal/`/source header. Layout text metrics remain the deterministic 0.55em/1.0em heuristic so headless layout is identical everywhere.
- Renderer is GL-only; display-list building/clipping/text/layout are GL-free and covered headlessly. Scissor clipping per clip rect; primitive batching gives 1 draw call for the 500-element/50-text perf fixture.
- Edit-mode preview runtime is a PlayerGui built from `project.starter_gui`; editing in the GUI dock always writes StarterGui, and `gui inspect/click/type` report `PlayerGui.<...>` paths even in edit mode.
- Play client scripts get the six `gui_*` caps injected when `session.script_capabilities` is non-empty; `sync_play_gui` runs before `ClientScriptRuntime::sync` so top-level `PlayerGui` lookups work. `script validate` seeds a scratch GuiRuntime from StarterGui and binds `gui_*` caps for validation.
- `gui_resolve_path` skips root names `StarterGui`/`PlayerGui`/`game`/`players`/`localplayer`/`starterplayer`/`coregui` and accepts `#id` or numeric segments.
- Qt Play input uses device-pixel coordinates (position × `devicePixelRatioF`) to match the render viewport; button ids 1=left, 2=right, 3=middle. Host overlays remain above ScreenGui; TextBox capture suppresses movement-key inserts while captured.
- Qt GUI dock edits are snapshot-based undo/redo (50 entries) and mark the project dirty via `markDirty`.

### Verification (M5 final)
- **Build:** legacy `build` (Ninja Release MinGW) targets `crumblt-tests`, `crumblt-studio-legacy` link clean; Qt build (`build/qt`, Qt 6.12.1/MinGW) targets `crumblt-studio` and `crumblt-client` link clean (only pre-existing warnings).
- **crumblt-tests:** full suite green — 0 `FAIL line` in stdout/stderr, stdout ends `all tests passed`; `ctest --test-dir build --output-on-failure` 1/1 passed. Covers tests 12a–12i, 13a, 13b, 14a, 14b.
- **Perf fixture:** 500 elements + 50 texts, display list avg ~0.29–0.46 ms (target ≤ 2 ms), 1350 primitives, 1 draw call (target ≤ 64).
- **Golden:** `tests/golden/gui_display_list_basic.json` compared in 14a; regenerate with `CRUMBLT_UPDATE_GUI_GOLDEN=1`.
- **Studio headless:** no `FAIL` lines, `[Studio] Headless verification complete.`; GUI line `[Studio] GUI console/Play: commands=ok, play=ok (apply=1 bad=1 validate=1 tree=1 inspect=1 dump=1 tree_json=1 type=1 type_persist=1 click=1 image=1 script_validate=1 | play_started=1 play_tree=1 click=1 type=1 hot=1 stop=1).`; `scripts/script_manifest.json` SHA256 unchanged (`291493DA9E01A5F4AA08E7DD161F2D233F1D758C068CB8C9661F1392CEF76700`).
- **Renderer manual checklist:** `docs/gui-renderer-checklist.md` (automated items ticked; visual inspection of Qt client, legacy SDL client and Studio Play still pending — no windowed run in this headless environment).
- **Not rerun since pre-M5:** client gravity self-test, tunnel/handshake/limits scripts (scheduled with M7 regression or when launching GUI builds).

### Remaining M5 follow-ups / known gaps (full A8 polish)
- Visual/manual inspection of the 2D renderer and guide overlay in a real window (Qt client, legacy SDL client, Studio Play/edit preview); see `docs/gui-renderer-checklist.md`.
- Renderer gaps vs A3/A4 wording: TextBox caret has no blink timer, no selection highlight and no IME preedit/drag-selection rendering; rounded corners are a 4-band quad approximation and borders do not follow rounded corners; scrollbars are not drawn; rich-text bold/italic/underline are approximations (second pass/skew/rule); no TrueType font atlas.
- Full A8 visual editor gaps: viewport drag-move, handle-resize, snapping guides, multi-select, align/distribute, layout reorder via drag in the viewport, insertion of BillboardGui/SurfaceGui (world-space GUI is M6); Explorer uses text markers rather than type icons; palette adds nodes into StarterGui tree only.
- Room GUI replication is a full `ui_sync` snapshot on join/update; server→client script-driven GUI mutations via remotes/host API remain capability-gated and are covered by core/host APIs rather than a dedicated Studio remote path.
- Caret/selection: `GuiRuntime` has no caret-index/selection model; the renderer draws a caret at the end of the text when focused (no blink). Placeholder text is rendered at half alpha when `Text` is empty.

### Open issues / notes (M5)
- Test files must `#undef near` / avoid identifiers `near`/`far` because Windows headers define them as empty macros (caused compile failures in the first M5 test build).
- Windows headers define `near`/`far` as empty macros; tests and new headers must avoid those identifiers.
- `import`/hot reload of script-owned GUI cleans owned subtrees via `destroy_owned_by`; verify flicker-free recreation visually during Play reload.
- Pre-existing Wasmtime `--run-self-tests` panic still deferred to M7.

## Sub-agent assignments
- M0: 3 read-only scouts (scripting/capabilities, avatar/assets/render, build/tests/GUI-input) completed; implementation done by lead (≤4 concurrent rule respected).
- M1: lead implemented stage 1 (clock, WASM parity, raycast, stdlib/JSON/RNG/task scheduler) + all tests; stage-2 sub-agent (implement signals/bindables/TweenService/services/WaitForChild/child events on the 4 Luau files) completed; lead integrated, built, tested and documented. M2 scout report already completed (server/client/studio transport touchpoints).
- M2: lead implemented core remotes runtime, snapshot ClassTag replication, Luau/WASM remote APIs, host transport wiring (server, client, Studio Play) and tests 8a–8i using the earlier M2 scout report; no new sub-agents spawned (≤4 concurrent rule respected).
- M3: lead implemented the loader, skinning/animation math, asset import/hash/cache, rig copy, notices and tests 9a–9i; no new sub-agents spawned (≤4 concurrent rule respected).
- M4: lead implemented ECS/snapshot/replication, state machine, renderer, Luau+WASM avatar APIs, client/Studio/Play integration, Studio inspector/console/package helpers, packaging scripts and tests 10-11; no new sub-agents spawned (<=4 concurrent rule respected).
- M5+: to be assigned per milestone (disjoint file ownership, scouts → implementation → QA → docs/release).

## Commits
- M0: 7672c1d Scripting API foundations: capability table, manifest v1, ABI v2, error taxonomy, structured logs, limits.
- M1: 4502326 deterministic script clock, shared-world raycast, WASM parity imports; da08907 tests for shared-world raycast and WASM clock/JSON/raycast imports; 53f9a59 Luau stdlib (Vector/CFrame/Color3/UDim/Enum/JSON/RNG), task scheduler, clock, raycast; 059c37a M1 stage 2: signals, bindables, TweenService, services, WaitForChild/child events, rate limit, tests and docs.
- M2: 85cd005 remote/event hardening: typed RemoteEvent/RemoteFunction RPC with payload validation, rate limits, WASM/Luau APIs, transport wiring, tests and API docs; c6e3fd2 docs: Task_Progress M2 section + Spike_Findings §23.
- M3: 7b975d9 animated avatar loader/core math: skinned GLB/glTF loader, skinning/animation sampling, asset hash/import/dedupe, model cache, rig asset + notices, tests 9a–9i; 868ec20 docs: Task_Progress M3 section + Spike_Findings §24 + Scripting API §10.

- M4: dce72ed avatar rendering/replication/state machine/scripting + tests 10-11; bf9efce Studio avatar inspector/Play/console/room package; d6f02a7 packaging rig hash verify/stage; 69865a2 docs: Task_Progress M4 + Spike_Findings section 25 + Scripting API section 11.
- M6: 9f279af world-space GUI (BillboardGui/SurfaceGui model, props, canvas/layout, FBO renderer refactor + draw_world, Luau enums/sandbox, client/Studio passes, Qt palette/inspector/Adornee picker, console validation, tests 15a–15d); docs commit follows (see git log).
- M5: 8d06655 GUI core (document/model, property table + validation, layout engine, rotation-aware hit testing, runtime event/focus/scroll, deterministic JSON) + tests 12a–12g; ca56587 GUI scripting host (opaque generation handles, ownership, capabilities, per-tick limits, listeners/events, focus, tweens) + tests 12h; 04d9fab WASM env.gui_* ABI (opaque handles, props, queries, events, focus, tweens) + HostContext/WasmSandbox GUI binding + tests 13a; d97ce53 Luau GUI API (Instance.new, properties/enums, signals, focus, TweenService, PlayerGui) + tests 13b; 1a5cab7 docs stages 3–4 (Scripting_API §12); a1917e5 room ui helpers/schema + tests 12i; a1bdf04 room publish/serve/ui_sync + PlayerGui binding (gui_v1); 634dac6 2D GUI renderer + golden + tests 14a + perf; db93dd6 client GUI input routing/drawing, Tab focus, multi-script event fanout; b46a8d2 tests 14b + test fixes; da13d4f Studio GUI console/Play/preview/validation + renderer sub-rect offsets + headless GUI tests; 4c9dfd1 Qt Studio GUI Editor dock, preview guides, Play GUI input routing.

## Open issues / blockers
- Pre-existing: crumblt-server --run-self-tests Wasmtime panic (confirmed pre-existing; M7).
- M3: rig provenance/license unverified (confirm before public release or replace `avatar_animated_v3.glb`).
- M5: windowed visual inspection of GUI renderer/guide overlay still pending; full A8 visual-editor polish and TextBox caret/selection/IME gaps tracked in the M5 follow-ups section.
- M6: windowed visual inspection of world-space FBO path pending; world GUI input/hit-testing, FBO caching and LightInfluence lighting are follow-ups (see M6 section).
- M5: client gravity self-test, tunnel/handshake/limits scripts not rerun since pre-M5 (M7 regression).

## M6 GUI world-space + Studio editor (done)

### Shipped
- Core model (`gui.hpp`/`gui.cpp`): `GuiClass::BillboardGui` (19) and `SurfaceGui` (20) appended after `UIScale`; `gui_class_is_world()`; world classes allowed only as direct PlayerGui/StarterGui children; elements + layout modifiers allowed under them; nested world GUI / world-under-element rejected on create, set_parent, JSON load and validate; world count has its own counter against `max_screen_guis` (`ERR_LIMIT: maximum world GUI count exceeded`); image-limit walk stops at world containers; `gui_apply_starter_gui` clones/removes/keeps world containers under the same ResetOnSpawn/owner rules; `gui_room_ui_embed`/`gui_room_ui_from_json` carry them unchanged (no schema change).
- World properties: `Adornee` (256 B), `AdorneeBone` (128 B), `AlwaysOnTop`, `MaxDistance` (>=0, default 1000, 0 unlimited, clamp 1e6), `LightInfluence` (0..1), `StudsOffset` + `ExtentsOffsetWorldSpace` (Vector2, Billboard), `Face` (0..5, Surface), `SizingMode` (0..1, Surface), `PixelsPerStud` (>0, 1..256, Surface); `Enabled`/`ResetOnSpawn`/`DisplayOrder` on world classes; class-specific defaults: Billboard `Size` `{0,256}x{0,128}`, Surface `CanvasSize` `{0,400}x{0,300}`. `Face`/`SizingMode` round to nearest enum and reject out-of-range.
- Layout/sizing: `compute_world_layout(doc, world_id, cw, ch)` (scale 1, no letterbox, world root entry always emitted with `is_world_gui=true`, children only when `Enabled`, container always clips); `gui_world_canvas_size` (Billboard scale vs 256x128 + px offsets; Surface FixedSize scale vs 1024 + px offsets, or face studs * PixelsPerStud; clamp 1..4096).
- Renderer (`gui_render.hpp`/`.cpp`): display-list builder refactored so Screen and world paths share the layout->primitives code; `build_world_gui_display_list` (no runtime hover/focus/caret state); `GuiWorldEntity`/`GuiWorldCamera`/`GuiWorldStats`; `GuiRenderer::draw_world` renders each enabled world GUI with a resolved adornee into its own RGBA FBO (premultiplied blend, FBO dims clamped to 2048) then maps it to camera-facing billboard quads (canvas_px/64 studs; StudsOffset along camera right/up; ExtentsOffsetWorldSpace as world XZ) or adornee face quads (face frame normal/right/up, +0.002 stud offset, extents from box size); MaxDistance culling with linear fade over the last 10% (Billboard `AlwaysOnTop` skips culling/fade; `MaxDistance=0` = unlimited for both); normal quads depth-tested back-to-front, `AlwaysOnTop` after with depth test off ordered by DisplayOrder; GL state (attributes, matrices, FBO binding, viewport) saved/restored. FBO entry points are loaded at runtime under `_WIN32`; non-Windows `draw_world` returns 0.
- Adornee anchoring: `Name`, `#id` / numeric id, optional `Name:Bone` or `AdorneeBone`; entity transforms are capsule centres; `Head` ≈ +0.35*avatar_height, torso/root at the transform, other bones ignored; avatar box `{0.8sx, 2sy, 0.8sz}`, collider boxes `half_extents*2*abs(scale)` (collider centre ignored), others `abs(scale)`.
- Luau: `Enum.Face` + `Enum.SizingMode` globals; sandbox enum metadata added for both (enum-typed assignment validation/round-trip); `IsA("GuiBase2d")`/`IsA("LayerCollector")` include world classes, `IsA("GuiObject")` is false; `Instance.new("BillboardGui"/"SurfaceGui")` defaults to the PlayerGui root when parentless.
- Client (`client_world.cpp`): world GUI pass before `draw_post_process`, entities built from snapshot Transform/BoxCollider/Avatar, camera basis from pos/target/fov. Studio (`studio_play.cpp`): `render_scene_3d` world pass before post-process using the Play client's PlayerGui document (Play) or `project->starter_gui` (edit); batches counted in `g_last_draw_calls`.
- Studio Qt dock: palette inserts BillboardGui/SurfaceGui at the StarterGui root; inspector world group with Face/SizingMode combos, Adornee line edit + entity picker menu (unique `Name`, else `#id`), AdorneeBone field.
- Console: `gui validate` warns on missing Adornee, empty canvas (<2 px on a 1x1 stud face) and depth > 16; OK line now includes `N world GUI(s)`; `gui tree/inspect/dump` already enumerate world nodes.
- Tests 15a–15d: class names/ids/parenting/reparent rules, property defaults/validation/truncation, independent ScreenGui vs world count limits, world layout/clipping/disabled, canvas sizing/clamping, display list node ids/clipping/glyphs, JSON round-trip + tampered nesting rejection, room `ui` embed/parse/strip, StarterGui apply + respawn + script-owned survival, Luau script (enums, defaults, properties, error paths) with document assertions.
- Docs: `Specifications/Scripting_API.md` §13 (classes, properties, canvas/face conventions, Adornee anchoring, pipeline/limitations, Luau nameplate + surface sign examples, Studio), `Spike_Findings.md` §31, `docs/gui-renderer-checklist.md` M6 section.

### Decisions (M6)
- World classes appended after UIScale (ids 19/20) so old numeric ids are stable; property masks `A_World`, `A_Billboard`, `A_Surface` (bits 14–16).
- World containers can hold elements/layout modifiers but are not GuiObjects/elements and are never hit-tested.
- World GUIs are display-only in M6 (no canvas input/hit-testing); documented.
- No FBO caching yet (re-rendered per frame); `LightInfluence` is stored/clamped only. Both are listed as follow-ups.
- Canvas pixels: Billboard 64 px per stud; Surface FixedSize scale basis 1024; PixelsPerStud uses adornee face stud extents.
- Entity transforms treated as capsule centres for the bone approximation; collider centre ignored.
- `AlwaysOnTop` ordering by ascending DisplayOrder (creation order tie-break); MaxDistance fade over the last 10%.
- `draw_world` is Windows-only (runtime FBO proc loading); other platforms return 0 without drawing.

### Files
- `src/core/include/crumblt/core/gui.hpp`, `src/core/src/gui.cpp` — model, props, canvas/layout helpers.
- `src/core/include/crumblt/core/gui_render.hpp`, `src/core/src/gui_render.cpp` — display-list refactor, world FBO pass.
- `src/core/src/luau_stdlib.cpp`, `src/core/src/luau_sandbox.cpp` — Enum.Face/SizingMode, sandbox enum metadata, IsA, Instance.new root default.
- `src/client/src/client_world.cpp`; `src/studio/src/studio_play.cpp`; `src/studio/src/studio_console.cpp`; `src/studio/src/studio_qt_panels.cpp`.
- `tests/tests.cpp` (blocks 15a–15d); docs listed above.

### Tests run / results (M6)
- **Build:** legacy `build` (`crumblt-core`, `crumblt-tests`, `crumblt-client-legacy`, `crumblt-studio-legacy`) link clean; Qt `build/qt` (`crumblt-studio`, `crumblt-client`) rebuilt after the viewport fix and link clean (only pre-existing warnings).
- **crumblt-tests:** full suite green — 0 `FAIL line` in stdout/stderr, stdout ends `all tests passed`; `ctest --test-dir build --output-on-failure` 1/1 passed. Covers existing blocks plus 15a–15d.
- **Studio `--headless`:** `[Studio] Headless verification complete.`; GUI line `[Studio] GUI console/Play: commands=ok, play=ok (apply=1 bad=1 validate=1 tree=1 inspect=1 dump=1 tree_json=1 type=1 type_persist=1 click=1 image=1 script_validate=1 | play_started=1 play_tree=1 click=1 type=1 hot=1 stop=1).`; `scripts/script_manifest.json` SHA256 unchanged (`291493DA9E01A5F4AA08E7DD161F2D233F1D758C068CB8C9661F1392CEF76700`).
- **Not run:** windowed/visual check of the FBO world path (headless environment); client gravity self-test, tunnel/handshake/limits scripts (M7 regression); no GL FBO unit test (requires a GL context; the CPU display-list/layout/canvas paths are covered headlessly).

### Follow-ups / known gaps (M6)
- World GUI input/hit testing and interaction (buttons/TextBoxes inside Billboard/Surface canvases) not implemented (display-only).
- FBO caching while unchanged (invalidate on property/asset change) not implemented; one FBO+texture create/delete per GUI per frame.
- `LightInfluence` does not modulate the canvas by scene lighting; AlwaysOnTop Billboards bypass depth/fade entirely.
- Visual inspection of billboard scale/orientation, all six SurfaceGui face orientations and depth/z-fighting in a real window still pending (`docs/gui-renderer-checklist.md`).
- Studio world-GUI authoring is palette + property/picker based; no viewport gizmo/manipulator for world containers.
- Non-Windows `draw_world` is a stub returning 0.

### Open issues / notes (M6)
- Headers/tests must avoid identifiers `near`/`far` (Windows macros).
- The Adornee picker chooses unique `Name`, else `#id`; bone selection is typed (`AdorneeBone` or `Name:Bone`).
- Pre-existing Wasmtime `--run-self-tests` panic still deferred to M7.

## M7 DataStore, generated API reference, benchmarks and soak (done)

### Shipped
- **Room-scoped DataStore** (`datastore.hpp`/`datastore.cpp`): standalone server keeps a JSON file `room_datastore.json` (`{"version":1,"namespaces":{...}}`) next to the room state file, loaded at startup (corrupt file logs a warning and starts empty), saved atomically on every successful mutation. Studio Play Mode attaches an in-memory store (Play never writes persistent room data); clients get no store. No room/snapshot/room-package schema changes.
- **Limits:** namespace 1..64 bytes, key 1..128 bytes, serialized value 64 KiB, 1 MiB per room, 1024 keys per namespace, 64 namespaces per room. Errors: `ERR_INVALID_ARG` (bad names/arguments/non-numeric increment), `ERR_LIMIT` (size/count caps), `ERR_SERIALIZE` (unencodable/corrupt values), `ERR_INVALID_STATE` (no store attached), `ERR_CAPABILITY capability denied: datastore`.
- **Capability `datastore`:** server-machine contexts only (Server, or Replicated/Module executed by the server, Editor on the server); dropped on client machines; opt-in (not in legacy v1.5.0 defaults or the untrusted baseline).
- **Luau `datastore` global:** `get(ns, key)`, `set(ns, key, value)`, `remove(ns, key)`, `increment(ns, key, delta)`, `list(ns)` (sorted keys), `bytes_used()`. JSON objects/arrays map to Luau tables `1..n`.
- **Generated docs:** `api_reference.hpp`/`api_reference.cpp` provide `api_entries()`, `render_api_reference()` and `render_capability_matrix()`, producing `docs/API_REFERENCE.md` and `docs/CAPABILITY_MATRIX.md`; test block 16b compares normalized generated output and fails when stale; regenerate with `CRUMBLT_UPDATE_API_DOCS=1`.
- **Benchmarks:** test block 16c is opt-in via `CRUMBLT_RUN_BENCHMARKS=1` (20 Luau sandboxes x 200 ticks, p50/p95 <= 8 ms); GUI display-list (500 elements + 50 labels) and avatar skinning fixtures always run. Recorded results in `docs/benchmarks.md`: 20-script average 0.054 ms / p50 0.044 ms / p95 0.125 ms / max 0.223 ms; GUI 0.31 ms / 1 draw call; skinning 4.33 ms/frame CPU reference.
- **Soak:** `run_soak_test.ps1` accepts `-RoomPath` and `-ManifestPath` and keeps avatars active in headless clients so a scripted room can be soaked; a full 30+ minute soak remains an operator step.
- **Docs:** `Specifications/Scripting_API.md` A15 14 (DataStore API, limits, persistence/wiring), `docs/migration-notes.md` (behaviour changes, compatibility gates, explicit M7 deferrals with rationale: audio scripting API, camera control, gamepad mapping, full ViewportFrame rendering, avatar attachments, WASM-side DataStore imports, marketplace/signing/WASM plugins).
- **Commits:** `74d8ce3` (DataStore core + server/Studio wiring + test 16a), `bb351ea` (generated API reference/matrix, migration notes, benchmarks, soak options, DataStore docs).

### Decisions (M7)
- DataStore is server-side file-backed; Studio Play uses an isolated in-memory store; value format is JSON with strict caps; increment is atomic; corrupt file starts empty rather than failing room start.
- Audio/camera/gamepad/ViewportFrame/avatar attachments/WASM DataStore were explicitly deferred instead of partially exposing capabilities that already exist in the table; rationale and isolation boundary documented in `docs/migration-notes.md`.
- The generated API reference covers the script-facing API (Luau + WASM env). The Studio plugin API (`studio`/`plugin` globals, widget tree, manifest) is documented in `docs/studio-plugins.md` (M8) and `Specifications/Scripting_API.md` A15 15; the capability matrix includes the eight Studio-only plugin capabilities.

### Files (M7)
- `src/core/include/crumblt/core/datastore.hpp`, `src/core/src/datastore.cpp`, `src/core/include/crumblt/core/api_reference.hpp`, `src/core/src/api_reference.cpp`; `src/core/src/luau_sandbox.cpp`, `luau_stdlib.cpp`, `src/core/include/crumblt/core/luau_stdlib.hpp`, `wasm_sandbox.hpp`, `src/core/CMakeLists.txt`; `src/server/src/main.cpp`, `src/studio/src/studio_play.cpp`; `tests/tests.cpp` (16a, 16b, 16c); `run_soak_test.ps1`; `Specifications/Scripting_API.md`; `docs/API_REFERENCE.md`, `docs/CAPABILITY_MATRIX.md`, `docs/benchmarks.md`, `docs/migration-notes.md`.

### Tests run / results (M7, final verification after M8)
- **Build:** legacy `build` targets (`crumblt-core`, `crumblt-tests`, `crumblt-server`, `crumblt-client-legacy`, `crumblt-studio-legacy`) and Qt `build/qt` targets (`crumblt-studio`, `crumblt-client`) link clean.
- **crumblt-tests:** exit 0, 0 `FAIL line`, stdout ends `all tests passed`; `ctest --test-dir build --output-on-failure`: 1/1 passed. Includes 16a DataStore (persist/reload/corrupt/limits/permissions), 16b generated-docs check, 17/17b M8 plugin tests.
- **Studio `--headless`:** `[Studio] Headless verification complete.`, GUI line counters unchanged (`apply=1 bad=1 ... hot=1 stop=1`), plugin line `[Studio] Plugins: ok (...)` all flags true, gravity self-test `[Client] Gravity self-test: fall=ok, land=ok, jump=ok, wall=ok, ceiling=ok, crate=ok, space_gravity=ok.`, manifest SHA256 `291493DA9E01A5F4AA08E7DD161F2D233F1D758C068CB8C9661F1392CEF76700` unchanged.
- **Benchmark (recorded):** `CRUMBLT_RUN_BENCHMARKS=1` run recorded in `docs/benchmarks.md` (20-script p95 0.125 ms <= 8 ms; GUI 0.31 ms/1 draw call; skinning 4.33 ms/frame CPU reference).
- **Not run / not verified:** Wasmtime `--run-self-tests` panic (pre-existing, unresolved/deferred); full 30+ min soak (operator step); tunnel/handshake/limits scripts (not present in the repo tree; no transport/auth changes in M7/M8); windowed visual checks (headless environment).

### Open issues / notes (M7-M8)
- Pre-existing: `crumblt-server --run-self-tests` Wasmtime panic (confirmed pre-existing before M7; not fixed).
- Rig provenance/license for `avatar_animated_v3.glb` still unverified (M3 carry-over).
- Tunnel/handshake/limits scripts and 30+ min soak are manual/operator steps.

## M8 Studio plugins (done)

### Shipped
- **Package and manifest (`studio_plugin_package.cpp`/`studio_plugin_package.hpp` via `studio_plugins.hpp`):** strict `plugin.json` (allowed keys `id`, `name`, `version`, `studio_api`, `entry`, `capabilities`, `deny`, `description`, `author`, `icon`, `limits`; id slug max 64; semver; `studio_api` must be `"1"`; entry `.luau`/`.lua`; icon PNG/SVG <= 512 KiB; description <= 1024; author <= 128; unknown keys/caps/limits rejected; limits clamped: instruction 1,000..10,000,000, memory 1..128 MiB, coroutines 1..256, log 0..1,000/s, warn 1..1,000 ms, limit 1..5,000 ms with limit >= warn).
- **Path/size rules:** relative forward-slash paths only, no `..`, no absolute/drive paths, max 240 bytes, no dot/hidden components, symlinks rejected, forbidden executables (`.exe`, `.dll`, `.bat`, `.cmd`, `.ps1`, `.sh`, `.com`, `.msi`, `.scr`, `.so`, `.dylib`), <= 2 MiB, <= 500 files.
- **Content hash and packaging:** SHA-256 over the canonical listing (sorted relative paths + NUL + decimal size + NUL + bytes + NUL); stored in install record `<scope_dir>/.records/<id>.json` (`{hash, version, dev}`) and re-checked on scan (mismatch -> `error`, plugin disabled). Deterministic stored-only ZIP writer (fixed DOS time 0/date 0x0021); extractor rejects deflated/encrypted/CRC-mismatched entries, traversal, duplicates, over-cap archives.
- **Capabilities/consent:** eight Studio-only capabilities added to the canonical table (`studio_ui`, `studio_scene_read`, `studio_scene_write`, `studio_project_write`, `studio_files_read`, `studio_files_write`, `studio_network`, `studio_clipboard`; new `kCtxStudio` mask, never room/server/client). No implicit grants; first enable requires consent; added capabilities unload the runtime and require re-consent; removed/unchanged caps keep grants; deny-wins; first denial logged once; denials use `ERR_CAPABILITY`. Scene read needs `studio_scene_read` (maps to hierarchy_read/scene_query/attributes/read_component/read_transform/identity/log); scene write needs `studio_scene_write` (maps to hierarchy_write/spawn_prop/set_transform/destroy_entity/clone_entity/write_component/call_scripts/instance_events only when Play is inactive).
- **PluginManager runtime (`studio_plugins.cpp`):** discovery in user (`<config_dir>/plugins`) and project (`<project>/plugins`) scopes; duplicate ids reported (`duplicate`); state/consent/settings persisted in `<config_dir>/plugin_state.json` keyed by scope + project-path hash for project plugins; enable/disable/reload/install/remove/package; staged zip install; dev directory copy; one Luau sandbox per plugin with the existing structured log tag `[plugin:<id>]`; hooks (`on_enable`, `on_disable`, `on_unload`, `on_room_open`, `on_room_close`, `on_play_start`, `on_play_stop`, `on_tick`) and signals (`RoomOpened`, `RoomClosed`, `SelectionChanged`, `PlayModeStarted`, `PlayModeStopped`); UI records (panels, toolbar, menus) auto-removed on unload; per-callback undo transaction with rollback on error plus explicit `BeginUndo`/`EndUndo` grouping (stack cap 256; ScriptAttributes not captured); Play blocks scene writes; budgets (instruction budget, wall-clock warn/limit, log rate, memory, coroutine cap); 5 uncaught errors within 60 s -> `quarantined` until re-enable/reload; dev hot reload with 300 ms debounce keeps the previous instance when the new source fails; failure restores old runtime and records `reload failed (previous instance kept): ...`.
- **Luau API (`studio_plugin_api.cpp`):** frozen `plugin` table (`Id`, `Name`, `Version`, `Description`, `Author`, `Scope`, `GetSetting`, `SetSetting`; settings persisted, 16 KiB serialized cap per plugin) and frozen `studio` table: `CreatePanel{title, dock, content, on_event}` -> handle (`Handle`, `Destroy`, `SetTitle`, `SetContent`, `Update(widget_id, props)`), `Toolbar:AddButton`, `Menus:AddItem`, `Selection:Get/Set/Connect/Once/Wait`, `GetService`/`GetRoot`, `Assets:List/Import`, `Notify`, `Log`, `Prompt`, `Confirm`, `GetTheme`, `HasCapability`, `HttpGet`, `CopyToClipboard`/`GetClipboard`, `PickFile`/`ReadFile`/`WriteFile`, `ReadProjectFile`/`WriteProjectFile`, `BeginUndo`/`EndUndo`; signals on both `studio.<Signal>` and `studio.Signals.<Signal>`. Widget tree nodes (`Panel`, `Row`, `Column`, `Label`, `Button`, `TextInput`, `TextArea`, `Checkbox`, `Slider`, `Dropdown`, `List`, `Separator`, `Spacer`) with caps 200 nodes / depth 16 / 128 KiB content / 16 KiB props; callback payload `{handle, widget, event, value}` (panel `on_event`: `{handle, event, value}`). Node semantics: `node.Name` is a read-only string; renames via `node:GetComponent("Name").Value`; id 0 is a valid entity (default Baseplate); plugin scene writes sync with selection/undo.
- **Qt Studio (`studio_qt_plugins.cpp`, `studio_qt_window.*`):** Plugins dock/menu, panel docks (`left`/`right`/`bottom`/`tabbed`/`floating`), declarative widget renderer with theme and accessible names, toolbar/menu contributions, install/remove/consent dialogs, drag-drop, prompt/confirm/file dialogs, clipboard, WinHTTP GET loaded at runtime (`winhttp.dll`; GET only, 10 s phase timeouts, 1 MiB response cap, no proxy, no Authorization/Cookie headers, no redirect following), console wiring, project reconfigure, Play/selection sync; `CRUMBLT_STUDIO_CONFIG_DIR` overrides the user config dir.
- **Legacy ImGui Studio (`studio_ui.cpp`, `main.cpp`):** Plugins list window (status, declared/granted caps, last error, Enable/Disable/Reload) with a note that panels/menus/toolbar only render in Qt Studio; same console commands; no panels.
- **Console (`studio_console.cpp`, `studio_types.hpp`):** `plugins list|ls|enable <id>|disable <id>|reload <id>|consent <id>|install <path> [--project]|package <dir> [out]|remove|uninstall <id> [--keep-settings]|undo|notifications|logs [id]`; errors prefixed `error:`; null-manager message in builds without plugin support.
- **Tests:** unit block 17 (manifest/path/executable validation, deterministic package hash/zip round-trip/extract, dev+zip install, consent/re-consent, all 8 capability APIs including hook stubs, picked vs unpicked files, project traversal rejection, asset import naming, console surfaces, widget/panel/toolbar/menu events, explicit + automatic undo grouping and undo restore, failing callback rollback, Play hooks/signals + blocked writes, selection/room signals, settings/consent persistence across managers, disable cancelling `task.wait`, read-only denial with no mutation, runaway instruction/time limit termination, 5-error quarantine, hot reload success/failure/recover/re-consent, remove cleanup) and block 17b (each `plugins/examples/<id>` validates; hello-panel greet, scene-stats refresh, batch-rename + one undo restore run end-to-end). `tests/tests.cpp` compiles against `__FILE__`-relative/fallback example paths.
- **Example plugins:** `plugins/examples/hello-panel/` (`studio_ui`), `plugins/examples/scene-stats/` (`studio_ui`, `studio_scene_read`), `plugins/examples/batch-rename/` (`studio_ui`, `studio_scene_read`, `studio_scene_write`) - each with `plugin.json`, `main.luau`, README; plus `plugins/examples/README.md`.
- **Headless Studio test (`studio_headless.cpp`):** 25-check plugin block passing: `scan=1 list=1 enable_blocked=1 consent=1 enable=1 running=1 entry=1 rename=1 notify_log=1 ui=1 reader=1 play_start=1 play_block=1 play_stop=1 sig_sel=1 room_open=1 room_close=1 unload=1 dev_install=1 hot=1 hot_reload=1 package=1 zip_install=1 zip_record=1 tamper=1 remove=1`.
- **Generated docs:** `docs/CAPABILITY_MATRIX.md` regenerated (40 capabilities incl. 8 Studio-only plugin caps, Studio context column) and passes the generated-doc check; `docs/API_REFERENCE.md` unchanged (script-facing API). `docs/studio-plugins.md` added (authoring, manifest reference, permissions/consent, limits, lifecycle/hot reload, full Luau + widget reference, packaging, host integration, testing, examples, limitations). `Specifications/Scripting_API.md` adds plugin capability row and A15 15; `README.md` Studio UI section documents the Plugins dock, console commands, legacy list-only note, config location, docs/examples links.
- **Commit:** `155c4f9` (core, Studio shells, tests, examples, regenerated matrix); docs update in the following commit.

### Decisions (M8)
- Plugin host lives in `crumblt::studio_plugins` in core so unit tests and both Studio shells share one implementation; Studio-only context bit keeps plugin capabilities impossible to grant to room scripts.
- Packages are stored-only ZIPs (deterministic, reproducible hash) rather than compressed; install-from-folder is a dev install (hot reload), install from zip is a release install.
- `node.Name` remains a read-only string (matching script API property rules); renaming goes through `GetComponent("Name").Value`; this is documented in `docs/studio-plugins.md` and used by the examples/tests.
- `HttpGet` is deliberately minimal: GET only, no redirect following, no custom headers/credentials, no proxy, 1 MiB response cap, 10 s timeouts; 3xx is an error (`ERR_NETWORK HTTP status ...`).
- Qt panel updates are whole-panel rebuilds from the stored tree (simple, deterministic); input values live in widget `value` props (examples write them back when updating a panel).
- Legacy ImGui Studio intentionally shows only plugin list + console management; no panel/menu/toolbar contributions there.
- API docs: plugin API reference is in `docs/studio-plugins.md` + Scripting_API A15 15; generated `API_REFERENCE.md` remains the script-facing lookup.

### Files (M8)
- New: `src/core/include/crumblt/core/studio_plugins.hpp`, `src/core/src/studio_plugin_package.cpp`, `src/core/src/studio_plugins.cpp`, `src/core/src/studio_plugin_api.cpp`, `src/studio/src/studio_qt_plugins.cpp`, `plugins/examples/**` (10 files), `docs/studio-plugins.md`.
- Modified: `src/core/CMakeLists.txt`, `capabilities.hpp/.cpp`, `luau_stdlib.hpp/.cpp`, `luau_sandbox.cpp`, `wasm_sandbox.hpp`, `api_reference.cpp`, `src/studio/CMakeLists.txt`, `src/studio/src/main.cpp`, `studio_console.cpp`, `studio_headless.cpp`, `studio_qt_window.hpp/.cpp`, `studio_types.hpp`, `studio_ui.cpp`, `tests/tests.cpp`, `docs/CAPABILITY_MATRIX.md`, `Specifications/Scripting_API.md`, `README.md`.

### Tests run / results (M8 final)
- **Build:** legacy `build` targets (`crumblt-core`, `crumblt-tests`, `crumblt-server`, `crumblt-client-legacy`, `crumblt-studio-legacy`) and Qt `build/qt` targets (`crumblt-studio`, `crumblt-client`) link clean.
- **crumblt-tests:** exit 0, 0 `FAIL line`, ends `all tests passed` (blocks 1..17b; expected plugin error log lines from intentional failure/quarantine/reload tests only). `ctest --test-dir build --output-on-failure`: 1/1 passed.
- **Studio `--headless` (legacy binary):** exit 0, `[Studio] Plugins: ok (...)` all 25 flags true, GUI line unchanged, `[Studio] Headless verification complete.`.
- **Gravity self-test:** `[Client] Gravity self-test: fall=ok, land=ok, jump=ok, wall=ok, ceiling=ok, crate=ok, space_gravity=ok.`
- **Manifest hash:** `scripts/script_manifest.json` SHA256 `291493DA9E01A5F4AA08E7DD161F2D233F1D758C068CB8C9661F1392CEF76700` unchanged.
- **Not run / not verified:** windowed Qt manual checklist (dock/undock/restore across restart, widget keyboard activation, consent dialog visuals, drag-drop, real WinHTTP request) because the environment is headless; WinHTTP path uses runtime-loaded winhttp.dll and is not exercised by unit tests (hook stub only); full 30+ min soak (operator step); Wasmtime `--run-self-tests` (pre-existing panic); tunnel/handshake/limits scripts (not present in repo; no transport/auth changes).

### Open issues / notes (M8)
- Qt plugin panel interactions and WinHTTP transport need a manual windowed verification pass.
- Scene undo snapshots exclude ScriptAttributes (existing WorldSnapshot behavior).
- WASM plugins, native plugin ABI, marketplace, signing and auto-update remain out of scope (versioned via `studio_api`).
- Backups: no destructive/irreversible operations were performed in M7 or M8; the existing `backups/20261230-225236/` backup was left untouched.

### Post-M8 bug fix: avatar classification + GUI Editor insert defaults
- **Avatar:** imported models whose asset path contains "avatar" (e.g. `assets/models/avatar_animated_v3/avatar_animated_v3.glb`) were treated as legacy avatar capsules by `studio_play.cpp`, `client_world.cpp`, `raytrace_gl.hpp` and the StudioPlayer headless check. Added `crumblt::avatar::is_legacy_avatar_capsule_asset` (matches only `avatar_capsule`) in `avatar_render.hpp/.cpp`, used at all four call sites; client/ray-trace `is_avatar` also include `has_appearance`. Imported models now render as static models; real Avatar/AvatarAppearance entities and legacy v1.5.0 capsule rooms unchanged.
- **GUI Editor:** `guiAddElement` seeds visible Size/Position and sample Text/PlaceholderText per element class instead of the model's zero Size, and shows a next-step status hint; dock starts with a how-to hint. README documents the ScreenGui -> element -> Properties workflow.
- **GUI viewport outline:** removed the device-aspect frame and safe-area guide rectangles from the edit-mode overlay; only the selected element's outline and anchor cross remain (Guides checkbox).
- **Files:** `src/core/include/crumblt/core/avatar_render.hpp`, `src/core/src/avatar_render.cpp`, `src/core/include/crumblt/core/raytrace_gl.hpp`, `src/studio/src/studio_play.cpp`, `src/studio/src/studio_headless.cpp`, `src/client/src/client_world.cpp`, `src/studio/src/studio_qt_panels.cpp`, `tests/tests.cpp`, `README.md`, `Task_Progress.md`, `Spike_Findings.md`.
- **Verification:** legacy and Qt targets link clean; `crumblt-tests` exit 0 ending `all tests passed` with 0 `FAIL line` (new block 11d2); `ctest` 1/1; Studio `--headless` exit 0 (`Linked player avatar: ok`, GUI line ok, Plugins ok, Headless verification complete); gravity self-test all ok. No destructive operations; no backups needed.


## Qt-only UI refactor (legacy Dear ImGui path removed)

- **Shipped**: Qt 6 Widgets is now the only UI build. Removed Dear ImGui
  (FetchContent, `imgui` target, `imgui_style.hpp`, `third_party/imguizmo`),
  the legacy Studio (`src/studio/src/main.cpp`, `studio_ui.cpp/.hpp`) and
  legacy Client (`src/client/src/main.cpp`, `join_menu.cpp/.hpp`; join structs
  moved to `join_types.hpp`). `CRUMBLT_UI_QT` option and all `-legacy`/
  forwarding branches are gone. CMake requires Qt 6.5+ (`find_package(Qt6 6.5
  REQUIRED COMPONENTS Widgets OpenGLWidgets OpenGL)`).
- **Native entry points**: `crumblt-studio` (`src/studio/src/main_qt.cpp`) owns
  `--headless`, `--capture-quality`, `--capture-rt`, `--duration`, `--frames`,
  `--aa`; `crumblt-client` (`src/client/src/main_qt.cpp`) owns `--headless`,
  `--capture-quality`, `--capture-rt`, `--self-test-gravity`, `--play-local`,
  `--studio`, `--latency-probe`, `--simulate-wasd`, `--duration`,
  `--max-packets`, `--drop-rate`, `--verbose-network`, plus the full
  token/bearer/upload/join paths. `client_world.cpp` `run_world_loop` is now
  the headless loop; the interactive client path is unchanged. Studio keeps a
  local `ImVec2` / `ImGuizmo` enum stub in `studio_types.hpp` for its scene
  data structures; ImGui headers and rendering are gone.
- **Packaging/CI/toolchain**: `package_release.ps1` requires the `build/qt`
  Studio and Client exes (no `-LegacyStudio`/`-LegacyClient`, no legacy exe in
  zips); `.github/workflows/build.yml` installs Qt 6 via `install-qt-action`;
  `cmake/toolchains/llvm-mingw-aarch64.cmake` no longer passes
  `-DCRUMBLT_UI_QT=OFF`.
- **Docs**: updated `README.md`, `Specifications/Crumblt_Platform_Architecture.md`,
  `docs/studio-plugins.md` and stale `studio_headless.cpp` comments.
- **Verification (Qt-only `build/qt`, Ninja + Qt 6.12.1 + MinGW 15.1)**:
  configure reports `Crumblt UI: Qt 6.12.1 Widgets`;
  `cmake --build build/qt --target crumblt-studio crumblt-client crumblt-tests -j 4`
  exit 0; `crumblt-tests` exit 0 with `all tests passed` (0 `FAIL line`);
  `ctest --test-dir build/qt --output-on-failure` 1/1 passed; Studio `--headless`
  exit 0 with Linked player avatar/GUI console/Plugins (25 flags)/Developer
  console/Headless verification complete; Client `--self-test-gravity` all ok;
  Client `--help` exit 0. Releases were not published.
- **Open / manual**: windowed visual inspection of the Qt Studio/Client (GL
  viewport, panels, plugin docks/dialogs) still needs a desktop GPU session;
  packaging script not executed (as requested, repo-only change).


## 2026-12-31 — Beginner-friendly Help, Scripting IDE, GUI wizard and plugin workflow

- Added non-modal `StudioHelpWindow` (`studio_qt_help.*`) reachable from the
  menu bar, F1 and every `?` button: topic sidebar, search, scrollable content,
  copyable snippets, `topic:` links and `action:` buttons that jump to panels.
  Topics cover getting started, scripting basics, capabilities, GUI creation and
  hierarchy, plugin creation/export/install, troubleshooting and shortcuts.
- Scripting IDE now uses `ScriptCodeEditor` (line numbers, Luau/WAT highlighting,
  auto-indent, bracket matching, error line highlight). Empty state offers
  New Script + Open Help; new scripts default to minimal Luau; Run / Reload and
  Stop are always visible; friendly feedback with line number and a
  "What does this mean?" link into the matching Help topic; pre-run checks block
  syntax errors and disallowed capabilities with a Help link.
- GUI dock: Create GUI 3-step wizard (Button/Label/Panel/HUD presets) builds a
  working hierarchy with friendly auto-names (`Button1`, `Panel1`), parent
  indicator, live software preview, "Test in Play Mode" button, empty state,
  and a friendly issue card for missing images / invalid parents with Fix and
  Open Help.
- Plugins dock: Create Plugin dialog (id/version validation, plain-language
  permission checkboxes, no-overwrite scaffold), live export checklist with
  plain-language items and "Show me" Help links, Validate and Export Plugin
  (writes `<dir>.crumblt-plugin`), non-modal export success screen with
  "Where do I install this?", plain-language consent and capability tooltips,
  and Plugins menu management actions.
- General UX: inspector empty state adds "Add Part" + Help; default Luau template
  is stubbed with short comments only; friendly error helper strips codes unless
  "Show developer details" is on.
- **Verification (Qt-only `build/qt`)**: build of `crumblt-studio`,
  `crumblt-client`, `crumblt-tests` exit 0; `crumblt-tests` exit 0
  `all tests passed` (0 `FAIL line`); `ctest` 1/1; Studio `--headless` exit 0
  with all expected verification lines; Client `--self-test-gravity` all ok and
  `--help` exit 0. Windowed visual inspection still pending a desktop session.

## 2026-12-31 - Blocky player model, Play Mode third-person camera, no insertable avatars

- Default player model switched to `assets/models/avatar/blocky_avatar.glb`
  (75,892 bytes, SHA-256 `9ddb4406135374b90974b3fbe7389d6bc1e570482ffb7e8b80128563c948e77e`,
  skinned 6 joints, 0 clips, rest pose) via `kDefaultAvatarModelAsset/Hash`;
  added `blocky_avatar.NOTICE.txt`. The legacy animated rig
  (`avatar_animated_v3.glb`) stays packaged and loadable for older rooms and
  explicit clip tests. `package_release.ps1` stages both rigs + notices and
  verifies both SHA-256 hashes.
- Removed the insertable-avatar UI: hierarchy `+ Avatar` button and context
  menu `Add Avatar` / `Add Dummy` are gone; the model is only the player avatar.
  Existing old-room avatar inspector/component support is unchanged.
- Avatar model draws in the standalone client and Studio (lit + shadow passes)
  are translated down by `kCapsuleHalfHeight` so feet-at-origin rigs stand on
  the ground under the capsule-center entity transform.
- Studio Play Mode now uses standalone-style third-person orbit: `camera.pos`
  remains the player capsule center and look direction, a derived view camera
  orbits 10 units behind the player, the local avatar is visible, Play starts
  with downward pitch (-0.45 rad) and editor yaw, and right-drag orbits while
  Play pointer events still reach PlayerGui.
- Tests/headless updated: default model loads 0 clips / 6 joints / rest pose and
  packages as blocky_avatar; clip/state-machine/scripting tests explicitly use
  the legacy rig. Headless package/hash/manifest checks now expect blocky.
- **Verification (Qt-only `build/qt`)**: `crumblt-studio`, `crumblt-client`,
  `crumblt-tests` build exit 0; `crumblt-tests` exit 0 `all tests passed`;
  `ctest` 1/1; Studio `--headless` exit 0 with `Linked player avatar: ok` and
  `Avatar console/packaging: commands=ok, package/upload=ok`; Client
  `--self-test-gravity` all ok and `--help` exit 0. Windowed visual
  inspection still needs a desktop session. Releases were not published.

### 2026-12-31 follow-up - Studio Play local avatar jitter

- Fixed the local player model snapping back and forth while moving in Studio
  Play Mode: snapshot apply wrote the authoritative/reconciled `camera.pos`
  into the local avatar entity (one frame per snapshot) while other frames drew
  the smoothed `play_render_pos`, producing a ~snapshot-rate oscillation.
  `servicePlayNetwork` now syncs the entity to `play_render_pos`,
  `render_scene_3d` draws the local avatar at `play_render_pos` when playing,
  and the Play orbit camera pivots on the same smoothed position. `camera.pos`
  remains the predicted/reconciled physics and network pivot.
- **Verification**: `crumblt-studio`, `crumblt-client`, `crumblt-tests` build
  exit 0; `crumblt-tests` all tests passed; `ctest` 1/1; Studio `--headless`
  exit 0 with Play interp smoothing, Play Mode local avatar, Linked player
  avatar and Avatar console/packaging all ok; Client `--self-test-gravity`
  all ok. Windowed visual check still pending a desktop session.
