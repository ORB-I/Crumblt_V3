# Changelog

All notable changes to Crumblt are documented here.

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
