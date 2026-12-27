#include "crumblt/core/native_plugin.hpp"
#include <algorithm>
#include <filesystem>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace crumblt::native {
namespace {
std::string lower_ext(const std::string& p) {
    auto dot = p.find_last_of('.');
    if (dot == std::string::npos) return {};
    std::string e = p.substr(dot);
    std::transform(e.begin(), e.end(), e.begin(), [](unsigned char c){ return static_cast<char>(std::tolower(c)); });
    return e;
}
std::string component(const std::string& p, size_t idx) {
    std::vector<std::string> parts;
    std::string cur;
    for (char c : p) {
        if (c == '/' || c == '\\') { if (!cur.empty()) parts.push_back(cur); cur.clear(); }
        else cur += c;
    }
    if (!cur.empty()) parts.push_back(cur);
    return idx < parts.size() ? parts[idx] : std::string{};
}
} // namespace

bool native_plugin_path_allowed(const std::string& path) {
    if (path.empty() || path.size() > 512) return false;
    const std::string ext = lower_ext(path);
#ifdef _WIN32
    if (ext != ".dll") return false;
#else
    if (ext != ".so") return false;
#endif
    // Must live under a native/ directory component (trusted-code drop zone):
    // e.g. native/foo.dll or plugins/native/foo.dll. This is the ONLY plugin
    // path policy in v1; the manifest "trusted_native" list is the gate.
    std::string norm = path;
    std::replace(norm.begin(), norm.end(), '\\', '/');
    size_t pos = 0;
    while (true) {
        pos = norm.find("native/", pos);
        if (pos == std::string::npos) return false;
        if (pos == 0 || norm[pos - 1] == '/') return true;
        pos += 7;
    }
}

using abi_version_fn = uint32_t (*)();
using init_fn = bool (*)(const NativeHostApi*);
using shutdown_fn = void (*)();
constexpr uint32_t kNativeAbiVersion = 1;

bool load_native_plugin(const std::string& path, NativePlugin& out, std::string& error) {
    out = NativePlugin{};
    error.clear();
    if (!native_plugin_path_allowed(path)) {
        error = "native plugin path refused (must be a .dll/.so under a native/ directory)";
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec) {
        error = "native plugin file not found: " + path;
        return false;
    }
    void* handle = nullptr;
#ifdef _WIN32
    handle = reinterpret_cast<void*>(LoadLibraryA(path.c_str()));
#else
    handle = dlopen(path.c_str(), RTLD_NOW);
#endif
    if (!handle) { error = "native plugin load failed: " + path; return false; }
    auto sym = [&](const char* name) -> void* {
#ifdef _WIN32
        return reinterpret_cast<void*>(GetProcAddress(reinterpret_cast<HMODULE>(handle), name));
#else
        return dlsym(handle, name);
#endif
    };
    auto* ver = reinterpret_cast<abi_version_fn>(sym("crumblt_native_abi_version"));
    auto* init = reinterpret_cast<init_fn>(sym("crumblt_native_init"));
    auto* shutdown = reinterpret_cast<shutdown_fn>(sym("crumblt_native_shutdown"));
    if (!ver || !init || !shutdown) {
        error = "native plugin missing required exports (crumblt_native_abi_version/init/shutdown)";
#ifdef _WIN32
        FreeLibrary(reinterpret_cast<HMODULE>(handle));
#else
        dlclose(handle);
#endif
        return false;
    }
    if (ver() != kNativeAbiVersion) {
        error = "native plugin ABI version mismatch (expected 1)";
#ifdef _WIN32
        FreeLibrary(reinterpret_cast<HMODULE>(handle));
#else
        dlclose(handle);
#endif
        return false;
    }
    NativeHostApi api{}; // v1: no host pointers handed out yet
    if (!init(&api)) {
        error = "native plugin init refused";
#ifdef _WIN32
        FreeLibrary(reinterpret_cast<HMODULE>(handle));
#else
        dlclose(handle);
#endif
        return false;
    }
    out.handle = handle;
    out.path = path;
    out.name = std::filesystem::path(path).stem().string();
    out.loaded = true;
    return true;
}

void unload_native_plugin(NativePlugin& plugin) {
    if (!plugin.loaded || !plugin.handle) return;
    auto sym = [&](const char* name) -> void* {
#ifdef _WIN32
        return reinterpret_cast<void*>(GetProcAddress(reinterpret_cast<HMODULE>(plugin.handle), name));
#else
        return dlsym(plugin.handle, name);
#endif
    };
    if (auto* shutdown = reinterpret_cast<shutdown_fn>(sym("crumblt_native_shutdown"))) shutdown();
#ifdef _WIN32
    FreeLibrary(reinterpret_cast<HMODULE>(plugin.handle));
#else
    dlclose(plugin.handle);
#endif
    plugin = NativePlugin{};
}

} // namespace crumblt::native