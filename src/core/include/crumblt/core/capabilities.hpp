#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace crumblt::capabilities {

// Version reported by the host ABI (env.api_version / env.api_version()).
// Bump when a host import changes signature or semantics incompatibly.
inline constexpr uint32_t kScriptAbiVersion = 2;
// Current capability manifest schema version ("version": 1). Manifests
// without a version key are treated as v1.5 legacy manifests (version 0).
inline constexpr uint32_t kCapabilityManifestVersion = 1;

// Scripting context bits, matching the canonical contexts in services.cpp.
enum ContextMask : uint32_t {
    kCtxServer     = 1u << 0,
    kCtxClient     = 1u << 1,
    kCtxReplicated = 1u << 2,
    kCtxEditor     = 1u << 3,
    kCtxModule     = 1u << 4,
    kCtxStudio     = 1u << 5, // Studio plugin host only (never room/server/client scripts)
    kCtxAny        = 0x1Fu
};

// Where a capability is meaningful. ClientMachine capabilities (gui_*,
// input, camera) only apply on a client runtime; ServerMachine capabilities
// (datastore) only apply on the authoritative server runtime.
enum class Scope : uint8_t {
    Any,
    ClientMachine,
    ServerMachine
};

struct CapabilityInfo {
    const char* name;
    const char* description;
    uint32_t allowed_contexts;
    Scope scope;
};

// Canonical capability table — single source of truth for manifest
// validation, runtime context checks, WASM import checks and docs.
const std::vector<CapabilityInfo>& all_capabilities();
const CapabilityInfo* find_capability(const std::string& name);
bool is_known_capability(const std::string& name);

std::string canonical_context_name(const std::string& context);
uint32_t context_mask_from_name(const std::string& context);

// The seven capabilities granted by v1.5.0 defaults / legacy manifests.
std::unordered_set<std::string> legacy_default_capabilities();
// Restrictive baseline for scripts marked "untrusted": true.
std::unordered_set<std::string> untrusted_default_capabilities();

// Context rules: gui_*/input/camera require a client-capable, client-machine
// context; datastore requires a server-machine context; everything else is
// allowed in any context. Unknown capability names are always denied.
bool context_allows(const std::string& capability, const std::string& context,
                    bool on_client_machine = false);
std::unordered_set<std::string> filter_for_context(
    const std::unordered_set<std::string>& requested, const std::string& context,
    bool on_client_machine = false);

// Runtime limits (Task.md C5). All values are clamped into safe ranges; the
// host applies them when creating sandboxes.
struct ScriptLimits {
    uint64_t luau_instruction_budget{200000};
    uint64_t wasm_fuel_limit{10000};
    uint64_t wasm_tick_fuel{50000};
    uint64_t memory_limit_bytes{16u * 1024u * 1024u};
    uint32_t spawn_limit{256};
    uint32_t log_lines_per_sec{64};
    uint32_t max_module_depth{16};
    uint32_t max_tick_callbacks{256};
    uint32_t max_payload_bytes{65536};
    uint32_t max_scripts_per_room{16};
};

inline constexpr uint64_t kMinLuauInstructionBudget = 1000;
inline constexpr uint64_t kMaxLuauInstructionBudget = 10000000;
inline constexpr uint64_t kMinWasmFuel = 100;
inline constexpr uint64_t kMaxWasmFuel = 10000000;
inline constexpr uint64_t kMinMemoryBytes = 64u * 1024u;
inline constexpr uint64_t kMaxMemoryBytes = 256u * 1024u * 1024u;
inline constexpr uint32_t kMaxSpawnLimit = 4096;
inline constexpr uint32_t kMaxLogLinesPerSec = 1000;
inline constexpr uint32_t kMaxModuleDepth = 64;
inline constexpr uint32_t kMaxTickCallbacks = 4096;
inline constexpr uint32_t kMaxPayloadBytes = 1024u * 1024u;
inline constexpr uint32_t kMaxScriptsPerRoom = 64;

ScriptLimits default_limits();
ScriptLimits clamp_limits(ScriptLimits limits);

// Per-script override rule ("scripts" object in the manifest).
struct CapabilityRule {
    bool has_allow_list{false};
    std::unordered_set<std::string> allow;
    std::unordered_set<std::string> deny;
    bool untrusted{false};
};

// Parsed capability manifest. Legacy v1.5 keys (script, capabilities,
// persist_across_reload, persist_overrides, trusted_native) are preserved for
// compatibility; v1 adds deny, scripts overrides, limits and strict
// validation.
struct CapabilityManifest {
    uint32_t version{0}; // 0 = legacy v1.5 manifest, 1 = current schema
    std::string script_path;
    std::unordered_set<std::string> capabilities;
    std::unordered_set<std::string> deny;
    std::unordered_map<std::string, CapabilityRule> scripts;
    ScriptLimits limits{};
    bool persist_across_reload{false};
    std::unordered_map<std::string, bool> persist_overrides;
    std::vector<std::string> trusted_native;
    bool valid{false};
    std::string error;
    // True only for a legacy (version 0) manifest that never opted into an
    // explicit capability list or deny list. Kept as an explicit parsed fact:
    // runtime object capabilities must never infer full trust from the
    // absence of a few capability names. Per-script rules are applied by
    // legacy_full_object_trust_for().
    bool legacy_full_object_trust{false};
};

// Parses and validates a manifest document. On failure returns false and
// fills error; out.valid is false and out.error mirrors the message.
// Legacy manifests (no "version" key) keep v1.5 leniency for unknown
// capability names/types; version 1 manifests reject unknown keys,
// unknown capability names, bad types and unsupported versions.
bool parse_manifest_json(const std::string& text, CapabilityManifest& out, std::string& error);
bool load_manifest_file(const std::string& path, CapabilityManifest& out, std::string& error,
                        size_t max_bytes = 64u * 1024u);

// Normalizes a script key / id for matching (forward slashes, no leading
// "./", case-insensitive).
std::string normalize_script_key(const std::string& key);
const CapabilityRule* find_script_rule(const CapabilityManifest& manifest,
                                       const std::string& script_id);

// True only for legacy manifests that did not declare a top-level capability
// or deny list, when the matching per-script rule (if any) also has no allow
// list, deny list, or untrusted marker. Version 1 manifests and every
// explicit capability/deny opt-in never receive object-model full trust.
bool legacy_full_object_trust_for(const CapabilityManifest& manifest,
                                  const std::string& script_id);

// Computes the effective capability set for one script: manifest defaults
// or per-script override (untrusted scripts start from the restrictive
// baseline), deny-wins (manifest deny + rule deny), then context filtering.
std::unordered_set<std::string> resolve_effective(const CapabilityManifest& manifest,
                                                  const std::string& script_id,
                                                  const std::string& context,
                                                  bool on_client_machine = false);

} // namespace crumblt::capabilities
