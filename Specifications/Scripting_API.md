# Crumblt Scripting API

Server scripts are sandboxed programs that run on the room server (or in
Studio Play Mode's embedded server). Two runtimes are supported, and you
pick one per script:

| | WASM | Luau |
|---|---|---|
| File extension | `.wat` (text) or `.wasm` | `.luau` |
| Module format | WebAssembly module importing `env` | Plain Luau source defining globals |
| Execution | Server contexts, and Client/Replicated on the client machine (`ClientScriptRuntime`) | Server contexts, and Client/Replicated on the client machine (`ClientScriptRuntime`) |
| Host API | `env.*` imports (see §2) | `env.*` table (see §3) |
| Output | Structured host log via `env.log` | `print`/`warn`/`error` → Studio Developer Console + structured host log |

Both share the same lifecycle (§1), the same `env` host functions (§4),
the same capabilities (§5) and the same ownership rules (§6), because the
Luau runtime is bound 1:1 to the WASM host ABI. A script is selected by
its `Script.runtime` component (`"wasm"` or `"luau"`; default `"wasm"`),
or — for files dropped into `scripts/` — by extension. On the standalone
`crumblt-server`, files in `scripts/` are module storage only; they are
never autoloaded unless referenced by a room `Script` entity (or passed
explicitly with `--script`). In **Studio Play Mode**, entity `Script`
components are likewise the source of truth (file-backed or inline); an
inline entity copy that matches its saved file runs only once.

---

## 1. Lifecycle (shared)

Your script may export any subset of these. Missing exports are skipped.

| Export | WASM signature | Luau | Called |
|---|---|---|---|
| `init` | `(func (export "init"))` | `function init()` | Once, right after load |
| `on_tick` | `(func (export "on_tick"))` | `function on_tick(dt)` | Every server tick (20 Hz, `dt = 0.05`) |
| `on_user_enter` | `(func (export "on_user_enter") (param i32))` | `function on_user_enter(user_id)` | A user joins |
| `on_user_leave` | `(func (export "on_user_leave") (param i32))` | `function on_user_leave(user_id)` | A user leaves |
| `on_serialize` | `(func (export "on_serialize") (result i32 i32))` + exported `memory` | `function on_serialize()` returns a string/bytes blob | Before a hot reload, if the script is marked persistent in the manifest |
| `on_deserialize` | `(func (export "on_deserialize") (param i32 i32))` | `function on_deserialize(blob)` | Before `init` on reload, with the blob from `on_serialize` |
| `abi_version` | `(func (export "abi_version") (result i32))` (optional) | — | Checked once at load; must be in `1..2` or the script is rejected with `ERR_LOAD` |

Notes:

- In WASM, `on_tick` takes **no** arguments (track your own phase; the ABI
  has no dt). In Luau, `on_tick(dt)` receives seconds since the last tick.
- `on_serialize`/`on_deserialize` are only used for scripts whose manifest
  entry sets `persist_across_reload`. Non-persistent scripts have their
  spawned props despawned on reload instead. In WASM the blob lives in
  your exported `memory` and the export returns `(ptr, len)`; the host
  writes the blob back into memory before calling `on_deserialize`.
- A trap/error in any export is caught by the host, logged, and the script
  instance is unloaded (its owned props are despawned unless persistent).

---

## 2. WASM API

A module imports host functions from the `env` module, e.g.:

```wat
(module
  (import "env" "get_users"   (func $get_users   (result i32)))
  (import "env" "spawn_prop"  (func $spawn_prop  (param i32 f32 f32 f32) (result i32)))
  (import "env" "set_transform" (func $set_transform (param i32 f32 f32 f32)))
  (memory (export "memory") 1)

  (func (export "init") ...)
  (func (export "on_tick") ...)
)
```

Full working example: `scripts/demo_ugc.wat`.

Host imports (all under `env`):

| Import | Signature | Returns |
|---|---|---|
| `spawn_prop` | `(param i32 f32 f32 f32)` | New entity id (`i32`), or `0` at the spawn limit |
| `set_transform` | `(param i32 f32 f32 f32)` | — (position only; no rotation) |
| `get_local_user` | `(result i32)` | Current user entity id for this call (0 outside user callbacks) |
| `get_users` | `(result i32)` | Number of online users |
| `get_owned_count` | `(result i32)` | How many entities this script instance owns |
| `get_owned_entity` | `(param i32) (result i32)` | Owned entity id by index (sorted), or `0` out of range |
| `get_entity_x` / `_y` / `_z` | `(param i32) (result f32)` | Entity position component, or `0.0` if none |

| `log` | `(param i32 i32 i32)` (level, ptr, len) | – | Writes a UTF-8 message from linear memory to the structured host log |
| `api_version` | `(result i32)` | Host ABI version (currently `2`) |
| `clock_ms` | `(result i64)` | Elapsed host clock in whole milliseconds (deterministic runtime clock, see §8.3) |
| `clock_seconds` | `(result f64)` | Elapsed host clock in seconds (same clock as Luau `time()`) |
| `json_encode` | `(param i32 i32 i32 i32) (result i32)` (ptr, len, out_ptr, out_cap) | Validate UTF-8 JSON in linear memory and write compact canonical JSON; returns the byte count required, or `-1` if invalid/too large. Input/output capped at 64 KiB, nesting depth 32 |
| `json_decode` | same signature as `json_encode` | Same canonicalise/validate operation (JSON text in, canonical JSON out) |
| `raycast` | `(param i32 i32 f32 i32 i32) (result i32)` (origin_ptr, dir_ptr, max_distance, ignore_entity, out_ptr) | `1` on hit, `0` on miss/invalid. Writes 32 bytes at `out_ptr`: position xyz, normal xyz, distance (7 × f32), then hit entity id (i32 at offset 28). Requires capability `raycast`; max distance 1000 |
| `connect` | `(param i32 i32 i32) (result i32)` (name_ptr, name_len, kind) | Handle (entity id). `kind` 0 = RemoteEvent, 1 = RemoteFunction. Requires `remotes`. Names are 1..128 bytes. On the server, creates the entity under ReplicatedStorage (owned by the script) if it does not exist; on the client, resolves the replicated entity and traps `ERR_OWNERSHIP` if absent. A name that already exists with the other kind traps `ERR_INVALID_ARG` |
| `disconnect` | `(param i32) (result i32)` (handle) | `1` when a connected handle was removed, else `0`. Other remote calls on an unconnected handle trap `ERR_OWNERSHIP` |
| `fire` | `(param i32 i32 i32 i32 i32 i32 f32 i32) (result i32)` (handle, payload_ptr, payload_len, target_kind, target_id, center_ptr, radius, reliable) | `1` on success, else traps `ERR_*`. `target_kind`: 0 = server (client only), 1 = all clients, 2 = one client (`target_id`), 3 = clients in radius (`center_ptr` = 3×f32, radius finite and > 0, server only). `reliable` 0 = unreliable channel hint, non-zero = reliable |
| `invoke` | `(param i32 i32 i32 i32) (result i32)` (handle, payload_ptr, payload_len, target_id) | Correlation id (`cid`) of the pending invoke, or a trap on failure. Side-aware: clients invoke the server (`target_id` ignored), servers invoke the client `target_id`. Requires a RemoteFunction |
| `invoke_server` | `(param i32 i32 i32) (result i32)` (handle, payload_ptr, payload_len) | Client-only; returns the cid (traps `ERR_OWNERSHIP` on the server) |
| `invoke_client` | `(param i32 i32 i32 i32) (result i32)` (handle, payload_ptr, payload_len, target_id) | Server-only; returns the cid (traps `ERR_OWNERSHIP` on a client) |

Payloads in guest memory: `payload_ptr`/`payload_len` point at a JSON value
(4-byte-aligned data is recommended); length `0` means `null`; entries are
capped at the hard 64 KiB limit. Failure traps carry the stable error prefix
(`ERR_CAPABILITY`, `ERR_NOT_CONNECTED`, `ERR_INVALID_ARG`, `ERR_OWNERSHIP`,
`ERR_SERIALIZE`, `ERR_LIMIT_RATE`, `ERR_DISCONNECT`, ...).

M2 remote lifecycle exports (all optional, all-i32 signatures):

| Export | Signature | Notes |
|---|---|---|
| `on_remote_event` | `(i32 name_ptr, i32 name_len, i32 payload_ptr, i32 payload_len, i32 caller_id) -> ()` | Incoming RemoteEvent fired by the other side; `caller_id` is the server-side player id (0 when not applicable) |
| `on_remote_invoke` | `(i32 name_ptr, i32 name_len, i32 payload_ptr, i32 payload_len, i32 caller_id) -> (i32 result_ptr, i32 result_len)` | Incoming RemoteFunction invoke; the returned bytes must be valid JSON (`len == 0` means `null`); invalid JSON traps `ERR_SERIALIZE remote invoke result is not valid JSON` |
| `on_remote_result` | `(i32 cid, i32 ok, i32 result_ptr, i32 result_len) -> ()` | Result of an earlier `invoke*` call (`cid`); `ok` is 1 for success, 0 for error. The result JSON is written at guest offset `0` before the call (`len == 0` means `null`) |

`env.log` levels are `0=debug, 1=info, 2=warn, 3=error` (out-of-range
values clamp). Both runtimes emit the same log line shape:

```
[script:<name>/<context>] <level>: <message> (entity=<id> tick=<n>)
```

Lines are sanitized (control characters removed, newlines flattened,
truncated to 1 KiB) and rate-limited per script instance (default 64
lines/second; excess lines are dropped and summarized as
`N log line(s) dropped (rate limit 64/1000ms)` once the window rolls).

**ABI handshake (v2):** the host supports ABI versions 1..2
(`env.api_version()` returns 2 in WASM; `env.api_version` is 2 in Luau).
A module may export `abi_version() -> i32`; a missing export is treated
as v1, and a value outside 1..2 rejects the module with
`ERR_LOAD incompatible ABI version <v> (host supports 1..2)`. Unknown
imports or signature mismatches also fail at load with `ERR_LOAD`
instead of trapping later.

Limits: fuel per call (Wasmtime fuel, default granted per tick) and a
memory cap (default 16 MB, min 64 KB, max 256 MB) enforced by a Wasmtime
store limiter — exceeding either traps the call and unloads the script.
Manifest `limits` (§5) can lower/raise these within safe clamps.

---

## 3. Luau API

Luau scripts define plain globals for the lifecycle exports and call the
same host functions through the `env` table:

```luau
print("Crumblt Luau script started")

function init()
    print("hello from init")
end

function on_tick(dt)
    local id = env.spawn_prop(1, 3.5, 2.0, -1.0)  -- orange cube
    print("spawned", id)
end

function on_user_enter(user_id)
    warn("user joined:", user_id)
end
```

Full working example: `scripts/demo_ugc.luau`.

### Output: `print` / `warn` / `error`

- `print(...)` and `warn(...)` are sandboxed globals: arguments are joined
  with tabs, lines are sanitized and truncated to 1 KiB, rate-limited
  per script (default 64 lines/second), and emitted as the structured
  line `[script:<name>/<context>] <level>: <message> (entity=<id> tick=<n>)`
  to both the Studio Developer Console and the host log. `print` maps to
  debug/info, `warn` to warn.
- Calling `error("...")` (or any runtime/compile error) is trapped by the
  host and reported with the same structured shape at level `error` —
  your script stays loaded unless the entry-point call fails, in which
  case that call is aborted and logged.

### Capability introspection

The `env` table is read-only and exposes the script's effective grants:

```luau
env.api_version          -- 2
env.has_capability("spawn_prop")  -- boolean
env.can("spawn_prop")             -- alias of has_capability
env.list_capabilities()           -- array/table of granted capability names
```

`env.has_capability` only reports canonical capabilities; internal/full-trust
sandboxes (no capability set) treat all known capabilities as granted and
unknown names as denied.

### Optional rotation (Luau-only)

WASM has no rotation arguments. Luau accepts optional trailing Euler
rotation angles **in degrees** (`rx, ry, rz`):

```luau
env.spawn_prop(1, 0, 1, 0, 0, 45, 0)        -- spawned rotated 45° about Y
env.set_transform(id, 0, 2, 0, 90, 0, 0)    -- moved and rotated
```

Position-only calls behave identically to WASM.

### Sandbox

Luau runs with a capped allocator (default 16 MB per script) and a
per-call instruction budget (default 200,000). `io`, `os`, `package`,
`require`, `loadstring`, `dofile`, `getfenv`/`setfenv` and friends are
not available (they were never opened, and are nilled defensively);
standard library tables are read-only. Your globals table stays writable
so you can define `init`/`on_tick`/etc. and keep state in locals/upvalues.
Exceeding the budget or memory raises an error that aborts the current
call.

---

## 4. Host functions (`env.*`, shared)

| Function | WASM | Luau | Meaning |
|---|---|---|---|
| `spawn_prop` | `env.spawn_prop(i32, f32, f32, f32) -> i32` | `env.spawn_prop(prop_type, x, y, z [, rx, ry, rz]) -> id` | Spawn a prop owned by this script. Returns `0` at the spawn limit (256 per script). |
| `set_transform` | `env.set_transform(i32, f32, f32, f32)` | `env.set_transform(id, x, y, z [, rx, ry, rz])` | Move an entity (position, plus optional rotation in Luau). Ownership-checked (§6). |
| `get_local_user` | `-> i32` | `-> id` | Entity id of the user for the current callback (0 in `init`/`on_tick`). |
| `get_users` | `-> i32` | `-> count` | Number of online users. |
| `get_owned_count` | `-> i32` | `-> count` | Entities owned by this script instance. |
| `get_owned_entity` | `(i32) -> i32` | `(index) -> id` | Owned entity id by sorted index, or `0` if out of range. |
| `get_entity_x/y/z` | `(i32) -> f32` | `(id) -> number` | Read-only position component; `0` if the entity has no transform. |
| `raycast` | `env.raycast(origin_ptr, dir_ptr, max_distance, ignore_entity, out_ptr) -> i32` | `env.raycast(ox, oy, oz, dx, dy, dz [, max_distance]) -> hit \| nil` | Ray query against the shared Jolt world. Requires capability `raycast`. Luau hit is `{instance, position, normal, distance}`; `max_distance` defaults to 1000 and is clamped to 0..1000. Non-finite values raise an error. |

The M1 WASM parity imports (`clock_ms`, `clock_seconds`, `json_encode`, `json_decode`, `raycast`) are listed in §2; Luau exposes the same clock, JSON and raycast semantics via `time()`, `JSONEncode`/`JSONDecode` and `env.raycast`.

Prop types for `spawn_prop`:

| Type | Prop |
|---|---|
| `0` | Gold prop (`ugc_prop`) |
| `1` | Orange cube (`ugc_cube`) |
| `2` | Cyan orb (`ugc_orb`) |
| `3` | Purple pyramid (`ugc_pyramid`) |
| anything else | Gold prop (default) |

Spawned props get ids ≥ 500, a box collider, scale 0.8, and a mesh tint
by type. Non-finite coordinates (NaN/inf) are rejected.

---

## 5. Capabilities

Every `env.*` call is gated by a capability name. Denied calls fail the
call with `ERR_CAPABILITY capability denied: <cap>` (WASM trap / Luau
error); the first denial of a given capability is logged once per script
instance, and repeat denials stay quiet. Capabilities are checked in a
fixed order (deny-wins) and filtered by script context.

### Canonical capability table

| Capability | Guards / purpose | Allowed contexts |
|---|---|---|
| `spawn_prop` | `spawn_prop`, `get_owned_count`, `get_owned_entity` | any |
| `set_transform` | `set_transform` (ownership-scoped) | any |
| `destroy_entity` | destroy entities owned by this script instance | any |
| `identity` | `get_local_user`, `get_users` | any |
| `read_transform` | `get_entity_x/y/z` | any |
| `write_component` | write ECS components on owned entities | any |
| `read_component` | read ECS components | any |
| `scene_query` | query scene hierarchy and services | any |
| `log` | `env.log` output | any |
| `instance_events`, `attributes`, `hierarchy_read`, `hierarchy_write`, `call_scripts`, `clone_entity`, `module_require`, `raycast` | scene/object model, cross-script calls, cloning, modules, rays | any |
| `remotes` | `RemoteEvent`/`RemoteFunction` entities: `CreateChild` of those classes, Luau `Fire*`/`Invoke*` methods, WASM `connect`/`disconnect`/`fire`/`invoke*` | any |
| `avatar_read`, `avatar_write`, `avatar_animate`, `avatar_events` | avatar appearance, joint state and animation | any |
| `audio` | play/stop sounds | any |
| `gui_create`, `gui_read`, `gui_write`, `gui_events`, `gui_focus`, `gui_tween` | in-game GUI documents/elements/events | Client, Editor locally; Replicated/Module only on a client machine |
| `input` | user input state | Client, Editor locally; Replicated/Module only on a client machine |
| `camera` | local camera read/control | Client, Editor locally; Replicated/Module only on a client machine |
| `datastore` | room-scoped persistent key-value storage | Server, Editor locally; Replicated/Module only on a server machine |
| `studio_ui`, `studio_scene_read`, `studio_scene_write`, `studio_project_write`, `studio_files_read`, `studio_files_write`, `studio_network`, `studio_clipboard` | M8 Studio plugin host only: panels/menus/toolbar, scene access (undo-grouped), project assets/files, host HTTP GET, clipboard | Studio plugins only (never room/server/client scripts) |

The seven legacy defaults are `spawn_prop`, `set_transform`, `identity`,
`read_transform`, `hierarchy_read`, `hierarchy_write`, `call_scripts`.
Scripts marked `untrusted` start from a restrictive baseline instead:
`identity`, `log`, `read_transform`, `hierarchy_read`, `scene_query`,
`attributes`. `remotes` is opt-in: it is not part of either default set
and must be granted explicitly (the built-in `ClientScriptRuntime`
default options do include it).

### Manifest (`scripts/script_manifest.json`)

```json
{
  "version": 1,
  "capabilities": ["spawn_prop", "set_transform", "read_transform"],
  "deny": ["set_transform"],
  "scripts": {
    "scripts/main.luau": { "capabilities": ["spawn_prop", "read_transform"], "deny": ["spawn_prop"] },
    "scripts/guest.luau": { "untrusted": true },
    "scripts/helper.luau": { "deny": ["spawn_prop"] }
  },
  "limits": {
    "luau_instruction_budget": 200000,
    "wasm_fuel_limit": 10000,
    "wasm_tick_fuel": 50000,
    "memory_limit_bytes": 16777216,
    "spawn_limit": 256,
    "log_lines_per_sec": 64,
    "max_module_depth": 16,
    "max_tick_callbacks": 256,
    "max_payload_bytes": 65536,
    "max_scripts_per_room": 16
  },
  "persist_across_reload": false,
  "persist_overrides": { "scripts/main.luau": true },
  "trusted_native": []
}
```

Resolution rules:

- **Legacy manifests** (no `version` key, `version 0`) keep v1.5
  leniency: unknown capabilities and malformed entries are silently dropped
  (no warning is logged by the parser). **Version 1** manifests are strict: unknown top-level
  keys, unknown capabilities (in `capabilities`, `deny`, and per-script
  rules), bad types, unknown `limits` keys and versions other than 1 are
  rejected (the script gets no capabilities).
- `capabilities` is the manifest default grant. `deny` is subtracted from
  every script (deny wins over any grant, including per-script rules).
- `scripts` keys are normalized (forward slashes, no leading `./`,
  case-insensitive) and matched by exact key first, then by longest path
  suffix (so `main.luau` matches `scripts/world/main.luau`).
  - A rule with `capabilities` **replaces** the manifest defaults (it is
    an explicit allow list).
  - A rule without `capabilities` but with `untrusted: true` gets the
    untrusted baseline.
  - A rule with only `deny` inherits the manifest defaults minus that
    rule's deny list.
- **Legacy object-model trust is explicit.** Only a version 0 manifest that
  declares no top-level `capabilities` or `deny`, and a script whose rule (if
  any) has no `capabilities`, no `deny` and no `untrusted` marker, receives the
  legacy full object-model trust (object capabilities that are not listed are
  treated as granted). Version 1 manifests and every explicit allow list, deny
  list or `untrusted` rule never gain object-model capabilities implicitly.
- After grants/denies are applied, the result is filtered through the
  context rules in the table above (Client-only caps are dropped on a
  server, `datastore` is dropped on a client).
- `limits` values are clamped into safe ranges (e.g. Luau budget
  1,000..10,000,000; WASM fuel 100..10,000,000; memory 64 KiB..256 MiB;
  spawn limit `0..4096`; log rate `0..1000` lines/second; payload
  `256..1,048,576` bytes). The host applies them when creating each
  sandbox and runtime:
  - `wasm_fuel_limit` caps WASM initialisation and one-shot calls
    (`min(script fuel limit, wasm_fuel_limit)`); per-tick WASM calls use
    `wasm_tick_fuel`.
  - `max_module_depth` caps the active `require()` chain; exceeding it
    raises `module nesting limit reached (<n>)`.
  - `max_tick_callbacks` caps signal-listener, waiter-wake and remote
    callbacks executed by one sandbox per tick; excess callbacks are dropped
    with a `callback rate limit exceeded (<n> per tick)` warning.
  - `max_payload_bytes` sets the serialized remote payload limit for the
    server, client and Studio Play runtimes.
  - `max_scripts_per_room` caps runnable script sandboxes; extra scripts
    are ignored with a warning.

Per-script capability overrides live in the same manifest. Restrict them
per room if you host untrusted scripts.

### Error codes

Runtime failures use a stable `ERR_*` taxonomy, printed in the structured
log line and surfaced as Luau errors / WASM traps:

| Code | Meaning |
|---|---|
| `ERR_PARSE` | Source syntactically invalid |
| `ERR_LOAD` | Module load/instantiation/ABI rejection |
| `ERR_CAPABILITY` | Capability denied |
| `ERR_INVALID_ARG`, `ERR_INVALID_HANDLE` | Bad argument, stale/unknown entity handle, or remote argument/side misuse (wrong remote class, bad radius/target player, remote name/kind conflict) |
| `ERR_OWNERSHIP` | `set_transform` on an entity not owned by this script instance; remote side/handle misuse (e.g. `FireServer` on the server, calling a disconnected remote handle) |
| `ERR_LIMIT_MEMORY`, `ERR_LIMIT_FUEL`, `ERR_LIMIT_RATE`, `ERR_LIMIT_SPAWN` | Runtime limits exceeded; `ERR_LIMIT_RATE` also covers remote rate limits (30 calls/s per player, 10/s per entity), the 64 pending-invoke cap and the spawn limit when creating a remote |
| `ERR_SERIALIZE` | JSON/remote payload or result is not a valid JSON value, contains a non-finite number, exceeds the byte/depth/entry limits, or fails to decode |
| `ERR_NO_HANDLER` | No invoke handler (`OnServerInvoke`, `OnClientInvoke`, `on_remote_invoke`) is registered for the RemoteFunction |
| `ERR_DISCONNECT` | A pending invoke failed because the peer/session disconnected; the remote error message is `ERR_DISCONNECT <reason>` |
| `ERR_NOT_CONNECTED` | No remote transport is attached (e.g. Studio edit preview) or the target remote does not exist yet |
| `ERR_NOT_FOUND`, `ERR_CYCLE` | Missing module/entity, cyclic require |
| `ERR_TIMEOUT`, `ERR_TRAP`, `ERR_INTERNAL` | Other runtime failures |

---

## 6. Ownership

Props you spawn are owned by your script **instance** (script id +
generation). The rules are identical in both runtimes:

- `set_transform` succeeds on entities that are unowned, or owned by this
  same script instance (same generation, or an entity adopted across a
  persistent reload). Moving another script's prop is denied.
- On reload, a non-persistent script's owned props are despawned before
  the new instance's `init` runs, so props never duplicate.
- `get_owned_*` only ever returns your own props.

---

## 7. Where scripts run

- **Studio Play Mode:** the embedded server runs your scripts; Luau
  `print`/`warn` show in the Developer Console live. Script entities live
  under `ServerModules (ServerScriptStorage)` in the hierarchy.
- **Standalone server:** `crumblt-server --script <path>` runs one script
  override; otherwise runnable scripts come from room `Script` entities.
  Files in `scripts/` are module storage only and never autoload. Output
  goes to the server log.
- **Clients:** `ClientScriptRuntime` runs `Client` and `Replicated`
  scripts (Luau and WASM) locally on the client machine in Studio Play
  and the real client, with local entity ids and client-only capabilities
  (`gui_*`, `input`, `camera`) unlocked. `Server`/`Editor` scripts and
  server modules are not visible to clients; `datastore` is server-only.
  In Studio Play, client scripts use the same manifest-derived effective
  capabilities and limits as the embedded server; a legacy Play session
  with no manifest keeps the seven legacy defaults and explicit legacy
  object-model trust. Internal sandboxes created without a capability set
  (tests) remain full-trust.

## 8. Luau runtime library (M1)

The M1 runtime additions are deterministic and host-controlled: the same
script with the same inputs produces the same results on server, client
and Studio Play.

### 8.1 Types and constructors

| Global | Summary |
|---|---|
| `Vector3` | `Vector3.new(x, y, z)`; `.x/.y/.z` (and `.X/.Y/.Z`), `Magnitude`, `Unit`; `+ - * /` and unary `-`; `==`; `:Dot`, `:Cross`, `:Lerp`, `:Floor`, `:Ceil`, `:Abs`, `:Max`, `:Min`, `:FuzzyEq` |
| `Vector2` | `Vector2.new(x, y)`; `.x/.y`, `Magnitude`, `Unit`; `:Dot`, `:Cross`, `:Lerp` |
| `Color3` | `Color3.new(r, g, b)`; `fromRGB(r, g, b)` (0..255), `fromHex("#rrggbb" / "#rgb")`, `fromHSV(h, s, v)`; `.r/.g/.b`; `:Lerp`, `:ToHSV` |
| `CFrame` | `CFrame.new(x, y, z)` or `CFrame.new(Vector3)`; `.x/.y/.z`, `.Position`, `.p`, `.LookVector`; `*` (CFrame×CFrame, CFrame×Vector3); `:Inverse`, `:Lerp`, `:ToEulerAnglesXYZ`; `CFrame.lookAt(from, to)`, `CFrame.fromAxisAngle(axis, radians)`, `CFrame.Angles(rx, ry, rz)` (radians) |
| `UDim` | `UDim.new(scale, offset)`; `.Scale/.Offset`; `+ -`, unary `-`, `==`, `:Lerp` |
| `UDim2` | `UDim2.new(xScale, xOffset, yScale, yOffset)` or `(UDim, UDim)`; `fromScale(sx, sy)`, `fromOffset(ox, oy)`; `.X/.Y/.Width/.Height`; `+ -`, unary `-`, `==` |
| `Enum` | `Enum.EasingStyle` (Linear=0, Sine=1, Back=2, Quad=3, Quart=4, Quint=5, Bounce=6, Elastic=7, Exponential=8, Circular=9, Cubic=10), `Enum.EasingDirection` (In=0, Out=1, InOut=2), `Enum.RaycastFilterType` (Exclude=0, Include=1), `Enum.Material`, `Enum.KeyCode`, `Enum.UserInputType`, `Enum.Font`, `Enum.HumanoidStateType`, `Enum.NormalId`. Items expose read-only `.Name`/`.Value`, compare by identity, and `tostring` gives e.g. `Enum.EasingStyle.Linear` |
| `TweenInfo` | `TweenInfo.new([time=1, style=Quad, direction=Out, repeatCount=0, reverses=false, delayTime=0])`; fields `Time`, `EasingStyle`, `EasingDirection`, `RepeatCount`, `Reverses`, `DelayTime` |
| `RaycastParams` | `RaycastParams.new()`; fields `FilterDescendantsInstances` (list, default `{}`), `FilterType` (default `Exclude`), `IgnoreWater` (false), `RespectCanCollide` (true), `CollisionGroup` ("Default"), `BruteForceAllSlow` (false); `:AddToFilter(inst)`, `:RemoveFromFilter(inst)`; `tostring` is `"RaycastParams"` |
| `Random` | `Random.new([seed])`; `:NextNumber([min=0, max=1])`, `:NextInteger(min, max)`, `:NextUnitVector()`, `:Clone()`, `:Shuffle(t)` (in place). `NextInteger(min, max)` with `min > max` raises an error |
| `Instance` | `Instance.new("BindableEvent")` / `Instance.new("BindableFunction")` only; any other class raises an error pointing at `CreateChild` for scene objects |

Type fields are read-only (assigning raises an error); build new values with
constructors and operators.

### 8.2 JSON

- `JSONEncode(value) -> string`: compact canonical JSON (object keys sorted
  lexicographically, no whitespace). Arrays encode as JSON arrays; `nil`
  becomes `null`.
- `JSONDecode(text) -> value`: `null` decodes to `nil`, objects to string-keyed
  tables, arrays to `1..n` tables.
- Limits (enforced in both Luau and the WASM `env.json_encode`/`env.json_decode`
  imports): **64 KiB** input/output, nesting **depth 32**, non-finite numbers
  (NaN/±inf) rejected, malformed JSON rejected.
- Failures raise an error containing `ERR_SERIALIZE` (Luau) or return `-1`
  (WASM).

### 8.3 Deterministic clock and randomness

- `time()`, `tick()` and `os.clock()` all return the host's injectable script
  clock in seconds and agree within a tick. On the room server and the Studio
  embedded server it is `server_tick / 20.0`; on the client runtime it is the
  accumulated positive frame `dt`. `os` only contains `clock` (`os.time`,
  `os.date`, `os.getenv` are unavailable).
- `math.random` is seeded per script from `(script id, instance generation)`:
  identical script id + generation reproduces the same sequence, different
  scripts or generations diverge. `math.randomseed` is removed (`nil`).
  `Random.new(seed)` gives an independent explicitly seeded generator.

### 8.4 Task scheduler

| Call | Semantics |
|---|---|
| `task.wait([seconds])` | Yields the current script coroutine until the host clock has advanced by `seconds` (default 0 = next pump), then returns the elapsed seconds. Must be called from a script coroutine; calling it from `init`/`on_tick`/the main chunk raises a "script coroutine" error |
| `task.spawn(fn, ...)` | Runs `fn(...)` immediately in a new script coroutine until it yields or returns |
| `task.delay(seconds, fn, ...)` | Runs `fn(...)` in a later pump once the delay has elapsed on the host clock |
| `task.defer(fn, ...)` | Runs `fn(...)` in the next pump (same tick, after `on_tick`) |

Limits and timing:

- The scheduler pump runs **after** `on_tick` every tick (including for scripts
  with no `on_tick`), so effects of woken coroutines are observed by
  `on_tick` on the following tick.
- At most **64 resumes per tick**; at most **128 suspended or scheduled
  coroutines** per script. Exceeding the coroutine cap raises
  `ERR_LIMIT_SPAWN task scheduler limit reached (128 suspended or scheduled coroutines)`.
- `on_tick` and all scheduler resumes in the same tick share one aggregate
  Luau instruction budget. Nested callbacks and a `pcall` that catches the
  budget error do not reset it; the budget is restored at the next top-level
  host entry.
- Unloading/reloading a script cancels and discards all its pending coroutines.

### 8.5 Signals, bindables and `Instance.new`

Signals available to Luau scripts:

| Signal | Guarding capability |
|---|---|
| `node.ChildAdded`, `node.ChildRemoved`, `node.DescendantAdded`, `node.DescendantRemoved` | `instance_events` |
| `services.Shared.Events.<Name>` (event hub, crosses scripts/clients) | `call_scripts` |
| `BindableEvent.Event`, `BindableFunction` callbacks, `Tween.Completed` | `call_scripts` |

Signal methods:

- `:Connect(fn) -> Connection`, `:Once(fn) -> Connection` (listener is removed
  before it runs).
- `:Wait([timeout])` — only from a script coroutine. Resumes with the values
  passed to `Fire`, or a single `nil` if the timeout (finite, non-negative
  seconds; default = no timeout) elapses first. `Fire` wakes **all** waiters
  on that signal with the same arguments.
- `:Fire(...)` — event hub takes one payload argument; bindable events accept
  up to 8 arguments (more raises `Fire: too many arguments (max 8)`).
- `Connection`: `:Disconnect()`, read-only `Connected` (assigning raises
  `Connection.Connected is read-only`), `tostring(conn) == "Connection"`.
- A sandbox holds at most **256** signal, bindable, node-event and waiter
  entries in total. Exceeding it raises
  `ERR_LIMIT_LISTENER signal listener limit reached (256)`; GUI listeners
  enforce their own per-script limit and are also blocked once this cap is
  reached.
- At most **`max_tick_callbacks`** (default 256) signal-listener,
  waiter-wake and remote callbacks run per sandbox per tick. Excess callbacks
  are dropped and one warning `callback rate limit exceeded (<n> per tick)` is
  emitted for that tick; the count resets at the start of the next tick.
  Listener callbacks share the host entry's aggregate instruction budget.

Bindables:

```luau
local be = Instance.new("BindableEvent")
be.Name = "be1"
be.Event:Connect(function(v) print(v) end)
be:Fire(5)

local bf = Instance.new("BindableFunction")
bf.OnInvoke = function(x) return x * 2 end
local result = bf:Invoke(21)   -- 42
```

- `BindableEvent`: `.Event`, `:Fire(...)`, `:Destroy()`. After `Destroy`, use
  raises `BindableEvent has been destroyed`.
- `BindableFunction`: `.OnInvoke` callback, `:Invoke(...)` (synchronous,
  returns the callback's result), `:Destroy()`. Unset callback raises
  `BindableFunction: OnInvoke callback is not set`; after `Destroy`,
  `BindableFunction has been destroyed`.
- `Instance.new` rejects every other class with
  `Instance.new: unsupported class '<name>' (M1 supports BindableEvent, BindableFunction; use CreateChild for scene objects)`.

Child events and `WaitForChild`:

- Creating a child fires `ChildAdded` on the direct parent and
  `DescendantAdded` on all ancestors (parent first, then ancestors). Destroying
  fires `ChildRemoved` on the direct parent and `DescendantRemoved` on
  ancestors, children before parents.
- Rate limit: at most **64 listened instance events per script per tick**.
  Excess events in the tick are dropped and a single warning
  `instance event rate limit exceeded (64 per tick)` is emitted for that tick.
  Only events that reach at least one listener consume the budget.
- `node:WaitForChild(name [, timeout])` returns the existing child immediately,
  otherwise yields the current script coroutine until a child with that name is
  added (returns it) or the finite non-negative timeout elapses (returns `nil`).
  It cannot yield outside a script coroutine.

### 8.6 Services and `game:GetService`

`services` is a global table of service nodes. Each service has a canonical
alias and a display name:

| Aliases | `.Name` |
|---|---|
| `services.World`, `services.Workspace` | `World` |
| `services.Atmosphere`, `services.Lighting` | `Atmosphere` |
| `services.Shared`, `services.ReplicatedStorage` | `Shared` |
| `services.ServerVault`, `services.ServerStorage` | `ServerVault` |
| `services.ServerModules`, `services.ServerScriptStorage` | `ServerModules` |
| `services.Players`, `services.StarterGui`, `services.StarterPlayer`, `services.PlayerGui` | same as the field name |

Hidden services on a client are `nil`. `services.Shared.Events.<Name>` is the
event hub (`:Fire(payload)` relays across the script bridge).

- `game:GetService("Workspace")` / `game:GetService("TweenService")` etc.
  returns the same node as the matching `services.*` field (its `.Name` is the
  display name, e.g. `"World"`). Unknown or unavailable services raise
  `GetService: unknown or unavailable service '<name>'`; a non-string argument
  is an error.
- `services.Players.LocalPlayer` is the local user's entity node when the host
  has one (equal to `Players:FindFirstChild("<name>")`).
- Node methods on service and instance nodes: `FindFirstChild(name[, recursive])`,
  `WaitForChild(name[, timeout])`, `GetChildren()`, `GetDescendants()`, `IsA(class)`,
  `GetFullName()`, `GetAttribute`, `SetAttribute`, `CreateChild(class, props)`,
  `Destroy()`, `Raycast(origin, direction, params)` (Workspace nodes).
- Node, component, signal, connection, tween and module handles are opaque
  userdata owned by their sandbox, not tables. Each carries a protected
  metatable (`CrumbltNode`, `CrumbltEvents`, `CrumbltComponent`,
  `CrumbltSignal`, `CrumbltConnection`, `Tween`, `ModuleScript`); scripts
  cannot forge handles with matching fields, `rawset` identity fields, or swap
  metatables, and stale/cross-sandbox handles are rejected.

### 8.7 TweenService

```luau
local info = TweenInfo.new(1, Enum.EasingStyle.Linear, Enum.EasingDirection.InOut)
local tw = TweenService:Create(part, info, {Position = {x = 10, y = 0, z = 0}})
tw.Completed:Connect(function() print("done") end)
tw:Play()
```

- Available as the `TweenService` global and `game:GetService("TweenService")`
  / `services.TweenService` (all compare equal).
- `TweenService:Create(target, info, goals)`:
  - Supported target properties: `Position`, `Scale` (Transform);
    `Color`, `Intensity`, `Enabled`, `Range`, `ConeAngle` (Light);
    `Color`, `Visible` (Mesh); `Color`, `Intensity` (Sun); `Enabled`, `Strength`
    (PostEffect); `Gravity`, `MaxOccupants` (Space). Unsupported properties
    raise `TweenService: unsupported property '<name>'`.
  - `Position`/`Scale` require the `set_transform` capability (ownership-scoped
    to the target); all other properties require `hierarchy_write`; `Create`
    always requires `hierarchy_read`.
  - Goal values must be finite; non-finite values raise
    `TweenService: property '<name>' has an invalid value type`.
  - Empty goals raise `TweenService:Create: goals table is empty`; a non-node
    target raises `TweenService:Create: target must be an instance node`; an
    unresolvable target raises `TweenService:Create: target is not a valid instance`.
- Methods: `:Play()` (restarts from the beginning if idle/completed/cancelled),
  `:Pause()` (freezes progress; `:Play()` resumes from there), `:Cancel()`
  (stops and leaves the current value), `:Destroy()` (later access raises
  `Tween has been destroyed`). Signal: `Completed`.
- Properties: `PlaybackState` — one of `"Idle"`, `"Playing"`, `"Paused"`,
  `"Completed"`, `"Cancelled"`; `Completed` fires when the tween finishes.
  `TweenInfo` delay/reverse/repeat settings are honoured.
- Tweens advance in the per-tick pump (after `on_tick`), so a script observes
  the new value on the next `on_tick`; completed tweens fire `Completed` in the
  pump.

### 8.8 Raycast

- `workspace:Raycast(origin, direction, params)` (requires `hierarchy_read`,
  and the `raycast` capability) and `env.raycast(ox, oy, oz, dx, dy, dz [, maxDistance])`
  (requires `raycast`) query the shared Jolt physics world and return a hit
  table `{instance, position, normal, distance}` or `nil`.
- `maxDistance` defaults to 1000 and is clamped to 0..1000. Non-finite origin,
  direction or distance raise an error (`env.raycast: origin and direction must
  be finite numbers`, `... max_distance must be finite`).
- `RaycastParams` `FilterType = Exclude` ignores the listed instances;
  `Include` only hits listed instances. Avatars are not hit; a zero-length
  direction misses. Capability denial raises
  `ERR_CAPABILITY capability denied: raycast`.
- WASM parity: `env.raycast(origin_ptr, dir_ptr, max_distance, ignore_entity, out_ptr) -> i32`
  (see §2).

---

## 9. Remotes (M2)

`RemoteEvent` and `RemoteFunction` are replicated entities (ClassTag
`RemoteEvent` / `RemoteFunction`, `Name`, Placement under
`ReplicatedStorage`). Snapshots and deltas carry an entity's class name in a
dedicated field (`class_name` JSON / class mask bit in binary) that is only
sent to peers that negotiated `remotes` (`"remotes": 1` in the join
request); legacy peers never receive the new mask bit, and v1.5.0 rooms and
snapshots without class tags load unchanged.

### 9.1 Luau API

Requires the `remotes` capability (grant it in the manifest; it is not a
legacy default).

Creating remotes (server):

`@luau
local rs = services.ReplicatedStorage
local ping = rs:CreateChild("RemoteEvent", {Name = "Ping"})
local calc = rs:CreateChild("RemoteFunction", {Name = "Calc"})
`@

`CreateChild` of a `RemoteEvent`/`RemoteFunction` checks only `remotes`
(not `hierarchy_write`), creates the entity under the target parent with
`Name`, registers it with the room remote runtime and marks it owned by the
script instance (spawn limits apply). On a real client these classes cannot
be created; the replicated entities are found with `FindFirstChild`.

Events:

`@luau
-- server
ping.OnServerEvent:Connect(function(player, payload) ... end)
ping:FireAllClients(payload [, reliable])
ping:FireClient(player, payload [, reliable])
ping:FireClientsInRadius(center, radius, payload [, reliable])

-- client
ping.OnClientEvent:Connect(function(payload) ... end)
ping:FireServer(payload [, reliable])
`@

Functions:

`@luau
-- server
calc.OnServerInvoke = function(player, payload) return result end
local result = ask:InvokeClient(player, payload)   -- yields

-- client
calc.OnClientInvoke = function(payload) return result end
local result = calc:InvokeServer(payload)          -- yields
`@

- A payload is a single Luau value serialized to JSON (`nil` becomes
  `null`); results come back decoded to Luau values. Payloads must be JSON
  serializable with finite numbers and fit the payload limits (below);
  failures raise `ERR_SERIALIZE` / `ERR_INVALID_ARG`.
- Side/class checks: `FireServer`/`InvokeServer` on the server and
  `FireClient`/`FireAllClients`/`FireClientsInRadius`/`InvokeClient` on a
  client raise `ERR_OWNERSHIP <method> can only be called ...`. Event methods
  on a `RemoteFunction` (or invoke methods on a `RemoteEvent`) raise
  `ERR_INVALID_ARG <method> requires a RemoteEvent|RemoteFunction`. Missing
  capability raises `ERR_CAPABILITY capability denied: remotes`; a missing
  transport raises `ERR_NOT_CONNECTED no remote transport`.
- `reliable` is an optional boolean, default `true`. `false` is an
  unreliable-channel hint (ENet channel 1); `true` uses the reliable channel
  (channel 0). Ordering of client-to-server calls is preserved on the
  reliable channel.
- `FireClientsInRadius(center, radius, payload [, reliable])` needs a finite
  positive radius (`ERR_INVALID_ARG FireClientsInRadius: radius must be a
  finite positive number`) and a `Vector3` (or `{x,y,z}`) center; recipients
  are connected peers with `remotes` whose entity Transform is within the
  radius.
- `InvokeServer`/`InvokeClient` yield the calling script coroutine until the
  correlated result arrives (on a later tick when it comes from the network);
  if the peer disconnects first the invoke fails with `ERR_DISCONNECT` and
  the coroutine resumes with `nil`. Invokes are tracked by correlation id
  (`cid`) and at most 64 may be pending per sandbox.
- An incoming event is delivered to every loaded server/client script on
  that side that listens on the remote; an incoming invoke is offered to
  each loaded script until one returns a result. With no handler at all the
  caller receives `ERR_NO_HANDLER`.
- Global handlers `on_remote_event(name, payload, caller_id)` and
  `on_remote_invoke(name, payload, caller_id) -> payload` remain supported
  as fallbacks when no per-remote signal/callback is registered.

### 9.2 WASM parity

WASM modules use the host imports `connect`, `disconnect`, `fire`, `invoke`,
`invoke_server`, `invoke_client` and the optional exports `on_remote_event`,
`on_remote_invoke`, `on_remote_result` (signatures, memory layout and trap
strings are in §2). On the server `connect` creates the entity under
ReplicatedStorage when missing (name `1..128` bytes, kind `0` event / `1`
function); on the client it resolves the replicated entity. Handles not
returned by `connect` in the current script instance trap with
`ERR_OWNERSHIP remote handle is not connected`. `invoke*` results arrive in
`on_remote_result` with the result JSON written at guest offset 0.

### 9.3 Transport, validation and limits

- Client-to-server calls travel as `remote_call` packets
  (`{action:"fire"|"invoke", cid, name, kind, payload, reliable}`); replies
  and server-to-client calls use `remote_fire`, `remote_invoke`,
  `remote_result` (`{cid, ok, payload|error}`) and `remote_error`
  (`{cid, error}`). Every remote error string starts with a stable `ERR_*`
  code and keeps the correlation id where one applies.
- Payload validation (shared by Luau, WASM and the core runtime): compact
  canonical JSON, default soft cap 16 KiB, hard cap 64 KiB including the
  packet envelope, nesting depth 8, at most 256 object entries / array
  items and 16 KiB per string; non-finite numbers are rejected.
- Rate limits (token buckets per room runtime): 30 calls/s per player with
  burst 60, and 10 calls/s per remote entity with burst 20; excess calls
  fail with `ERR_LIMIT_RATE`. Packets larger than the hard cap are dropped
  before parsing.
- Loopback: Studio Play runs the same remote runtime in its embedded server
  and routes `remote_*` packets between the local client scripts and the
  server scripts; outside Play mode the client transport is detached and
  calls fail with `ERR_NOT_CONNECTED`.

---

See also `scripts/demo_ugc.wat` and `scripts/demo_ugc.luau` for complete
examples, and `Spike_Findings.md` §12–§17 for implementation notes.

---

## 10. Animated avatars (M3)

M3 adds the headless skinned-avatar foundation used by the client, Studio and
tests; rendering/replication of animated avatars arrives in M4.

### 10.1 Supported rig files

- Skinned `.glb` and `.gltf` (local external buffers/images referenced by
  relative URIs under the asset root; data URIs allowed within caps). Network
  URLs, absolute paths, `..` escapes, query/fragment URIs and oversized
  data URIs are rejected. Non-skinned models keep using the legacy static
  loader unchanged.
- Supported channels: node TRS translation/rotation/scale; interpolation
  `LINEAR`, `STEP` and `CUBICSPLINE`. Animations may target any node,
  including non-joint nodes (ignored by the skeleton).
- Skinning: `JOINTS_0`/`WEIGHTS_0` only. More than 4 influences
  (`JOINTS_1`/`WEIGHTS_1`) is rejected with a clear error. Weights must be
  finite, non-negative and sum to 1 within tolerance (off-sum weights are
  renormalized with a warning). Joint indices must lie inside the skin.
- The loader is deterministic and thread-safe; failures return clear error
  strings and never crash.

### 10.2 Default limits (`SkinnedLoadLimits`)

| Limit | Default |
|---|---|
| Model file size | 64 MiB |
| External buffer total | 128 MiB |
| Data-URI payload | 16 MiB |
| Nodes | 1024 |
| Joints per skin | 64 |
| Vertices | 50,000 |
| Triangles | 100,000 |
| Clips | 32 |
| Clip duration | 60 s |
| Channels per clip | 512 |
| Textures | 16 |
| Texture dimension | 4096 px |
| Weight-sum tolerance | 1e-3 |
| Animator states (crossfade) | 8 |

Non-monotonic keyframe times are stable-sorted (values follow their times);
zero-length clips, missing animation inputs, negative times and NaNs are
rejected. Missing normals are generated flat. Textures that fail to decode or
exceed the dimension cap are skipped with a warning.

### 10.3 Core types

`crumblt::avatar` (`avatar_model.hpp`) provides `Skeleton`, `Pose`,
`SkinningPalette`, `AnimationClip`, `AnimationState`, `Animator`,
`SkinnedModelData`, sampling helpers and CPU skinning:

- `evaluate_pose` samples local TRS at a time; `compose_palette` produces
  `globalJoint * inverseBind`; `skin_model` / `compute_posed_bounds` give a
  CPU skinning baseline and posed bounding box; `joint_world_position` /
  `joint_global_transform` query joints by index or name. `Animator`
  supports play/stop/crossfade/pause, loop wrap and events
  (started/finished/looped) with fixed tick stepping; render-time sampling
  between fixed ticks does not extrapolate. Pose storage is fixed-size (no
  per-frame heap allocation).
- Root motion policy: the root-motion joint is `Hips` (case-insensitive),
  else the first child of the skeleton root, else the root. The default
  `RootMotionPolicy::IgnoreHorizontal` zeroes that joint's local X/Z
  translation (keeps Y, so jumping still works) while animations are sampled;
  clip metadata `root_motion` can flag clips and `RootMotionPolicy::Allow`
  keeps all translation.

### 10.4 Asset import, hashing and cache

- `assets::import_model_to_assets(..., AssetImportInfo*)` detects skinned
  documents, validates them with the M3 loader, computes a content hash
  (GLB: SHA-256 of raw bytes; `.gltf`: SHA-256 over framed main JSON plus
  sorted external buffer/image contents), dedupes identical content already
  under `<root>/models`, copies dependencies, verifies the copy's hash and
  reloads it before reporting success. A different asset with a colliding
  file name is placed in a deterministic `<stem>_<hash12>` folder instead of
  overwriting the existing file. `AssetImportInfo` reports skinned flag,
  copy/dedupe status, format version and hash.
- `assets::compute_model_asset_hash` exposes the same hash independently;
  `load_texture_from_memory_limited` checks dimensions before decoding.
- `avatar::ModelCache` is a bounded (default 256 MiB) thread-safe LRU keyed
  by path plus composite content hash; changing a dependency invalidates the
  entry; `evict_path`/`clear` support room unload.

### 10.5 Bundled rig

`assets/models/avatar/avatar_animated_v3.glb` (745,192 bytes, SHA-256
`5ef07510...3e68e9f`) ships with the repo and is covered by tests 9a–9i.
Provenance/license is recorded in `assets/models/avatar/avatar_animated_v3.NOTICE.txt`
and `docs/self-hosting-third-party.txt`; the source file carried no license
metadata, so confirm terms before public release.

---

## 11. Animated avatars in scripts, rooms and Studio (M4)

M4 adds appearance/animator replication, the client-side animation state
machine, Luau/WASM avatar APIs with events, the Studio avatar inspector and
room packaging. Older v1.5.0 rooms and snapshots keep loading (capsule
fallback), and old clients never receive the new avatar data.

### 11.1 Components and replication

`AvatarAppearance` (snapshot JSON `avatar_appearance`) is the cosmetic
appearance, owned by the server for remote avatars:

| Field | Default | Notes |
|---|---|---|
| `ModelAsset` | `assets/models/avatar/avatar_animated_v3.glb` | Empty string = legacy capsule fallback. Logical asset path, validated on write. |
| `ModelHash` | SHA-256 of the rig | Optional when empty; when set it must match the asset's content hash or the write is rejected. |
| `Scale` | `1.0` | `0.01..100` |
| `Height` | `1.9` | `0.05..100` |
| `Tint`, `BodyColor`, `ShirtColor`, `PantsColor` | `{1,1,1}` | `{r,g,b}` multipliers, clamped `-8..8`. Body = Face material, Shirt = Torso/Arm, Pants = Leg materials. |

`AvatarAnimator` (snapshot JSON `avatar_animator`) is high-level animation
intent; per-bone transforms are never replicated:

| Field | Access | Notes |
|---|---|---|
| `CurrentClip` | r/w | Script override clip. Empty = built-in locomotion (Idle/Walk/Run/Jump/Fall). Non-empty locks locomotion until cleared. |
| `QueuedOneShot` / `OneShotClip` | r/w | Queues a one-shot; setting bumps `OneShotSeq` so late/remote receivers align playback. |
| `ClipTime`, `Speed`, `Loop`, `Paused`, `CrossfadeTime` | r/w | `Speed` `0..100`, `CrossfadeTime` `0..10` s, `ClipTime` `0..1e9` s. |
| `OneShotSpeed` | r/w | `0..100` |
| `PlaybackAuthority` | r/w | `0` = server authoritative, `1` = owning client cosmetic override (set automatically by client-context scripts). |
| `LocomotionState` | r | `0..4` = Idle/Walk/Run/Jump/Fall. |
| `ClipStartTick`, `OneShotStartTick`, `OneShotSeq` | r | Replication alignment values. |
| `LocomotionClips` | r/w | 5-entry array `{Idle, Walk, Run, Jump, Fall}` of clip-name overrides (case-insensitive). |

Replication rules:

- Snapshot field bits `kEntityFieldAppearance` (bit 14) and
  `kEntityFieldAnimator` (bit 15); binary snapshot kinds 1-3 are unchanged,
  kinds 4/5/6 carry the avatar extension (kinds 5/6 add
  `locomotion_clips`). Deltas capture/merge/remove both components and never
  touch legacy snapshots.
- Capability gate: the server only sends avatar fields to sessions that sent
  `avatar_anim_v1` in the join handshake (`filtered_for` strips them
  otherwise); `gui_v1` is required for GUI data. Old clients therefore never
  see new binary bits or JSON keys. Fresh rooms/Play Mode enable
  `room_avatar_anim_enabled` so spawned players get the default animated rig
  (the legacy capsule Mesh stays as fallback); rooms whose entities have no
  `model_asset` keep rendering the capsule.
- Appearance and authoritative intent replicate; each client derives
  locomotion from velocity + grounded state.

### 11.2 State machine (client-side, deterministic)

- Grounded horizontal speed: `< 0.15 m/s` → Idle, `< 4.0 m/s` → Walk,
  `>= 4.0 m/s` → Run. Airborne: upward velocity `> 0.5 m/s` → Jump, else
  Fall.
- Playback rate: Walk `speed / 2.0`, Run `speed / 6.0`, clamped to
  `0.5..1.5`; Idle/Jump/Fall at 1.0 unless overridden.
- Crossfades: 0.15 s locomotion↔locomotion, 0.10 s anything touching
  Jump/Fall, 0.10 s one-shots.
- Clip lookup is case-insensitive (`"run"` resolves to `"Run"`). A missing
  clip logs one warning per clip
  (`avatar animation: missing clip '<name>' (keeping current animation)`)
  and keeps the current animation; `PlayAnimation`/`QueueAnimation` return
  `false`.
- Precedence: replicated `CurrentClip` override > Luau/WASM API override >
  derived locomotion; one-shots sit on top (queue cap 8, overflow drops with
  `avatar animation: one-shot queue full`) and return to the underlying clip
  when finished.
- Events: kind 0 `animation_started`, kind 1 `animation_finished`, kind 2
  `animation_looped` (unknown kind → `animation_event`).

### 11.3 Luau API

Node methods on any entity with `AvatarAppearance` (read methods need
`avatar_read`, animation methods need `avatar_animate`):

| Call | Result |
|---|---|
| `avatar:GetClips()` | string array of clip names |
| `avatar:HasClip(name)` | boolean (case-insensitive) |
| `avatar:GetJointNames()` | string array of skeleton joint names |
| `avatar:GetJointPosition(name)` | world-space `Vector3` or `nil` |
| `avatar:PlayAnimation(clip, {speed?, loop?, fade?})` | `true` if accepted. Locks locomotion until `StopAnimation`/clearing `CurrentClip`. Defaults speed 1, loop true, fade 0.15. |
| `avatar:StopAnimation(fade?)` | `true`; clears the override and returns to locomotion. |
| `avatar:QueueAnimation(clip, {speed?, loop?, fade?})` | `true`; queues a one-shot. |
| `avatar:SetLocomotionClip(state, clip)` | `true`; state is `Idle/Walk/Run/Jump/Fall` (case-insensitive), clip empty clears the override. |

Options ranges: `speed` `0..100`, `fade`/`crossfade` `0..10` s, `loop` boolean;
out-of-range options raise an error. Clip names are 1..128 bytes; a non-empty
clip resolves against the model (case-insensitive) and returns `false` with a
warning log when missing.

Component access: `entity:GetComponent("AvatarAppearance")` and
`entity:GetComponent("AvatarAnimator")` return component proxies. Reads need
`hierarchy_read` + `avatar_read`; `AvatarAppearance` writes need
`avatar_write`; `AvatarAnimator` writes need `avatar_animate`. Writes to
`ModelAsset` validate that the rig loads (non-empty logical path, skinned
skeleton) and raise `invalid avatar model asset: <reason>` otherwise; an
empty `ModelAsset` clears the model and hash back to capsule fallback.
Setting `ModelHash` must match the loaded model or raises
`AvatarAppearance.ModelHash does not match the model asset`. Unknown fields
raise an error. Every avatar method call and component write consumes a
per-entity rate limit of **10 calls per 1 s window**: over-limit animation
methods return `false` and log `avatar animation rate limited (10 calls/s)`;
over-limit component/component writes raise `ERR_RATE_LIMIT avatar update
rate limited (10/s)`.

Ownership / authority: in server context any avatar can be changed (authority
stays `0`). In client context a script may only animate/modify the local
player's avatar (`local_user_entity_id`) or entities it owns via `UgcOwner`
(same script id + generation, or `persist_across_reload`); plain/remote
avatars are server-authoritative. Violations raise `ERR_OWNERSHIP <method>:
client scripts may only animate the local avatar or owned entities` (or
`ERR_OWNERSHIP: client scripts may only change the local avatar or owned
entities` for component writes). Client-context writes set
`PlaybackAuthority = 1` (cosmetic local override); server writes set `0`.

### 11.4 WASM ABI (`env` imports)

All imports are flat integer/float calls; strings are passed as
`(ptr, len)` into linear memory and written back as a byte count (`0` =
failure/empty).

| Import | Signature | Capability |
|---|---|---|
| `avatar_exists` | `(entity) -> i32` | `avatar_read` |
| `avatar_get_model`, `avatar_get_model_hash` | `(entity, out_ptr, out_cap) -> i32` | `avatar_read` |
| `avatar_get_scale`, `avatar_get_height`, `avatar_get_clip_time`, `avatar_get_speed` | `(entity) -> f32` | `avatar_read` |
| `avatar_get_color` | `(entity, color_index, out_ptr) -> i32` (writes 3 floats) | `avatar_read` |
| `avatar_get_clip`, `avatar_get_queued_clip` | `(entity, out_ptr, out_cap) -> i32` | `avatar_read` |
| `avatar_get_loop`, `avatar_get_paused`, `avatar_get_state`, `avatar_get_authority` | `(entity) -> i32` | `avatar_read` |
| `avatar_get_clip_count`, `avatar_get_joint_count` | `(entity) -> i32` | `avatar_read` |
| `avatar_get_clip_name`, `avatar_get_joint_name` | `(entity, index, out_ptr, out_cap) -> i32` | `avatar_read` |
| `avatar_has_clip` | `(entity, ptr, len) -> i32` | `avatar_read` |
| `avatar_get_joint_pos` | `(entity, name_ptr, name_len, out_ptr) -> i32` (writes 3 floats) | `avatar_read` |
| `avatar_set_model`, `avatar_set_model_hash` | `(entity, ptr, len) -> i32` | `avatar_write` |
| `avatar_set_scale`, `avatar_set_height` | `(entity, f32) -> i32` | `avatar_write` |
| `avatar_set_color` | `(entity, color_index, f32 r, f32 g, f32 b) -> i32` | `avatar_write` |
| `avatar_play_clip`, `avatar_queue_clip` | `(entity, clip_ptr, clip_len, f32 speed, i32 loop, f32 fade) -> i32` | `avatar_animate` |
| `avatar_stop_clip` | `(entity, f32 fade) -> i32` | `avatar_animate` |
| `avatar_set_locomotion_clip` | `(entity, state_ptr, state_len, clip_ptr, clip_len) -> i32` | `avatar_animate` |
| `avatar_set_clip_time`, `avatar_set_speed`, `avatar_set_crossfade` | `(entity, f32) -> i32` | `avatar_animate` |
| `avatar_set_paused`, `avatar_set_loop`, `avatar_set_authority` | `(entity, i32) -> i32` | `avatar_animate` |

WASM follows the same rate limit (10 calls/s per entity), ownership rules
(client scripts trap with `ERR_OWNERSHIP client scripts may only modify the
local avatar or owned entities`) and authority flag behaviour as Luau. Missing
capabilities trap with `ERR_CAPABILITY capability denied: <cap>`. WASM does
not receive animation events directly; it can poll `avatar_get_clip`/
`avatar_get_queued_clip`/`avatar_get_state` on tick (remote APIs follow `9.2`).

### 11.5 Animation events (Luau)

`services.Shared.Events.animation_started`, `animation_finished` and
`animation_looped` are shared signals (capability `avatar_events` to read,
`call_scripts` to `:Connect`). Payload is a table:

```lua
{ entity_id = <number>, clip = "Jump" }
```

Started fires on the first update of a clip, looped on each wrap, finished
when a non-looping clip (or one-shot) ends. Unknown event names map to
`animation_event`. Events are cleared every frame after dispatch.

### 11.6 Model safety and authoring guide

`AvatarRenderer::model_available(asset, expected_hash, &err, &clips)` accepts
only safe logical asset ids: relative `assets/...` paths with a `.glb`/`.gltf`
extension, no drive/UNC/absolute paths, `..`, backslashes, control characters
or reserved device components. It searches the cwd then up to 8 parent folders
of the executable, requires the canonical target to remain strictly inside an
`assets` directory as a regular non-empty file of at most 64 MiB, then
loads/verifies the rig and reports clear errors: `asset not found: <path>`,
`hash mismatch for <path>`, loader errors for malformed/missing-skeleton files. Failure in the renderer falls back to the
capsule with a single stderr warning per asset. Hostile or malformed GLB/glTF
is rejected by the M3 loader limits (`10.1-`10.2); the renderer caps live
skinned avatars at 64 (with a 4 ms Color-pass skinning budget) and reuses the
last pose for shadows.

Authoring an avatar rig: export a skinned `.glb`/`.gltf` with at most 4
influences per vertex, at most 64 joints, and clips named (case-insensitively)
`Idle`, `Walk`, `Run`, `Jump`, `Fall` (or supply `LocomotionClips` overrides).
Place it under `assets/models/...`, record its SHA-256 as `ModelHash`, and
package it with `room package` or `upload_room_json` so every referenced rig
ships with the room. Missing clips warn once and keep the previous animation.

### 11.7 Studio (M4)

- Inspector shows an Avatar card (appearance fields + animator state) for
  entities with `Avatar`/`AvatarAppearance`/`AvatarAnimator`; "Add Avatar"
  and "Add Dummy" create animated avatar entities
  (`create_avatar_entity` adds default appearance/animator, the legacy
  capsule Mesh fallback, and a unique name). Preview-only toggles do not
  modify the room; editing fields does.
- Console: `avatar info <name|id>`, `avatar clips <asset>`,
  `avatar play <name|id> <clip> [speed]`, `avatar stop <name|id>`,
  `avatar bones <name|id>` (skeleton overlay toggle), and
  `room package [name]` which writes `rooms/packages/<stem>/<stem>.json`,
  copied avatar assets under their logical paths (plus sibling files for
  `.gltf`) and `package_manifest.json` with per-asset `sha256`/`bytes`.
- Packaging and `upload_room_json` validate every referenced rig locally
  before any network work: missing/unsafe paths, non-skinned files and
  hash mismatches fail with `avatar asset validation failed for <asset>:
  <reason>`; each recorded (asset, hash) pair is checked, even when several
  avatars share the same rig.
- Release packaging verifies the bundled rig's SHA-256
  (`5ef07510...3e68e9f`) and ships it with its NOTICE in client/Studio
  stages; the self-host server bundle does not include the client-only rig.

## 12. GUI scripting (M5)

GUI scripts create and manipulate elements in a per-client `GuiDocument`
(see `src/core/include/crumblt/core/gui.hpp`). The same document model backs
Luau and WASM guests through `GuiScriptHost` (opaque i32 handles, ownership,
capabilities, budgets, listeners, focus and tweens). Only the scripting
surface is documented here; layout, renderer and Studio details live in the
M5 sections of `Task_Progress.md` and `Spike_Findings.md` (§26–§30).

### 12.1 Capabilities and limits

| Capability | Grants |
|---|---|
| `gui_create` | `Instance.new` / `gui_create`, `Clone`, `gui_set_parent` |
| `gui_read` | root/child queries, `ClassName`, property reads, attribute reads |
| `gui_write` | property writes, `SetAttribute`, tween target validation and writes |
| `gui_events` | `Connect` / `gui_connect_event` on element signals |
| `gui_focus` | TextBox `CaptureFocus` / `ReleaseFocus` / `IsFocused` |
| `gui_tween` | `TweenService:Create` on GUI instances / `gui_tween_*` |

Missing capabilities fail with `ERR_CAPABILITY: <capability>`. Root
(PlayerGui/StarterGui) writes fail with `ERR_PROTECTED`. Handles from another
host, or handles to destroyed nodes, fail with `ERR_INVALID_HANDLE`. A script
may read nodes owned by another script (with `gui_read`) but writes, deletes,
reparenting and tweens on them fail with `ERR_OWNERSHIP`.

Limits (defaults from `GuiLimits`, copied into the host at bind time):

| Limit | Default |
|---|---|
| Elements per document | 2000 |
| Depth (root excluded) | 32 |
| Text per element / total | 4 KB / 64 KB |
| Image assets per ScreenGui / image dimension | 64 / 2048 px |
| ScreenGuis | 32 |
| Listeners per script | 256 |
| Mutations per script per tick | 128 |
| Events delivered per script per tick | 64 |
| Active tweens per script | 16 |
| Document JSON | 2 MB |

The host keeps a pending-event queue of up to 1024 events; events beyond the
per-tick budget are dropped with `ERR_RATE_LIMIT` (Luau surfaces the `ERR_*`
text as a script error, WASM returns the negative code).

Error codes (negative results in WASM, `ERR_*` prefixes in Luau):
`ERR_INVALID_CLASS`, `ERR_INVALID_PARENT`, `ERR_NOT_FOUND`, `ERR_DEPTH`,
`ERR_CYCLE`, `ERR_PROTECTED`, `ERR_LIMIT`, `ERR_TYPE`,
`ERR_UNKNOWN_PROPERTY`, `ERR_NON_FINITE`, `ERR_RANGE`, `ERR_TEXT_TOTAL`,
`ERR_INVALID_IMAGE`, `ERR_CORRUPT`, `ERR_UNKNOWN_CLASS`,
`ERR_INVALID_HANDLE`, `ERR_CAPABILITY`, `ERR_OWNERSHIP`, `ERR_RATE_LIMIT`,
`ERR_INVALID_ARG`, `ERR_INVALID_EVENT`, `ERR_INVALID_STATE`.

### 12.2 Luau API

**Classes.** `Instance.new(className[, parent])` supports `PlayerGui`,
`StarterGui`, `ScreenGui`, `Frame`, `ScrollingFrame`, `CanvasGroup`,
`ViewportFrame`, `TextLabel`, `TextButton`, `TextBox`, `ImageLabel`,
`ImageButton`, `UIListLayout`, `UIGridLayout`, `UIPadding`,
`UIAspectRatioConstraint`, `UISizeConstraint` and `UIScale`.
`PlayerGui` and `StarterGui` return the bound root only when its class
matches. A `ScreenGui` with no parent is parented to the root; every other
class requires a GUI instance table as the second argument. Layout classes
are only valid under GUI elements; `ScreenGui` is only valid under the root.
In an unbound sandbox GUI classes raise `Instance.new: GUI is not available`.

**Instances.** A GUI instance exposes `ClassName`, `Parent` (get/set),
`Name` and every class property; enums read as `Enum.<Type>.<Item>` and only
accept the matching enum type. Unknown properties raise
`ERR_UNKNOWN_PROPERTY`. Non-finite numbers raise `ERR_NON_FINITE`; ranges
are validated and clamped by the document (for example transparency and
colour channels 0..1, font size 1..256).

Methods: `Destroy()` (fires `Destroying` across the live subtree, enforces
ownership, invalidates handles), `IsA(className)` (exact class plus
`GuiObject`, `GuiBase2d`, `UILayout`),
`FindFirstChild(name[, recursive])`, `GetChildren()`,
`GetDescendants()`, `Clone()`, `SetAttribute(name, value)`,
`GetAttribute(name)`, `GetPropertyChangedSignal(property)`, `GetFullName()`,
`CaptureFocus()` / `ReleaseFocus()` / `IsFocused()` (TextBox only).

**Signals.** `Connect(fn)`, `Once(fn)` and `Disconnect()` on:

| Field | Event | Listener arguments |
|---|---|---|
| `Activated` | `activated` | – |
| `MouseEnter` / `MouseLeave` | `mouse_entered` / `mouse_left` | – |
| `MouseButton1Down` / `MouseButton1Up` | `mouse_down` / `mouse_up` | button |
| `Focused` / `FocusLost` | `focus_gained` / `focus_lost` | – |
| `TextChanged` / `TextSubmitted` | `text_changed` / `text_submitted` | text |
| `Scrolled` | `scroll` | scroll delta |
| `SelectionChanged` | `selection_changed` | – |
| `CanvasPositionChanged` | `canvas_position_changed` | – |
| `Destroying` | `destroying` | – |
| `Changed` | `property_changed` | property name |

`GetPropertyChangedSignal(prop)` fires only when that property changes.
`property_changed` is emitted for every script write (even if the value is
unchanged) and consumes event budget. Listener errors are isolated per
listener and reported as `<key> listener error: ...` output lines; other
listeners still run. Event dispatch is queued and drained on the next tick,
bounded by `events_per_script_per_tick`.

**PlayerGui.** `Players.LocalPlayer.PlayerGui`,
`LocalPlayer:WaitForChild("PlayerGui")` and the global
`gui.get_player_gui()` return the bound root (requires `gui_read`; otherwise
`PlayerGui` resolves to nil).

**Tweens.** `TweenService:Create(guiInstance, TweenInfo, goals)` returns a
GUI Tween object with `Play()`, `Pause()`, `Cancel()`, `Destroy()`,
`Completed` (signal, no arguments) and `PlaybackState` (Idle, Playing,
Paused, Completed, Cancelled). It requires `gui_tween`, `gui_read` and
`gui_write` and ownership of the target. `goals` is a non-empty table of
tweenable properties (Bool, Number, Color3, Vector2, UDim, UDim2); each goal
is validated/normalised through a scratch document copy. TweenInfo fields
(`Time`, `Delay`, `RepeatCount`, `Reverses`, `EasingStyle`, `EasingDirection`)
and the shared easing math apply; writes go through the host mutation budget.
Tweens are driven by the sandbox clock and capped at `max_tweens_per_script`.

### 12.3 WASM ABI (`env` imports)

All imports are bound unconditionally and return `i32` except `gui_get_f32`
(`f32`). Errors are negative `-GuiScriptError` values, never traps; bad
pointers/lengths return `-ERR_INVALID_ARG`; calls on an unbound sandbox
return `-ERR_INVALID_STATE` except `gui_abi_version()`, which always returns
`kGuiAbiVersion` (1). Handles are opaque `i32` values
(`generation << 12 | slot`) and never collide across hosts.

`GuiScriptHost` is wired into `HostContext::gui_runtime` /
`HostContext::gui_host`; `WasmSandbox::bind_gui(runtime, owner_script)`,
`unbind_gui()` and `pump_gui(tick, dt)` mirror the Luau lifecycle and
`cleanup()` unbinds.

| Import | Result |
|---|---|
| `gui_abi_version()` | ABI version (1) |
| `gui_class_id(name_ptr, name_len)` | 1-based class id or negative error |
| `gui_prop_id(class_or_0, name_ptr, name_len)` | property id or negative error |
| `gui_root()` | root handle (needs `gui_read`) |
| `gui_create(class_id, parent_handle)` | new node handle |
| `gui_destroy(handle)` / `gui_clone(handle)` | 0 / new handle |
| `gui_set_parent(handle, new_parent)` | 0 |
| `gui_set_{f32,i32,bool,color,vec2,udim2,string}(handle, prop, ...)` | 0 |
| `gui_get_{f32,i32,bool,color,vec2,udim2,string,class_name}(handle, prop, ...)` | value / length written |
| `gui_get_child_count(handle)` / `gui_get_child(handle, index)` | count / child handle |
| `gui_find_child(handle, name_ptr, name_len)` | handle or 0 |
| `gui_get_parent(handle)` | handle or 0 |
| `gui_connect_event(handle, name_ptr, name_len)` / `gui_disconnect_event(conn)` | connection handle / 0 |
| `gui_capture_focus(handle)` / `gui_release_focus(handle)` / `gui_is_focused(handle)` | 0 / 1 |
| `gui_tween_f32(handle, prop, value, duration)` | 0 |
| `gui_tween_color(handle, prop, r, g, b, duration)` | 0 |
| `gui_tween_udim2(handle, prop, xs, xo, ys, yo, duration)` | 0 |
| `gui_poll_event(ptr, cap)` | bytes written, 0 when empty, or negative error |

String setters and `gui_find_child` read UTF-8 from guest memory; string
getters write bytes and return the length written (or `-ERR_LIMIT` when the
buffer is too small). `gui_poll_event` pops one pending `GuiScriptEvent`
and writes the JSON object
`{handle,name,button,x,y,scroll_delta,text,property,tick}`; it returns
`-ERR_LIMIT` when the payload does not fit `cap`.

### 12.4 Room UI, PlayerGui lifecycle and Studio console

**Room UI section.** A room document may carry an optional top-level
`"ui": {"version": 1, "document": <GuiDocument>}` holding the StarterGui
tree. Older rooms without it load unchanged. The server advertises
`"gui_v1": 1` in the join handshake only to clients that advertise it,
echoes it in `join_accepted`, and sends a `ui_sync` snapshot on channel 0
after the join is accepted. Peers that did not opt in never receive GUI wire
data. On the client the StarterGui is cloned into the per-client PlayerGui
(`gui_apply_starter_gui`); elements with `ResetOnSpawn = true` are re-cloned
on respawn while script-owned nodes (`owner_script != 0`) are cleared on
respawn/reload via `destroy_owned_by`.

**Node names.** `FindFirstChild(name[, recursive])` matches exact `Name`
values; `WaitForChild(name)` is accepted on GUI instances as an alias of
`FindFirstChild` (no yielding wait). `GetFullName()` returns a dotted
root-first path.

**Studio console (`gui` command).**

| Command | Purpose |
|---|---|
| `gui tree [player] [--json]` | Print the StarterGui (edit) or a player's PlayerGui (Play) tree |
| `gui inspect <path>` | Show class, id, ownership and all properties for a node |
| `gui dump` | Dump the active GUI document as JSON |
| `gui click <player> <path>` | Synthesise a pointer click at the node centre and report the hit node |
| `gui type <player> <path> <text>` | Focus a TextBox and type text (edit mode mirrors into StarterGui) |
| `gui validate` | Validate StarterGui / PlayerGui against limits and report OK/errors |

Paths may start with `PlayerGui` / `StarterGui` / `game.Players.LocalPlayer`
(aliases are skipped) and may use `Name` segments, `#id`, or numeric ids;
in edit mode inspect/click/type report `PlayerGui.<...>` paths because the
preview runtime is a PlayerGui built from StarterGui. Studio `script
validate` binds the six `gui_*` capabilities plus a scratch PlayerGui seeded
from the project's StarterGui, so GUI scripts that look up
`PlayerGui` / `Players.LocalPlayer.PlayerGui` validate without enabling Play.
In Play Mode the GUI editor's StarterGui is pushed to the client PlayerGui
before client scripts initialise, and the six `gui_*` capabilities are
merged into Play client scripts when the project has script capabilities.

## 13. World-space GUI — BillboardGui / SurfaceGui (M6)

M6 adds world-anchored GUI containers: `BillboardGui` (camera-facing plaque
anchored to an entity, e.g. a nameplate) and `SurfaceGui` (canvas mapped onto
one face of an adornee part, e.g. a sign). ScreenGui/PlayerGui behaviour from
§12 is unchanged; world GUIs are additive and are gated on the wire by the
existing `gui_v1` room-UI mechanism (the StarterGui document carries them, so
older clients without `gui_v1` never receive them and newer clients loading
older rooms simply find none).

### 13.1 Classes, tree rules and enums

- `GuiClass::BillboardGui = 19`, `GuiClass::SurfaceGui = 20` (appended after
  `UIScale = 18`; existing numeric ids are unchanged).
- `gui_class_is_world()` is true for exactly these two classes. They are
  **containers**, not `GuiObject`s: they hold elements and layout modifiers
  (`UIListLayout`, `UIPadding`, ...) just like a ScreenGui, but they are not
  hit-testable and have no element geometry of their own (Billboard `Size` is
  the canvas size, see 13.3).
- Like `ScreenGui`, a world container may only be a **direct child of
  `PlayerGui`/`StarterGui`**. Nesting a world GUI under a ScreenGui, Frame or
  another world GUI is rejected (`ERR_INVALID_PARENT`) by create, reparent,
  JSON load and validation. Elements/layout modifiers cannot be parented
  directly under the root.
- World GUI count is capped independently by `GuiLimits::max_screen_guis`
  (`ERR_LIMIT: maximum world GUI count exceeded`); ScreenGui has its own
  counter with the existing message.
- New enums (both Luau `Enum.*` and numeric property values):

| Enum | Values |
|---|---|
| `Enum.Face` | `Front=0`, `Back=1`, `Left=2`, `Right=3`, `Top=4`, `Bottom=5` |
| `Enum.SizingMode` | `FixedSize=0`, `PixelsPerStud=1` |

### 13.2 Properties

All world properties are validated/normalized by `GuiDocument::set_property`
and serialized in the room package `ui` document like any other GUI node.

| Property | Classes | Kind | Default | Rules |
|---|---|---|---|---|
| `Adornee` | both | String | `""` | Entity reference, sanitized/truncated to 256 bytes (see 13.4) |
| `AdorneeBone` | both | String | `""` | Optional bone/joint name, sanitized/truncated to 128 bytes |
| `AlwaysOnTop` | both | Bool | `false` | Draw without depth test (Billboard depth/fade skipped) |
| `MaxDistance` | both | Number | `1000` | Studs; `0` = unlimited; negative rejected (`ERR_RANGE`); clamped to `1e6` |
| `LightInfluence` | both | Number | `0` | Clamped to `0..1` (stored; see 13.5 limitation) |
| `StudsOffset` | BillboardGui | Vector2 | `(0, 0)` | Offset in camera right/up directions, studs |
| `ExtentsOffsetWorldSpace` | BillboardGui | Vector2 | `(0, 0)` | Offset `(x, 0, z)` in world axes, studs |
| `Face` | SurfaceGui | Number (Enum.Face) | `0` (Front) | Rounded to an integer, `0..5`; out of range rejected |
| `SizingMode` | SurfaceGui | Number (Enum.SizingMode) | `0` (FixedSize) | Rounded to `0` or `1`; out of range rejected |
| `PixelsPerStud` | SurfaceGui | Number | `50` | Must be `> 0`; clamped to `1..256` |
| `Size` | BillboardGui (plus all elements) | UDim2 | `{0,256},{0,128}` | Billboard canvas size (see 13.3) |
| `CanvasSize` | SurfaceGui (plus ScrollingFrame) | UDim2 | `{0,400},{0,300}` | Surface FixedSize canvas (see 13.3) |
| `Enabled` | both (plus ScreenGui) | Bool | `true` | `false` skips layout/rendering of the whole canvas |
| `ResetOnSpawn` | both (plus ScreenGui) | Bool | `true` | Governs StarterGui→PlayerGui re-cloning on respawn |
| `DisplayOrder` | both (plus ScreenGui) | Number | `0` | Integer; orders `AlwaysOnTop` world quads |

`StudsOffset`/`ExtentsOffsetWorldSpace` are BillboardGui-only and `Face`,
`SizingMode`, `PixelsPerStud`, `CanvasSize` are SurfaceGui-only; assigning
them on the other class fails (unknown property). `Face` and `SizingMode` are
also surfaced in Luau as `EnumItem` values (reading returns the enum item,
assigning requires the matching enum type or a number).

### 13.3 Canvas sizing and face mapping

**BillboardGui canvas.** `Size` is a UDim2 where offsets are canvas pixels and
scale is relative to `256 x 128`:
`canvas_w = Size.X.Scale*256 + Size.X.Offset`, `canvas_h = Size.Y.Scale*128 + Size.Y.Offset`
(default `256 x 128`). The canvas is laid out like a screen viewport of
`canvas_w x canvas_h` with scale 1 and no letterboxing (`compute_world_layout`).
On screen, 64 canvas pixels = 1 stud, so the billboard's world size is
`(canvas_w/64, canvas_h/64)` studs; it always faces the camera (camera
right/up basis). `StudsOffset` shifts the anchor along camera right/up;
`ExtentsOffsetWorldSpace` shifts it by `(x, 0, z)` in world axes.

**SurfaceGui canvas.** Two sizing modes:

| SizingMode | Canvas size |
|---|---|
| `FixedSize` (0) | `CanvasSize.X.Scale*1024 + CanvasSize.X.Offset` by `CanvasSize.Y.Scale*1024 + CanvasSize.Y.Offset` (default `400 x 300`) |
| `PixelsPerStud` (1) | `face_width_studs * PixelsPerStud` by `face_height_studs * PixelsPerStud` |

The face's stud dimensions come from the adornee's box size (for avatars the
approximate box in 13.4). Canvas dimensions are clamped to `1..4096` on each
axis. GPU rendering clamps each FBO dimension to 2048 texels (the 3D quad
still maps the whole canvas, so only resolution is reduced beyond 2048).

**Face local frames.** Each face has a normal, a canvas-right and a
canvas-up axis in the part's local space (canvas top-left maps to up, U grows
along right). The quad sits at the face centre
`base + rot * (normal * half_extent_along_normal)`, offset `0.002` studs
outward along the rotated normal to avoid z-fighting, and spans the face's two
in-plane stud extents:

| Face | Id | Normal | Canvas right (+U) | Canvas up (-V) |
|---|---|---|---|---|
| Front | 0 | `+Z` | `+X` | `+Y` |
| Back | 1 | `-Z` | `-X` | `+Y` |
| Left | 2 | `-X` | `+Z` | `+Y` |
| Right | 3 | `+X` | `-Z` | `+Y` |
| Top | 4 | `+Y` | `+X` | `-Z` |
| Bottom | 5 | `-Y` | `+X` | `+Z` |

World GUI layout uses the same layout engine as ScreenGui (scale/offset,
anchors, UDim2, AutomaticSize, list/grid layouts, padding, aspect/size
constraints, UIScale, clipping, ZIndex ordering). The world container itself
is the first layout entry (`is_world_gui = true`, rect `0,0,canvas_w,canvas_h`,
always clipping); children are emitted in document pre-order and only when
`Enabled` is true. `draw_order` contains visible element nodes only (no
container entries).

### 13.4 Adornee anchoring

`Adornee` resolves against the host's entity snapshot/registry in this order:
1. exact entity `Name`;
2. `#<id>` or a bare numeric string → entity id;
3. an optional `:<Bone>` suffix is split off and used as the bone name when
   `AdorneeBone` is empty (e.g. `"Player:Head"` or `Adornee="Player"`,
   `AdorneeBone="Head"`).

Empty or unresolved references are counted as `skipped_no_adornee` and draw
nothing (`gui validate` warns about an empty Adornee).

Entity transforms are treated as the entity's centre (for avatars this is the
capsule centre). Adornee box sizes used for SurfaceGui faces are:
- entities with a `BoxCollider`: `half_extents * 2 * abs(scale)`;
- avatars: `{0.8*abs(scale.x), 2.0*abs(scale.y), 0.8*abs(scale.z)}` with
  `avatar_height = 2.0*abs(scale.y)`;
- other entities: `abs(scale)`.
Collider centre offsets are not applied. Bone anchoring is an approximation:
`Head` offsets the anchor `+0.35 * avatar_height` along local/world Y from the
centre; torso/root-style names anchor at the transform; any other bone name is
ignored (anchor at the transform). Non-avatar entities ignore the bone name.

`MaxDistance` is measured from the camera to the anchor/face centre in studs.
Beyond it the GUI is skipped (`skipped_too_far`); between 90% and 100% of
`MaxDistance` it fades linearly to transparent. `AlwaysOnTop` Billboards skip
distance culling/fade; `MaxDistance = 0` disables both for either class.

### 13.5 Rendering pipeline and limitations

`GuiRenderer::draw_world(doc, entities, camera, target_width, target_height, options, stats)`
runs before post-processing in both the client (`client_world.cpp`) and Studio
(`studio_play.cpp`, using `project->starter_gui` in edit mode and the Play
client's PlayerGui document in Play Mode):

1. For every enabled world GUI with a resolved adornee, build its display list
   with `build_world_gui_display_list` (`compute_world_layout` in canvas
   pixels; no hover/pressed/focus/caret runtime state) and draw it into a
   dedicated RGBA offscreen framebuffer (premultiplied-alpha blending).
2. Draw the resulting textures as 3D quads with the caller's camera basis:
   normal quads are depth-tested (`GL_LEQUAL`, depth writes off) and sorted
   back-to-front by distance; `AlwaysOnTop` quads are drawn afterwards with
   depth test disabled, ordered by ascending `DisplayOrder` then creation
   order. The FBO objects/textures are deleted after the pass.

GL state (attributes, matrices, framebuffer binding, viewport) is saved and
restored; viewport size is restored even when no quad is drawn. The Windows
build loads the FBO entry points at runtime; on non-Windows `draw_world`
returns `0` (nothing drawn). `GuiWorldStats` reports `world_guis`, `drawn`,
`skipped_disabled`, `skipped_no_adornee`, `skipped_too_far`, `canvases` and
`display_primitives`.

Known M6 limitations (tracked for M7/follow-up):
- World GUIs are **display-only**: there is no pointer/wheel input routing or
  hit testing into BillboardGui/SurfaceGui canvases (buttons/textboxes inside
  them do not receive input).
- Canvases are re-rendered into fresh FBOs every frame; there is no
  "cache while unchanged" yet (Task.md Addendum A wording). Each GUI costs one
  FBO + texture creation per frame.
- `LightInfluence` is validated and stored but does not modulate the canvas
  by scene lighting.
- Windowed/visual verification of the FBO path is still pending (headless
  environment; see `docs/gui-renderer-checklist.md`).

### 13.6 Luau API

`Enum.Face` and `Enum.SizingMode` are available in the Luau global `Enum`
table. `Instance.new("BillboardGui")` / `Instance.new("SurfaceGui")` with no
parent default to the script's PlayerGui root, like `ScreenGui`.
`IsA("GuiBase2d")` and `IsA("LayerCollector")` are true for both world
classes; `IsA("GuiObject")` is false. Property reads/writes use the normal
instance property path (capabilities `gui_create`, `gui_read`, `gui_write`
as for ScreenGui; the same per-tick mutation limits and ownership rules
apply). Wrong enum type, out-of-range enum numbers and invalid parenting throw
script errors (wrap in `pcall` if probing).

Example — nameplate above a player head (client script):

~~~lua
local pg = gui.get_player_gui()
local plate = Instance.new("BillboardGui", pg)
plate.Name = "Nameplate"
plate.Adornee = "Player"          -- entity name in the room snapshot
plate.AdorneeBone = "Head"        -- or set Adornee = "Player:Head"
plate.AlwaysOnTop = true
plate.MaxDistance = 80            -- studs; 0 = unlimited
plate.StudsOffset = Vector2.new(0, 0.6)
plate.Size = UDim2.new(0, 240, 0, 64)   -- canvas pixels

local bg = Instance.new("Frame", plate)
bg.Size = UDim2.new(1, 0, 1, 0)
bg.BackgroundColor3 = Color3.new(0.08, 0.09, 0.12)
bg.BackgroundTransparency = 0.25

local label = Instance.new("TextLabel", bg)
label.Position = UDim2.new(0, 6, 0, 4)
label.Size = UDim2.new(1, -12, 1, -8)
label.BackgroundTransparency = 1
label.Text = "Player"
label.FontSize = 22
label.TextXAlignment = Enum.TextXAlignment.Center
~~~

Example — sign painted on a part face (client script or authored in Studio):

~~~lua
local pg = gui.get_player_gui()
local sign = Instance.new("SurfaceGui", pg)
sign.Name = "WelcomeSign"
sign.Adornee = "WelcomeBoard"     -- entity name, or "#<id>"
sign.Face = Enum.Face.Front
sign.SizingMode = Enum.SizingMode.FixedSize
sign.CanvasSize = UDim2.new(0, 512, 0, 256)   -- pixels

local title = Instance.new("TextLabel", sign)
title.Size = UDim2.new(1, 0, 1, 0)
title.BackgroundColor3 = Color3.new(0.1, 0.12, 0.16)
title.Text = "Welcome!"
title.TextColor3 = Color3.new(1, 0.86, 0.35)
title.FontSize = 48
title.TextXAlignment = Enum.TextXAlignment.Center
title.TextYAlignment = Enum.TextYAlignment.Center

-- Alternative: size the canvas from the face's stud extents.
-- sign.SizingMode = Enum.SizingMode.PixelsPerStud
-- sign.PixelsPerStud = 40
~~~

### 13.7 Studio

- **Palette / insert:** the GUI dock palette lists `BillboardGui` and
  `SurfaceGui`; inserting either adds it directly under StarterGui (root
  candidate), along with all elements/layout classes.
- **Inspector:** world properties are grouped together in the GUI inspector
  (`Adornee`, `AdorneeBone`, `AlwaysOnTop`, `MaxDistance`, `LightInfluence`,
  `StudsOffset`, `ExtentsOffsetWorldSpace`, `Face`, `SizingMode`,
  `PixelsPerStud`, `Enabled`, `ResetOnSpawn`, `DisplayOrder`). `Face` and
  `SizingMode` use combo boxes; `Adornee` has a text field and a `...` picker
  menu listing scene entities (unique `Name` is used, otherwise `#id`);
  `AdorneeBone` is a free-text field (`Head` / `Torso`).
- **Viewport:** `render_scene_3d` draws world GUIs over the 3D scene in edit
  mode (from the project's StarterGui) and in Play Mode (from the Play
  client's PlayerGui document) before post-processing; the world draw batches
  are added to the Studio draw-call counter.
- **Console:** `gui tree`, `gui inspect`, `gui dump`, `gui click`, `gui type`
  and `gui validate` operate on documents containing world nodes.
  `gui validate` additionally warns when a world GUI has no Adornee, has an
  empty canvas (`gui_world_canvas_size` < 2 px on either axis using a 1x1
  stud face) or sits deeper than 16 levels; its OK line reports
  `N world GUI(s)`.
- **Serialization:** world nodes live in the ordinary StarterGui JSON, so the
  room `ui` section (`gui_room_ui_embed` / `gui_room_ui_from_json`) and the
  StarterGui→PlayerGui apply/respawn path carry them with no schema change.

Example room authoring: insert a `SurfaceGui` into StarterGui, add a
`TextLabel` child, set `Adornee` to the sign part's name, choose `Face` and
canvas sizing, then validate with `gui validate` and publish the room; the
room package embeds the world GUI automatically.

---

## 14. DataStore (M7)

`datastore` is a room-scoped, persistent key-value store available to
server-machine contexts only (Server, or Replicated/Module executed by the
server, or Editor on the server). It is **opt-in**: legacy v1.5.0 manifests
and untrusted scripts do not receive it, and a client-machine script can
never use it (the capability is dropped by the context filter).

### 14.1 Luau API

```luau
assert(datastore.set("room", "profile", { name = "Ada", level = 3 }))
local profile = datastore.get("room", "profile")       -- table or nil
local score = datastore.increment("room", "score", 5)  -- number (missing starts at 0)
local keys = datastore.list("room")                    -- sorted string array
local removed = datastore.remove("room", "score")      -- boolean
local bytes = datastore.bytes_used()                   -- number
```

| Call | Returns | Notes |
|---|---|---|
| `datastore.get(ns, key)` | decoded JSON value, or `nil` | Objects become string-keyed tables, arrays `1..n`; corrupt stored values raise `ERR_SERIALIZE` |
| `datastore.set(ns, key, value)` | `true` | `nil` is rejected; value is encoded as JSON and saved atomically |
| `datastore.remove(ns, key)` | `true` if the key existed | Saves only when something was removed |
| `datastore.increment(ns, key, delta)` | new number | Atomic; missing key starts at 0; a non-number existing value raises `ERR_INVALID_ARG` |
| `datastore.list(ns)` | sorted key array | An unknown namespace returns `{}` |
| `datastore.bytes_used()` | approximate room bytes | Includes keys, values and namespace names |

Limits: namespace 1..64 bytes, key 1..128 bytes, serialized value 64 KiB,
1 MiB per room, 1024 keys per namespace and 64 namespaces per room. Violations
raise `ERR_INVALID_ARG` (bad name/argument) or `ERR_LIMIT` (size/count caps);
unencodable values raise `ERR_SERIALIZE`. A host without an attached store
raises `ERR_INVALID_STATE`. Missing capability raises
`ERR_CAPABILITY capability denied: datastore`.

### 14.2 Persistence and wiring

- **Standalone server:** the store is a JSON file (`room_datastore.json`,
  format `{"version":1,"namespaces":{...}}`) next to the room state file.
  It is loaded at startup (a corrupt file logs a warning and starts empty)
  and saved atomically on every successful mutation.
- **Studio Play Mode:** an in-memory store is attached; Play sessions never
  write persistent room data.
- **Clients:** no DataStore is available (capability filtered, and no store
  pointer is attached).
- No room/snapshot/room-package schema changes are required: the DataStore
  lives beside the room state file and is not replicated.

---

## 15. Studio plugins (M8)

Studio plugins are sandboxed Luau editor extensions. They are **not** part of
the room/server/client scripting model: plugin code never ships in rooms,
snapshots or room packages, and the server/client never load plugins. A full
authoring guide (manifest reference, widget tree, packaging, permissions,
limits and examples) lives in [docs/studio-plugins.md](../docs/studio-plugins.md).

### 15.1 Plugin capabilities (Studio context only)

These eight capabilities are valid only for Studio plugin manifests; they are
not accepted by room script manifests and are never granted to room scripts.
Grants are explicit (consent) with deny-wins; a denial raises
`ERR_CAPABILITY capability denied: <cap>`.

| Capability | Grants |
|---|---|
| `studio_ui` | Panels (`studio.CreatePanel`), `studio.Toolbar:AddButton`, `studio.Menus:AddItem`, `Notify`, `Prompt`, `Confirm`, widget events |
| `studio_scene_read` | Node handles through `GetService`/`GetRoot`, selection `Get`, `Assets:List`, component/property reads |
| `studio_scene_write` | Instance create/destroy/edit and property writes (undo-grouped; blocked during Play Mode), `Selection:Set` |
| `studio_project_write` | `Assets:Import`, `ReadProjectFile`/`WriteProjectFile` |
| `studio_files_read` | `PickFile` read mode and `ReadFile` on picked paths |
| `studio_files_write` | `PickFile` write/save mode and `WriteFile` on picked paths |
| `studio_network` | Host-mediated `HttpGet` (HTTPS-only GET to public internet addresses, pinned validated address, 1 MiB response, 10 s timeout, no auth headers/redirects) |
| `studio_clipboard` | `CopyToClipboard`, `GetClipboard` |

### 15.2 Luau surface

- Globals: read-only `studio` and `plugin` tables (`plugin.Id/Name/Version/Scope`,
  `plugin:GetSetting/SetSetting`).
- UI: `studio.CreatePanel{title, dock, content, on_event}` returning a handle
  (`Destroy`, `SetTitle`, `SetContent`, `Update(id, props)`), toolbar/menu
  registrations returning handles; declarative widget tree types `Panel`, `Row`,
  `Column`, `Label`, `Button`, `TextInput`, `TextArea`, `Checkbox`, `Slider`,
  `Dropdown`, `List`, `Separator`, `Spacer` (200 nodes, depth 16, 128 KiB).
- Scene: `studio.GetService`, `studio.GetRoot`, `studio.Selection` (`Get`, `Set`,
  `Connect`/`Once`/`Wait`); node handles use the script API semantics, with
  `node.Name` as a read-only string and renames via
  `node:GetComponent("Name").Value`.
- Editor services: `Notify`, `Log`, `Prompt`, `Confirm`, `GetTheme`,
  `HasCapability`, `HttpGet`, clipboard, `PickFile`/`ReadFile`/`WriteFile`,
  `ReadProjectFile`/`WriteProjectFile`, `Assets:List/Import`,
  `BeginUndo`/`EndUndo`.
- Signals: `RoomOpened`, `RoomClosed`, `SelectionChanged`, `PlayModeStarted`,
  `PlayModeStopped` on `studio.<Signal>` and `studio.Signals.<Signal>`.
- Hooks exported by the entry script: `on_enable`, `on_disable`, `on_unload`,
  `on_room_open`, `on_room_close`, `on_play_start`, `on_play_stop`, `on_tick`.

### 15.3 Limits and lifecycle

- One Luau sandbox per plugin instance; defaults: 200,000 instructions per
  callback, 32 MiB memory, 64 coroutines, 64 log lines/s, 50 ms/200 ms callback
  warning/limit (clamped by manifest `limits`).
- **Cooperative limits:** the wall-clock callback warning/limit is checked only
  after a callback returns; the host cannot preempt a running callback. Blocking
  work inside host calls (HTTP requests, file IO, dialogs, large GUI updates)
  therefore blocks the Studio UI thread. Plugins must keep callbacks short and
  must not rely on the limit to interrupt a stalled call.
- 5 uncaught errors within 60 s quarantine the plugin until re-enabled.
- Entry runs on enable; disabling cancels pending tasks/waits, unregisters UI
  and signals and releases the sandbox. Dev (directory-installed) plugins hot
  reload after a 300 ms debounce; a failed reload keeps the previous instance.
- All scene edits made by callbacks/hooks run in an undo transaction (or an
  explicit `BeginUndo`/`EndUndo` scope): success adds one undo entry, error
  rolls back.
- Console: `plugins list|enable <id>|disable <id>|reload <id>|consent <id>|install <path> [--project]|package <dir> [out]|remove <id> [--keep-settings]|undo|notifications|logs [id]`.
- No changes to room, snapshot or room-package schemas; the component schema
  remains 12 entries. WASM plugins, signing and a marketplace are out of scope
  for M8.

