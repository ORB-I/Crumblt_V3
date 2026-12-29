# Crumblt

A small spatial game engine: a Studio editor, a WASM-sandboxed room server,
a supervisor that spawns/proxies rooms over HTTP+WebSocket, and a client.
WASM scripts run in a fuel- and memory-limited Wasmtime sandbox.

## Layout

- `src/studio` — editor (ImGui/GL, Play Mode)
- `src/server` — room server (ENet/WebSocket, ECS, WASM scripts)
- `src/supervisor` — HTTP API + `/room/<id>` tunnel proxy; owns rooms, tokens, audit log
- `src/client` — join menu + game client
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
only; normally plaintext `http`/`ws` to non-loopback hosts is refused).

## Run

```powershell
# 1. Supervisor (prints a one-time Stage-1 admin token)
.\build\src\supervisor\crumblt-supervisor.exe --port 8080

# 2. Client with that token (upload needs room:upload; join needs room:join)
.\build\src\client\crumblt-client.exe --supervisor http://127.0.0.1:8080 --admin-token <token>
```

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

## Logging

Set `CRUMBLT_LOG_LEVEL=debug|info|warn|error` to filter core structured logs
(default `info`).

## Install

`cmake --install build --prefix <dir>` copies the executables (and
`wasmtime.dll` on Windows) to `<dir>/bin`.

## License

Crumblt is licensed under the PolyForm Noncommercial License 1.0.0 ([LICENSE](LICENSE), SPDX `PolyForm-Noncommercial-1.0.0`): free for non-commercial use — including personal, hobby, educational, research, and charitable use — but commercial use or sale requires separate written permission from the licensor. Vendored third-party code under `third_party/` keeps its own licenses (e.g. Luau under MIT, see `third_party/luau/lua_LICENSE.txt`).
