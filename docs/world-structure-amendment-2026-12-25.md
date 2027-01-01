# World Structure Amendment — 2026-12-25

Dated amendment per Phased Plan v3.2 amendment protocol (appended, not edited into v3.1/v3.2).
Ratifies a Roblox-like service hierarchy. Structure locked before further Studio / Phase 2b feature work.

## 0. Root model
One Room = one Space (Arch §5.6 room-to-space mapping). Room root is structural, never serialized as an entity.
Services are singleton container entities directly under the Room root: visible in Studio hierarchy,
non-deletable, non-renameable spine, non-reparentable, no drag-out-of-root.

## 1. Services
| Service | Use | Replicated | Scripts |
|---|---|---|---|
| Workspace | physical/simulated world: props, colliders, avatars | to all recipients | Server ctx attached to entities |
| Lighting | environment settings singleton; NO children (v1) | settings to all | none |
| ServerScriptStorage | server modules (today's scripts/ autoload + script_manifest.json) | never | Server only |
| ServerStorage | server-only data/state | never | Server only |
| ReplicatedStorage | shared modules/data; template children have NO Transform until instantiated into Workspace | to all (data/code) | module runs in requirer's context; Replicated ctx = per-machine instance |
| PlayerStorage[<user_id>] | per-player, created on join under Room root | only recipient==uid | Client ctx |

Deferred (not silently dropped): StarterGui/StarterPack, Teams, SoundService, multi-space/portals — Phase 3.

## 2. Visibility predicate (single gate)
is_replicated(entity, recipient):
- Workspace -> all
- Lighting -> all (settings only; no child entities in v1; skybox/light = Workspace entity + Lighting setting)
- ReplicatedStorage -> all
- PlayerStorage[uid] -> recipient==uid only
- ServerScriptStorage, ServerStorage -> none
- Room root + service nodes themselves -> not serialized as entities; only their settings
- FUTURE services default to server-only (none) until explicitly added to the replicated table.
Used identically by late-join snapshot, delta capture, and supervisor public room view.
Regression: ServerScriptStorage/ServerStorage entity bytes never appear on the wire for any recipient.

## 3. Hierarchy
- parent_id on every entity. Parents-before-children topological order in snapshot arrays.
  children[] on parent rejected (duplicate truth).
- Deleting a parent deletes subtree, server-authoritative, children-before-parent depth-first.
- Names need not be unique among siblings; identity is entity ID; path lookup is convenience.
- Clients never reparent replicated/server-only content; cross-boundary moves are server-API only.
- Service spine: no delete button, no reparent, no drag-out-of-root in Studio.

## 4. Transform rules (leaf definition = option (a))
Structural rule: Transform allowed on (i) Folder/Model containers and (ii) entities with Mesh that are
NOT parented to another Mesh-bearing entity (true leaves). Mesh children of a Model carry local
Transforms relative to the model. Transform-less container passes parent world transform through.
In storage/UI/services: no Transform. (Breaks old Studio "Transform cannot be detached" — detach
allowed on containers; leaf props in Workspace retain Transform as before.)
Composition locked: world = parent.world ∘ (T·R·S), evaluated root-down (parent-first).
world_pos = parent_world * child_local. Scale composes multiplicatively; non-uniform ancestor scale
+ rotated child shears — documented known behavior; Studio warns on non-uniform scale on a parent
with rotated descendants (warning, not error; never blocks slice work).
Wire format: send LOCAL T/R/S + parent_id (delta-compact, preserves hierarchy semantics);
client composes world by walking tree on apply. Topological order makes this a linear pass,
also for late-join snapshot. Sending world transforms rejected (loses hierarchy/local edits).

## 5. Script contexts (§4.6) — placement validity matrix (schema-enforced in room_schema.cpp)
Required field Script.context (enum). Legacy absent -> Server + deprecation warning.
| Context | Allowed in | Forbidden |
|---|---|---|
| Server | ServerScriptStorage, ServerStorage, Workspace (attached), ReplicatedStorage (server-side module) | PlayerStorage |
| Client | PlayerStorage, ReplicatedStorage (client-side module) | Workspace, ServerStorage, ServerScriptStorage |
| Replicated | ReplicatedStorage only (one independent instance per machine) | Workspace, ServerStorage, ServerScriptStorage, PlayerStorage |
| Editor | Studio Play Mode only | any uploaded/shipped room JSON (schema rejects unless studio_only flag) |
No shared memory between Replicated instances. State sharing ONLY via networked variables /
server RPCs (the explicit bridge). Replicated may READ Workspace/Lighting clones, never write directly.
Schema failure = error with offending entity path, in the same pass as traversal/unknown-component checks.
A Script in a forbidden placement must never silently run server-side.

## 6. Script lifecycle / OnDetach
Deleting a script entity (directly or via subtree): tick stops, OnDetach/cleanup fires,
default despawns script-owned entities. Order: children before parent, depth-first.
Faulted/trapped script (fuel/OOM/quarantine): best-effort OnDetach cleanup; survivors are
orphaned-owned and removed on next load if persist_across_reload=false.
persist_across_reload=true means persist across RELOAD only, NOT across script deletion.
Deletion is an explicit creator action -> default despawn regardless. (persist_on_delete flag: deferred, only if ever needed.)

## 7. Avatars
Avatar entity spawned into Workspace on join, removed on leave/disconnect (NOT idle timeout).
Reserved IDs [100,499]; UGC from 500+. Avatar spawns/destroys are server-created only; scripts may
not spawn/destroy/own avatar entities. Identity usr_<fnv64> unchanged.
PlayerStorage[<user_id>] created on join as sibling under Room root; removed on leave/disconnect cleanup.

## 8. Room settings (Space -> Room root migration)
Room root owns for NEW rooms: name, gravity (Vec3), bounds_min/bounds_max (Vec3 AABB, world units),
max_occupants (uint32, default 64). Space component = read-only legacy alias for ONE version:
read if present, write root fields, deprecation warning once per load; then removed.
NOT room settings: idle_timeout (supervisor/server config, stays there), spawn_point (no field in v2;
today's name-contains-"spawn" entity lookup stays as-is — do not invent a spawn_point field).
Legacy v1 rooms: entities default into Workspace, Space fields read into root.

## 9. schema_version
Integer field; v1 = flat model, v2 = tree + services. Absent field reads as v1 (back-compat).
Client/server/supervisor reject unknown NEWER versions with unsupported_schema_version;
supervisor rejects at upload validation so a new client cannot upload v3 to an old supervisor.
Within-version additive: fields may be absent with defined defaults (parent_id absent = Workspace root child(0)).

## 10. Lighting defaults (locked to current renderer values)
ambient (0.14,0.15,0.17); key-light ambient (0.16,0.17,0.19); clear/sky unified to play value (0.12,0.15,0.22).
Fresh-room Studio and Client must render identically.

## 11. Build order + Phase 1 re-baseline
Slice 1: parent_id + service placement + schema_version + Space read-old/write-new + tree UI (services spine) + Transform-on-container detach rule.
Slice 2: is_replicated() in snapshot/delta/public view + negative wire-bytes test. SHIPS BEFORE slice 3.
Slice 3: scripts/ autoload + manifest -> ServerScriptStorage (compat preserved underneath).
Slice 4: Lighting singleton wired to renderers (defaults §10).
Slice 5: Script.context enum + matrix validation enfored in schema (execution stubbed).
After slices 1-2: re-baseline Phase 1 numbers (8-client CPU/RSS, cadence, tunnel latency) on v2 schema.
Do NOT start 2b prediction in the same window as structural migration.

Slice 1 acceptance: v2 JSON validates (unknown service rejected w/ path); v1 flat loads into Workspace w/ deprecation log;
Studio shows service spine non-deletable/non-reparentable, parenting + detach-on-container work;
2-level composition test (parent rot90 + child offset -> world pos verified);
snapshot v2 save/load/apply round-trip world transforms within epsilon, IDs+parent links preserved, topological order;
is_replicated unit test (SSS false for all, PlayerStorage owner-only, Workspace all);
ctest green, warning-clean, manifest hash unchanged by headless tests.

## 12. Admin token fail-closed fix (same pass)
POST /api/v1/admin/token: unparseable/non-object body -> 400; missing tier -> "user" (least privilege);
unknown tier -> 400. Never default to owner. Valid tiers: user|normal, tester, owner|admin.


## 13. Service naming (slice 3.5, 2026-12-25)
Canonical wire names remain `Workspace`, `Lighting`, `ServerScriptStorage`, `ServerStorage`, `ReplicatedStorage` (plus `PlayerStorage[<uid>]`). Crumblt-native display labels are UI-only: World, Atmosphere, ServerModules, ServerVault, Shared. `canonical_service_name()` maps display/legacy names to canonical on read (parse + schema + snapshot apply); writes always emit canonical. Locked: do not rename wire strings mid-phase.

## 14. Slice 3.5 Studio behavior
- Hierarchy: service-grouped tree (`parent_id`/placement), flat/v1 entities default to World root children.
- Play Mode only: script runtimes materialize as real `ServerScript_N` entities under ServerModules (mirrors server slice 3); edit mode shows "scripts defined in room JSON".
- Inspector: placement-aware (no Transform/Mesh/Avatar outside World; Atmosphere singleton note; server-only note).
- Moves/adds validate via `validate_service_placement` (amendment §4/§5 placement rows; Script.context enum execution is slice 5) and reject with the offending path - no silent fallback.
- Save/load round-trips `parent_id` + placement; `capture()` now includes non-Transform placed entities and emits topological (parents-first) order.


## 15. Slice 4 Lighting (2026-12-25)
- Storage: `RoomSettings.lighting_ambient/key_ambient/sky` with locked defaults (0.14,0.15,0.17) / (0.16,0.17,0.19) / (0.12,0.15,0.22); absent in JSON = defaults; deltas carry whole `room_settings`.
- Registry ctx mirror: `apply_to` seeds ctx, `capture()` reads ctx back (single source of truth traversal), so Studio inspector edits persist without a parallel field drifting.
- Renderers: Studio + Client parameterize ambient/key-ambient and use `lighting_sky` as clear color; pre-world login/menu clears unchanged.
- Studio: Atmosphere service row offers "Edit Atmosphere"; Inspector edits the singleton via ColorEdit3 x3, writes ctx + `project.dirty`; Lighting takes no children/entities (structural, not serialized).

## 16. Slice 5 Script.context (2026-12-25)
- `ScriptContext` enum (`Server`/`Client`/`Replicated`/`Editor`) + wire string `script.context`; absent = Server + one deprecation warning per load; unknown values rejected at parse and at upload schema.
- Matrix enforced in `validate_script_context_placement` (services.cpp): Server -> SSS/ServerStorage/Workspace/ReplicatedStorage, never PlayerStorage; Client -> PlayerStorage/ReplicatedStorage only; Replicated -> ReplicatedStorage only; Editor -> Studio Play only (studio_only), schema rejects in shipped room JSON (no SSS exemption for context).
- Wired into: snapshot parse/write (+ delta equality), room_schema upload validation, Studio `set_entity_service` moves (studio_only=true), console `attach script` (Server default).
- Execution stubbed: no runtime dispatch change; forbidden placements are schema-rejected and must never silently run server-side.

## 17. Open placement / cross-service reparenting (2026-12-26, user decision)

User direction: "Let's not block what goes where. some people pull off some pretty clever stuff with not having that limitation."

Relaxed:
- `validate_service_placement` now only rejects the Lighting singleton. Transform/Mesh/Avatar may live in any other service (Storage, ReplicatedStorage, PlayerStorage, ...). `service_allows_transform` = != Lighting.
- `validate_script_context_placement`: Server/Client/Replicated scripts may be stored in any non-Lighting service. Context selects where/when execution happens (still stubbed), not where a script may be stored.
- `set_entity_parent` cross-service block removed; child keeps its own service. Cycle and Lighting-children checks kept.
- Studio Inspector Transform/Mesh/Avatar sections no longer gated on Workspace.
- Upload schema (`room_schema.cpp`) follows the same rules; the old SSS placement exemption is gone because it is no longer needed.

Kept (hard safety lines):
- Lighting/Atmosphere remains a settings singleton: no entities, no children, no components. Values live on `RoomSettings`.
- Editor scripts never ship in room JSON (`studio_only=false` rejected at upload/parse). Editor in Studio moves is allowed.
- Unknown service names and unknown Script.context values still rejected with path.

Replication unchanged (this is the security gate, not placement):
- `is_replicated_entity` decides wire visibility by the child's own service: Workspace/Lighting/ReplicatedStorage -> all, `PlayerStorage[<uid>]` -> owner only, ServerScriptStorage/ServerStorage/future services -> none. Moving a Workspace prop into ServerStorage hides it from clients; moving it into ReplicatedStorage shows it. Parent closure still drops subtrees whose parent is not replicated to that recipient.

Bug fixed alongside: `is_replicated_entity` compared service to exact "PlayerStorage" instead of the `PlayerStorage[<uid>]` prefix, so owner-private entities were filtered for everyone including the owner. Now prefix-matched; ctest pins Alice sees her PlayerStorage (3 entities), Bob/anon do not.

Amends the placement/context rows of sections 5 and 13 (slice 5 matrix). Script.context execution remains stubbed.

## 18. ModuleScripts + Roblox-style require naming (2026-12-29)

- ModuleScript: `Script.is_module` + `EntityClass::ModuleScript`. Never auto-runs; only runs when `require`d by another Luau script. WASM modules stay non-require-able (`require` is Luau-only).
- `require(handle)` accepts: numeric entity id, module path/name string, `"id:<n>"`, or a `services.<Service>.<Name>` opaque handle. Resolution order: exact registered path -> exact module name -> service-qualified `<token>.<Name>` -> file stem -> `id:<n>`. Cache key is path -> name -> id; cyclic requires error; missing modules error with "not found".
- Service tokens (case-insensitive, via `resolve_service_token`): `sm`/`ServerModules`/`ServerScriptStorage`/`ServerScripts` -> ServerScriptStorage; `sv`/`ss`/`ServerVault`/`ServerStorage` -> ServerStorage; `shared`/`rs`/`rep`/`ReplicatedStorage` -> ReplicatedStorage; `world`/`ws`/`Workspace` -> Workspace; `atmosphere`/`lt`/`Lighting` -> Lighting.
- `services` global: proxy tables for ServerModules/ServerScriptStorage, ServerVault/ServerStorage, Shared/ReplicatedStorage, World/Workspace, Atmosphere/Lighting. Indexing returns an opaque userdata module handle (protected metatable `ModuleScript`) whose `__tostring` is `ModuleScript(Service.Name)`; `require` accepts it directly.
- Implicit exports: a module chunk runs in a fresh env whose `__index` is the host globals. If the chunk returns nothing (nil), the module env itself is the exports table, so top-level `function init() ... end` / globals become fields on the required table. An explicit non-nil return overrides the env. Module writes never leak into the requirer's globals.
- Module registry records each module's canonical service (server, Studio Play embedded server, client runtime snapshot), enabling service-qualified lookup everywhere.
- Studio Play Mode runs client-runnable scripts (Client/Replicated/Editor) and ModuleScripts from the local edit registry even when placed in server-only services; real clients still receive replicated services only. Modules/client scripts placed in ServerModules/ServerVault therefore work in Studio Play only; put shared modules and online client scripts in Shared (ReplicatedStorage) or World (Workspace).
- Compatibility fix: existing module files that relied on implicit no-return `true` now export their global table instead; explicit `return M` modules are unchanged.
- Client script print/warn/error output: `ClientScriptRuntime::Options::output_sink` relays lines to the host; Studio Play pushes them into the Developer Console queue (label `client:<ScriptName>`, shown as `[luau:client:<Name>] ...`). The real client prints to stdout only.
- Studio Script Editor warns (orange) when a ModuleScript or client-runnable script sits in a server-only service (ServerModules/ServerVault/PlayerStorage*), naming the client-replication limitation.

## 19. Scripting API v2 - Slice 1: context model + Luau scene object model (2026-12-29)

- `Script.context` accepts `server` | `client` | `replicated` | `module` (case-insensitive; legacy `Editor` kept for Studio Play). Canonical names `Server/Client/Replicated/Module/Editor`. `Module` and `is_module` normalize to each other on parse, wire and Studio entity creation. ModuleScripts never auto-run; placement stays open in any non-Lighting service.
- Capabilities: `hierarchy_read`, `hierarchy_write`, `call_scripts` added to defaults and the server manifest allowlist. Legacy manifests that declare none of the three object capabilities are migrated as granted; otherwise exact.
- Luau `services` global: handles for World/Workspace, Atmosphere/Lighting, ServerModules/ServerScriptStorage, ServerVault/ServerStorage, Shared/ReplicatedStorage (aliases resolve to the same node). Workspace/Lighting/ReplicatedStorage are always visible; `PlayerStorage[<uid>]` is visible on the server or when it matches the runtime's own player service; other services (ServerStorage, ServerScriptStorage, foreign PlayerStorage) exist only in server contexts and Studio Play. Hidden services are `nil` on real clients.
- Node handles (cached per name/id, opaque userdata with protected metatable `CrumbltNode`): `Name`, `ClassName`, `Parent`-style child lookup `node.Child`, component proxies `node.Light`, `node.Transform`, ...; methods `FindFirstChild(name, recursive?)`, `GetChildren`, `GetDescendants`, `IsA`, `GetFullName`, `GetAttribute`, `SetAttribute`, `GetComponent`, `CreateChild`, `Destroy`. Node properties are read-only (error); writes go through component tables or attributes. Lookups never throw on missing names; non-unique sibling names resolve to the first entity id.
- Components: Transform (Position/Scale/Rotation, requires `set_transform` + ownership for writes), Light, Mesh, Sun, PostEffect, Space, BoxCollider, UgcOwner (read-only); Script/Avatar read-only. Component tables are fresh per access and validate `hierarchy_write` + ownership for non-transform writes. `EntityClass` mapping: Light, Part (Mesh), Sun, PostEffect, Avatar, Script, ModuleScript, Folder/Model (runtime `ClassTag`), plain Entity.
- Attributes: number/string/bool/Vector3 on entity nodes, `nil` removes; service nodes reject `SetAttribute`. Runtime-only in this slice (persistence/network in Slice 3).
- `CreateChild(className, props)`: Part/Entity/Folder/Model/Light under a service or owned node, props Name/Mesh/Material/Position/Scale/Color/Visible/CastShadows/Intensity/Range/ConeAngle/Enabled; Lighting rejected; spawn limit and owned-id allocation reuse the sandbox policy.
- `Destroy`: requires strict ownership of the node and every descendant; services and unowned nodes error; clears the id map, owned list and node refs.
- `require`: accepts a number, string, node handle, `Service.Name` or `Service/Name` (e.g. `require('Shared.Config')`, `require(services.Shared.Config)`, `require(services.ServerModules.Hidden)`); hidden-service modules are rejected in client contexts; failures are logged and raised so `pcall` catches them. Module/replicated caches stay per runtime instance.
- Host wiring: server runtime, Studio Play server + client and the real client set `caller_context`, service visibility and `player_service` before sandbox init (the `services` table is built during init). Real client resolves its `PlayerStorage[<uid>]` from the local avatar entity in the snapshot.
- Studio headless Play e2e now also exercises the node model on the Play client (`services.World:FindFirstChild('PlayBox')`, Light intensity write, `SetAttribute`, require-by-node-handle).
- Deferred: direct script-to-script calls + `call_scripts` enforcement (Slice 2), script events bridge, attribute persistence/network and WASM `env.require`/`env.call_script` parity (Slice 3).

## 20. Scripting API v2 - Slice 2/3: direct calls, events bridge, WASM parity (2026-12-29)

Direct calls and context enforcement:
- Each Luau sandbox is bound to a shared `ScriptBridge` (`ScriptPeer` per entity: sandbox pointer, context, service, server-instance flag). `bind_bridge` / `unbind_bridge` run on load/unload; a failed reload restores the old sandbox's binding so peers are never left pointing at a dead sandbox.
- Node indexing of another script entity (`services.Shared.PlayShared.Marker`, `door.Open()`) resolves exported globals through the peer's export proxy. Exported writes (`HUD.RoundTime = Config.ROUND_TIME`) forward to the target sandbox; function calls reset the target instruction counter and run under `safe_pcall` so errors are catchable.
- Context rules follow section 5: server -> module/replicated (require or direct) and server -> server direct; client -> module (require from Shared), replicated (require from Shared) and client -> client direct; replicated -> module require, server direct on the server instance only, client direct on the client instance only; module -> module require and replicated require, never direct server/client.
- Forbidden calls raise `context_denied: <caller> cannot call <target>` (or `context_denied: <caller> cannot call module`); forbidden requires raise `require_denied: <caller> cannot require <target-context>`. Missing peers report `script peer is not loaded` and missing functions report `export '<fn>' not found on <ctx> script`. All are catchable with `pcall` and logged.
- `require` accepts a node handle, `"Shared.Config"`, `"Shared/Config"` or `services.Shared.LampController`; it returns the exported table/value and caches per (path, runtime instance). Non-module require is allowed only when the target is Replicated (client requiring from Shared) or Module; Server and Client scripts stay direct-only. Replicated server/client instances keep separate caches and globals.
- Export precedence fix: removed the legacy `Name.Value` component forwarding so a script export named `Value` resolves as an export instead of the Name component.

Events bridge:
- `services.Shared.Events` is a special hub node (`ev:hub`). `services.Shared.Events.<Name>` yields an opaque signal handle (metatable `CrumbltSignal`) with `:Connect(function(payload) ... end)`; `:Fire(name, payload)` is a node method (e.g. `services.ServerModules.RoundManager:Fire("RoundStarted", { round = 3 })`). Both require the `call_scripts` capability.
- `Fire` delivers locally to the firing sandbox and every bridge peer, then, when the firing sandbox is the server instance and `bridge.network_fire` is set, the host broadcasts a reliable JSON packet `{"type":"script_event","name":...,"payload":...}` on channel 0 (`enet_host_broadcast`).
- Standalone server and Studio Play embedded server install `network_fire`. Real client (`client_world.cpp`), Studio Play client (`studio_play.cpp` / `main.cpp`) and the headless Play pump parse `script_event` before `WorldSnapshot::from_json` and call `ClientScriptRuntime::dispatch_event`, which dispatches to each loaded Luau client sandbox.
- Known limit this revision: client `:Fire` is local-only (not relayed to the server); only server -> client events are networked. Payloads are JSON-compatible `ScriptValue` data (tables, numbers, strings, booleans).

WASM parity:
- New host ABI imports: `env.call_script(target_id: i32, fn_ptr: i32, fn_len: i32, args_ptr: i32, args_len: i32) -> i32` and `env.require(target_id: i32) -> i32`, returning 1 on success and 0 on failure. Host callbacks are `HostContext::call_script_host` / `require_script_host`; guest memory is read through the caller's exported memory (64 KB cap), JSON-encoded args (empty -> `null`).
- Both imports enforce the `call_scripts` capability (capability trap on denial). Server and Studio Play embedded server wire the callbacks through the same `script_bridge` and context rules as Luau. Targets are numeric entity IDs only; full path/object handles are deferred.
- Reload still clears module caches and dependents; destroying a script stops ticks and runs cleanup.

Tests: `tests/tests.cpp` covers the context matrix (including Module -> Replicated require), the client machine (direct client calls, Shared require proxy, denied server/Replicated requires), the events bridge with local + relayed delivery verifying payload and a spawned prop, and a WAT module exercising `env.call_script` / `env.require` argument marshalling and guest-memory return values. Studio headless Play e2e adds `PlayShared` (ReplicatedStorage), `PlayHud` (Client event listener) and `PlayServerOnly` (server direct call + Fire): `Play Mode ModuleScript/Client scripts: ok` with `events=1`, `local=4`, `errors=0`.

Deferred: attribute persistence/network (attributes remain runtime-only), client -> server event relay, and WASM path/object handles.
