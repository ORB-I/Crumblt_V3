# Contributing to Crumblt

## Platform and toolchain

Crumblt targets Windows (SChannel TLS, Windows-only Wasmtime binary). The
supported build toolchains are MSVC and MinGW-w64 with Qt 6.5+ (Widgets,
OpenGLWidgets, OpenGL; the reference kit is Qt 6.12.1 LTS). Dependencies are
fetched and pinned by the root `CMakeLists.txt`.

```powershell
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

Use a Qt kit build directory (`build/qt`) for Studio/Client and do not mix the
standard `C:/mingw64` runtime DLLs with a Qt kit build. Keep build paths free
of spaces (SDL's `windres` step breaks on them).

## Checks before opening a change

- `crumblt-tests` passes (run from the repo root with the server/client/Qt
  runtime directories on PATH).
- `node --check` passes for changed JS/MJS files.
- `node scripts/check_web_assets.mjs` passes (use `--require-launcher` after
  generating release assets).
- PowerShell scripts parse cleanly.
- Documentation is updated alongside code (capability table in
  `Specifications/Scripting_API.md` and `docs/CAPABILITY_MATRIX.md`,
  architecture notes, console/plugin docs).

CI runs lint, an MSVC warnings-as-errors build + ctest, and a MinGW/Ninja
build + ctest + packaging validation with pinned GitHub Actions.

## Security and repository hygiene

- Never commit secrets: Supabase service-role keys, admin API secret, publish
  receipt secret, owner allowlists, tokens or `supervisor.local.json`. Only
  the public Supabase anon key belongs in `supabase.json`/web config.
- Do not commit generated build outputs, `public-releases/*` zips (only the
  tracked `latest.json` manifests), `web/public/downloads/`, local scratch
  files, audit notes, or compiled binaries. Release zips are hosted externally
  (GitHub Releases) and verified by `SHA256SUMS.txt`.
- Keep `web/public/latest.json` and `public-releases/latest.json` byte-identical,
  and keep the manifest version matched by `CMakeLists.txt` `project VERSION`.
- Text files are normalized by `.gitattributes`; do not force-add binaries.

## Release process

1. Update the version in `CMakeLists.txt` and both `latest.json` manifests;
   write release notes in `docs/releases/v<version>.md` (and optionally
   `public-releases/v<version>-release-notes.md`).
2. Build the Qt Studio/Client, launchers, server and supervisor.
3. Run `package_release.ps1` and `package_selfhost.ps1` (they validate zip
   allowlists, required files, version consistency and write `SHA256SUMS.txt`).
4. Dry-run the publish with `publish_release.ps1 -ValidateOnly`.
5. Publish with `publish_release.ps1` (requires `gh auth`); it uploads
   assets first, verifies hashes, mirrors the launcher zip, updates both
   manifests atomically and runs the web asset check with `--require-launcher`.
6. Tag the release and attach the zips/checksums to GitHub Releases.

## Third-party assets

New third-party code or assets need a license compatible with the project and
must be listed in the relevant `THIRD_PARTY_NOTICES.txt` / notices file.
Avatar models currently ship with unverified provenance — confirm terms or
replace them before a public release.
