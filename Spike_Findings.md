# Room Hosting & Join Flow — Spike Findings

Date: 2026-12-21 (Windows host, MinGW `g++` via `build-local`)
Scope: `crumblt-supervisor`, room-ID mode in `crumblt-server`, client join
menu/handshake/world entry, and end-to-end verification against the existing
shared physics (`BoxCollider` static AABBs + player capsule).

All changes are uncommitted. User room files (`build/src/studio/rooms/Demo_Room.json`,
`Test_Room.json`) were only read, never rewritten. Release archive
`build/src/studio/Release Zips/Crumblt_Studio_V3.3_Public_Release.zip` was not
modified (SHA-256 still `6330271B68DD639EF4A9DE29AD0EB80E86CC21256E305DD08B664FE425A0B1D2`).

---

## 1. Architecture amendments

### Shared core (`crumblt-core`)
- Added strict JSON parser/serializer (`json.hpp/.cpp`), atomic file/IO/duration
  helpers (`io.hpp/.cpp`), deterministic identity helpers (`identity.hpp/.cpp`),
  ECS room-schema validator (`room_schema.hpp/.cpp`), and a blocking HTTP
  client/upload implementation (`http_client.hpp/.cpp`).
- `http_client` adds an `Expect: 100-continue` upload handshake so the supervisor
  can reject oversized uploads (413) before the body is streamed, and the client
  surfaces the supervisor's JSON error text instead of a broken-pipe error.
- `room_schema` now also rejects an empty `entities` array and a `Space` with
  `max_occupants <= 0` (matching Studio's validation rule).

### WebSocket transport (`crumblt-net`)
- Added `net_ws.hpp/.cpp`: an ENet-API-compatible transport shim backed by
  RFC 6455 WebSocket binary frames over TCP. The client and room server keep
  their existing snapshot/delta/join protocol and channel semantics; each
  WebSocket message carries a 1-byte channel prefix followed by the original
  payload bytes. `crumblt-client` and `crumblt-server` now link `crumblt-net`
  instead of `enet`; Studio Play Mode still links real ENet for local loopback.
- `ENetHost`/`ENetPeer`/`ENetPacket`/`ENetEvent` shims implement only the
  subset used by the remote client/server (connect, accept, service, send,
  broadcast, disconnect, packet create/destroy, host resolve). Server accepts
  upgrades on its TCP `--port`; client connects to the supervisor at
  `ws://<supervisor-host>:<port>/room/<id>` (direct `--ip/--port` uses path `/`).
- TLS: the C++ client has its own SChannel TLS client (`src/core/src/tls.cpp`),
  so `https://` supervisor APIs and `wss://` room tunnels work directly without
  relying on a plaintext-only client. TLS can still be terminated at a public
  tunnel edge (Cloudflare/tuzy/ngrok) that forwards HTTP/WebSocket bytes to the
  supervisor's single port; no per-room tunnel or router rule is required.
- **Join URL scheme rule** (implemented in `resolve_supervisor_endpoint` /
  `derive_ws_url` in `src/core/src/http_client.cpp` and documented in
  `http_client.hpp`):
  - supervisor `https://host` -> HTTPS API + `wss://host/room/<id>`
  - supervisor `http://host:port` -> HTTP API + `ws://host:port/room/<id>`
  - supervisor `wss://host` -> treated as HTTPS + `wss://` join URL
  - supervisor `ws://host` -> treated as HTTP + `ws://` join URL
  - bare `host[:port]` -> `http://` + `ws://` (local development default)
  - an `https://` or `wss://` address never yields plaintext `http://`/`ws://`;
    a TLS/certificate failure is surfaced as an error, never a silent downgrade.
  - The Join menu derives and displays this actual join URL (`Join URL:
    ws://.../room/<id>` or `wss://.../room/<id>`) for the selected/active room
    instead of showing the informational raw room port.

### `crumblt-supervisor` (new binary, `src/supervisor/`)
- Minimal HTTP API on `127.0.0.1:8080` by default:
  - `GET /rooms` → JSON array with `id, name, active, players, port, uploaded_by,
    last_active, active_tunnels, connected_tunnels` plus `status, faulted,
    quarantined, max_occupants, pid, uploaded_at, uploaded_ip,
    last_player_left_at` when relevant.
  - `POST /rooms/upload` → validated room JSON (raw `application/json` or
    `multipart/form-data`), generates `room_<unix>_<8hex>` IDs server-side,
    never uses the supplied filename as a path.
  - `POST /rooms/<id>/spawn` → spawns
    `crumblt-server --room <id> --rooms-dir <dir> --port <auto> --idle-timeout <n>`.
  - `POST /rooms/<id>/stop` → graceful stop (stdin `quit`, forced terminate fallback).
  - Extra helpers used by the client/tests: `GET /`, `GET /rooms/<id>`,
    `GET /rooms/<id>/status`.
  - WebSocket tunnel: `GET /room/<id>` with a WebSocket upgrade hijacks the
    client socket, validates the room is active/non-faulted/non-quarantined,
    connects to `127.0.0.1:<roomPort>`, replays the upgrade request, and
    forwards TCP bytes bidirectionally on a detached thread so the single
    supervisor HTTP loop (API, idle watchdog, spawn/stop) stays responsive.
    Non-upgrade requests get `426`; invalid/unknown/inactive rooms get
    `400`/`404`/`409`; unreachable room processes get `502`.
    Concurrent tunnels are capped by `--max-tunnels` (default `64`) and silent
    tunnels are closed after `--tunnel-idle-timeout` (default `300s`); hitting
    the cap returns `503 {"error":"tunnel capacity reached"}` and logs
    `event=tunnel_cap`. `GET /health` exposes `active_tunnels`, `max_tunnels`,
    and `tunnel_idle_timeout_seconds`. Detached tunnel threads use a
    mutex-protected audit sink and log `tunnel_open`, `tunnel_close`, and
    `tunnel_timeout` with byte counts and duration; each forwarded socket has a
    send timeout so a stalled reader can close its tunnel rather than leak a
    thread. Room idle enforcement is skipped while either supervisor or
    room-server tunnel counts are non-zero.
- Limits/defaults: `MAX_ROOMS=32`, upload cap `100 MiB` (`--max-upload-mb` /
  `--max-upload-bytes`; test override 1 MiB used below), disk quota `1024 MiB`,
  upload rate limit `10` per IP per `60s`, empty-room timeout `30m`
  (`--idle-timeout`), child memory cap `512 MiB`, CPU cap `50%`,
  `--max-tunnels 64`, `--tunnel-idle-timeout 300s`.
- Storage: `rooms/<id>/room.json`, `rooms/<id>/state.json`,
  `rooms/<id>/status.json`, `rooms/<id>/server.log`, `rooms/supervisor.log`
  audit log, `rooms/registry.json`; atomic writes go through `state.tmp`/rename
  helpers. Invalid/crashing room files are copied/moved to `quarantine/` with a
  `reason.txt`.
- Child isolation: Windows Job Objects (`KILL_ON_JOB_CLOSE`,
  `JOB_OBJECT_LIMIT_PROCESS_MEMORY`, CPU hard cap) in `process.cpp`; POSIX path
  uses `setrlimit` for memory/CPU. No cgroup/systemd integration was added or
  tested on this Windows host.
- Crash policy: first unexpected exit marks room `faulted`, copies files to
  `quarantine/<id>_<unix>_copy`, and does **not** auto-respawn. Manual spawn of a
  non-quarantined faulted room is allowed; a second crash within 300 s moves
  files into `quarantine/` and sets `quarantined=true`, blocking later spawns
  (409). Invalid `room.json` discovered at spawn is quarantined immediately (422).
- HTTP server improvements: checks `Content-Length` before sending
  `100 Continue`; rejects oversized requests with 413 directly; drains a bounded
  amount of already-sent body before closing to avoid a TCP reset hiding the 413
  from clients that do not wait for `100 Continue`.
- Supervisor removes stale `status.json` on spawn so a new child cannot inherit
  a previous process's `last_player_left_at` and be stopped immediately.

### `crumblt-server`
- `--room <id>` / `--room-id <id>` selects room mode under `--rooms-dir`;
  loads `rooms/<id>/room.json` and `rooms/<id>/state.json` (validates schema),
  seeds `state.json` from `room.json` when needed, and persists the full ECS
  state atomically (5 s periodic autosave + graceful shutdown flush).
- WebSocket-framed handshake (over `crumblt-net`): client sends `join_request {token, username}`; server derives
  `user_id = usr_<FNV64(room_id + 0x1f + token)>` and `player_slot`
  server-side (never trusts a raw client ID), rejects duplicate live identity
  and full rooms (`room is full (<n> max occupants)`), assigns deterministic
  per-room entity slot IDs, replies `join_accepted` then a fresh snapshot.
- Tracks `players`, `last_player_left_at`, and writes `status.json` (~250 ms or
  on change). Standalone/server-side idle check stays alive for the timeout
  then flushes and exits cleanly with 0; supervisor also enforces the same
  timeout and marks the room inactive.
- Avatars are connection-scoped: removed from registry and broadcast on
  disconnect/rejection; persistent `state.json` excludes avatars.

### Client (`src/client/`)
- New `join_menu.hpp/.cpp` using Dear ImGui + SDL3:
  - Supervisor host/port fields defaulting to `127.0.0.1` + `8080`; display
    name; room list auto-refreshing every 3 s; active/players/port/uploader
    badges; Join / Start & Join; Refresh. Join connects through the supervisor
    tunnel (`ws://<supervisor>/room/<id>`); the displayed room port is
    informational and is not required to be reachable from the client.
  - Local room JSON upload with progress bar (`sent / total bytes`) and server
    schema/validation errors shown in red; upload spawns no server until Join.
  - `Play Local / Studio` launches the Studio executable (found next to client,
    `../studio`, env `CRUMBLT_STUDIO_BIN`, or `build/src/studio`) and exits the
    client; `Quit`.
  - Persistent client token in `%LOCALAPPDATA%/Crumblt/client_token.txt`
    (override `--token` / `--token-file`), never sent as the final identity.
- `main.cpp` rewritten around the menu → handshake screen → world loop:
  - Handshake phases printed/shown as `connecting → connected; waiting for join
    acceptance → accepted as ...; waiting for snapshot → joined space ...
    entities=N`, with `Retry` / `Back to Menu` / `Cancel` / `Quit` and explicit
    `teardown_connection` on every failure/cancel/leave path (closes the
    transport host/peer and WebSocket socket, so no leaked socket/ghost avatar).
  - Headless/automation path supports `--supervisor`, `--room`, `--upload`,
    `--ip/--port`, `--play-local`, `--simulate-wasd` (logs 3-decimal
    `[WASD Physics]` positions), `--self-test-gravity`.
- World loop still uses shared `step_player` capsule/collider physics for local
  prediction and accepts server-authoritative avatar transforms.

---

## 2. Build

```
cmake --build build-local --target crumblt-supervisor crumblt-server crumblt-client -j 4
```

Final rebuild after the upload/413 changes:

```
[1/6] Building CXX object src/supervisor/CMakeFiles/crumblt-supervisor.dir/src/http_server.cpp.obj
[2/6] Building CXX object src/core/CMakeFiles/crumblt-core.dir/src/http_client.cpp.obj
[3/6] Linking CXX static library src\core\libcrumblt-core.a
[4/6] Linking CXX executable src\supervisor\crumblt-supervisor.exe
[5/6] Linking CXX executable src\server\crumblt-server.exe
[6/6] Linking CXX executable src\client\crumblt-client.exe
```

Test artifacts/logs are under
`C:\Users\User\AppData\Local\Temp\opencode\crumblt_e2e\final\`.
Test fixture: `final\crate_wall.json` (baseplate collider `half_extents
[0.5,0.5,0.5]`, scale `[100,1,100]` at `(0,-0.5,0)`, spawn point `(0,1,4)`,
long crate wall `id=2` at `(0.5,0.5,1.625)` scale `[9,1,1.25]` with static
collider, return wall `id=3` at `(2.9,0.5,3.5)` scale `[1,1,2.5]`, max
occupants 8). The wall's near face at `z=2.25` + capsule radius `0.4` = `2.65`
when approaching from `z=4` after stepping right to `x=2.0`.

---

## 3. Supervisor API / upload validation

Supervisor start command (port 18090, temp rooms dir, 1 MiB test upload cap):

```
crumblt-supervisor --port 18090 --rooms-dir "...\final\rooms_main" \
  --server-bin "...\build-local\src\server\crumblt-server.exe" \
  --idle-timeout 30m --max-upload-bytes 1048576 --upload-rate-limit 50
```

`GET /`:
```json
{"idle_timeout_seconds":1800,"max_upload_bytes":1048576,"rooms_dir":"C:/Users/User/AppData/Local/Temp/opencode/crumblt_e2e/final/rooms_main","service":"crumblt-supervisor","status":"ok"}
```

`GET /rooms` initially: `[]`.

Rejected uploads (`curl.exe`, recorded in `upload_validation.ps1` output):

| Case | Request | Result |
|---|---|---|
| Malformed JSON | `{"type":"snapshot", bad` | `400 {"error":"invalid room JSON: invalid JSON: expected object key string at byte 20"}` |
| Path traversal filename | valid fixture + `X-Room-Filename: ../evil.json` | `400 {"error":"unsafe filename: path traversal or invalid characters are not allowed"}` |
| Empty entities schema | `{"type":"snapshot","entities":[]}` | `400 {"error":"invalid room JSON: entities: room must contain at least one entity"}` |
| Zero max occupants | Space `max_occupants: 0` | `400 {"error":"invalid room JSON: entities[0].space.max_occupants: expected a positive integer"}` |
| Oversized + `Expect: 100-continue` (1.2 MiB) | raw headers captured | `HTTP/1.1 413 Payload Too Large` + `{"error":"upload exceeds 1048576 byte limit"}` (no `100 Continue` sent) |

`GET /rooms` after all rejected uploads: `[]`.

Valid raw upload with `Expect: 100-continue` and `X-Uploader: alice-uploader`
(201):

```json
{
  "active": false, "faulted": false, "id": "room_1797895713_5149bbc1",
  "last_active": "2026-12-21T23:28:33Z", "last_player_left_at": 0,
  "max_occupants": 8, "name": "Crate Wall Test", "players": 0, "port": 0,
  "quarantined": false, "room_id": "room_1797895713_5149bbc1",
  "status": "uploaded", "uploaded": true,
  "uploaded_at": "2026-12-21T23:28:33Z", "uploaded_by": "alice-uploader",
  "uploaded_ip": "127.0.0.1"
}
```

Multipart upload (`curl -F file=@crate_wall.json;filename=crate_wall.json`) also
returned 201 with `uploaded_by=multipart-tester`, `max=8`. Audit log
(`rooms_main\supervisor.log`) records uploader, IP, filename, bytes, entity
count, and UTC timestamp; rejected uploads are logged with reasons, e.g.:

```
2026-12-21T23:28:11Z event=upload_rejected uploader="anonymous" ip=127.0.0.1 reason=unsafe_filename filename="../evil.json"
2026-12-21T23:28:33Z event=upload room=room_1797895713_5149bbc1 uploader="alice-uploader" ip=127.0.0.1 filename="crate_wall.json" bytes=2084 entities=4 name="Crate Wall Test"
```

Spawn of room A returned `active=true`, `port=50790`, `pid=39032`,
`max_occupants=8`; `GET /rooms` then listed all three spawned test rooms as
`active=true`, `status=idle`, `players=0` with their assigned ports and
`last_active`/`last_player_left_at` values.

### Limits (`limits_test.ps1`)
- `--max-rooms 1`: first upload (multipart) → `201`; second raw upload →
  `507 {"error":"room limit reached (1)"}`.
- `--upload-rate-limit 2 --upload-rate-window 60`: uploads #1/#2 → `201`;
  #3 → `429 {"error":"upload rate limit exceeded for this IP"}`.
- `--disk-quota-mb 0`: upload → `507 {"error":"disk quota exceeded"}`.
- Audit log recorded `reason=max_rooms`, `reason=rate_limited`, and
  `reason=disk_quota` respectively.

---

## 4. Two-client capsule visibility & crate-wall collision baseline

Two headless clients joined the same room A (`room_1797895713_5149bbc1`,
port 50790) via the supervisor: Alice (`alice_token_1234`, `--simulate-wasd`,
duration 10 s) and Bob (`bob_token_5678`, duration 8 s, started 3 s later).

Alice log (key lines):

```
[Alice] Join state: connecting to 127.0.0.1:50790
[Alice] Join state: connected to 127.0.0.1:50790; waiting for join acceptance
[Alice] Join state: accepted as usr_693d3ae1f3f2375c (entity 113, room room_1797895713_5149bbc1, players 1/8); waiting for snapshot
[Alice] Join state: joined space room=room_1797895713_5149bbc1 user_id=usr_693d3ae1f3f2375c entity_id=113 entities=5
[Alice] Spawned Local Player Avatar Entity ID 113 at initial position [0, 1, 4]
[Alice] [WASD Physics] Step 1 -> Local Player Pos: [0.500, 1.000, 3.250]
[Alice] [WASD Physics] Step 2 -> Local Player Pos: [1.000, 1.000, 2.650]
[Alice] [WASD Physics] Step 3 -> Local Player Pos: [1.500, 1.000, 2.650]
[Alice] [WASD Physics] Step 4 -> Local Player Pos: [2.000, 1.000, 2.650]
[Alice] [WASD Physics] Step 5 -> Local Player Pos: [2.000, 1.000, 2.650]
  -> [Entity ID 480] Transform Pos: [1.000, 1.000, 4.000] | Mesh: models/avatar_capsule.obj | Avatar: Bob
  -> [Entity ID 480] Transform Pos: [1.000, 1.000, 4.000] Rot: [0.000, 0.000, 0.000, 1.000] | Mesh: models/avatar_capsule.obj | Avatar: Bob
```

Server-authoritative echo of Alice in her client log:

```
  -> [Entity ID 113] Transform Pos: [2.000, 1.000, 2.650] | Mesh: models/avatar_capsule.obj | Avatar: Alice
```

Bob log (key lines):

```
[Bob] Join state: accepted as usr_84fb92fb53a2dab5 (entity 480, room room_1797895713_5149bbc1, players 2/8); waiting for snapshot
[Bob] Join state: joined space room=room_1797895713_5149bbc1 user_id=usr_84fb92fb53a2dab5 entity_id=480 entities=6
[Bob] Spawned Local Player Avatar Entity ID 480 at initial position [1, 1, 4]
[Bob] [LATE-JOIN ECS SYNC] Tick  100 | Entities (6):
  -> [Entity ID 113] Transform Pos: [2.000, 1.000, 2.650] Rot: [0.000, 0.000, 0.000, 1.000] | Mesh: models/avatar_capsule.obj | Avatar: Alice
  -> [Entity ID 480] Transform Pos: [1.000, 1.000, 4.000] Rot: [0.000, 0.000, 0.000, 1.000] | Mesh: models/avatar_capsule.obj | Avatar: Bob
[Bob] [ECS Delta] Tick  176 | Changed (0), Removed (1), Total Entities (5):
```

Both clients see each other's `models/avatar_capsule.obj` avatars. Alice's local
prediction AND the server-authoritative replicated position stop at exactly
`[2.000, 1.000, 2.650]`, matching the required static crate-wall baseline.

Server log for room A:

```
[17:28:34] [INFO] [Join] ... Accepted usr_693d3ae1f3f2375c (Alice) token_tag=315fee5ea3bf17da ... players=1
[17:28:37] [INFO] [Join] ... Accepted usr_84fb92fb53a2dab5 (Bob) token_tag=1cf5226c5079d18b ... players=2
[17:28:39] [INFO] [Persistence] ... Periodic ECS auto-save completed -> .../room_1797895713_5149bbc1/state.json
[17:28:44] [INFO] [AvatarCleanup] ... Removed avatar entity ID 113 ...
[17:28:46] [INFO] [AvatarCleanup] ... Removed avatar entity ID 480 ...
[17:28:46] [INFO] [Join] ... Last player left (usr_84fb92fb53a2dab5); last_player_left_at=1797895726
```

### Deterministic per-room identity
- Room A, Alice token `alice_token_1234`: `usr_693d3ae1f3f2375c`, entity 113,
  both on first join and rejoin (fresh client process, duration 2 s):
  `[Alice] Join state: accepted as usr_693d3ae1f3f2375c (entity 113, ... players 1/8)`.
- Same room, Carol token `carol_token_9999`: `usr_64cf6c1f1c09953f`, entity
  202 (different token → different ID).
- Same Alice token in room B (`room_1797895713_05f7c278`):
  `usr_6f3e37947eabb2f1`, entity 208 (room ID is part of the derivation, so
  identity is per-room).
- Server log records only token tag (`token_tag=315fee5ea3bf17da`), not the raw
  token.

### Max occupants from Space
`full_room.json` had `max_occupants: 1`. First client: `accepted ... players
1/1`. Second client:

```
[Second] Join state: connected to 127.0.0.1:50792; waiting for join acceptance
[Second] Join rejected: room is full (1 max occupants)
[Second] Join failed: join rejected: room is full (1 max occupants)
```

Server log:
```
[17:28:51] [INFO] [Join] ... Accepted usr_609b3f7533c0b65f (First) ... players=1
[17:28:53] [WARN] [Join] ... Rejected join: room is full (1 max occupants)
```

---

## 5. Idle timeout 5s, atomic flush, reload, stop endpoint

Dedicated supervisor: port 18091, `--idle-timeout 5s`, room
`room_1797895750_1e1a4d06`. Client joined with `--simulate-wasd --duration 3`,
then exited at `17:29:14.685`. Supervisor `/rooms/<id>/status` samples:

```
t+0.96s status=idle active=True faulted=False port=55312 players=0
t+1.49s status=idle active=True faulted=False port=55312 players=0
t+1.99s status=idle active=True faulted=False port=55312 players=0
t+2.5s  status=idle active=True faulted=False port=55312 players=0
t+3.01s status=idle active=True faulted=False port=55312 players=0
t+3.51s status=idle active=True faulted=False port=55312 players=0
t+4.02s status=idle active=True faulted=False port=55312 players=0
t+4.53s status=inactive active=False faulted=False port=0 players=0
```

Room directory after idle exit:

```
room.json    bytes=2084  mtimeUtc=2026-12-21T23:29:10.7482014Z
server.log   bytes=3760  mtimeUtc=2026-12-21T23:29:19.0339982Z
state.json   bytes=2086  mtimeUtc=2026-12-21T23:29:19.0319773Z
status.json  bytes=295   mtimeUtc=2026-12-21T23:29:19.0330098Z
state.json after idle exit: tick=131 entities=4 state.tmp exists=False
```

Server log:

```
[17:29:10] ... Existing ECS registry state loaded from .../state.json
[17:29:14] [Join] [Tick=60 ...] Last player left (usr_c952abfd18f3b730); last_player_left_at=1797895754
[17:29:15] [Persistence] [Tick=82 ...] Periodic ECS auto-save completed -> .../state.json
[17:29:19] [Persistence] [Tick=131 ...] Executing graceful shutdown ECS state persistence...
[17:29:19] [Persistence] [Tick=131 ...] Authoritative ECS registry successfully persisted to .../state.json
[17:29:19] [Server] [Tick=131 ...] Server stopped cleanly.
```

Supervisor audit log:

```
2026-12-21T23:29:14Z event=room_empty room=room_1797895750_1e1a4d06 players=0
2026-12-21T23:29:19Z event=stop_requested room=room_1797895750_1e1a4d06 uploader="idle-tester" reason=idle_timeout stdin=ok pid=31920
2026-12-21T23:29:19Z event=stopped room=room_1797895750_1e1a4d06 uploader="idle-tester" exit_code=0
```

Re-spawn after idle exit reloaded persisted state and continued from tick 131:

```
[17:29:19] ... Existing ECS registry state loaded from .../state.json
 ECS REGISTRY SNAPSHOT: Room 'Crate Wall Test' @ Tick 131
```

`POST /rooms/<id>/stop` returned `status=stopping active=true`; after 1.2 s
status was `inactive active=False faulted=False port=0` with audit events
`stop_requested reason=manual_stop` and `stopped exit_code=0`. No `state.tmp`
remained after any graceful save.

---

## 6. Forced crash, faulted state, quarantine

Script `crash_test.ps1` (supervisor port 18092, 30 m idle timeout) run against
the final rebuilt binaries. Room `room_1797896069_8e64ef68` uploaded from
fixture (`crash_test.out.txt`).

- Spawn #1 (`pid=42096 port=54745`), forced kill after 0.8 s:
  `status=faulted active=False faulted=True quarantined=False
  qdir=.../quarantine/room_1797896069_8e64ef68_1797896070_copy`.
  After 4.3 s still `faulted active=False` and `crumblt-server-processes=0`
  (no infinite respawn); audit shows only `event=faulted ... exit_code=-1
  crash_count=1`, no automatic follow-up spawn.
- Manual spawn #2 (`pid=43924 port=60555`) succeeded from the faulted state;
  forced kill after 0.8 s within 300 s:
  `status=faulted active=False faulted=True quarantined=True
  qdir=.../quarantine/room_1797896069_8e64ef68_1797896075`.
- Spawn after quarantine: `HTTP 409 body={"error":"room is quarantined"}`.
- Corrupt-on-disk room `room_1797896076_a9ff4e68`:
  `POST spawn` → `HTTP 422 body={"error":"invalid room JSON: invalid JSON:
  expected object key string at byte 2"}`; status `faulted=True quarantined=True`.
- Remaining room directories under `rooms/`: none (only `registry.json` and
  `supervisor.log`); files were moved to `quarantine/` with originals, state,
  server log and `reason.txt`:

```
[room_1797896069_8e64ef68_1797896070_copy]
reason: room process exited unexpectedly with code -1 (crash #1)
[room_1797896069_8e64ef68_1797896075]
reason: room process exited unexpectedly with code -1 (crash #2)
[room_1797896076_a9ff4e68_1797896076]
reason: invalid room.json at spawn: invalid JSON: expected object key string at byte 2
```

Audit log excerpts:

```
2026-12-21T23:34:30Z event=faulted room=room_1797896069_8e64ef68 uploader="crash-tester" exit_code=-1 crash_count=1 quarantine=".../quarantine/room_1797896069_8e64ef68_1797896070_copy"
2026-12-21T23:34:35Z event=faulted room=room_1797896069_8e64ef68 uploader="crash-tester" exit_code=-1 crash_count=2 quarantine=".../quarantine/room_1797896069_8e64ef68_1797896075"
2026-12-21T23:34:36Z event=quarantine room=room_1797896076_a9ff4e68 uploader="corrupt-tester" ip=127.0.0.1 reason=invalid_room_json detail="invalid JSON: expected object key string at byte 2"
```

---

## 7. Client upload errors, Play Local, GUI smoke

Headless client upload tests (`client_upload_test.ps1`, supervisor port 18096):

```
--- invalid_json ---
ERR: [Client] Upload failed: invalid room JSON: invalid JSON: expected object key string at byte 20
--- schema_error ---
ERR: [Client] Upload failed: invalid room JSON: entities: room must contain at least one entity
--- oversized ---
ERR: [Client] Upload failed: upload exceeds 1048576 byte limit
--- valid_upload ---
[Client] Uploaded room room_1797895942_19bda4c8 via supervisor
[Client] Supervisor resolved room room_1797895942_19bda4c8 -> 127.0.0.1:64386
[UploadTester] Join state: accepted as usr_661fa2da6f62a373 ... players 1/8); waiting for snapshot
[UploadTester] Join state: joined space room=room_1797895942_19bda4c8 ... entities=5
[UploadTester] Spawned Local Player Avatar Entity ID 220 at initial position [0, 1, 4]
```

The first three exited with failure and created no room; supervisor audit shows
the two schema rejections (reason `invalid_json`) and the valid upload owned by
`UploadTester` at `127.0.0.1`.

Play Local launch: a stub executable was compiled to
`final\stub_studio.exe`, selected via `CRUMBLT_STUDIO_BIN`, and invoked with
`crumblt-client --play-local`:

```
client_exit=0
[Client] Launched Crumblt Studio (Play Local).
marker_exists=True
crumblt-studio stub launched
```

A second invocation without the override located the real
`build/src/studio/crumblt-studio.exe` and printed
`[Client] Launched Crumblt Studio (Play Local).` confirming executable
auto-discovery (process was cleaned up after the smoke test).

GUI smoke test (supervisor port 18097): `crumblt-client --supervisor
http://127.0.0.1:18097 --name GuiTester --token gui_token_1234 ...` remained
running and responding after 2 s with window title
`Crumblt Spatial Client - GuiTester` (no stderr output). The same process was
force-stopped after the smoke check.

Failure/cancel cleanup: on a rejected join the client tears down the ENet peer
and host (`teardown_connection`), and server logs show rejected peers never
receive an avatar entity / are not counted; normal disconnects remove the
avatar (`Removed avatar entity ID ...`). Cancel from the handshake screen calls
the same teardown path before returning to the menu.

---

## 8. Gravity/collision/Studio headless regression

Client self-test:

```
[Client] Gravity self-test: fall=ok, land=ok, jump=ok, wall=ok, ceiling=ok, crate=ok, space_gravity=ok.
client_selftest_exit=0
```

Studio headless (`build/src/studio/crumblt-studio.exe --headless`, run from its
directory so SDL/wasm DLLs resolve; `WaitForExit` returned true):

```
[Studio] Play Mode gravity: edit_unchanged=ok, prop_static=ok, player_fell=ok, player_landed=ok, restored=ok.
[Studio] Capsule physics: fall=ok, land=ok, grounded=ok, wall=ok, ceiling=ok.
...
[Studio] Viewport, Hierarchy & Inspector UI rendered successfully in headless mode.
[Studio] Headless verification complete.
```

---

## 9. WebSocket transport and `/room/<id>` tunnel verification

Final rebuild after switching client/server to `crumblt-net` and adding the
supervisor tunnel:

```
cmake --build build-local --target crumblt-supervisor crumblt-server crumblt-client -j 4
[1/4] Building CXX object src/core/CMakeFiles/crumblt-net.dir/src/net_ws.cpp.obj
[2/4] Linking CXX static library src\core\libcrumblt-net.a
[3/4] Linking CXX executable src\server\crumblt-server.exe
[4/4] Linking CXX executable src\client\crumblt-client.exe
```

(Note: the first reconfigure after editing the SDL3 CMake source caused
`windres` to fail on the workspace path containing spaces; the RC object was
built using the 8.3 short path `CRUMBL~1` and the cached SDL3 build, then the
normal build succeeded. The source tree was not changed for that workaround.)

### Two clients through the supervisor tunnel

Script `crumblt_ws_e2e.ps1` (supervisor port 18095, 5 s idle timeout, temp
rooms under `%LOCALAPPDATA%\Temp\opencode\crumblt_e2e\ws\`):

```
GET /room/<id> without upgrade -> status=426 body={"error":"upgrade required: connect with WebSocket to /room/<id>"}
GET /room/unknown with upgrade -> status=404 body={"error":"room not found"}
GET /room/bad.id -> status=400
```

Alice (`--simulate-wasd`) and Bob joined the same room via
`ws://127.0.0.1:18095/room/<id>`:

```
[Alice] Supervisor resolved room room_1797899049_867c6ce8 -> 127.0.0.1:51971 (tunnel 127.0.0.1:18095/room/room_1797899049_867c6ce8)
[Alice] Join state: accepted as usr_0e5bcb95ef3d0f33 (entity 482, room room_1797899049_867c6ce8, players 1/8); waiting for snapshot
[Alice] Join state: joined space room=room_1797899049_867c6ce8 user_id=usr_0e5bcb95ef3d0f33 entity_id=482 entities=5
[Alice] [WASD Physics] Step 4 -> Local Player Pos: [2.000, 1.000, 2.650]
  -> [Entity ID 482] Transform Pos: [2.000, 1.000, 2.650] | Mesh: models/avatar_capsule.obj | Avatar: Alice
  -> [Entity ID 347] Transform Pos: [1.000, 1.000, 4.000] | Mesh: models/avatar_capsule.obj | Avatar: Bob
[Bob] Join state: accepted as usr_098962833de9b48a (entity 347, room room_1797899049_867c6ce8, players 2/8); waiting for snapshot
[Bob] Join state: joined space room=room_1797899049_867c6ce8 user_id=usr_098962833de9b48a entity_id=347 entities=6
  -> [Entity ID 482] Transform Pos: [2.000, 1.000, 2.650] ... | Avatar: Alice
```

Deterministic identity rejoin through the tunnel gave `usr_0e5bcb95ef3d0f33`
again; a different token produced `usr_0077213383ccb5e4`. Server log lines
still include `token_tag` only. Supervisor audit recorded `tunnel_open` entries
with room id, uploader, IP, upstream port and path. After all clients left, the
5 s idle timeout stopped the room cleanly (`Server stopped cleanly`,
`state.tmp exists=False`, `active=False status=inactive faulted=False`).

### Occupancy/duplicate rejections via tunnel

Script `crumblt_ws_limits.ps1` (supervisor port 18096, `full_room.json` max=1):

```
[First] Join state: joined space room=room_... user_id=usr_dd35956521ddebdc entity_id=317 entities=5
[Second] Join rejected: room is full (1 max occupants)
[DupOne] Join state: joined space room=room_... user_id=usr_9e0e1323a87c1f29 entity_id=438 entities=5
[DupTwo] Join rejected: identity is already connected to this room
```

### Standard WebSocket client interop + API responsiveness

Script `crumblt_ws_raw.ps1` used .NET `ClientWebSocket` against a spawned room
through supervisor port 18097:

```
websocket state=Open connect_ms=52
health while tunnel open: ok= ms=1
first frame bytes=2087 channel=0 opcode=Binary recv_ms=18
payload starts: {   "type": "snapshot",   "tick": 12,   "room_name": "Crate Wall Test", ...
websocket closed state=Closed
room after raw ws close: active=True players=0
state.tmp exists=False
```

This confirms the supervisor tunnel is a transparent WebSocket/TCP proxy (any
standard WS client or TCP tunnel can terminate/forward it), the initial
snapshot arrives as a binary WebSocket frame with channel byte `0x00`, and the
HTTP API remains responsive while a tunnel is open. Direct client fallback
`--ip 127.0.0.1 --port <roomPort>` also succeeded through the room server's TCP
WebSocket listener in the first run (the later script's direct test was skipped
only because that room had already hit its 5 s idle timeout).

### Regression after transport switch

- Client gravity self-test: `fall=ok, land=ok, jump=ok, wall=ok, ceiling=ok,
  crate=ok, space_gravity=ok`, exit 0.
- Studio (`build-local/src/studio/crumblt-studio.exe --headless`, with
  `wasmtime.dll` copied next to it): `Play Mode gravity` ok, `Capsule physics`
  ok, `Viewport, Hierarchy & Inspector UI rendered successfully`,
  `Headless verification complete`.
- GUI client startup smoke test stayed alive in the join menu with empty
  stderr and no ImGui assertion errors.

---

## 10. Final verification: hardening, TLS/WSS, and latency under loss

All runs below used the final rebuilt `crumblt-supervisor.exe`,
`crumblt-server.exe`, and `crumblt-client.exe` (debug instrumentation removed).

### Tunnel handshake race fix + stress

The intermittent handshake failure (`could not open WebSocket connection`;
supervisor tunnel `client_to_upstream=0 upstream_to_client=0`, room server
never logging `Client connected`) was an accepted-socket mode race on Windows:
accepted sockets inherited the listener's non-blocking mode, so the server's
handshake `recv()` could return `WSAEWOULDBLOCK` before the first bytes arrived
and the handshake was treated as failed. `accept_connection` in
`src/core/src/net_ws.cpp` now forces the accepted socket back to blocking for
the handshake read (with `SO_RCVTIMEO`) and switches to non-blocking after the
`101` response. Script `crumblt_handshake_stress.ps1` (12 direct, 12 sequential
via supervisor, 12 concurrent via supervisor) now reports:

```
direct fails=0/12
supervisor fails=0/12
concurrent fails=0/12
```

### Regression rerun after transport/hardening changes

- `crumblt_ws_e2e.ps1`: negative checks `426`/`404`/`400`; Alice and Bob both
  joined via `ws://127.0.0.1:18095/room/<id>` (`players 2/8`), deterministic
  identity rejoin same `usr_` ID, max-occupants `room is full (1 max
  occupants)` via direct `--ip/--port`, and idle timeout exited cleanly with
  `state.tmp` absent.
- `crumblt_ws_limits.ps1`: full-room rejection and duplicate-identity rejection
  via tunnel.
- `crumblt_ws_raw.ps1`: .NET `ClientWebSocket` upgraded through the supervisor,
  received binary frame `channel=0` snapshot with payload starting
  `{"type":"snapshot"...}`, API responsive while tunnel open, clean stop.
- `crash_test.ps1`: first crash -> `faulted` + quarantine copy; manual respawn
  crash within 300 s -> `quarantined=true`, spawn returns `409`; corrupt
  `room.json` at spawn returns `422` and quarantines with `reason.txt`.
- `idle_test.ps1`: disconnect-driven idle timer stopped room ~5 s after last
  client left, persisted state atomically (`state.tmp` absent), respawn loaded
  saved state; `limits_test.ps1`, `client_upload_test.ps1`,
  `main_flow.ps1`, and `upload_validation.ps1` all passed.

### Tunnel cap / idle timeout / audit verification

Script `crumblt_tunnel_hardening_test.ps1` (supervisor port 18099,
`--idle-timeout 4s --max-tunnels 2 --tunnel-idle-timeout 4s`):

```
ws1 status=HTTP/1.1 101 Switching Protocols
ws2 status=HTTP/1.1 101 Switching Protocols
ws3 over cap status=HTTP/1.1 503 Service Unavailable body={"error":"tunnel capacity reached"}
health after seed: active_tunnels=0 max_tunnels=2 tunnel_idle=4
health with 2 tunnels: active_tunnels=2 max_tunnels=2
server status while tunnels open: connected_tunnels=2 players=0 last_player_left_at=...
supervisor room: active_tunnels=2 connected_tunnels=2 active=True
after 5.2s (room idle 4s): active=True status=idle active_tunnels=2
health after tunnel idle timeout: active_tunnels=0
audit: ... event=tunnel_cap ... active=2 max=2
audit: ... event=tunnel_timeout ... duration_ms=7466 client_to_upstream=0
       upstream_to_client=4312 idle_timeout=4s ... reason=idle_timeout
server: Transport disconnected with 0 players; last_player_left_at=...
server: Room idle for 4s with 0 players; flushing and exiting cleanly.
server: Server stopped cleanly.
supervisor: ... event=idle_exit ... exit_code=0 ...
```

This confirms cap enforcement with audit, `/health` counts, no idle exit while
tunnels exist, idle tunnel reaping, disconnect-driven room timer, and clean
flush after tunnels close.

### Phase 1 latency metric under 10% simulated packet loss

Metric: the client stamps wall-clock `sent_ms` and monotonic `seq` on each
`player_input`; the server copies them to the avatar; every remote client logs
`[Latency] remote_avatar=... seq=... sent_ms=... recv_ms=... latency_ms=...`
and a summary (`min/avg/p95/max`). `--latency-probe` drives a continuous 100 ms
movement oscillation. All runs went through the supervisor tunnel at
`ws://127.0.0.1:<port>/room/<id>`; Alice sent probes for 12 s, Bob joined 2.5 s
later and observed for 8 s.

```
baseline (0% loss, Bob direct tunnel, --drop-rate 0):
  samples=67 min_ms=30.0 avg_ms=68.3 p95_ms=93.0 max_ms=94.0

10% lossy TCP relay in front of Bob (1 KB segments, 10% loss, 200 ms RTO,
head-of-line queue until retransmit):
  proxy t2c: segments=80 lost=4 retransmits=4 stalls=4 bytes=60464
  samples=68 min_ms=47.0 avg_ms=93.2 p95_ms=139.0 max_ms=308.0
  latency spikes: 171, 246, 295, 308 ms (4 HOL/RTO stalls; each ~+200 ms)
  [Note: the relay is a userspace TCP-loss emulator because this host has no
   admin rights for WinDivert/netem. It faithfully reproduces TCP RTO +
   head-of-line blocking: later segments are held until the missing head
   segment is retransmitted. The real socket underneath remains TCP.]

app-level --drop-rate 0.10 (existing client-side simulated-loss path):
  Summary: Total Packets: 76, Processed: 61, Dropped: 8
  samples=59 min_ms=16.0 avg_ms=64.5 p95_ms=124.0 max_ms=155.0
```

Behavior: actual TCP loss does not drop WebSocket application frames; it
causes TCP retransmission and head-of-line blocking, which shows up as ~RTO
latency spikes (max 308 ms vs 94 ms baseline) while ordered later frames wait
behind the missing segment. The app-level `--drop-rate` path discards whole
decoded delta frames after delivery, so it shows missing samples/no retransmit
spikes and is not a substitute for network-loss measurement.

### TLS / scheme / public WSS edge verification

- HTTPS API + certificate validation (Windows SChannel):
  - `crumblt-client --headless --supervisor https://example.com --room foo`
    -> `Supervisor error: HTTP 404 Not Found` (TLS handshake succeeded;
    no plaintext downgrade).
  - `crumblt-client --headless --supervisor https://expired.badssl.com --room foo`
    -> `TLS handshake failed (0x80090328)` (certificate failure surfaced, no
    plaintext fallback).
- Scheme rule exercises: `https://` supervisor runs print
  `Supervisor resolved ... (tunnel wss://<host>/room/<id>)` and
  `Connecting to wss://<host>/room/<id>`; `http://` runs print `ws://...`.
  Join menu derives displayed `Join URL:` with `derive_ws_url` in
  `join_menu.cpp` (unit-level `http_client` rule documented in section 1).
- Public WSS edge via Cloudflare quick tunnel (TLS terminates at Cloudflare,
  plain WS forwards to the supervisor on one local port):
  - Short run (`https://impression-attempt-russia-most.trycloudflare.com`):
    HTTPS `/health` 200, upload `201`, spawn OK, Alice and Bob joined via
    `wss://.../room/<id>` (`players 2/8`), binary snapshots rendered, clean
    duration-limit exits.
  - Long-lived run (`https://singh-projector-accessing-bronze.trycloudflare.com`):
    Alice stayed connected via `wss://` for 72 s (duration limit reached at
    72 s, no 60 s edge timeout, no error), Bob joined 5 s after Alice via
    `wss://` for 10 s; Bob's WSS latency summary was
    `samples=83 min_ms=107.0 avg_ms=171.1 p95_ms=205.0 max_ms=248.0`.
    Supervisor audit logged `tunnel_open`/`tunnel_close` with the upstream
    room port and byte counts. This verifies WebSocket upgrade preservation,
    binary frames, and long-lived connections through a real TLS edge.
- **tuzy caveat**: `https://crumblt-dev.tuzy.dev/health` still returns HTTP
  `502` with body `tuzy: could not reach http://localhost:8080
  (TUZY-502-LOCAL-UNREACHABLE)` (Cloudflare edge + TLS reachable, no local
  tuzy tunnel/backend active, no tuzy credentials/config found on this host).
  Therefore the exact `wss://crumblt-dev.tuzy.dev/room/<id>` endpoint has NOT
  been externally verified end-to-end; the Cloudflare quick-tunnel run above
  verifies the same edge/protocol behavior. Do not tell testers the tuzy URL
  works until the tuzy tunnel backend is running and the long-lived WSS check
  is repeated against it.

---

## 11. Notes, limitations, and remaining manual checks

- Ordering note: the two-client visibility/collision run (section 4), the
  deterministic-identity and max-occupant checks were captured immediately
  before the final `http_client`/`http_server` `Expect: 100-continue` +
  early-413 drain patch. That patch only touches upload/413 paths; the
  supervisor upload-error, idle-timeout, crash/quarantine, limits, and client
  self-test runs (sections 3, 5, 6, 7, 8) were rerun with the final rebuilt
  binaries, and the idle-timeout run also re-confirmed the
  `[2.000, 1.000, 2.650]` crate-wall baseline with the final client. The
  WebSocket transport/tunnel runs in section 9 were captured after the switch
  and used the final rebuilt supervisor/server/client binaries.
- TLS is implemented in the client (`crumblt::tls::Client`, SChannel on
  Windows) with `SCH_CRED_AUTO_CRED_VALIDATION`; non-Windows builds return an
  explanatory TLS-unavailable error. Explicit `https://`/`wss://` never falls
  back to plaintext. Public `wss://crumblt-dev.tuzy.dev/room/<id>` still needs
  its tunnel backend reachable (currently 502); a TLS edge or direct TLS
  supervisor can terminate/forward to the supervisor port. No per-room tunnel
  or router rule is required, and only the single supervisor port needs
  exposing. See section 10 for the scheme rule (`https -> wss`, `http -> ws`),
  Cloudflare WSS edge evidence, and the tuzy 502 caveat.
- Local loopback gameplay/Studio Play Mode still uses real ENet; only the
  remote client/server room transport uses `crumblt-net` WebSocket framing.
- The oversized upload test used `--max-upload-bytes 1048576` for speed; the
  shipping default remains `100 MiB` (`--max-upload-mb 100`). Code path is the
  same `Content-Length > limit` check.
- GUI flows that require mouse interaction (room upload progress bar animation,
  Cancel/Back/Retry clicks, Leave Room button, Play Local button click) were
  verified by code-path inspection, headless equivalents, and a live window
  smoke test, not by an automated UI clicker. A human should still click
  through the menu once on a desktop session.
- Linux cgroup/systemd isolation was not exercised on this Windows host;
  POSIX process limits use `setrlimit` only. The `/room/<id>` tunnel uses
  POSIX sockets/select and is intended to be portable, but was only run on
  Windows.
- `docs/friction-log.md` and non-team human tester metrics remain pending and
  were not fabricated.
- Test temp dirs were kept under
  `%LOCALAPPDATA%\Temp\opencode\crumblt_e2e\final\` and
  `%LOCALAPPDATA%\Temp\opencode\crumblt_e2e\ws\`; repository root has no
  generated `imgui.ini`, `state.json`, or token files left behind.

## 12. Luau additive scripting layer (Spike A evidence parity with WASM)

Luau 0.641 is vendored under `third_party/luau/` (VM + Compiler + Ast +
Common; CLI/tests/analysis/codegen pruned) and linked statically into
`crumblt-core` (`crumblt-luau`). WASM is untouched: `demo_ugc.wat` loads and
runs exactly as before, and per-script dispatch lives only in the server's
existing `load_runtime`/tick loop.

- Selection: `Script.runtime` is `wasm` (default, legacy rooms unaffected)
  or `luau`; schema validation rejects unknown values with the offending
  `.script.runtime` path and rejects non-Server Luau (Client/Replicated Luau
  execution is stubbed until clients can run it). `.luau` files autoload from
  `scripts/` and are accepted by the server script-path policy.
- Host ABI parity: Luau `env.*` mirrors the WASM host 1:1 through the shared
  `wasm::HostContext` (capability manifest gates `spawn_prop`/`set_transform`/
  `identity`/`read_transform`; ownership uses the identical
  `HostContext::set_entity_transform` check; same spawn limit 256 and entity
  IDs \>= 500). Spec rotation args (`rx,ry,rz`) do not exist in the WASM ABI,
  so Luau accepts them as optional trailing Euler-degree args and stores the
  resulting quaternion; position-only calls behave identically to WASM.
  Note: the shared ownership check permits moving *unowned* entities (WASM
  behavior, preserved); it rejects entities owned by another script.
- Sandbox: `io`/`os`/`package` are never registered (Luau has no io lib),
  `require`/`loadstring`/`loadfile`/`dofile`/`print`/`getfenv`/`setfenv`
  are stripped, stdlib tables are frozen readonly (globals stay writable so
  chunks can define exports). Hard memory cap via custom `lua_newstate`
  allocator (16 MB default, 4 MB floor -- below ~1 MB Luau's openlibs/load
  path itself hits allocation failure and its page allocator corrupts, hence
  the floor). Per-tick instruction budget via `lua_callbacks()->interrupt`
  (Luau has no `lua_sethook`); the interrupt errors once per call to avoid
  nested-error stack recursion during unwind.
- Error isolation (hard-won): Luau here is exception-mode, so allocation
  failure throws `lua_exception` (a `std::exception`) that escapes
  `lua_pcall` on some paths. Every host entry point (load, chunk call, tick,
  user enter/leave, serialize/deserialize, init/openlibs, close) is now
  wrapped in try/catch; a trapped script logs and the server keeps ticking.
- Malicious-script regression (`crumblt-tests`, all passing): benign
  spawn+animate script works; `io/os/package/require/loadstring/socket` are
  nil; missing `spawn_prop` capability traps init and spawns nothing;
  `set_transform` on another script's prop is ownership-denied and the victim
  does not move; infinite loop exceeds the instruction budget and the tick
  fails cleanly; allocating past the memory cap errors without crashing the
  host; a runtime `error()` in `on_tick` is isolated (next script unaffected);
  schema accepts `wasm`/`luau`, rejects unknown runtimes and Client-context
  Luau; `on_serialize`/`on_deserialize` state blob round-trips across
  generations like WASM.
- Demo: `scripts/demo_ugc.luau` is the Luau equivalent of `demo_ugc.wat`
  (spawn cube on init, bob it on tick, spawn at entering user) and runs
  server-side from ServerScriptStorage with hot reload on file change.

## 13. Studio Luau wiring (next Luau slice)

- Hierarchy creation is split by runtime: Add WASM Server Script and
  Add Luau Server Script (both on entity rows and on service rows). Each
  writes its own template to scripts/<stem>.wat / .luau, sets
  Script.runtime, and opens the Script Editor. The old
  "Add Script to this Part" / "Insert Script into {item}" entry is gone, plus
  its add_script_to_entity helper: with services and entities selectable,
  you add under the selection instead of inserting into a part.
- Script Editor + Inspector: .luau is allowed by the save-path policy
  alongside .wat/.wasm; the editor header shows runtime:;
  Validate routes through the matching sandbox (WASM or Luau), with
  Script.runtime taking precedence over the file extension so unsaved
  Luau validates as Luau.
- Play Mode runs both runtimes side by side: specs carry runtime
  (from Script.runtime for entities, from the .luau extension for
  autoloaded folder scripts — Studio's autoload extension list now includes
  .luau); each runtime loads into its own sandbox type with the same
  despawn-on-failure, hot-reload-by-mtime, persist state-blob, and
  tick/user-enter dispatch as the standalone server. Load lines/log show
  runtime=wasm|luau.
- Verified: headless IDE check covers both create entries
  (wasm_server_script=ok, luau_server_script=ok), and a headless Play
  Mode run loads the inline Luau twin plus autoloaded .luau files with
  runtime=luau and zero script errors.

## 14. Luau print/warn/error output in the Studio console

- The sandbox now binds sandboxed print(...) and warn(...) globals
  (previously stripped/nil): args are joined tab-separated with
  tostring semantics for scalars, output is sanitized (control chars
  dropped, newlines collapsed) and truncated to 1 KiB/line, and lines
  are queued (512-line flood cap) for the host to drain.
- Every line is also echoed immediately to the core structured log:
  [Luau print] -> INFO, [Luau warn] -> WARN, trapped errors and
  compile/chunk failures -> ERROR (replacing the old bare stderr lines),
  so the standalone server shows script output without any draining.
- Studio console surfaces: script validate/load/reload/attach and the
  single-step tick command drain queued output as
  [luau:<script>] lines at Output/Warn/Error levels; script attach now
  propagates ScriptModuleInfo.runtime onto the component (it previously
  defaulted to wasm, which broke Luau attach), and script info shows
  the matching ABI line. The tick command gained a Luau branch via
  load_source/load_file + execute_on_tick(0.05).
- Play Mode: the sim thread relays drained lines through a mutexed
  PlaySession queue, and DeveloperConsole::render drains it on the UI
  thread each frame (console receive() stays single-threaded) — so
  Play Mode prints appear live in the console window, not just stdout.
- Verified: unit tests pass; headless console checks cover Luau
  validate (top-level print/warn), attach runtime propagation, and
  tick print/warn (Console Luau validate/attach/tick: ok), plus Play
  Mode inline Luau printing per tick; standalone server run shows
  [Luau print]/[Luau warn] structured-log lines from init and on_tick.

## 15. Play Mode: server-only script entities survive filtered snapshots

- Bug: a Luau (or WASM) Server Script created under `ServerModules`
  (`ServerScriptStorage`) vanished from the Studio hierarchy as soon
  as Play started, and the selection was dropped with it.
- Cause: Play Mode sends per-recipient filtered snapshots (server-only
  services are correctly kept off the wire), but Studio's own play
  client applied them with plain `apply_to`, which treats
  absent-from-snapshot as deleted. The script entity has no Transform
  and lives only in `ServerScriptStorage`, so the first filtered
  snapshot deleted it locally.
- Fix: `WorldSnapshot::apply_to_preserving_server_only` (shared impl
  behind `apply_to`) skips stale-cleanup and all component writes for
  preserved ids; only ids present in the snapshot are upserted.
  `PlaySession::preserved_play_entity_ids` is captured at play start
  via `collect_preserved_play_entity_ids` (every entity whose
  Placement service fails `is_replicated_entity`) and consumed by the
  main-loop snapshot poll. Full `apply_to` remains the default
  everywhere else (project load, stop restore, server/client).
- Verified: headless Play Mode check now creates a service-row Luau
  script root, pumps filtered snapshots through the preserving apply,
  and asserts the entity, its Script component, and its
  `ServerScriptStorage` placement survive (`ServerModules survival:
  ok`). Unit tests pass.

## 16. "Console does not print" traced to the silent Luau template

- Report: hierarchy fix worked (script now visible/selected in Play
  Mode), but the Developer Console still showed nothing - not even
  the startup line from the first Luau slice.
- Trace: the Studio -> Play relay was intact (console constructed
  with the session, render() drains on the UI thread, sim thread
  relays after load/tick/user-enter, and the headless inline twin
  prints reached stdout). The user's script was the generated
  template, which contains no print at all: init set
  `greeted = env.get_users() > 0` and on_tick only re-checked the
  same condition, so nothing ever emitted.
- Fix: the generated Luau template now prints on init
  ("Crumblt Luau script started"), once on the first tick with a
  user present ("Hello from Luau on_tick!"), and on user enter.
  Existing `scripts/entity_1.luau` files are NOT rewritten - users
  add a print themselves or delete/recreate the script.
- Hardening: the headless Play Mode check now asserts the relay end
  to end - it drains `PlaySession::luau_output_queue` and requires
  the inline twin's `play twin tick` line (`console_relay=ok`),
  instead of only checking the structured-log echo.
- Verified: Studio headless + unit tests pass.

## 17. Play Mode no longer runs an entity script twice

- Report: the generated Luau script printed "Crumblt Luau script
  started" twice in the Developer Console during Play Mode.
- Cause: `create_server_script` writes the template to
  `scripts/<stem>.luau` AND stores it inline in the Script
  component. Play Mode autoloads every file in scripts/ and then
  adds entity Script components; the dedup only covered the
  file-backed (non-inline) branch, so the inline copy ran beside
  the autoloaded one. Double init/tick/output, and double script
  identity for ownership.
- Fix: when an inline entity script's module_path resolves to an
  autoloaded file, the autoloaded spec is promoted to that entity
  (entity_id, runtime, fuel, tick interval; autoloaded=false) and
  the inline copy is skipped. The promoted spec keeps loading from
  the file with empty inline_source, so file hot-reload and the
  ServerModules mirror behave exactly as before.
- Verified: unit tests pass; Studio object build is clean. Full
  --headless run pending a free exe (the user's running Studio
  locks crumblt-studio.exe; alternate-name links crash against the
  locked DLLs, so no live confirm was possible this slice).

- Follow-up (same day, headless confirm): the first dedup assumed
  the inline copy and the autoloaded file are identical. They are
  not always: the headless inline twin sets script_source to a
  modified demo while module_path points at scripts/demo_ugc.luau,
  so promoting the file spec ran the demo file instead of the
  inline twin (console_relay=FAIL, errors=0). Fix: compare the
  file and inline sources (CRLF/trailing-whitespace normalized);
  promote only when identical, otherwise drop the autoloaded spec
  and run the inline copy (editor edits without Save-to-Module are
  the newer intent). Verified: headless console_relay=ok again,
  unit tests pass.
## 18. Studio Play jump rubber-banding fixed (client reconciliation port)

- Report: jumping in Studio Play Mode rubber-banded severely.
- Cause: Studio predicted at render-frame dt, then snapshots wrote the
  embedded server Y straight into the avatar/camera every tick while
  the server re-stepped at 0.05s chasing last X/Z, so predicted and
  authoritative arcs never matched and the view snapped both ways.
- Fix (mirrors the standalone client Phase 2b design): Studio Play now
  sends sequenced delta inputs (`seq`/`sent_ms`/`move_delta`, actual
  post-collision horizontal displacement); the embedded server queues
  and speed-caps them, acks via Avatar.acked_input_seq/acked_tick;
  incoming snapshots rewind+replay unacked inputs (body restarted
  from avatar.is_grounded, jump replays re-derive velocity) with a
  capped legacy blend fallback before any ack. Standing-jump zero
  deltas still advance the ack. `sync_local_play_avatar` re-pins the
  predicted camera after reconcile so rendering never snaps.
- Verified: new headless `Play jump reconcile: ok` drives a real jump
  over the wire through reconcile_play_camera (continuity asserted);
  pre-existing Play checks (avatar follows, ServerModules survival,
  gravity/jump core, console relay) pass; unit tests pass.

## 19. Jump rubber-band was velocity reset + swallowed jump packets

- Report (after sec19-style Studio port): jumping still rubber-banded
  and teleported in BOTH Studio Play and the standalone client.
- Root causes (shared): reconcile restarted vertical velocity at 0,
  so every airborne snapshot re-fell from rest and snapped; the
  standalone client omitted zero move_delta on standing jumps (server
  fell to chase mode, ack never advanced) and its 15ms send throttle
  could swallow the jump edge packet entirely, so the server never
  jumped and reconcile yanked the player back to the ground.
- Fix: seed replay velocity from the last acked input body_after
  (client + Studio reconcile); always send move_delta (even zero);
  record every predicted step as pending while throttling wire sends
  with accumulated delta + latched jump, jump packets bypass the
  throttle; standalone + embedded servers ack zero-delta queued
  inputs.
- Verified: headless `Play jump velocity-seed: ok` (err 0.006) plus
  wire `Play jump reconcile: ok`; unit tests pass.

## 20. Physics rendering interpolated (local + remote, client + Studio)

- Remote entities in the standalone client already interpolated
  between buffered samples (50 ms behind, nlerp rotation). The gaps:
  the local avatar rendered at raw prediction (every reconcile step
  visible), and Studio Play rendered everything at the raw 20 Hz
  registry transform (script props and remote avatars stepped).
- Fix: shared display-only helpers in physics.hpp
  (smooth_damp_position exponential toward target, nlerp_rotation;
  client now calls the shared nlerp). Client local render position
  and camera follow damp toward player_pos (snap on spawn/teleport
  > 4u). Studio: PlaySession buffers prev/curr authoritative samples
  pushed on snapshot apply; render_scene_3d draws remote entities
  from the 50 ms-delayed interpolation; the local avatar transform
  syncs from the damped render copy. Physics/reconcile inputs are
  untouched - smoothing is render-only.
- Verified: client builds; Studio sources compile to objects (exe
  link blocked while the editor is running - not killed); headless
  interp smoothing regression added (midpoint between samples +
  damp convergence, runs on next linked headless); unit tests pass.

## 21. M0 scripting foundations (capabilities, manifest v1, ABI v2, errors, logs, limits)

- Canonical capability table lives in `crumblt::capabilities`
  (`src/core/src/capabilities.cpp`): 32 caps, each with allowed contexts
  and a machine scope. `gui_*`/`input`/`camera` are ClientMachine
  (Client/Editor locally, Replicated/Module only on a client machine);
  `datastore` is ServerMachine; everything else is Any. Unknown capability
  names are always denied. Legacy 7 caps are preserved as
  `legacy_default_capabilities()`; `untrusted_default_capabilities()` is
  the restrictive baseline (`identity`, `log`, `read_transform`,
  `hierarchy_read`, `scene_query`, `attributes`).
- Manifest parser shared by server + Studio (`parse_manifest_json`):
  absent `version` = v0 legacy (lenient, unknown caps dropped); `version: 1`
  = strict (unknown keys/caps, bad types, unknown limits keys, version != 1
  rejected -> all capabilities denied). v1 adds `deny`, per-script `scripts`
  rules (`capabilities` allow list replaces defaults; `untrusted: true`
  uses the restrictive baseline; `deny` inherits defaults minus denies),
  and clamped `limits`. Resolution order: grants/deny (deny-wins) then
  context filter. Keys normalized (slashes, no leading ./,
  case-insensitive), exact match then longest path suffix.
- Host ABI v2: WASM imports `env.log(level, ptr, len)` and
  `env.api_version() -> 2`; optional exported `abi_version() -> i32` is
  checked at load (1..2 accepted, else `ERR_LOAD incompatible ABI version`).
  Unknown imports/type mismatches fail with `ERR_LOAD ...` at load time.
  Luau `env` exposes read-only `api_version = 2`, `has_capability`,
  `can`, `list_capabilities` (null capability set => canonical caps only,
  unknown denied).
- Error taxonomy in `script_errors.hpp`: `ERR_PARSE`, `ERR_LOAD`,
  `ERR_CAPABILITY`, `ERR_LIMIT_MEMORY`, `ERR_LIMIT_FUEL`, `ERR_LIMIT_RATE`,
  `ERR_LIMIT_SPAWN`, `ERR_INVALID_ARG`, `ERR_INVALID_HANDLE`,
  `ERR_OWNERSHIP`, `ERR_NOT_FOUND`, `ERR_CYCLE`, `ERR_TIMEOUT`, `ERR_TRAP`,
  `ERR_SERIALIZE`, `ERR_INTERNAL`. Capability denials are now
  `ERR_CAPABILITY capability denied: <cap>` in both runtimes; the first
  denial per capability per script instance is logged once.
- Structured script log line (both runtimes):
  `[script:<name>/<context>] <level>: <message> (entity=<id> tick=<n>)`,
  sanitized + truncated to 1 KiB, rate-limited per script
  (`LogRateLimiter`, default 64 lines/s) with one dropped-summary line.
  Found and fixed a double-count bug in the limiter (admit and
  take_dropped_summary both rolled drops into pending) via unit tests.
- Runtime limits (manifest `limits`, clamped) applied at sandbox init in
  server (`main.cpp`), Studio Play embedded server and `ClientScriptRuntime`.
- Verification: build of core/server/tests/studio-legacy/client-legacy
  clean; `build/tests/crumblt-tests.exe` from repo root all passed;
  `ctest --test-dir build` 1/1 passed (working directory fixed to repo
  root in tests/CMakeLists.txt); Studio `--headless` smoke ok.
- Details: `Specifications/Scripting_API.md` §2/§3/§5/§7 updated.

## 22. M1 runtime/scheduling (clock, stdlib, task scheduler, signals, tweens, services, child events, raycast, WASM parity)

- Deterministic script clock: `HostContext::clock_seconds` is the single
  timebase. Server = `room.tick / 20.0`; Studio embedded server =
  `server_tick / 20.0`; `ClientScriptRuntime::tick(double)` accumulates
  positive frame `dt` (non-positive dt is ignored); Luau
  `time()`/`tick()`/`os.clock()` all read it (`os` only has `clock`).
  WASM gets `env.clock_ms() -> i64` (rounded, clamped) and
  `env.clock_seconds() -> f64`.
- Luau stdlib: userdata types `Vector3`, `Vector2`, `Color3`, `CFrame`,
  `UDim`, `UDim2`, `Enum`, `TweenInfo`, `RaycastParams`, `Random` with
  read-only fields and metatables; shared constructors/ops/operators.
- Bug found and fixed: `register_type()` in `luau_stdlib.cpp` stored
  `def.name` (a string) under the metatable registry key (`def.mt_key`)
  instead of the metatable, so `luaL_newmetatable`/method lookup never
  found the real metatable. Fixed by storing the metatable with
  `lua_pushvalue(L, -1); lua_setfield(L, LINDEX, def.mt_key)`.
- JSON: `JSONEncode`/`JSONDecode` in Luau and `env.json_encode`/
  `env.json_decode` in WASM share compact canonical JSON (sorted keys,
  no whitespace), cap input/output at 64 KiB and nesting at depth 32,
  reject non-finite numbers and malformed text (`ERR_SERIALIZE` in Luau,
  `-1` in WASM; WASM returns required byte count and writes
  `min(required, out_cap)`).
- RNG: `math.random` is a per-sandbox deterministic generator seeded from
  `(script_id, instance_generation)`; `math.randomseed` is removed.
  `Random.new(seed)` is an independent explicitly seeded generator.
- task scheduler: `task.wait`/`spawn`/`delay`/`defer` run script
  coroutines on a scheduler list. Pump runs every tick after `on_tick`
  (even when the script has no `on_tick`), max 64 resumes per pump,
  max 128 suspended/scheduled coroutines (`ERR_LIMIT_SPAWN`), each
  resume under the Luau instruction budget, all cancelled on
  cleanup/unload. `task.wait` outside a script coroutine errors
  ("script coroutine"). Waiter state machine uses `wait_mode` 0 = time
  wait, 1 = signal/wfc wait (resume with `pending_args` from
  `scheduler_wake_entry`, or a single nil on timeout).
- Signals/bindables: unified `:Connect`/`:Once`/`:Wait(timeout)`/`:Fire`;
  `Connection` with `:Disconnect()`, read-only `Connected`
  ("Connection.Connected is read-only") and tostring "Connection".
  `Fire` wakes ALL waiters on a signal key with the same args; a timed
  out waiter resumes with one nil. `BindableEvent`/`BindableFunction`
  created via `Instance.new` (other classes rejected with a CreateChild
  hint); destroyed handles raise `BindableEvent/BindableFunction has
  been destroyed`; `BindableFunction:Invoke` requires `OnInvoke`.
  Event-hub/bindable/tween signals require `call_scripts`; node child
  events require `instance_events`; legacy fallback in
  `has_object_capability` still grants object APIs when the capability
  set contains none of hierarchy_read/hierarchy_write/call_scripts.
- Services: `services` table built in `install_stdlib` with canonical
  aliases and display names (Workspace→World, Lighting→Atmosphere,
  ReplicatedStorage→Shared, ServerStorage→ServerVault,
  ServerScriptStorage→ServerModules); `game:GetService` returns
  cached identical nodes (`node_refs["svc:<name>"]`) for those services
  plus TweenService, errors for unknown/non-string names;
  `Players.LocalPlayer` resolves to `host_ctx.local_user_entity_id`
  (set by `execute_on_user_enter`), equal to `FindFirstChild(name)`.
- TweenService: `Create(target, TweenInfo, goals)` validates non-empty
  string-keyed goals, finite values, a valid instance target, and
  capability/ownership: `hierarchy_read` always, `set_transform` for
  Position/Scale, `hierarchy_write` for other properties (Light, Mesh,
  Sun, PostEffect, Space). `apply_tween_value` writes via
  `host_ctx.set_entity_transform` for Position (ownership-checked) and
  direct component writes otherwise. Tweens advance in the post-`on_tick`
  pump: delay, reverse, repeats and easing (styles 0..10, directions
  0..2) honoured; `Completed` fires in the pump with errors prefixed
  `tween:<id>:Completed listener error: `. `PlaybackState` strings:
  Idle/Playing/Paused/Completed/Cancelled. Pause accumulates
  `base_elapsed`; Play resets `base_elapsed` only if not started /
  finished / cancelled; Cancel stops and keeps the current value;
  Destroy erases state (later access: "Tween has been destroyed").
- Node child events: keys `node:<nodekey>:<Event>` (`nodekey` =
  `s:<Canonical>` for services, `e:<id>` for entities). CreateChild fires
  parent `ChildAdded`, then `DescendantAdded` for parent + ancestors,
  then wakes `WaitForChild` waiters (`wfc:<nodekey>:<name>`). Destroy
  fires removals children-before-parents: parent `ChildRemoved`, then
  `DescendantRemoved` ancestors. Bridge peers receive the same
  notifications synchronously (server → replicated peers tested).
  `WaitForChild(name[, timeout])` returns an existing child immediately,
  otherwise yields a script coroutine (timeout → nil).
- Rate limit decision: the 64-events/script/tick instance event budget
  is charged only when the target signal has at least one listener.
  Without this, unobserved `DescendantAdded` notifications (one per
  ancestor) burned the budget so a single `Folder.ChildAdded` listener
  saw only ~32 of 70 children. With the fix it sees exactly 64 and one
  warning "instance event rate limit exceeded (64 per tick)" is emitted
  per tick (`child_event_warned` reset in `pump_runtime_events`).
- Raycast: shared Jolt world `PhysicsWorld::raycast(origin, direction,
  max_distance=1000, ignore_entities={}) -> std::optional<RaycastHit>`
  ({entity, position, normal, distance}); zero/NaN direction or
  non-positive max distance miss; static bodies mapped via
  `StaticRec::id`, unmapped bodies miss; avatars are not hit. Luau
  `Workspace:Raycast` requires `hierarchy_read` + `raycast` capability
  and honours `RaycastParams` Exclude/Include filters; `env.raycast`
  takes 6 numbers + optional max distance; WASM `env.raycast` writes a
  32-byte record (pos xyz, normal xyz, distance f32, entity i32 @28)
  and returns 1/0. Server and Studio Play set
  `host_ctx.physics_world = &physics_world`.
- Verification: full build (core/server/studio-legacy/client-legacy/
  tests) clean; `crumblt-tests.exe` exit 0, 0 FAIL (M1 stage-1 and
  stage-2 blocks); `ctest` 1/1; Studio `--headless` 8 s smoke ok
  (manifest restored). Full C5 tick-cost benchmark deferred to M7.
- Details: `Specifications/Scripting_API.md` §2, §4, §8 (types, JSON,
  clock/RNG, task, signals/bindables, services, TweenService, raycast)
  and `Task_Progress.md` M1 section.

## 23. M2 remote/event hardening (typed remotes, payload validation, rate limits, transport wiring)

- Core runtime `crumblt::remotes::RemoteRuntime` (side Server/Client):
  hooks `on_event(name,payload,caller)`, `on_invoke(name,payload,caller,result&,error&)->bool`,
  `on_result(cid,ok,result,error)`, `on_error(cid,error)`; transport callbacks
  `set_send_to_server` / `set_send_to_client(peer,json,reliable)` /
  `set_peer_provider` / `set_peer_position` / `set_remote_resolver`;
  explicit registry (`register_remote`/`registered_remote_id`); pending invokes capped at
  64; `on_disconnect` fails every pending local invoke with
  `ERR_DISCONNECT <reason>` and clears rate buckets.
- Wire format: client→server `remote_call`
  `{action:"fire"|"invoke",cid,name,kind,payload,reliable}`; server→client
  `remote_fire`, `remote_invoke`, `remote_result` `{cid,ok,payload|error}`,
  `remote_error` `{cid,error}`. Payloads are compact canonical JSON strings.
  Every remote error begins with a stable code (`ERR_SERIALIZE`, `ERR_INVALID_ARG`,
  `ERR_OWNERSHIP`, `ERR_LIMIT_RATE`, `ERR_NO_HANDLER`, `ERR_SCRIPT`,
  `ERR_NOT_CONNECTED`, `ERR_DISCONNECT`).
- Validation defaults: 16 KiB soft payload / 64 KiB hard packet cap (envelope
  included, checked in `on_client_packet`/`on_server_packet` before parsing),
  depth 8, 256 entries, 16 KiB string; non-finite numbers rejected.
- Rate limits: token buckets per player (30/s, burst 60) and per remote
  entity (10/s, burst 20) on incoming `remote_call`. Player bucket is checked
  first and is NOT decremented when the entity bucket rejects, so a
  rate-limited remote cannot drain the player's budget.
- Radius/target rules: core `server_fire_radius` allows radius 0 (exact
  center) and rejects negative/non-finite; the Luau/WASM APIs require a
  finite positive radius. `server_fire_clients` / `server_invoke_client` reject
  target peer 0 with `ERR_INVALID_ARG invalid target player`.
- Snapshot ClassTag replication: `EntitySnapshot::has_class/class_tag`,
  `kEntityFieldClass = 1u << 13`, JSON fields `class_name` (and existing
  `entity_name`, NOT `name`), binary `to_binary(include_class)` on
  `WorldSnapshot` and `WorldDelta`. `WorldDelta::to_binary(false)` drops the
  class mask bit, `WorldDelta::apply_to_snapshot` merges masked fields, and
  ClassTag-only entities round-trip through capture/apply/parse. Legacy peers
  get `include_class=false` via `session->remotes` (join request
  `@"remotes": 1`), so no new mask bit ever reaches non-opted-in clients;
  a legacy JSON fixture without class fields still loads (`has_class == false`).
- Luau: remote nodes key signals as `remote:<rid>:OnServerEvent|OnClientEvent`
  and invoke callbacks as `<rid>:OnServerInvoke|OnClientInvoke`;
  `FireServer`/`InvokeServer`/`FireClient`/`FireAllClients`/
  `FireClientsInRadius`/`InvokeClient` check `remotes` and the side/class
  (ERR_OWNERSHIP / ERR_INVALID_ARG). `CreateChild("RemoteEvent"|"RemoteFunction")`
  requires only `remotes`, creates under the parent, registers in the runtime
  and stores ClassTag + Name. `InvokeServer`/`InvokeClient` require a script
  coroutine, register the cid in `pending_remote_invokes` and yield
  `__signal_wait` with timeout 1e30; `resolve_remote_invoke` wakes the entry via
  `scheduler_wake_entry` so the coroutine resumes on the next scheduler pump
  (a later tick). A failed invoke resumes with `nil` and emits
  "remote invoke error (cid=N): ERR_..." (it does not raise). Pre-resolved cids
  are kept in `resolved_remote_invokes` and consumed on the next call.
- WASM: env imports connect(i32,i32,i32)->i32, disconnect(i32)->i32,
  fire(i32×6,f32,i32)->i32 (returns 1), invoke(i32×4)->i32,
  invoke_server(i32×3)->i32, invoke_client(i32×4)->i32 (return cid; cid is
  added to the sandbox pending set). Exports on_remote_event(i32×5)->void,
  on_remote_invoke(i32×5)->(i32,i32) (ptr/len, len 0 = null, invalid JSON
  traps ERR_SERIALIZE), on_remote_result(i32×4)->void. Name at guest offset
  0, payload at 4-byte-aligned offset; result blob is written at guest offset
  0 before on_remote_result. Server connect reuses an existing same-name
  entity, creates one if absent (spawn limit → ERR_LIMIT_RATE, kind conflict →
  ERR_INVALID_ARG, client creating → ERR_OWNERSHIP); other calls on handles
  not in connected_remotes trap ERR_OWNERSHIP remote handle is not connected.
  Invoke results that arrive re-entrantly during a guest call are queued
  (deferred_remote_calls, cap 256) and flushed after the call; init traps are
  reported via `load_wat` returning false with `last_error` containing the trap
  text. `cleanup()` clears handles/pending/deferred but keeps remote_runtime.
- Host wiring: server `PeerSession::remotes` opt-in, `join_accepted` echoes
  it, remote packets routed only for joined opted-in sessions,
  `room_remotes.set_time(room.tick/20.0)` per tick, peer disconnect notifies
  the runtime; binary snapshots/deltas resyncs use `to_binary(session->remotes)`.
  Client sends `@"remotes": 1`, routes `remote_*` packets to
  `ClientScriptRuntime::on_remote_packet`, detaches on stop/disconnect.
  Studio Play runs a real loopback RemoteRuntime on its embedded server and
  installs the client transport only while `session.is_playing` (edit preview
  fails with ERR_NOT_CONNECTED), with `route_play_client_remote_packet` used in
  all four Studio client receive loops (legacy, Qt, headless ×2).
- ClientScriptRuntime default options now include `remotes`; its
  `on_result` hook resolves only cids present in a sandbox pending set, and
  `stop_sandboxes` calls `remotes_.on_disconnect("client scripts restarted")`.
- Testing gotchas: CHECK failures print to stderr without changing the exit
  code (grep FAIL in both streams); in raw-string WAT fixtures the module's
  closing paren is content, so the literal needs one extra `)` line before
  `)WAT"`; client event prints only reach the output sink after the runtime's
  next `tick()` drains sandbox output.
- Verification: full build (core/server/client-legacy/studio-legacy/tests)
  clean; crumblt-tests.exe exit 0, 0 FAIL, "all tests passed" (M2 blocks
  8a–8i); ctest 1/1 passed; Studio --headless 8 s smoke ok with manifest
  restored (hash 291493DA...F76700). Full C5 tick-cost benchmark deferred to M7.
- Details: Specifications/Scripting_API.md §2 (WASM imports/exports), §5
  (capability table, error codes), §9 Remotes; Task_Progress.md M2 section.

---

## 24. M3 — Animated avatar loader + core math

- Bundled rig `assets/models/avatar/avatar_animated_v3.glb` (copied byte-exact
  from `third_party/assets/avatar_animated_v3.glb`, 745,192 bytes, SHA-256
  `5ef075108be3e425aba0ebe6dcbad3239ca37912c5343605d701ddbdc3e68e9f`).
  Structure: scene roots [0,12,13,14,15,16,17]; nodes 0–11 are joints
  (`Root`→`Hips`→`Torso`→`Head`; `LeftUpperArm`/`RightUpperArm`→
  `LeftLowerArm`/`RightLowerArm`; `LeftUpperLeg`/`RightUpperLeg`→
  `LeftLowerLeg`/`RightLowerLeg`; arms/legs under `Torso`/`Hips` as usual);
  nodes 12–17 are six skinned mesh nodes; one skin with joints [0..11],
  skeleton 0; 9,457 vertices / 9,528 triangles; 4 embedded PNGs (1024x1024 +
  3×8x8); 4 materials (Face, ClothingTorso, ClothingArm, ClothingLeg).
- Clip durations from keyframe accessors: `Idle` 4.0 s, `Walk` 0.7 s,
  `Run` 0.6 s, `Jump` 0.9 s, `Fall` 0.9 s (14 channels each). Task.md B11
  says each clip is 4.0 s; that is inaccurate for the supplied file, so the
  loader uses the real max keyframe times. Hips translation is Y-up in the
  glTF: Idle/Walk animate X ±0.05, Run X ±0.05 with Z −0.03, Jump animates Y
  1.21–1.75 with Z −0.10..0.03, Fall Y 1.70–1.74. Horizontal root motion
  (X/Z) is ignored by default (`RootMotionPolicy::IgnoreHorizontal`), Y
  (vertical/jump) is kept; `RootMotionPolicy::Allow` keeps all channels.
- The rig asset has no `extras`, copyright or license metadata and no license
  file existed in the source tree. Recorded as unverified in
  `assets/models/avatar/avatar_animated_v3.NOTICE.txt` and
  `docs/self-hosting-third-party.txt`; confirm before public release or
  replace the rig. Runtime code references only `assets/models/avatar/`.
- Loader (`src/core/src/avatar_model.cpp`): strict glTF/GLB subset with caps
  (file 64 MiB, buffers 128 MiB, data URI 16 MiB, nodes 1024, joints 64,
  vertices 50k, triangles 100k, clips 32, clip 60 s, channels 512/clip,
  textures 16, texture dim 4096, 4 influences max, 8 animator states).
  Rejects external URIs/schemes/absolute/`..`/query/fragment, JOINTS_1,
  missing/zero skins, duplicate joint names, invalid joint indices, bad
  weights/NaNs, missing inputs, zero-length clips, negative times (non-monotonic
  times are stable-sorted with paired values), unsupported interpolation and
  oversized data. Off-sum weights are renormalized with a warning; failed or
  oversized texture decode is a warning; non-triangle primitives and
  weights-path channels are skipped with a warning.
- Root motion: root-motion joint is case-insensitive `Hips`, else the first
  child of the skeleton root, else the root. `IgnoreHorizontal` resets that
  joint's local X/Z to the rest value (keeps Y); `Allow` keeps all channels;
  clip `root_motion` flag marks clips that author root motion.
- `Animator`: play/stop/crossfade/pause, loop wrap, events
  (0 started, 1 finished, 2 looped), fixed-tick updates; render interpolation
  samples the clip at `state_time + alpha` (no extrapolation); fixed-size pose
  arrays (no per-frame heap allocation).
- Asset import (`src/core/src/assets.cpp`): skinned detection via
  `gltf_document_has_skins`; composite hash (GLB = raw SHA-256; `.gltf` =
  framed main JSON + sorted external buffer/image content, missing optional
  image framed as `missing:<uri>`); dedupe scan under `<root>/models`;
  dependency copy; copied-hash verification and reload; deterministic
  `<stem>_<hash12>` folder (with `_1`… suffix) when a different asset
  collides by name, avoiding clobbering; `AssetImportInfo` reports
  `skinned/copied/deduplicated/format_version(1)/sha256`;
  `load_texture_from_memory_limited` checks `stbi_info_from_memory`
  dimensions/overflow before decoding.
- `ModelCache`: mutex-protected LRU keyed by `path + "\n" + composite hash`
  with shared_ptr models, default cap 256 MiB; `evict_path`/`clear`/`set_max_bytes`;
  thread-safe under concurrent loads (tested 9i).
- Bugs found/fixed during M3: `parse_nodes` reset `dst.parent = -1` inside
  the node loop after earlier nodes had already parented children (caused all
  joint-parent/IBM/skinning failures); `Animator::evaluate` fade blend used
  the wrong dirty flags on `math::Transform`; simplified `play` fade and
  `finished` logic; added accessor index bounds checks before
  `doc.accessors[joints_index]`; invalid image URI/data URI now fatal instead
  of warning; removed unused helpers (`jget` etc.) so core builds warning-clean.
- Test gotchas: `tests/tests.cpp` M3 fixtures live under
  `C:/Users/User/AppData/Local/Temp/opencode/m3_tests` and are wiped at the
  start of the M3 block (`m3test::temp_root()`), because stale fixture copies
  broke import-dedupe assertions on reruns. Rotated/minor-test expectations in
  9d/9f follow `IgnoreHorizontal` (X=rest, Z dropped, Y kept). Tests rely on
  running from the repo root for `assets/models/avatar/avatar_animated_v3.glb`
  and `assets/models/sample_crate/sample_crate.gltf`.
- Verification (M3): full build (core/tests/server/client-legacy/studio-legacy)
  clean; `crumblt-tests.exe` exit 0, 0 FAIL, "all tests passed" (blocks
  9a–9i); `ctest` 1/1 passed; Studio `--headless` 8 s smoke ok with manifest
  restored (hash 291493DA...F76700). Rendering/replication deferred to M4.

---

## 25. M4 - Avatar rendering, replication, state machine, Studio inspector

- **Snapshot/wire extension:** `AvatarAppearance` + `AvatarAnimator` are
  serialized as JSON `avatar_appearance`/`avatar_animator` and binary field
  mask bits 14/15. Binary snapshot kinds 1-3 are byte-compatible; kinds 4-6
  carry the avatar extension (`locomotion_clips` only in 5/6). Legacy
  v1.5.0 snapshots parse without the new fields and render the capsule
  fallback; `filtered_for` strips avatar fields for sessions that did not
  send `avatar_anim_v1`/`gui_v1` in the handshake, so old clients never see
  new bits or keys. Fresh rooms/Play Mode use `room_avatar_anim_enabled` and
  seed default animated avatars for spawned players; loaded rooms keep the
  capsule unless an avatar already has a `model_asset`.
- **State machine:** `AvatarAnimationRuntime` resolves per-state clip
  overrides from the replicated intent first, then one-shots (aligned via
  `one_shot_seq` + server ticks, queue cap 8), then the replicated
  `current_clip` override, then the API override, then derived locomotion
  (Idle <0.15 m/s, Walk <4.0 m/s, Run >=4.0 m/s, Jump when airborne and
  upward velocity >0.5 m/s, else Fall). Walk playback rate = speed/2.0,
  Run = speed/6.0, clamped 0.5-1.5. Crossfades 0.15 s locomotion, 0.10 s
  air/one-shot. Clip lookup is case-insensitive; missing clips log a
  one-time warning and keep the current animation. `frame_events()` is
  cleared each update and emits kind 0 started / 1 finished / 2 looped.
- **Renderer:** fixed-function GL 1.1 path with a per-entity runtime cache
  keyed by entity id; hash mismatch / load failure / unskinned models fall
  back to the capsule with one stderr warning per asset. 64 live skinned
  avatars max; Color pass has a 4 ms skinning budget; shadow pass reuses the
  last skinned pose. CPU benchmark 16 avatars x 60 frames: avg ~4.4 ms/max
  ~5.2-8.7 ms per frame for 9,457 verts/avatar. `resolve_avatar_asset_path`
  accepts absolute paths, cwd, then walks up 8 parent folders of the exe.
- **Scripting:** Luau exposes node methods (`PlayAnimation`,
  `StopAnimation`, `QueueAnimation`, `SetLocomotionClip`, `GetClips`,
  `HasClip`, `GetJointNames`, `GetJointPosition`) and `AvatarAppearance`/
  `AvatarAnimator` component proxies. Reads need `avatar_read`, appearance
  writes `avatar_write`, animator writes/animation `avatar_animate`, event
  hubs `avatar_events`. A per-entity rate limit of 10 calls per fixed 1 s
  window uses `host_ctx.clock_seconds` (tests drive it explicitly; ticks do
  not auto-advance it). Over-limit animation calls return false + log
  `avatar animation rate limited (10 calls/s)`; component writes raise
  `ERR_RATE_LIMIT`. WASM exposes the equivalent `env.avatar_*` imports
  (read / set appearance / play-queue-stop-set locomotion / set animator
  fields); missing capabilities trap at import/init with `ERR_CAPABILITY`.
- **Authority bug found & fixed:** the first client ownership
  implementation reused `entity_owned_for_write`, which allows unowned
  entities, so a client script could animate any plain remote avatar.
  Both Luau (`luau_avatar_can_control`) and WASM (`avatar_control_trap`)
  now allow client context only on the local user's avatar
  (`local_user_entity_id`) or an entity owned via `UgcOwner` (same script
  id + generation, or persist_across_reload); plain/remote avatars are
  denied with `ERR_OWNERSHIP`. Server context keeps full access and writes
  `playback_authority = 0`; client writes set `1`.
- **Package/upload validation bug found & fixed (headless test):**
  `validate_room_avatar_assets` deduplicated by asset path only, so when
  two avatars referenced the same rig and the second carried a bad hash the
  mismatch went unnoticed. Validation now keys by (asset, lowered hash) and
  `write_room_package` dedupes copying/manifest entries by logical path.
- **Build fixes:** Qt's `signals` macro collided with the
  `LuauSandbox::signals` member (renamed `signal_states`);
  `crumblt-core` now links `OpenGL::GL` PUBLIC for the renderer.
- **Studio:** `AvatarPreviewState` is runtime-only (preview toggles don't
  dirty the room). Console: `avatar info|clips|play|stop|bones` and
  `room package [name]` (writes `rooms/packages/<stem>/<stem>.json` +
  hidden logical asset copies + `package_manifest.json` with
  sha256/bytes). `avatar play` validates clips case-insensitively, pins the
  preview and dirties the project; `avatar stop` clears override/preview to
  Idle; `avatar bones` toggles overlay without dirtying. Headless checks
  cover command success, manifest sha256 (`5ef07510...`), mismatched-hash
  rejection, and `upload_room_json` rejecting before any network work.
- **Packaging:** `package_release.ps1` verifies the rig SHA-256 and copies
  the GLB + NOTICE into client/studio stages; the self-host zip intentionally
  omits the client-only rig.
- **Verification:** full legacy + Qt builds clean; `crumblt-tests.exe`
  `all tests passed` with 0 FAIL (stdout/stderr), including blocks 10a-c and
  11a-e; `ctest` 1/1; Studio `--headless` completes with
  `Avatar console/packaging: commands=ok, package/upload=ok`; manifest
  hash unchanged (`291493DA...F76700`). Interactive GL rendering was not
  visually inspected in this run.

## 26. M5 — GUI core (stage 1, commit 8d06655)

- **Module:** `crumblt::gui` lives in `src/core/include/crumblt/core/gui.hpp` + `src/core/src/gui.cpp` and has no GL/host dependency, so headless tests, server, Studio console and the client can all share it. `crumblt-core` only gained those two files.
- **Model:** one `GuiDocument` owns a root (`PlayerGui` or `StarterGui`) and an id→node map; ids come from a persisted `next_id` and are never reused. A shared master property table drives per-class masks, defaults, typed validation and JSON round-tripping (`gui_property_id`/`gui_property_name_by_id` are 1-based indices into it).
- **Parenting rules:** ScreenGui → root only; elements → ScreenGui/elements; layout modifiers → elements only; roots are protected. `set_parent` tests cycles before parent-kind rules. `destroy_owned_by(script)` removes whole subtrees owned by a script and returns the count of nodes removed (not just owned roots).
- **Limits:** defaults live in `GuiLimits` (2000 elements, depth 32, 4096 text bytes/element, 64 KiB total text, 64 image assets per ScreenGui, 32 ScreenGuis, 256 elements/script, 2 MiB document). ScreenGui counts as an element; the root does not. `from_json` validates against the *target* document's limits.
- **Property normalisation:** non-finite → `ERR_NON_FINITE`; enums → `ERR_RANGE`; FontSize ≤0 rejected, clamped to 256; transparencies/colours clamped to [0,1]; UDim scale ±1000 / offset ±1e6; Vector2 ±1e6; image paths are whitelisted relative asset paths (`ERR_INVALID_IMAGE`), with a distinct-asset cap per ScreenGui; text is sanitised (C0/C1 stripped, invalid UTF-8 → '?', truncated to max bytes).
- **Layout:** fixed virtual 1600×900 scaled `min(w/1600, h/900) × clamp(ui_scale, 0.25, 8)` and centred/letterboxed, so layout is resolution-independent. Entries are emitted pre-order; draw order is a stable sort on (DisplayOrder, ZIndex, pre-order index). Negative sizes clamp to 0, >100% sizes are allowed, huge offsets clamp to ±1e6. Hit testing uses a clockwise rotation about the absolute pivot and the nested clip rects, walking draw order in reverse and skipping `MouseFilter.Ignore`.
- **Layout modifiers:** `UIPadding` insets content; `UISizeConstraint` clamps (MaxSize wins if MinSize > MaxSize); `UIAspectRatioConstraint` (FitWithinMaxSize shrinks, ScaleWithParentSize uses DominantAxis); `UIScale` multiplies children's offsets/sizes; `UIListLayout` and `UIGridLayout` force child rects (list alignment is relative to the container; per column/row when `Wraps` is on); `ScrollingFrame` shifts children by −clamped(CanvasPosition) after computing content extent; containers with `AutomaticSize` grow to direct child bounds after laying out children.
- **Text:** metrics are a deterministic built-in heuristic (0.55em ASCII, 1.0em non-ASCII, 1.2em line height × LineHeight, word-aware wrapping) so headless layout matches everywhere; no font asset/decoder exists in the repo yet (renderer stage must add one). Rich text supports `<b>/<i>/<u>/<color=#hex|name>/<br/>/<font=…>`; strict mode rejects malformed/unclosed/unmatched tags, non-strict keeps them literal and records the first error; a `<` followed by whitespace is literal text (so "a < b and c > d" parses as one plain run).
- **Runtime:** `GuiRuntime` queues events into a 4096-entry ring (oldest dropped, `dropped_events()`), stamps the tick, emits hover transitions, mouse_down/up, activated (buttons only, same node + button, Interactable), TextBox focus/caret-less editing (single-line strips newlines, TextEditable respected), focus_gained/lost, text_changed/submitted, scroll + canvas_position_changed, and clamps canvas scroll to content bounds. TextBox text is stored in the document `Text` property; selection/IME are not modelled yet.
- **JSON:** `{"version":1,"next_id":N,"root_class":…,"root":{…}}` with typed values; deterministic sorted maps, exact float round-trip (json dumps `setprecision(17)`), unknown classes/properties rejected, missing/bad version → `ERR_UNSUPPORTED_VERSION`, malformed JSON → `ERR_JSON`.
- **Gotcha:** Windows headers define `near`/`far` as empty macros, so tests must `#undef near` before declaring a helper named `near` and must not use `far` as an identifier.
- **Verification:** `crumblt-tests` full suite green ("all tests passed", 0 FAIL lines), `ctest` 1/1. Tests 12a–12g cover schema/properties/validation, parenting/ownership, limits/adversarial, text/rich text, layout/hit-test/clip/z-order/list/grid/padding/constraints/scale/autosize/deep nesting, runtime events/focus/typing/scroll/queue/viewport, JSON round-trip/error cases. Renderer, host wiring, script APIs and Studio integration are still pending (see Task_Progress.md M5).

## 27. M5 GUI scripting host (stage 2, commit ca56587)

- **Module:** `GuiScriptHost` in `src/core/include/crumblt/core/gui_script.hpp` + `src/core/src/gui_script.cpp` wraps a `GuiRuntime` for a single script instance (`owner_script`). It is host-agnostic; Luau and WASM will both bind to it.
- **Handles:** an opaque i32 is `(generation << 12) | slot` (12 slot bits, slot 0 reserved, max 4095 live nodes per host). Released slots keep their slot number and increment the generation, so destroyed nodes never alias; generation wraps at 0x7FFFF. Handles are per-host values: two hosts have independent slot tables, so numeric handle equality across hosts is meaningless (compare via `node_of`). `node_of(handle)` returns the document node id (0 for invalid/stale).
- **Return convention:** functions returning handles give `> 0` or `-code`; ops give `0` or `-code`; `child_count`/`child` give `>= 0` or `-code` (`child` out of range → 0). Codes are the negative of `GuiScriptError`; `last_error()` carries the `ERR_*` string (`gui_script_error_name`).
- **Ownership:** `create` stamps `owner_script`; all writes, `destroy`, `clone`, `set_parent`, tween and focus capture on a node require `node.owner_script == owner_script_` and a non-root node (`ERR_PROTECTED` for the runtime root, `ERR_OWNERSHIP` otherwise). Reads are allowed on any valid handle with `gui_read`. `root_handle()` needs only `gui_read`; creating needs `gui_create`; writes need `gui_write`; connect needs `gui_events`; focus needs `gui_focus`; tweens need `gui_tween`. Passing a null capability set means "allow all" (handy for tests and trusted hosts).
- **Limits:** limits are copied from `runtime->document().limits` at `bind` and can be overridden by `set_limits`. Per-tick mutation budget counts creates, sets, destroys, clones, reparents, focus capture/release (NOT reads, NOT `begin_tick`, NOT tween `advance`); over budget → `ERR_RATE_LIMIT`. Per-tick event budget applies to both `deliver_event` and `property_changed` emission from `set_value`; overflow drops and increments `dropped_events()`. Listener cap `max_listeners_per_script`, tween cap `max_tweens_per_script` → `ERR_LIMIT`.
- **Events:** `deliver_event(GuiEvent)` enqueues one `GuiScriptEvent` per connected listener on the target node whose name matches (no listener → nothing queued, event budget untouched). `GuiScriptEvent.handle` is the *node* handle resolved through `node_handles_` (bug fixed: it originally stored the connection handle). `connect` returns a connection handle (>0); `disconnect` on an already-disconnected handle → `ERR_INVALID_HANDLE`; invalid event names → `ERR_INVALID_EVENT`. `pop_event` drains FIFO; pending events are capped at 1024 (`kMaxPendingEvents`). `begin_tick` resets the per-tick mutation/event counters but does not clear pending events.
- **Tweens:** only Number, Color3, Vector2, UDim, UDim2 properties; target validated through the document; a new tween on the same (node, prop) replaces the old one; 0 duration applies immediately; negative/NaN duration → `ERR_INVALID_ARG`; non-tweenable type → `ERR_TYPE`. `advance(dt)` lerps and removes finished tweens; `destroy` cancels tweens and listeners for the removed subtree and forgets all its handles.
- **Gotcha:** `deliver_event` matches connection slots by node id + event name, so destroyed-node connections are cleaned up eagerly in `destroy`/`forget_node`. `set_value` always emits `property_changed` (even if the value is unchanged) and that counts against the event budget.
- **Verification:** `crumblt-tests` full suite green ("all tests passed", 0 FAIL lines), `ctest` 1/1; block 12h exercises handles/generations/stale handles, creation/props/queries, per-host isolation, clones, capability gating, per-tick limits, listeners/events, `property_changed`, tweens, focus and cleanup.


## 28. M5 WASM GUI ABI (stage 3, commit 04d9fab)

- **Binding model:** `HostContext` gained `gui_runtime` and `gui_host` pointers; `WasmSandbox` owns the `GuiScriptHost` in `gui_host_storage` and wires it with `bind_gui(runtime, owner_script)` (unbinds first, creates the host with the sandbox capability set, nullptr when runtime is null or owner is 0), `unbind_gui()` and `pump_gui(tick, dt)` (begin_tick, advance when dt is finite and > 0, drain runtime events through `deliver_event`, return drained count). `cleanup()` calls `unbind_gui()`. All 39 `env.gui_*` imports are defined unconditionally at sandbox init, so existing WAT modules that do not import them are unaffected.
- **Signatures:** every import returns i32 except `gui_get_f32` (f32). Errors are negative `-GuiScriptError` results, never traps, so a guest can branch on them; bad pointers/lengths return `-ERR_INVALID_ARG`; any call on an unbound sandbox returns `-ERR_INVALID_STATE` except `gui_abi_version()`, which always returns `kGuiAbiVersion` (1). Handles are opaque i32 values from `GuiScriptHost` (generation << 12 | slot), so a handle from another host or a destroyed node fails with `-ERR_INVALID_HANDLE`.
- **Strings:** `gui_set_string(handle, prop, ptr, len)` and `gui_find_child(handle, ptr, len)` read UTF-8 bytes from guest memory; `gui_get_string(handle, prop, ptr, cap)` and `gui_get_class_name(handle, ptr, cap)` write bytes and return the length written (or `-ERR_LIMIT` when the buffer is too small).
- **Events:** `gui_connect_event(handle, ptr, len)` returns a connection handle; `gui_disconnect_event(conn)` releases it. `gui_poll_event(ptr, cap)` pops one pending `GuiScriptEvent` and writes a JSON object `{handle,name,button,x,y,scroll_delta,text,property,tick}` (sorted keys via `json::Value`), returning byte count, 0 when the queue is empty, or `-ERR_LIMIT` when it does not fit `cap`.
- **Focus/tweens:** `gui_capture_focus`/`gui_release_focus`/`gui_is_focused` (TextBox-only focus; `gui_is_focused` returns 0/1 or `-code`); `gui_tween_f32(handle, prop, value, duration)`, `gui_tween_color(handle, prop, r, g, b, duration)`, `gui_tween_udim2(handle, prop, xs, xo, ys, yo, duration)` start host tweens (linear, driven by the host `advance`).
- **Host helper:** `gui_property_id_any(name)` returns the master-table property id without needing a class (0 = unknown); `gui_property_id(class, name)` stays class-masked.
- **Verification:** tests 13a in `tests/tests.cpp` (WAT fixture) cover class/property id lookups, root/create/set_parent, typed set/get, child queries, connect/disconnect, poll_event JSON payload (including multi-byte text), invalid/bogus properties, stale handles after destroy, capability denial (`-ERR_CAPABILITY`), unbound guest (`-ERR_INVALID_STATE`) and host-level event delivery via `pump_gui`. Full `crumblt-tests` suite green, `ctest` 1/1.

## 29. M5 Luau GUI API (stage 4, commit d97ce53)

- **Layering:** `LuauSandbox` owns a `GuiScriptHost` (`gui_host_storage`) just like the WASM sandbox; `bind_gui(runtime, owner_script)`/`unbind_gui()`/`pump_gui(tick, dt)` mirror the WASM API, and `cleanup()` unbinds. The Luau layer keeps `gui_host_conns` (one host connection per `<handle>:<event>`), stores listeners in the shared `signal_states` map under keys `gui:<handle>:<event>` (+ `:property` suffix for per-property listeners) and tweens in `gui_tweens` with completion listeners under `gui_tween:<id>:Completed`.
- **Instance proxies:** every GUI handle is wrapped in a table with raw `__crumblt_gui = true`, `__crumblt_gui_handle`, `__attributes = {}` and a per-instance metatable (`__index`/`__newindex`/`__tostring`). Proxies are cached in `node_refs["gui:<handle>"]` so identity (`a == b`) holds within a script. `__index` resolves in order: `ClassName` -> signal fields -> methods -> `Parent` -> typed properties (via `gui_property_kind`) -> `nil`. `__newindex` accepts `Parent` (must be another GUI instance table) or a known property; unknown property raises `ERR_UNKNOWN_PROPERTY`.
- **Value marshalling:** reads push `Color3.new`/`Vector2.new`/`UDim.new`/`UDim2.new` values via the stdlib constructors; enum-typed properties push the matching `Enum.<Type>.<Item>` userdata (comparing equal to the global Enum item). Writes accept those userdata/tables (fields `r/g/b`, `x/y`, `Scale/Offset`, `X/Y` or plain `{xs,xo,ys,yo}`) and number/EnumItem for enum props; an EnumItem of the wrong enum type is rejected. Nodes are validated on the host side (non-finite -> `ERR_NON_FINITE`, ranges, etc.).
- **Instance.new:** GUI class names (including PlayerGui/StarterGui) are intercepted before the legacy factory. PlayerGui/StarterGui return the bound root only if its class matches. ScreenGui with no parent defaults to the root; other classes need a GUI parent table (passing `Instance.new("Frame")` raises). In an unbound sandbox, GUI classes raise "Instance.new: GUI is not available" while non-GUI classes fall through unchanged.
- **PlayerGui:** when a host is bound and the local user entity id is known (set by `execute_on_user_enter`), `Players.LocalPlayer.PlayerGui`, `LocalPlayer:WaitForChild("PlayerGui")` and the global `gui.get_player_gui()` all return the root handle proxy (requires `gui_read`; otherwise PlayerGui resolves to nil).
- **Signals:** field -> event map: Activated->activated, MouseEnter->mouse_entered, MouseLeave->mouse_left, MouseButton1Down->mouse_down, MouseButton1Up->mouse_up, Focused->focus_gained, FocusLost->focus_lost, TextChanged->text_changed, TextSubmitted->text_submitted, Scrolled->scroll, SelectionChanged->selection_changed, CanvasPositionChanged->canvas_position_changed, Destroying->destroying, Changed->property_changed. `Connect`/`Once` return a connection object (`Disconnect`); the listener cap counts live `gui:` listeners against `max_listeners_per_script`. Disconnecting the last listener for (handle, event) also disconnects the host-side connection. Listener errors are caught per listener (`safe_pcall`) and emitted as "<key> listener error: ..." output lines, so one bad handler does not stop the rest.
- **Dispatch:** `pump_gui` advances Luau tweens first, then drains runtime events -> host `deliver_event` -> pops host events and fires matching `signal_states` listeners. Arguments: mouse_down/up -> button number; text_changed/text_submitted -> text string; scroll -> delta number; property_changed -> property name, firing both `gui:<h>:property_changed` (Changed) and `gui:<h>:property_changed:<prop>` (GetPropertyChangedSignal) when connected. Each event is counted by the host against the per-tick event budget.
- **Methods:** `Destroy` fires `destroying` on every live node of the subtree (preorder, before removal), calls host `destroy` (which enforces ownership), then drops handles/listeners/tweens/cached refs; a stale proxy raises `ERR_INVALID_HANDLE`. `IsA` accepts the exact class plus `GuiObject`, `GuiBase2d` and `UILayout`. `FindFirstChild(name[, recursive])`, `GetChildren`, `GetDescendants`, `Clone`, `GetFullName` (dotted Class.Parent.Name path), `SetAttribute`/`GetAttribute` (raw Lua values on the proxy; nil removes; rejects functions/threads/non-finite numbers; requires ownership + gui_write) and `GetPropertyChangedSignal(prop)` complete the A4 surface. `CaptureFocus`/`ReleaseFocus`/`IsFocused` are TextBox-only (guarded by `gui_focus`).
- **GUI tweens:** `TweenService:Create(target, info, goals)` detects a GUI proxy target and builds a Luau `Tween` object instead of an entity tween. It requires `gui_tween`, `gui_read` and `gui_write`; the target must be owned by this script; `goals` must be a non-empty table of tweenable props (Bool/Number/Color3/Vector2/UDim/UDim2); each goal is validated/normalised by applying it to a scratch copy of the document, then the start value is read from the real document. Active tweens are capped by `max_tweens_per_script` (`ERR_LIMIT`). Methods: `Play`, `Pause`, `Cancel`, `Destroy`; properties: `Completed` (signal; no args, same as entity tweens) and `PlaybackState` ("Idle"/"Playing"/"Paused"/"Completed"/"Cancelled"). Interpolation uses the sandbox clock (`host_ctx.clock_seconds`), Delay/RepeatCount/Reverses/Time and the shared `tween_ease` math; each applied value is written through `host->set_value` (consumes mutation budget) and Bool switches at eased >= 0.5. On completion the tween is marked finished before firing `Completed`; the tick loop never touches tween state after firing in case a listener destroys/replays it. Tween state is cleared on `Cancel`/`Destroy` and on unbind.
- **Errors:** host errors surface as Lua errors with the `ERR_*` prefix from `GuiScriptHost::last_error()` (e.g. `ERR_OWNERSHIP: node is not owned by this script`, `ERR_CAPABILITY: gui_create`, `ERR_PROTECTED: the GUI root is read-only`). Cross-script reads work with `gui_read`; writes/destroys/reparenting/tweens on another script's node fail with `ERR_OWNERSHIP`.
- **Verification:** tests 13b in `tests/tests.cpp` cover creation/property get+set/enums/methods/attributes/clone/PlayerGui, real runtime pointer events (hover, down, up, activated), Once/Disconnect, listener error isolation, TextBox focus + typing + focus_lost, property_changed via Changed and GetPropertyChangedSignal, Destroying + stale handles, TweenService interpolation/Completed/Cancel/validation, cross-script ownership errors, read-only capability denial and unbound sandbox errors. Full `crumblt-tests` suite green, `ctest` 1/1.

## 30. M5 GUI renderer, room sync, Studio integration and Qt dock (stages 5–7)

- **Renderer (`gui_render.{hpp,cpp}`, 634dac6):** GL-free `build_gui_display_list(runtime, options)` produces `GuiPrimitive`s (rect, rounded rect, border, glyph, text rule, image, gradient) from the `GuiLayout` + document; `GuiRenderer` batches them into a single vertex stream with the font atlas + whitelisted image textures. Font: embedded CC0 3x5 bitmap atlas with a white cell for solid geometry (no TTF/decoder dependency); layout still uses the deterministic 0.55em/1.0em metrics so headless layout is identical. Scissor clipping per clip rect; rotation applied per-vertex about the pivot. `count_gui_draw_calls` estimates batches.
- **Renderer sub-rect offsets:** `draw_in_rect`/`draw_runtime_in_rect(target_height, offset_x, offset_y, width, height)` use `glViewport(offset_x, target_height - offset_y - height, width, height)` and scissor `out[0] = offset_x + ix0`, `out[1] = target_height - (offset_y + iyb)`; Studio draws the GUI after post-process in the viewport rect so existing 3D overlays are unaffected.
- **Perf:** 500 elements + 50 texts fixture builds a 1350-primitive display list in ~0.29–0.46 ms average with 1 draw call (targets ≤ 2 ms CPU / ≤ 64 draw calls). See test 14a output line `[gui_render] 500 elements + 50 texts: display list avg ...`.
- **Golden:** `tests/golden/gui_display_list_basic.json` verified by test 14a; regenerate with env `CRUMBLT_UPDATE_GUI_GOLDEN=1`.
- **Renderer gaps (documented in `docs/gui-renderer-checklist.md`):** TextBox caret is drawn at the end of text when focused with no blink timer, no selection highlight, no IME preedit; rounded corners are a 4-band staircase approximation; borders are four straight quads and do not follow rounded corners; no scrollbar thumb; rich-text bold = offset re-draw, italic = skew, underline = rule; world-space GUI offscreen FBO is M6.
- **Room UI (a1917e5, a1bdf04):** `gui_clone_subtree` / `gui_apply_starter_gui(starter, dst, respawn, error)` in core; room top-level `"ui": {"version":1,"document":...}` validated by `room_schema.cpp`; `serialize_room_json`/`write_room_package` take an optional `const GuiDocument* ui`; server sends `ui_sync` on channel 0 after `join_accepted` only to peers that advertised `"gui_v1":1` (client session adds it; non-opted-in peers get neither GUI fields nor new mask bits). Client `apply_room_ui` builds PlayerGui; `respawn_player_gui` clones only ResetOnSpawn=true on respawn; tick drains runtime events and fans them out to every bound client script via `LuauSandbox::pump_gui_events`; script/init failure calls `destroy_owned_by`; stop tears down.
- **Client input (db93dd6, b46a8d2):** `GuiRuntime::focus_next_text_box(forward)` backs Tab/Shift+Tab; SDL legacy and Qt clients route mouse move/down/up/wheel and key text/backspace/submit/escape/tab into the PlayerGui runtime; host overlays (Session/chat/join) draw above ScreenGui. Tests 14b cover multi-script fan-out, Tab traversal, TextBox typing/submit/escape and failure cleanup.
- **Studio (da13d4f):** `studio_play.cpp` helpers serialize/apply the StarterGui sidecar (`<room>.ui.json`), keep a Preview PlayerGui runtime for edit mode, and `sync_play_gui` pushes StarterGui into the Play PlayerGui before `ClientScriptRuntime::sync` so top-level `PlayerGui` lookups see room UI. `play_gui_pointer_move/down/up/wheel`, `play_gui_char/backspace/submit/escape/tab_focus`, `play_gui_keyboard_captured` route input. Console: `gui tree [player] [--json]`, `gui inspect <path>`, `gui dump`, `gui click <player> <path>`, `gui type <player> <path> <text>`, `gui validate`; edit-mode inspect/click/type report `PlayerGui.<...>` paths (preview is a PlayerGui built from StarterGui) and type mirrors into StarterGui Text. `gui_resolve_path` skips root aliases (`StarterGui`/`PlayerGui`/`game`/`players`/`localplayer`/`starterplayer`/`coregui`) and accepts `#id`/numeric segments; `gui_node_path` emits dotted root-first names (fallback class name).
- **Validation/Play capabilities:** `validate_script_file` (Luau) creates a scratch `GuiRuntime` seeded from `project->starter_gui`, sets `local_user_entity_id = 1` and calls `sandbox.bind_gui(&scratch_gui, 1)` with the six `gui_*` caps so GUI scripts validate; `WaitForChild` is accepted as a GUI proxy method (alias of `FindFirstChild`). Play client scripts merge the six `gui_*` caps into `opts.capabilities` when `session.script_capabilities` is non-empty.
- **Qt GUI Editor dock (4c9dfd1):** `studio_qt_panels.cpp` `GuiTreeWidget` (drag-drop reparent -> `guiReparentNode` with cycle/owner checks), insert palette, Del/Dup/Copy/Paste/Up/Down/Undo/Redo (50-entry JSON snapshot stacks + redo), StarterGui tree showing `Name [Class #id]` (+ `(script)` marker), grouped inspector with per-kind editors (Bool/Number/Enum combo/Color3 hex+picker/String (Text/PlaceholderText multi-line, Image + file picker)/Vector2/UDim/UDim2 4-field), overridden labels in gold, reset-to-default `x` erasing explicit props; script-owned nodes read-only. Dock is tabified with Inspector (Inspector raised initially).
- **Preview guides:** `ProjectState` gained `gui_device_w/h` (default 1600x900) and `gui_show_guides` (true). Edit branch of `render_scene_3d` draws a pixel-ortho overlay after the GUI pass: device aspect frame (blue), 5% safe-area inset (green), selected element outline + anchor cross (gold) using `compute_virtual_viewport(viewport_w, viewport_h, 1.0f)` (screen x = `viewport_x + vv.offset_x + vx*scale`, top-down y = `viewport_y + vv.offset_y + vy*scale`). Selected StarterGui node is mapped to Preview PlayerGui via `gui_node_path` + `gui_resolve_path`.
- **Qt Play input:** when `session.is_playing`, viewport mouse press/move/release/wheel forward device-pixel coords (`pos * devicePixelRatioF()`) and button ids 1/2/3 to `play_gui_pointer_*`; move sets `PointingHandCursor` when over interactive GUI. Keys: Esc releases TextBox capture, Tab/Shift+Tab focus traversal, Backspace, Return/Enter submit, printable text via `play_gui_char` while captured; otherwise keys still go to `keys_` for movement.
- **Gotchas found during Qt integration:** `GuiLayoutEntry`/`GuiVirtualViewport`/`compute_virtual_viewport` live in `crumblt::gui` so `studio_play.cpp` overlay code must qualify them; `studio_qt_panels.cpp` needed explicit includes for QDropEvent/QDragMoveEvent/QScrollArea/QFileDialog/QGridLayout/QDir/QLayout/QLayoutItem/QAbstractItemView; `GuiDocument::nodes_` is an `unordered_map`, so pointers to `GuiNode` stay valid across inserts while iterating children during same-doc duplicate/paste (do not rely on iterators). Inspector edits mark the project dirty and push an undo snapshot per change (typing in Text pushes per keystroke, capped at 50 entries).
- **Studio headless (4c9dfd1):** builds legacy + Qt (`crumblt-studio`, `crumblt-client`) clean; `crumblt-tests` all tests passed, `ctest` 1/1; Studio `--headless` completes with the full GUI line `commands=ok, play=ok` and manifest hash unchanged.
- **Manual checklist:** `docs/gui-renderer-checklist.md` — automated items green, windowed visual inspection still pending (headless environment).

## 31. M6 world-space GUI — BillboardGui / SurfaceGui (commit 9f279af)

- **Scope shipped:** BillboardGui (camera-facing plaques anchored to entities) and SurfaceGui (canvas mapped to one face of an adornee) as new world container classes (`GuiClass::BillboardGui = 19`, `SurfaceGui = 20`, appended after `UIScale` so old numeric ids are stable; `gui_class_is_world()`), valid only as direct PlayerGui/StarterGui children and holding elements/layout modifiers like ScreenGui. Independent world container counter vs `GuiLimits::max_screen_guis` (`ERR_LIMIT: maximum world GUI count exceeded`).
- **Properties (memory bits `A_World`/`A_Billboard`/`A_Surface`, bits 14–16):** `Adornee` (256 B sanitized), `AdorneeBone` (128 B), `AlwaysOnTop`, `MaxDistance` (default 1000, 0=unlimited, >=0, clamp 1e6), `LightInfluence` (0..1 stored), Billboard-only `StudsOffset`/`ExtentsOffsetWorldSpace` (Vector2), Surface-only `Face` 0..5 (rounded, out-of-range rejected), `SizingMode` 0..1, `PixelsPerStud` (>0, clamp 1..256); plus `Enabled`/`ResetOnSpawn`/`DisplayOrder` and class-specific canvas UDim2 defaults (Billboard `Size` {0,256}x{0,128}; Surface `CanvasSize` {0,400}x{0,300}). All validated in `GuiDocument::set_property` and round-tripped through JSON and the room `ui` document with no schema change.
- **Layout/canvas helpers (`gui.hpp`/`.cpp`):** `compute_world_layout(doc, world_id, cw, ch)` reuses the layout engine at scale 1 with no letterboxing, emits the world root entry (`is_world_gui = true`, always clipping) and children only when `Enabled`; `gui_world_canvas_size` — Billboard `Scale*256 + Offset` by `Scale*128 + Offset`; Surface FixedSize `Scale*1024 + Offset`, PixelsPerStud `face_studs * PixelsPerStud`; clamp 1..4096 per axis.
- **Face frames (local):** Front +Z right +X up +Y; Back -Z right -X up +Y; Left -X right +Z up +Y; Right +X right -Z up +Y; Top +Y right +X up -Z; Bottom -Y right +X up +Z. Quad at `base + rot*(normal*half_extent) + 0.002*rot*normal`.
- **Adornee resolution:** entity `Name`, `#id`/numeric id, optional `:Bone` suffix or `AdorneeBone`; entity transform = capsule centre; avatar box `{0.8*sx, 2*sy, 0.8*sz}` (head = +0.35*avatar_height, torso/root at transform, other bones ignored); entities with BoxCollider use `half_extents*2*abs(scale)` (collider centre ignored); otherwise `abs(scale)`.
- **Renderer (`gui_render.hpp`/`.cpp`):** refactored the display-list builder so ScreenGui and world GUIs share the layout→primitives code; added `build_world_gui_display_list`, `GuiWorldEntity`, `GuiWorldCamera`, `GuiWorldStats`, and `GuiRenderer::draw_world`. Each enabled+resolved world GUI renders into its own RGBA FBO (premultiplied `GL_ONE, GL_ONE_MINUS_SRC_ALPHA`, dims clamped 2048), then a textured 3D quad is drawn using caller camera basis (Billboard size canvas_px/64 studs; StudsOffset along camera right/up; ExtentsOffsetWorldSpace as world XZ; Surface face frame). MaxDistance culling with linear fade over the last 10% (Billboard `AlwaysOnTop` skips culling/fade; `MaxDistance=0` unlimited for both). Normal quads depth-tested back-to-front; `AlwaysOnTop` drawn after with depth test off ordered by DisplayOrder then creation order. GL attributes/matrices/FBO binding/viewport saved and restored (viewport restoration was a review fix included in `9f279af`). Under `_WIN32` FBO entry points are loaded at runtime; non-Windows `draw_world` returns 0.
- **Hosts:** Client (`client_world.cpp`) draws world GUIs before post-process from snapshot entities; Studio (`studio_play.cpp` `render_scene_3d`) draws them before post-process using the Play client PlayerGui in Play Mode or `project->starter_gui` in edit mode; batches counted in the Studio draw-call counter. World GUIs flow through StarterGui→PlayerGui apply/respawn and room package `ui` embed/parse unchanged.
- **Luau:** `Enum.Face` (Front..Bottom) and `Enum.SizingMode` (FixedSize/PixelsPerStud) added to `luau_stdlib.cpp`; sandbox enum metadata `kGuiFace`/`kGuiSizingMode` added in `gui_enum_for_prop` (required for enum assignment/reads to validate — found by tests 15d); `IsA("GuiBase2d")`/`IsA("LayerCollector")` include world classes, `IsA("GuiObject")` false; parentless `Instance.new("BillboardGui"/"SurfaceGui")` defaults to the PlayerGui root.
- **Studio Qt (`studio_qt_panels.cpp`):** palette inserts BillboardGui/SurfaceGui at the StarterGui root; inspector world property group with Face/SizingMode combos, Adornee line edit + `...` entity picker (unique Name else `#id`), AdorneeBone line edit. No viewport gizmo for world containers yet.
- **Console (`studio_console.cpp`):** `gui validate` warns on missing Adornee, empty canvas (<2 px on a 1x1 stud face) and depth > 16; OK line reports `N world GUI(s)`; tree/inspect/dump/click/type handle world nodes.
- **Tests:** `tests/tests.cpp` blocks 15a–15d (model/parenting/limits/props/defaults, world layout/clipping/disabled, canvas sizing/clamping, display-list node ids/clipping/glyphs, JSON round-trip + tampered nesting rejection, room `ui` embed/from_json/strip + StarterGui apply/respawn/script-owned survival, Luau script assertions). Five initial test-assumption fixes were made before all tests went green.
- **Verification (M6):** legacy `build` targets and Qt `build/qt` targets link clean; `crumblt-tests` 0 FAIL lines ending `all tests passed`; `ctest` 1/1; Studio `--headless` complete with GUI counters unchanged and manifest SHA256 `291493DA9E01A5F4AA08E7DD161F2D233F1D758C068CB8C9661F1392CEF76700`. Windowed visual check of the FBO path not possible headlessly (manual checklist item added).
- **Known limitations (M6, follow-ups for M7):** world GUIs are display-only (no pointer/wheel input or hit-testing into canvases); fresh FBO+texture per GUI per frame (no cache-while-unchanged); `LightInfluence` stored only (no lighting modulation); bitmap font only; no viewport gizmo; non-Windows stub.

## 32. M7 DataStore, generated API reference, benchmarks and soak (commits 74d8ce3, bb351ea)

- **DataStore (`datastore.hpp`/`.cpp`):** server-only file-backed store (`room_datastore.json` beside the room state file; atomic save on every mutation; corrupt file logs a warning and starts empty). Studio Play attaches an in-memory store; clients/rooms get none. Caps: 64 B namespace, 128 B key, 64 KiB serialized value, 1 MiB room, 1024 keys/namespace, 64 namespaces. Errors `ERR_INVALID_ARG` / `ERR_LIMIT` / `ERR_SERIALIZE` / `ERR_INVALID_STATE` / `ERR_CAPABILITY`. Luau global `datastore`: `get/set/remove/increment/list/bytes_used`; JSON arrays map to 1-based Luau tables.
- **Capability `datastore`:** strict `has_capability("datastore")` (no legacy v1.5.0 fallback); server-machine contexts only; never granted to clients. No room, snapshot or room-package schema change.
- **Generated docs (`api_reference.hpp`/`.cpp`):** `api_entries()`, `render_api_reference()`, `render_capability_matrix()` feed `docs/API_REFERENCE.md` and `docs/CAPABILITY_MATRIX.md`; test block 16b fails on drift; regenerate with `CRUMBLT_UPDATE_API_DOCS=1`. Decision: the generated API reference covers the script-facing API (Luau + WASM) only; the Studio plugin API is documented in `docs/studio-plugins.md` and Scripting_API section 15, while the capability matrix includes the 8 Studio-only plugin capabilities (40 total).
- **Benchmarks (test 16c, opt-in `CRUMBLT_RUN_BENCHMARKS=1`):** 20 Luau sandboxes x 200 ticks (assert p50/p95 <= 8 ms) plus always-on GUI display-list (500 elements + 50 labels) and avatar skinning fixtures. Recorded in `docs/benchmarks.md`: 20-script avg 0.054 ms, p50 0.044 ms, p95 0.125 ms, max 0.223 ms; GUI 0.31 ms / 1 draw call; skinning 4.33 ms per frame CPU reference.
- **Soak:** `run_soak_test.ps1` gained optional `-RoomPath`/`-ManifestPath` and keeps avatars active in headless clients; a real 30+ minute soak remains an operator step (not run here).
- **Explicitly deferred (rationale in `docs/migration-notes.md`):** audio scripting API, camera control, gamepad mapping, full ViewportFrame rendering, avatar attachments, WASM-side DataStore, marketplace/signing/WASM plugins.
- **Verification:** all legacy and Qt targets link clean; `crumblt-tests` exit 0 ending `all tests passed`; `ctest` 1/1; Studio `--headless` completes; `scripts/script_manifest.json` SHA256 `291493DA9E01A5F4AA08E7DD161F2D233F1D758C068CB8C9661F1392CEF76700` unchanged (scripts/ never autoload on server). Wasmtime `--run-self-tests` panic remains pre-existing/deferred; tunnel/handshake/limits scripts are not in the repo tree and were not rerun.

## 33. M8 Studio plugins (commit 155c4f9 + docs)

- **Host placement:** `crumblt::studio_plugins` in core (`studio_plugins.hpp`, `studio_plugin_package.cpp`, `studio_plugins.cpp`, `studio_plugin_api.cpp`) shared by unit tests, Qt Studio and legacy ImGui Studio. Plugin capabilities use a new `kCtxStudio` mask; the 8 `studio_*` capabilities are Studio-Plugin-only and never accepted by room script manifests.
- **Package/manifest (`studio_plugin_package.cpp`):** strict `plugin.json` (allowed keys `id/name/version/studio_api/entry/capabilities/deny/description/author/icon/limits`; unknown fields/caps/limits rejected; `studio_api` must be `"1"`; entry `.luau`/`.lua`; icon PNG/SVG <= 512 KiB). Path rules: forward-slash relative only, no `..`, max 240 bytes, no dot/hidden components, symlinks rejected; forbidden extensions `.exe .dll .bat .cmd .ps1 .sh .com .msi .scr .so .dylib`; <= 2 MiB and <= 500 files. Package hash = SHA-256 over sorted relative path + NUL + decimal size + NUL + bytes + NUL. `.crumblt-plugin` archive is a stored-only (uncompressed) ZIP with fixed DOS time 0 / date 0x0021 for deterministic output; extractor rejects deflated/encrypted/CRC-mismatched entries, traversal, duplicates and over-cap archives. Install record `<scope_dir>/.records/<id>.json` = `{hash, version, dev}`; scan re-checks it and marks a tampered package `error` (disabled).
- **Consent/state:** user scope `<config>/plugins` (`CRUMBLT_STUDIO_CONFIG_DIR` else `%APPDATA%/Crumblt/Studio`) and project scope `<project>/plugins`; state/consent/settings persisted in `<config>/plugin_state.json` keyed by scope + project-path hash for project plugins. First enable requires consent; adding capabilities unloads the runtime and requires re-consent; removed/unchanged caps keep grants; deny wins. `pm.scan()` never sets the runtime `enabled` flag (status comes from saved state); `startup()` starts enabled plugins.
- **Sandbox and budgets (`studio_plugins.cpp`):** one Luau sandbox per plugin with structured log tag `[plugin:<id>]`; defaults 200,000 instructions/callback, 32 MiB memory, 64 coroutines, 64 log lines/s, 50 ms warn / 200 ms limit (clamped from manifest `limits`: instr 1,000..10,000,000, memory 1..128 MiB, coroutines 1..256, log 0..1000/s, warn 1..1000 ms, limit 1..5000 ms raised to warn if lower). 5 uncaught errors within 60 s -> quarantined until re-enable/reload. Disable cancels pending tasks/waits, unregisters UI/signals and unloads the sandbox.
- **Hot reload:** dev (directory-installed) plugins reload after a 300 ms debounce; a failed reload keeps the previous instance and records `reload failed (previous instance kept): ...`. Gotcha: MinGW `std::filesystem::last_write_time` has 1 s resolution, so `latest_mtime` uses Win32 `GetFileAttributesExW` FILETIME (`uint64_t` ticks) under `_WIN32` to detect rapid saves.
- **Undo/rollback:** every callback/hook runs inside a transaction (`WorldSnapshot::capture(..., "studio")`) unless already inside an explicit `BeginUndo`/`EndUndo` scope; success pushes one undo entry, error rolls the snapshot back. Play Mode blocks `studio_scene_write` (require_scene_write error). WorldSnapshot still excludes ScriptAttributes.
- **Luau API gotchas:**
  - `node.Name` is a read-only **string** (property table rule); assigning it raises `node properties are read-only; use attributes or component tables`. Rename through `node:GetComponent("Name").Value = "NewName"` (read needs `studio_scene_read`, write needs `studio_scene_write`).
  - Entity id 0 is valid (`Baseplate` is entity 0); nullness is `entt::null`, not 0.
  - Signals (`RoomOpened`, `RoomClosed`, `SelectionChanged`, `PlayModeStarted`, `PlayModeStopped`) need **no** capability, are exposed as both `studio.<Signal>` and `studio.Signals.<Signal>`, and cap at 32 listeners each. `Selection:Get` needs `studio_scene_read`; `GetService`/`GetRoot` accept read or write.
  - `studio.Log` needs no capability (joined args, 1024 B, rate limited); Notify/Prompt/Confirm/CreatePanel/Toolbar/Menus need `studio_ui`; `Assets:Import` needs `studio_project_write` (+ `studio_files_read` for picked paths); `HttpGet` needs `studio_network` (GET only, URL <= 2048, no redirect following so 3xx -> `ERR_NETWORK HTTP status ...`, no Authorization/Cookie/custom headers, no proxy, 10 s timeouts, 1 MiB body).
  - Widget tree caps: 200 nodes, depth 16, 128 KiB content, 16 KiB props. Callback payload `{handle, widget, event, value}` (`on_click` -> click, `on_change` -> change, `on_submit` -> submit); panel `on_event` receives `{handle, event, value}`. Panel handle: `Destroy`, `SetTitle`, `SetContent`, `Update(id, props)` (merges props, null removes).
  - In examples, `local panel = studio.CreatePanel({ ..., on_event = function() panel:... end })` fails because the local is not in scope inside its own initializer; declare `local panel; panel = studio.CreatePanel(...)`.
  - Asset import naming: `name_hint` or source filename sanitized to `[A-Za-z0-9._-]` with no automatic extension; collision becomes `<stem>_<sha8><ext>`. `Assets:List` returns sorted relative names, case-insensitive filter, cap 1000.
- **Qt host (`studio_qt_plugins.cpp`):** Plugins dock/menu, panel docks (left/right default/bottom/tabbed/floating), declarative widget renderer (Label/Button/TextInput/TextArea/Checkbox/Slider/Dropdown/List/Separator/Spacer with `setAccessibleName`), toolbar/menu contributions, install/remove/consent/prompt/confirm/file dialogs, drag-drop, clipboard. `Update` rebuilds the panel widgets from the stored tree next frame, so examples write typed input values back via `panel:Update(id, {value = ...})`. WinHTTP is loaded at runtime (`winhttp.dll`); non-Windows is a stub. Qt runtime widget/dialog/HTTP interactions are not exercised headlessly (unit tests use hook stubs only) and remain a manual windowed checklist item.
- **Legacy ImGui Studio:** Help -> Plugins list window (status, declared/granted caps, last error, Enable/Disable/Reload) plus the same console commands; it states that panels/menus/toolbar render only in Qt Studio. `DeveloperConsole::plugins` is null in builds without plugin support and prints a message instead.
- **Console:** `plugins list|ls|enable <id>|disable <id>|reload <id>|consent <id>|install <path> [--project]|package <dir> [out]|remove|uninstall <id> [--keep-settings]|undo|notifications|logs [id]`; `error:`-prefixed lines are errors. Quoted-token tokenizer for paths with spaces. `package` defaults to `<dir>.crumblt-plugin`.
- **Zero schema change:** room/snapshot/room-package formats untouched; `component_schemas()` remains exactly 12 entries; plugin packages/settings never enter rooms, snapshots or room packages.
- **Examples (`plugins/examples/`):** `hello-panel` (`studio_ui`), `scene-stats` (`studio_ui`, `studio_scene_read`), `batch-rename` (`studio_ui`, `studio_scene_read`, `studio_scene_write`), each with `plugin.json`, `main.luau`, README. Test block 17b loads them from `__FILE__`-relative paths and smoke-runs greet / refresh / rename + single undo restore, so examples are part of the test fixture and must stay in the repo.
- **Verification (M8):** legacy and Qt targets link clean; `crumblt-tests` exit 0 ending `all tests passed` with 0 `FAIL line` (blocks 17, 17b; expected intentional error logs only); `ctest` 1/1; Studio `--headless` exit 0 with `[Studio] Plugins: ok (scan=1 list=1 enable_blocked=1 consent=1 enable=1 running=1 entry=1 rename=1 notify_log=1 ui=1 reader=1 play_start=1 play_block=1 play_stop=1 sig_sel=1 room_open=1 room_close=1 unload=1 dev_install=1 hot=1 hot_reload=1 package=1 zip_install=1 zip_record=1 tamper=1 remove=1).`; GUI line unchanged; gravity self-test all ok; manifest hash unchanged. Headless plugin self-test uses temp dirs and logs expected `Capability denied` lines for the reader probe.
- **Remaining manual/operator items:** windowed Qt plugin verification (dock/undock/restore, widget keyboard activation, dialog visuals, drag-drop, real WinHTTP request), 30+ minute soak, Wasmtime `--run-self-tests` panic (pre-existing), rig license provenance.

## 34. Post-M8 bug fix: avatar classification and GUI Editor insert defaults

- **Avatar misclassification:** `is_avatar` heuristics in `studio_play.cpp`, `client_world.cpp`, `raytrace_gl.hpp` and the StudioPlayer headless check matched any Mesh whose `mesh_asset` contained the substring `avatar`. Placing `avatar_animated_v3.glb` as a plain model creates a Mesh-only entity with `assets/models/avatar_animated_v3/avatar_animated_v3.glb` and no `Avatar`/`AvatarAppearance`; Studio's lit pass therefore skipped the skinned draw and fell back to the green capsule primitive, while the depth pass drew the static imported model as its shadow (green capsule + dark humanoid shadow). Shared helper `crumblt::avatar::is_legacy_avatar_capsule_asset(mesh_asset)` now matches only `avatar_capsule`; client and ray-traced `is_avatar` also include `has_appearance`. Default `Avatar`/`AvatarAppearance` entities and legacy v1.5.0 capsule rooms are unchanged; imported models render as static models. Regression test block 11d2; headless `Linked player avatar: ok` still passes.
- **GUI Editor insert defaults:** `GuiDocument` element defaults leave `Size` at UDim2(0,0,0,0), so inserted elements were invisible. `StudioWindow::guiAddElement` now seeds a visible `Size` and `Position` per class (Frame/CanvasGroup/ViewportFrame 200x120, ScrollingFrame 240x160, TextLabel 200x40 + Text "Label", TextButton 160x44 + Text "Button", TextBox 200x36 + PlaceholderText, ImageLabel/ImageButton 120x120, others 200x40) plus a status hint for the next step; the dock starts with a how-to hint. README gained a "Using the GUI Editor" section (Insert ScreenGui -> Add, select, Insert element -> Add, edit Size/Position in Transform, Play to test).
- **GUI outline removed:** the edit-mode viewport overlay no longer draws the device-aspect frame (blue) or 5% safe-area inset (green); only the selected element's bounds + anchor cross remain, still toggled by the Guides checkbox. Device preset combo still controls the virtual viewport aspect for layout.
- **Verification:** legacy and Qt targets link clean; `crumblt-tests` exit 0 ending `all tests passed` with 0 `FAIL line`; `ctest` 1/1; Studio `--headless` exit 0 (`Linked player avatar: ok`, GUI line ok, Plugins ok, Headless verification complete); gravity self-test all ok.


## Qt-only UI refactor (legacy path removed)

- Qt 6 is now a hard configure dependency; CMake fails with a clear
  `find_package(Qt6 6.5 REQUIRED ...)` error if no kit is on `CMAKE_PREFIX_PATH`.
- The Qt binaries must be launched with the Qt `bin` and MinGW runtime `bin`
  on `PATH`; `crumblt-tests.exe` also needs `wasmtime.dll` (present beside the
  server/client/studio exes; add `build/qt/src/client` to `PATH` if tests are
  run without it copied next to the test exe).
- Client uses the `net_ws` ENet-compatible shim and no longer includes
  `<enet/enet.h>`; `enet_initialize`/`enet_deinitialize` come from
  `net_ws.hpp`. Studio Play Mode still uses real ENet on loopback.
- The old `join_menu.hpp` mixed structs and helpers; helpers remain in
  `supervisor_client.cpp` and only the structs/declarations live in
  `src/client/src/join_types.hpp`.
- Capture paths (`--capture-quality`, `--capture-rt`) keep the hidden SDL
  640x480 GL context and `std::_Exit` behavior; they run headlessly with no Qt
  window shown.

- Beginner UX pass (2026-12-31): Help lives in one non-modal topic window; the
  scripting editor is a plain QPlainTextEdit subclass so line numbers, error
  highlight and Luau/WAT highlighting stay independent of the main workspace.
  GUI preview reuses `crumblt::gui::compute_layout`; plugin export reuses
  `validate_plugin_directory` / `package_plugin` so the UI checklist and
  packager always agree.

## 35. Blocky player model + Studio Play Mode third-person camera

- **Player model:** `kDefaultAvatarModelAsset/Hash` now point at
  `assets/models/avatar/blocky_avatar.glb` (SHA-256
  `9ddb4406135374b90974b3fbe7389d6bc1e570482ffb7e8b80128563c948e77e`, 6 joints,
  0 clips, 6 skinned meshes, 648 triangles, 0 images). `AvatarRenderer` accepts
  it (skeleton + geometry present); `AvatarAnimationRuntime::update` early-outs
  with no active clip and `evaluate` returns the rest pose, which
  `skin_runtime_avatar` skins. No missing-clip warning is emitted for a
  zero-clip model because update returns before state resolution.
- **Backwards compatibility:** `avatar_animated_v3.glb` is untouched, still
  packaged, and remains the explicit rig in legacy/room/state-machine tests;
  `package_release.ps1` hashes both GLBs. Snapshot/room/package schemas are
  unchanged (still 12 component schemas).
- **No insertable avatar:** removed the hierarchy `+ Avatar` button, the
  `addAvatar` scene command, and the context-menu `Add Avatar` / `Add Dummy`
  actions. `create_avatar_entity` remains for Play Mode/headless/tests only.
- **Grounding:** entity transforms are capsule centers (ground + 1.0) while
  skinned rigs have feet at model y=0, so client/Studio avatar model draws add
  `glTranslatef(0, -kCapsuleHalfHeight, 0)` before the appearance scale in both
  color and shadow passes. Capsule fallback geometry is unchanged.
- **Play camera:** `startPlay` seeds third-person look dir from editor yaw and
  pitch -0.45 rad; `paintGL` derives a view camera at
  `camera.pos - look_dir * 10` targeting `camera.pos` and passes
  `hide_local_avatar=false`; physics/network/reconcile still use `camera.pos`.
  RMB press still forwards `play_gui_pointer_down` but also starts FreeLook;
  move forwards PlayerGui and calls `camera_free_look`; release forwards
  pointer-up and ends the drag.
- **Remaining:** optional Ray Traced preview tier still proxies avatars as
  capsules (unchanged); windowed visual verification of the new model/orbit
  pending a desktop session. Rig license/provenance still needs confirmation
  (see NOTICE files).

### 35a. Studio Play local avatar jitter follow-up

- Cause: `servicePlayNetwork` called `sync_local_play_avatar(..., camera.pos)`
  after applying each snapshot, while `stepPlayMovement` synced to the
  smoothed `play_render_pos`. `render_scene_3d` reads the registry transform
  for the local avatar (it is excluded from remote interpolation), so the model
  jumped ahead to `camera.pos` on snapshot frames and back to
  `play_render_pos` on other frames.
- Fix: sync to `play_render_pos` after reconciliation, force the local
  avatar's render transform position to `play_render_pos` in
  `render_scene_3d` while playing, and pivot the Play orbit camera on the same
  smoothed position in `ViewportWidget::paintGL`. Physics, reconciliation and
  input sequencing still use `camera.pos`.
