#pragma once
#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <optional>
#include "crumblt/core/wasm_sandbox.hpp"

struct lua_State;

namespace crumblt::luau {

// Luau is additive: it reuses crumblt::wasm::HostContext (capabilities,
// ownership, spawn limit) 1:1 with the WASM ABI. No WASM path is modified.
inline constexpr uint64_t kDefaultInstructionBudget = 200000;
inline constexpr size_t kDefaultMemoryLimitBytes = 16u * 1024u * 1024u; // 16 MB/script
inline constexpr size_t kMaxMemoryLimitBytes = 32u * 1024u * 1024u;
inline constexpr size_t kMinMemoryLimitBytes = 4u * 1024u * 1024u; // floor: Luau openlibs+chunk load needs ~1MB; below this its page allocator corrupts on failure

// A ModuleScript available to require(): never auto-runs; loaded lazily,
// once per sandbox, in the requirer's context. Only Luau modules load.
struct ModuleSource {
    std::string name;       // entity display name / file stem
    std::string path;       // module_path (e.g. scripts/lib.luau)
    std::string runtime{"luau"};
    std::string source;
    uint32_t entity_id{0};
    std::string service;    // canonical service (e.g. ServerScriptStorage) for "sm.Name" lookup
};

struct LuauSandbox {
    lua_State* L{nullptr};
    crumblt::wasm::HostContext host_ctx;
    std::vector<uint8_t> pending_restore_blob;
    std::vector<uint32_t> owned_entity_ids;
    uint32_t spawn_limit{256};
    // ModuleScript registry for require(): sources + per-sandbox cache
    // (lua_ref handles) + active load stack for cycle detection.
    std::vector<ModuleSource> modules;
    std::unordered_map<std::string, int> module_refs;
    std::unordered_set<std::string> module_loading;
    // Scripting API v2 scene object model: cached node handles (registry refs)
    // keyed "s:<canonical service>" / "e:<entity id>", plus the caller's
    // context for visibility and capability rules.
    std::unordered_map<std::string, int> node_refs;
    std::string caller_context{"Server"}; // canonical Server/Client/Replicated/Editor/Module
    bool allow_server_services{true};     // false on real clients (server-only services hidden)
    std::string player_service;           // e.g. "PlayerStorage[<uid>]" for services.PlayerSpace

    bool has_object_capability(const char* cap) const;
    bool service_visible(const std::string& canonical_service) const;
    void clear_node_refs();

    void register_module(const ModuleSource& module);
    void clear_modules();

    bool has_init{false}, has_on_tick{false}, has_on_user_enter{false},
         has_on_user_leave{false}, has_on_serialize{false}, has_on_deserialize{false};
    std::string last_error;
    // Script output (print/warn) plus trapped errors, drained by hosts
    // (Studio console, tests). Levels: 0=print/info, 1=warn, 2=error.
    // Lines are also emitted to the core log immediately, so standalone
    // server runs show them without anyone draining.
    struct OutputLine { int level{0}; std::string text; };
    std::vector<OutputLine> pending_output;
    void drain_output(std::vector<OutputLine>& out) { out = std::move(pending_output); pending_output.clear(); }
    std::string loaded_path;
    std::string module_name;
    size_t module_byte_size{0};
    uint64_t instruction_budget{kDefaultInstructionBudget};
    size_t memory_limit{kDefaultMemoryLimitBytes};
    size_t memory_used{0};
    bool memory_exceeded{false};
    uint64_t instructions_used{0};

    LuauSandbox() = default;
    ~LuauSandbox();
    LuauSandbox(const LuauSandbox&) = delete;
    LuauSandbox& operator=(const LuauSandbox&) = delete;

    bool init(crumblt::RoomState* room, uint64_t instruction_budget = kDefaultInstructionBudget,
              size_t max_memory_bytes = kDefaultMemoryLimitBytes,
              crumblt::Registry* registry = nullptr,
              std::unordered_map<uint32_t, entt::entity>* id_to_entity = nullptr,
              uint32_t* next_ugc_id = nullptr,
              const std::unordered_set<std::string>* capabilities = nullptr,
              std::vector<uint32_t>* online_user_ids = nullptr,
              const std::string& script_id = "",
              uint64_t instance_generation = 0,
              bool persist_across_reload = false,
              uint32_t owner_entity_id = 0,
              uint32_t spawn_limit = 256);

    bool init_inner(crumblt::RoomState* room, uint64_t instruction_budget, size_t max_memory_bytes,
              crumblt::Registry* registry,
              std::unordered_map<uint32_t, entt::entity>* id_to_entity,
              uint32_t* next_ugc_id,
              const std::unordered_set<std::string>* capabilities,
              std::vector<uint32_t>* online_user_ids,
              const std::string& script_id,
              uint64_t instance_generation,
              bool persist_across_reload,
              uint32_t owner_entity_id,
              uint32_t spawn_limit);
    bool load_source(const std::string& source, const std::string& module_name, bool run_init = true);
    bool load_file(const std::string& path, const std::string& module_name, bool run_init = true);

    bool call_global(const char* name, double arg1, bool has_arg, const char* label);
    bool execute_on_tick(double dt_seconds);
    bool execute_on_user_enter(uint32_t user_entity_id);
    bool execute_on_user_leave(uint32_t user_entity_id);

    bool capture_state_blob(std::vector<uint8_t>& out_blob);
    bool restore_state_blob(const std::vector<uint8_t>& blob);

    void cleanup();
    size_t despawn_owned_entities();
    static size_t despawn_owned(crumblt::Registry& registry,
                                std::unordered_map<uint32_t, entt::entity>& id_to_entity,
                                const std::string& script_id,
                                std::optional<uint64_t> generation = std::nullopt);
};

} // namespace crumblt::luau
