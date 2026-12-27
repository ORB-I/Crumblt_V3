#include "server_helpers.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/json.hpp"
#include "crumblt/core/logger.hpp"
#include <algorithm>
#include <cctype>
namespace crumblt::server_helpers {



bool parse_uint_strict(const std::string& text, uint64_t max_value, uint64_t& out) {
    if (text.empty()) return false;
    uint64_t value = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return false;
        const unsigned digit = static_cast<unsigned>(c - '0');
        if (value > (max_value - digit) / 10) return false;
        value = value * 10 + digit;
    }
    out = value;
    return true;
}

bool script_extension_allowed(const std::filesystem::path& path) {
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext == ".wat" || ext == ".wast" || ext == ".wasm" || ext == ".luau";
}

bool safe_relative_script_path(const std::string& raw) {
    if (raw.empty() || raw.size() > 512) return false;
    for (unsigned char c : raw) {
        if (c < 0x20 || c == 0x7f) return false;
    }
    std::string normalized = raw;
    std::replace(normalized.begin(), normalized.end(), '\\', '/');
    if (normalized.front() == '/' || normalized.find(':') != std::string::npos) return false;
    size_t start = 0;
    while (start <= normalized.size()) {
        const size_t slash = normalized.find('/', start);
        const std::string part = normalized.substr(
            start, slash == std::string::npos ? std::string::npos : slash - start);
        if (part.empty() || part == "." || part == "..") return false;
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    return script_extension_allowed(std::filesystem::path(normalized));
}

bool path_is_within(const std::filesystem::path& candidate,
                    const std::filesystem::path& root) {
    std::error_code ec;
    const std::filesystem::path c = std::filesystem::weakly_canonical(candidate, ec);
    if (ec || c.empty()) return false;
    const std::filesystem::path r = std::filesystem::weakly_canonical(root, ec);
    if (ec || r.empty()) return false;
    auto ci = c.begin();
    auto ri = r.begin();
    for (; ri != r.end(); ++ri, ++ci) {
        if (ci == c.end() || *ci != *ri) return false;
    }
    return true;
}

bool capability_is_allowed(const std::string& cap) {
    static const std::unordered_set<std::string> allowed = {
        "spawn_prop", "set_transform", "identity", "read_transform"
    };
    return allowed.find(cap) != allowed.end();
}
std::string resolve_repo_file(const std::string& relative) {
    namespace fs = std::filesystem;
    std::vector<std::string> candidates = {
        relative,
        "../" + relative,
        "../../" + relative,
        "../../../" + relative
    };
    for (const auto& c : candidates) {
        std::error_code ec;
        if (fs::exists(c, ec)) return c;
    }
    return relative;
}

bool is_script_module_extension(const std::filesystem::path& path) {
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext == ".wat" || ext == ".wast" || ext == ".wasm" || ext == ".luau";
}

std::string canonical_script_key(const std::string& path) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path canonical = fs::weakly_canonical(fs::path(path), ec);
    if (ec || canonical.empty()) canonical = fs::path(path).lexically_normal();
    std::string key = canonical.generic_string();
#ifdef _WIN32
    std::transform(key.begin(), key.end(), key.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
#endif
    return key;
}

// Stable identity tag persisted in UgcOwner: project-relative "scripts/..."
// wherever possible so ownership survives restarts from another working dir.
std::string stable_script_id(const std::string& path) {
    std::string key = canonical_script_key(path);
    static const std::string marker = "/scripts/";
    const size_t pos = key.rfind(marker);
    if (pos != std::string::npos) return key.substr(pos + 1);
    return key;
}

std::vector<std::string> list_autoload_script_files() {
    namespace fs = std::filesystem;
    std::vector<std::string> files;
    std::error_code ec;
    const fs::path scripts_dir = resolve_repo_file("scripts");
    if (!fs::is_directory(scripts_dir, ec)) return files;
    for (const auto& entry : fs::directory_iterator(scripts_dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        if (!is_script_module_extension(entry.path())) continue;
        files.push_back(entry.path().generic_string());
    }
    std::sort(files.begin(), files.end());
    return files;
}

std::string normalize_manifest_script_key(std::string value) {
    std::replace(value.begin(), value.end(), '\\', '/');
    while (value.size() > 2 && value[0] == '.' && value[1] == '/') {
        value.erase(0, 2);
    }
    return value;
}


// Resolve persist_across_reload for one script. An explicit per-script entry
// in persist_overrides wins; otherwise the manifest-level flag applies.
bool manifest_persist_for(const ScriptManifest& manifest, const std::string& script_id) {
    const std::string norm = normalize_manifest_script_key(script_id);
    for (const auto& entry : manifest.persist_overrides) {
        const std::string key = normalize_manifest_script_key(entry.first);
        if (key.empty()) continue;
        if (norm == key || (norm.size() > key.size() &&
                            norm.compare(norm.size() - key.size(), key.size(), key) == 0 &&
                            norm[norm.size() - key.size() - 1] == '/')) {
            return entry.second;
        }
    }
    return manifest.persist_across_reload;
}

ScriptManifest load_script_manifest(const std::string& manifest_path) {
    ScriptManifest manifest;
    std::string json;
    std::string read_error;
    if (!crumblt::io::read_file(manifest_path, json, &read_error, kMaxManifestBytes)) {
        crumblt::log::warn(0, -1, -1, "ScriptManifest",
            "Manifest unavailable: " + crumblt::io::sanitize_log_text(manifest_path) + " (" +
            read_error + "); all capabilities denied");
        return manifest;
    }
    crumblt::json::Value root;
    std::string parse_error;
    if (!crumblt::json::Value::parse(json, root, parse_error) || !root.is_object()) {
        crumblt::log::warn(0, -1, -1, "ScriptManifest",
            "Manifest is not valid JSON (" + parse_error + "); all capabilities denied");
        return manifest;
    }

    const auto* script = root.find("script");
    if (script && script->is_string() && script->as_string().size() <= 512) {
        manifest.script_path = script->as_string();
        if (!manifest.script_path.empty() && !safe_relative_script_path(manifest.script_path)) {
            crumblt::log::warn(0, -1, -1, "ScriptManifest",
                "Manifest script path rejected by path policy");
            manifest.script_path.clear();
        }
    }

    if (const auto* caps = root.find("capabilities")) {
        if (caps->is_array()) {
            const size_t limit = std::min<size_t>(caps->size(), 64);
            for (size_t i = 0; i < limit; ++i) {
                const auto& item = caps->as_array()[i];
                if (!item.is_string()) continue;
                if (capability_is_allowed(item.as_string())) {
                    manifest.capabilities.insert(item.as_string());
                } else {
                    crumblt::log::warn(0, -1, -1, "ScriptManifest",
                        "Ignoring unknown capability: " + crumblt::io::sanitize_log_text(item.as_string(), 64));
                }
            }
        }
    }

    if (const auto* persist = root.find("persist_across_reload")) {
        if (persist->is_bool()) manifest.persist_across_reload = persist->as_bool();
    }

    if (const auto* tn = root.find("trusted_native")) {
        if (tn->is_array()) {
            const size_t limit = std::min<size_t>(tn->size(), 16);
            for (size_t i = 0; i < limit; ++i) {
                const auto& item = tn->as_array()[i];
                if (!item.is_string()) continue;
                const std::string& pth = item.as_string();
                if (pth.size() <= 512 && safe_relative_script_path(pth)) manifest.trusted_native.push_back(pth);
                else crumblt::log::warn(0, -1, -1, "ScriptManifest", "Ignoring unsafe trusted_native entry");
            }
        }
    }
    if (const auto* overrides = root.find("persist_overrides")) {
        if (overrides->is_object()) {
            size_t count = 0;
            for (const auto& [key, value] : overrides->as_object()) {
                if (++count > 128) {
                    crumblt::log::warn(0, -1, -1, "ScriptManifest",
                        "Too many persist_overrides entries; extra entries ignored");
                    break;
                }
                if (key.empty() || key.size() > 512) continue;
                if (value.is_bool()) manifest.persist_overrides[key] = value.as_bool();
            }
        }
    }
    return manifest;
}


} // namespace crumblt::server_helpers
