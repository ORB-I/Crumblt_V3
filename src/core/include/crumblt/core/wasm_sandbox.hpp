#pragma once

#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <optional>
#include <functional>
#include <memory>

#include <wasmtime.h>

#include "crumblt/core/room_state.hpp"
#include "crumblt/core/ecs.hpp"
#include "crumblt/core/script_errors.hpp"
#include "crumblt/core/gui_script.hpp"

namespace crumblt::physics { class PhysicsWorld; }
namespace crumblt::remotes { class RemoteRuntime; }
namespace crumblt::datastore { class DataStore; }
namespace crumblt::studio_plugins { struct PluginInstance; }

namespace crumblt::wasm {
inline constexpr uint64_t kDefaultFuelLimit = 10000;
inline constexpr uint64_t kDefaultTickFuel = 50000;
inline constexpr size_t kDefaultMemoryLimitBytes = 16u * 1024u * 1024u;
inline constexpr size_t kMaxMemoryLimitBytes = 256u * 1024u * 1024u;
inline constexpr size_t kMinMemoryLimitBytes = 64u * 1024u;

// Host context passed into WASM caller env
struct HostContext {
    crumblt::RoomState* room{nullptr};
    crumblt::Registry* registry{nullptr};
    std::unordered_map<uint32_t, entt::entity>* id_to_entity{nullptr};
    uint32_t* next_ugc_id{nullptr};
    const std::unordered_set<std::string>* capabilities{nullptr};
    // Explicit legacy-manifest object-model trust. Only manifests parsed as
    // legacy v0 with no capability/deny opt-in (and no per-script narrowing)
    // set this true; v1 and explicit allow lists stay exact.
    bool legacy_full_object_trust{false};
    std::vector<uint32_t>* online_user_ids{nullptr};
    uint32_t local_user_entity_id{0};

    // Owning script instance identity. script_id is stable across reloads
    // (a file path or inline module key); instance_generation distinguishes
    // each compiled/instantiated model of that script.
    std::string script_id;
    uint64_t instance_generation{0};
    uint32_t owner_entity_id{0};
    bool persist_across_reload{false};
    uint32_t spawn_limit{256};
    std::vector<uint32_t>* owned_entity_ids{nullptr};

    // Scripting API v2 WASM parity (section 7): env.call_script /
    // env.require callbacks wired by the host (server-only). Return true on
    // success; false maps to i32 0 in the guest.
    std::function<bool(uint32_t, const std::string&, const std::string&)> call_script_host;
    std::function<bool(uint32_t)> require_script_host;

    // Structured logging / diagnostics (M0). script_name is the display name
    // (falls back to script_id); log_sink receives sanitized lines after the
    // per-script rate limiter; emit_log also writes the stable host log line.
    std::string script_name;
    std::string script_context{"Server"};
    uint64_t current_tick{0};
    std::function<void(int level, const std::string& message)> log_sink;
    mutable crumblt::script_errors::LogRateLimiter log_limiter{};
    mutable std::unordered_set<std::string> logged_capability_denials;

    // M1 runtime foundations: deterministic/injectable script clock (elapsed
    // room seconds, advanced by the host) and the shared Jolt physics world
    // for Workspace:Raycast / env.raycast. Both may be null/zero in unit tests.
    double clock_seconds{0.0};
    crumblt::physics::PhysicsWorld* physics_world{nullptr};
    // M7 room-scoped datastore (server-machine hosts only; capability "datastore").
    crumblt::datastore::DataStore* datastore{nullptr};
    // M8 Studio plugin host (editor-only). Non-null switches object capability
    // checks to strict plugin capability mapping with no legacy fallback.
    crumblt::studio_plugins::PluginInstance* plugin_instance{nullptr};
    // Per-sandbox suspended/scheduled coroutine cap (0 = scheduler default 128).
    uint32_t max_coroutines{0};

    // M4 avatar scripting: per-entity mutation rate limit (10 calls / second,
    // fixed 1 s window) keyed by entity id and timed from clock_seconds.
    struct AvatarRateWindow { double window_start{0.0}; uint32_t count{0}; };
    mutable std::unordered_map<uint32_t, AvatarRateWindow> avatar_rate_windows;
    bool avatar_rate_allow(uint32_t entity_id) const;

    // M2 remotes: shared remote runtime for this machine plus the set of
    // remote entity handles this guest instance has connected to via
    // env.connect. disconnect() removes the handle here without unregistering
    // the shared runtime's remote registry.
    crumblt::remotes::RemoteRuntime* remote_runtime{nullptr};
    std::unordered_set<uint32_t> connected_remotes;
    std::unordered_set<uint32_t>* pending_remote_invokes{nullptr};

    // M5 GUI scripting: shared GUI runtime (document/layout/events) and the
    // per-guest scripting facade (opaque i32 handles, ownership, caps). Both
    // are null when no GUI is bound; env.gui_* then reports ERR_INVALID_STATE.
    crumblt::gui::GuiRuntime* gui_runtime{nullptr};
    crumblt::gui::GuiScriptHost* gui_host{nullptr};

    // True the first time a capability denial is seen for this script
    // instance, so repeated denials of the same capability log only once.
    bool note_capability_denial(const char* cap) const;
    // Emits a script log line (level: 0=debug, 1=info, 2=warn, 3=error)
    // through the rate limiter and structured host log. Returns false when
    // dropped by the rate limiter.
    bool emit_log(int level, const std::string& message) const;

    bool has_capability(const char* cap) const {
        if (!capabilities) return true; // Used by internal Spike A self-tests.
        return capabilities->find(cap) != capabilities->end();
    }

    entt::entity resolve_entity(uint32_t entity_id) const;
    crumblt::ecs::Transform* find_transform(uint32_t entity_id) const;
    // Sets the transform only when the entity is unowned or owned by this
    // instance (same script and generation, or an adopted persisted entity).
    bool set_entity_transform(uint32_t entity_id, const crumblt::math::Vec3& position) const;
};

// Sandbox Module Runner with Fuel & Memory Limits
struct WasmSandbox {
    wasm_engine_t* engine{nullptr};
    wasmtime_store_t* store{nullptr};
    wasmtime_context_t* context{nullptr};
    wasmtime_linker_t* linker{nullptr};
    wasmtime_instance_t instance{};
    wasmtime_func_t on_tick_fn{};
    wasmtime_func_t on_user_enter_fn{};
    wasmtime_func_t on_user_leave_fn{};
    wasmtime_func_t on_serialize_fn{};
    wasmtime_func_t on_deserialize_fn{};
    wasmtime_func_t on_remote_event_fn{};
    wasmtime_func_t on_remote_invoke_fn{};
    wasmtime_func_t on_remote_result_fn{};
    wasmtime_memory_t memory{};
    bool has_memory{false};
    bool has_on_tick{false};
    bool has_on_user_enter{false};
    bool has_on_user_leave{false};
    bool has_on_serialize{false};
    bool has_on_deserialize{false};
    bool has_on_remote_event{false};
    bool has_on_remote_invoke{false};
    bool has_on_remote_result{false};
    bool has_init{false};

    // M2 remotes: deferred delivery queue so a host callback arriving while
    // guest code is still on the stack never re-enters the Wasmtime store.
    struct DeferredRemoteCall {
        enum class Kind : uint8_t { Event, Result };
        Kind kind{Kind::Event};
        std::string name;
        std::string payload_json;
        uint32_t caller_id{0};
        bool include_caller{false};
        uint32_t cid{0};
        bool ok{false};
        std::string error;
    };
    std::vector<DeferredRemoteCall> deferred_remote_calls;
    int guest_call_depth{0};
    bool flushing_deferred_remote{false};
    HostContext host_ctx;
    // Owned per-instance GUI scripting host created by bind_gui().
    std::unique_ptr<crumblt::gui::GuiScriptHost> gui_host_storage;
    // Blob captured by the previous instance, restored before init (item 3).
    std::vector<uint8_t> pending_restore_blob;
    std::vector<uint32_t> owned_entity_ids;
    std::unordered_set<uint32_t> pending_remote_invokes;
    uint32_t spawn_limit{256};

    // Metadata for console inspection / validation.
    std::string last_error;
    std::string loaded_path;
    std::string module_name;
    size_t module_byte_size{0};
    uint64_t fuel_limit{kDefaultFuelLimit};
    size_t memory_limit{kDefaultMemoryLimitBytes};

    WasmSandbox() = default;
    ~WasmSandbox();
    WasmSandbox(const WasmSandbox&) = delete;
    WasmSandbox& operator=(const WasmSandbox&) = delete;

    bool init(crumblt::RoomState* room, uint64_t fuel_limit = kDefaultFuelLimit, size_t max_memory_bytes = kDefaultMemoryLimitBytes,
              crumblt::Registry* registry = nullptr, std::unordered_map<uint32_t, entt::entity>* id_to_entity = nullptr,
              uint32_t* next_ugc_id = nullptr,
              const std::unordered_set<std::string>* capabilities = nullptr,
              std::vector<uint32_t>* online_user_ids = nullptr,
              const std::string& script_id = "",
              uint64_t instance_generation = 0,
              bool persist_across_reload = false,
              uint32_t owner_entity_id = 0,
              uint32_t spawn_limit = 256);

    bool load_wat(const std::string& wat_str, const std::string& module_name, bool run_init = true);
    bool load_wasm(const uint8_t* wasm_data, size_t wasm_size, const std::string& module_name, bool run_init = true);
    bool load_file(const std::string& path, const std::string& module_name, bool run_init = true);

    bool call_export(wasmtime_func_t fn, const wasmtime_val_t* args, size_t nargs,
                     uint64_t fuel_to_grant, const char* label);
    bool call_export_with_results(wasmtime_func_t fn, const wasmtime_val_t* args, size_t nargs,
                                  uint64_t fuel_to_grant, const char* label,
                                  wasmtime_val_t* results, size_t nresults);

    // M2 remote lifecycle exports. Event/result delivery is deferred while a
    // guest call is active; invoke returns false with ERR_NO_HANDLER when no
    // export exists, or ERR_SCRIPT on re-entry/trap.
    bool dispatch_remote_event(const std::string& name, const std::string& payload_json,
                               uint32_t caller_id, bool include_caller);
    bool dispatch_remote_invoke(const std::string& name, const std::string& payload_json,
                                uint32_t caller_id, bool include_caller,
                                std::string& result_json, std::string& error);
    void resolve_remote_invoke(uint32_t cid, bool ok, const std::string& result_json,
                               const std::string& error);
    void flush_deferred_remote_calls();
    // M5 GUI scripting bindings. bind_gui installs a GuiScriptHost owned by
    // owner_script for the given runtime (caps come from the capabilities
    // pointer passed to init()); unbind_gui drops it. pump_gui advances the
    // host for one tick and delivers queued runtime events to this guest.
    void bind_gui(crumblt::gui::GuiRuntime* runtime, uint32_t owner_script);
    void unbind_gui();
    size_t pump_gui(int64_t tick, double dt_seconds);
    // Same as pump_gui but delivers events already drained from the shared
    // GuiRuntime (multi-script fanout).
    size_t pump_gui_events(int64_t tick, double dt_seconds,
                           const std::vector<crumblt::gui::GuiEvent>& events);

    bool execute_on_tick(uint64_t fuel_to_grant = kDefaultFuelLimit);
    bool execute_on_user_enter(uint32_t user_entity_id, uint64_t fuel_to_grant = kDefaultFuelLimit);
    bool execute_on_user_leave(uint32_t user_entity_id, uint64_t fuel_to_grant = kDefaultFuelLimit);

    // State migration (item 3): optional blob exports on_serialize() -> (i32,i32)
    // and on_deserialize(i32,i32), reading/writing the exported memory.
    // Blob captured before despawn/cleanup by loaders; restored after
    // instantiate, before init. Requires exported memory + both exports.
    bool capture_state_blob(std::vector<uint8_t>& out_blob);
    bool restore_state_blob(const std::vector<uint8_t>& blob, uint64_t fuel_to_grant = kDefaultFuelLimit);

    void cleanup();

    // Despawn every entity spawned by this concrete script instance. Only
    // entities still tagged with this instance's script ID + generation are
    // destroyed; anything adopted by a newer generation is left alone.
    size_t despawn_owned_entities();

    // Registry-level cleanup used on startup/reload before a fresh instance
    // is created. When generation is nullopt, matches every generation of the
    // script (default non-persistent reload behavior).
    static size_t despawn_owned(crumblt::Registry& registry,
                                std::unordered_map<uint32_t, entt::entity>& id_to_entity,
                                const std::string& script_id,
                                std::optional<uint64_t> generation = std::nullopt);

    std::vector<std::string> export_names() const;

    static void print_and_free_error(wasmtime_error_t* error, const char* context_name);
    static void print_and_free_trap(wasm_trap_t* trap);
    static std::string format_error(wasmtime_error_t* error, const char* context_name);
    static std::string format_trap(wasm_trap_t* trap);
};

} // namespace crumblt::wasm
