# Crumblt Platform Architecture

Status: current as of 2026-12-30, based on what is actually in this tree.
Supersedes the high-level picture in `Crumblt_Engine_Architecture_v3.1.pdf`
(2026-10-28) for anything that has moved since. Scripting details stay in
`Specifications/Scripting_API.md` and `docs/API_REFERENCE.md`.

## 1. What Crumblt is

A spatial game platform: a desktop **Studio** editor, a **room server** that runs
authoritative rooms, a **supervisor** that spawns and proxies rooms over HTTP and
WebSocket, a **client** with a Qt 6 Widgets UI shell over a `QOpenGLWidget` world
viewport (Qt 6 Widgets only), two small **launchers**, and a
static **website** backed by Supabase. Logic on entities runs in sandboxed **WebAssembly
(Wasmtime)** or **Luau** scripts.

Supported platform today: **Windows** (SChannel TLS, Wasmtime binary is Windows-only).
C++20, CMake 3.20+.

## 2. Repository layout

| Path | Role |
|---|---|
| `src/core` | Shared library: math, ECS + snapshot, room schema/state, JSON/IO, identity/tokens, crypto (SHA-256), HTTP client, WebSocket + TLS, WASM sandbox + host ABI, Luau sandbox, physics, render helpers (shaders, shadows, AA, post-FX, software RT, quality tiers), Supabase client, native plugin loader. |
| `src/studio` | Editor. Qt 6 Widgets shell + `QOpenGLWidget` viewport (single binary, including headless/automation entry points). |
| `src/server` | Room server (ENet UDP with WebSocket expected-path framing, ECS world, replication, script runtimes). |
| `src/supervisor` | HTTP API (`/api/v1/...`), `/room/<id>` tunnel, room process spawning, registry/tokens/audit. |
| `src/client` | Game client: Qt 6 Widgets shell (login, room browser, handshake, `QOpenGLWidget` world viewport + overlays) and shared `WorldRuntime` (see section 10). |
| `src/qt_common` | Shared Qt 6 theme (`crumblt_qt_theme.hpp`) used by the Qt Studio and Client shells. |
| `src/launcher` | `crumblt-launcher-client` and `crumblt-launcher-studio`: download and launch versioned zips from `latest.json`. |
| `tests` | Unit/integration test binary (`crumblt-tests`). |
| `web` | Static site (GitHub Pages / plain Node static server) and Supabase SQL patches. |
| `assets` | Sample models/textures (`sample_crate`, `sample_checker.png`). |
| `scripts` | Demo WASM/Luau scripts and `script_manifest.json`. |
| `docs` | Dated design/implementation notes (world structure amendment, replication lag fix, console, WASM reload, gravity, join URL scheme). |
| `third_party` | Luau sources, Qt license texts/notice. |
| `native` | Native plugin sample/README. |
| `Specifications` | This spec, scripting API, older PDFs. |
| `legal` | Draft policy documents. |

## 3. Runtime topology

```
 launcher-client / launcher-studio
        | reads latest.json, downloads + sha256-checks versioned zip
        v
 %LOCALAPPDATA%\Crumblt\<app>\<version>\   (installed apps)

 crumblt-studio (Qt)  --edits--> rooms/<name>.json, scripts/*.luau, assets
        |  Play Mode (embedded)      |  Publish -> POST /api/v1/rooms/upload
        v                           v
   in-process play world      supervisor (HTTP API + /room/<id> tunnel)
                                    | spawns / tracks
                                    v
                               crumblt-server (one per active room)
                                    ^ ENet/UDP (WebSocket-framed through tunnel)
                                    |
                               crumblt-client (Qt 6 Widgets + QOpenGLWidget)

 website crumblt.com (static) <-- Supabase Auth/Postgres (anon key + RLS)
        |  downloads zips from public-releases/ on GitHub Releases
```

- **Studio** embeds Play Mode for local play; publishing uploads the room to the supervisor.
- **Supervisor** owns room registry, bearer/device tokens, admin scopes, and an append-only audit log; room servers bind locally and are reached through the supervisor tunnel at `/room/<id>` (the server sets that WebSocket expected path).
- **Client** talks either directly to a server (`--ip/--port`) or through the supervisor (`--supervisor`, `--room`, tokens), plus headless CLI paths for tests.

## 4. Studio

### 4.1 UI shell
- **Qt 6 Widgets** (required; Qt >= 6.5 Widgets/OpenGLWidgets/OpenGL; reference kit Qt 6.12.1 LTS + MinGW 15.1, Release, dynamic link).
- One binary:
  - `crumblt-studio` — Qt shell (`main_qt.cpp`, `studio_qt_window.*`, `studio_qt_panels.cpp`, `studio_qt_viewport.cpp`, `studio_headless.cpp`): menus, docks (Hierarchy, Assets, Inspector, Developer Console, Script Editor), custom on-theme dialogs (Publish, Log In, Save Project, Import Asset, Open Project, Controls, About), `QOpenGLWidget` viewport with picking/gizmo/drag-drop. Owns `--headless`, `--capture-quality`, `--capture-rt`, `--duration`, `--frames`, `--aa` natively.
- Theme follows the website V1 (shared with the Qt client via `src/qt_common/crumblt_qt_theme.hpp`): near-black surfaces, red accent, thin seams, 2 px rounding.
- Dev/automation hooks in the Qt exe: `CRUMBLT_QT_GRAB=<png>` (+ `CRUMBLT_QT_GRAB_MS`) for window grabs, `CRUMBLT_QT_ACTION=<publish|login|open|saveas|import|about|controls>` to open a dialog at launch.

### 4.2 Editor model (`studio_*.*`, shared by both shells)
- `studio_types.hpp`, `studio_scene.*`: entity list, selection, hierarchy tree, services (Workspace, Lighting, ...), quick-add (`+ Part`, `+ Sun`, `+ Luau Script`, lights, post effects).
- `studio_render.*`: GL renderer for the editor viewport using the core render helpers.
- `studio_project.*`: room JSON load/save, project file listing (`rooms/*.json`, skipping supervisor bookkeeping `registry.json` / `tokens.json`), subpath safety, asset import, script file writes.
- `studio_console.*`: Developer Console — inspect/edit entities, run Luau snippets, tools/safety checks; works in headless mode too.
- `studio_play.*`: in-editor Play Mode.
- `studio_publish.*`: upload to supervisor `/api/v1/rooms/upload` with a bearer token (Supabase-backed account bridge `/api/v1/auth/account`, or guest device token `/api/v1/auth/device`), using the saved Supabase session at `%LOCALAPPDATA%\Crumblt\supabase_session.json` when present.
- `studio_headless.*`: headless self-tests (console, viewport/hierarchy/inspector rendering, quality/RT captures).

### 4.3 Format
Rooms and state are JSON (`rooms/<id>/room.json`, `state.json`, `status.json`); the ECS snapshot schema lives in `core/ecs/snapshot.hpp` + `room_schema.hpp`. Scripts are `.luau` or `.wat/.wast/.wasm`. Room JSON is capped at 16 MiB by the server helper limits.

## 5. ECS and room world

`core/ecs/components.hpp` — 16 components (`AttributeValue` is a helper value type, not a component):

| # | Component | Purpose |
|---|---|---|
| 0 | `Name` | Display name in hierarchy / saved rooms. |
| 1 | `Transform` | Position, quaternion rotation, scale. |
| 2 | `Mesh` | Geometry asset + material properties. |
| 3 | `Avatar` | Player identity, peer linkage, avatar visuals. |
| 4 | `AvatarAppearance` | Equipped avatar item IDs and colors. |
| 5 | `AvatarAnimator` | Client-side animation state (clip, playback, joint poses). |
| 6 | `Script` | Attached WASM/Luau logic (path or inline source). |
| 7 | `Space` | World/zone context, boundaries, environment rules. |
| 8 | `BoxCollider` | Static box/AABB collider in local space. |
| 9 | `UgcOwner` | Marks a script-spawned UGC prop (owner script, generation). |
| 10 | `Placement` | Hierarchy parent + service container (world structure amendment 2026-12-25). |
| 11 | `SunField` | Room key light as a placeable object. |
| 12 | `PostEffect` | Full-screen post-processing driven by script/editor. |
| 13 | `Light` | Placeable light source with no renderable geometry. |
| 14 | `ScriptAttributes` | Per-node typed attribute values (API v2). |
| 15 | `ClassTag` | Hierarchy class tag for nodes without a component archetype. |

The reflection/serialization schema (`component_schema.hpp`) covers 12 component types: `Transform`, `Mesh`, `Avatar`, `Script`, `Space`, `Name`, `BoxCollider`, `UgcOwner`, `Placement`, `SunField`, `PostEffect`, `Light`. `AvatarAppearance`, `AvatarAnimator`, `ScriptAttributes` and `ClassTag` are runtime/derived components stored outside the generic schema.
Supporting: `component_schema.hpp` (reflection/serialization), `entity_class.hpp` (class ids), `snapshot.hpp` (world capture, delta, filtering, interest management, deterministic ordering).

## 6. Room server (`src/server`)

- **Transport**: ENet over UDP, with a WebSocket expected-path mode used behind the supervisor tunnel (`/room/<id>`). Channels: reliable for join/control, unreliable for snapshots.
- **Authority**: server owns the ECS world; clients send `join_request` (JSON, may advertise `binary_wire:1` for binary snapshots; late-join snapshot is always JSON), `move_delta` inputs, chat, and script events.
- **Replication**:
  - Per-peer `PeerReplicationState` holds a bounded history (64 snapshots, ~3.2 s at 20 Hz) of *filtered* snapshots sent to that peer; deltas baseline on the last sent snapshot, and a `resync_request` naming a tick can be answered from history before falling back to a full keyframe.
  - Wire snapshots pass through `is_replicated_entity` and `filter_snapshot_for_recipient` / `..._interest` (radius + hysteresis interest set). Δ-encoding per component; moved props carry only changed components.
  - Binary wire is opt-in per peer; JSON remains the default.
- **Physics**: `core/physics.hpp` — AABB colliders, `PlayerBody` grounded movement, gravity (see `docs/gravity.md`). Server steps movement; client sends relative deltas.
- **Persistence**: atomic snapshot saves of room `state.json`, periodic and on shutdown; `status.json` for live status counters (packets/bytes/visible entities per peer).
- **Scripts**:
  - Selection order: explicit `--script` / `--manifest` > active room `Script` components. Files in `scripts/` are module storage only (used by `require`, blocked WASM loads in the registry, and Studio/console tooling); they are never autoloaded. Luau scripts load the same way.
  - Per-script limits from `server_helpers.hpp`: room JSON 16 MiB, script 1 MiB, inline script 512 KiB, manifest 64 KiB, max 16 script runtimes, join payload 16 KiB, chat 8 KiB (512 chars text, 32 bytes sender), input 8 KiB.
  - File-backed scripts are mtime-polled each tick; a change swaps in a fresh sandbox (simple module swap, not state migration — see `docs/wasm-reload-2a.md`). Optional state blobs allow `on_serialize`/`on_deserialize` persistence across reloads.
  - `script_manifest.json`: per-script capability set, persistence flags, trusted native modules.
- **Server console** (`docs/server-console.md`) and self-tests (`self_tests.cpp`).

## 7. Scripting

Two runtimes coexist and share the same host context/capability model:

- **WASM** (`wasm_sandbox.hpp`, `wasm_host_abi.hpp`): Wasmtime (dynamic `wasmtime.dll`) with fuel limit and memory limit per sandbox. Lifecycle exports: `init`, `on_tick`, `on_user_enter`, `on_user_leave`, plus host ABI functions (hierarchy read/write, transform, spawn prop, events, state blob).
- **Luau** (`luau_sandbox.hpp`): additive runtime reusing the same capability model; `require` rules depend on script context (Server/Client/Module) and isolation level.
- **Capabilities**: `hierarchy_write`, events, etc., granted per script by the manifest; denied calls log and are no-ops. Internal self-tests use a null capability set.
- **Client script runtime** (`client_script_runtime.hpp`): the client loads and runs replicated/client scripts with its own capability subset and fuel limits, including `env.spawn_prop` for client-owned UGC props with generation tracking.
- **API v2** (`Scripting_API.md`, `docs/API_REFERENCE.md`): authoritative surface; attributes (`ScriptAttributes`), events, hierarchy path API, and typed `RemoteEvent`/`RemoteFunction` remotes (client↔server calls are implemented). Deferred by design: attribute persistence/network and WASM path/object handles.

## 8. Renderer

Shared GL helpers in `src/core/include/crumblt/core/`:

- **Quality tiers** (`render_quality.hpp`): `Primitive`, `Standard`, `RayTraced` (aliases parsed: raytraced/ray-traced/rt/2 ...). Global sun direction/intensity/color/shadow toggle.
- **Shaders** (`shader_gl.hpp`): GLSL pipeline alongside a fixed-function fallback; PBR shading on Standard and RayTraced; Sun atmospheric sky.
- **Shadows** (`shadow_gl.hpp`): `ShadowMap`, directional shadow for the SunField; cast-shadow check in capture tests.
- **Anti-aliasing** (`aa_gl.hpp`, `post_gl.hpp`): Off / FXAA (contrast-gated spatial) / Dynamic (FXAA + temporal supersampling with jittered projection, history reset on cut) applied before the Post FX chain.
- **Post FX** (`post_gl.hpp`): full-screen chain driven by `PostEffect`.
- **Software ray tracing** (`raytrace_gl.hpp`): CPU-side BVH scene + GLSL shading, used by the RayTraced tier for traced shadows/lighting.
- **Lit frame** (`lit_frame.hpp`): gathers per-frame lights (sun, `Light` entities) for both Studio viewport and client.

## 9. Supervisor (`src/supervisor`)

- **HTTP API** under `/api/v1`:
  - `GET /api/v1/health`
  - `POST /api/v1/auth/device`, `/auth/account`, `/auth/logout`, `GET /auth/me`
  - `GET/POST /api/v1/rooms`, `/api/v1/rooms/upload`, `/api/v1/rooms/<id>...`
  - `/api/v1/admin/rooms`, `/api/v1/admin/rooms/<id>`, `/api/v1/admin/token`
- **Auth model**: bearer tokens with scopes (`room:upload`, `room:join`, admin); account tokens verified through Supabase, guest device tokens; tier checks (own/take-down rules) on admin and join. Privileged/admin API access requires the admin API secret and is never authorized from peer-IP loopback alone; room publishes require a signed receipt shared between the supervisor, server and Supabase private settings.
- **Tunnel**: `/room/<id>` WebSocket proxy to the spawned room server with idle timeouts and TCP_NODELAY.
- **State**: `rooms/registry.json`, `rooms/tokens.json`, append-only audit log (`supervisor_start`, `auth_rejected`, `room_deleted`, `tunnel_rejected`, token issue events with hash prefix).
- **Processes**: `process.cpp` spawns/tracks room servers; `main.cpp` wires server + config.

## 10. Client (`src/client`)

- **Qt 6 Widgets shell** with a `QOpenGLWidget` world viewport, sharing the website V1 theme (near-black surfaces, red accent, thin seams, 2 px rounding; `src/qt_common/crumblt_qt_theme.hpp`). Requires Qt >= 6.5 Widgets/OpenGLWidgets/OpenGL (reference kit Qt 6.12.1 LTS + MinGW 15.1, Release, dynamic link).
- One binary:
  - `crumblt-client` — Qt shell (`main_qt.cpp`, `client_qt_window.*`, `client_qt_world.*`): login (account or guest device login) and remembered-session auto-login, room browser with upload / Start & Join, join handshake progress + cancel, and `WorldPage` overlays (chat log/input, join banner, session menu with Room/User/Entity/Joined/Quality/Anti-Aliasing/Resume/Leave Room/Quit). Owns the automation/headless flags `--headless`, `--capture-quality`, `--capture-rt`, `--self-test-gravity`, `--play-local`, `--studio`, `--latency-probe`, `--simulate-wasd`, `--duration`, `--max-packets`, `--drop-rate`, `--verbose-network` natively.
- Dev/automation hooks in the Qt exe: `CRUMBLT_QT_GRAB=<png>` (+ `CRUMBLT_QT_GRAB_MS`) for window grabs; `CRUMBLT_QT_ACTION=<guest|rooms|demo-rooms|handshake|demo-handshake|world|demo-world|login-error>` opens that state at launch (`guest` performs a live device login; demo states use local sample data). Auto-login is skipped while the action variable is set.
- `client_world.*`: stepwise `WorldRuntime` — input, chat, prediction, interpolation, render call, overlay state, exit. `run_world_loop` is the headless loop; `WorldPage` drives it interactively from a 60 Hz `QTimer`.
- `client_qt_world.*`: `WorldView` (`QOpenGLWidget`) and `WorldPage` overlays. `client_qt_window.*`: login/rooms/handshake pages and supervisor worker-thread calls. `client_login_helpers.*`: shared login/session helpers in `crumblt::client_login`.
- `client_session.*`: session state, handshake, snapshot application.
- `client_render.*`: GL renderer using the same core quality tiers/AA/shadow/RT helpers as Studio.
- `supervisor_client.*`: supervisor HTTP calls (device/account auth, room listing, upload, join).
- Client networking uses the WebSocket-framed ENet shim (`core/net_ws.hpp`); client sources never include `<enet/enet.h>` or link real ENet.
- Flags: the exe parses `--supervisor --room --name --chat --token --token-file --admin-token --bearer --bearer-file --upload --quality --aa` (and accepts direct `--ip/--port`), plus the automation flags above. Default packet-loss simulation is 0 (was 10%).

## 11. Launcher and releases

- `launcher_core.*`: fetch `latest.json` from `crumblt.com` / GitHub Releases over HTTPS only (approved hosts, redirects re-validated per hop, downgrade refused), parse entries `{version, client:{url,sha256}, studio:{url,sha256}}` with a strict numeric version grammar and required 64-hex SHA-256 checksums, download zip to `%LOCALAPPDATA%\Crumblt` (length + read failure checked), verify SHA-256, extract into a direct child versioned folder, record `.crumblt-zipsha256`, launch exe, register in Add/Remove Programs. Manifests with an older version than installed never replace the working install.
- `public-releases/latest.json` is tracked; zips are built by `package_release.ps1` and uploaded by `publish_release.ps1`.
- `package_release.ps1`: bundles the Qt Studio (`build/qt/src/studio/crumblt-studio.exe`) and Qt Client (`build/qt/src/client/crumblt-client.exe`), both required (for each: Qt exe, `wasmtime.dll`, `SDL3.dll`, `windeployqt` Qt runtime + plugins, MinGW runtime from the Qt kit, LGPLv3/GPLv3 texts + `QT-NOTICE.txt`, `THIRD_PARTY_NOTICES.txt`, README, avatar files + notices); both zips are validated against an exact allowlist and required-file list; also produces the stable `crumblt-launcher-setup.zip` and writes `SHA256SUMS.txt`. Version defaults to the value in `web/public/latest.json` and must match the CMake project version. `-QtBin`, `-QtCompilerBin`, `-ClientBuildDir`, `-StudioBuildDir`, `-LauncherBuildDir`, `-OutDir` override paths.
- `publish_release.ps1`: validates the version, notes (`public-releases/v<version>-release-notes.md` or `docs/releases/v<version>.md`), existing zips and `SHA256SUMS.txt`, uploads assets then the manifest atomically to `public-releases/latest.json` + `web/public/latest.json`, mirrors the launcher zip into `web/public/downloads/`, and runs `node scripts/check_web_assets.mjs --require-launcher`. `-ValidateOnly` runs all local validation without uploading.

## 12. Web and Supabase

- `web/`: dependency-free Node static server (`server.js`), optional local run `npm start`; deployed static to GitHub Pages at https://crumblt.com.
- Pages: `index` (landing), `download`, `docs`, `login`, `dashboard`, `profile`, `admin`; shared `styles/global.css` (V1 theme), `auth.js`, `config.js` (anon key only), `version.js`.
- **Supabase**: accounts in Supabase Auth; data in Postgres. Browser uses only the anon public key; RLS protects rows; `service_role` key is never shipped or committed.
- **Schema patches** (idempotent, in `web/supabase/`): `phase3_schema.sql` (profiles, games, friendships), then `username_email_patch`, `age_gate_patch`, `avatar_patch`, `badges_patch`, `coins_patch`, `dashboard_patch`, `moderator_patch`, `play_history_patch`, `punishments_patch`, `termination_patch`, `admin_patch`. Applying them is a manual/idempotent SQL step in the Supabase project.
- **Crumbl Coins**, badges, moderation (moderator/admin roles, punishments with human-readable messages, termination, age gate) live in these tables + RLS.
- Admin page is intentionally non-realtime (no live updates) — declined by product owner.

## 13. Build, CI, packaging

- Root `CMakeLists.txt`: requires Qt 6 (Widgets, OpenGLWidgets, OpenGL; no fallback UI); options `CRUMBLT_WARNINGS_AS_ERRORS`, `CRUMBLT_SANITIZERS`, `CRUMBLT_ALLOW_PLAINTEXT_REMOTE` (dev only; plaintext non-loopback refused by default), `CRUMBLT_BUILD_TESTS`; CMake FetchContent pins ENet, EnTT, wasmtime binary, SDL3.
- Windows windowed executables (`WIN32_EXECUTABLE`); CLI flags attach the parent console.
- Qt reference build: `cmake -S . -B build/qt -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=C:/Qt/6.12.1/mingw_64 -DCMAKE_CXX_COMPILER=C:/Qt/Tools/mingw1510_64/bin/g++.exe -DCMAKE_C_COMPILER=C:/Qt/Tools/mingw1510_64/bin/gcc.exe`, then `cmake --build build/qt -j 8`. Do not mix the standard `C:/mingw64` runtime DLLs with a Qt kit build (entry-point mismatch).
- CI (GitHub Actions `build.yml`, Windows runners, actions pinned to commit SHAs):
  - **lint**: web asset/manifest checks, `node --check` on all JS/MJS, PowerShell parse of all scripts, manifest version matches CMake project version.
  - **build-msvc**: Qt 6.12.1 MSVC kit, configure with `CRUMBLT_WARNINGS_AS_ERRORS=ON`, build and ctest.
  - **build-mingw-package**: MSYS2 MinGW64 + Ninja + Qt 6.12.1 `win64_mingw`, build, ctest, `package_release.ps1`, `package_selfhost.ps1`, and `publish_release.ps1 -ValidateOnly` (packaging end-to-end without uploading).
- Tests: `crumblt-tests` must run with the server/client/SDL3 and Qt/MinGW bin directories on PATH and from the repo root (it loads `scripts/` relative to cwd); `ctest --test-dir build/qt` without those env/cwd settings fails at DLL load, which is a harness/runtime-path behavior rather than a code failure.

## 14. Licensing

- Project code: **PolyForm Noncommercial 1.0.0** (`LICENSE`).
- Qt: **LGPLv3**, unmodified and dynamically linked; Qt DLLs/plugins ship beside `crumblt-studio.exe` and `crumblt-client.exe`, with `LICENSE.Qt-LGPLv3.txt`, `LICENSE.Qt-GPLv3.txt`, and `QT-NOTICE.txt` (source at download.qt.io, replaceable Qt files).
- Third-party: Luau (MIT), Lua (MIT), SDL3 (zlib), ENet (MIT), EnTT (MIT), Jolt Physics (MIT), Wasmtime (Apache-2.0 with LLVM exception), stb (MIT/public domain), MinGW-w64 runtime (GPLv3 with GCC Runtime Library Exception) — see `third_party/`, `native/`, and per-bundle `THIRD_PARTY_NOTICES.txt`.
- Avatar models: `assets/models/avatar/blocky_avatar.glb` and `avatar_animated_v3.glb` are supplied project assets with unverified provenance/redistribution terms; each carries a `.NOTICE.txt` and that status is repeated in `THIRD_PARTY_NOTICES.txt`. Confirm or replace them before a public release.

## 15. Known constraints and deferred work

- **WASM path/object handles** and attribute persistence/network are deferred.
- **OpenGL on-screen presentation** could not be visually confirmed in the remote session used for the Qt Studio/client overhauls (Qt GL windows and SDL GL both presented black/white on that host); Qt Widgets-only rendering, `QWidget::grab()` captures (including the client `QOpenGLWidget` content), injected clicks/keys, and the GL capture checks (`--capture-quality`, `--capture-rt`) worked. Verify live on-screen rendering and input on a normal desktop GPU.
- Binary wire snapshots are opt-in; JSON remains the default and the late-join snapshot is always JSON.
- Web admin has no realtime/live updates by design.
- Linux/macOS builds are not supported.
