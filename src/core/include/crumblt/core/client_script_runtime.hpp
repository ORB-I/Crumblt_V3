#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "crumblt/core/capabilities.hpp"
#include "crumblt/core/ecs.hpp"
#include "crumblt/core/ecs/components.hpp"
#include "crumblt/core/ecs/snapshot.hpp"
#include "crumblt/core/gui.hpp"
#include "crumblt/core/luau_sandbox.hpp"
#include "crumblt/core/remotes.hpp"
#include "crumblt/core/room_state.hpp"
#include "crumblt/core/wasm_sandbox.hpp"

namespace crumblt::client_script {

// Local client-script entities use ids in [1,000,000, 2^20) so they never
// collide with server entity ids (server UGC ids start at 500, avatars are
// below 100,000). 1,048,575 is the EnTT 20-bit entity index ceiling.
inline constexpr uint32_t kLocalEntityIdBase = 1000000;
inline constexpr const char* kClientScriptIdPrefix = "client:";
inline constexpr size_t kMaxClientScriptBytes = 512u * 1024u;

struct Options {
    // Studio Play Mode host: Editor-context scripts run in addition to
    // Client/Replicated scripts. Real clients keep this false.
    bool allow_editor{false};
    std::unordered_set<std::string> capabilities{
        "spawn_prop", "set_transform", "identity", "read_transform",
        "hierarchy_read", "hierarchy_write", "call_scripts", "remotes",
        "avatar_read", "avatar_write", "avatar_animate", "avatar_events",
        "gui_create", "gui_read", "gui_write", "gui_events", "gui_focus", "gui_tween"};
    // Runtime limits (manifest "limits"; defaults match v1.5 behavior).
    crumblt::capabilities::ScriptLimits limits{};
    // Optional host relay for script output (print=0, warn=1, error=2).
    // Studio Play forwards these into the Developer Console queue; the real
    // client leaves it empty and prints to stdout.
    std::function<void(int level, const std::string& source, const std::string& text)> output_sink;
};

// Runs client-side scripts (Client, Replicated, and Editor in Studio Play)
// and ModuleScripts from the authoritative snapshot the client applied.
// Each script gets its own sandbox (Luau or WASM); Luau sandboxes receive
// every active ModuleScript for require(). Local entities spawned by these
// scripts are owned with script_id "client:<entity_id>" so they can be
// preserved across snapshot applies and cleaned up on stop/rebuild.
class ClientScriptRuntime {
public:
    ClientScriptRuntime(crumblt::Registry& registry, uint32_t my_entity_id = 0,
                        Options options = {});
    ~ClientScriptRuntime();

    ClientScriptRuntime(const ClientScriptRuntime&) = delete;
    ClientScriptRuntime& operator=(const ClientScriptRuntime&) = delete;

    // Reconcile runnable scripts/modules with the snapshot the client just
    // applied. Rebuilds sandboxes only when the script/module set or a source
    // changed. Delivers on_user_enter/on_user_leave for snapshot avatar
    // changes. Returns true when a rebuild happened.
    bool sync(const crumblt::WorldSnapshot& snapshot);

    // Advance all sandboxes once: on_tick(dt) per tick_interval, then drain
    // script output. Failed scripts despawn their owned local entities.
    void tick(double dt_seconds);

    // Deliver a networked replicated event (services.Shared.Events) to every
    // client-side sandbox on this machine, including required modules.
    void dispatch_event(const std::string& name, const std::string& payload_json);

    // Local bridge for direct calls between scripts on this client.
    crumblt::luau::ScriptBridge& bridge() { return bridge_; }

    // M2 remotes: transport and incoming packet interface for client scripts.
    // The host sends packets from the callback (reliable hint true/false),
    // feeds remote_* packets into on_remote_packet, and calls on_disconnect
    // when the session ends so pending invokes fail with ERR_DISCONNECT.
    void set_remote_transport(std::function<void(const std::string& json, bool reliable)> cb);
    void on_remote_packet(const std::string& json);
    void on_disconnect(const std::string& reason = "disconnected");
    crumblt::remotes::RemoteRuntime& remotes() { return remotes_; }
    const crumblt::remotes::RemoteRuntime& remotes() const { return remotes_; }

    // Shared Jolt prediction world for Workspace:Raycast / env.raycast.
    void set_physics_world(crumblt::physics::PhysicsWorld* world) { physics_world_ = world; }
    double clock_seconds() const { return clock_seconds_; }

    // M5 GUI: per-client PlayerGui document owned by this runtime. Client
    // sandboxes bind to it with owner_script = their script entity id, so
    // each script can only modify the GUI nodes it created; room StarterGui
    // clones stay owner_script 0 (script-write protected).
    crumblt::gui::GuiRuntime& gui_runtime() { return gui_runtime_; }
    const crumblt::gui::GuiRuntime& gui_runtime() const { return gui_runtime_; }
    // Parses a StarterGui document (JSON text from the room "ui" section /
    // ui_sync) and replaces the room clones in PlayerGui. An empty string or
    // present=false clears the room clones. Returns false with *error on an
    // invalid document (previous room GUI is left untouched).
    bool apply_room_ui(const std::string& starter_gui_json, std::string* error = nullptr);
    // Re-applies ResetOnSpawn=true StarterGui screens (respawn / character
    // reset). Script-owned screens are preserved. Returns screens applied.
    size_t respawn_player_gui(std::string* error = nullptr);
    bool has_starter_gui() const { return has_starter_gui_; }

    // Stop every sandbox and despawn all locally spawned client entities.
    void stop();

    // Ids of locally spawned (client-script-owned) entities in the registry.
    // Collected before a snapshot apply so those entities are preserved.
    std::unordered_set<uint32_t> local_entity_ids() const;

    size_t script_count() const { return entries_.size(); }
    size_t module_count() const { return modules_.size(); }
    const std::string& signature() const { return snapshot_signature_; }
    uint32_t my_entity_id() const { return my_entity_id_; }
    const std::unordered_map<uint32_t, entt::entity>& id_to_entity() const { return id_to_entity_; }
    uint32_t next_local_id() const { return next_ugc_id_; }

private:
    struct ModuleData {
        std::string name;
        std::string path;
        std::string runtime{"luau"};
        std::string source;
        uint32_t entity_id{0};
        std::string service; // canonical service name for "sm.Name" lookup
    };
    struct ScriptCandidate {
        uint32_t entity_id{0};
        std::string name;
        std::string path;
        std::string runtime{"wasm"};
        std::string source;
        uint64_t fuel_limit{10000};
        uint32_t tick_interval{1};
        bool binary_wasm{false};
        std::string context{"Client"};
        std::string service;
    };
    struct Entry {
        uint32_t entity_id{0};
        std::string script_id;
        std::string runtime;
        std::string name;
        std::string service;
        uint64_t fuel_limit{10000};
        uint32_t tick_interval{1};
        uint64_t tick_counter{0};
        uint64_t generation{0};
        // Effective (context-filtered) capabilities; shared_ptr keeps the set
        // address stable when the entries_ vector reallocates or moves.
        std::shared_ptr<std::unordered_set<std::string>> caps;
        std::unique_ptr<crumblt::luau::LuauSandbox> luau;
        std::unique_ptr<crumblt::wasm::WasmSandbox> wasm;
        bool loaded{false};
    };

    void stop_sandboxes();
    void drain_output(const Entry& entry);
    void notify_enter(uint32_t avatar_id);
    void notify_leave(uint32_t avatar_id);
    void prune_id_map();

    crumblt::Registry& registry_;
    uint32_t my_entity_id_{0};
    Options options_;
    crumblt::RoomState room_;
    std::unordered_map<uint32_t, entt::entity> id_to_entity_;
    uint32_t next_ugc_id_{kLocalEntityIdBase};
    std::vector<uint32_t> online_user_ids_;
    std::unordered_set<uint32_t> seen_avatars_;
    std::vector<ModuleData> modules_;
    std::string player_service_;
    std::vector<Entry> entries_;
    crumblt::luau::ScriptBridge bridge_;
    std::string snapshot_signature_;
    uint64_t generation_counter_{0};
    crumblt::physics::PhysicsWorld* physics_world_{nullptr};
    double clock_seconds_{0.0};
    crumblt::remotes::RemoteRuntime remotes_;
    crumblt::gui::GuiRuntime gui_runtime_;
    crumblt::gui::GuiDocument starter_gui_;
    bool has_starter_gui_{false};
};

} // namespace crumblt::client_script
