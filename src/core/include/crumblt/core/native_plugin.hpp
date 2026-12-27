#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace crumblt::native {

struct NativeHostApi {
    void* registry_ctx{nullptr};   // opaque; plugins that need it use their own linkage
    void* room_ctx{nullptr};
};

// Native plugin ABI v1 (item 5, trusted code):
//   extern "C" uint32_t crumblt_native_abi_version();  // must return 1
//   extern "C" bool crumblt_native_init(const NativeHostApi* api);
//   extern "C" void crumblt_native_shutdown();
// Optional: on_tick(float dt) hooks are NOT in v1; plugins wire themselves
// through the host API pointers they are handed. ABI mismatch => refuse load.

struct NativePlugin {
    void* handle{nullptr};  // HMODULE / dlopen handle
    std::string path;
    std::string name;
    bool loaded{false};
};

bool native_plugin_path_allowed(const std::string& path);
// Loads + validates ABI. Returns false (plugin unloaded, error set) on any
// failure: missing file, wrong extension, path outside native/, ABI != 1.
bool load_native_plugin(const std::string& path, NativePlugin& out, std::string& error);
void unload_native_plugin(NativePlugin& plugin);

} // namespace crumblt::native