# Crumblt

A small spatial game engine: a Studio editor, a WASM-sandboxed room server,
a supervisor that spawns/proxies rooms over HTTP+WebSocket, and a client.
WASM scripts run in a fuel- and memory-limited Wasmtime sandbox.

## Layout

- `src/studio` — editor (Qt 6 Widgets shell + GL viewport, Play Mode; ImGui fallback)
- `src/server` — room server (ENet/WebSocket, ECS, WASM scripts)
- `src/supervisor` — HTTP API + `/room/<id>` tunnel proxy; owns rooms, tokens, audit log
- `src/client` — game client (Qt 6 Widgets shell + GL viewport for login/rooms/handshake/in-world overlays; ImGui/SDL fallback)
- `src/core` — shared math/ECS/JSON/IO/identity/crypto/WASM sandbox
- `tests` — unit tests (`ctest`)

## Build (Windows, primary target)

Requires CMake 3.20+, a C++20 compiler (MinGW-w64 or MSVC), and network access
on first configure (dependencies are fetched and pinned in the root
`CMakeLists.txt`). TLS (`https`/`wss`) uses Windows SChannel, and the Wasmtime
binary download is Windows-only, so **Windows is the supported platform**;
Linux/macOS builds are not currently supported.

```powershell
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build -C Release
```

MinGW CMake may lack a CA bundle; if downloads fail certificate verification:

```powershell
$env:SSL_CERT_FILE = 'C:\Program Files\Git\usr\ssl\certs\ca-bundle.crt'
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
```

Avoid spaces in the build path — SDL's `windres` step breaks on them.

Options: `CRUMBLT_WARNINGS_AS_ERRORS=ON`, `CRUMBLT_SANITIZERS=ON` (GCC/Clang
Debug), `CRUMBLT_BUILD_TESTS=OFF`, `CRUMBLT_ALLOW_PLAINTEXT_REMOTE=ON` (dev
only; normally plaintext `http`/`ws` to non-loopback hosts is refused),
`CRUMBLT_UI_QT=ON/OFF` (default ON; Qt 6 Studio and Client UIs when Qt 6 is found).

## Studio UI (Qt 6)

With Qt 6 installed, CMake builds the Studio editor as two executables:

- `crumblt-studio` — Qt 6 Widgets shell (menus, docks, Hierarchy, Assets,
  Inspector, Developer Console, Script Editor) with a `QOpenGLWidget` viewport.
  Close to the website theme: near-black surfaces, red accents, thin seams.
- `crumblt-studio-legacy` — the previous Dear ImGui editor. It still owns the
  automation/console entry points (`--headless`, `--capture-quality`,
  `--capture-rt`); `crumblt-studio` forwards those flags to it and returns its
  exit code.

When Qt 6 is not found, or `-DCRUMBLT_UI_QT=OFF`, only the legacy editor is
built and keeps the name `crumblt-studio`.

Reference build with Qt 6.12.1 + MinGW 15.1 (Release only; Debug CRT mismatch
with Qt's release DLLs causes `0xC0000139` entry-point errors):

```powershell
$env:Path = "C:\Qt\6.12.1\mingw_64\bin;C:\Qt\Tools\mingw1510_64\bin;" + $env:Path
cmake -S . -B build/qt -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_PREFIX_PATH=C:/Qt/6.12.1/mingw_64 `
  -DCMAKE_CXX_COMPILER=C:/Qt/Tools/mingw1510_64/bin/g++.exe `
  -DCMAKE_C_COMPILER=C:/Qt/Tools/mingw1510_64/bin/gcc.exe
cmake --build build/qt -j 8
```

Run `build\qt\src\studio\crumblt-studio.exe` with Qt's `bin` and the MinGW
`bin` on `PATH` (or after `windeployqt` / `package_release.ps1`, which stages
the Qt runtime and LGPLv3 notices into the Studio zip).

Dev hooks: `CRUMBLT_QT_GRAB=<png>` (optionally `CRUMBLT_QT_GRAB_MS=<ms>`) saves
a `QWidget::grab()` screenshot of the window and exits; `CRUMBLT_QT_ACTION=<publish|login|open|saveas|import|about|controls>`
opens that dialog on launch for UI automation.

### Studio plugins (M8)

Qt Studio includes a **Plugins** dock (and menu) for sandboxed Luau editor
plugins: install a folder or `.crumblt-plugin` archive (or drag it onto the
window), review and consent to declared capabilities, enable/disable, reload,
remove, open the plugin folder and read plugin logs. Enabled plugins can add
dockable panels (declarative widget tree), toolbar buttons and menu items, and
edit the scene through undo-grouped transactions (blocked during Play Mode).
Each plugin runs in its own Luau sandbox with per-callback instruction/time
budgets, log rate limits and automatic quarantine after repeated errors; dev
installs hot-reload on save and keep the last good instance when a reload
fails.

The same operations are available from the Developer Console:
`plugins list|enable <id>|disable <id>|reload <id>|consent <id>|install <path> [--project]|package <dir>|remove <id>|undo|notifications|logs`.
The legacy ImGui Studio shows only the plugin list and console commands (no
plugin panels). Plugin packages, settings and state live in Studio user
config (`%APPDATA%/Crumblt/Studio`, override with `CRUMBLT_STUDIO_CONFIG_DIR`)
and project `plugins/`; nothing is written into rooms or snapshots.

See [docs/studio-plugins.md](docs/studio-plugins.md) for authoring, the
manifest and Luau API reference, permission table, packaging and tests, and
[plugins/examples](plugins/examples/) for three runnable examples.

### Using the GUI Editor

The **GUI Editor** dock edits the project's StarterGui (the UI every player
receives when they join):

1. Pick `ScreenGui` in the Insert combo and click **Add**. A ScreenGui is the
   root of one on-screen UI layer; it is created under `StarterGui`.
2. Select the new ScreenGui in the GUI tree, then pick an element (`Frame`,
   `TextLabel`, `TextButton`, `TextBox`, `ImageLabel`, ...) and click **Add**.
   Elements are nested under the selected ScreenGui or container (a Frame can
   hold other elements). New elements start with a visible Size, Position and
   sample text, so they show up immediately in the viewport preview and in
   Play Mode.
3. Select an element and edit its properties in the GUI Inspector:
   **Transform** has Size/Position (`X s`/`X o` = X scale/offset, `Y s`/`Y o` =
   Y scale/offset; offsets are pixels, scale is a fraction of the parent),
   AnchorPoint, Rotation and ZIndex; **Appearance** has colors, transparency,
   border/radius; **Text** and **Image** appear for text/image classes;
   **Layout** holds UIListLayout/UIGridLayout/UIPadding/UIScale/constraints.
4. Use **Del / Dup / Copy / Paste / Up / Down** to organize the tree. Preview
   updates live in the viewport while editing; press **Play** to test in-game.
5. Scripts create or animate UI at runtime under
   `Players.LocalPlayer.PlayerGui` (or `gui.get_player_gui()`), using the
   `gui_*` capabilities; see `Specifications/Scripting_API.md` section 12.

World-space GUIs (`BillboardGui`, `SurfaceGui`) are inserted from the same
Insert combo and sized in the GUI Inspector.

## Client UI (Qt 6)

With Qt 6 installed, CMake builds the game client as two executables:

- `crumblt-client` — Qt 6 Widgets shell (login / Continue as Guest, room
  browser + upload, join handshake screens) with a `QOpenGLWidget` world
  viewport. Chat log/input, the join banner, and the in-game session menu are
  Qt widgets layered over the viewport. It shares the website V1 theme
  (`src/qt_common/crumblt_qt_theme.hpp`) with Studio.
- `crumblt-client-legacy` — the previous Dear ImGui/SDL client. It still owns
  the automation/headless flags (`--headless`, `--capture-quality`,
  `--capture-rt`, `--self-test-gravity`, `--play-local`, `--latency-probe`,
  `--simulate-wasd`, `--duration`, `--max-packets`, `--drop-rate`,
  `--verbose-network`); `crumblt-client` forwards those flags to it and
  returns its exit code.

The stepwise world loop lives in the shared `WorldRuntime`
(`client_world.*`), driven by either shell. When Qt 6 is not found, or
`-DCRUMBLT_UI_QT=OFF`, only the legacy client is built and keeps the name
`crumblt-client`.

Run `build\qt\src\client\crumblt-client.exe` with Qt's `bin` and the MinGW
`bin` on `PATH` (or after `package_release.ps1`, which stages the Qt runtime
and LGPLv3 notices into the Client zip).

Dev hooks: `CRUMBLT_QT_GRAB=<png>` (+ `CRUMBLT_QT_GRAB_MS`) works as for
Studio; `CRUMBLT_QT_ACTION=<guest|rooms|demo-rooms|handshake|demo-handshake|world|demo-world|login-error>`
opens that client state at launch (`guest` performs a live device login
against the configured supervisor; the demo states and `world` use local
sample data). Auto-login is skipped while `CRUMBLT_QT_ACTION` is set.

## Run

```powershell
# 1. Supervisor (prints a one-time Stage-1 admin token)
.\build\src\supervisor\crumblt-supervisor.exe --port 8080

# 2. Client with that token (upload needs room:upload; join needs room:join)
.\build\src\client\crumblt-client.exe --supervisor http://127.0.0.1:8080 --admin-token <token>
```

For the Qt build under `build/qt`, use `build\qt\src\client\crumblt-client.exe` with the same flags.

Supervisor flags (`--help` for all): `--rooms-dir`, `--max-upload-mb`,
`--idle-timeout`, `--no-auth` (**dev only — disables bearer auth**),
`--admin-token-ttl`.

## Auth (Stage 1)

Opaque CSPRNG bearer tokens; only SHA-256 hashes are stored (`rooms/tokens.json`,
owner-only). Scopes: `room:read`, `room:join`, `room:upload`, `room:admin`.
Public routes (`GET /api/v1/rooms`, redacted `/health`) need no token; mutations
need the matching scope. `POST /api/v1/auth/device` issues a guest join-scoped
token; `GET /api/v1/auth/me`, `POST /api/v1/auth/logout` (revokes).

Accounts (Phase 3): Supabase Auth owns credentials. The client/Studio sign in
there, then exchange the verified Supabase token at
`POST /api/v1/auth/account` — the supervisor re-verifies it against Supabase
itself (never trusting a body-claimed user/tier), derives the stable
`sb-…` supervisor id, and elevates to owner tier only for ids on the
host-local `--owner-allowlist` (`--supabase-url` / `--supabase-anon-key`
configure verification). The legacy `/auth/register|login|refresh` supervisor
routes were removed; account login lives in Supabase, not the supervisor.

## Self-hosted server

Prebuilt Windows bundles of the supervisor and room server are attached to
GitHub releases as `crumblt-selfhost-v<version>-win64.zip`. The bundle holds
`crumblt-supervisor.exe`, `crumblt-server.exe`, `wasmtime.dll`, the MinGW
runtime DLLs, licenses, and `README.txt` with setup steps (local quick start,
HTTPS reverse-proxy hosting, optional Supabase account login). Build it from
the repo with `package_selfhost.ps1`; full instructions live in
`docs/self-hosting.md`.

## Logging

Set `CRUMBLT_LOG_LEVEL=debug|info|warn|error` to filter core structured logs
(default `info`).

## Install

`cmake --install build --prefix <dir>` copies the executables (and
`wasmtime.dll` on Windows) to `<dir>/bin`.

## License

Crumblt is licensed under the PolyForm Noncommercial License 1.0.0 ([LICENSE](LICENSE), SPDX `PolyForm-Noncommercial-1.0.0`): free for non-commercial use — including personal, hobby, educational, research, and charitable use — but commercial use or sale requires separate written permission from the licensor. Vendored third-party code under `third_party/` keeps its own licenses (e.g. Luau under MIT, see `third_party/luau/lua_LICENSE.txt`).
