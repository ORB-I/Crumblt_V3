#pragma once
#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <optional>
#include <map>
#include <functional>
#include "crumblt/core/wasm_sandbox.hpp"
#include "crumblt/core/luau_stdlib.hpp"

struct lua_State;

namespace crumblt::remotes { class RemoteRuntime; }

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

// Scripting API v2: runtime value + cross-sandbox bridge. Values are
// deep-copied between Luau states (no shared Lua references across scripts);
// tables are string-keyed maps (event payloads, exported config tables).
struct ScriptValue {
    enum class Type { Nil, Bool, Number, String, Table };
    Type type{Type::Nil};
    bool boolean{false};
    double number{0.0};
    std::string str;
    std::map<std::string, ScriptValue> fields;
    static ScriptValue make_nil() { return {}; }
    static ScriptValue make_bool(bool b) { ScriptValue v; v.type = Type::Bool; v.boolean = b; return v; }
    static ScriptValue make_number(double n) { ScriptValue v; v.type = Type::Number; v.number = n; return v; }
    static ScriptValue make_string(std::string s) { ScriptValue v; v.type = Type::String; v.str = std::move(s); return v; }
    static ScriptValue make_table() { ScriptValue v; v.type = Type::Table; return v; }
};

std::string script_value_to_json(const ScriptValue& value);
ScriptValue script_value_from_json(const std::string& json_text);

// Context matrix (v2 draft section 5). Direct calls are allowed only along
// these rows; require() on a non-module script is narrower (replicated only).
bool context_allows_direct(const std::string& caller, bool caller_server_instance,
                           const std::string& target, bool target_server_instance,
                           bool same_instance = false);
bool context_allows_require_script(const std::string& caller, const std::string& target,
                                   const std::string& target_service, bool caller_server_instance);

struct ScriptBridge;

// WASM parity bridge entry points: invoke a Luau script export / validate a
// non-module require from a WASM host callback.
bool bridge_call_export(ScriptBridge& bridge, uint32_t caller_id, const std::string& caller_context,
                        bool caller_server_instance, uint32_t target_id, const std::string& fn,
                        const ScriptValue& arg, bool has_arg, ScriptValue* out, std::string& error);
bool bridge_require_allowed(const ScriptBridge& bridge, uint32_t caller_id, const std::string& caller_context,
                            bool caller_server_instance, uint32_t target_id);

struct LuauSandbox;

struct ScriptPeer {
    LuauSandbox* sandbox{nullptr};
    std::string context{"Server"}; // canonical Server/Client/Replicated/Editor/Module
    std::string service;           // canonical service hosting the script entity
    bool server_instance{true};    // which machine instance (replicated scripts)
};

// One bridge per host machine (server process, each client runtime, Studio
// Play's embedded server). Peers are the runnable script sandboxes on that
// machine; ModuleScripts are loaded per requirer sandbox and are not peers.
struct ScriptBridge {
    std::unordered_map<uint32_t, ScriptPeer> peers;
    // Server -> clients relay for services.Shared.Events: event name + payload.
    std::function<void(const std::string&, const ScriptValue&)> network_fire;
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
    // Opaque handle validation: per-sandbox random magic stamped into every
    // HandleBox userdata, plus cached metatable refs per handle kind.
    uint64_t handle_magic{0};
    int handle_mt_refs[8]{};
    std::string caller_context{"Server"}; // canonical Server/Client/Replicated/Editor/Module
    bool allow_server_services{true};     // false on real clients (server-only services hidden)
    std::string player_service;           // e.g. "PlayerStorage[<uid>]" for services.PlayerSpace
    // Scripting API v2 bridge (direct calls, events, non-module require).
    ScriptBridge* bridge{nullptr};
    std::string bridge_service;
    bool bridge_server_instance{true};
    uint32_t bridge_entity_id{0};
    // M1 stage 2 signal_states: listeners + coroutine waiters keyed by
    // "evt:<name>", "bind:<id>", "tween:<id>:Completed",
    // "node:<nodekey>:<Event>", "attr:/prop:<nodekey>:<field>", "wfc:...".
    struct SignalListener { int id{0}; int fn_ref{0}; bool once{false}; };
    struct SignalState { std::vector<SignalListener> listeners; std::vector<int> waiters; };
    std::unordered_map<std::string, SignalState> signal_states;
    int next_listener_id{1};
    int next_instance_id{1};
    std::unordered_map<int, bool> bindable_destroyed;
    // TweenService state.
    struct TweenPropValue { int kind{0}; double n{0.0}, x{0.0}, y{0.0}, z{0.0}; bool b{false}; }; // 0 number, 1 vector/color, 2 bool
    struct TweenProp { std::string key, comp; TweenPropValue from, goal; };
    struct TweenState {
        int id{0};
        uint32_t target_id{0};
        std::vector<TweenProp> props;
        TweenInfoValues info;
        double base_elapsed{0.0};
        double started_at{0.0};
        bool playing{false};
        bool paused{false};
        bool finished{false};
        bool cancelled{false};
        bool started{false}; // ever played (internal: decides base_elapsed reset)
    };
    std::vector<TweenState> tweens;
    int next_tween_id{1};
    // M5 GUI scripting: bound GuiScriptHost (opaque handles, ownership, caps,
    // limits) + Luau-side listener/host-connection bookkeeping and tweens.
    std::unique_ptr<crumblt::gui::GuiScriptHost> gui_host_storage;
    // key "<handle>:<event>" -> host connection handle (one per node/event).
    std::unordered_map<std::string, int32_t> gui_host_conns;
    struct GuiTweenGoal { std::string prop; crumblt::gui::GuiValue from, to; };
    struct GuiTween {
        int id{0};
        int32_t handle{0};
        std::vector<GuiTweenGoal> goals;
        TweenInfoValues info;
        double base_elapsed{0.0};
        double started_at{0.0};
        bool playing{false};
        bool paused{false};
        bool finished{false};
        bool cancelled{false};
        bool started{false};
    };
    std::vector<GuiTween> gui_tweens;
    int next_gui_tween_id{1};
    crumblt::gui::GuiScriptHost* gui_host() const { return gui_host_storage.get(); }
    void bind_gui(crumblt::gui::GuiRuntime* runtime, uint32_t owner_script);
    void unbind_gui();
    // Advances the bound GUI host + Luau GUI tweens, drains runtime events and
    // dispatches queued host events to Luau signal listeners. Call once per tick.
    size_t pump_gui(int64_t tick, double dt_seconds);
    // Same as pump_gui but takes events already drained from the shared
    // GuiRuntime, so a host running several scripts can fan out one drain to
    // every sandbox instead of letting the first script consume them all.
    size_t pump_gui_events(int64_t tick, double dt_seconds,
                           const std::vector<crumblt::gui::GuiEvent>& events);
    // Per-tick ChildAdded/DescendantAdded/... fire budget.
    int child_events_this_tick{0};
    bool child_event_warned{false};
    std::unordered_map<uint32_t, int> script_require_refs;
    // M2 remotes: runtime link, per-remote invoke callbacks keyed
    // "<entity id>:OnServerInvoke"/":OnClientInvoke", and pending RPC invokes
    // keyed by correlation id (cid -> scheduler entry id). A result that arrives
    // synchronously during send is parked in resolved_remote_invokes until the
    // caller registers its pending entry.
    crumblt::remotes::RemoteRuntime* remote_runtime{nullptr};
    std::unordered_map<std::string, int> remote_callbacks;
    std::unordered_map<uint32_t, int> pending_remote_invokes;
    struct ResolvedRemoteInvoke { bool ok{false}; std::string result_json; std::string error; };
    std::unordered_map<uint32_t, ResolvedRemoteInvoke> resolved_remote_invokes;

    bool has_object_capability(const char* cap) const;
    void begin_host_entry() {
        if (host_entry_depth++ == 0) {
            instructions_used = 0;
            budget_error_unwinding = false;
        }
    }
    void end_host_entry() { if (host_entry_depth > 0) --host_entry_depth; }
    struct HostEntryGuard {
        LuauSandbox* sb;
        explicit HostEntryGuard(LuauSandbox* s) : sb(s) { if (sb) sb->begin_host_entry(); }
        ~HostEntryGuard() { if (sb) sb->end_host_entry(); }
        HostEntryGuard(const HostEntryGuard&) = delete;
        HostEntryGuard& operator=(const HostEntryGuard&) = delete;
    };
    size_t total_signal_entries() const {
        size_t n = 0;
        for (const auto& kv : signal_states) n += kv.second.listeners.size() + kv.second.waiters.size();
        return n;
    }
    bool consume_tick_callback() {
        if (max_tick_callbacks != 0 && tick_callbacks >= max_tick_callbacks) return false;
        ++tick_callbacks;
        return true;
    }
    void set_remote_runtime(crumblt::remotes::RemoteRuntime* runtime) { remote_runtime = runtime; }
    bool dispatch_remote_event(const std::string& name, const std::string& payload_json,
                               uint32_t caller_id, bool include_caller);
    bool dispatch_remote_invoke(const std::string& name, const std::string& payload_json,
                                uint32_t caller_id, bool include_caller,
                                std::string& result_json, std::string& error);
    void resolve_remote_invoke(uint32_t cid, bool ok, const std::string& result_json,
                               const std::string& error);
    void cancel_pending_remote_invokes();
    void bind_bridge(ScriptBridge* b, uint32_t entity_id, std::string service, bool server_instance);
    void unbind_bridge();
    void dispatch_event(const std::string& name, const ScriptValue& payload);
    bool service_visible(const std::string& canonical_service) const;
    void clear_node_refs();
    void remove_signal_waiter(int entry_id);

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
    // Host-entry depth: the instruction budget is reset only when the
    // outermost host entry starts, so nested listener/callback/remote/task
    // chains share one aggregate budget instead of each getting a fresh one.
    int host_entry_depth{0};
    bool budget_error_unwinding{false};
    uint32_t max_tick_callbacks{256};
    uint32_t tick_callbacks{0};
    bool tick_callback_limit_warned{false};
    size_t max_signal_listeners{256};
    size_t max_module_depth{16};
    // Deterministic default RNG state seeded per (script_id, generation) by
    // luau::install_stdlib(); zeroed by init_inner()/cleanup().
    uint64_t stdlib_rng_state{0};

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

// Installs global Instance.new (BindableEvent/BindableFunction), TweenService,
// game:GetService and services.TweenService. Called from init_inner() right
// after install_stdlib() and before the global freeze.
void install_runtime_extensions(lua_State* L, LuauSandbox* sb);

// Child/Descendant signal propagation. notify_child_added is called after a
// CreateChild succeeds; notify_child_removed must be called before the child
// entity is destroyed. Both propagate to sb and every peer on its bridge.
void notify_child_added(LuauSandbox* sb, uint32_t parent_id, uint32_t child_id);
void notify_child_removed(LuauSandbox* sb, uint32_t parent_id, uint32_t child_id);

// Resets the per-tick child-event budget and advances playing tweens against
// HostContext::clock_seconds. Called by execute_on_tick().
bool pump_runtime_events(lua_State* L, LuauSandbox* sb);

} // namespace crumblt::luau
