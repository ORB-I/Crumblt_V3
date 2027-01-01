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
    return crumblt::capabilities::is_known_capability(cap);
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

std::unordered_set<std::string> effective_capabilities_for(
    const ScriptManifest& manifest, const std::string& script_id,
    const std::string& context, bool on_client_machine) {
    crumblt::capabilities::CapabilityManifest parsed;
    parsed.version = manifest.version;
    parsed.capabilities = manifest.capabilities;
    parsed.deny = manifest.deny;
    parsed.scripts = manifest.scripts;
    parsed.limits = manifest.limits;
    parsed.legacy_full_object_trust = manifest.legacy_full_object_trust;
    return crumblt::capabilities::resolve_effective(parsed, script_id, context, on_client_machine);
}

bool legacy_full_object_trust_for(const ScriptManifest& manifest, const std::string& script_id) {
    crumblt::capabilities::CapabilityManifest parsed;
    parsed.version = manifest.version;
    parsed.capabilities = manifest.capabilities;
    parsed.deny = manifest.deny;
    parsed.scripts = manifest.scripts;
    parsed.limits = manifest.limits;
    parsed.legacy_full_object_trust = manifest.legacy_full_object_trust;
    return crumblt::capabilities::legacy_full_object_trust_for(parsed, script_id);
}

crumblt::capabilities::ScriptLimits manifest_limits(const ScriptManifest& manifest) {
    return crumblt::capabilities::clamp_limits(manifest.limits);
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

    // Shared core parser: legacy manifests (no "version") keep v1.5 leniency;
    // version 1 manifests are validated strictly (unknown keys/caps rejected).
    crumblt::capabilities::CapabilityManifest parsed;
    std::string parse_error;
    if (!crumblt::capabilities::parse_manifest_json(json, parsed, parse_error)) {
        crumblt::log::warn(0, -1, -1, "ScriptManifest",
            "Manifest rejected (" + crumblt::io::sanitize_log_text(parse_error, 200) +
            "); all capabilities denied");
        return manifest;
    }

    manifest.version = parsed.version;
    manifest.capabilities = parsed.capabilities;
    manifest.deny = parsed.deny;
    manifest.scripts = parsed.scripts;
    manifest.limits = parsed.limits;
    manifest.persist_across_reload = parsed.persist_across_reload;
    manifest.persist_overrides = parsed.persist_overrides;
    manifest.legacy_full_object_trust = parsed.legacy_full_object_trust;

    manifest.script_path = parsed.script_path;
    if (!manifest.script_path.empty() && !safe_relative_script_path(manifest.script_path)) {
        crumblt::log::warn(0, -1, -1, "ScriptManifest",
            "Manifest script path rejected by path policy");
        manifest.script_path.clear();
    }

    for (const auto& pth : parsed.trusted_native) {
        if (pth.size() <= 512 && safe_relative_script_path(pth)) {
            manifest.trusted_native.push_back(pth);
        } else {
            crumblt::log::warn(0, -1, -1, "ScriptManifest", "Ignoring unsafe trusted_native entry");
        }
    }
    return manifest;
}


} // namespace crumblt::server_helpers
