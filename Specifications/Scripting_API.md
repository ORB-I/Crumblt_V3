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
`crumblt-server`, files in `scripts/` are autoloaded. In **Studio Play
Mode**, entity `Script` components are the source of truth (file-backed
or inline): loose files in `scripts/` are only module storage and are
**not** autoloaded as runnable scripts. An inline entity copy that matches
its saved file runs only once.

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

| `log` | `(param i32 i32 i32)` (level, ptr, len) | — | Writes a UTF-8 message from linear memory to the structured host log |
| `api_version` | `(result i32)` | Host ABI version (currently `2`) |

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
| `identity` | `get_local_user`, `get_users` | any |
| `read_transform` | `get_entity_x/y/z` | any |
| `log` | `env.log` output | any |
| `instance_events`, `attributes`, `hierarchy_read`, `hierarchy_write`, `call_scripts`, `clone_entity`, `module_require`, `raycast` | scene/object model, cross-script calls, cloning, modules, rays | any |
| `avatar_read`, `avatar_write`, `avatar_animate`, `avatar_events` | avatar appearance, joint state and animation | any |
| `audio` | play/stop sounds | any |
| `gui_create`, `gui_read`, `gui_write`, `gui_events`, `gui_focus`, `gui_tween` | in-game GUI documents/elements/events | Client, Editor locally; Replicated/Module only on a client machine |
| `input` | user input state | Client, Editor locally; Replicated/Module only on a client machine |
| `camera` | local camera read/control | Client, Editor locally; Replicated/Module only on a client machine |
| `datastore` | room-scoped persistent key-value storage | Server, Editor locally; Replicated/Module only on a server machine |

The seven legacy defaults are `spawn_prop`, `set_transform`, `identity`,
`read_transform`, `hierarchy_read`, `hierarchy_write`, `call_scripts`.
Scripts marked `untrusted` start from a restrictive baseline instead:
`identity`, `log`, `read_transform`, `hierarchy_read`, `scene_query`,
`attributes`.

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
  leniency: unknown capabilities are dropped with a warning and malformed
  entries ignored. **Version 1** manifests are strict: unknown top-level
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
- After grants/denies are applied, the result is filtered through the
  context rules in the table above (Client-only caps are dropped on a
  server, `datastore` is dropped on a client).
- `limits` values are clamped into safe ranges (e.g. Luau budget
  1,000..10,000,000; WASM fuel 100..10,000,000; memory 64 KiB..256 MiB;
  spawn limit `0..4096`; log rate `0..1000` lines/second; payload
  `256..1,048,576` bytes). The host applies them when creating each
  sandbox.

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
| `ERR_LIMIT_MEMORY`, `ERR_LIMIT_FUEL`, `ERR_LIMIT_RATE`, `ERR_LIMIT_SPAWN` | Runtime limits exceeded |
| `ERR_INVALID_ARG`, `ERR_INVALID_HANDLE` | Bad argument or stale/unknown entity handle |
| `ERR_OWNERSHIP` | `set_transform` on an entity not owned by this script instance |
| `ERR_NOT_FOUND`, `ERR_CYCLE` | Missing module/entity, cyclic require |
| `ERR_TIMEOUT`, `ERR_TRAP`, `ERR_SERIALIZE`, `ERR_INTERNAL` | Other runtime failures |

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
- **Standalone server:** `crumblt-server --script <path>` or files in
  `scripts/` (`.wat`/`.wasm`/`.luau` autoload). Output goes to the server
  log.
- **Clients:** `ClientScriptRuntime` runs `Client` and `Replicated`
  scripts (Luau and WASM) locally on the client machine in Studio Play
  and the real client, with local entity ids and client-only capabilities
  (`gui_*`, `input`, `camera`) unlocked. `Server`/`Editor` scripts and
  server modules are not visible to clients; `datastore` is server-only.
  In Studio Play, client scripts use the same manifest-derived effective
  capabilities and limits as the embedded server; a legacy Play session
  with no manifest keeps the seven legacy defaults.

See also `scripts/demo_ugc.wat` and `scripts/demo_ugc.luau` for complete
examples, and `Spike_Findings.md` §12–§17 for implementation notes.