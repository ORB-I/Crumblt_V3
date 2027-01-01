# Studio plugins (M8)

Studio plugins are sandboxed Luau programs that extend the **editor** with
panels, toolbar buttons, menus and scene automation without rebuilding Studio.
They are editor-side tooling only: plugin code and plugin data are never
written into rooms, snapshots or room packages, and a room server or client
never loads a plugin. Opening an untrusted room does not run any plugin code.

- **API version:** `studio_api "1"` (plugin hosts reject other majors).
- **Runtime:** the existing Luau sandbox (one sandbox per plugin instance) with
  the shared `ERR_*` error taxonomy and structured logging
  (`[plugin:<id>]` tag).
- **Platform:** Windows-first. Plugin paths come from Studio's user config
  directory, overridable with `CRUMBLT_STUDIO_CONFIG_DIR` for tests.
- **Schema impact:** none. Rooms, snapshots, the component schema and room
  packages are unchanged.

## 1. Quick start

```powershell
# from Studio's Developer Console (or a terminal where Studio is running)
plugins install plugins/examples/hello-panel
plugins list
plugins consent hello-panel
plugins enable hello-panel
```

The Qt Studio shell also exposes a **Plugins** dock and menu: install a
`.crumblt-plugin` archive or folder, accept the capability consent dialog,
enable/disable/reload/remove plugins, open the plugin folder and view logs.
You can drag a package or folder onto the main window to install it.

Console commands (also available headless):

| Command | Effect |
|---|---|
| `plugins list` (or `plugins ls`) | List id, version, scope, status, declared/granted capabilities and last error. |
| `plugins enable <id>` | Start the plugin. Fails if consent is required. |
| `plugins disable <id>` | Run unload hooks, cancel tasks, unregister UI and release the sandbox. |
| `plugins reload <id>` | Fresh sandbox, settings preserved. A failed reload keeps the previous instance. |
| `plugins consent <id>` | Grant every declared capability of the current package. |
| `plugins install <path> [--project]` | Install a folder or `.crumblt-plugin` zip into the user (default) or project scope. |
| `plugins package <dir> [out.crumblt-plugin]` | Validate a folder and write a deterministic archive. Default output is `<dir>.crumblt-plugin` next to the folder. |
| `plugins remove <id> [--keep-settings]` | Unload, delete the installed package and (by default) the plugin's saved settings. |
| `plugins undo` | Undo the most recent plugin scene transaction. |
| `plugins notifications` | List plugin notifications (`[level] id: text`). |
| `plugins logs [id]` | List captured plugin log lines (all plugins or one). |

Plugin errors are prefixed with `error:` in the console; the first denial of a
capability is logged once per plugin instance.

## 2. Package layout and manifest

A plugin is a directory `<id>/` containing `plugin.json`, entry Luau
source/modules and optional assets. `.crumblt-plugin` archives are stored-only
zips of that directory (see section 9).

### `plugin.json` fields

Unknown keys are rejected. All string limits are enforced.

| Field | Required | Rules |
|---|---|---|
| `id` | yes | Lowercase slug `^[a-z0-9][a-z0-9_-]{0,63}$`; unique per install scope. |
| `name` | yes | Display name (max 128 bytes). |
| `version` | yes | Semver `MAJOR.MINOR.PATCH` (optional `-prerelease` / `+build` suffix). |
| `studio_api` | yes | Must be `"1"` for this host. |
| `entry` | yes | Relative `.luau` / `.lua` path inside the package (no traversal). |
| `capabilities` | yes | Array of plugin capability names (section 3); may be empty. |
| `deny` | no | Array of capability names removed from the grant set (deny wins). |
| `description` | no | Max 1024 bytes. |
| `author` | no | Max 128 bytes. |
| `icon` | no | Relative path to a `.png`/`.svg` inside the package, at most 512 KiB. |
| `limits` | no | Object with any of `instruction_budget`, `memory_bytes`, `max_coroutines`, `log_lines_per_sec`, `callback_warn_ms`, `callback_limit_ms` (clamped, see section 4). |

### Package rules

- Relative paths only: no drive/absolute paths, no `..` segments, no leading or
  trailing slashes, max 240 bytes per path, no layer that starts with `.` (dot
  files and hidden directories are rejected).
- Forbidden binaries/executables: `.exe`, `.dll`, `.bat`, `.cmd`, `.ps1`, `.sh`,
  `.com`, `.msi`, `.scr`, `.so`, `.dylib`. Symlinks are rejected.
- Caps: **2 MiB** total package bytes, **500 files** (including `plugin.json`).
- `plugin.json` itself is limited to 64 KiB.

### Content hash and install record

The package hash is SHA-256 over the canonical listing: sorted relative paths
(forward slashes), each followed by path, NUL, decimal byte size, NUL, file
bytes, NUL. The same hash is stored in the install record
(`<scope_dir>/.records/<id>.json` = `{hash, version, dev}`) and in the
archive. It is re-checked on scan; a mismatch marks the plugin `error` with a
clear message and disables it. Checksums detect corruption only — there is no
signing or authorship trust chain in M8.

### Scopes and discovery

- **User scope:** `<config_dir>/plugins/<id>/` where `config_dir` is
  `%APPDATA%/Crumblt/Studio` by default (override:
  `CRUMBLT_STUDIO_CONFIG_DIR`).
- **Project scope:** `<project_root>/plugins/<id>/`. Enable state for project
  plugins is kept in the Studio user config keyed by a hash of the project
  path, so older Studio builds still open the project.
- Duplicate ids across scopes are reported with status `duplicate`; there is
  no silent shadowing.
- Installed state, consent grants, enable flags and settings live in
  `<config_dir>/plugin_state.json`. Nothing plugin-related is written into
  rooms or project schema.

### Install, update, remove

- Installing from a folder copies it as a **dev** plugin (hot reload enabled);
  installing a `.crumblt-plugin` zip extracts it to a staging directory and
  records it as a release install.
- Reinstalling an existing id replaces the package; re-consent is requested
  only when the declared capabilities are not a subset of the previous grant.
  Unchanged/removed capabilities keep the existing grant.
- Removing deletes the package directory and install record, unloads the
  runtime, closes panels, and removes saved settings unless `--keep-settings`
  is used. Room and project files are never touched.
- Install paths and archive entries are validated against the path rules;
  traversal or a corrupted/encrypted/deflated archive is rejected.

## 3. Capabilities and consent

Studio plugin capabilities are **Studio-context only** (the `Studio` column in
[CAPABILITY_MATRIX.md](CAPABILITY_MATRIX.md)); they are never grantable to
room/server/client scripts. There are no implicit grants: a plugin with an
empty capability list can run logic and store settings but cannot touch the UI
or the scene.

| Capability | Grants | Denied calls raise |
|---|---|---|
| `studio_ui` | `CreatePanel`, toolbar/menu items, `Notify`, `Prompt`, `Confirm`, widget events | `ERR_CAPABILITY` |
| `studio_scene_read` | Hierarchy/selection/property/transform reads via node handles, `studio.Selection:Get`, `Assets:List` | `ERR_CAPABILITY` |
| `studio_scene_write` | Create/destroy/edit instances, property writes, `Selection:Set` (undo-grouped; blocked during Play Mode) | `ERR_CAPABILITY` or a Play Mode error |
| `studio_project_write` | `Assets:Import` and `ReadProjectFile`/`WriteProjectFile` (relative to the open project) | `ERR_CAPABILITY` |
| `studio_files_read` | `PickFile` in read mode, then `ReadFile` on paths picked that way | `ERR_CAPABILITY` |
| `studio_files_write` | `PickFile` in write/save mode, then `WriteFile` to those picked paths | `ERR_CAPABILITY` |
| `studio_network` | `HttpGet` (host-mediated HTTPS-only GET to public internet addresses) | `ERR_CAPABILITY` |
| `studio_clipboard` | `CopyToClipboard`, `GetClipboard` | `ERR_CAPABILITY` |

- **Consent:** the first enable requires an explicit grant of every declared
  capability. Until granted, the plugin is `consent_required` and cannot run.
  An update that adds capabilities unloads the old runtime and requires
  re-consent before it runs again; grants are otherwise kept.
- **Deny-wins:** `deny` removes capabilities from the effective grant set;
  `studio.HasCapability(name)` reports the effective result.
- **Scene capability mapping:** `studio_scene_read` internally enables the
  node query set (`hierarchy_read`, `scene_query`, `attributes`,
  `read_component`, `read_transform`, `identity`, `log`);
  `studio_scene_write` additionally enables `hierarchy_write`,
  `spawn_prop`, `set_transform`, `destroy_entity`, `clone_entity`,
  `write_component`, `call_scripts` and `instance_events` — but only while
  Play Mode is not active. A plugin that holds only read capabilities
  cannot mutate the scene.
- **Play Mode:** plugins stay loaded and hooks/signals fire, but every scene
  write is rejected ("blocked during Play Mode") and rolled back. Read
  queries and UI remain available.
- **Other plugins' settings:** not reachable. Each plugin sandbox has its own
  globals and only its own `plugin:*` settings/state; host tokens, Supabase
  configuration and account data are never exposed.

## 4. Sandbox, budgets and fault isolation

Each plugin instance gets its own Luau sandbox created by the host when
enabled; disabling unloads the sandbox and cancels pending `task.wait` /
`task.spawn` work, signal listeners, UI registrations and in-flight undo
scopes.

| Limit | Default | Clamp in `limits` |
|---|---|---|
| Instruction budget per callback | 200,000 | 1,000 .. 10,000,000 |
| Memory limit | 32 MiB | 1 MiB .. 128 MiB |
| Max suspended/waiting coroutines | 64 | 1 .. 256 |
| Log lines per second | 64 | 0 .. 1,000 |
| Callback wall-clock warning | 50 ms | 1 .. 1,000 ms |
| Callback wall-clock limit | 200 ms | 1 .. 5,000 ms (raised to the warning value if lower) |

- A callback that exceeds the instruction budget or wall-clock limit is
  terminated, logged as a plugin error, and never crashes Studio or loses room
  edits.
- **Quarantine:** 5 uncaught errors within 60 seconds auto-disable the plugin
  with status `quarantined` until the user enables or reloads it. A broken or
  quarantined plugin never prevents Studio from starting or opening a room.
- Log lines are sanitized/truncated with the plugin tag `[plugin:<id>]`; the
  console `plugins logs` command returns the captured lines.
- All plugin callbacks run on the Studio UI/main thread, in deterministic
  order (sorted plugin id); UI events are coalesced to the next frame by the
  Qt shell.

## 5. Lifecycle, hooks and hot reload

The entry script runs once when the plugin is enabled. Optional global
functions exported by the entry script are called by the host:

| Hook | When |
|---|---|
| `on_enable()` | After the entry chunk has run. |
| `on_disable()` | When disabled (before unload). |
| `on_unload()` | On Studio shutdown, disable, reload, or consent reset; `on_disable` and `on_unload` are both honoured on teardown. |
| `on_room_open(info)` | A room/project is opened (receives the room info table). |
| `on_room_close()` | The room is closed. |
| `on_play_start(mode)` | Play Mode starts (`"play"` etc.). |
| `on_play_stop()` | Play Mode stops. |
| `on_tick(dt)` | Opt-in per-frame tick (animation/status timers). |

Studio-supplied events are also available as signals (section 7):
`RoomOpened`, `RoomClosed`, `SelectionChanged`, `PlayModeStarted`,
`PlayModeStopped`.

**Dev hot reload:** a plugin installed from a directory is marked `dev`.
Studio polls its source files; saving any file reloads the plugin after a
300 ms debounce with a fresh sandbox while preserving settings. If the new
source fails to load or errors, the **previous instance keeps running**, the
error is reported (`reload failed (previous instance kept): ...` in
`last_error` and the logs) and no half-reloaded state is left behind. A
reload that adds capabilities unloads the plugin and returns it to
`consent_required`.

**Undo safety:** every entry point that edits the scene (toolbar/menu click,
widget event, hook, signal listener, tick) runs inside an undo transaction —
or an explicit `studio.BeginUndo(label)` / `studio.EndUndo()` scope — so one
Ctrl+Z (`plugins undo`) reverts the whole batch. A callback that raises rolls
the transaction back; no partial edit survives an error. Script attributes
are not part of undo snapshots (scene transforms, names, components and
spawned/removed entities are). The undo stack holds up to 256 entries.

## 6. Luau API reference

Both globals are frozen (read-only) tables.

### `plugin` (self)

| Member | Description |
|---|---|
| `plugin.Id`, `plugin.Name`, `plugin.Version`, `plugin.Description`, `plugin.Author` | Manifest values (`Name` falls back to the id). |
| `plugin.Scope` | `"user"` or `"project"`. |
| `plugin:GetSetting(key, default)` | JSON-serializable setting value, or `default`. |
| `plugin:SetSetting(key, value)` | Store a JSON-serializable value (nil removes). Persisted per user per plugin; survives reloads/updates; 16 KiB serialized cap per plugin. |

Settings are stored in Studio user config keyed by scope + plugin id; project
scope keys include the project path hash.

### `studio` functions

| Call | Capability | Behaviour |
|---|---|---|
| `studio.CreatePanel{title, dock, content, on_event}` | `studio_ui` | Create a docked panel; returns a panel handle. `dock` is `"left"`, `"right"` (default), `"bottom"`, `"tabbed"` or `"floating"`. `content` is a widget node or non-empty array of nodes. Returns a handle with `Handle` (string id), `:Destroy()`, `:SetTitle(text)`, `:SetContent(tree)`, `:Update(widget_id, props)`. |
| `studio.Toolbar:AddButton{text, tooltip, on_click}` | `studio_ui` | Add a toolbar button; returns a handle with `:Destroy()`. |
| `studio.Menus:AddItem{menu, label, on_click}` | `studio_ui` | Add a menu item under `menu`; returns a handle with `:Destroy()`. |
| `studio.Notify(text, level)` | `studio_ui` | Post a notification (`"info"` default, `"warn"`, `"error"`; `"warning"` is accepted as `"warn"`). |
| `studio.Log(...)` | none | Write a `[plugin:<id>]` log line (arguments joined, 1024-byte cap, rate limited). |
| `studio.Prompt{title, message, default}` | `studio_ui` | Host text prompt; returns the string or `nil` if cancelled. |
| `studio.Confirm{title, message}` | `studio_ui` | Host confirm dialog; returns a boolean. |
| `studio.GetTheme()` | none | Read-only Studio dark palette: `background`, `surface`, `surfaceAlt`, `border`, `text`, `textMuted`, `accent`, `accentText`, `danger`, `warning`, `success`, `inputBackground` (hex strings). |
| `studio.HasCapability(name)` | none | Whether `name` is effectively granted. |
| `studio.GetService(name)` / `studio.GetRoot()` | `studio_scene_read` (or write) | Same node handles as the script API (`Workspace`, `ReplicatedStorage`, etc.). |
| `studio.Selection:Get()` | `studio_scene_read` | Selected entity handle or `nil`. |
| `studio.Selection:Set(handle_or_id_or_array)` | `studio_scene_write` | Select one or more entities (or clear with `nil`); notifies `SelectionChanged`. |
| `studio.Selection:Connect(fn)` / `:Once(fn)` / `:Wait()` | none | Unified signal API bound to `SelectionChanged`; callbacks receive the selected handle or `nil`. |
| `studio.Assets:List(filter)` | `studio_scene_read` | Sorted relative names in the project asset store matching a case-insensitive filter (empty = all; capped at 1000). |
| `studio.Assets:Import(nil_or_"dialog"_or_picked_path, {name=...})` | `studio_project_write` (plus `studio_files_read` for picked paths) | Copy a dialog-picked file into the project asset store. Returns the imported asset name. If `name` is omitted the sanitized source filename (including its extension) is used; collisions become `<stem>_<sha8><ext>`. Max 64 MiB. |
| `studio.PickFile(spec_or_mode)` | `studio_files_read` / `studio_files_write` | Host file dialog. `spec` = `{title, mode="read"|"write"|"save", filter}`; returns a picked path string or `nil`. Only paths returned by `PickFile` can be passed to `ReadFile` / `WriteFile`. |
| `studio.ReadFile(picked)` / `studio.WriteFile(picked, content)` | `studio_files_read` / `studio_files_write` | Read/write a previously picked path (1 MiB cap). Any other path raises `ERR_INVALID_ARG`. |
| `studio.ReadProjectFile(rel)` / `studio.WriteProjectFile(rel, content)` | `studio_project_write` | Read/write a file relative to the open project (no traversal, no absolute paths, 1 MiB cap). The path must remain canonical and strictly inside the project root: symlinks, junctions/reparse points, drive/stream paths, control or reserved characters and Windows device names are rejected; reads open the file without following links. |
| `studio.HttpGet(url)` | `studio_network` | Host GET for `https://` URLs only (max 2048 bytes). The host and every DNS result must be a public internet address (loopback, private, link-local, CGNAT, multicast/reserved, documentation and localhost/numeric-shorthand hosts are rejected); the validated address is pinned for the connection while TLS still verifies the certificate against the URL host. Returns the response body string; response max 1 MiB; timeout 10 s; only default headers are sent (no `Authorization` / `Cookie`), no proxy, redirects are not followed (3xx is an error), no raw sockets. |
| `studio.CopyToClipboard(text)` / `studio.GetClipboard()` | `studio_clipboard` | Clipboard round-trip (256 KiB cap). |
| `studio.BeginUndo(label)` / `studio.EndUndo()` | `studio_scene_write` for edits | Explicit undo grouping: all edits made between the two calls become one undo entry. |
| `studio.RoomOpened`, `studio.RoomClosed`, `studio.SelectionChanged`, `studio.PlayModeStarted`, `studio.PlayModeStopped` | none | Signals with `:Connect` / `:Once` / `:Wait` (max 32 listeners per signal); also grouped under `studio.Signals.<Signal>`. |

#### Scene node and component semantics

Plugin scene API uses the same node handles as the script API
(`GetChildren()`, `GetDescendants()`, `FindFirstChild()`,
`GetFullName()`, `GetAttribute()`, `SetAttribute()`, `IsA()`,
`CreateChild()`, `Destroy()`, `GetComponent()`, etc.), with two important
rules:

- `node.Name` is a **read-only string** property. Assigning `node.Name` raises
  "node properties are read-only; use attributes or component tables".
- To **rename**, use the component proxy:
  `node:GetComponent("Name").Value = "NewName"` (requires
  `studio_scene_write`; reading `.Value` requires `studio_scene_read`).
- `node:GetComponent("Transform").Position = {x=..., y=..., z=...}` and other
  component writes require `studio_scene_write` and are captured by undo
  transactions / rollback.
- Entity ids are ECS entity ids, so edits sync immediately with the Hierarchy,
  Inspector and selection. Id 0 is a valid entity (the default Baseplate).
- Plugins may edit/destroy scene entities (no owner) and their own spawns;
  other scripts' spawns remain ownership-protected.

### Widget callbacks and event payloads

- Widget `on_click` → event `"click"`; `on_change` → `"change"`;
  `on_submit` → `"submit"`.
- A widget callback receives a payload table:
  `{ handle = <panel handle string>, widget = <widget id>, event = <event name>, value = <JSON value> }`.
- A panel-level `on_event` callback receives
  `{ handle = <panel handle string>, event = <event name>, value = <JSON value> }`.
- `panel:Update(id, props)` merges `props` into the widget's props (JSON
  `null` removes a property). Adding `on_click` / `on_change` / `on_submit` in
  `props` replaces that callback (a function), or removes it with `nil`.
  `Update` touches the panel; the Qt shell rebuilds the panel's widgets on the
  next frame from the stored tree. Input values are kept in the tree's
  `value` props, so write a typed value back with
  `panel:Update(input_id, { value = text })` when a later action updates the
  same panel (the examples show this pattern).

## 7. Declarative widget tree

No custom GL/Qt drawing: a panel's content is a tree of plain tables.

```lua
panel = studio.CreatePanel({
    title = "My Panel",
    dock = "right",
    content = {
        type = "Column",
        id = "root",
        children = {
            { type = "Label", id = "status", text = "Ready" },
            { type = "TextInput", id = "name", value = "", placeholder = "Name",
              on_change = function(ev) last = tostring(ev.value or "") end },
            { type = "Button", id = "go", text = "Go", on_click = function(ev)
                panel:Update("status", { text = "Hello, " .. tostring(last) .. "!" })
            end },
        },
    },
})
```

Node schema: `{ id, type, props?, events?, children?, ...shorthand props }`.
Any non-reserved key is stored as a prop (e.g. `text`, `value`,
`placeholder`, `on_click`). Every node gets an auto id (`w1`, `w2`…) when `id`
is omitted; widget ids must be unique within a panel for `Update` to find the
right node (first match in depth-first order).

| Type | Props | Events | Notes |
|---|---|---|---|
| `Panel` | layout props | — | Container group. |
| `Row` / `Column` | spacing/alignment props | — | Horizontal / vertical layout containers. |
| `Label` | `text` | — | Read-only text (selectable). |
| `Button` | `text` (`"Button"` default), `tooltip` | `on_click` | Sends `"click"` with an empty/optional value. |
| `TextInput` | `value`, `placeholder` | `on_change`, `on_submit` | Single-line text field; fires `"change"` on edits. |
| `TextArea` | `value`, `placeholder` | `on_change` | Multi-line text area. |
| `Checkbox` | `text`, `value` (boolean) | `on_change` | Fires `"change"` with the boolean state. |
| `Slider` | `value`, `min`, `max`, `step` | `on_change` | Numeric slider; fires `"change"` with the number. |
| `Dropdown` | `options` (array), `value` (selected index/string) | `on_change` | Selects one option. |
| `List` | `options` (array), `value` | `on_change` | Selection list. |
| `Separator` | — | — | Horizontal rule. |
| `Spacer` | — | — | Flexible empty space. |

Hard limits on panel content: **200 nodes**, **16 levels** of nesting,
**128 KiB** serialized content per panel, **16 KiB** per widget's props (a
violation raises `ERR_LIMIT` / `ERR_INVALID_ARG`). The panel tree is
sanitized/serialized by the host before reaching the Qt renderer.

Qt Studio renders panels as `QDockWidget` docks in the requested area using
the Studio dark theme; dock layout/geometry persists with Studio's window
layout (`QMainWindow::saveState` / `restoreState`), separate from plugin
settings. Widgets are focusable and use their visible text as accessible
names; buttons/checkboxes/dropdowns support keyboard activation. Panels are
removed automatically when the plugin is disabled/unloaded or the panel handle
is destroyed.

Icons/images: only files inside the plugin package (PNG/SVG) with the
`icon` manifest field (512 KiB cap). There is no arbitrary host image path.

## 8. Host integration (Qt, headless)

- **Core:** `studio_plugin_package.cpp` (manifest, path rules, hash, zip
  read/write), `studio_plugins.cpp` (`PluginManager`: discovery, state,
  consent, sandbox lifecycle, hooks/signals, UI records, undo, quarantine,
  hot reload, console commands), `studio_plugin_api.cpp` (`studio`/`plugin`
  globals and widget validation), `studio_plugins.hpp`.
- **Qt Studio (`studio_qt_plugins.cpp`):** Plugins dock/menu (list with
  name/version/scope/status/declared/granted capabilities/last error; enable,
  disable, reload, remove, open folder, view logs), install dialog and
  drag-drop, consent dialogs, docked panels and widget renderer, toolbar/menu
  contributions, prompt/confirm/file dialogs, clipboard, WinHTTP GET (loaded
  at runtime), console wiring, project reconfigure, Play/selection sync.
- **Configuration:** `CRUMBLT_STUDIO_CONFIG_DIR` overrides the user config
  directory for tests/portable runs. Plugin state is `plugin_state.json` and
  packages live under `plugins/`; project plugins live under
  `<project>/plugins/`.

## 9. Deterministic packaging

`plugins package <dir>` (or "Create package…" in the Qt Plugins dock):

1. Validates the folder (manifest, path rules, file caps, icon, entry).
2. Writes `directory.crumblt-plugin` (or the explicit output path) as a
   stored (uncompressed) ZIP with entries sorted by relative path and fixed
   timestamps/metadata (DOS time 0, date 0x0021), so the bytes and SHA-256
   hash are reproducible across runs and machines for the same tree.
3. Prints the archive path; the hash equals the canonical package hash.

Extraction accepts only stored entries, rejects encrypted/unsupported entries,
CRC mismatches, path traversal, duplicate/forbidden files, expansion beyond
2 MiB and more than 500 entries.

## 10. Testing and verification

- **Unit tests (`tests/tests.cpp` block 17):** manifest strict validation
  (bad id/version/studio_api/capability/path/entry/unknown key/limits),
  path rules, forbidden executable rejection, deterministic package
  hash/zip round-trip/extract, dev/zip install, consent and re-consent,
  all eight capabilities' API surface (settings, theme, clipboard, dialogs,
  HTTP hook, selection read/rename/transform, asset import/list, project
  files + traversal rejection, picked files + unpicked rejection, pending
  `task.wait`), console commands, toolbar/menu/widget/panel events, explicit
  and automatic undo grouping + rollback, failing callback error rollback,
  Play hooks/signals and blocked writes, selection/room signals,
  settings/consent persistence across managers, disable cancelling waits,
  read-only capability denial with no mutation, runaway limit termination,
  5-error quarantine, hot-reload success/failure keeping the last good
  instance/re-consent, and remove cleanup.
- **Example tests (block 17b):** every `plugins/examples/<id>` validates and
  the three shipped examples run end-to-end against a live scene (hello
  panel greet, scene stats refresh, batch rename + single undo).
- **Headless Studio (`--headless`):** plugin self-check loads a temp dev
  plugin, verifies entry execution, panel/toolbar/menu registrations,
  console commands, scene read/write with and without capabilities, error
  isolation, Play hooks/blocking, unload cancelling `task.wait`, dev install
  and hot reload, deterministic packaging and zip install, tamper rejection
  and removal; reports `[Studio] Plugins: ok (...)`.
- **Not covered automatically:** windowed Qt interactions (dock/undock/restore
  across restart, keyboard activation details, consent dialog visuals, drag
  and drop) are a manual checklist because the build/test environment is
  headless; WinHTTP requests are only unit-tested through the network hook.

## 11. Example plugins

| Example | Capabilities | Demonstrates |
|---|---|---|
| [hello-panel](../plugins/examples/hello-panel/) | `studio_ui` | Panel with `Label`, `TextInput`, `Button`, `panel:Update`, notification and log. |
| [scene-stats](../plugins/examples/scene-stats/) | `studio_ui`, `studio_scene_read` | Read-only Workspace enumeration, selection signal, read-only text area. |
| [batch-rename](../plugins/examples/batch-rename/) | `studio_ui`, `studio_scene_read`, `studio_scene_write` | Undo-grouped batch rename through `GetComponent("Name").Value`. |

Each example has its own `plugin.json`, `main.luau` and README; see
[plugins/examples/README.md](../plugins/examples/README.md) for install steps.

## 12. Out of scope (M8) and known limitations

- **Not supported in M8:** WASM plugins, native C++ plugin ABI, marketplace /
  publishing / auto-update / signing, remote URL install, plugin sync,
  plugin-rendered custom viewport or 3D overlays, inter-plugin dependencies or
  shared modules, per-project plugin data inside room packages. `studio_api`
  is versioned so these can be added later.
- `HttpGet` is GET-only over HTTPS to public internet addresses, does not
  follow redirects, and sends no custom headers (no auth/cookie forwarding).
  `http://`, localhost, loopback, LAN, link-local/metadata and other
  non-public destinations are rejected.
- Scene undo snapshots do not include ScriptAttributes.
- Checksums detect corruption, not authorship; share packages manually and
  review the declared capabilities before consenting.
- The Qt HTTP transport and Qt panel interactions are not exercised by the
  headless automated suite (unit tests use host hooks); verify them manually
  in a windowed Qt Studio session.
