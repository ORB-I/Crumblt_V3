# Crumblt Scripting API

Server scripts are sandboxed programs that run on the room server (or in
Studio Play Mode's embedded server). Two runtimes are supported, and you
pick one per script:

| | WASM | Luau |
|---|---|---|
| File extension | `.wat` (text) or `.wasm` | `.luau` |
| Module format | WebAssembly module importing `env` | Plain Luau source defining globals |
| Execution | Server only | Server only |
| Host API | `env.*` imports (see §2) | `env.*` table (see §3) |
| Output | Server log / Studio stdout | `print`/`warn` → Studio Developer Console + server log |

Both share the same lifecycle (§1), the same `env` host functions (§4),
the same capabilities (§5) and the same ownership rules (§6), because the
Luau runtime is bound 1:1 to the WASM host ABI. A script is selected by
its `Script.runtime` component (`"wasm"` or `"luau"`; default `"wasm"`),
or — for files dropped into `scripts/` — by extension. Scripts in
`scripts/` are autoloaded in Play Mode and on the standalone
`crumblt-server`; entity `Script` components run too, and an inline
entity copy that matches its saved file runs only once.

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

Limits: fuel per call (Wasmtime fuel, default granted per tick) and a
memory cap (default 16 MB, min 64 KB, max 256 MB) enforced by a Wasmtime
store limiter — exceeding either traps the call and unloads the script.

There is no `print` in the WASM ABI. For debugging, use the Studio
console `script validate` / `tick` commands or the server log; the
built-in `demo_ugc.wat` shows the moving-prop pattern.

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
  with tabs, lines are sanitized and truncated to 1 KiB, and output is
  flood-capped (512 queued lines). They appear in the Studio Developer
  Console as `[luau:<script>] ...` lines during Play Mode, and in the
  standalone server log as `[Luau print]` / `[Luau warn]`.
- Calling `error("...")` (or any runtime/compile error) is trapped by the
  host and reported as an `[Luau error]` / console error line naming the
  script — your script stays loaded unless the entry-point call fails, in
  which case that call is aborted and logged.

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
call (WASM trap / Luau error) and are logged. The default server manifest
grants all four:

| Capability | Guards |
|---|---|
| `spawn_prop` | `spawn_prop`, `get_owned_count`, `get_owned_entity` |
| `set_transform` | `set_transform` |
| `identity` | `get_local_user`, `get_users` |
| `read_transform` | `get_entity_x/y/z` |

Restrict them per room in `scripts/script_manifest.json` if you host
untrusted scripts.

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
- **Clients:** never execute scripts yet. Client/Replicated Luau and
  client-side WASM execution are not available; both runtimes are
  server-only today.

See also `scripts/demo_ugc.wat` and `scripts/demo_ugc.luau` for complete
examples, and `Spike_Findings.md` §12–§17 for implementation notes.