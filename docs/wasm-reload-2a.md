# WASM Script Reload and Reconnect — Phase 2a

> **Current behavior note (v2.0.2):** the folder autoload described below was
> removed. Files in `scripts/` are module storage only; they never autoload.
> Only active room `Script` components (or an explicit `--script` /
> `--manifest` override) run. The rest of this document is retained as the
> historical Phase 2a design record; reload/reconnect behavior still applies to
> loaded scripts.

Phase 2a implements a **simple module swap** and explicit reconnect/restart, not full
state-migration hot-reload.

## Script loading and simple module swap

Every script file in `scripts/` (`.wat`, `.wast`, `.wasm`, sorted by path) is discovered
and autoloaded on startup. Entities do **not** need a `Script` component; dropping a
module into `scripts/` is enough for it to run in Studio Play Mode and in the external
server. Each module gets its own independent `WasmSandbox`, and all exported lifecycle
functions (`init`, `on_tick`, `on_user_enter`, `on_user_leave`) run for every loaded
module.

- **External server:** At startup, an explicit `--script` path or an explicit
  `--manifest` script wins over room/folder selection. Otherwise active room `Script`
  components (file-backed `module_path` or inline `script_source`) are loaded; when
  there are none, the server autoloads every module in `scripts/`. The server polls the
  mtime of each file-backed script every tick. A change logs
  `Script file changed; reloading ...`, compiles a fresh sandbox for that module, and
  swaps it in before the next `on_tick`. Module globals reset; the room ECS registry
  persists. If a reload fails the previous sandbox for that module is kept.
- **Studio Play Mode:** the embedded server autoloads all modules in `scripts/` and also
  loads active room `Script` components, deduplicating file-backed components already
  picked up from `scripts/`. The **Reload Script** toolbar button and console
  `script reload` request a swap: each file-backed module is recompiled from its file,
  and inline `script_source` modules pick up edited component source. A failed reload
  logs the error and does not invent state migration.
- A failed reload logs the error and does not invent state migration.

## Script-owned entity lifecycle

Entities spawned through `env.spawn_prop` are tagged with an `UgcOwner` component
containing the owning script instance's stable **script ID** (project-relative
`scripts/<file>` for folder modules, or `inline:<entity id>` for inline sources) and
monotonic **instance generation**. The tag
is serialized in room snapshots (`"ugc_owner"`), replicated to clients, and survives
process restarts so a crashed script's props are always *orphaned-but-tagged*, never
untracked.

- **Ownership enforcement:** `set_transform` only mutates an entity when it is unowned
  (editor/room geometry) or owned by the calling script instance. Cross-script writes
  trap as `ownership denied`.
- **Spawn budget:** one script instance may own at most 256 spawned entities
  (`spawn_prop` rejects additional spawns with a log line), bounding runaway props.
- **Default reload (`persist_across_reload: false`):** before a reloaded instance's
  `init` runs, the previous instance's owned entities are despawned. A failed load,
  execution error, or fuel trap also despawns the failing instance's owned entities.
  Nothing is left untracked, and reloading cannot duplicate props.
- **Opt-in persistence (`persist_across_reload: true`):** the previous instance's owned
  entities survive as tagged orphans. The new instance can discover them through the
  read-only host API and re-adopt them by tag instead of guessing coordinates:
  - `env.get_owned_count() -> i32` — number of entities owned by this script ID
    (older generations included while persistence is enabled).
  - `env.get_owned_entity(index: i32) -> i32` — entity ID of the Nth owned entity
    (sorted by entity ID), or `0` if out of range.

## Manifest flag

`scripts/script_manifest.json` accepts a per-script persistence policy:

```json
{
  "script": "scripts/demo_ugc.wat",
  "capabilities": ["spawn_prop", "set_transform", "identity", "read_transform"],
  "persist_across_reload": false,
  "persist_overrides": {
    "scripts/demo_ugc.wat": true
  }
}
```

`persist_across_reload` defaults to `false`. `persist_overrides` maps a script path
(or distinctive path suffix) to its own boolean, overriding the manifest-level default.
The flag is re-read on reload, so changing it takes effect on the next module swap
without restarting the server.

## Reconnect / restart

- **Studio Play Mode:** stop and start Play Mode (or console `restart`) creates a new embedded
  server and reloads the active script. The room returns to the editor scene captured on stop.
- **Standalone client/server:** stopping the server, changing the script, restarting the
  server, and reconnecting the client loads the new script. Clients do not auto-reconnect in
  2a; reconnect is an explicit new connection. Reconnect is not a hidden hot-reload channel.

## Verified behavior

- `build-local` headless Studio checks cover script validate/load/info/attach/tick/reload/detach/unload,
  plus `scripts/` folder discovery/autoload on a room with zero Script components (loads
  all modules, ticks, no errors, and swaps on reload).
- External server default startup autoloads `scripts/demo_ugc.wat` with a room that has no
  Script components, executes it, and persists the spawned UGC prop; explicit `--script`
  still loads only the requested module.
- External server `--room`/`--script` run persisted the room and executed the room script.
- File-watch swap test changed `on_tick` from the demo script to a `set_transform` script and
  observed the reload log and persisted transform change.
- Reconnect test connected two consecutive clients across a script swap and server restart
  window; both connections succeeded and the final persisted transform matched the swapped script.
