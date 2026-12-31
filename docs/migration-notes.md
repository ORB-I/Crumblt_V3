# Migration notes

## v1.5.0 -> current (M0-M7 scripting platform)

### Behaviour changes

1. **Loose `scripts/` files no longer autoload on `crumblt-server`.**
   Files in `scripts/` (and the project's `scripts/` folder) are module
   storage only. Runnable scripts come from room `Script` entities or an
   explicit `--script <path>` server override. `--manifest` still selects
   `scripts/script_manifest.json` (or another path). After upgrading, attach
   any previously autoloaded file to a room `Script` entity or pass
   `--script`.
2. **Capabilities are opt-in for new surfaces.** Legacy v1.5.0 manifests
   (no `version` key) keep the seven legacy defaults and lenient parsing.
   Version 1 manifests are strict: unknown keys, unknown capabilities, bad
   types and bad limit names reject the manifest. New capabilities
   (`remotes`, `gui_*`, `input`, `camera`, `avatar_*`, `raycast`,
   `datastore`) are never granted by legacy defaults; request them
   explicitly. `datastore` is never granted to a client-machine script and
   `gui_*`/`input`/`camera` are never granted on a server machine.
3. **Server ABI is version 2.** `env.api_version` reports 2. A WASM module
   exporting `abi_version()` must return 1 or 2; missing export is treated
   as v1. Unknown imports or signature mismatches fail at load with
   `ERR_LOAD` instead of trapping later. Rebuild native/WAT modules against
   the documented imports.
4. **`datastore` file appears next to the room state file**
   (`room_datastore.json`). It is created on the first write and is not part
   of snapshots or room packages. Back it up with the room if you need to
   preserve it; deleting it resets the room store.

### Compatibility gates (unchanged)

- v1.5.0 rooms and snapshots load unchanged; avatars without a model hash
  fall back to the capsule rendering.
- Old clients never receive new binary mask bits or replica kinds: new
  fields (`class_name`, GUI wire data, avatar data) are capability-gated by
  the join handshake (`remotes`, `gui_v1`) so an old peer sees a
  v1.5-compatible stream.
- `gui_v1` gates all GUI wire data; rooms without GUI data are unaffected.
- M8 Studio plugins require **no** room, snapshot or room-package schema
  changes; plugin settings/state live in the Studio user configuration, not
  in rooms.
- The component schema still has exactly 12 entries; no new component was
  required for M7.

### New Luau APIs available to migrated scripts

- M1 runtime types/JSON/clock/task scheduler, M2 remotes (capability
  `remotes`), M3/M4 animated avatars (capabilities `avatar_*`), M5 GUI
  (client-machine `gui_*`), M6 world GUI classes `BillboardGui` /
  `SurfaceGui` inside the existing GUI document, M7 `datastore`.
- Generated references: [API_REFERENCE.md](API_REFERENCE.md) and
  [CAPABILITY_MATRIX.md](CAPABILITY_MATRIX.md) (regenerate with
  `CRUMBLT_UPDATE_API_DOCS=1` after table changes).

### Explicitly deferred from M7

- **Audio scripting API** (`audio` capability exists in the table, but no
  playback host API is exposed in Luau/WASM yet; no audio assets pipeline in
  the room runtime).
- **Camera control API** (`camera` capability exists; client camera is
  still driven by the built-in controller).
- **Gamepad input mapping** (keyboard/mouse input unchanged).
- **Full ViewportFrame rendering** (`ViewportFrame` remains a plain GUI
  class in the document/inspector without a live 3D viewport texture).
- **Avatar customization/attachments** (rig swap, animation, colors and
  scale are supported; cosmetic accessories/attachments and a customization
  UI are not).
- **WASM-side DataStore imports** (Luau `datastore` only; the store lives
  on the host and is not exposed through ABI v2 imports).
- **Studio plugin marketplace, signing and WASM plugins** (M8 ships
  filesystem-installed Luau plugins only).

Rationale: these need new runtime subsystems (audio mixer/assets, camera
override channel, full input action mapping, FBO-backed ViewportFrame
pipeline, accessory attachment schema) that would change rendering/runtime
behaviour beyond a polish milestone. Each is isolated behind an existing
capability name or class so it can be added without breaking v1.5.0
compatibility.
