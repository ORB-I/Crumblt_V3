#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "crumblt/core/math.hpp"
#include "crumblt/core/json.hpp"

struct lua_State;

namespace crumblt::luau {

struct LuauSandbox;

// M1 runtime foundations for the Luau sandbox, in one installable module:
//   - stdlib types: Vector3, Vector2, Color3, CFrame, UDim, UDim2,
//     TweenInfo, RaycastParams, Enum, Random (userdata/table with metatables)
//   - deterministic task scheduler: task.wait / spawn / delay / defer
//   - clock: time(), tick(), os.clock() backed by HostContext::clock_seconds
//   - JSONEncode / JSONDecode (strict, bounded, ERR_SERIALIZE on failure)
//   - deterministic per-script math.random / Random.new (splitmix64)
//   - raycast capability bridge (env.raycast, Workspace:Raycast)
//
// install_stdlib() must run after bind_host() and before the global freeze
// loop in LuauSandbox::init_inner().

// Installs every table/global listed above into the sandbox state.
void install_stdlib(lua_State* L, LuauSandbox* sb);

// Runs one pass of due suspended coroutines (task.wait/delay/defer/spawn)
// against HostContext::clock_seconds. Returns false if a resumed coroutine
// errored (the error is emitted via the sandbox output and kept in
// sb->last_error) or an internal exception occurred; true otherwise.
bool pump_task_scheduler(lua_State* L, LuauSandbox* sb);

// Invokes a script export (init/on_tick/on_user_enter/...) on a managed
// coroutine so it may call task.wait without blocking the host tick. Same
// error contract as the previous pcall_global: "<label>: <err>" in
// sb->last_error, emitted at level 2, returns false on failure. After the
// callback finishes or yields, pumps due coroutines.
bool run_script_callback(LuauSandbox* sb, const char* name, double arg, bool has_arg, const char* label);

// M8 plugin callbacks: runs global `name` (or registry ref when ref != 0) on a
// managed coroutine with one JSON-decoded argument (when has_arg). Return
// values are ignored. On failure sets sb->last_error to "<label>: <err>",
// emits it to the sandbox output and returns false.
bool run_json_callback(LuauSandbox* sb, const char* name, int ref, const std::string& json_arg,
                       bool has_arg, const char* label);

// Drops all scheduled/suspended coroutines (called from cleanup() before
// lua_close while the state is still valid). Safe to call with L == nullptr.
void cancel_task_scheduler(lua_State* L);

// ---- signal/tween scheduler hooks (M1 stage 2) -----------------------------

// Id of the scheduler entry whose coroutine is the current thread L, or 0
// when L is not a managed script coroutine (main thread, task threads, ...).
int scheduler_current_entry(lua_State* L);

// Wakes entry_id on the next scheduler pass with nargs values copied from
// L's stack starting at first_arg. Returns false when entry_id is absent.
bool scheduler_wake_entry(lua_State* L, int entry_id, int first_arg, int nargs);

// TweenInfo userdata reader (TweenInfo.new fields) and easing evaluation.
struct TweenInfoValues {
    double time{1.0};
    double delay{0.0};
    int easing_style{3};      // Enum.EasingStyle.Quad
    int easing_direction{1};  // Enum.EasingDirection.Out
    double repeat_count{0.0};
    bool reverses{false};
};
bool read_tween_info(lua_State* L, int idx, TweenInfoValues& out);
double tween_ease(int style, int direction, double alpha);

// Shared Vector3 helpers (userdata or {x,y,z} table in; new Vector3 out).
// Also used by other runtime modules that need the same representation.
void push_vector3(lua_State* L, double x, double y, double z);
bool read_vector3_value(lua_State* L, int idx, double& x, double& y, double& z);

// Raycast request crossing the sandbox boundary. Used by env.raycast and
// Workspace:Raycast. max_distance is clamped to (0, 1000]; include_filter
// approximates Roblox's Include filter by ignoring every collidable entity
// not listed in filter_ids.
struct RaycastQuery {
    crumblt::math::Vec3 origin{0.0f, 0.0f, 0.0f};
    crumblt::math::Vec3 direction{0.0f, 0.0f, -1.0f};
    double max_distance{1000.0};
    std::vector<uint32_t> filter_ids;
    bool include_filter{false};
};

// Executes one raycast. Checks the "raycast" capability (logs and raises
// "ERR_CAPABILITY capability denied: raycast" on denial), returns false when
// no physics world/hit is available (nothing pushed) or true with one hit
// table {instance, position, normal, distance} pushed on success.
bool luau_raycast(lua_State* L, LuauSandbox* sb, const RaycastQuery& query);

// JSON helpers shared with the DataStore / plugin APIs: encode a Lua value at
// idx to canonical JSON text (max max_bytes; non-finite rejected), and push a
// parsed JSON value (null -> nil) onto the stack.
bool encode_lua_json(lua_State* L, int idx, std::string& out, std::string& err,
                     size_t max_bytes = 65536u);
void push_json_value(lua_State* L, const crumblt::json::Value& v);

// Hooks implemented in luau_sandbox.cpp (which owns output + node handles).
void emit_sandbox_output(LuauSandbox* sb, int level, const std::string& text);
void push_node_handle(lua_State* L, LuauSandbox* sb, uint32_t entity_id);
// Reads the entity id from an opaque node handle; returns false for anything
// that is not a node handle minted by the current sandbox.
bool read_node_handle_id(lua_State* L, int idx, uint32_t& out);

} // namespace crumblt::luau
