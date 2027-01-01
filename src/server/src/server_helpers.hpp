#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "crumblt/core/capabilities.hpp"
namespace crumblt::server_helpers {
inline constexpr size_t kMaxRoomJsonBytes = 16u * 1024u * 1024u;
inline constexpr size_t kMaxScriptBytes = 1024u * 1024u;
inline constexpr size_t kMaxInlineScriptBytes = 512u * 1024u;
inline constexpr size_t kMaxManifestBytes = 64u * 1024u;
inline constexpr size_t kMaxScriptRuntimes = 16;
inline constexpr size_t kMaxJoinPayloadBytes = 16u * 1024u;
inline constexpr size_t kMaxChatPayloadBytes = 8u * 1024u;
inline constexpr size_t kMaxInputPayloadBytes = 8u * 1024u;
inline constexpr size_t kMaxChatSenderBytes = 32;
inline constexpr size_t kMaxChatTextBytes = 512;
bool parse_uint_strict(const std::string& text, uint64_t max_value, uint64_t& out);
bool script_extension_allowed(const std::filesystem::path& path);
bool safe_relative_script_path(const std::string& raw);
bool path_is_within(const std::filesystem::path& candidate, const std::filesystem::path& root);
bool capability_is_allowed(const std::string& cap);
std::string resolve_repo_file(const std::string& relative);
bool is_script_module_extension(const std::filesystem::path& path);
std::string canonical_script_key(const std::string& path);
std::string stable_script_id(const std::string& path);
std::string normalize_manifest_script_key(std::string value);
struct ScriptManifest {
    // 0 = legacy v1.5 manifest (lenient), 1 = versioned manifest.
    uint32_t version{0};
    std::string script_path;
    std::unordered_set<std::string> capabilities;
    std::unordered_set<std::string> deny;
    std::unordered_map<std::string, crumblt::capabilities::CapabilityRule> scripts;
    crumblt::capabilities::ScriptLimits limits{};
    bool persist_across_reload{false};
    std::unordered_map<std::string, bool> persist_overrides;
    std::vector<std::string> trusted_native;
    bool legacy_full_object_trust{false};
};
bool manifest_persist_for(const ScriptManifest& manifest, const std::string& script_id);
bool legacy_full_object_trust_for(const ScriptManifest& manifest, const std::string& script_id);
// Effective capability set for one script instance: manifest/per-script rule
// (deny wins, untrusted baseline) filtered by runtime context/machine.
std::unordered_set<std::string> effective_capabilities_for(
    const ScriptManifest& manifest, const std::string& script_id,
    const std::string& context = "Server", bool on_client_machine = false);
// Clamped runtime limits declared by the manifest.
crumblt::capabilities::ScriptLimits manifest_limits(const ScriptManifest& manifest);
ScriptManifest load_script_manifest(const std::string& manifest_path);
} // namespace crumblt::server_helpers
