# Developer Console — Phase 2a

Toggle with `~`, the Edit menu (**Developer Console**), or the toolbar **Console (~)** button.
Output lines are structured (`info` / `output` / `warn` / `error`). Up/Down browses history, Tab
completes commands, entity names, components, rooms, and script paths. Passing `--json` to a
command emits one JSON object per line with `command`, `level`, and `message`.

## Safety

- Destructive commands (`delete`/`rm`, `load`, `room <name>`, `new`) require `confirm`, or an
  explicit `--force` (which is also how a confirmed command is re-run).
- World mutation commands are disabled while Play Mode is active.
- Console `save <path>.json` accepts any folder (relative or absolute);
  the target must end with `.json`. (The Save modal's choosable folder is
  separate; `load` still lists the `rooms/` folder.)
- Script **Save Source to Module** must resolve inside `scripts/` with `.wat` or `.wasm`.
- Script execution uses the shared `crumblt::wasm::WasmSandbox` with the manifest capability
  allowlist, fuel limit, and 16 MiB memory cap.

## Phase 2a command surface

- Inspection: `help [command]`, `space` / `space info`, `entities` / `ls`, `inspect`,
  `components`, `selection`, `room` / `room info`, `history`, `echo`, `version`, `time`, `perf`
- Editing/selection: `spawn`, `delete` / `rm`, `rename`, `move`, `rotate`, `scale`,
  `attach`, `detach`, `select`, `deselect`, `focus`, `gizmo`, `gravity`
- Scripting: `script list`, `script load`, `script unload`, `script reload`,
  `script attach`, `script detach`, `script validate`, `script info`, `tick`
- Script-folder autoload: every `.wat` / `.wast` / `.wasm` module in `scripts/` is listed
  by `script list` and loaded automatically when Play Mode starts. Entities do not need a
  `Script` component to run scripts from that folder. Active entity `Script` components
  are loaded as well (file-backed components already loaded from `scripts/` are not run
  twice). `script reload` re-validates modules and requests a simple swap of every loaded
  Play Mode script.
- Rooms/play: `room <name>`, `save`, `load`, `new`, `autosave [on|off]`, `play`, `stop`,
  `restart`
- Validation/utilities: `validate`, `nancheck`, `clear`, `alias`, `quit`
- Aliases: `ls`, `rm`, `del`, `cls`, `?`
- C++ hook: `DeveloperConsole::register_command(name, help, fn)` (used by built-ins/tests;
  no public macro/WASM registration yet).

## Status since Phase 2b

- `script run` inline evaluation: deferred as planned; use
  `script load` + `script attach` + `tick`/`play` for WAT/WASM modules
  (still no inline eval surface; Luau server scripts run as entity
  `Script` components under the same lifecycle).

## Deferred

- Registration of console commands from macros or WASM modules.
- Client-side console toggle (console is Studio-only in 2a).
- Deeper validation/reflection beyond the hardcoded five MVP components and script-path checks.
