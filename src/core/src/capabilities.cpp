#include "crumblt/core/capabilities.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>

#include "crumblt/core/json.hpp"

namespace crumblt::capabilities {

namespace {

constexpr uint32_t kClientCtx = kCtxClient | kCtxReplicated | kCtxEditor | kCtxModule;
constexpr uint32_t kServerCtx = kCtxServer | kCtxReplicated | kCtxEditor | kCtxModule;

const std::vector<CapabilityInfo>& table() {
    static const std::vector<CapabilityInfo> entries = {
        {"spawn_prop", "Spawn entities owned by this script instance", kCtxAny, Scope::Any},
        {"set_transform", "Move/rotate entities (ownership-checked on clients)", kCtxAny, Scope::Any},
        {"destroy_entity", "Destroy entities owned by this script instance", kCtxAny, Scope::Any},
        {"read_transform", "Read entity transforms", kCtxAny, Scope::Any},
        {"write_component", "Write ECS components on owned entities", kCtxAny, Scope::Any},
        {"read_component", "Read ECS components", kCtxAny, Scope::Any},
        {"remotes", "Use RemoteEvent/RemoteFunction networking", kCtxAny, Scope::Any},
        {"scene_query", "Query scene hierarchy and services", kCtxAny, Scope::Any},
        {"attributes", "Read/write instance attributes", kCtxAny, Scope::Any},
        {"identity", "Query local user and online users", kCtxAny, Scope::Any},
        {"log", "Emit host log lines", kCtxAny, Scope::Any},
        {"module_require", "Require ModuleScripts", kCtxAny, Scope::Any},
        {"hierarchy_read", "Read scene hierarchy nodes and properties", kCtxAny, Scope::Any},
        {"hierarchy_write", "Create/modify scene nodes, attributes and signals", kCtxAny, Scope::Any},
        {"call_scripts", "Call exported functions on other scripts", kCtxAny, Scope::Any},
        {"clone_entity", "Clone entities", kCtxAny, Scope::Any},
        {"instance_events", "Connect to instance Added/Changed/Removed events", kCtxAny, Scope::Any},
        {"avatar_read", "Read avatar appearance, state and joints", kCtxAny, Scope::Any},
        {"avatar_write", "Set avatar appearance/joint state on owned avatars", kCtxAny, Scope::Any},
        {"avatar_animate", "Play/stop avatar animation clips", kCtxAny, Scope::Any},
        {"avatar_events", "Subscribe to avatar animation/lifecycle events", kCtxAny, Scope::Any},
        {"raycast", "Cast rays against the shared physics world", kCtxAny, Scope::Any},
        {"audio", "Play/stop sounds", kCtxAny, Scope::Any},
        {"gui_create", "Create GUI documents/elements", kClientCtx, Scope::ClientMachine},
        {"gui_read", "Read GUI element properties", kClientCtx, Scope::ClientMachine},
        {"gui_write", "Modify GUI element properties", kClientCtx, Scope::ClientMachine},
        {"gui_events", "Connect to GUI input events", kClientCtx, Scope::ClientMachine},
        {"gui_focus", "Request/release GUI focus and text input capture", kClientCtx, Scope::ClientMachine},
        {"gui_tween", "Tween GUI properties", kClientCtx, Scope::ClientMachine},
        {"input", "Read user input state (client-only)", kClientCtx, Scope::ClientMachine},
        {"camera", "Read/control the local camera (client-only)", kClientCtx, Scope::ClientMachine},
        {"datastore", "Use room-scoped persistent key-value storage (server-only)", kServerCtx, Scope::ServerMachine},
        // M8 Studio plugin capabilities: Studio host context only, never
        // granted to room/server/client scripts.
        {"studio_ui", "Add plugin panels, toolbar buttons and menu items", kCtxStudio, Scope::Any},
        {"studio_scene_read", "Read the Studio hierarchy, selection, properties and assets", kCtxStudio, Scope::Any},
        {"studio_scene_write", "Create/destroy/edit Studio instances (undo-grouped)", kCtxStudio, Scope::Any},
        {"studio_project_write", "Import project assets and project settings through the host", kCtxStudio, Scope::Any},
        {"studio_files_read", "Read files explicitly picked through host file dialogs", kCtxStudio, Scope::Any},
        {"studio_files_write", "Write files explicitly picked through host file dialogs", kCtxStudio, Scope::Any},
        {"studio_network", "Host-mediated http/https requests with size and timeout caps", kCtxStudio, Scope::Any},
        {"studio_clipboard", "Read/write the system clipboard through the host", kCtxStudio, Scope::Any},
    };
    return entries;
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

bool parse_cap_list(const crumblt::json::Value& value, const std::string& where, bool strict,
                    std::unordered_set<std::string>& out, std::string& error) {
    if (!value.is_array()) {
        if (strict) {
            error = where + " must be an array of capability names";
            return false;
        }
        return true;
    }
    size_t count = 0;
    for (const auto& item : value.as_array()) {
        if (++count > 128) {
            if (strict) {
                error = where + " has too many entries (max 128)";
                return false;
            }
            break;
        }
        if (!item.is_string()) {
            if (strict) {
                error = where + " entries must be strings";
                return false;
            }
            continue;
        }
        const std::string& name = item.as_string();
        if (!is_known_capability(name)) {
            if (strict) {
                error = "unknown capability '" + name + "' in " + where;
                return false;
            }
            continue;
        }
        out.insert(name);
    }
    return true;
}

bool read_u64(const crumblt::json::Value& value, uint64_t& out) {
    if (!value.is_number()) return false;
    const double d = value.as_number();
    if (!std::isfinite(d) || d < 0.0 || d > 9007199254740992.0) return false;
    if (std::floor(d) != d) return false;
    out = static_cast<uint64_t>(d);
    return true;
}

bool parse_limits_object(const crumblt::json::Value& value, bool strict, ScriptLimits& limits,
                         std::string& error) {
    if (!value.is_object()) {
        if (strict) {
            error = "limits must be an object";
            return false;
        }
        return true;
    }
    struct Field {
        const char* key;
        uint64_t* u64_target;
        uint32_t* u32_target;
    };
    const Field fields[] = {
        {"luau_instruction_budget", &limits.luau_instruction_budget, nullptr},
        {"wasm_fuel_limit", &limits.wasm_fuel_limit, nullptr},
        {"wasm_tick_fuel", &limits.wasm_tick_fuel, nullptr},
        {"memory_limit_bytes", &limits.memory_limit_bytes, nullptr},
        {"spawn_limit", nullptr, &limits.spawn_limit},
        {"log_lines_per_sec", nullptr, &limits.log_lines_per_sec},
        {"max_module_depth", nullptr, &limits.max_module_depth},
        {"max_tick_callbacks", nullptr, &limits.max_tick_callbacks},
        {"max_payload_bytes", nullptr, &limits.max_payload_bytes},
        {"max_scripts_per_room", nullptr, &limits.max_scripts_per_room},
    };
    const auto& obj = value.as_object();
    if (strict) {
        for (const auto& [key, v] : obj) {
            bool known = false;
            for (const auto& f : fields) {
                if (key == f.key) { known = true; break; }
            }
            if (!known) {
                error = "unknown limits key '" + key + "'";
                return false;
            }
        }
    }
    for (const auto& f : fields) {
        const crumblt::json::Value* v = value.find(f.key);
        if (!v) continue;
        uint64_t parsed = 0;
        if (!read_u64(*v, parsed)) {
            if (strict) {
                error = std::string("limits.") + f.key + " must be a non-negative integer";
                return false;
            }
            continue;
        }
        if (f.u64_target) *f.u64_target = parsed;
        else *f.u32_target = static_cast<uint32_t>(std::min<uint64_t>(parsed, 0xFFFFFFFFu));
    }
    return true;
}

bool parse_rule_object(const crumblt::json::Value& value, const std::string& where, bool strict,
                       CapabilityRule& rule, std::string& error) {
    if (!value.is_object()) {
        if (strict) {
            error = where + " must be an object";
            return false;
        }
        return true;
    }
    if (strict) {
        for (const auto& [key, v] : value.as_object()) {
            (void)v;
            if (key != "capabilities" && key != "deny" && key != "untrusted") {
                error = "unknown key '" + key + "' in " + where;
                return false;
            }
        }
    }
    if (const auto* caps = value.find("capabilities")) {
        rule.has_allow_list = true;
        if (!parse_cap_list(*caps, where + ".capabilities", strict, rule.allow, error)) return false;
    }
    if (const auto* deny = value.find("deny")) {
        if (!parse_cap_list(*deny, where + ".deny", strict, rule.deny, error)) return false;
    }
    if (const auto* untrusted = value.find("untrusted")) {
        if (untrusted->is_bool()) rule.untrusted = untrusted->as_bool();
        else if (strict) {
            error = where + ".untrusted must be a boolean";
            return false;
        }
    }
    return true;
}

} // namespace

const std::vector<CapabilityInfo>& all_capabilities() { return table(); }

const CapabilityInfo* find_capability(const std::string& name) {
    for (const auto& info : table()) {
        if (name == info.name) return &info;
    }
    return nullptr;
}

bool is_known_capability(const std::string& name) {
    return find_capability(name) != nullptr;
}

std::string canonical_context_name(const std::string& context) {
    if (context == "Server") return "Server";
    if (context == "Client") return "Client";
    if (context == "Replicated") return "Replicated";
    if (context == "Editor") return "Editor";
    if (context == "Module") return "Module";
    if (context == "Studio") return "Studio";
    return "Server";
}

uint32_t context_mask_from_name(const std::string& context) {
    if (context == "Server") return kCtxServer;
    if (context == "Client") return kCtxClient;
    if (context == "Replicated") return kCtxReplicated;
    if (context == "Editor") return kCtxEditor;
    if (context == "Module") return kCtxModule;
    if (context == "Studio") return kCtxStudio;
    return 0;
}

std::unordered_set<std::string> legacy_default_capabilities() {
    return {"spawn_prop", "set_transform", "identity", "read_transform",
            "hierarchy_read", "hierarchy_write", "call_scripts"};
}

std::unordered_set<std::string> untrusted_default_capabilities() {
    return {"identity", "log", "read_transform", "hierarchy_read", "scene_query", "attributes"};
}

bool context_allows(const std::string& capability, const std::string& context,
                    bool on_client_machine) {
    const CapabilityInfo* info = find_capability(capability);
    if (!info) return false;
    const uint32_t mask = context_mask_from_name(context);
    if (mask == 0 || (info->allowed_contexts & mask) == 0) return false;
    const bool local_client_ctx = (mask == kCtxClient || mask == kCtxEditor);
    const bool local_server_ctx = (mask == kCtxServer || mask == kCtxEditor);
    switch (info->scope) {
        case Scope::Any:
            return true;
        case Scope::ClientMachine:
            if (local_client_ctx) return true;
            if (mask == kCtxReplicated || mask == kCtxModule) return on_client_machine;
            return false;
        case Scope::ServerMachine:
            if (local_server_ctx) return true;
            if (mask == kCtxReplicated || mask == kCtxModule) return !on_client_machine;
            return false;
    }
    return false;
}

std::unordered_set<std::string> filter_for_context(
    const std::unordered_set<std::string>& requested, const std::string& context,
    bool on_client_machine) {
    std::unordered_set<std::string> out;
    for (const auto& cap : requested) {
        if (context_allows(cap, context, on_client_machine)) out.insert(cap);
    }
    return out;
}

ScriptLimits default_limits() { return ScriptLimits{}; }

ScriptLimits clamp_limits(ScriptLimits limits) {
    auto clamp_u64 = [](uint64_t v, uint64_t lo, uint64_t hi) {
        return v < lo ? lo : (v > hi ? hi : v);
    };
    auto clamp_u32 = [](uint32_t v, uint32_t lo, uint32_t hi) {
        return v < lo ? lo : (v > hi ? hi : v);
    };
    limits.luau_instruction_budget =
        clamp_u64(limits.luau_instruction_budget, kMinLuauInstructionBudget, kMaxLuauInstructionBudget);
    limits.wasm_fuel_limit = clamp_u64(limits.wasm_fuel_limit, kMinWasmFuel, kMaxWasmFuel);
    limits.wasm_tick_fuel = clamp_u64(limits.wasm_tick_fuel, kMinWasmFuel, kMaxWasmFuel);
    limits.memory_limit_bytes = clamp_u64(limits.memory_limit_bytes, kMinMemoryBytes, kMaxMemoryBytes);
    limits.spawn_limit = clamp_u32(limits.spawn_limit, 0, kMaxSpawnLimit);
    limits.log_lines_per_sec = clamp_u32(limits.log_lines_per_sec, 0, kMaxLogLinesPerSec);
    limits.max_module_depth = clamp_u32(limits.max_module_depth, 1, kMaxModuleDepth);
    limits.max_tick_callbacks = clamp_u32(limits.max_tick_callbacks, 1, kMaxTickCallbacks);
    limits.max_payload_bytes = clamp_u32(limits.max_payload_bytes, 256, kMaxPayloadBytes);
    limits.max_scripts_per_room = clamp_u32(limits.max_scripts_per_room, 1, kMaxScriptsPerRoom);
    return limits;
}

std::string normalize_script_key(const std::string& key) {
    std::string out = key;
    std::replace(out.begin(), out.end(), '\\', '/');
    while (out.size() > 2 && out[0] == '.' && out[1] == '/') out.erase(0, 2);
    return to_lower_ascii(out);
}

bool parse_manifest_json(const std::string& text, CapabilityManifest& out, std::string& error) {
    out = CapabilityManifest{};
    out.limits = default_limits();
    error.clear();

    crumblt::json::Value root;
    std::string parse_error;
    if (!crumblt::json::Value::parse(text, root, parse_error) || !root.is_object()) {
        error = "manifest is not a valid JSON object" + (parse_error.empty() ? "" : (": " + parse_error));
        out.error = error;
        return false;
    }

    // Version: absent = legacy v1.5 manifest (0); present must be 1..current.
    const auto* version = root.find("version");
    bool strict = false;
    if (version) {
        uint64_t v = 0;
        if (!read_u64(*version, v) || v == 0 || v > kCapabilityManifestVersion) {
            error = "unsupported manifest version";
            out.error = error;
            return false;
        }
        out.version = static_cast<uint32_t>(v);
        strict = true;
    }

    if (strict) {
        static const char* const allowed_keys[] = {
            "version", "script", "capabilities", "deny", "scripts", "limits",
            "persist_across_reload", "persist_overrides", "trusted_native"
        };
        for (const auto& [key, value] : root.as_object()) {
            (void)value;
            bool known = false;
            for (const char* k : allowed_keys) {
                if (key == k) { known = true; break; }
            }
            if (!known) {
                error = "unknown manifest key '" + key + "'";
                out.error = error;
                return false;
            }
        }
    }

    if (const auto* script = root.find("script")) {
        if (script->is_string() && script->as_string().size() <= 512) {
            out.script_path = script->as_string();
        } else if (strict) {
            error = "script must be a string";
            out.error = error;
            return false;
        }
    }

    if (const auto* caps = root.find("capabilities")) {
        if (!parse_cap_list(*caps, "capabilities", strict, out.capabilities, error)) {
            out.error = error;
            return false;
        }
    }
    if (const auto* deny = root.find("deny")) {
        if (!parse_cap_list(*deny, "deny", strict, out.deny, error)) {
            out.error = error;
            return false;
        }
    }
    if (const auto* scripts = root.find("scripts")) {
        if (!scripts->is_object()) {
            if (strict) {
                error = "scripts must be an object";
                out.error = error;
                return false;
            }
        } else {
            size_t count = 0;
            for (const auto& [key, value] : scripts->as_object()) {
                if (++count > 256) {
                    if (strict) {
                        error = "too many scripts entries (max 256)";
                        out.error = error;
                        return false;
                    }
                    break;
                }
                const std::string norm = normalize_script_key(key);
                if (norm.empty() || norm.size() > 512) {
                    if (strict) {
                        error = "invalid script key in scripts";
                        out.error = error;
                        return false;
                    }
                    continue;
                }
                CapabilityRule rule;
                const std::string where = "scripts." + key;
                if (!parse_rule_object(value, where, strict, rule, error)) {
                    out.error = error;
                    return false;
                }
                out.scripts[norm] = std::move(rule);
            }
        }
    }
    if (const auto* limits = root.find("limits")) {
        if (!parse_limits_object(*limits, strict, out.limits, error)) {
            out.error = error;
            return false;
        }
    }
    if (const auto* persist = root.find("persist_across_reload")) {
        if (persist->is_bool()) out.persist_across_reload = persist->as_bool();
        else if (strict) {
            error = "persist_across_reload must be a boolean";
            out.error = error;
            return false;
        }
    }
    if (const auto* tn = root.find("trusted_native")) {
        if (tn->is_array()) {
            size_t count = 0;
            for (const auto& item : tn->as_array()) {
                if (++count > 16) break;
                if (!item.is_string()) {
                    if (strict) {
                        error = "trusted_native entries must be strings";
                        out.error = error;
                        return false;
                    }
                    continue;
                }
                if (item.as_string().size() <= 512) out.trusted_native.push_back(item.as_string());
            }
        } else if (strict) {
            error = "trusted_native must be an array";
            out.error = error;
            return false;
        }
    }
    if (const auto* overrides = root.find("persist_overrides")) {
        if (overrides->is_object()) {
            size_t count = 0;
            for (const auto& [key, value] : overrides->as_object()) {
                if (++count > 128) break;
                if (key.empty() || key.size() > 512) continue;
                if (value.is_bool()) out.persist_overrides[key] = value.as_bool();
                else if (strict) {
                    error = "persist_overrides values must be booleans";
                    out.error = error;
                    return false;
                }
            }
        } else if (strict) {
            error = "persist_overrides must be an object";
            out.error = error;
            return false;
        }
    }

    // Legacy manifests published before the scene object model declared no
    // capability keys and implicitly received full object-model trust. Make
    // that eligibility an explicit parse fact; any explicit capabilities or
    // deny entry opts out (deny-wins must stay enforceable). v1 is always
    // exact and never receives the legacy fallback.
    out.legacy_full_object_trust =
        (out.version == 0 && root.find("capabilities") == nullptr && out.deny.empty());
    out.limits = clamp_limits(out.limits);
    out.valid = true;
    out.error.clear();
    return true;
}

bool load_manifest_file(const std::string& path, CapabilityManifest& out, std::string& error,
                        size_t max_bytes) {
    out = CapabilityManifest{};
    out.limits = default_limits();
    error.clear();
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
        error = "manifest file not found";
        out.error = error;
        return false;
    }
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size > max_bytes) {
        error = ec ? "manifest file is unreadable" : "manifest file exceeds size limit";
        out.error = error;
        return false;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        error = "manifest file cannot be opened";
        out.error = error;
        return false;
    }
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (text.size() > max_bytes) {
        error = "manifest file exceeds size limit";
        out.error = error;
        return false;
    }
    return parse_manifest_json(text, out, error);
}

const CapabilityRule* find_script_rule(const CapabilityManifest& manifest,
                                       const std::string& script_id) {
    if (manifest.scripts.empty()) return nullptr;
    const std::string norm = normalize_script_key(script_id);
    auto exact = manifest.scripts.find(norm);
    if (exact != manifest.scripts.end()) return &exact->second;
    // Longest suffix match: key "main.luau" matches "scripts/main.luau".
    const CapabilityRule* best = nullptr;
    size_t best_len = 0;
    for (const auto& [key, rule] : manifest.scripts) {
        if (key.empty() || key.size() > norm.size()) continue;
        if (norm.size() == key.size()) {
            if (norm == key && key.size() > best_len) {
                best = &rule;
                best_len = key.size();
            }
        } else if (norm.compare(norm.size() - key.size(), key.size(), key) == 0 &&
                   norm[norm.size() - key.size() - 1] == '/' && key.size() > best_len) {
            best = &rule;
            best_len = key.size();
        }
    }
    return best;
}

bool legacy_full_object_trust_for(const CapabilityManifest& manifest,
                                  const std::string& script_id) {
    if (!manifest.legacy_full_object_trust) return false;
    if (!manifest.deny.empty()) return false;
    if (const CapabilityRule* rule = find_script_rule(manifest, script_id)) {
        if (rule->has_allow_list || rule->untrusted || !rule->deny.empty()) return false;
    }
    return true;
}

std::unordered_set<std::string> resolve_effective(const CapabilityManifest& manifest,
                                                  const std::string& script_id,
                                                  const std::string& context,
                                                  bool on_client_machine) {
    std::unordered_set<std::string> result;
    const CapabilityRule* rule = find_script_rule(manifest, script_id);
    if (rule) {
        if (rule->has_allow_list) {
            // Explicit per-script allow list replaces the manifest defaults
            // (this is also the untrusted-script case: explicit allow only).
            result = rule->allow;
        } else if (rule->untrusted) {
            result = untrusted_default_capabilities();
        } else {
            result = manifest.capabilities;
        }
        for (const auto& cap : rule->deny) result.erase(cap);
    } else {
        result = manifest.capabilities;
    }
    for (const auto& cap : manifest.deny) result.erase(cap);

    std::unordered_set<std::string> filtered;
    for (const auto& cap : result) {
        if (is_known_capability(cap) && context_allows(cap, context, on_client_machine)) {
            filtered.insert(cap);
        }
    }
    return filtered;
}

} // namespace crumblt::capabilities
