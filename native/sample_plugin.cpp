#include "crumblt/core/native_plugin.hpp"

// Sample trusted native plugin (item 5). Build:
//   g++ -shared -o native/crumblt_sample_plugin.dll sample_plugin.cpp -I../src/core/include
// Then list "native/crumblt_sample_plugin.dll" under "trusted_native" in
// scripts/script_manifest.json and restart the room server.
// NOTE: native plugins are trusted code - full process privileges, no sandbox.
// Unlike WASM capabilities, there is no per-call permission model in ABI v1.

extern "C" uint32_t crumblt_native_abi_version() { return 1; }

extern "C" bool crumblt_native_init(const crumblt::native::NativeHostApi* /*api*/) { return true; }

extern "C" void crumblt_native_shutdown() {}
