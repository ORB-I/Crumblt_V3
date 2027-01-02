# Changelog

All notable changes to Crumblt are documented here.

## [2.0.3] - 2027-01-01

### Security
- Hardened play history against forged records and room-ID enumeration
  (pentest #9600): the supervisor now issues a short-lived HMAC-signed play
  receipt only while the caller's account identity has a live tunnel to the
  room, and Supabase's `record_play` RPC requires that receipt, the issue
  time, and a published verified room. Every failure returns the same
  `play not allowed` error. Requires re-running `publish_bridge_patch.sql`
  and updating the supervisor.

### Studio
- Scale gizmo now keeps the grabbed face bead pinned under the pointer: the
  dragged face follows the cursor 1:1 in screen space with the opposite face
  anchored, so resizing a large part is no longer overly fast and repeated
  drags stay linear instead of compounding.

## [2.0.2] - 2027-01-01

### Client
- Fixed "Could not launch Studio" in launcher-installed setups: the Client now
  finds `crumblt-studio.exe` in the launcher's versioned layout
  (`%LOCALAPPDATA%\Crumblt\studio\<version>\`), preferring the same version
  as the running client and falling back to the newest installed Studio.

## [2.0.1] - 2027-01-01

### Studio
- Face-anchored scaling: dragging a Scale handle resizes only toward the
  side being pulled; the opposite face stays fixed.
- New transform gizmos: dual-ended Move arrows, shaded Scale spheres on
  both faces of each axis, and solid Rotate rings, with hover/active
  highlighting and an updated Help entry.

### Security and stability
- Hardened admin API, publish receipts, RPC-only room/profile/punishment
  writes and Supabase RLS; updated SQL patches for moderator/tester roles and
  punishments.
- Restricted script capabilities, manifest script limits, plugin file/network
  access and Luau handle opacity/budgets; pinned dependencies and expanded CI
  (lint, MSVC, MinGW packaging, release gates).
- Hardened launcher manifest/download paths and update integrity checks;
  bounded supervisor token storage, fail-closed errors and atomic writes.
- Windows supervisor service now passes secrets via environment variables and
  copies MinGW runtime DLLs from the compiler bin during install.
- Fixed Jolt static-body quadtree exhaustion and Studio Play/plugin/publish
  edge cases.

### Self-hosting
- `crumblt-selfhost-v2.0.1-win64.zip` bundle with supervisor, room server,
  wasmtime runtime, MinGW runtime DLLs, README and notices. Requires
  `CRUMBLT_ADMIN_API_SECRET` and a publish receipt secret configured
  host-locally; re-run the Supabase SQL patches in order.

## [2.0.0] - 2026-12-31

### Studio
- Built-in searchable Help window and Scripting IDE with Luau/WASM syntax
  highlighting, line numbers and tabs.
- Visual GUI Editor and Create GUI wizard, StarterGui authoring, and
  world-space BillboardGui/SurfaceGui.
- Studio plugins: validation, install/remove/consent flow, sandboxed Luau
  plugin API, declarative panel widgets, undo-grouped scene access and hot
  reload.
- Animated avatars with a new blocky default player model; legacy animated rig
  kept for older rooms.
- Third-person Play Mode orbit camera.

### Scripting
- Luau scripting API: instances, signals, bindables, services, task
  scheduling, TweenService, raycast, JSON/clock helpers, generated API
  reference and capability matrix.
- Typed `RemoteEvent`/`RemoteFunction` remotes with payload validation and
  rate limits.
- Room-scoped, capability-gated DataStore.
- World-space GUI scripting (PlayerGui, focus, TextBox, tweens).

### Client and rooms
- Qt 6 Widgets-only Studio and Client UI; legacy SDL/ImGui shell removed.
- Skinned animated avatar rendering, replication and animation state machine,
  with capsule fallback for older rooms.

### Security and hardening
- Admin API access requires the admin API secret or an owner token; peer-IP
  loopback trust removed, reverse-proxy deployment documented with the secret.
- Device auth no longer accepts caller-chosen install IDs; login throttling,
  verified publish receipts, RPC-only room/punishment/profile writes and
  tightened Supabase RLS.
- Script capability allow lists no longer gain implicit full object-model
  trust; manifest limits enforced and validated; Studio plugin network/file
  access restricted; launcher update integrity checks hardened.
- Release packaging validates exact zip contents, required files and
  `SHA256SUMS.txt`; CI pinned and expanded (lint, MSVC, MinGW packaging).
- Replaced third-party error sound with an original synthesized tone; added
  per-bundle third-party notices and governance docs.

### Self-hosting
- `crumblt-selfhost-v2.0.0-win64.zip` bundle with supervisor, room server,
  wasmtime runtime, MinGW runtime DLLs, README and notices. Requires
  `CRUMBLT_ADMIN_API_SECRET` and a publish receipt secret configured host-locally.

### Known issues / caveats
- Avatar models (`blocky_avatar.glb`, `avatar_animated_v3.glb`) shipped with
  unverified provenance/redistribution terms; confirm or replace before a
  public release.
- Linux/macOS builds remain unsupported.
- Live deployments must re-run the Supabase SQL patches in order and restart
  the supervisor with the receipt/admin secrets configured.
