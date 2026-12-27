# Trusted native plugins (item 5)

Native plugins are **operator-installed trusted code**: full process privileges, no sandbox, no capability model (ABI v1). They are the deliberate opposite of untrusted WASM scripts (fuel/memory limits + manifest capabilities).

## Rules
- File must be a `.dll` (Windows) / `.so` (Linux) under a `native/` directory.
- Must be listed in `scripts/script_manifest.json` under `trusted_native` (server + Studio parsers both read it).
- Must export ABI v1: `crumblt_native_abi_version()` -> 1, `crumblt_native_init(const NativeHostApi*)` -> bool, `crumblt_native_shutdown()` -> void.
- Loaded **once at server startup**. Changing the list requires a **server restart** (documented fallback; hot-reload of native code is unsafe on Windows).
- ServerScriptStorage (display: ServerModules) placement does not grant native privileges - only manifest-listed operator files load.

## Build the sample
```
g++ -shared -o native/crumblt_sample_plugin.dll native/sample_plugin.cpp -Isrc/core/include
```
Then add `"native/crumblt_sample_plugin.dll"` to `trusted_native` and restart the room server.
