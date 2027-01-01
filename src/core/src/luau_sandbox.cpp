#include "crumblt/core/luau_sandbox.hpp"
#include "crumblt/core/luau_stdlib.hpp"
#include "crumblt/core/avatar_animation.hpp"
#include "crumblt/core/ecs.hpp"
#include "crumblt/core/ecs/snapshot.hpp"
#include "crumblt/core/ecs/entity_class.hpp"
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <algorithm>

#include "crumblt/core/logger.hpp"
#include "crumblt/core/json.hpp"
#include "crumblt/core/capabilities.hpp"
#include "crumblt/core/remotes.hpp"
#include "crumblt/core/datastore.hpp"
#include "crumblt/core/studio_plugins.hpp"

#include <Luau/Compiler.h>
#include <lua.h>
#include <lualib.h>

namespace crumblt::luau {

namespace {
std::string ascii_lower(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}
}

std::string script_value_to_json(const ScriptValue& value) {
    auto to_json = [](const ScriptValue& v, auto&& self, int depth) -> crumblt::json::Value {
        using JV = crumblt::json::Value;
        if (depth > 12) return JV();
        switch (v.type) {
            case ScriptValue::Type::Nil: return JV();
            case ScriptValue::Type::Bool: return JV::make_bool(v.boolean);
            case ScriptValue::Type::Number: return JV::make_number(v.number);
            case ScriptValue::Type::String: return JV::make_string(v.str);
            case ScriptValue::Type::Table: {
                JV obj = JV::make_object();
                for (const auto& kv : v.fields) obj[kv.first] = self(kv.second, self, depth + 1);
                return obj;
            }
        }
        return JV();
    };
    return to_json(value, to_json, 0).dump();
}

ScriptValue script_value_from_json(const std::string& json_text) {
    auto from_json = [](const crumblt::json::Value& v, auto&& self, int depth) -> ScriptValue {
        if (depth > 12) return ScriptValue::make_nil();
        if (v.is_bool()) return ScriptValue::make_bool(v.as_bool());
        if (v.is_number()) return ScriptValue::make_number(v.as_number());
        if (v.is_string()) return ScriptValue::make_string(v.as_string());
        if (v.is_object()) {
            ScriptValue t = ScriptValue::make_table();
            for (const auto& kv : v.as_object()) t.fields[kv.first] = self(kv.second, self, depth + 1);
            return t;
        }
        if (v.is_array()) {
            ScriptValue t = ScriptValue::make_table();
            int i = 1;
            for (const auto& item : v.as_array()) t.fields[std::to_string(i++)] = self(item, self, depth + 1);
            return t;
        }
        return ScriptValue::make_nil();
    };
    crumblt::json::Value root;
    std::string err;
    if (!crumblt::json::Value::parse(json_text, root, err)) return ScriptValue::make_nil();
    return from_json(root, from_json, 0);
}

bool context_allows_direct(const std::string& caller, bool caller_server_instance,
                           const std::string& target, bool /*target_server_instance*/,
                           bool same_instance) {
    if (same_instance) return true;
    const std::string c = ascii_lower(caller);
    const std::string t = ascii_lower(target);
    if (c == "server") return t == "server" || t == "replicated" || t == "module";
    if (c == "client" || c == "editor") return t == "client" || (c == "editor" && t == "editor");
    if (c == "replicated") return caller_server_instance ? (t == "server") : (t == "client");
    return false; // module scripts do not call out directly
}

bool context_allows_require_script(const std::string& caller, const std::string& target,
                                   const std::string& target_service, bool /*caller_server_instance*/) {
    const std::string c = ascii_lower(caller);
    const std::string t = ascii_lower(target);
    if (t == "module") return true;
    if (t != "replicated") return false; // server/client scripts are direct-only
    if (c == "client") {
        // Client scripts may only require replicated scripts from Shared.
        return crumblt::ecs::canonical_service_name(target_service) == "ReplicatedStorage";
    }
    return c == "server" || c == "replicated" || c == "module" || c == "editor";
}

namespace {

// Per-state allocator accounting; every pointer here is owned by one
// LuauSandbox instance (lua_newstate ud), so no global mutable state.
struct AllocState {
    size_t used{0};
    size_t limit{0};
    bool exceeded{false};
};

void* capped_alloc(void* ud, void* ptr, size_t osize, size_t nsize) {
    auto* st = static_cast<AllocState*>(ud);
    (void)osize;
    if (nsize == 0) {
        if (ptr) {
            st->used = st->used >= osize ? st->used - osize : 0;
            free(ptr);
        }
        return nullptr;
    }
    const size_t delta = nsize > osize ? nsize - osize : 0;
    if (nsize < osize) {
        void* np = realloc(ptr, nsize);
        if (!np) return nullptr;
        st->used = st->used >= (osize - nsize) ? st->used - (osize - nsize) : 0;
        return np;
    }
    if (st->used + delta > st->limit) {
        st->exceeded = true;
        return nullptr; // Luau turns a failed alloc into a memory error
    }
    void* np = realloc(ptr, nsize);
    if (!np) return nullptr;
    st->used += delta;
    return np;
}

void instruction_interrupt(lua_State* L, int /*gc*/) {
    // Luau has no lua_sethook; lua_Callbacks.interrupt fires at safepoints
    // (loop back-edges, calls). Userdata on the callbacks struct is this
    // sandbox (set in init()), so no Lua stack access is needed here.
    auto* cb = lua_callbacks(L);
    auto* sb = static_cast<LuauSandbox*>(cb ? cb->userdata : nullptr);
    if (!sb) return;
    sb->instructions_used += 100;
    if (sb->instructions_used > sb->instruction_budget) {
        // Error once per unwind so nested protected calls during the unwind
        // do not recurse into repeated errors and blow the C++ stack. The
        // flag is cleared by debugprotectederror at the next protected
        // boundary; the counter itself is NOT reset here, so a script that
        // catches the error cannot regain budget until the next top-level
        // host entry.
        if (sb->budget_error_unwinding) return;
        sb->budget_error_unwinding = true;
        luaL_error(L, "Luau instruction budget exceeded");
    }
}

void protected_error_callback(lua_State* L) {
    auto* cb = lua_callbacks(L);
    auto* sb = static_cast<LuauSandbox*>(cb ? cb->userdata : nullptr);
    if (sb) sb->budget_error_unwinding = false;
}

crumblt::math::Quat quat_from_euler_degrees(float rx, float ry, float rz) {
    // Euler degrees -> quat (Z*Y*X application order is irrelevant here:
    // rotations are optional sugar on top of the position-only WASM ABI).
    const double d2r = 3.14159265358979323846 / 180.0;
    const double cx = std::cos(rx * d2r * 0.5), sx = std::sin(rx * d2r * 0.5);
    const double cy = std::cos(ry * d2r * 0.5), sy = std::sin(ry * d2r * 0.5);
    const double cz = std::cos(rz * d2r * 0.5), sz = std::sin(rz * d2r * 0.5);
    crumblt::math::Quat q;
    q.w = static_cast<float>(cz * cy * cx + sz * sy * sx);
    q.x = static_cast<float>(cz * cy * sx - sz * sy * cx);
    q.y = static_cast<float>(cz * sy * cx + sz * cy * sx);
    q.z = static_cast<float>(sz * cy * cx - cz * sy * sx);
    const float len = std::sqrt(q.x*q.x + q.y*q.y + q.z*q.z + q.w*q.w);
    if (len > 1e-12f && std::isfinite(len)) { q.x/=len; q.y/=len; q.z/=len; q.w/=len; }
    return q;
}

bool finite3(double a, double b, double c) {
    return std::isfinite(a) && std::isfinite(b) && std::isfinite(c);
}

LuauSandbox* sandbox_of(lua_State* L) {
    return static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
}

int fn_require(lua_State* L);

// One script output line: sanitized (no control chars except tab; embedded
// newlines collapse to spaces), truncated, queued for the host to drain,
// and echoed to the core log so standalone server runs show it too.
// level: 0=print, 1=warn, 2=error.
void emit_output(LuauSandbox* sb, int level, const std::string& text) {
    std::string clean;
    clean.reserve(text.size());
    for (unsigned char c : text) {
        if (c == '\n' || c == '\r') clean += ' ';
        else if (c == '\t') clean += '\t';
        else if (c >= 0x20 && c != 0x7f) clean += static_cast<char>(c);
    }
    if (clean.size() > 1024) clean.resize(1024);
    if (sb) {
        sb->pending_output.push_back({level, clean});
        // Flood guard: a print loop must not grow this without bound.
        if (sb->pending_output.size() > 512) sb->pending_output.erase(sb->pending_output.begin(), sb->pending_output.begin() + 128);
    }
    if (sb) {
        // Structured host log line (ABI v2): [script:<name>/<context>] <level>: ...
        // routed through the per-script rate limiter; the drained console queue
        // above is deliberately not rate-limited so Studio keeps every line.
        const int host_level = level >= 2 ? 3 : (level == 1 ? 2 : 1);
        sb->host_ctx.emit_log(host_level, clean);
        return;
    }
    const std::string tag = (level == 2 ? "[Luau error]" : level == 1 ? "[Luau warn]" : "[Luau print]");
    const std::string msg = tag + " " + clean;
    switch (level) {
        case 2: crumblt::log::error(0, -1, -1, "Luau", msg); break;
        case 1: crumblt::log::warn(0, -1, -1, "Luau", msg); break;
        default: crumblt::log::info(0, -1, -1, "Luau", msg); break;
    }
}

// print(...)/warn(...): join args with tabs (tostring each; tables get
// their address-style placeholder rather than a metamethod call).
std::string join_luau_args(lua_State* L) {
    std::string out;
    const int n = lua_gettop(L);
    for (int i = 1; i <= n; ++i) {
        if (i > 1) out += '\t';
        const char* s = lua_tostring(L, i);
        if (s) out += s;
        else if (lua_isnil(L, i)) out += "nil";
        else if (lua_isboolean(L, i)) out += lua_toboolean(L, i) ? "true" : "false";
        else {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%s: %p", lua_typename(L, i), static_cast<const void*>(lua_topointer(L, i)));
            out += buf;
        }
    }
    return out;
}

int fn_print(lua_State* L) {
    emit_output(sandbox_of(L), 0, join_luau_args(L));
    return 0;
}

int fn_warn(lua_State* L) {
    emit_output(sandbox_of(L), 1, join_luau_args(L));
    return 0;
}

int deny(lua_State* L, const char* cap, LuauSandbox* sb) {
    // Log the first denial per capability per script instance; repeated
    // denials still raise the Lua error so loops cannot keep calling silently.
    if (!sb || sb->host_ctx.note_capability_denial(cap)) {
        std::cerr << "[Luau Host ABI] Capability denied: " << cap << " by script '"
                  << (sb ? sb->host_ctx.script_id : std::string("?")) << "'\n";
    }
    luaL_error(L, "ERR_CAPABILITY capability denied: %s", cap); return 0;
}

// env.spawn_prop(mesh_id, x, y, z [, rx, ry, rz]) -> entity_id or error.
// Mirrors wasm host_spawn_prop exactly; optional rotation is stored on the
// spawned Transform (WASM has no rotation args, so position-only calls are
// byte-identical in behavior).
int fn_spawn_prop(lua_State* L) {
    auto* sb = sandbox_of(L);
    if (!sb || !sb->host_ctx.registry || !sb->host_ctx.id_to_entity) { luaL_error(L, "no host context"); return 0; }
    if (!sb->host_ctx.has_capability("spawn_prop")) return deny(L, "spawn_prop", sb);
    const int32_t prop_type = static_cast<int32_t>(luaL_checkinteger(L, 1));
    const double x = luaL_checknumber(L, 2), y = luaL_checknumber(L, 3), z = luaL_checknumber(L, 4);
    double rx = 0, ry = 0, rz = 0;
    const int nargs = lua_gettop(L);
    if (nargs >= 7) { rx = luaL_checknumber(L,5); ry = luaL_checknumber(L,6); rz = luaL_checknumber(L,7); }
    if (!finite3(x,y,z) || !finite3(rx,ry,rz)) { luaL_error(L, "non-finite transform"); return 0; }
    auto& ctx = sb->host_ctx;
    const uint32_t owned_count = ctx.owned_entity_ids ? static_cast<uint32_t>(ctx.owned_entity_ids->size()) : 0u;
    if (ctx.spawn_limit > 0 && owned_count >= ctx.spawn_limit) {
        std::cerr << "[Luau Host ABI] spawn_prop limit reached (" << ctx.spawn_limit
                  << ") for script '" << ctx.script_id << "'; rejecting spawn\n";
        lua_pushinteger(L, 0);
        return 1;
    }
    uint32_t new_id = ctx.next_ugc_id ? *ctx.next_ugc_id : 500;
    if (new_id < 500) new_id = 500;
    while (ctx.id_to_entity->count(new_id) != 0 || ctx.registry->valid(static_cast<entt::entity>(new_id))) ++new_id;
    if (ctx.next_ugc_id) *ctx.next_ugc_id = new_id + 1;
    auto entity = ctx.registry->create(static_cast<entt::entity>(new_id));
    (*ctx.id_to_entity)[new_id] = entity;
    ctx.registry->emplace<crumblt::ecs::Transform>(entity,
        crumblt::math::Vec3(static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)),
        nargs >= 7 ? quat_from_euler_degrees(static_cast<float>(rx), static_cast<float>(ry), static_cast<float>(rz)) : crumblt::math::Quat::identity(),
        crumblt::math::Vec3(0.8f, 0.8f, 0.8f));
    std::string mesh_asset = "models/ugc_prop.obj";
    std::string mat_id = "materials/ugc_gold.mat";
    crumblt::math::Vec3 tint(0.95f, 0.85f, 0.2f);
    if (prop_type == 1) { mesh_asset = "models/ugc_cube.obj"; tint = crumblt::math::Vec3(0.9f,0.4f,0.2f); }
    else if (prop_type == 2) { mesh_asset = "models/ugc_orb.obj"; tint = crumblt::math::Vec3(0.2f,0.75f,0.95f); }
    else if (prop_type == 3) { mesh_asset = "models/ugc_pyramid.obj"; tint = crumblt::math::Vec3(0.85f,0.25f,0.85f); }
    auto& mesh = ctx.registry->emplace<crumblt::ecs::Mesh>(entity, mesh_asset, mat_id);
    mesh.tint_color = tint;
    ctx.registry->emplace<crumblt::ecs::BoxCollider>(entity);
    ctx.registry->emplace<crumblt::ecs::UgcOwner>(entity, ctx.script_id, ctx.instance_generation, ctx.owner_entity_id);
    if (ctx.owned_entity_ids) ctx.owned_entity_ids->push_back(new_id);
    std::cout << "[Luau Host ABI] env.spawn_prop: Spawned UGC Prop Entity " << new_id
              << " (type " << prop_type << ") at [" << x << ", " << y << ", " << z
              << "] owner='" << ctx.script_id << "' generation=" << ctx.instance_generation << "\n";
    lua_pushinteger(L, static_cast<lua_Integer>(new_id));
    return 1;
}

// env.set_transform(entity_id, x, y, z [, rx, ry, rz])
// Ownership: EXACT same HostContext::set_entity_transform check as WASM
// (allows unowned, rejects owned-by-other-script) -- trapped as a Lua error.
int fn_set_transform(lua_State* L) {
    auto* sb = sandbox_of(L);
    if (!sb) { luaL_error(L, "no host context"); return 0; }
    if (!sb->host_ctx.has_capability("set_transform")) return deny(L, "set_transform", sb);
    const uint32_t entity_id = static_cast<uint32_t>(luaL_checkinteger(L, 1));
    const double x = luaL_checknumber(L, 2), y = luaL_checknumber(L, 3), z = luaL_checknumber(L, 4);
    double rx = 0, ry = 0, rz = 0;
    const int nargs = lua_gettop(L);
    const bool has_rot = nargs >= 7;
    if (has_rot) { rx = luaL_checknumber(L,5); ry = luaL_checknumber(L,6); rz = luaL_checknumber(L,7); }
    if (!finite3(x,y,z) || !finite3(rx,ry,rz)) { luaL_error(L, "non-finite transform"); return 0; }
    auto& ctx = sb->host_ctx;
    if (!ctx.set_entity_transform(entity_id, crumblt::math::Vec3(static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)))) {
        std::cerr << "[Luau Host ABI] Ownership denied: set_transform on entity " << entity_id
                  << " by script '" << ctx.script_id << "' (generation " << ctx.instance_generation << ")\n";
        luaL_error(L, "ownership denied: set_transform entity %u by script '%s'",
                          entity_id, ctx.script_id.c_str());
        return 0;
    }
    if (has_rot) {
        if (auto* tf = ctx.find_transform(entity_id))
            tf->rotation = quat_from_euler_degrees(static_cast<float>(rx), static_cast<float>(ry), static_cast<float>(rz));
    }
    return 0;
}

int fn_get_local_user(lua_State* L) {
    auto* sb = sandbox_of(L);
    if (!sb) { luaL_error(L, "no host context"); return 0; }
    if (!sb->host_ctx.has_capability("identity")) return deny(L, "identity", sb);
    lua_pushinteger(L, static_cast<lua_Integer>(sb->host_ctx.local_user_entity_id));
    return 1;
}

int fn_get_users(lua_State* L) {
    auto* sb = sandbox_of(L);
    if (!sb) { luaL_error(L, "no host context"); return 0; }
    if (!sb->host_ctx.has_capability("identity")) return deny(L, "identity", sb);
    lua_pushinteger(L, sb->host_ctx.online_user_ids ? static_cast<lua_Integer>(sb->host_ctx.online_user_ids->size()) : 0);
    return 1;
}

static std::vector<uint32_t> collect_owned(const crumblt::wasm::HostContext& ctx) {
    std::vector<uint32_t> ids;
    if (!ctx.registry) return ids;
    for (auto [entity, owner] : ctx.registry->view<const crumblt::ecs::UgcOwner>().each()) {
        if (ctx.script_id.empty() || owner.script_id != ctx.script_id) continue;
        if (!ctx.persist_across_reload && owner.instance_generation != ctx.instance_generation) continue;
        ids.push_back(static_cast<uint32_t>(entity));
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

int fn_get_owned_count(lua_State* L) {
    auto* sb = sandbox_of(L);
    if (!sb) { luaL_error(L, "no host context"); return 0; }
    if (!sb->host_ctx.has_capability("spawn_prop")) return deny(L, "spawn_prop", sb);
    lua_pushinteger(L, static_cast<lua_Integer>(collect_owned(sb->host_ctx).size()));
    return 1;
}

int fn_get_owned_entity(lua_State* L) {
    auto* sb = sandbox_of(L);
    if (!sb) { luaL_error(L, "no host context"); return 0; }
    if (!sb->host_ctx.has_capability("spawn_prop")) return deny(L, "spawn_prop", sb);
    const int64_t idx = luaL_checkinteger(L, 1);
    auto ids = collect_owned(sb->host_ctx);
    if (idx < 0 || static_cast<size_t>(idx) >= ids.size()) { lua_pushinteger(L, 0); return 1; }
    lua_pushinteger(L, static_cast<lua_Integer>(ids[static_cast<size_t>(idx)]));
    return 1;
}

int fn_get_entity_axis(lua_State* L, int axis) {
    auto* sb = sandbox_of(L);
    if (!sb) { luaL_error(L, "no host context"); return 0; }
    if (!sb->host_ctx.has_capability("read_transform")) return deny(L, "read_transform", sb);
    const uint32_t entity_id = static_cast<uint32_t>(luaL_checkinteger(L, 1));
    auto* tf = sb->host_ctx.find_transform(entity_id);
    const float v = tf ? (axis == 0 ? tf->position.x : axis == 1 ? tf->position.y : tf->position.z) : 0.0f;
    lua_pushnumber(L, v);
    return 1;
}
int fn_get_entity_x(lua_State* L) { return fn_get_entity_axis(L, 0); }
int fn_get_entity_y(lua_State* L) { return fn_get_entity_axis(L, 1); }
int fn_get_entity_z(lua_State* L) { return fn_get_entity_axis(L, 2); }

bool safe_pcall(lua_State* L, int nargs, int nresults, int errfunc, std::string& out_error);

int fn_module_handle_tostring(lua_State* L) {
    if (!lua_istable(L, 1)) { lua_pushliteral(L, "ModuleScript"); return 1; }
    lua_getfield(L, 1, "__crumblt_module_service");
    lua_getfield(L, 1, "__crumblt_module_name");
    const char* svc = lua_tostring(L, -2);
    const char* name = lua_tostring(L, -1);
    std::string s = "ModuleScript(";
    s += svc ? svc : "?";
    s += ".";
    s += name ? name : "?";
    s += ")";
    lua_pop(L, 2);
    lua_pushlstring(L, s.data(), s.size());
    return 1;
}

// ============================================================================
// Scripting API v2 scene object model (Luau): service nodes, entity nodes,
// path lookup, methods, component tables, attributes, create/destroy.
// ============================================================================

struct NodeInfo {
    bool is_service{false};
    bool is_events{false};
    std::string service;
    uint32_t id{0};
};

struct CompRef {
    uint32_t owner_id{0};
    std::string comp;
};

std::string node_display_service(const LuauSandbox* sb, const std::string& canonical);

bool read_node(lua_State* L, int idx, NodeInfo& out) {
    if (!lua_istable(L, idx)) return false;
    lua_getfield(L, idx, "__crumblt_node");
    const std::string kind = (lua_type(L, -1) == LUA_TSTRING && lua_tostring(L, -1)) ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);
    if (kind != "service" && kind != "entity" && kind != "events") return false;
    out.is_service = (kind == "service");
    out.is_events = (kind == "events");
    lua_getfield(L, idx, "__crumblt_service");
    const std::string svc = (lua_type(L, -1) == LUA_TSTRING && lua_tostring(L, -1)) ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);
    out.service = svc;
    lua_getfield(L, idx, "__crumblt_id");
    out.id = lua_isnumber(L, -1) ? static_cast<uint32_t>(lua_tointeger(L, -1)) : 0u;
    lua_pop(L, 1);
    return true;
}

bool read_comp_ref(lua_State* L, int idx, CompRef& out) {
    if (!lua_istable(L, idx)) return false;
    lua_getfield(L, idx, "__crumblt_component");
    const std::string comp = (lua_type(L, -1) == LUA_TSTRING && lua_tostring(L, -1)) ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);
    if (comp.empty()) return false;
    lua_getfield(L, idx, "__crumblt_owner_id");
    out.owner_id = lua_isnumber(L, -1) ? static_cast<uint32_t>(lua_tointeger(L, -1)) : 0u;
    lua_pop(L, 1);
    out.comp = comp;
    return true;
}

bool read_vec3_table(lua_State* L, int idx, crumblt::math::Vec3& out) {
    // Accepts Vector3 userdata as well as plain {x, y, z} tables.
    double x = 0.0, y = 0.0, z = 0.0;
    if (!read_vector3_value(L, idx, x, y, z)) return false;
    out = crumblt::math::Vec3(static_cast<float>(x), static_cast<float>(y), static_cast<float>(z));
    return true;
}

bool read_color_table(lua_State* L, int idx, crumblt::math::Vec3& out) {
    if (!lua_istable(L, idx) && !lua_isuserdata(L, idx)) return false;
    auto get = [&](const char* a, const char* b, bool& ok) -> double {
        lua_getfield(L, idx, a);
        if (lua_isnumber(L, -1)) { const double v = static_cast<double>(lua_tonumber(L, -1)); lua_pop(L, 1); ok = true; return v; }
        lua_pop(L, 1);
        lua_getfield(L, idx, b);
        if (lua_isnumber(L, -1)) { const double v = static_cast<double>(lua_tonumber(L, -1)); lua_pop(L, 1); ok = true; return v; }
        lua_pop(L, 1);
        ok = false; return 0.0;
    };
    bool ok1 = false, ok2 = false, ok3 = false;
    const double r = get("r", "x", ok1), g = get("g", "y", ok2), b = get("b", "z", ok3);
    if (!ok1 || !ok2 || !ok3) return false;
    if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) return false;
    out = crumblt::math::Vec3(static_cast<float>(r), static_cast<float>(g), static_cast<float>(b));
    return true;
}

void push_vec3_fields(lua_State* L, float a, float b, float c, const char* f1, const char* f2, const char* f3) {
    lua_newtable(L);
    lua_pushnumber(L, a); lua_setfield(L, -2, f1);
    lua_pushnumber(L, b); lua_setfield(L, -2, f2);
    lua_pushnumber(L, c); lua_setfield(L, -2, f3);
}

void push_vec3(lua_State* L, const crumblt::math::Vec3& v) {
    push_vec3_fields(L, v.x, v.y, v.z, "x", "y", "z");
}
void push_color(lua_State* L, const crumblt::math::Vec3& v) {
    push_vec3_fields(L, v.x, v.y, v.z, "r", "g", "b");
}

std::vector<uint32_t> all_entity_ids(const crumblt::Registry& reg) {
    std::vector<uint32_t> ids;
    auto add_name = [&](auto view) { for (auto e : view) ids.push_back(static_cast<uint32_t>(e)); };
    add_name(reg.view<const crumblt::ecs::Name>());
    add_name(reg.view<const crumblt::ecs::Placement>());
    add_name(reg.view<const crumblt::ecs::Script>());
    add_name(reg.view<const crumblt::ecs::Transform>());
    add_name(reg.view<const crumblt::ecs::Light>());
    add_name(reg.view<const crumblt::ecs::Mesh>());
    add_name(reg.view<const crumblt::ecs::Avatar>());
    add_name(reg.view<const crumblt::ecs::SunField>());
    add_name(reg.view<const crumblt::ecs::PostEffect>());
    add_name(reg.view<const crumblt::ecs::Space>());
    add_name(reg.view<const crumblt::ecs::UgcOwner>());
    add_name(reg.view<const crumblt::ecs::ClassTag>());
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    return ids;
}

entt::entity node_entity(const LuauSandbox* sb, uint32_t id) {
    // Entity index 0 is a valid EnTT entity; nullness is carried by entt::null
    // (0xFFFFFFFF), not by id 0.
    if (!sb || !sb->host_ctx.registry) return entt::null;
    if (sb->host_ctx.id_to_entity) {
        auto it = sb->host_ctx.id_to_entity->find(id);
        if (it != sb->host_ctx.id_to_entity->end() && sb->host_ctx.registry->valid(it->second)) return it->second;
    }
    auto e = static_cast<entt::entity>(id);
    return sb->host_ctx.registry->valid(e) ? e : entt::null;
}

std::string entity_name_str(const crumblt::Registry& reg, entt::entity e) {
    if (const auto* n = reg.try_get<crumblt::ecs::Name>(e)) return n->value;
    return "";
}

std::string canonical_entity_service(const crumblt::Registry& reg, entt::entity e) {
    if (const auto* pl = reg.try_get<crumblt::ecs::Placement>(e)) {
        return crumblt::ecs::canonical_service_name(pl->service);
    }
    return "Workspace";
}

std::vector<uint32_t> node_child_ids(const LuauSandbox* sb, const NodeInfo& node) {
    std::vector<uint32_t> out;
    const auto* reg = sb ? sb->host_ctx.registry : nullptr;
    if (!reg) return out;
    const std::string canon_self = node.is_service ? crumblt::ecs::canonical_service_name(node.service) : std::string();
    if (node.is_service && canon_self == "Lighting") return out;
    for (uint32_t id : all_entity_ids(*reg)) {
        const auto e = node_entity(sb, id);
        if (e == entt::null) continue;
        const auto* pl = reg->try_get<crumblt::ecs::Placement>(e);
        const std::string svc = pl ? crumblt::ecs::canonical_service_name(pl->service) : std::string("Workspace");
        if (!sb->service_visible(svc)) continue;
        const bool has_parent = pl && pl->has_parent;
        if (node.is_service) {
            if (!has_parent && svc == canon_self) out.push_back(id);
        } else {
            if (has_parent && pl->parent_id == node.id && id != node.id) out.push_back(id);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

void collect_descendant_ids(const LuauSandbox* sb, const NodeInfo& node, std::vector<uint32_t>& out, int depth) {
    if (depth > 64) return;
    for (uint32_t cid : node_child_ids(sb, node)) {
        out.push_back(cid);
        NodeInfo child;
        child.is_service = false;
        child.id = cid;
        collect_descendant_ids(sb, child, out, depth + 1);
    }
}

std::string node_class_name(const LuauSandbox* sb, uint32_t id) {
    const auto* reg = sb ? sb->host_ctx.registry : nullptr;
    if (!reg) return "Entity";
    const auto e = node_entity(sb, id);
    if (e == entt::null) return "Entity";
    if (const auto* tag = reg->try_get<crumblt::ecs::ClassTag>(e)) {
        if (!tag->name.empty()) return tag->name;
    }
    return crumblt::ecs::entity_class_info(crumblt::ecs::entity_class_of(*reg, e)).name;
}

bool node_is_a(const LuauSandbox* sb, const NodeInfo& node, const std::string& want) {
    if (node.is_service) {
        const std::string display = node_display_service(sb, node.service);
        const std::string canon = crumblt::ecs::canonical_service_name(node.service);
        return want == "Service" || want == "Instance" || want == "DataModel" ||
               want == display || want == canon;
    }
    const auto* reg = sb ? sb->host_ctx.registry : nullptr;
    if (!reg) return want == "Entity" || want == "Instance";
    const auto e = node_entity(sb, node.id);
    if (e == entt::null) return false;
    const crumblt::ecs::EntityClass cls = crumblt::ecs::entity_class_of(*reg, e);
    const std::string cname = node_class_name(sb, node.id);
    if (want == cname) return true;
    if (want == "Instance") return true;
    if (want == "Entity") return true;
    if (want == "Script") return cls == crumblt::ecs::EntityClass::Script || cls == crumblt::ecs::EntityClass::ModuleScript;
    if (want == "ModuleScript") return cls == crumblt::ecs::EntityClass::ModuleScript;
    if (want == "Part") return cls == crumblt::ecs::EntityClass::Part;
    if (want == "Light") return cls == crumblt::ecs::EntityClass::Light;
    if (want == "Avatar") return cls == crumblt::ecs::EntityClass::Avatar;
    if (want == "Sun") return cls == crumblt::ecs::EntityClass::Sun;
    if (want == "PostEffect") return cls == crumblt::ecs::EntityClass::PostEffect;
    if (want == "Model" || want == "Folder") return cname == want;
    return false;
}

std::string node_display_service(const LuauSandbox* sb, const std::string& canonical) {
    const std::string c = crumblt::ecs::canonical_service_name(canonical);
    if (c.rfind("PlayerStorage", 0) == 0) {
        if (sb && !sb->player_service.empty() && c == sb->player_service) return "PlayerSpace";
        return c;
    }
    return crumblt::ecs::service_display_name(c);
}

std::string node_full_name(const LuauSandbox* sb, const NodeInfo& node) {
    if (node.is_service) return node_display_service(sb, node.service);
    const auto* reg = sb ? sb->host_ctx.registry : nullptr;
    if (!reg) return "";
    const auto e0 = node_entity(sb, node.id);
    if (e0 == entt::null) return "";
    std::vector<std::string> parts;
    uint32_t cur = node.id;
    std::string root_service = "Workspace";
    for (int guard = 0; guard < 256; ++guard) {
        const auto e = node_entity(sb, cur);
        if (e == entt::null) break;
        std::string nm = entity_name_str(*reg, e);
        if (nm.empty()) nm = node_class_name(sb, cur) + std::to_string(cur);
        parts.push_back(nm);
        const auto* pl = reg->try_get<crumblt::ecs::Placement>(e);
        root_service = pl ? crumblt::ecs::canonical_service_name(pl->service) : std::string("Workspace");
        if (pl && pl->has_parent && pl->parent_id != cur && pl->parent_id != 0) { cur = pl->parent_id; continue; }
        break;
    }
    std::string out = node_display_service(sb, root_service);
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) out += "." + *it;
    return out;
}

bool find_child_by_name(const LuauSandbox* sb, const NodeInfo& parent, const std::string& name,
                        bool recursive, NodeInfo& found) {
    if (!sb || !sb->host_ctx.registry) return false;
    for (uint32_t cid : node_child_ids(sb, parent)) {
        const auto e = node_entity(sb, cid);
        if (e != entt::null && entity_name_str(*sb->host_ctx.registry, e) == name) {
            found.is_service = false;
            found.id = cid;
            found.service.clear();
            return true;
        }
        if (recursive) {
            NodeInfo child;
            child.is_service = false;
            child.id = cid;
            if (find_child_by_name(sb, child, name, true, found)) return true;
        }
    }
    return false;
}

void set_module_handle_fields(lua_State* L, uint32_t id, const std::string& name, const std::string& service) {
    lua_pushinteger(L, static_cast<lua_Integer>(id));
    lua_setfield(L, -2, "__crumblt_module_id");
    lua_pushlstring(L, name.data(), name.size());
    lua_setfield(L, -2, "__crumblt_module_name");
    lua_pushlstring(L, service.data(), service.size());
    lua_setfield(L, -2, "__crumblt_module_service");
}

// Synthetic module handle (module registered without a registry entity, e.g.
// standalone LuauSandbox tests). require() accepts it just like a node.
bool push_synthetic_module_handle(lua_State* L, LuauSandbox* sb, const std::string& service,
                                  const std::string& name) {
    if (!sb) return false;
    for (const auto& m : sb->modules) {
        if (!m.service.empty() && m.service == service && m.name == name) {
            lua_newtable(L);
            set_module_handle_fields(L, m.entity_id, m.name, m.service);
            lua_newtable(L);
            lua_pushcclosure(L, fn_module_handle_tostring, "__tostring", 0);
            lua_setfield(L, -2, "__tostring");
            lua_setmetatable(L, -2);
            return true;
        }
    }
    return false;
}

void push_node(lua_State* L, LuauSandbox* sb, bool is_service, const std::string& service, uint32_t id);
int fn_node_index(lua_State* L);
int fn_node_newindex(lua_State* L);
int fn_node_tostring(lua_State* L);
int fn_node_method(lua_State* L);
bool push_gui_player_gui(lua_State* L, LuauSandbox* sb);
int fn_component_index(lua_State* L);
int fn_component_newindex(lua_State* L);
int fn_component_tostring(lua_State* L);

const char* normalize_component_name(const std::string& key) {
    if (key == "Transform") return "Transform";
    if (key == "Light") return "Light";
    if (key == "Mesh") return "Mesh";
    if (key == "Script") return "Script";
    if (key == "Name") return "Name";
    if (key == "Sun" || key == "SunField") return "Sun";
    if (key == "PostEffect" || key == "Post") return "PostEffect";
    if (key == "Space") return "Space";
    if (key == "Avatar") return "Avatar";
    if (key == "UgcOwner") return "UgcOwner";
    if (key == "BoxCollider" || key == "Collider") return "BoxCollider";
    if (key == "AvatarAppearance" || key == "Appearance") return "AvatarAppearance";
    if (key == "AvatarAnimator" || key == "Animator") return "AvatarAnimator";
    return nullptr;
}

bool entity_has_component(const crumblt::Registry& reg, entt::entity e, const std::string& comp) {
    if (comp == "Transform") return reg.try_get<crumblt::ecs::Transform>(e) != nullptr;
    if (comp == "Light") return reg.try_get<crumblt::ecs::Light>(e) != nullptr;
    if (comp == "Mesh") return reg.try_get<crumblt::ecs::Mesh>(e) != nullptr;
    if (comp == "Script") return reg.try_get<crumblt::ecs::Script>(e) != nullptr;
    if (comp == "Name") return reg.try_get<crumblt::ecs::Name>(e) != nullptr;
    if (comp == "Sun") return reg.try_get<crumblt::ecs::SunField>(e) != nullptr;
    if (comp == "PostEffect") return reg.try_get<crumblt::ecs::PostEffect>(e) != nullptr;
    if (comp == "Space") return reg.try_get<crumblt::ecs::Space>(e) != nullptr;
    if (comp == "Avatar") return reg.try_get<crumblt::ecs::Avatar>(e) != nullptr;
    if (comp == "UgcOwner") return reg.try_get<crumblt::ecs::UgcOwner>(e) != nullptr;
    if (comp == "BoxCollider") return reg.try_get<crumblt::ecs::BoxCollider>(e) != nullptr;
    if (comp == "AvatarAppearance") return reg.try_get<crumblt::ecs::AvatarAppearance>(e) != nullptr;
    if (comp == "AvatarAnimator") return reg.try_get<crumblt::ecs::AvatarAnimator>(e) != nullptr;
    return false;
}

void push_component_proxy(lua_State* L, LuauSandbox* sb, uint32_t owner_id, const char* comp);

bool is_plugin_write_cap(const char* cap) {
    if (!cap) return false;
    static const char* const kWrites[] = {
        "hierarchy_write", "spawn_prop", "set_transform", "destroy_entity",
        "clone_entity", "write_component", "call_scripts", "instance_events"};
    for (const char* w : kWrites) if (std::strcmp(cap, w) == 0) return true;
    return false;
}

int deny_object(lua_State* L, LuauSandbox* sb, const char* cap) {
    if (!sb || sb->host_ctx.note_capability_denial(cap)) {
        std::cerr << "[Luau Host ABI] Capability denied: " << cap << " by script '"
                  << (sb ? sb->host_ctx.script_id : std::string("?")) << "'\n";
    }
    if (sb && sb->host_ctx.plugin_instance != nullptr && sb->host_ctx.plugin_instance->play_blocked &&
        is_plugin_write_cap(cap)) {
        luaL_error(L, "ERR_CAPABILITY studio_scene_write is blocked during Play Mode");
        return 0;
    }
    luaL_error(L, "ERR_CAPABILITY capability denied: %s", cap);
    return 0;
}

bool entity_owned_for_write(const LuauSandbox* sb, entt::entity e) {
    const auto* reg = sb ? sb->host_ctx.registry : nullptr;
    if (!reg) return true;
    const auto* owner = reg->try_get<crumblt::ecs::UgcOwner>(e);
    if (!owner) return true;
    if (owner->script_id != sb->host_ctx.script_id) return false;
    if (owner->instance_generation != sb->host_ctx.instance_generation &&
        !sb->host_ctx.persist_across_reload) return false;
    return true;
}

void push_node(lua_State* L, LuauSandbox* sb, bool is_service, const std::string& service, uint32_t id) {
    if (!sb) { lua_pushnil(L); return; }
    std::string key;
    std::string canon_service;
    if (is_service) {
        canon_service = crumblt::ecs::canonical_service_name(service);
        key = "s:" + canon_service;
    } else {
        key = "e:" + std::to_string(id);
        const auto e = node_entity(sb, id);
        if (sb->host_ctx.registry && e != entt::null) canon_service = canonical_entity_service(*sb->host_ctx.registry, e);
        else canon_service = crumblt::ecs::canonical_service_name(service);
    }
    auto cached = sb->node_refs.find(key);
    if (cached != sb->node_refs.end()) { lua_getref(L, cached->second); return; }

    lua_newtable(L);
    const char* node_kind = is_service ? "service" : "entity";
    lua_pushlstring(L, node_kind, std::strlen(node_kind));
    lua_setfield(L, -2, "__crumblt_node");
    lua_pushlstring(L, canon_service.data(), canon_service.size());
    lua_setfield(L, -2, "__crumblt_service");
    lua_pushinteger(L, static_cast<lua_Integer>(is_service ? 0u : id));
    lua_setfield(L, -2, "__crumblt_id");
    if (!is_service) {
        const auto e = node_entity(sb, id);
        if (e != entt::null && sb->host_ctx.registry &&
            sb->host_ctx.registry->try_get<crumblt::ecs::Script>(e) != nullptr) {
            set_module_handle_fields(L, id, entity_name_str(*sb->host_ctx.registry, e), canon_service);
        }
    }
    lua_newtable(L);
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn_node_index, "__index", 1);
    lua_setfield(L, -2, "__index");
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn_node_newindex, "__newindex", 1);
    lua_setfield(L, -2, "__newindex");
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn_node_tostring, "__tostring", 1);
    lua_setfield(L, -2, "__tostring");
    lua_pushliteral(L, "CrumbltNode");
    lua_setfield(L, -2, "__metatable");
    lua_setmetatable(L, -2);
    const int ref = lua_ref(L, -1);
    lua_pop(L, 1);
    sb->node_refs[key] = ref;
    lua_getref(L, ref);
}

// ============================================================================
// Scripting API v2: cross-sandbox values, direct calls, script require proxies.
// ============================================================================

void value_from_lua(lua_State* L, int idx, ScriptValue& out, int depth = 0) {
    const int t = lua_type(L, idx);
    if (t == LUA_TBOOLEAN) { out = ScriptValue::make_bool(lua_toboolean(L, idx) != 0); return; }
    if (t == LUA_TNUMBER) {
        const double n = static_cast<double>(lua_tonumber(L, idx));
        out = ScriptValue::make_number(std::isfinite(n) ? n : 0.0);
        return;
    }
    if (t == LUA_TSTRING) {
        size_t len = 0;
        const char* s = lua_tolstring(L, idx, &len);
        out = ScriptValue::make_string(std::string(s ? s : "", len));
        return;
    }
    if (t == LUA_TTABLE && depth < 8) {
        out = ScriptValue::make_table();
        const int abs = idx < 0 ? lua_gettop(L) + idx + 1 : idx;
        lua_pushnil(L);
        int count = 0;
        while (lua_next(L, abs) != 0 && count < 256) {
            if (lua_type(L, -2) == LUA_TSTRING || lua_type(L, -2) == LUA_TNUMBER) {
                const char* ks = lua_tostring(L, -2);
                const std::string key = ks ? ks : "";
                if (!key.empty() && key.rfind("__", 0) != 0) {
                    ScriptValue child;
                    value_from_lua(L, -1, child, depth + 1);
                    out.fields[key] = std::move(child);
                    ++count;
                }
            }
            lua_pop(L, 1);
        }
        return;
    }
    out = ScriptValue::make_nil();
}

void push_value(lua_State* L, const ScriptValue& v) {
    switch (v.type) {
        case ScriptValue::Type::Nil: lua_pushnil(L); break;
        case ScriptValue::Type::Bool: lua_pushboolean(L, v.boolean ? 1 : 0); break;
        case ScriptValue::Type::Number: lua_pushnumber(L, v.number); break;
        case ScriptValue::Type::String: lua_pushlstring(L, v.str.data(), v.str.size()); break;
        case ScriptValue::Type::Table:
            lua_newtable(L);
            for (const auto& kv : v.fields) {
                lua_pushlstring(L, kv.first.data(), kv.first.size());
                push_value(L, kv.second);
                lua_settable(L, -3);
            }
            break;
    }
}

std::string export_not_found_message(const ScriptPeer& peer, const std::string& fn) {
    return "export '" + fn + "' not found on " + ascii_lower(peer.context) + " script";
}

bool bridge_find_peer(LuauSandbox* sb, uint32_t target_id, ScriptPeer& out) {
    if (!sb || !sb->bridge || target_id == 0) return false;
    if (sb->bridge_entity_id != 0 && target_id == sb->bridge_entity_id) {
        out.sandbox = sb;
        out.context = sb->caller_context;
        out.service = sb->bridge_service;
        out.server_instance = sb->bridge_server_instance;
        return true;
    }
    const auto it = sb->bridge->peers.find(target_id);
    if (it == sb->bridge->peers.end() || !it->second.sandbox) return false;
    out = it->second;
    return true;
}

bool bridge_direct_allowed(const LuauSandbox* sb, uint32_t target_id, const ScriptPeer& peer) {
    if (!sb) return false;
    const bool same = sb->bridge_entity_id != 0 && target_id == sb->bridge_entity_id;
    return context_allows_direct(sb->caller_context, sb->bridge_server_instance,
                                 peer.context, peer.server_instance, same);
}

std::string context_denied_message(const LuauSandbox* sb, const ScriptPeer& peer, const char* verb) {
    return std::string("context_denied: ") + ascii_lower(sb ? sb->caller_context : "unknown") +
           " cannot " + verb + " " + ascii_lower(peer.context);
}

bool read_export(LuauSandbox* target, const std::string& key, ScriptValue& value, bool& found, bool& is_function) {
    found = false;
    is_function = false;
    if (!target || !target->L) return false;
    lua_State* TL = target->L;
    lua_getglobal(TL, key.c_str());
    const int t = lua_type(TL, -1);
    if (t == LUA_TNIL) { lua_pop(TL, 1); return true; }
    found = true;
    if (t == LUA_TFUNCTION) {
        is_function = true;
        lua_pop(TL, 1);
        return true;
    }
    value_from_lua(TL, -1, value);
    lua_pop(TL, 1);
    return true;
}

bool invoke_export(LuauSandbox* target, const ScriptPeer& peer, const std::string& fn,
                   const std::vector<ScriptValue>& args, ScriptValue* out, std::string& error) {
    if (!target || !target->L) { error = "script is not loaded"; return false; }
    lua_State* TL = target->L;
    lua_getglobal(TL, fn.c_str());
    if (!lua_isfunction(TL, -1)) {
        lua_pop(TL, 1);
        error = export_not_found_message(peer, fn);
        return false;
    }
    for (const auto& arg : args) push_value(TL, arg);
    if (!safe_pcall(TL, static_cast<int>(args.size()), 1, 0, error)) return false;
    if (out) value_from_lua(TL, -1, *out);
    lua_pop(TL, 1);
    return true;
}

bool write_export(LuauSandbox* target, const std::string& key, const ScriptValue& value) {
    if (!target || !target->L) return false;
    lua_State* TL = target->L;
    push_value(TL, value);
    lua_setglobal(TL, key.c_str());
    return true;
}

int fn_export_call(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    const uint32_t target_id = static_cast<uint32_t>(lua_tointeger(L, lua_upvalueindex(2)));
    const char* key_ptr = lua_tostring(L, lua_upvalueindex(3));
    const std::string key = key_ptr ? key_ptr : "";
    ScriptPeer peer;
    if (!bridge_find_peer(sb, target_id, peer)) {
        luaL_error(L, "context_denied: script peer is not loaded");
        return 0;
    }
    if (!sb->has_object_capability("call_scripts")) { deny_object(L, sb, "call_scripts"); return 0; }
    // Direct calls follow the section 5 matrix; a function handle obtained
    // through require() on a Replicated script (client from Shared, server,
    // replicated, module) is also callable.
    const bool require_proxy_allowed = context_allows_require_script(
        sb->caller_context, peer.context, peer.service, sb->bridge_server_instance);
    if (!bridge_direct_allowed(sb, target_id, peer) && !require_proxy_allowed) {
        luaL_error(L, "%s", context_denied_message(sb, peer, "call").c_str());
        return 0;
    }
    const int nargs = lua_gettop(L);
    std::vector<ScriptValue> args;
    args.reserve(static_cast<size_t>(nargs));
    for (int i = 1; i <= nargs; ++i) {
        ScriptValue v;
        value_from_lua(L, i, v);
        args.push_back(std::move(v));
    }
    ScriptValue out;
    std::string err;
    if (!invoke_export(peer.sandbox, peer, key, args, &out, err)) {
        luaL_error(L, "call_script: %s", err.c_str());
        return 0;
    }
    push_value(L, out);
    return 1;
}

void push_export_call(lua_State* L, LuauSandbox* sb, uint32_t target_id, const std::string& key) {
    lua_pushlightuserdata(L, sb);
    lua_pushinteger(L, static_cast<lua_Integer>(target_id));
    lua_pushlstring(L, key.data(), key.size());
    lua_pushcclosure(L, fn_export_call, key.c_str(), 3);
}

// Exported-function proxy table returned by require() on a non-module
// replicated script: reads/writes forward to the target instance's globals.
int fn_script_proxy_index(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    const uint32_t target_id = static_cast<uint32_t>(lua_tointeger(L, lua_upvalueindex(2)));
    if (lua_type(L, 2) != LUA_TSTRING) { lua_pushnil(L); return 1; }
    const std::string key = lua_tostring(L, 2);
    ScriptPeer peer;
    if (!sb || !bridge_find_peer(sb, target_id, peer)) { lua_pushnil(L); return 1; }
    if (!sb->has_object_capability("call_scripts")) { deny_object(L, sb, "call_scripts"); return 0; }
    if (ascii_lower(peer.context) != "replicated") {
        luaL_error(L, "%s", context_denied_message(sb, peer, "require").c_str());
        return 0;
    }
    ScriptValue value;
    bool found = false, is_function = false;
    if (!read_export(peer.sandbox, key, value, found, is_function) || !found) { lua_pushnil(L); return 1; }
    if (is_function) push_export_call(L, sb, target_id, key);
    else push_value(L, value);
    return 1;
}

int fn_script_proxy_newindex(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    const uint32_t target_id = static_cast<uint32_t>(lua_tointeger(L, lua_upvalueindex(2)));
    if (lua_type(L, 2) != LUA_TSTRING) { luaL_error(L, "script export key must be a string"); return 0; }
    const std::string key = lua_tostring(L, 2);
    ScriptPeer peer;
    if (!sb || !bridge_find_peer(sb, target_id, peer)) {
        luaL_error(L, "context_denied: script peer is not loaded");
        return 0;
    }
    if (!sb->has_object_capability("call_scripts")) { deny_object(L, sb, "call_scripts"); return 0; }
    if (ascii_lower(peer.context) != "replicated") {
        luaL_error(L, "%s", context_denied_message(sb, peer, "require").c_str());
        return 0;
    }
    ScriptValue value;
    value_from_lua(L, 3, value);
    if (!write_export(peer.sandbox, key, value)) {
        luaL_error(L, "script export write failed: %s", key.c_str());
    }
    return 0;
}

void push_script_proxy(lua_State* L, LuauSandbox* sb, uint32_t target_id) {
    lua_newtable(L);
    lua_newtable(L);
    lua_pushlightuserdata(L, sb);
    lua_pushinteger(L, static_cast<lua_Integer>(target_id));
    lua_pushcclosure(L, fn_script_proxy_index, "__index", 2);
    lua_setfield(L, -2, "__index");
    lua_pushlightuserdata(L, sb);
    lua_pushinteger(L, static_cast<lua_Integer>(target_id));
    lua_pushcclosure(L, fn_script_proxy_newindex, "__newindex", 2);
    lua_setfield(L, -2, "__newindex");
    lua_pushliteral(L, "CrumbltScriptExports");
    lua_setfield(L, -2, "__metatable");
    lua_setmetatable(L, -2);
}

// Top-level component field forwarding: node.Intensity = 20 for Light etc.
const char* top_level_component_for(int comp, const std::string& key) {
    switch (comp) {
        case 1: // Transform
            if (key == "Position" || key == "position" || key == "Scale" || key == "scale" ||
                key == "Rotation" || key == "rotation") return "Transform";
            break;
        case 2: // Light
            if (key == "Enabled" || key == "Intensity" || key == "Color" || key == "Range" || key == "ConeAngle" ||
                key == "enabled" || key == "intensity" || key == "color" || key == "range" || key == "cone_angle")
                return "Light";
            break;
        case 3: // Mesh
            if (key == "Asset" || key == "Mesh" || key == "Material" || key == "Color" || key == "Tint" ||
                key == "Visible" || key == "CastShadows") return "Mesh";
            break;
        case 4: // Sun
            if (key == "Intensity" || key == "Color" || key == "CastShadows" || key == "Direction") return "Sun";
            break;
        case 5: // PostEffect
            if (key == "Kind" || key == "Enabled" || key == "Strength" || key == "Color" || key == "Priority")
                return "PostEffect";
            break;
        case 6: // Space
            if (key == "Gravity" || key == "Name" || key == "MaxOccupants") return "Space";
            break;
        case 7: // BoxCollider
            if (key == "Center" || key == "HalfExtents" || key == "Size" || key == "Static") return "BoxCollider";
            break;
        default: break;
    }
    return nullptr;
}

bool component_field_on_entity(lua_State* L, LuauSandbox* sb, uint32_t owner_id, const char* comp, const std::string& key) {
    (void)L;
    const auto* reg = sb ? sb->host_ctx.registry : nullptr;
    const auto e = node_entity(sb, owner_id);
    if (!reg || e == entt::null) return false;
    bool has = false;
    if (std::strcmp(comp, "Transform") == 0) has = reg->try_get<crumblt::ecs::Transform>(e) != nullptr;
    else if (std::strcmp(comp, "Light") == 0) has = reg->try_get<crumblt::ecs::Light>(e) != nullptr;
    else if (std::strcmp(comp, "Mesh") == 0) has = reg->try_get<crumblt::ecs::Mesh>(e) != nullptr;
    else if (std::strcmp(comp, "Sun") == 0) has = reg->try_get<crumblt::ecs::SunField>(e) != nullptr;
    else if (std::strcmp(comp, "PostEffect") == 0) has = reg->try_get<crumblt::ecs::PostEffect>(e) != nullptr;
    else if (std::strcmp(comp, "Space") == 0) has = reg->try_get<crumblt::ecs::Space>(e) != nullptr;
    else if (std::strcmp(comp, "BoxCollider") == 0) has = reg->try_get<crumblt::ecs::BoxCollider>(e) != nullptr;
    else if (std::strcmp(comp, "Name") == 0) has = reg->try_get<crumblt::ecs::Name>(e) != nullptr;
    else if (std::strcmp(comp, "AvatarAppearance") == 0) has = reg->try_get<crumblt::ecs::AvatarAppearance>(e) != nullptr;
    else if (std::strcmp(comp, "AvatarAnimator") == 0) has = reg->try_get<crumblt::ecs::AvatarAnimator>(e) != nullptr;
    (void)key;
    return has;
}

// ============================================================================
// Signals: event / bindable / tween / node signal_states, connections, waiters.
// Keys: "evt:<name>", "bind:<id>", "tween:<id>:Completed",
//       "node:<nodekey>:<Event>", "attr:<nodekey>:<attr>",
//       "prop:<nodekey>:<prop>", "wfc:<nodekey>:<name>".
// ============================================================================

bool check_object_cap(lua_State* L, LuauSandbox* sb, const char* cap);

std::string node_key(const NodeInfo& node) {
    if (node.is_service) return "s:" + crumblt::ecs::canonical_service_name(node.service);
    return "e:" + std::to_string(node.id);
}

void erase_signal_listener(lua_State* L, LuauSandbox* sb, const std::string& key, int id) {
    if (!sb) return;
    auto it = sb->signal_states.find(key);
    if (it == sb->signal_states.end()) return;
    auto& ls = it->second.listeners;
    for (auto li = ls.begin(); li != ls.end(); ++li) {
        if (li->id != id) continue;
        const int ref = li->fn_ref;
        ls.erase(li);
        if (L && ref != 0) lua_unref(L, ref);
        return;
    }
}

bool signal_listener_exists(const LuauSandbox* sb, const std::string& key, int id) {
    if (!sb) return false;
    auto it = sb->signal_states.find(key);
    if (it == sb->signal_states.end()) return false;
    for (const auto& l : it->second.listeners) if (l.id == id) return true;
    return false;
}

void clear_signal_listeners(lua_State* L, LuauSandbox* sb, const std::string& key) {
    if (!sb) return;
    auto it = sb->signal_states.find(key);
    if (it == sb->signal_states.end()) return;
    if (L) for (const auto& l : it->second.listeners) if (l.fn_ref != 0) lua_unref(L, l.fn_ref);
    it->second.listeners.clear();
}

void add_signal_waiter(LuauSandbox* sb, const std::string& key, int entry_id) {
    if (!sb || entry_id == 0) return;
    auto& w = sb->signal_states[key].waiters;
    if (std::find(w.begin(), w.end(), entry_id) == w.end()) w.push_back(entry_id);
}

// Wakes every waiter of `key` with the nargs values starting at first_arg on
// L's stack. Waiters are consumed when woken; stale ids (entry no longer
// scheduled) are dropped silently.
void wake_signal_waiters(lua_State* L, LuauSandbox* sb, const std::string& key, int first_arg, int nargs) {
    if (!L || !sb) return;
    auto it = sb->signal_states.find(key);
    if (it == sb->signal_states.end() || it->second.waiters.empty()) return;
    const std::vector<int> waiters = it->second.waiters;
    it->second.waiters.clear();
    for (int entry_id : waiters) {
        if (!sb->consume_tick_callback()) {
            if (!sb->tick_callback_limit_warned) {
                sb->tick_callback_limit_warned = true;
                emit_output(sb, 1, "callback rate limit exceeded (" +
                    std::to_string(sb->max_tick_callbacks) + " per tick)");
            }
            break;
        }
        (void)scheduler_wake_entry(L, entry_id, first_arg, nargs);
    }
}

// Fires `key` synchronously: listeners in connection order (once-listeners
// removed + unref'd before their call), each isolated by pcall, then wakes
// waiters. The nargs argument values sit at L stack slots
// first_arg..first_arg+nargs-1. label prefixes listener errors.
void signal_fire(lua_State* L, LuauSandbox* sb, const std::string& key, const std::string& label,
                 int first_arg, int nargs) {
    if (!L || !sb) return;
    auto it = sb->signal_states.find(key);
    if (it == sb->signal_states.end()) return;
    const int base_top = lua_gettop(L);
    std::vector<int> ids;
    ids.reserve(it->second.listeners.size());
    for (const auto& l : it->second.listeners) ids.push_back(l.id);
    for (int id : ids) {
        auto cur = sb->signal_states.find(key);
        if (cur == sb->signal_states.end()) break;
        LuauSandbox::SignalListener listener{};
        bool found = false;
        for (auto li = cur->second.listeners.begin(); li != cur->second.listeners.end(); ++li) {
            if (li->id == id) {
                listener = *li;
                found = true;
                if (li->once) cur->second.listeners.erase(li); // removed before the call
                break;
            }
        }
        if (!found) continue;
        lua_getref(L, listener.fn_ref); // keep the function on the stack before unref
        if (listener.once) lua_unref(L, listener.fn_ref);
        if (!lua_isfunction(L, -1)) { lua_settop(L, base_top); continue; }
        for (int i = 0; i < nargs; ++i) {
            const int src = first_arg + i;
            if (src >= 1) lua_pushvalue(L, src); else lua_pushnil(L);
        }
        if (!sb->consume_tick_callback()) {
            if (!sb->tick_callback_limit_warned) {
                sb->tick_callback_limit_warned = true;
                emit_output(sb, 1, "callback rate limit exceeded (" +
                    std::to_string(sb->max_tick_callbacks) + " per tick)");
            }
            lua_settop(L, base_top);
            break;
        }
        std::string perr;
        if (!safe_pcall(L, nargs, 0, 0, perr)) {
            emit_output(sb, 1, label + " listener error: " + perr);
        }
        lua_settop(L, base_top);
    }
    wake_signal_waiters(L, sb, key, first_arg, nargs);
}

// Replicated event hub fire: this sandbox + every bridge peer receives the
// payload, then (server instance only) it relays to clients over the bridge.
void fire_event_hub(LuauSandbox* sb, const std::string& event_name, const ScriptValue& payload) {
    if (!sb) return;
    if (sb->bridge) {
        std::vector<ScriptPeer> peers;
        peers.reserve(sb->bridge->peers.size() + 1);
        ScriptPeer self_peer{sb, sb->caller_context, sb->bridge_service, sb->bridge_server_instance};
        peers.push_back(self_peer);
        for (const auto& kv : sb->bridge->peers) {
            if (kv.first == sb->bridge_entity_id) continue;
            if (kv.second.sandbox) peers.push_back(kv.second);
        }
        for (const auto& p : peers) if (p.sandbox) p.sandbox->dispatch_event(event_name, payload);
        if (sb->bridge_server_instance && sb->bridge->network_fire) {
            sb->bridge->network_fire(event_name, payload);
        }
    } else {
        sb->dispatch_event(event_name, payload);
    }
}

// ---- Connections -----------------------------------------------------------

int fn_conn_tostring(lua_State* L) { lua_pushliteral(L, "Connection"); return 1; }

// Implemented with the M5 GUI bindings; releases the host connection once the
// last Luau listener for a node/event is gone.
void gui_after_listener_removed(lua_State* L, LuauSandbox* sb, const std::string& key);

int fn_conn_newindex(lua_State* L) {
    luaL_error(L, "Connection.Connected is read-only");
    return 0;
}

int fn_conn_disconnect(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    const char* key_ptr = lua_tostring(L, lua_upvalueindex(2));
    const int id = static_cast<int>(lua_tointeger(L, lua_upvalueindex(3)));
    if (sb && key_ptr) {
        const std::string key = key_ptr;
        erase_signal_listener(L, sb, key, id);
        if (key.rfind("gui:", 0) == 0) gui_after_listener_removed(L, sb, key);
    }
    return 0;
}

int fn_conn_index(lua_State* L) {
    auto* sb = sandbox_of(L);
    if (!sb || lua_type(L, 2) != LUA_TSTRING) { lua_pushnil(L); return 1; }
    const std::string field = lua_tostring(L, 2);
    lua_getfield(L, 1, "__signal");
    const std::string key = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : std::string();
    lua_pop(L, 1);
    lua_getfield(L, 1, "__conn_id");
    const int id = static_cast<int>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    if (field == "Disconnect") {
        lua_pushlightuserdata(L, sb);
        lua_pushlstring(L, key.data(), key.size());
        lua_pushinteger(L, static_cast<lua_Integer>(id));
        lua_pushcclosure(L, fn_conn_disconnect, "Disconnect", 3);
        return 1;
    }
    if (field == "Connected") {
        lua_pushboolean(L, signal_listener_exists(sb, key, id) ? 1 : 0);
        return 1;
    }
    lua_pushnil(L);
    return 1;
}

void push_connection(lua_State* L, LuauSandbox* sb, const std::string& key, int id) {
    lua_newtable(L);
    lua_pushboolean(L, 1);
    lua_setfield(L, -2, "__crumblt_conn");
    lua_pushlstring(L, key.data(), key.size());
    lua_setfield(L, -2, "__signal");
    lua_pushinteger(L, static_cast<lua_Integer>(id));
    lua_setfield(L, -2, "__conn_id");
    lua_newtable(L);
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn_conn_index, "__index", 1);
    lua_setfield(L, -2, "__index");
    lua_pushcfunction(L, fn_conn_newindex, "__newindex");
    lua_setfield(L, -2, "__newindex");
    lua_pushcfunction(L, fn_conn_tostring, "__tostring");
    lua_setfield(L, -2, "__tostring");
    lua_setmetatable(L, -2);
}

// ---- Signal handles --------------------------------------------------------

bool read_signal_handle_fields(lua_State* L, int idx, std::string& key, std::string& kind,
                               std::string& name, int& owner) {
    if (!lua_istable(L, idx)) return false;
    lua_getfield(L, idx, "__crumblt_signal");
    const bool has_key = lua_type(L, -1) == LUA_TSTRING;
    if (has_key) key = lua_tostring(L, -1);
    lua_pop(L, 1);
    if (!has_key || key.empty()) return false;
    lua_getfield(L, idx, "__signal_kind");
    kind = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : std::string();
    lua_pop(L, 1);
    lua_getfield(L, idx, "__signal_name");
    name = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : std::string();
    lua_pop(L, 1);
    lua_getfield(L, idx, "__signal_owner");
    owner = lua_isnumber(L, -1) ? static_cast<int>(lua_tointeger(L, -1)) : 0;
    lua_pop(L, 1);
    return true;
}

int fn_signal_connect(lua_State* L) {
    auto* sb = sandbox_of(L);
    const bool once = lua_toboolean(L, lua_upvalueindex(2)) != 0;
    if (!sb) { lua_pushnil(L); return 1; }
    std::string key, kind, name;
    int owner = 0;
    if (!read_signal_handle_fields(L, 1, key, kind, name, owner)) { lua_pushnil(L); return 1; }
    if (kind == "event") {
        if (!sb->has_object_capability("call_scripts")) { deny_object(L, sb, "call_scripts"); return 0; }
    } else if (kind == "bindable" || kind == "tween") {
        if (!check_object_cap(L, sb, "call_scripts")) return 0;
    } else if (kind == "remote") {
        if (!check_object_cap(L, sb, "remotes")) return 0;
    } else {
        if (!check_object_cap(L, sb, "instance_events")) return 0;
    }
    if (kind == "bindable") {
        auto dit = sb->bindable_destroyed.find(owner);
        if (dit != sb->bindable_destroyed.end() && dit->second) {
            luaL_error(L, "BindableEvent has been destroyed");
            return 0;
        }
    }
    if (!lua_isfunction(L, 2)) {
        luaL_error(L, "Connect: expected a function");
        return 0;
    }
    if (sb->total_signal_entries() >= sb->max_signal_listeners) {
        luaL_error(L, "ERR_LIMIT_LISTENER signal listener limit reached (%d)",
                   static_cast<int>(sb->max_signal_listeners));
        return 0;
    }
    lua_pushvalue(L, 2);
    const int ref = lua_ref(L, -1);
    lua_pop(L, 1);
    const int id = sb->next_listener_id++;
    sb->signal_states[key].listeners.push_back(LuauSandbox::SignalListener{id, ref, once});
    push_connection(L, sb, key, id);
    return 1;
}

int fn_signal_wait(lua_State* L) {
    auto* sb = sandbox_of(L);
    if (!sb) { lua_pushnil(L); return 1; }
    std::string key, kind, name;
    int owner = 0;
    if (!read_signal_handle_fields(L, 1, key, kind, name, owner)) { lua_pushnil(L); return 1; }
    // Wait follows the same capability rule as Connect for the signal kind.
    if (kind == "event") {
        if (!sb->has_object_capability("call_scripts")) { deny_object(L, sb, "call_scripts"); return 0; }
    } else if (kind == "bindable" || kind == "tween") {
        if (!check_object_cap(L, sb, "call_scripts")) return 0;
    } else if (kind == "remote") {
        if (!check_object_cap(L, sb, "remotes")) return 0;
    } else {
        if (!check_object_cap(L, sb, "instance_events")) return 0;
    }
    if (kind == "bindable") {
        auto dit = sb->bindable_destroyed.find(owner);
        if (dit != sb->bindable_destroyed.end() && dit->second) {
            luaL_error(L, "BindableEvent has been destroyed");
            return 0;
        }
    }
    const int entry_id = scheduler_current_entry(L);
    if (entry_id == 0) {
        luaL_error(L, "Wait can only be called from a script coroutine");
        return 0;
    }
    double timeout = 1e30;
    if (lua_gettop(L) >= 2 && !lua_isnil(L, 2)) {
        if (lua_type(L, 2) != LUA_TNUMBER) {
            luaL_error(L, "Wait: timeout must be a finite non-negative number");
            return 0;
        }
        timeout = static_cast<double>(lua_tonumber(L, 2));
        if (!std::isfinite(timeout) || timeout < 0.0) {
            luaL_error(L, "Wait: timeout must be a finite non-negative number");
            return 0;
        }
    }
    if (!lua_isyieldable(L)) {
        luaL_error(L, "Wait cannot yield here (called across a C-call boundary)");
        return 0;
    }
    if (sb->total_signal_entries() >= sb->max_signal_listeners) {
        luaL_error(L, "ERR_LIMIT_LISTENER signal listener limit reached (%d)",
                   static_cast<int>(sb->max_signal_listeners));
        return 0;
    }
    add_signal_waiter(sb, key, entry_id);
    lua_newtable(L);
    lua_pushboolean(L, 1);
    lua_setfield(L, -2, "__signal_wait");
    lua_pushnumber(L, timeout);
    lua_setfield(L, -2, "timeout");
    return lua_yield(L, 1);
}

int fn_signal_fire(lua_State* L) {
    auto* sb = sandbox_of(L);
    if (!sb) return 0;
    std::string key, kind, name;
    int owner = 0;
    if (!read_signal_handle_fields(L, 1, key, kind, name, owner)) return 0;
    if (kind == "event") {
        if (!sb->has_object_capability("call_scripts")) { deny_object(L, sb, "call_scripts"); return 0; }
        ScriptValue payload;
        if (lua_gettop(L) >= 2) value_from_lua(L, 2, payload);
        fire_event_hub(sb, name, payload);
        return 0;
    }
    if (kind == "bindable") {
        if (!check_object_cap(L, sb, "call_scripts")) return 0;
    }
    const int nargc = lua_gettop(L) - 1;
    if (nargc > 8) {
        luaL_error(L, "Fire: too many arguments (max 8)");
        return 0;
    }
    if (kind == "bindable") {
        auto dit = sb->bindable_destroyed.find(owner);
        if (dit != sb->bindable_destroyed.end() && dit->second) {
            luaL_error(L, "BindableEvent has been destroyed");
            return 0;
        }
    }
    signal_fire(L, sb, key, "bindable " + std::to_string(owner), 2, nargc);
    return 0;
}

int fn_signal_index(lua_State* L) {
    auto* sb = sandbox_of(L);
    if (!sb || lua_type(L, 2) != LUA_TSTRING) { lua_pushnil(L); return 1; }
    const std::string field = lua_tostring(L, 2);
    if (field == "Connect" || field == "Once") {
        lua_pushlightuserdata(L, sb);
        lua_pushboolean(L, field == "Once" ? 1 : 0);
        lua_pushcclosure(L, fn_signal_connect, field.c_str(), 2);
        return 1;
    }
    if (field == "Wait") {
        lua_pushlightuserdata(L, sb);
        lua_pushcclosure(L, fn_signal_wait, "Wait", 1);
        return 1;
    }
    if (field == "Fire") {
        lua_getfield(L, 1, "__signal_kind");
        const bool can_fire = lua_type(L, -1) == LUA_TSTRING &&
            (std::strcmp(lua_tostring(L, -1), "event") == 0 || std::strcmp(lua_tostring(L, -1), "bindable") == 0);
        lua_pop(L, 1);
        if (can_fire) {
            lua_pushlightuserdata(L, sb);
            lua_pushcclosure(L, fn_signal_fire, "Fire", 1);
            return 1;
        }
    }
    lua_pushnil(L);
    return 1;
}

int fn_signal_tostring(lua_State* L) {
    std::string key, kind, name;
    int owner = 0;
    if (!read_signal_handle_fields(L, 1, key, kind, name, owner)) { lua_pushliteral(L, "Signal"); return 1; }
    const std::string disp = name.empty() ? key : name;
    const std::string s = "Signal(" + disp + ")";
    lua_pushlstring(L, s.data(), s.size());
    return 1;
}

void push_signal_handle(lua_State* L, LuauSandbox* sb, const std::string& key, const char* kind,
                        const std::string& name, int owner) {
    lua_newtable(L);
    lua_pushlstring(L, key.data(), key.size());
    lua_setfield(L, -2, "__crumblt_signal");
    lua_pushstring(L, kind);
    lua_setfield(L, -2, "__signal_kind");
    lua_pushlstring(L, name.data(), name.size());
    lua_setfield(L, -2, "__signal_name");
    lua_pushinteger(L, static_cast<lua_Integer>(owner));
    lua_setfield(L, -2, "__signal_owner");
    lua_newtable(L);
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn_signal_index, "__index", 1);
    lua_setfield(L, -2, "__index");
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn_signal_tostring, "__tostring", 1);
    lua_setfield(L, -2, "__tostring");
    lua_pushliteral(L, "CrumbltSignal");
    lua_setfield(L, -2, "__metatable");
    lua_setmetatable(L, -2);
}

void push_event_object(lua_State* L, LuauSandbox* sb, const std::string& name) {
    push_signal_handle(L, sb, "evt:" + name, "event", name, 0);
}

// Events hub + replicated event objects.
void push_events_hub(lua_State* L, LuauSandbox* sb);
int fn_events_index(lua_State* L);
int fn_events_tostring(lua_State* L);

void push_events_hub(lua_State* L, LuauSandbox* sb) {
    const std::string cache_key = "ev:hub";
    auto cached = sb->node_refs.find(cache_key);
    if (cached != sb->node_refs.end()) { lua_getref(L, cached->second); return; }
    lua_newtable(L);
    lua_pushliteral(L, "events");
    lua_setfield(L, -2, "__crumblt_node");
    lua_newtable(L);
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn_events_index, "__index", 1);
    lua_setfield(L, -2, "__index");
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn_events_tostring, "__tostring", 1);
    lua_setfield(L, -2, "__tostring");
    lua_pushliteral(L, "CrumbltEvents");
    lua_setfield(L, -2, "__metatable");
    lua_setmetatable(L, -2);
    const int ref = lua_ref(L, -1);
    lua_pop(L, 1);
    sb->node_refs[cache_key] = ref;
    lua_getref(L, ref);
}

int fn_events_tostring(lua_State* L) {
    (void)L;
    lua_pushliteral(L, "Events");
    return 1;
}

int fn_events_index(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    if (!sb || lua_type(L, 2) != LUA_TSTRING) { lua_pushnil(L); return 1; }
    const std::string name = lua_tostring(L, 2);
    if (name == "animation_started" || name == "animation_finished" || name == "animation_looped") {
        if (!sb->has_object_capability("avatar_events")) return deny_object(L, sb, "avatar_events");
    }
    push_event_object(L, sb, name);
    return 1;
}

// ============================================================================
// M1 stage 2 runtime: Instance.new (BindableEvent/BindableFunction),
// TweenService, game:GetService.
// ============================================================================

bool read_handle_tween_id(lua_State* L, int idx, int& out) {
    if (!lua_istable(L, idx)) return false;
    lua_getfield(L, idx, "__crumblt_tween");
    const bool ok = lua_isnumber(L, -1);
    if (ok) out = static_cast<int>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    return ok;
}

LuauSandbox::TweenState* find_tween_state(LuauSandbox* sb, int id) {
    if (!sb) return nullptr;
    for (auto& t : sb->tweens) if (t.id == id) return &t;
    return nullptr;
}

int fn_tween_tostring(lua_State* L) { (void)L; lua_pushliteral(L, "Tween"); return 1; }
int fn_tween_index(lua_State* L);
int fn_tween_play(lua_State* L);
int fn_tween_pause(lua_State* L);
int fn_tween_cancel(lua_State* L);
int fn_tween_destroy(lua_State* L);

void push_tween_handle(lua_State* L, LuauSandbox* sb, int id) {
    lua_newtable(L);
    lua_pushinteger(L, static_cast<lua_Integer>(id));
    lua_setfield(L, -2, "__crumblt_tween");
    lua_newtable(L);
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn_tween_index, "__index", 1);
    lua_setfield(L, -2, "__index");
    lua_pushcfunction(L, fn_tween_tostring, "__tostring");
    lua_setfield(L, -2, "__tostring");
    lua_setmetatable(L, -2);
}

int fn_tween_index(lua_State* L) {
    auto* sb = sandbox_of(L);
    int id = 0;
    if (!sb || !read_handle_tween_id(L, 1, id)) { lua_pushnil(L); return 1; }
    if (!find_tween_state(sb, id)) { luaL_error(L, "Tween has been destroyed"); return 0; }
    if (lua_type(L, 2) != LUA_TSTRING) { lua_pushnil(L); return 1; }
    const std::string field = lua_tostring(L, 2);
    auto push_method = [&](lua_CFunction fn, const char* name) {
        lua_pushlightuserdata(L, sb);
        lua_pushinteger(L, static_cast<lua_Integer>(id));
        lua_pushcclosure(L, fn, name, 2);
        return 1;
    };
    if (field == "Play") return push_method(fn_tween_play, "Play");
    if (field == "Pause") return push_method(fn_tween_pause, "Pause");
    if (field == "Cancel") return push_method(fn_tween_cancel, "Cancel");
    if (field == "Destroy") return push_method(fn_tween_destroy, "Destroy");
    if (field == "Completed") {
        push_signal_handle(L, sb, "tween:" + std::to_string(id) + ":Completed", "tween", "Completed", 0);
        return 1;
    }
    if (field == "PlaybackState") {
        const auto* st = find_tween_state(sb, id);
        const char* s = "Idle";
        if (st) {
            if (st->playing) s = "Playing";
            else if (st->paused) s = "Paused";
            else if (st->finished) s = "Completed";
            else if (st->cancelled) s = "Cancelled";
        }
        lua_pushstring(L, s);
        return 1;
    }
    lua_pushnil(L);
    return 1;
}

int fn_tween_play(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    const int id = static_cast<int>(lua_tointeger(L, lua_upvalueindex(2)));
    auto* st = find_tween_state(sb, id);
    if (!st) { luaL_error(L, "Tween has been destroyed"); return 0; }
    if (st->playing) return 0; // already running: keep current progress
    if (!st->started || st->finished || st->cancelled) st->base_elapsed = 0.0;
    st->started = true;
    st->started_at = sb->host_ctx.clock_seconds;
    st->playing = true;
    st->paused = false;
    st->finished = false;
    st->cancelled = false;
    return 0;
}

int fn_tween_pause(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    const int id = static_cast<int>(lua_tointeger(L, lua_upvalueindex(2)));
    auto* st = find_tween_state(sb, id);
    if (!st) { luaL_error(L, "Tween has been destroyed"); return 0; }
    if (st->playing) {
        const double now = sb->host_ctx.clock_seconds;
        st->base_elapsed += now - st->started_at;
        st->playing = false;
        st->paused = true;
    }
    return 0;
}

int fn_tween_cancel(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    const int id = static_cast<int>(lua_tointeger(L, lua_upvalueindex(2)));
    auto* st = find_tween_state(sb, id);
    if (!st) { luaL_error(L, "Tween has been destroyed"); return 0; }
    st->playing = false;
    st->base_elapsed = 0.0;
    st->paused = false;
    st->finished = false;
    st->cancelled = true;
    return 0;
}

int fn_tween_destroy(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    const int id = static_cast<int>(lua_tointeger(L, lua_upvalueindex(2)));
    auto* st = find_tween_state(sb, id);
    if (!st) { luaL_error(L, "Tween has been destroyed"); return 0; }
    if (st->playing) {
        const double now = sb->host_ctx.clock_seconds;
        st->base_elapsed += now - st->started_at;
        st->playing = false;
    }
    st->paused = false;
    st->cancelled = true;
    clear_signal_listeners(L, sb, "tween:" + std::to_string(id) + ":Completed");
    auto& v = sb->tweens;
    v.erase(std::remove_if(v.begin(), v.end(), [id](const LuauSandbox::TweenState& t) { return t.id == id; }), v.end());
    return 0;
}

bool tween_component_for(const crumblt::Registry& reg, entt::entity e, const std::string& key,
                         std::string& comp, int& kind) {
    auto has = [&](const char* c) { return entity_has_component(reg, e, c); };
    if (key == "Position") { if (!has("Transform")) return false; comp = "Transform"; kind = 1; return true; }
    if (key == "Scale") { if (!has("Transform")) return false; comp = "Transform"; kind = 1; return true; }
    if (key == "Color") {
        if (has("Light")) comp = "Light";
        else if (has("Mesh")) comp = "Mesh";
        else if (has("Sun")) comp = "Sun";
        else if (has("PostEffect")) comp = "PostEffect";
        else return false;
        kind = 1;
        return true;
    }
    if (key == "Intensity") {
        if (has("Light")) comp = "Light"; else if (has("Sun")) comp = "Sun"; else return false;
        kind = 0; return true;
    }
    if (key == "Enabled") {
        if (has("Light")) comp = "Light"; else if (has("PostEffect")) comp = "PostEffect"; else return false;
        kind = 2; return true;
    }
    if (key == "Range" || key == "ConeAngle") { if (!has("Light")) return false; comp = "Light"; kind = 0; return true; }
    if (key == "Visible") { if (!has("Mesh")) return false; comp = "Mesh"; kind = 2; return true; }
    if (key == "Strength") { if (!has("PostEffect")) return false; comp = "PostEffect"; kind = 0; return true; }
    if (key == "Gravity") { if (!has("Space")) return false; comp = "Space"; kind = 1; return true; }
    if (key == "MaxOccupants") { if (!has("Space")) return false; comp = "Space"; kind = 0; return true; }
    return false;
}

bool read_tween_from(const crumblt::Registry& reg, entt::entity e, const std::string& comp,
                     const std::string& key, LuauSandbox::TweenPropValue& out) {
    auto set_vec = [&](double x, double y, double z) { out = LuauSandbox::TweenPropValue{}; out.kind = 1; out.x = x; out.y = y; out.z = z; };
    auto set_num = [&](double n) { out = LuauSandbox::TweenPropValue{}; out.kind = 0; out.n = n; };
    auto set_bool = [&](bool b) { out = LuauSandbox::TweenPropValue{}; out.kind = 2; out.b = b; out.n = b ? 1.0 : 0.0; };
    if (comp == "Transform") {
        const auto* tf = reg.try_get<crumblt::ecs::Transform>(e);
        if (!tf) return false;
        if (key == "Position") { set_vec(tf->position.x, tf->position.y, tf->position.z); return true; }
        if (key == "Scale") { set_vec(tf->scale.x, tf->scale.y, tf->scale.z); return true; }
        return false;
    }
    if (comp == "Light") {
        const auto* l = reg.try_get<crumblt::ecs::Light>(e);
        if (!l) return false;
        if (key == "Color") { set_vec(l->color.x, l->color.y, l->color.z); return true; }
        if (key == "Intensity") { set_num(l->intensity); return true; }
        if (key == "Enabled") { set_bool(l->enabled); return true; }
        if (key == "Range") { set_num(l->range); return true; }
        if (key == "ConeAngle") { set_num(l->cone_angle); return true; }
        return false;
    }
    if (comp == "Mesh") {
        const auto* m = reg.try_get<crumblt::ecs::Mesh>(e);
        if (!m) return false;
        if (key == "Color") { set_vec(m->tint_color.x, m->tint_color.y, m->tint_color.z); return true; }
        if (key == "Visible") { set_bool(m->is_visible); return true; }
        return false;
    }
    if (comp == "Sun") {
        const auto* s = reg.try_get<crumblt::ecs::SunField>(e);
        if (!s) return false;
        if (key == "Color") { set_vec(s->color.x, s->color.y, s->color.z); return true; }
        if (key == "Intensity") { set_num(s->intensity); return true; }
        return false;
    }
    if (comp == "PostEffect") {
        const auto* p = reg.try_get<crumblt::ecs::PostEffect>(e);
        if (!p) return false;
        if (key == "Color") { set_vec(p->color.x, p->color.y, p->color.z); return true; }
        if (key == "Enabled") { set_bool(p->enabled); return true; }
        if (key == "Strength") { set_num(p->strength); return true; }
        return false;
    }
    if (comp == "Space") {
        const auto* sp = reg.try_get<crumblt::ecs::Space>(e);
        if (!sp) return false;
        if (key == "Gravity") { set_vec(sp->gravity.x, sp->gravity.y, sp->gravity.z); return true; }
        if (key == "MaxOccupants") { set_num(static_cast<double>(sp->max_occupants)); return true; }
        return false;
    }
    return false;
}

void apply_tween_value(LuauSandbox* sb, uint32_t target_id, const LuauSandbox::TweenProp& prop,
                       const LuauSandbox::TweenPropValue& v) {
    auto* reg = sb ? sb->host_ctx.registry : nullptr;
    if (!reg) return;
    const auto e = node_entity(sb, target_id);
    if (e == entt::null) return;
    const std::string& comp = prop.comp;
    if (comp == "Transform") {
        auto* tf = reg->try_get<crumblt::ecs::Transform>(e);
        if (!tf) return;
        const crumblt::math::Vec3 val(static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z));
        if (prop.key == "Position") {
            sb->host_ctx.set_entity_transform(target_id, val);
        } else if (prop.key == "Scale") {
            tf->scale = val;
        }
        return;
    }
    if (comp == "Light") {
        auto* l = reg->try_get<crumblt::ecs::Light>(e);
        if (!l) return;
        if (prop.key == "Color") l->color = crumblt::math::Vec3(static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z));
        else if (prop.key == "Intensity") l->intensity = static_cast<float>(v.n);
        else if (prop.key == "Enabled") l->enabled = v.b;
        else if (prop.key == "Range") l->range = static_cast<float>(v.n);
        else if (prop.key == "ConeAngle") l->cone_angle = static_cast<float>(v.n);
        return;
    }
    if (comp == "Mesh") {
        auto* m = reg->try_get<crumblt::ecs::Mesh>(e);
        if (!m) return;
        if (prop.key == "Color") m->tint_color = crumblt::math::Vec3(static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z));
        else if (prop.key == "Visible") m->is_visible = v.b;
        return;
    }
    if (comp == "Sun") {
        auto* s = reg->try_get<crumblt::ecs::SunField>(e);
        if (!s) return;
        if (prop.key == "Color") s->color = crumblt::math::Vec3(static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z));
        else if (prop.key == "Intensity") s->intensity = static_cast<float>(v.n);
        return;
    }
    if (comp == "PostEffect") {
        auto* p = reg->try_get<crumblt::ecs::PostEffect>(e);
        if (!p) return;
        if (prop.key == "Color") p->color = crumblt::math::Vec3(static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z));
        else if (prop.key == "Enabled") p->enabled = v.b;
        else if (prop.key == "Strength") p->strength = static_cast<float>(v.n);
        return;
    }
    if (comp == "Space") {
        auto* sp = reg->try_get<crumblt::ecs::Space>(e);
        if (!sp) return;
        if (prop.key == "Gravity") sp->gravity = crumblt::math::Vec3(static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z));
        else if (prop.key == "MaxOccupants") sp->max_occupants = static_cast<uint32_t>(std::max(0.0, v.n));
        return;
    }
}

bool is_gui_instance_table(lua_State* L, int idx);
int create_gui_tween(lua_State* L, LuauSandbox* sb, int target_idx, int info_idx, int goals_idx);

int fn_tween_create(lua_State* L) {
    auto* sb = sandbox_of(L);
    if (!sb) { lua_pushnil(L); return 1; }
    // TweenService:Create(target, info, goals) passes the service as arg 1;
    // also accept TweenService.Create(target, info, goals) (no self).
    int off = 0;
    if (lua_istable(L, 1)) {
        // Raw access: arg 1 may be a node handle whose metatable would
        // otherwise run __index (and capability checks) for this probe.
        lua_pushliteral(L, "__crumblt_tween_service");
        lua_rawget(L, 1);
        off = lua_toboolean(L, -1) ? 1 : 0;
        lua_pop(L, 1);
    }
    const int target_idx = 1 + off;
    const int info_idx = 2 + off;
    const int goals_idx = 3 + off;
    if (is_gui_instance_table(L, target_idx)) return create_gui_tween(L, sb, target_idx, info_idx, goals_idx);
    NodeInfo node;
    if (!read_node(L, target_idx, node) || node.is_service || node.is_events) {
        luaL_error(L, "TweenService:Create: target must be an instance node");
        return 0;
    }
    auto* reg = sb->host_ctx.registry;
    const auto e = node_entity(sb, node.id);
    if (!reg || e == entt::null) {
        luaL_error(L, "TweenService:Create: target is not a valid instance");
        return 0;
    }
    TweenInfoValues info;
    if (!read_tween_info(L, info_idx, info)) {
        luaL_error(L, "TweenService:Create: expected a TweenInfo");
        return 0;
    }
    if (!lua_istable(L, goals_idx)) {
        luaL_error(L, "TweenService:Create: goals must be a table");
        return 0;
    }
    lua_pushnil(L);
    if (lua_next(L, goals_idx) == 0) {
        luaL_error(L, "TweenService:Create: goals table is empty");
        return 0;
    }
    lua_pop(L, 2); // value, key
    if (!check_object_cap(L, sb, "hierarchy_read")) return 0;

    std::vector<LuauSandbox::TweenProp> props;
    lua_pushnil(L);
    while (lua_next(L, goals_idx) != 0) {
        // stack: key (-2), value (-1)
        if (lua_type(L, -2) != LUA_TSTRING) {
            lua_pop(L, 2);
            luaL_error(L, "TweenService: unsupported property '<invalid>'");
            return 0;
        }
        const std::string key = lua_tostring(L, -2);
        std::string comp;
        int kind = 0;
        if (!tween_component_for(*reg, e, key, comp, kind)) {
            lua_pop(L, 2);
            luaL_error(L, "TweenService: unsupported property '%s'", key.c_str());
            return 0;
        }
        // Capability + ownership gates.
        if (key == "Position" || key == "Scale") {
            if (!sb->has_object_capability("set_transform")) {
                deny_object(L, sb, "set_transform");
                return 0;
            }
            if (!entity_owned_for_write(sb, e)) {
                lua_pop(L, 2);
                luaL_error(L, "TweenService: ownership denied for entity %u", node.id);
                return 0;
            }
        } else {
            if (!sb->has_object_capability("hierarchy_write")) {
                deny_object(L, sb, "hierarchy_write");
                return 0;
            }
            if (!entity_owned_for_write(sb, e)) {
                lua_pop(L, 2);
                luaL_error(L, "TweenService: ownership denied for entity %u", node.id);
                return 0;
            }
        }
        LuauSandbox::TweenProp prop;
        prop.key = key;
        prop.comp = comp;
        if (!read_tween_from(*reg, e, comp, key, prop.from)) {
            lua_pop(L, 2);
            luaL_error(L, "TweenService: unsupported property '%s'", key.c_str());
            return 0;
        }
        auto fail_type = [&]() {
            lua_pop(L, 2);
            luaL_error(L, "TweenService: property '%s' has an invalid value type", key.c_str());
        };
        if (kind == 0) {
            if (lua_type(L, -1) != LUA_TNUMBER) { fail_type(); return 0; }
            const double n = static_cast<double>(lua_tonumber(L, -1));
            if (!std::isfinite(n)) { fail_type(); return 0; }
            prop.goal = LuauSandbox::TweenPropValue{};
            prop.goal.kind = 0;
            prop.goal.n = n;
            prop.goal.b = n >= 0.5;
            if (comp == "Light") {
                if (key == "Range" && n <= 0.0) {
                    lua_pop(L, 2);
                    luaL_error(L, "TweenService: property 'Range' must be > 0");
                    return 0;
                }
                if (key == "ConeAngle" && (n < 0.0 || n > 180.0)) {
                    lua_pop(L, 2);
                    luaL_error(L, "TweenService: property 'ConeAngle' must be 0..180");
                    return 0;
                }
                if (key == "Intensity" && n < 0.0) {
                    lua_pop(L, 2);
                    luaL_error(L, "TweenService: property 'Intensity' must be >= 0");
                    return 0;
                }
            }
            if (comp == "Sun" && key == "Intensity" && n < 0.0) {
                lua_pop(L, 2);
                luaL_error(L, "TweenService: property 'Intensity' must be >= 0");
                return 0;
            }
            if (key == "MaxOccupants" && n < 0.0) {
                lua_pop(L, 2);
                luaL_error(L, "TweenService: property 'MaxOccupants' must be >= 0");
                return 0;
            }
        } else if (kind == 1) {
            crumblt::math::Vec3 vec;
            const bool ok = (comp == "Transform") ? read_vec3_table(L, -1, vec) : read_color_table(L, -1, vec);
            if (!ok) { fail_type(); return 0; }
            prop.goal = LuauSandbox::TweenPropValue{};
            prop.goal.kind = 1;
            prop.goal.x = vec.x; prop.goal.y = vec.y; prop.goal.z = vec.z;
        } else {
            if (lua_type(L, -1) != LUA_TBOOLEAN) { fail_type(); return 0; }
            const bool b = lua_toboolean(L, -1) != 0;
            prop.goal = LuauSandbox::TweenPropValue{};
            prop.goal.kind = 2;
            prop.goal.b = b;
            prop.goal.n = b ? 1.0 : 0.0;
        }
        props.push_back(std::move(prop));
        lua_pop(L, 1); // pop value, keep key for lua_next
    }
    const int id = sb->next_tween_id++;
    LuauSandbox::TweenState st;
    st.id = id;
    st.target_id = node.id;
    st.props = std::move(props);
    st.info = info;
    sb->tweens.push_back(std::move(st));
    push_tween_handle(L, sb, id);
    return 1;
}

// ---- Bindables + Instance.new ---------------------------------------------

// BindableEvent Connect/Once closure upvalues: (sb, key, kind, name, owner, once).
int fn_bindable_connect(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    if (!sb) { lua_pushnil(L); return 1; }
    const char* key_ptr = lua_tostring(L, lua_upvalueindex(2));
    const std::string key = key_ptr ? key_ptr : std::string();
    const int owner = static_cast<int>(lua_tointeger(L, lua_upvalueindex(5)));
    const bool once = lua_toboolean(L, lua_upvalueindex(6)) != 0;
    if (!check_object_cap(L, sb, "call_scripts")) return 0;
    auto dit = sb->bindable_destroyed.find(owner);
    if (dit != sb->bindable_destroyed.end() && dit->second) {
        luaL_error(L, "BindableEvent has been destroyed");
        return 0;
    }
    if (!lua_isfunction(L, 2)) {
        luaL_error(L, "Connect: expected a function");
        return 0;
    }
    if (sb->total_signal_entries() >= sb->max_signal_listeners) {
        luaL_error(L, "ERR_LIMIT_LISTENER signal listener limit reached (%d)",
                   static_cast<int>(sb->max_signal_listeners));
        return 0;
    }
    lua_pushvalue(L, 2);
    const int ref = lua_ref(L, -1);
    lua_pop(L, 1);
    const int id = sb->next_listener_id++;
    sb->signal_states[key].listeners.push_back(LuauSandbox::SignalListener{id, ref, once});
    push_connection(L, sb, key, id);
    return 1;
}

// BindableEvent Wait closure upvalues: (sb, key, kind, name, owner).
int fn_bindable_wait(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    if (!sb) { lua_pushnil(L); return 1; }
    const char* key_ptr = lua_tostring(L, lua_upvalueindex(2));
    const std::string key = key_ptr ? key_ptr : std::string();
    const int owner = static_cast<int>(lua_tointeger(L, lua_upvalueindex(5)));
    if (!check_object_cap(L, sb, "call_scripts")) return 0;
    auto dit = sb->bindable_destroyed.find(owner);
    if (dit != sb->bindable_destroyed.end() && dit->second) {
        luaL_error(L, "BindableEvent has been destroyed");
        return 0;
    }
    const int entry_id = scheduler_current_entry(L);
    if (entry_id == 0) {
        luaL_error(L, "Wait can only be called from a script coroutine");
        return 0;
    }
    double timeout = 1e30;
    if (lua_gettop(L) >= 2 && !lua_isnil(L, 2)) {
        if (lua_type(L, 2) != LUA_TNUMBER) {
            luaL_error(L, "Wait: timeout must be a finite non-negative number");
            return 0;
        }
        timeout = static_cast<double>(lua_tonumber(L, 2));
        if (!std::isfinite(timeout) || timeout < 0.0) {
            luaL_error(L, "Wait: timeout must be a finite non-negative number");
            return 0;
        }
    }
    if (!lua_isyieldable(L)) {
        luaL_error(L, "Wait cannot yield here (called across a C-call boundary)");
        return 0;
    }
    if (sb->total_signal_entries() >= sb->max_signal_listeners) {
        luaL_error(L, "ERR_LIMIT_LISTENER signal listener limit reached (%d)",
                   static_cast<int>(sb->max_signal_listeners));
        return 0;
    }
    add_signal_waiter(sb, key, entry_id);
    lua_newtable(L);
    lua_pushboolean(L, 1);
    lua_setfield(L, -2, "__signal_wait");
    lua_pushnumber(L, timeout);
    lua_setfield(L, -2, "timeout");
    return lua_yield(L, 1);
}

int fn_bindable_event_fire(lua_State* L);
int fn_bindable_destroy(lua_State* L);

int fn_bindable_event_index(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    const int id = static_cast<int>(lua_tointeger(L, lua_upvalueindex(2)));
    if (!sb || lua_type(L, 2) != LUA_TSTRING) { lua_pushnil(L); return 1; }
    const std::string field = lua_tostring(L, 2);
    const std::string key = "bind:" + std::to_string(id);
    if (field == "Connect" || field == "Once") {
        lua_pushlightuserdata(L, sb);
        lua_pushlstring(L, key.data(), key.size());
        lua_pushliteral(L, "bindable");
        lua_pushlstring(L, "Event", 5);
        lua_pushinteger(L, static_cast<lua_Integer>(id));
        lua_pushboolean(L, field == "Once" ? 1 : 0);
        lua_pushcclosure(L, fn_bindable_connect, "Connect", 6);
        return 1;
    }
    if (field == "Wait") {
        lua_pushlightuserdata(L, sb);
        lua_pushlstring(L, key.data(), key.size());
        lua_pushliteral(L, "bindable");
        lua_pushlstring(L, "Event", 5);
        lua_pushinteger(L, static_cast<lua_Integer>(id));
        lua_pushcclosure(L, fn_bindable_wait, "Wait", 5);
        return 1;
    }
    if (field == "Fire") {
        lua_pushlightuserdata(L, sb);
        lua_pushinteger(L, static_cast<lua_Integer>(id));
        lua_pushcclosure(L, fn_bindable_event_fire, "Fire", 2);
        return 1;
    }
    if (field == "Event") {
        push_signal_handle(L, sb, key, "bindable", "Event", id);
        return 1;
    }
    if (field == "ClassName") { lua_pushliteral(L, "BindableEvent"); return 1; }
    if (field == "Destroy") {
        lua_pushlightuserdata(L, sb);
        lua_pushinteger(L, static_cast<lua_Integer>(id));
        lua_pushcclosure(L, fn_bindable_destroy, "Destroy", 2);
        return 1;
    }
    lua_pushnil(L);
    return 1;
}

int fn_bindable_event_tostring(lua_State* L) { (void)L; lua_pushliteral(L, "BindableEvent"); return 1; }

int fn_bindable_event_fire(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    const int id = static_cast<int>(lua_tointeger(L, lua_upvalueindex(2)));
    if (!sb) return 0;
    auto dit = sb->bindable_destroyed.find(id);
    if (dit != sb->bindable_destroyed.end() && dit->second) {
        luaL_error(L, "BindableEvent has been destroyed");
        return 0;
    }
    if (!check_object_cap(L, sb, "call_scripts")) return 0;
    const int nargc = lua_gettop(L) - 1; // args start at stack slot 2 (slot 1 is self)
    if (nargc > 8) {
        luaL_error(L, "BindableEvent:Fire: too many arguments (max 8)");
        return 0;
    }
    signal_fire(L, sb, "bind:" + std::to_string(id), "bindable " + std::to_string(id), 2, nargc);
    return 0;
}

int fn_bindable_destroy(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    const int id = static_cast<int>(lua_tointeger(L, lua_upvalueindex(2)));
    if (!sb) return 0;
    sb->bindable_destroyed[id] = true;
    clear_signal_listeners(L, sb, "bind:" + std::to_string(id));
    return 0;
}

int fn_bindable_invoke(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    const int id = static_cast<int>(lua_tointeger(L, lua_upvalueindex(2)));
    if (!sb) return 0;
    if (sb->bindable_destroyed[id]) {
        luaL_error(L, "BindableFunction has been destroyed");
        return 0;
    }
    if (!check_object_cap(L, sb, "call_scripts")) return 0;
    // BindableFunction:Invoke(...) -> OnInvoke(...)
    lua_getfield(L, 1, "OnInvoke");
    if (!lua_isfunction(L, -1)) {
        lua_pop(L, 1);
        luaL_error(L, "BindableFunction: OnInvoke callback is not set");
        return 0;
    }
    const int nargs = lua_gettop(L) - 2; // args 2..top; OnInvoke is on top
    // Stack: self, args..., fn. Reorder to call fn(args...).
    lua_insert(L, 2);
    const int status = lua_pcall(L, nargs, LUA_MULTRET, 0);
    if (status != LUA_OK) {
        const char* msg = lua_tostring(L, -1);
        const std::string perr = msg ? msg : "unknown Luau error";
        lua_pop(L, 1);
        luaL_error(L, "BindableFunction: %s", perr.c_str());
        return 0;
    }
    // Stack: self, results...; drop self so the results become our returns.
    lua_remove(L, 1);
    return lua_gettop(L);
}

int fn_bindable_function_index(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    const int id = static_cast<int>(lua_tointeger(L, lua_upvalueindex(2)));
    if (!sb || lua_type(L, 2) != LUA_TSTRING) { lua_pushnil(L); return 1; }
    const std::string field = lua_tostring(L, 2);
    if (field == "Invoke") {
        lua_pushlightuserdata(L, sb);
        lua_pushinteger(L, static_cast<lua_Integer>(id));
        lua_pushcclosure(L, fn_bindable_invoke, "Invoke", 2);
        return 1;
    }
    if (field == "ClassName") { lua_pushliteral(L, "BindableFunction"); return 1; }
    if (field == "Destroy") {
        lua_pushlightuserdata(L, sb);
        lua_pushinteger(L, static_cast<lua_Integer>(id));
        lua_pushcclosure(L, fn_bindable_destroy, "Destroy", 2);
        return 1;
    }
    lua_pushnil(L);
    return 1;
}

int fn_bindable_function_tostring(lua_State* L) { (void)L; lua_pushliteral(L, "BindableFunction"); return 1; }

void push_bindable_event(lua_State* L, LuauSandbox* sb, int id) {
    lua_newtable(L);
    lua_pushliteral(L, "BindableEvent");
    lua_setfield(L, -2, "Name");
    lua_newtable(L);
    lua_pushlightuserdata(L, sb);
    lua_pushinteger(L, static_cast<lua_Integer>(id));
    lua_pushcclosure(L, fn_bindable_event_index, "__index", 2);
    lua_setfield(L, -2, "__index");
    lua_pushcfunction(L, fn_bindable_event_tostring, "__tostring");
    lua_setfield(L, -2, "__tostring");
    lua_setmetatable(L, -2);
}

void push_bindable_function(lua_State* L, LuauSandbox* sb, int id) {
    lua_newtable(L);
    lua_pushliteral(L, "BindableFunction");
    lua_setfield(L, -2, "Name");
    lua_newtable(L);
    lua_pushlightuserdata(L, sb);
    lua_pushinteger(L, static_cast<lua_Integer>(id));
    lua_pushcclosure(L, fn_bindable_function_index, "__index", 2);
    lua_setfield(L, -2, "__index");
    lua_pushcfunction(L, fn_bindable_function_tostring, "__tostring");
    lua_setfield(L, -2, "__tostring");
    lua_setmetatable(L, -2);
}

// Returns true when class_name was a GUI class (value pushed or error raised).
bool fn_gui_instance_new(lua_State* L, LuauSandbox* sb, const std::string& class_name);

int fn_instance_new(lua_State* L) {
    auto* sb = sandbox_of(L);
    if (!sb) { lua_pushnil(L); return 1; }
    const char* cls = luaL_checkstring(L, 1);
    const std::string class_name = cls ? cls : "";
    if (fn_gui_instance_new(L, sb, class_name)) return 1;
    if (class_name == "BindableEvent") {
        const int id = sb->next_instance_id++;
        sb->bindable_destroyed[id] = false;
        push_bindable_event(L, sb, id);
        return 1;
    }
    if (class_name == "BindableFunction") {
        const int id = sb->next_instance_id++;
        sb->bindable_destroyed[id] = false;
        push_bindable_function(L, sb, id);
        return 1;
    }
    luaL_error(L, "Instance.new: unsupported class '%s' (M1 supports BindableEvent, BindableFunction; use CreateChild for scene objects)", class_name.c_str());
    return 0;
}

bool is_game_service_permitted(const LuauSandbox* sb, const std::string& canon) {
    if (!sb) return false;
    if (canon == "Workspace" || canon == "Lighting" || canon == "ReplicatedStorage" ||
        canon == "ServerStorage" || canon == "ServerScriptStorage" || canon == "Players" ||
        canon == "StarterGui" || canon == "StarterPlayer" || canon == "PlayerGui") return true;
    return !sb->player_service.empty() && canon == sb->player_service;
}

void push_tween_service(lua_State* L, LuauSandbox* sb);

int fn_game_getservice(lua_State* L) {
    auto* sb = sandbox_of(L);
    if (!sb) { lua_pushnil(L); return 1; }
    if (lua_type(L, 2) != LUA_TSTRING) {
        luaL_error(L, "GetService: unknown or unavailable service '%s'", luaL_typename(L, 2));
        return 0;
    }
    const std::string requested = lua_tostring(L, 2);
    if (requested == "TweenService") {
        push_tween_service(L, sb);
        return 1;
    }
    std::string canon;
    if (requested == "PlayerSpace") canon = sb->player_service;
    else canon = crumblt::ecs::canonical_service_name(requested);
    if (!is_game_service_permitted(sb, canon) || !sb->service_visible(canon) || canon.empty()) {
        luaL_error(L, "GetService: unknown or unavailable service '%s'", requested.c_str());
        return 0;
    }
    push_node(L, sb, true, canon, 0);
    return 1;
}

int fn_game_index(lua_State* L) {
    auto* sb = sandbox_of(L);
    if (!sb || lua_type(L, 2) != LUA_TSTRING) { lua_pushnil(L); return 1; }
    const std::string field = lua_tostring(L, 2);
    if (field == "GetService") {
        lua_pushlightuserdata(L, sb);
        lua_pushcclosure(L, fn_game_getservice, "GetService", 1);
        return 1;
    }
    lua_pushnil(L);
    return 1;
}

void push_game(lua_State* L, LuauSandbox* sb) {
    lua_newtable(L);
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn_game_getservice, "GetService", 1);
    lua_setfield(L, -2, "GetService");
    lua_newtable(L);
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn_game_index, "__index", 1);
    lua_setfield(L, -2, "__index");
    lua_setmetatable(L, -2);
}

void push_tween_service(lua_State* L, LuauSandbox* sb) {
    // One shared service table per sandbox so global TweenService,
    // services.TweenService and game:GetService("TweenService") compare equal.
    const std::string cache_key = "svc:TweenService";
    if (sb) {
        auto cached = sb->node_refs.find(cache_key);
        if (cached != sb->node_refs.end()) { lua_getref(L, cached->second); return; }
    }
    lua_newtable(L);
    lua_pushboolean(L, 1);
    lua_setfield(L, -2, "__crumblt_tween_service");
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn_tween_create, "Create", 1);
    lua_setfield(L, -2, "Create");
    if (sb) {
        const int ref = lua_ref(L, -1);
        lua_pop(L, 1);
        sb->node_refs[cache_key] = ref;
        lua_getref(L, ref);
    }
}

// ---- M2 remotes: node helpers, payload marshalling, RPC methods -----------

bool node_remote_class(const LuauSandbox* sb, uint32_t id, std::string& cls) {
    const auto* reg = sb ? sb->host_ctx.registry : nullptr;
    if (!reg) return false;
    const auto e = node_entity(sb, id);
    if (e == entt::null) return false;
    const auto* tag = reg->try_get<crumblt::ecs::ClassTag>(e);
    if (!tag) return false;
    if (tag->name == "RemoteEvent" || tag->name == "RemoteFunction") {
        cls = tag->name;
        return true;
    }
    return false;
}

bool node_remote_info(const LuauSandbox* sb, const NodeInfo& node, std::string& cls, std::string& name) {
    if (!sb || node.is_service || node.is_events) return false;
    if (!node_remote_class(sb, node.id, cls)) return false;
    const auto* reg = sb->host_ctx.registry;
    const auto e = node_entity(sb, node.id);
    if (!reg || e == entt::null) return false;
    name = entity_name_str(*reg, e);
    return !name.empty();
}

bool find_remote_entity(const LuauSandbox* sb, const std::string& name, const std::string& want_cls,
                        uint32_t& out_id) {
    out_id = 0;
    const auto* reg = sb ? sb->host_ctx.registry : nullptr;
    if (!reg) return false;
    std::vector<uint32_t> ids;
    if (sb->host_ctx.id_to_entity) {
        ids.reserve(sb->host_ctx.id_to_entity->size());
        for (const auto& kv : *sb->host_ctx.id_to_entity) ids.push_back(kv.first);
    }
    std::sort(ids.begin(), ids.end());
    for (uint32_t id : ids) {
        const auto e = node_entity(sb, id);
        if (e == entt::null) continue;
        const auto* tag = reg->try_get<crumblt::ecs::ClassTag>(e);
        if (!tag || tag->name != want_cls) continue;
        if (entity_name_str(*reg, e) == name) { out_id = id; return true; }
    }
    return false;
}

bool remote_value_from_lua(lua_State* L, int idx, ScriptValue& out, int depth, std::string& error) {
    const int t = lua_type(L, idx);
    if (t == LUA_TNIL) { out = ScriptValue::make_nil(); return true; }
    if (t == LUA_TBOOLEAN) { out = ScriptValue::make_bool(lua_toboolean(L, idx) != 0); return true; }
    if (t == LUA_TNUMBER) {
        const double n = static_cast<double>(lua_tonumber(L, idx));
        if (!std::isfinite(n)) { error = "ERR_SERIALIZE non-finite number in payload"; return false; }
        out = ScriptValue::make_number(n);
        return true;
    }
    if (t == LUA_TSTRING) {
        size_t len = 0;
        const char* s = lua_tolstring(L, idx, &len);
        if (len > 65536) { error = "ERR_SERIALIZE payload string exceeds byte limit"; return false; }
        out = ScriptValue::make_string(std::string(s ? s : "", len));
        return true;
    }
    if (t == LUA_TTABLE) {
        if (depth >= 8) { error = "ERR_SERIALIZE payload nesting exceeds depth limit"; return false; }
        out = ScriptValue::make_table();
        const int abs = idx < 0 ? lua_gettop(L) + idx + 1 : idx;
        lua_pushnil(L);
        int count = 0;
        while (lua_next(L, abs) != 0) {
            const int kt = lua_type(L, -2);
            if (kt == LUA_TSTRING || kt == LUA_TNUMBER) {
                const char* ks = lua_tostring(L, -2);
                const std::string key = ks ? ks : "";
                if (!key.empty() && key.rfind("__", 0) != 0) {
                    if (++count > 256) { error = "ERR_SERIALIZE payload table exceeds entry limit"; return false; }
                    ScriptValue child;
                    if (!remote_value_from_lua(L, -1, child, depth + 1, error)) return false;
                    out.fields[key] = std::move(child);
                }
            } else {
                error = "ERR_SERIALIZE payload table keys must be strings or numbers";
                return false;
            }
            lua_pop(L, 1);
        }
        return true;
    }
    error = "ERR_SERIALIZE unsupported payload type";
    return false;
}

bool lua_payload_to_json(lua_State* L, int idx, std::string& out_json, std::string& error) {
    out_json = "null";
    if (idx < 1 || idx > lua_gettop(L) || lua_type(L, idx) == LUA_TNIL) return true;
    ScriptValue v;
    if (!remote_value_from_lua(L, idx, v, 0, error)) return false;
    out_json = script_value_to_json(v);
    return true;
}

bool read_reliable_arg(lua_State* L, int idx, bool& out, std::string& error) {
    out = true;
    if (idx < 1 || idx > lua_gettop(L) || lua_type(L, idx) == LUA_TNIL) return true;
    if (lua_type(L, idx) != LUA_TBOOLEAN) {
        error = "ERR_INVALID_ARG reliable flag must be a boolean";
        return false;
    }
    out = lua_toboolean(L, idx) != 0;
    return true;
}

bool read_player_arg(lua_State* L, int idx, uint32_t& out) {
    out = 0;
    if (idx < 1 || idx > lua_gettop(L)) return false;
    if (lua_type(L, idx) == LUA_TNUMBER) {
        const double n = static_cast<double>(lua_tonumber(L, idx));
        if (!std::isfinite(n) || n <= 0.0 || n > 9007199254740992.0 || std::floor(n) != n) return false;
        out = static_cast<uint32_t>(n);
        return true;
    }
    NodeInfo pn;
    if (read_node(L, idx, pn) && !pn.is_service && !pn.is_events && pn.id != 0) {
        out = pn.id;
        return true;
    }
    return false;
}

bool is_node_method(const char* key) {
    static const char* const methods[] = {
        "FindFirstChild", "GetChildren", "GetDescendants", "IsA",
        "GetFullName", "GetAttribute", "SetAttribute", "GetComponent",
        "CreateChild", "Destroy", "Fire", "Raycast", "WaitForChild",
        "FireServer", "InvokeServer", "FireClient", "FireAllClients",
        "FireClientsInRadius", "InvokeClient",
        "PlayAnimation", "StopAnimation", "QueueAnimation", "SetLocomotionClip",
        "GetJointPosition", "GetJointNames", "GetClips", "HasClip"
    };
    for (const char* m : methods) if (std::strcmp(key, m) == 0) return true;
    return false;
}

bool luau_is_client_context(const LuauSandbox* sb) {
    return sb && ascii_lower(sb->host_ctx.script_context) == "client";
}

bool luau_avatar_can_control(const LuauSandbox* sb, uint32_t entity_id, entt::entity e) {
    if (!sb) return false;
    if (!luau_is_client_context(sb)) return true;
    if (entity_id == sb->host_ctx.local_user_entity_id) return true;
    // M4 client authority: only the local avatar or entities owned by this
    // script instance; plain/remote avatars (no UgcOwner) are server-authoritative.
    const auto* reg = sb->host_ctx.registry;
    const auto* owner = reg ? reg->try_get<crumblt::ecs::UgcOwner>(e) : nullptr;
    if (!owner) return false;
    if (owner->script_id != sb->host_ctx.script_id) return false;
    if (owner->instance_generation != sb->host_ctx.instance_generation && !sb->host_ctx.persist_across_reload) return false;
    return true;
}

bool luau_table_get_number(lua_State* L, int idx, const char* key, double& out) {
    lua_getfield(L, idx, key);
    const bool present = lua_isnumber(L, -1) != 0;
    if (present) out = static_cast<double>(lua_tonumber(L, -1));
    lua_pop(L, 1);
    return present;
}

bool luau_avatar_opts(lua_State* L, int idx, float& speed, bool& loop, float& fade) {
    speed = 1.0f; loop = true; fade = 0.15f;
    if (lua_isnoneornil(L, idx)) return true;
    if (!lua_istable(L, idx)) return false;
    double v = 0.0;
    if (luau_table_get_number(L, idx, "speed", v)) {
        if (!std::isfinite(v) || v < 0.0 || v > 100.0) return false;
        speed = static_cast<float>(v);
    }
    if (luau_table_get_number(L, idx, "fade", v)) {
        if (!std::isfinite(v) || v < 0.0 || v > 10.0) return false;
        fade = static_cast<float>(v);
    }
    if (luau_table_get_number(L, idx, "crossfade", v)) {
        if (!std::isfinite(v) || v < 0.0 || v > 10.0) return false;
        fade = static_cast<float>(v);
    }
    lua_getfield(L, idx, "loop");
    if (lua_isboolean(L, -1)) loop = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    return true;
}

int luau_avatar_resolve_clip(const crumblt::ecs::AvatarAppearance& ap, const std::string& clip,
                             std::string& canonical, std::string& err_out) {
    const crumblt::avatar::SkinnedModelData* model = crumblt::avatar::script_avatar_model(ap.model_asset, ap.model_hash, &err_out);
    if (!model) return -1;
    const int idx = crumblt::avatar::script_avatar_resolve_clip(*model, clip);
    if (idx < 0) {
        err_out = "missing clip '" + clip + "'";
        return -1;
    }
    if (static_cast<size_t>(idx) < model->clips.size()) canonical = model->clips[static_cast<size_t>(idx)].name;
    return idx;
}

void luau_push_string_array(lua_State* L, const std::vector<std::string>& values) {
    lua_newtable(L);
    const int out = lua_gettop(L);
    lua_Integer i = 1;
    for (const auto& s : values) {
        lua_pushlstring(L, s.data(), s.size());
        lua_rawseti(L, out, i++);
    }
}

int luau_avatar_node_method(lua_State* L, LuauSandbox* sb, const NodeInfo& node, const std::string& method) {
    if (node.is_service || node.is_events) {
        luaL_error(L, "%s: only avatar entities support this method", method.c_str());
        return 0;
    }
    auto* reg = sb->host_ctx.registry;
    const auto e = node_entity(sb, node.id);
    if (!reg || e == entt::null) {
        luaL_error(L, "%s: node no longer exists", method.c_str());
        return 0;
    }
    const auto* ap = reg->try_get<crumblt::ecs::AvatarAppearance>(e);
    if (!ap) {
        luaL_error(L, "%s: node has no AvatarAppearance (not an animated avatar)", method.c_str());
        return 0;
    }

    if (method == "GetClips" || method == "HasClip" || method == "GetJointNames" ||
        method == "GetJointPosition") {
        if (!check_object_cap(L, sb, "avatar_read")) return 0;
        if (method == "GetClips") {
            luau_push_string_array(L, crumblt::avatar::script_avatar_clips(ap->model_asset, ap->model_hash));
            return 1;
        }
        if (method == "GetJointNames") {
            luau_push_string_array(L, crumblt::avatar::script_avatar_joint_names(ap->model_asset, ap->model_hash));
            return 1;
        }
        if (method == "HasClip") {
            bool has = false;
            if (lua_type(L, 2) == LUA_TSTRING) {
                const crumblt::avatar::SkinnedModelData* model =
                    crumblt::avatar::script_avatar_model(ap->model_asset, ap->model_hash, nullptr);
                if (model) has = crumblt::avatar::script_avatar_resolve_clip(*model, lua_tostring(L, 2)) >= 0;
            }
            lua_pushboolean(L, has ? 1 : 0);
            return 1;
        }
        // GetJointPosition(name) -> Vector3 | nil
        if (lua_type(L, 2) != LUA_TSTRING) { lua_pushnil(L); return 1; }
        crumblt::math::Vec3 world;
        if (!crumblt::avatar::script_avatar_joint_position(*reg, e, lua_tostring(L, 2), world)) {
            lua_pushnil(L);
            return 1;
        }
        push_vec3(L, world);
        return 1;
    }

    if (!check_object_cap(L, sb, "avatar_animate")) return 0;
    if (!luau_avatar_can_control(sb, node.id, e)) {
        luaL_error(L, "ERR_OWNERSHIP %s: client scripts may only animate the local avatar or owned entities", method.c_str());
        return 0;
    }
    if (!sb->host_ctx.avatar_rate_allow(node.id)) {
        sb->host_ctx.emit_log(1, "avatar animation rate limited (10 calls/s)");
        lua_pushboolean(L, 0);
        return 1;
    }

    if (method == "SetLocomotionClip") {
        if (lua_type(L, 2) != LUA_TSTRING || (lua_gettop(L) >= 3 && lua_type(L, 3) != LUA_TSTRING)) {
            luaL_error(L, "SetLocomotionClip(state, clipName): expected strings");
            return 0;
        }
        crumblt::avatar::LocomotionState state;
        if (!crumblt::avatar::parse_locomotion_state(lua_tostring(L, 2), state)) {
            luaL_error(L, "SetLocomotionClip: unknown state '%s' (Idle/Walk/Run/Jump/Fall)", lua_tostring(L, 2));
            return 0;
        }
        const std::string clip = lua_gettop(L) >= 3 ? lua_tostring(L, 3) : std::string();
        std::string canonical;
        if (!clip.empty()) {
            std::string err;
            if (luau_avatar_resolve_clip(*ap, clip, canonical, err) < 0) {
                sb->host_ctx.emit_log(2, "avatar animation: " + err);
                lua_pushboolean(L, 0);
                return 1;
            }
        }
        auto* an = reg->try_get<crumblt::ecs::AvatarAnimator>(e);
        if (!an) an = &reg->emplace<crumblt::ecs::AvatarAnimator>(e, crumblt::avatar::default_avatar_animator());
        an->locomotion_clips[static_cast<size_t>(state)] = canonical;
        an->playback_authority = luau_is_client_context(sb) ? 1 : 0;
        lua_pushboolean(L, 1);
        return 1;
    }

    if (method == "StopAnimation") {
        float speed = 1.0f, fade = 0.15f;
        bool loop = true;
        if (!luau_avatar_opts(L, 2, speed, loop, fade)) {
            luaL_error(L, "StopAnimation: expected optional number fade");
            return 0;
        }
        if (lua_type(L, 2) == LUA_TNUMBER) {
            const double d = static_cast<double>(lua_tonumber(L, 2));
            if (std::isfinite(d) && d >= 0.0 && d <= 10.0) fade = static_cast<float>(d);
        }
        auto* an = reg->try_get<crumblt::ecs::AvatarAnimator>(e);
        if (an) {
            an->current_clip.clear();
            an->clip_start_tick = sb->host_ctx.current_tick;
            an->crossfade_time = fade;
            an->paused = false;
            an->playback_authority = luau_is_client_context(sb) ? 1 : 0;
        }
        lua_pushboolean(L, 1);
        return 1;
    }

    const bool is_queue = (method == "QueueAnimation");
    if (lua_type(L, 2) != LUA_TSTRING) {
        luaL_error(L, "%s: clip name must be a string", method.c_str());
        return 0;
    }
    const std::string clip = lua_tostring(L, 2);
    if (clip.empty() || clip.size() > 128) {
        luaL_error(L, "%s: clip name must be 1..128 bytes", method.c_str());
        return 0;
    }
    float speed = 1.0f, fade = 0.15f;
    bool loop = true;
    if (!luau_avatar_opts(L, 3, speed, loop, fade)) {
        luaL_error(L, "%s: options must be {speed?, loop?, fade?} within range", method.c_str());
        return 0;
    }
    std::string canonical, err;
    if (luau_avatar_resolve_clip(*ap, clip, canonical, err) < 0) {
        sb->host_ctx.emit_log(2, "avatar animation: " + err + " (keeping current animation)");
        lua_pushboolean(L, 0);
        return 1;
    }
    auto* an = reg->try_get<crumblt::ecs::AvatarAnimator>(e);
    if (!an) an = &reg->emplace<crumblt::ecs::AvatarAnimator>(e, crumblt::avatar::default_avatar_animator());
    if (is_queue) {
        an->one_shot_clip = canonical;
        an->one_shot_speed = speed;
        an->one_shot_start_tick = sb->host_ctx.current_tick;
        an->one_shot_seq = an->one_shot_seq + 1u;
        if (an->one_shot_seq == 0) an->one_shot_seq = 1;
        an->queued_one_shot = canonical;
    } else {
        an->current_clip = canonical;
        an->loop = loop;
        an->speed = speed;
        an->paused = false;
        an->crossfade_time = fade;
        an->clip_start_tick = sb->host_ctx.current_tick;
    }
    an->playback_authority = luau_is_client_context(sb) ? 1 : 0;
    lua_pushboolean(L, 1);
    return 1;
}

int luau_avatar_component_newindex(lua_State* L, LuauSandbox* sb, const CompRef& ref,
                                   entt::entity e, crumblt::Registry* reg, const std::string& key) {
    const bool is_appearance = (ref.comp == "AvatarAppearance");
    if (!check_object_cap(L, sb, is_appearance ? "avatar_write" : "avatar_animate")) return 0;
    if (!luau_avatar_can_control(sb, ref.owner_id, e)) {
        luaL_error(L, "ERR_OWNERSHIP: client scripts may only change the local avatar or owned entities");
        return 0;
    }
    const bool client = luau_is_client_context(sb);
    if (!sb->host_ctx.avatar_rate_allow(ref.owner_id)) {
        luaL_error(L, "ERR_RATE_LIMIT avatar update rate limited (10/s)");
        return 0;
    }
    if (is_appearance) {
        auto* ap = reg->try_get<crumblt::ecs::AvatarAppearance>(e);
        if (!ap) { luaL_error(L, "entity has no AvatarAppearance"); return 0; }
        if (key == "ModelAsset" || key == "model_asset" || key == "Model") {
            if (lua_type(L, 3) != LUA_TSTRING) { luaL_error(L, "AvatarAppearance.ModelAsset must be a string"); return 0; }
            const std::string path = lua_tostring(L, 3);
            if (path.size() > 1024) { luaL_error(L, "AvatarAppearance.ModelAsset too long"); return 0; }
            if (path.empty()) {
                ap->model_asset.clear();
                ap->model_hash.clear();
                return 0;
            }
            std::string err;
            const crumblt::avatar::SkinnedModelData* model = crumblt::avatar::script_avatar_model(path, std::string(), &err);
            if (!model) {
                sb->host_ctx.emit_log(2, "avatar appearance: " + err);
                luaL_error(L, "invalid avatar model asset: %s", err.c_str());
                return 0;
            }
            ap->model_asset = path;
            ap->model_hash = model->source_hash;
            return 0;
        }
        if (key == "ModelHash" || key == "model_hash") {
            if (lua_type(L, 3) != LUA_TSTRING) { luaL_error(L, "AvatarAppearance.ModelHash must be a string"); return 0; }
            const std::string hash = lua_tostring(L, 3);
            if (hash.size() > 128) { luaL_error(L, "AvatarAppearance.ModelHash too long"); return 0; }
            if (!hash.empty()) {
                std::string err;
                if (!crumblt::avatar::script_avatar_model(ap->model_asset, hash, &err)) {
                    sb->host_ctx.emit_log(2, "avatar appearance: " + err);
                    luaL_error(L, "AvatarAppearance.ModelHash does not match the model asset");
                    return 0;
                }
            }
            ap->model_hash = hash;
            return 0;
        }
        if (key == "Scale" || key == "scale") {
            if (lua_type(L, 3) != LUA_TNUMBER) { luaL_error(L, "AvatarAppearance.Scale must be a number"); return 0; }
            const double v = static_cast<double>(lua_tonumber(L, 3));
            if (!std::isfinite(v) || v < 0.01 || v > 100.0) { luaL_error(L, "AvatarAppearance.Scale out of range (0.01..100)"); return 0; }
            ap->scale = static_cast<float>(v);
            return 0;
        }
        if (key == "Height" || key == "height") {
            if (lua_type(L, 3) != LUA_TNUMBER) { luaL_error(L, "AvatarAppearance.Height must be a number"); return 0; }
            const double v = static_cast<double>(lua_tonumber(L, 3));
            if (!std::isfinite(v) || v < 0.05 || v > 100.0) { luaL_error(L, "AvatarAppearance.Height out of range (0.05..100)"); return 0; }
            ap->height = static_cast<float>(v);
            return 0;
        }
        auto read_color = [&](crumblt::math::Vec3& out) -> bool {
            if (!read_color_table(L, 3, out)) return false;
            auto clampc = [](float c) { return std::max(-8.0f, std::min(8.0f, c)); };
            out.x = clampc(out.x); out.y = clampc(out.y); out.z = clampc(out.z);
            return true;
        };
        if (key == "Tint" || key == "tint") {
            if (!read_color(ap->tint)) { luaL_error(L, "AvatarAppearance.Tint must be {r,g,b}"); return 0; }
            return 0;
        }
        if (key == "BodyColor" || key == "body_color") {
            if (!read_color(ap->body_color)) { luaL_error(L, "AvatarAppearance.BodyColor must be {r,g,b}"); return 0; }
            return 0;
        }
        if (key == "ShirtColor" || key == "shirt_color") {
            if (!read_color(ap->shirt_color)) { luaL_error(L, "AvatarAppearance.ShirtColor must be {r,g,b}"); return 0; }
            return 0;
        }
        if (key == "PantsColor" || key == "pants_color") {
            if (!read_color(ap->pants_color)) { luaL_error(L, "AvatarAppearance.PantsColor must be {r,g,b}"); return 0; }
            return 0;
        }
        luaL_error(L, "unknown AvatarAppearance field '%s'", key.c_str());
        return 0;
    }

    // AvatarAnimator
    auto* an = reg->try_get<crumblt::ecs::AvatarAnimator>(e);
    const auto* ap = reg->try_get<crumblt::ecs::AvatarAppearance>(e);
    if (!an) {
        if (!ap) { luaL_error(L, "entity has no AvatarAnimator"); return 0; }
        an = &reg->emplace<crumblt::ecs::AvatarAnimator>(e, crumblt::avatar::default_avatar_animator());
    }
    const uint8_t auth = client ? 1 : 0;
    if (key == "CurrentClip" || key == "current_clip") {
        if (lua_type(L, 3) != LUA_TSTRING) { luaL_error(L, "AvatarAnimator.CurrentClip must be a string"); return 0; }
        const std::string clip = lua_tostring(L, 3);
        if (clip.empty()) {
            an->current_clip.clear();
            an->clip_start_tick = sb->host_ctx.current_tick;
            an->playback_authority = auth;
            return 0;
        }
        if (!ap) { luaL_error(L, "AvatarAnimator.CurrentClip requires AvatarAppearance"); return 0; }
        std::string canonical, err;
        if (luau_avatar_resolve_clip(*ap, clip, canonical, err) < 0) {
            sb->host_ctx.emit_log(2, "avatar animation: " + err + " (keeping current animation)");
            luaL_error(L, "AvatarAnimator.CurrentClip: %s", err.c_str());
            return 0;
        }
        an->current_clip = canonical;
        an->clip_start_tick = sb->host_ctx.current_tick;
        an->paused = false;
        an->playback_authority = auth;
        return 0;
    }
    if (key == "QueuedOneShot" || key == "queued_one_shot" || key == "OneShotClip" || key == "one_shot_clip") {
        if (lua_type(L, 3) != LUA_TSTRING) { luaL_error(L, "AvatarAnimator one-shot clip must be a string"); return 0; }
        const std::string clip = lua_tostring(L, 3);
        if (clip.empty()) {
            an->queued_one_shot.clear();
            an->one_shot_clip.clear();
            return 0;
        }
        if (!ap) { luaL_error(L, "AvatarAnimator one-shot requires AvatarAppearance"); return 0; }
        std::string canonical, err;
        if (luau_avatar_resolve_clip(*ap, clip, canonical, err) < 0) {
            sb->host_ctx.emit_log(2, "avatar animation: " + err + " (one-shot ignored)");
            luaL_error(L, "AvatarAnimator one-shot: %s", err.c_str());
            return 0;
        }
        an->queued_one_shot = canonical;
        an->one_shot_clip = canonical;
        an->one_shot_speed = 1.0f;
        an->one_shot_start_tick = sb->host_ctx.current_tick;
        an->one_shot_seq = an->one_shot_seq + 1u;
        if (an->one_shot_seq == 0) an->one_shot_seq = 1;
        an->playback_authority = auth;
        return 0;
    }
    if (key == "ClipTime" || key == "clip_time") {
        const double v = lua_type(L, 3) == LUA_TNUMBER ? static_cast<double>(lua_tonumber(L, 3)) : -1.0;
        if (!std::isfinite(v) || v < 0.0 || v > 1e9) { luaL_error(L, "AvatarAnimator.ClipTime out of range"); return 0; }
        an->clip_time = static_cast<float>(v);
        return 0;
    }
    if (key == "Speed" || key == "speed") {
        const double v = lua_type(L, 3) == LUA_TNUMBER ? static_cast<double>(lua_tonumber(L, 3)) : -1.0;
        if (!std::isfinite(v) || v < 0.0 || v > 100.0) { luaL_error(L, "AvatarAnimator.Speed out of range (0..100)"); return 0; }
        an->speed = static_cast<float>(v);
        return 0;
    }
    if (key == "Loop" || key == "loop") {
        if (lua_type(L, 3) != LUA_TBOOLEAN) { luaL_error(L, "AvatarAnimator.Loop must be a boolean"); return 0; }
        an->loop = lua_toboolean(L, 3) != 0;
        an->playback_authority = auth;
        return 0;
    }
    if (key == "Paused" || key == "paused") {
        if (lua_type(L, 3) != LUA_TBOOLEAN) { luaL_error(L, "AvatarAnimator.Paused must be a boolean"); return 0; }
        an->paused = lua_toboolean(L, 3) != 0;
        an->playback_authority = auth;
        return 0;
    }
    if (key == "CrossfadeTime" || key == "crossfade_time") {
        const double v = lua_type(L, 3) == LUA_TNUMBER ? static_cast<double>(lua_tonumber(L, 3)) : -1.0;
        if (!std::isfinite(v) || v < 0.0 || v > 10.0) { luaL_error(L, "AvatarAnimator.CrossfadeTime out of range (0..10)"); return 0; }
        an->crossfade_time = static_cast<float>(v);
        return 0;
    }
    if (key == "PlaybackAuthority" || key == "playback_authority") {
        if (lua_type(L, 3) != LUA_TNUMBER) { luaL_error(L, "AvatarAnimator.PlaybackAuthority must be 0 or 1"); return 0; }
        const double v = static_cast<double>(lua_tonumber(L, 3));
        if (!std::isfinite(v) || (v != 0.0 && v != 1.0)) { luaL_error(L, "AvatarAnimator.PlaybackAuthority must be 0 or 1"); return 0; }
        an->playback_authority = static_cast<uint8_t>(v);
        return 0;
    }
    if (key == "OneShotSpeed" || key == "one_shot_speed") {
        const double v = lua_type(L, 3) == LUA_TNUMBER ? static_cast<double>(lua_tonumber(L, 3)) : -1.0;
        if (!std::isfinite(v) || v < 0.0 || v > 100.0) { luaL_error(L, "AvatarAnimator.OneShotSpeed out of range (0..100)"); return 0; }
        an->one_shot_speed = static_cast<float>(v);
        return 0;
    }
    if (key == "LocomotionClips" || key == "locomotion_clips") {
        if (lua_type(L, 3) != LUA_TTABLE) { luaL_error(L, "AvatarAnimator.LocomotionClips must be an array of 5 strings"); return 0; }
        const int n = static_cast<int>(lua_objlen(L, 3));
        if (n != 5) { luaL_error(L, "AvatarAnimator.LocomotionClips must have 5 entries (Idle,Walk,Run,Jump,Fall)"); return 0; }
        std::array<std::string, 5> next{};
        for (int i = 0; i < 5; ++i) {
            lua_rawgeti(L, 3, i + 1);
            if (lua_type(L, -1) != LUA_TSTRING) { lua_pop(L, 1); luaL_error(L, "AvatarAnimator.LocomotionClips entries must be strings"); return 0; }
            const std::string clip = lua_tostring(L, -1);
            lua_pop(L, 1);
            if (clip.empty()) continue;
            if (!ap) { luaL_error(L, "AvatarAnimator.LocomotionClips requires AvatarAppearance"); return 0; }
            std::string canonical, err;
            if (luau_avatar_resolve_clip(*ap, clip, canonical, err) < 0) {
                sb->host_ctx.emit_log(2, "avatar animation: " + err);
                luaL_error(L, "AvatarAnimator.LocomotionClips[%d]: %s", i + 1, err.c_str());
                return 0;
            }
            next[static_cast<size_t>(i)] = canonical;
        }
        an->locomotion_clips = next;
        an->playback_authority = auth;
        return 0;
    }
    luaL_error(L, "unknown AvatarAnimator field '%s'", key.c_str());
    return 0;
}

void push_component_proxy(lua_State* L, LuauSandbox* sb, uint32_t owner_id, const char* comp) {
    lua_newtable(L);
    lua_pushinteger(L, static_cast<lua_Integer>(owner_id));
    lua_setfield(L, -2, "__crumblt_owner_id");
    lua_pushstring(L, comp);
    lua_setfield(L, -2, "__crumblt_component");
    lua_newtable(L);
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn_component_index, "__index", 1);
    lua_setfield(L, -2, "__index");
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn_component_newindex, "__newindex", 1);
    lua_setfield(L, -2, "__newindex");
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn_component_tostring, "__tostring", 1);
    lua_setfield(L, -2, "__tostring");
    lua_pushliteral(L, "CrumbltComponent");
    lua_setfield(L, -2, "__metatable");
    lua_setmetatable(L, -2);
}

bool table_get_number(lua_State* L, int idx, const char* key, double& out) {
    if (!lua_istable(L, idx)) return false;
    lua_getfield(L, idx, key);
    bool ok = false;
    if (lua_isnumber(L, -1)) { out = static_cast<double>(lua_tonumber(L, -1)); ok = std::isfinite(out); }
    lua_pop(L, 1);
    return ok;
}
bool table_get_bool(lua_State* L, int idx, const char* key, bool& out) {
    if (!lua_istable(L, idx)) return false;
    lua_getfield(L, idx, key);
    bool ok = lua_isboolean(L, -1);
    if (ok) out = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    return ok;
}
bool table_get_string(lua_State* L, int idx, const char* key, std::string& out) {
    if (!lua_istable(L, idx)) return false;
    lua_getfield(L, idx, key);
    bool ok = false;
    if (lua_type(L, -1) == LUA_TSTRING) { out = lua_tostring(L, -1); ok = true; }
    lua_pop(L, 1);
    return ok;
}
bool table_get_vec3(lua_State* L, int idx, const char* key, crumblt::math::Vec3& out) {
    if (!lua_istable(L, idx)) return false;
    lua_getfield(L, idx, key);
    const bool ok = read_vec3_table(L, -1, out);
    lua_pop(L, 1);
    return ok;
}
bool table_get_color(lua_State* L, int idx, const char* key, crumblt::math::Vec3& out) {
    if (!lua_istable(L, idx)) return false;
    lua_getfield(L, idx, key);
    const bool ok = read_color_table(L, -1, out);
    lua_pop(L, 1);
    return ok;
}

bool check_object_cap(lua_State* L, LuauSandbox* sb, const char* cap) {
    if (sb && sb->has_object_capability(cap)) return true;
    deny_object(L, sb, cap);
    return false;
}

bool entity_owned_strict(const LuauSandbox* sb, entt::entity e) {
    const auto* reg = sb ? sb->host_ctx.registry : nullptr;
    if (!reg || e == entt::null || !reg->valid(e)) return false;
    const auto* owner = reg->try_get<crumblt::ecs::UgcOwner>(e);
    if (sb->host_ctx.plugin_instance != nullptr) {
        // Studio plugins with studio_scene_write may destroy/edit scene
        // entities (which have no UgcOwner) as well as their own spawns.
        if (!owner) return true;
        return owner->script_id == sb->host_ctx.script_id &&
               owner->instance_generation == sb->host_ctx.instance_generation;
    }
    if (!owner) return false;
    if (owner->script_id != sb->host_ctx.script_id) return false;
    if (owner->instance_generation != sb->host_ctx.instance_generation &&
        !sb->host_ctx.persist_across_reload) return false;
    return true;
}

void push_attribute_value(lua_State* L, const crumblt::ecs::AttributeValue& v) {
    switch (v.type) {
        case crumblt::ecs::AttributeValue::Type::Number: lua_pushnumber(L, v.number); break;
        case crumblt::ecs::AttributeValue::Type::String: lua_pushlstring(L, v.text.data(), v.text.size()); break;
        case crumblt::ecs::AttributeValue::Type::Bool: lua_pushboolean(L, v.boolean ? 1 : 0); break;
        case crumblt::ecs::AttributeValue::Type::Vector3: push_vec3(L, v.vec); break;
    }
}

int fn_node_tostring(lua_State* L) {
    auto* sb = sandbox_of(L);
    NodeInfo node;
    if (!read_node(L, 1, node)) { lua_pushliteral(L, "CrumbltNode"); return 1; }
    std::string s;
    if (node.is_service) {
        s = node_display_service(sb, node.service);
    } else {
        s = node_full_name(sb, node);
        if (s.empty()) s = "Entity(" + std::to_string(node.id) + ")";
    }
    lua_pushlstring(L, s.data(), s.size());
    return 1;
}

int fn_node_index(lua_State* L) {
    auto* sb = sandbox_of(L);
    NodeInfo node;
    if (!sb || !read_node(L, 1, node)) { lua_pushnil(L); return 1; }
    if (lua_type(L, 2) != LUA_TSTRING) { lua_pushnil(L); return 1; }
    const std::string key = lua_tostring(L, 2);

    if (!node.is_service && !node.is_events && key == "PlayerGui" && sb->gui_host() &&
        sb->host_ctx.local_user_entity_id != 0 && node.id == sb->host_ctx.local_user_entity_id) {
        if (push_gui_player_gui(L, sb)) return 1;
        lua_pushnil(L);
        return 1;
    }
    if (is_node_method(key.c_str())) {
        lua_pushlightuserdata(L, sb);
        lua_pushlstring(L, key.data(), key.size());
        lua_pushcclosure(L, fn_node_method, key.c_str(), 2);
        return 1;
    }
    if (!node.is_service && !node.is_events) {
        std::string rcls;
        if (node_remote_class(sb, node.id, rcls)) {
            if (key == "OnServerEvent" || key == "OnClientEvent" ||
                key == "OnServerInvoke" || key == "OnClientInvoke") {
                if (!sb->has_object_capability("remotes")) return deny_object(L, sb, "remotes");
                if (rcls == "RemoteEvent") {
                    if (key == "OnServerEvent" || key == "OnClientEvent") {
                        const auto* reg = sb->host_ctx.registry;
                        const auto e = node_entity(sb, node.id);
                        const std::string rname = (reg && e != entt::null) ? entity_name_str(*reg, e) : std::string();
                        push_signal_handle(L, sb, "remote:" + std::to_string(node.id) + ":" + key,
                                           "remote", rname, static_cast<int>(node.id));
                        return 1;
                    }
                    lua_pushnil(L);
                    return 1;
                }
                if (key == "OnServerInvoke" || key == "OnClientInvoke") {
                    auto it = sb->remote_callbacks.find(std::to_string(node.id) + ":" + key);
                    if (it != sb->remote_callbacks.end() && it->second != 0) lua_getref(L, it->second);
                    else lua_pushnil(L);
                    return 1;
                }
                lua_pushnil(L);
                return 1;
            }
        }
    }
    if (!sb->has_object_capability("hierarchy_read")) {
        return deny_object(L, sb, "hierarchy_read");
    }

    if (node.is_events) {
        if (key == "Name" || key == "ClassName") {
            lua_pushliteral(L, "Events");
            return 1;
        }
        push_event_object(L, sb, key);
        return 1;
    }

    if (key == "ChildAdded" || key == "ChildRemoved" ||
        key == "DescendantAdded" || key == "DescendantRemoved") {
        push_signal_handle(L, sb, "node:" + node_key(node) + ":" + key, "node", key, 0);
        return 1;
    }

    if (node.is_service) {
        const std::string canon_svc = crumblt::ecs::canonical_service_name(node.service);
        if (canon_svc == "ReplicatedStorage" && key == "Events") {
            push_events_hub(L, sb);
            return 1;
        }
        if (canon_svc == "Players" && key == "LocalPlayer") {
            const uint32_t uid = sb->host_ctx.local_user_entity_id;
            if (uid != 0 && node_entity(sb, uid) != entt::null) {
                push_node(L, sb, false, "", uid);
            } else {
                lua_pushnil(L);
            }
            return 1;
        }
        if (key == "Name" || key == "ClassName") {
            const std::string display = node_display_service(sb, node.service);
            lua_pushlstring(L, display.data(), display.size());
            return 1;
        }
        NodeInfo found;
        if (find_child_by_name(sb, node, key, false, found)) {
            push_node(L, sb, false, "", found.id);
            return 1;
        }
        if (node.service == "ServerScriptStorage" &&
            push_synthetic_module_handle(L, sb, node.service, key)) {
            return 1;
        }
        lua_pushnil(L);
        return 1;
    }

    const auto* reg = sb->host_ctx.registry;
    const auto e = node_entity(sb, node.id);
    if (!reg || e == entt::null) { lua_pushnil(L); return 1; }

    if (key == "Name") {
        const std::string nm = entity_name_str(*reg, e);
        lua_pushlstring(L, nm.data(), nm.size());
        return 1;
    }
    if (key == "ClassName") {
        const std::string cn = node_class_name(sb, node.id);
        lua_pushlstring(L, cn.data(), cn.size());
        return 1;
    }
    if (const auto* sc = reg->try_get<crumblt::ecs::Script>(e)) {
        if (key == "Context") {
            lua_pushlstring(L, sc->script_context.data(), sc->script_context.size());
            return 1;
        }
        if (key == "Runtime") {
            lua_pushlstring(L, sc->runtime.data(), sc->runtime.size());
            return 1;
        }
    }
    if (const char* comp = normalize_component_name(key)) {
        if (entity_has_component(*reg, e, comp)) {
            push_component_proxy(L, sb, node.id, comp);
            return 1;
        }
    }
    // Top-level component field forwarding (node.Intensity = 20 on a Light).
    for (int ci = 1; ci <= 8; ++ci) {
        const char* comp = top_level_component_for(ci, key);
        if (!comp || !component_field_on_entity(L, sb, node.id, comp, key)) continue;
        push_component_proxy(L, sb, node.id, comp);
        lua_pushlstring(L, key.data(), key.size());
        lua_gettable(L, -2);
        lua_remove(L, -2);
        return 1;
    }
    NodeInfo found;
    if (find_child_by_name(sb, node, key, false, found)) {
        push_node(L, sb, false, "", found.id);
        return 1;
    }
    // Script-to-script direct access: exported globals of a Script node.
    if (const auto* sc = reg->try_get<crumblt::ecs::Script>(e)) {
        const bool is_module = sc->is_module || ascii_lower(sc->script_context) == "module";
        if (is_module) {
            if (!sb->has_object_capability("call_scripts")) return deny_object(L, sb, "call_scripts");
            if (!context_allows_direct(sb->caller_context, sb->bridge_server_instance, "Module", true)) {
                luaL_error(L, "context_denied: %s cannot call module", ascii_lower(sb->caller_context).c_str());
                return 0;
            }
            lua_pushcfunction(L, fn_require, "require");
            lua_pushvalue(L, 1);
            lua_call(L, 1, 1);
            lua_pushlstring(L, key.data(), key.size());
            lua_gettable(L, -2);
            lua_remove(L, -2);
            return 1;
        }
        if (!sb->has_object_capability("call_scripts")) return deny_object(L, sb, "call_scripts");
        ScriptPeer peer;
        if (!bridge_find_peer(sb, node.id, peer)) { lua_pushnil(L); return 1; }
        if (!bridge_direct_allowed(sb, node.id, peer)) {
            luaL_error(L, "%s", context_denied_message(sb, peer, "call").c_str());
            return 0;
        }
        ScriptValue value;
        bool found_export = false, is_function = false;
        read_export(peer.sandbox, key, value, found_export, is_function);
        if (!found_export) { lua_pushnil(L); return 1; }
        if (is_function) push_export_call(L, sb, node.id, key);
        else push_value(L, value);
        return 1;
    }
    lua_pushnil(L);
    return 1;
}

int fn_node_newindex(lua_State* L) {
    auto* sb = sandbox_of(L);
    NodeInfo node;
    if (!sb || !read_node(L, 1, node)) {
        luaL_error(L, "node properties are read-only");
        return 0;
    }
    if (lua_type(L, 2) != LUA_TSTRING) { luaL_error(L, "node property name must be a string"); return 0; }
    const std::string key = lua_tostring(L, 2);
    if (!node.is_service && !node.is_events) {
        std::string rcls;
        if (node_remote_class(sb, node.id, rcls) && rcls == "RemoteFunction" &&
            (key == "OnServerInvoke" || key == "OnClientInvoke")) {
            if (!sb->has_object_capability("remotes")) return deny_object(L, sb, "remotes");
            const std::string ckey = std::to_string(node.id) + ":" + key;
            auto it = sb->remote_callbacks.find(ckey);
            if (lua_type(L, 3) == LUA_TNIL) {
                if (it != sb->remote_callbacks.end()) {
                    if (it->second != 0) lua_unref(L, it->second);
                    sb->remote_callbacks.erase(it);
                }
                return 0;
            }
            if (!lua_isfunction(L, 3)) {
                luaL_error(L, "%s must be a function or nil", key.c_str());
                return 0;
            }
            lua_pushvalue(L, 3);
            const int ref = lua_ref(L, -1);
            lua_pop(L, 1);
            if (it != sb->remote_callbacks.end() && it->second != 0) lua_unref(L, it->second);
            sb->remote_callbacks[ckey] = ref;
            return 0;
        }
    }
    if (!sb->has_object_capability("hierarchy_read")) return deny_object(L, sb, "hierarchy_read");
    // Top-level component field forwarding.
    if (!node.is_service && !node.is_events) {
        for (int ci = 1; ci <= 8; ++ci) {
            const char* comp = top_level_component_for(ci, key);
            if (!comp || !component_field_on_entity(L, sb, node.id, comp, key)) continue;
            push_component_proxy(L, sb, node.id, comp);
            lua_pushlstring(L, key.data(), key.size());
            lua_pushvalue(L, 3);
            lua_settable(L, -3);
            lua_pop(L, 1);
            return 0;
        }
    }
    const auto* reg = sb->host_ctx.registry;
    const auto e = node.is_service || node.is_events ? entt::null : node_entity(sb, node.id);
    const auto* sc = (reg && e != entt::null) ? reg->try_get<crumblt::ecs::Script>(e) : nullptr;
    if (sc) {
        if (!sb->has_object_capability("call_scripts")) return deny_object(L, sb, "call_scripts");
        const bool is_module = sc->is_module || ascii_lower(sc->script_context) == "module";
        ScriptValue value;
        value_from_lua(L, 3, value);
        if (is_module) {
            lua_pushcfunction(L, fn_require, "require");
            lua_pushvalue(L, 1);
            lua_call(L, 1, 1);
            push_value(L, value);
            lua_setfield(L, -2, key.c_str());
            lua_pop(L, 1);
            return 0;
        }
        ScriptPeer peer;
        if (!bridge_find_peer(sb, node.id, peer)) {
            luaL_error(L, "context_denied: script peer is not loaded");
            return 0;
        }
        if (!bridge_direct_allowed(sb, node.id, peer)) {
            luaL_error(L, "%s", context_denied_message(sb, peer, "call").c_str());
            return 0;
        }
        write_export(peer.sandbox, key, value);
        return 0;
    }
    luaL_error(L, "node properties are read-only; use attributes or component tables (e.g. node.Transform.Position = {x=1,y=2,z=3})");
    return 0;
}

int fn_node_method(lua_State* L) {
    auto* sb = sandbox_of(L);
    const char* mname_ptr = lua_tostring(L, lua_upvalueindex(2));
    if (!sb || !mname_ptr) { lua_pushnil(L); return 1; }
    const std::string method = mname_ptr;
    NodeInfo node;
    if (!read_node(L, 1, node)) { lua_pushnil(L); return 1; }

    if (method == "FireServer" || method == "InvokeServer" ||
        method == "FireClient" || method == "FireAllClients" ||
        method == "FireClientsInRadius" || method == "InvokeClient") {
        if (!check_object_cap(L, sb, "remotes")) return 0;
        std::string rcls, rname;
        if (!node_remote_info(sb, node, rcls, rname)) {
            luaL_error(L, "ERR_INVALID_ARG %s requires a RemoteEvent or RemoteFunction node", method.c_str());
            return 0;
        }
        auto* rt = sb->remote_runtime;
        if (!rt) { luaL_error(L, "ERR_NOT_CONNECTED no remote transport"); return 0; }
        const bool is_server = rt->side() == crumblt::remotes::RemoteSide::Server;
        const bool is_invoke = (method == "InvokeServer" || method == "InvokeClient");
        const bool server_to_client = (method == "FireClient" || method == "FireAllClients" ||
                                       method == "FireClientsInRadius" || method == "InvokeClient");
        const std::string expect_cls = is_invoke ? "RemoteFunction" : "RemoteEvent";
        if (rcls != expect_cls) {
            luaL_error(L, "ERR_INVALID_ARG %s requires a %s", method.c_str(), expect_cls.c_str());
            return 0;
        }
        if (server_to_client && !is_server) {
            luaL_error(L, "ERR_OWNERSHIP %s can only be called on the server", method.c_str());
            return 0;
        }
        if (!server_to_client && is_server) {
            luaL_error(L, "ERR_OWNERSHIP %s can only be called from a client", method.c_str());
            return 0;
        }
        auto yield_for_invoke = [&](uint32_t cid, int entry_id) -> int {
            auto rit = sb->resolved_remote_invokes.find(cid);
            if (rit != sb->resolved_remote_invokes.end()) {
                LuauSandbox::ResolvedRemoteInvoke r = std::move(rit->second);
                sb->resolved_remote_invokes.erase(rit);
                if (r.ok) {
                    push_value(L, script_value_from_json(r.result_json));
                    return 1;
                }
                emit_output(sb, 1, "remote invoke error (cid=" + std::to_string(cid) + "): " + r.error);
                lua_pushnil(L);
                return 1;
            }
            sb->pending_remote_invokes[cid] = entry_id;
            lua_newtable(L);
            lua_pushboolean(L, 1);
            lua_setfield(L, -2, "__signal_wait");
            lua_pushnumber(L, 1e30);
            lua_setfield(L, -2, "timeout");
            return lua_yield(L, 1);
        };

        if (method == "FireServer") {
            std::string payload, err;
            if (!lua_payload_to_json(L, 2, payload, err)) { luaL_error(L, "%s", err.c_str()); return 0; }
            bool reliable = true;
            if (!read_reliable_arg(L, 3, reliable, err)) { luaL_error(L, "%s", err.c_str()); return 0; }
            if (!rt->client_fire_server(rname, crumblt::remotes::RemoteKind::Event, payload, reliable, err)) {
                luaL_error(L, "%s", err.c_str());
                return 0;
            }
            return 0;
        }
        if (method == "InvokeServer") {
            std::string payload, err;
            if (!lua_payload_to_json(L, 2, payload, err)) { luaL_error(L, "%s", err.c_str()); return 0; }
            const int entry_id = scheduler_current_entry(L);
            if (entry_id == 0) {
                luaL_error(L, "InvokeServer can only be called from a script coroutine");
                return 0;
            }
            if (!lua_isyieldable(L)) {
                luaL_error(L, "InvokeServer cannot yield here (called across a C-call boundary)");
                return 0;
            }
            const uint32_t cid = rt->client_invoke_server(rname, crumblt::remotes::RemoteKind::Function,
                                                         payload, err);
            if (cid == 0) { luaL_error(L, "%s", err.c_str()); return 0; }
            return yield_for_invoke(cid, entry_id);
        }
        if (method == "FireClient") {
            uint32_t peer = 0;
            if (!read_player_arg(L, 2, peer)) {
                luaL_error(L, "ERR_INVALID_ARG FireClient: expected a player node or id");
                return 0;
            }
            std::string payload, err;
            if (!lua_payload_to_json(L, 3, payload, err)) { luaL_error(L, "%s", err.c_str()); return 0; }
            bool reliable = true;
            if (!read_reliable_arg(L, 4, reliable, err)) { luaL_error(L, "%s", err.c_str()); return 0; }
            if (!rt->server_fire_clients(peer, rname, payload, reliable, err)) {
                luaL_error(L, "%s", err.c_str());
                return 0;
            }
            return 0;
        }
        if (method == "FireAllClients") {
            std::string payload, err;
            if (!lua_payload_to_json(L, 2, payload, err)) { luaL_error(L, "%s", err.c_str()); return 0; }
            bool reliable = true;
            if (!read_reliable_arg(L, 3, reliable, err)) { luaL_error(L, "%s", err.c_str()); return 0; }
            if (!rt->server_fire_all(rname, payload, reliable, err)) {
                luaL_error(L, "%s", err.c_str());
                return 0;
            }
            return 0;
        }
        if (method == "FireClientsInRadius") {
            crumblt::math::Vec3 center;
            if (!read_vec3_table(L, 2, center)) {
                luaL_error(L, "ERR_INVALID_ARG FireClientsInRadius: center must be a Vector3");
                return 0;
            }
            const double radius_d = (lua_type(L, 3) == LUA_TNUMBER) ? static_cast<double>(lua_tonumber(L, 3)) : -1.0;
            if (!std::isfinite(radius_d) || radius_d <= 0.0) {
                luaL_error(L, "ERR_INVALID_ARG FireClientsInRadius: radius must be a finite positive number");
                return 0;
            }
            std::string payload, err;
            if (!lua_payload_to_json(L, 4, payload, err)) { luaL_error(L, "%s", err.c_str()); return 0; }
            bool reliable = true;
            if (!read_reliable_arg(L, 5, reliable, err)) { luaL_error(L, "%s", err.c_str()); return 0; }
            if (!rt->server_fire_radius(center, static_cast<float>(radius_d), rname, payload, reliable, err)) {
                luaL_error(L, "%s", err.c_str());
                return 0;
            }
            return 0;
        }
        if (method == "InvokeClient") {
            uint32_t peer = 0;
            if (!read_player_arg(L, 2, peer)) {
                luaL_error(L, "ERR_INVALID_ARG InvokeClient: expected a player node or id");
                return 0;
            }
            std::string payload, err;
            if (!lua_payload_to_json(L, 3, payload, err)) { luaL_error(L, "%s", err.c_str()); return 0; }
            const int entry_id = scheduler_current_entry(L);
            if (entry_id == 0) {
                luaL_error(L, "InvokeClient can only be called from a script coroutine");
                return 0;
            }
            if (!lua_isyieldable(L)) {
                luaL_error(L, "InvokeClient cannot yield here (called across a C-call boundary)");
                return 0;
            }
            const uint32_t cid = rt->server_invoke_client(peer, rname, payload, err);
            if (cid == 0) { luaL_error(L, "%s", err.c_str()); return 0; }
            return yield_for_invoke(cid, entry_id);
        }
    }
    if (method == "PlayAnimation" || method == "StopAnimation" || method == "QueueAnimation" ||
        method == "SetLocomotionClip" || method == "GetJointPosition" ||
        method == "GetJointNames" || method == "GetClips" || method == "HasClip") {
        return luau_avatar_node_method(L, sb, node, method);
    }
    if (method == "FindFirstChild") {
        if (!check_object_cap(L, sb, "hierarchy_read")) return 0;
        if (lua_type(L, 2) != LUA_TSTRING) { lua_pushnil(L); return 1; }
        const std::string name = lua_tostring(L, 2);
        const bool recursive = lua_toboolean(L, 3) != 0;
        NodeInfo found;
        if (find_child_by_name(sb, node, name, recursive, found)) {
            push_node(L, sb, false, "", found.id);
        } else {
            lua_pushnil(L);
        }
        return 1;
    }
    if (method == "WaitForChild") {
        if (!check_object_cap(L, sb, "hierarchy_read")) return 0;
        if (lua_type(L, 2) != LUA_TSTRING) { luaL_error(L, "WaitForChild: name must be a string"); return 0; }
        const std::string name = lua_tostring(L, 2);
        if (!node.is_service && name == "PlayerGui" && sb->gui_host() &&
            sb->host_ctx.local_user_entity_id != 0 && node.id == sb->host_ctx.local_user_entity_id) {
            if (push_gui_player_gui(L, sb)) return 1;
        }
        double timeout = 1e30;
        if (lua_gettop(L) >= 3 && !lua_isnil(L, 3)) {
            if (lua_type(L, 3) != LUA_TNUMBER) {
                luaL_error(L, "WaitForChild: timeout must be a finite non-negative number");
                return 0;
            }
            timeout = static_cast<double>(lua_tonumber(L, 3));
            if (!std::isfinite(timeout) || timeout < 0.0) {
                luaL_error(L, "WaitForChild: timeout must be a finite non-negative number");
                return 0;
            }
        }
        NodeInfo found;
        if (find_child_by_name(sb, node, name, false, found)) {
            push_node(L, sb, false, "", found.id);
            return 1;
        }
        const int entry_id = scheduler_current_entry(L);
        if (entry_id == 0) {
            luaL_error(L, "WaitForChild can only yield from a script coroutine");
            return 0;
        }
        if (!lua_isyieldable(L)) {
            luaL_error(L, "WaitForChild cannot yield here (called across a C-call boundary)");
            return 0;
        }
        if (sb->total_signal_entries() >= sb->max_signal_listeners) {
            luaL_error(L, "ERR_LIMIT_LISTENER signal listener limit reached (%d)",
                       static_cast<int>(sb->max_signal_listeners));
            return 0;
        }
        add_signal_waiter(sb, "wfc:" + node_key(node) + ":" + name, entry_id);
        lua_newtable(L);
        lua_pushboolean(L, 1);
        lua_setfield(L, -2, "__signal_wait");
        lua_pushnumber(L, timeout);
        lua_setfield(L, -2, "timeout");
        return lua_yield(L, 1);
    }
    if (method == "GetChildren") {
        if (!check_object_cap(L, sb, "hierarchy_read")) return 0;
        const auto ids = node_child_ids(sb, node);
        lua_newtable(L);
        const int out = lua_gettop(L);
        lua_Integer i = 1;
        for (uint32_t cid : ids) {
            push_node(L, sb, false, "", cid);
            lua_rawseti(L, out, i++);
        }
        return 1;
    }
    if (method == "GetDescendants") {
        if (!check_object_cap(L, sb, "hierarchy_read")) return 0;
        std::vector<uint32_t> ids;
        collect_descendant_ids(sb, node, ids, 0);
        lua_newtable(L);
        const int out = lua_gettop(L);
        lua_Integer i = 1;
        for (uint32_t cid : ids) {
            push_node(L, sb, false, "", cid);
            lua_rawseti(L, out, i++);
        }
        return 1;
    }
    if (method == "IsA") {
        if (!check_object_cap(L, sb, "hierarchy_read")) return 0;
        if (lua_type(L, 2) != LUA_TSTRING) { lua_pushboolean(L, 0); return 1; }
        lua_pushboolean(L, node_is_a(sb, node, lua_tostring(L, 2)) ? 1 : 0);
        return 1;
    }
    if (method == "ClassName") {
        if (!check_object_cap(L, sb, "hierarchy_read")) return 0;
        const std::string cn = node.is_service ? node_display_service(sb, node.service)
                                               : node_class_name(sb, node.id);
        lua_pushlstring(L, cn.data(), cn.size());
        return 1;
    }
    if (method == "GetFullName") {
        if (!check_object_cap(L, sb, "hierarchy_read")) return 0;
        const std::string fn = node_full_name(sb, node);
        lua_pushlstring(L, fn.data(), fn.size());
        return 1;
    }
    if (method == "GetAttribute") {
        if (!check_object_cap(L, sb, "hierarchy_read")) return 0;
        if (node.is_service || lua_type(L, 2) != LUA_TSTRING) { lua_pushnil(L); return 1; }
        const auto* reg = sb->host_ctx.registry;
        const auto e = node_entity(sb, node.id);
        if (!reg || e == entt::null) { lua_pushnil(L); return 1; }
        const auto* attrs = reg->try_get<crumblt::ecs::ScriptAttributes>(e);
        if (!attrs) { lua_pushnil(L); return 1; }
        const auto it = attrs->values.find(lua_tostring(L, 2));
        if (it == attrs->values.end()) { lua_pushnil(L); return 1; }
        push_attribute_value(L, it->second);
        return 1;
    }
    if (method == "SetAttribute") {
        if (!check_object_cap(L, sb, "hierarchy_write")) return 0;
        if (node.is_service) { luaL_error(L, "SetAttribute: service nodes have no attributes"); return 0; }
        auto* reg = sb->host_ctx.registry;
        const auto e = node_entity(sb, node.id);
        if (!reg || e == entt::null) { luaL_error(L, "SetAttribute: node no longer exists"); return 0; }
        if (!entity_owned_for_write(sb, e)) {
            luaL_error(L, "SetAttribute: ownership denied for entity %u", node.id);
            return 0;
        }
        const char* name = luaL_checkstring(L, 2);
        auto* attrs = reg->try_get<crumblt::ecs::ScriptAttributes>(e);
        if (!attrs) attrs = &reg->emplace<crumblt::ecs::ScriptAttributes>(e);
        const int vt = lua_type(L, 3);
        if (vt == LUA_TNIL) {
            attrs->values.erase(name);
        } else if (vt == LUA_TNUMBER) {
            const double d = static_cast<double>(lua_tonumber(L, 3));
            if (!std::isfinite(d)) { luaL_error(L, "SetAttribute: non-finite number"); return 0; }
            crumblt::ecs::AttributeValue v;
            v.type = crumblt::ecs::AttributeValue::Type::Number;
            v.number = d;
            attrs->values[name] = v;
        } else if (vt == LUA_TBOOLEAN) {
            crumblt::ecs::AttributeValue v;
            v.type = crumblt::ecs::AttributeValue::Type::Bool;
            v.boolean = lua_toboolean(L, 3) != 0;
            attrs->values[name] = v;
        } else if (vt == LUA_TSTRING) {
            crumblt::ecs::AttributeValue v;
            v.type = crumblt::ecs::AttributeValue::Type::String;
            size_t len = 0;
            const char* s = lua_tolstring(L, 3, &len);
            v.text.assign(s ? s : "", len);
            attrs->values[name] = v;
        } else if (vt == LUA_TTABLE) {
            crumblt::math::Vec3 vec;
            if (!read_vec3_table(L, 3, vec)) {
                luaL_error(L, "SetAttribute: table values must be Vector3 {x,y,z}");
                return 0;
            }
            crumblt::ecs::AttributeValue v;
            v.type = crumblt::ecs::AttributeValue::Type::Vector3;
            v.vec = vec;
            attrs->values[name] = v;
        } else {
            luaL_error(L, "SetAttribute: unsupported attribute type");
            return 0;
        }
        return 0;
    }
    if (method == "GetComponent") {
        if (!check_object_cap(L, sb, "hierarchy_read")) return 0;
        if (node.is_service || lua_type(L, 2) != LUA_TSTRING) { lua_pushnil(L); return 1; }
        const auto* reg = sb->host_ctx.registry;
        const auto e = node_entity(sb, node.id);
        if (!reg || e == entt::null) { lua_pushnil(L); return 1; }
        const char* comp = normalize_component_name(lua_tostring(L, 2));
        if (!comp || !entity_has_component(*reg, e, comp)) { lua_pushnil(L); return 1; }
        push_component_proxy(L, sb, node.id, comp);
        return 1;
    }
    if (method == "Raycast") {
        // Workspace:Raycast(origin, direction [, params]) -> hit | nil
        const std::string ws_service = node.is_service ? crumblt::ecs::canonical_service_name(node.service) : std::string();
        if (!node.is_service || ws_service != "Workspace") {
            luaL_error(L, "Raycast is only available on the Workspace service");
            return 0;
        }
        double ox = 0.0, oy = 0.0, oz = 0.0, dx = 0.0, dy = 0.0, dz = 0.0;
        if (!read_vector3_value(L, 2, ox, oy, oz)) {
            luaL_error(L, "Workspace:Raycast: origin must be a Vector3");
            return 0;
        }
        if (!read_vector3_value(L, 3, dx, dy, dz)) {
            luaL_error(L, "Workspace:Raycast: direction must be a Vector3");
            return 0;
        }
        const float fox = static_cast<float>(ox), foy = static_cast<float>(oy), foz = static_cast<float>(oz);
        const float fdx = static_cast<float>(dx), fdy = static_cast<float>(dy), fdz = static_cast<float>(dz);
        if (!std::isfinite(fox) || !std::isfinite(foy) || !std::isfinite(foz) ||
            !std::isfinite(fdx) || !std::isfinite(fdy) || !std::isfinite(fdz)) {
            luaL_error(L, "Workspace:Raycast: origin and direction must be finite");
            return 0;
        }
        RaycastQuery q;
        q.origin = crumblt::math::Vec3(fox, foy, foz);
        q.direction = crumblt::math::Vec3(fdx, fdy, fdz);
        q.max_distance = 1000.0;
        if (lua_istable(L, 4)) {
            // FilterType: Enum.RaycastFilterType.Include switches to an
            // approximate include filter; everything else is Exclude.
            lua_getfield(L, 4, "FilterType");
            if (lua_isuserdata(L, -1)) {
                lua_getfield(L, -1, "Name");
                if (lua_type(L, -1) == LUA_TSTRING) {
                    const char* nm = lua_tostring(L, -1);
                    if (nm && std::strcmp(nm, "Include") == 0) q.include_filter = true;
                }
                lua_pop(L, 1);
            }
            lua_pop(L, 1);
            lua_getfield(L, 4, "FilterDescendantsInstances");
            if (lua_istable(L, -1)) {
                const int list = lua_gettop(L);
                const int n = lua_objlen(L, list);
                for (int i = 1; i <= n; ++i) {
                    lua_rawgeti(L, list, i);
                    if (lua_isnumber(L, -1)) {
                        const double num = lua_tonumber(L, -1);
                        if (std::isfinite(num) && num >= 0.0 && num <= 4294967295.0) {
                            q.filter_ids.push_back(static_cast<uint32_t>(num));
                        }
                    } else if (lua_istable(L, -1)) {
                        NodeInfo filter_node;
                        if (read_node(L, -1, filter_node)) {
                            std::vector<uint32_t> desc;
                            collect_descendant_ids(sb, filter_node, desc, 0);
                            if (!filter_node.is_service && filter_node.id != 0) q.filter_ids.push_back(filter_node.id);
                            q.filter_ids.insert(q.filter_ids.end(), desc.begin(), desc.end());
                        }
                    }
                    lua_pop(L, 1);
                }
            }
            lua_pop(L, 1);
            // IgnoreWater / RespectCanCollide / CollisionGroup / BruteForceAllSlow
            // are accepted on the params table but not honored by this bridge.
        }
        if (!luau_raycast(L, sb, q)) lua_pushnil(L);
        return 1;
    }
    if (method == "CreateChild") {
        if (lua_type(L, 2) != LUA_TSTRING) { luaL_error(L, "CreateChild: className must be a string"); return 0; }
        const std::string cls = lua_tostring(L, 2);
        const bool is_remote_class = (cls == "RemoteEvent" || cls == "RemoteFunction");
        if (is_remote_class) {
            if (!sb->has_object_capability("remotes")) { deny_object(L, sb, "remotes"); return 0; }
        } else {
            if (!check_object_cap(L, sb, "hierarchy_write")) return 0;
            if (cls != "Part" && cls != "Entity" && cls != "Folder" && cls != "Model" && cls != "Light") {
                luaL_error(L, "CreateChild: unsupported class '%s'", cls.c_str());
                return 0;
            }
        }
        auto* reg = sb->host_ctx.registry;
        auto& ctx = sb->host_ctx;
        if (!reg || !ctx.id_to_entity) { luaL_error(L, "CreateChild: no host context"); return 0; }
        std::string entity_service;
        bool has_parent = false;
        uint32_t parent_id = 0;
        if (node.is_service) {
            entity_service = crumblt::ecs::canonical_service_name(node.service);
            if (entity_service == "Lighting") {
                luaL_error(L, "CreateChild: Atmosphere (Lighting) is a settings singleton");
                return 0;
            }
            if (!sb->service_visible(entity_service)) {
                luaL_error(L, "CreateChild: service is not visible in this context");
                return 0;
            }
        } else {
            const auto pe = node_entity(sb, node.id);
            if (pe == entt::null) { luaL_error(L, "CreateChild: parent no longer exists"); return 0; }
            if (!entity_owned_for_write(sb, pe)) {
                luaL_error(L, "CreateChild: ownership denied for parent entity %u", node.id);
                return 0;
            }
            entity_service = canonical_entity_service(*reg, pe);
            if (!sb->service_visible(entity_service)) {
                luaL_error(L, "CreateChild: service is not visible in this context");
                return 0;
            }
            has_parent = true;
            parent_id = node.id;
        }
        if (is_remote_class && entity_service != "ReplicatedStorage") {
            luaL_error(L, "CreateChild: %s must be created under ReplicatedStorage", cls.c_str());
            return 0;
        }
        const uint32_t owned_count = ctx.owned_entity_ids ? static_cast<uint32_t>(ctx.owned_entity_ids->size()) : 0u;
        if (ctx.spawn_limit > 0 && owned_count >= ctx.spawn_limit) {
            luaL_error(L, "CreateChild: spawn limit reached (%u)", ctx.spawn_limit);
            return 0;
        }
        uint32_t new_id = ctx.next_ugc_id ? *ctx.next_ugc_id : 500;
        if (new_id < 500) new_id = 500;
        while (ctx.id_to_entity->count(new_id) != 0 || reg->valid(static_cast<entt::entity>(new_id))) ++new_id;
        if (ctx.next_ugc_id) *ctx.next_ugc_id = new_id + 1;

        const int props = (lua_istable(L, 3)) ? 3 : 0;
        std::string name = cls;
        std::string mesh_asset = "models/primitive_cube.obj";
        std::string material = "materials/default.mat";
        crumblt::math::Vec3 position(0.0f, 0.0f, 0.0f);
        crumblt::math::Vec3 scale(1.0f, 1.0f, 1.0f);
        crumblt::math::Vec3 color(1.0f, 1.0f, 1.0f);
        bool visible = true, cast_shadows = true;
        double number_tmp = 0.0;
        std::string str_tmp;
        bool bool_tmp = false;
        crumblt::math::Vec3 vec_tmp;
        if (props) {
            if (table_get_string(L, props, "Name", str_tmp)) name = str_tmp;
        }

        const auto entity = reg->create(static_cast<entt::entity>(new_id));
        (*ctx.id_to_entity)[new_id] = entity;
        reg->emplace<crumblt::ecs::Name>(entity, name);
        reg->emplace<crumblt::ecs::Placement>(entity, crumblt::ecs::Placement{parent_id, has_parent, entity_service});
        reg->emplace<crumblt::ecs::UgcOwner>(entity, ctx.script_id, ctx.instance_generation, ctx.owner_entity_id);

        if (is_remote_class) {
            reg->emplace<crumblt::ecs::ClassTag>(entity, cls);
            if (sb->remote_runtime) {
                sb->remote_runtime->register_remote(
                    new_id, name,
                    cls == "RemoteFunction" ? crumblt::remotes::RemoteKind::Function
                                            : crumblt::remotes::RemoteKind::Event);
            }
        } else if (cls == "Folder" || cls == "Model") {
            reg->emplace<crumblt::ecs::ClassTag>(entity, cls);
        } else {
            if (props && table_get_vec3(L, props, "Position", vec_tmp)) position = vec_tmp;
            reg->emplace<crumblt::ecs::Transform>(entity, position, crumblt::math::Quat::identity(), scale);
            if (cls == "Part") {
                if (props) {
                    if (table_get_vec3(L, props, "Scale", vec_tmp)) scale = vec_tmp;
                    if (table_get_string(L, props, "Mesh", str_tmp)) mesh_asset = str_tmp;
                    if (table_get_string(L, props, "Material", str_tmp)) material = str_tmp;
                    if (table_get_color(L, props, "Color", vec_tmp)) color = vec_tmp;
                    if (table_get_bool(L, props, "Visible", bool_tmp)) visible = bool_tmp;
                    if (table_get_bool(L, props, "CastShadows", bool_tmp)) cast_shadows = bool_tmp;
                }
                auto& mesh = reg->emplace<crumblt::ecs::Mesh>(entity, mesh_asset, material);
                mesh.tint_color = color;
                mesh.is_visible = visible;
                mesh.cast_shadows = cast_shadows;
                reg->emplace<crumblt::ecs::BoxCollider>(entity);
                if (auto* tf = reg->try_get<crumblt::ecs::Transform>(entity)) tf->scale = scale;
            } else if (cls == "Light") {
                auto& light = reg->emplace<crumblt::ecs::Light>(entity);
                if (props) {
                    if (table_get_number(L, props, "Intensity", number_tmp)) light.intensity = static_cast<float>(number_tmp);
                    if (table_get_color(L, props, "Color", vec_tmp)) light.color = vec_tmp;
                    if (table_get_number(L, props, "Range", number_tmp)) light.range = static_cast<float>(number_tmp);
                    if (table_get_number(L, props, "ConeAngle", number_tmp)) light.cone_angle = static_cast<float>(number_tmp);
                    if (table_get_bool(L, props, "Enabled", bool_tmp)) light.enabled = bool_tmp;
                }
            }
        }
        if (ctx.owned_entity_ids) ctx.owned_entity_ids->push_back(new_id);
        notify_child_added(sb, has_parent ? parent_id : 0u, new_id);
        push_node(L, sb, false, entity_service, new_id);
        return 1;
    }
    if (method == "Destroy") {
        if (!check_object_cap(L, sb, "hierarchy_write")) return 0;
        if (node.is_service) { luaL_error(L, "Destroy: service nodes cannot be destroyed"); return 0; }
        auto* reg = sb->host_ctx.registry;
        auto& ctx = sb->host_ctx;
        const auto e = node_entity(sb, node.id);
        if (!reg || e == entt::null) { luaL_error(L, "Destroy: node no longer exists"); return 0; }
        if (!entity_owned_strict(sb, e)) {
            luaL_error(L, "Destroy: entity %u is not owned by this script", node.id);
            return 0;
        }
        std::vector<uint32_t> descendants;
        collect_descendant_ids(sb, node, descendants, 0);
        std::unordered_set<uint32_t> destroy_ids;
        destroy_ids.insert(node.id);
        for (uint32_t cid : descendants) {
            const auto ce = node_entity(sb, cid);
            if (ce == entt::null) continue;
            if (!entity_owned_strict(sb, ce)) {
                luaL_error(L, "Destroy: child entity %u is not owned by this script", cid);
                return 0;
            }
            destroy_ids.insert(cid);
        }
        std::vector<uint32_t> destroy_order;
        destroy_order.push_back(node.id);
        for (uint32_t cid : descendants) {
            if (std::find(destroy_order.begin(), destroy_order.end(), cid) == destroy_order.end()) destroy_order.push_back(cid);
        }
        std::unordered_map<uint32_t, uint32_t> removed_parent;
        for (uint32_t did : destroy_order) {
            uint32_t pid = 0; // 0 = service container sentinel
            const auto de = node_entity(sb, did);
            if (de != entt::null) {
                if (const auto* pl = reg->try_get<crumblt::ecs::Placement>(de)) {
                    pid = pl->has_parent ? pl->parent_id : 0u;
                }
            }
            removed_parent[did] = pid;
        }
        // Children before parents (reverse pre-order): every ancestor is still
        // alive when its descendant's removal event propagates.
        for (auto rit = destroy_order.rbegin(); rit != destroy_order.rend(); ++rit) {
            const uint32_t did = *rit;
            notify_child_removed(sb, removed_parent[did], did);
            const auto de = node_entity(sb, did);
            if (de != entt::null && reg->valid(de)) reg->destroy(de);
            if (ctx.id_to_entity) {
                for (auto it = ctx.id_to_entity->begin(); it != ctx.id_to_entity->end(); ) {
                    if (it->second == de || it->first == did) it = ctx.id_to_entity->erase(it); else ++it;
                }
            }
            if (ctx.owned_entity_ids) {
                ctx.owned_entity_ids->erase(
                    std::remove(ctx.owned_entity_ids->begin(), ctx.owned_entity_ids->end(), did),
                    ctx.owned_entity_ids->end());
            }
        }
        for (auto it = sb->node_refs.begin(); it != sb->node_refs.end(); ) {
            if (it->first.rfind("e:", 0) == 0) {
                try {
                    const uint32_t rid = static_cast<uint32_t>(std::stoul(it->first.substr(2)));
                    if (destroy_ids.count(rid)) {
                        lua_unref(L, it->second);
                        it = sb->node_refs.erase(it);
                        continue;
                    }
                } catch (...) {}
            }
            ++it;
        }
        return 0;
    }
    if (method == "Fire") {
        if (!check_object_cap(L, sb, "call_scripts")) return 0;
        if (lua_type(L, 2) != LUA_TSTRING) { luaL_error(L, "Fire: event name must be a string"); return 0; }
        const std::string event_name = lua_tostring(L, 2);
        ScriptValue payload;
        if (lua_gettop(L) >= 3) value_from_lua(L, 3, payload);
        fire_event_hub(sb, event_name, payload);
        return 0;
    }
    lua_pushnil(L);
    return 1;
}

int fn_component_tostring(lua_State* L) {
    CompRef ref;
    if (!read_comp_ref(L, 1, ref)) { lua_pushliteral(L, "CrumbltComponent"); return 1; }
    const std::string s = "Component(" + ref.comp + "@" + std::to_string(ref.owner_id) + ")";
    lua_pushlstring(L, s.data(), s.size());
    return 1;
}

int fn_component_index(lua_State* L) {
    auto* sb = sandbox_of(L);
    CompRef ref;
    if (!sb || !read_comp_ref(L, 1, ref)) { lua_pushnil(L); return 1; }
    if (lua_type(L, 2) != LUA_TSTRING) { lua_pushnil(L); return 1; }
    const std::string key = lua_tostring(L, 2);
    if (key.rfind("__crumblt_", 0) == 0) { lua_pushnil(L); return 1; }
    if (!check_object_cap(L, sb, "hierarchy_read")) return 0;
    const auto* reg = sb->host_ctx.registry;
    const auto e = node_entity(sb, ref.owner_id);
    if (!reg || e == entt::null) { lua_pushnil(L); return 1; }

    if (ref.comp == "Transform") {
        const auto* tf = reg->try_get<crumblt::ecs::Transform>(e);
        if (!tf) { lua_pushnil(L); return 1; }
        if (key == "Position" || key == "position") { push_vec3(L, tf->position); return 1; }
        if (key == "Scale" || key == "scale") { push_vec3(L, tf->scale); return 1; }
        if (key == "Rotation" || key == "rotation") {
            lua_newtable(L);
            lua_pushnumber(L, tf->rotation.x); lua_setfield(L, -2, "x");
            lua_pushnumber(L, tf->rotation.y); lua_setfield(L, -2, "y");
            lua_pushnumber(L, tf->rotation.z); lua_setfield(L, -2, "z");
            lua_pushnumber(L, tf->rotation.w); lua_setfield(L, -2, "w");
            return 1;
        }
    } else if (ref.comp == "Light") {
        const auto* l = reg->try_get<crumblt::ecs::Light>(e);
        if (!l) { lua_pushnil(L); return 1; }
        if (key == "Enabled" || key == "enabled") { lua_pushboolean(L, l->enabled ? 1 : 0); return 1; }
        if (key == "Intensity" || key == "intensity") { lua_pushnumber(L, l->intensity); return 1; }
        if (key == "Color" || key == "color") { push_color(L, l->color); return 1; }
        if (key == "Range" || key == "range") { lua_pushnumber(L, l->range); return 1; }
        if (key == "ConeAngle" || key == "cone_angle") { lua_pushnumber(L, l->cone_angle); return 1; }
    } else if (ref.comp == "Mesh") {
        const auto* m = reg->try_get<crumblt::ecs::Mesh>(e);
        if (!m) { lua_pushnil(L); return 1; }
        if (key == "Asset" || key == "Mesh" || key == "mesh_asset") { lua_pushlstring(L, m->mesh_asset.data(), m->mesh_asset.size()); return 1; }
        if (key == "Material" || key == "material_id") { lua_pushlstring(L, m->material_id.data(), m->material_id.size()); return 1; }
        if (key == "Color" || key == "Tint" || key == "tint_color") { push_color(L, m->tint_color); return 1; }
        if (key == "Visible" || key == "is_visible") { lua_pushboolean(L, m->is_visible ? 1 : 0); return 1; }
        if (key == "CastShadows" || key == "cast_shadows") { lua_pushboolean(L, m->cast_shadows ? 1 : 0); return 1; }
    } else if (ref.comp == "Script") {
        const auto* sc = reg->try_get<crumblt::ecs::Script>(e);
        if (!sc) { lua_pushnil(L); return 1; }
        if (key == "ModulePath" || key == "module_path") { lua_pushlstring(L, sc->module_path.data(), sc->module_path.size()); return 1; }
        if (key == "Context" || key == "script_context") { lua_pushlstring(L, sc->script_context.data(), sc->script_context.size()); return 1; }
        if (key == "Runtime" || key == "runtime") { lua_pushlstring(L, sc->runtime.data(), sc->runtime.size()); return 1; }
        if (key == "FuelLimit" || key == "fuel_limit") { lua_pushnumber(L, static_cast<double>(sc->fuel_limit)); return 1; }
        if (key == "Active" || key == "is_active") { lua_pushboolean(L, sc->is_active ? 1 : 0); return 1; }
        if (key == "IsModule" || key == "is_module") { lua_pushboolean(L, sc->is_module ? 1 : 0); return 1; }
        if (key == "TickInterval" || key == "tick_interval") { lua_pushnumber(L, sc->tick_interval); return 1; }
    } else if (ref.comp == "Name") {
        const auto* n = reg->try_get<crumblt::ecs::Name>(e);
        if (!n) { lua_pushnil(L); return 1; }
        if (key == "Value" || key == "value") { lua_pushlstring(L, n->value.data(), n->value.size()); return 1; }
    } else if (ref.comp == "Sun") {
        const auto* s = reg->try_get<crumblt::ecs::SunField>(e);
        if (!s) { lua_pushnil(L); return 1; }
        if (key == "Intensity" || key == "intensity") { lua_pushnumber(L, s->intensity); return 1; }
        if (key == "Color" || key == "color") { push_color(L, s->color); return 1; }
        if (key == "CastShadows" || key == "cast_shadows") { lua_pushboolean(L, s->cast_shadows ? 1 : 0); return 1; }
        if (key == "Direction" || key == "direction") { push_vec3(L, s->direction); return 1; }
    } else if (ref.comp == "PostEffect") {
        const auto* p = reg->try_get<crumblt::ecs::PostEffect>(e);
        if (!p) { lua_pushnil(L); return 1; }
        if (key == "Kind" || key == "kind") { lua_pushlstring(L, p->kind.data(), p->kind.size()); return 1; }
        if (key == "Enabled" || key == "enabled") { lua_pushboolean(L, p->enabled ? 1 : 0); return 1; }
        if (key == "Strength" || key == "strength") { lua_pushnumber(L, p->strength); return 1; }
        if (key == "Color" || key == "color") { push_color(L, p->color); return 1; }
        if (key == "Priority" || key == "priority") { lua_pushnumber(L, p->priority); return 1; }
    } else if (ref.comp == "Name") {
        const auto* n = reg->try_get<crumblt::ecs::Name>(e);
        if (!n) { lua_pushnil(L); return 1; }
        if (key == "Value" || key == "value") { lua_pushlstring(L, n->value.data(), n->value.size()); return 1; }
    } else if (ref.comp == "Space") {
        const auto* sp = reg->try_get<crumblt::ecs::Space>(e);
        if (!sp) { lua_pushnil(L); return 1; }
        if (key == "Id" || key == "space_id") { lua_pushlstring(L, sp->space_id.data(), sp->space_id.size()); return 1; }
        if (key == "Name" || key == "name") { lua_pushlstring(L, sp->name.data(), sp->name.size()); return 1; }
        if (key == "Gravity" || key == "gravity") { push_vec3(L, sp->gravity); return 1; }
        if (key == "BoundsMin" || key == "bounds_min") { push_vec3(L, sp->bounds_min); return 1; }
        if (key == "BoundsMax" || key == "bounds_max") { push_vec3(L, sp->bounds_max); return 1; }
        if (key == "MaxOccupants" || key == "max_occupants") { lua_pushnumber(L, sp->max_occupants); return 1; }
    } else if (ref.comp == "Avatar") {
        const auto* a = reg->try_get<crumblt::ecs::Avatar>(e);
        if (!a) { lua_pushnil(L); return 1; }
        if (key == "UserId" || key == "user_id") { lua_pushlstring(L, a->user_id.data(), a->user_id.size()); return 1; }
        if (key == "Username" || key == "username") { lua_pushlstring(L, a->username.data(), a->username.size()); return 1; }
        if (key == "PeerId" || key == "peer_id") { lua_pushnumber(L, a->peer_id); return 1; }
        if (key == "EyeHeight" || key == "eye_height") { lua_pushnumber(L, a->eye_height); return 1; }
        if (key == "Grounded" || key == "is_grounded") { lua_pushboolean(L, a->is_grounded ? 1 : 0); return 1; }
    } else if (ref.comp == "UgcOwner") {
        const auto* o = reg->try_get<crumblt::ecs::UgcOwner>(e);
        if (!o) { lua_pushnil(L); return 1; }
        if (key == "ScriptId" || key == "script_id") { lua_pushlstring(L, o->script_id.data(), o->script_id.size()); return 1; }
        if (key == "Generation" || key == "instance_generation") { lua_pushnumber(L, static_cast<double>(o->instance_generation)); return 1; }
        if (key == "OwnerEntityId" || key == "owner_entity_id") { lua_pushnumber(L, o->owner_entity_id); return 1; }
    } else if (ref.comp == "BoxCollider") {
        const auto* b = reg->try_get<crumblt::ecs::BoxCollider>(e);
        if (!b) { lua_pushnil(L); return 1; }
        if (key == "Center" || key == "center") { push_vec3(L, b->center); return 1; }
        if (key == "HalfExtents" || key == "Size" || key == "half_extents") { push_vec3(L, b->half_extents); return 1; }
        if (key == "Static" || key == "is_static") { lua_pushboolean(L, b->is_static ? 1 : 0); return 1; }
    } else if (ref.comp == "AvatarAppearance") {
        if (!check_object_cap(L, sb, "avatar_read")) return 0;
        const auto* ap = reg->try_get<crumblt::ecs::AvatarAppearance>(e);
        if (!ap) { lua_pushnil(L); return 1; }
        if (key == "ModelAsset" || key == "model_asset" || key == "Model") { lua_pushlstring(L, ap->model_asset.data(), ap->model_asset.size()); return 1; }
        if (key == "ModelHash" || key == "model_hash") { lua_pushlstring(L, ap->model_hash.data(), ap->model_hash.size()); return 1; }
        if (key == "Scale" || key == "scale") { lua_pushnumber(L, ap->scale); return 1; }
        if (key == "Height" || key == "height") { lua_pushnumber(L, ap->height); return 1; }
        if (key == "Tint" || key == "tint") { push_color(L, ap->tint); return 1; }
        if (key == "BodyColor" || key == "body_color") { push_color(L, ap->body_color); return 1; }
        if (key == "ShirtColor" || key == "shirt_color") { push_color(L, ap->shirt_color); return 1; }
        if (key == "PantsColor" || key == "pants_color") { push_color(L, ap->pants_color); return 1; }
    } else if (ref.comp == "AvatarAnimator") {
        if (!check_object_cap(L, sb, "avatar_read")) return 0;
        const auto* an = reg->try_get<crumblt::ecs::AvatarAnimator>(e);
        if (!an) { lua_pushnil(L); return 1; }
        if (key == "CurrentClip" || key == "current_clip") { lua_pushlstring(L, an->current_clip.data(), an->current_clip.size()); return 1; }
        if (key == "QueuedOneShot" || key == "queued_one_shot") { lua_pushlstring(L, an->queued_one_shot.data(), an->queued_one_shot.size()); return 1; }
        if (key == "ClipTime" || key == "clip_time") { lua_pushnumber(L, an->clip_time); return 1; }
        if (key == "Speed" || key == "speed") { lua_pushnumber(L, an->speed); return 1; }
        if (key == "Loop" || key == "loop") { lua_pushboolean(L, an->loop ? 1 : 0); return 1; }
        if (key == "Paused" || key == "paused") { lua_pushboolean(L, an->paused ? 1 : 0); return 1; }
        if (key == "CrossfadeTime" || key == "crossfade_time") { lua_pushnumber(L, an->crossfade_time); return 1; }
        if (key == "PlaybackAuthority" || key == "playback_authority") { lua_pushnumber(L, an->playback_authority); return 1; }
        if (key == "LocomotionState" || key == "locomotion_state") { lua_pushnumber(L, an->locomotion_state); return 1; }
        if (key == "ClipStartTick" || key == "clip_start_tick") { lua_pushnumber(L, static_cast<double>(an->clip_start_tick)); return 1; }
        if (key == "OneShotClip" || key == "one_shot_clip") { lua_pushlstring(L, an->one_shot_clip.data(), an->one_shot_clip.size()); return 1; }
        if (key == "OneShotSpeed" || key == "one_shot_speed") { lua_pushnumber(L, an->one_shot_speed); return 1; }
        if (key == "OneShotSeq" || key == "one_shot_seq") { lua_pushnumber(L, an->one_shot_seq); return 1; }
        if (key == "OneShotStartTick" || key == "one_shot_start_tick") { lua_pushnumber(L, static_cast<double>(an->one_shot_start_tick)); return 1; }
        if (key == "LocomotionClips" || key == "locomotion_clips") {
            lua_newtable(L);
            for (size_t li = 0; li < an->locomotion_clips.size(); ++li) {
                lua_pushlstring(L, an->locomotion_clips[li].data(), an->locomotion_clips[li].size());
                lua_rawseti(L, -2, static_cast<int>(li + 1));
            }
            return 1;
        }
    }
    lua_pushnil(L);
    return 1;
}

int fn_component_newindex(lua_State* L) {
    auto* sb = sandbox_of(L);
    CompRef ref;
    if (!sb || !read_comp_ref(L, 1, ref)) { luaL_error(L, "invalid component"); return 0; }
    if (lua_type(L, 2) != LUA_TSTRING) { luaL_error(L, "component field must be a string"); return 0; }
    const std::string key = lua_tostring(L, 2);
    auto* reg = sb->host_ctx.registry;
    const auto e = node_entity(sb, ref.owner_id);
    if (!reg || e == entt::null) { luaL_error(L, "component owner no longer exists"); return 0; }

    if (ref.comp == "AvatarAppearance" || ref.comp == "AvatarAnimator") {
        return luau_avatar_component_newindex(L, sb, ref, e, reg, key);
    }
    if (ref.comp == "Script" || ref.comp == "Avatar" || ref.comp == "UgcOwner") {
        luaL_error(L, "component %s is read-only", ref.comp.c_str());
        return 0;
    }
    auto require_write = [&](const char* cap, const char* what) {
        if (!check_object_cap(L, sb, cap)) return false;
        if (cap[0] == 'h' && !entity_owned_for_write(sb, e)) {
            luaL_error(L, "%s: ownership denied for entity %u", what, ref.owner_id);
            return false;
        }
        return true;
    };

    if (ref.comp == "Transform") {
        if (!sb->has_object_capability("set_transform")) { deny_object(L, sb, "set_transform"); return 0; }
        auto* tf = reg->try_get<crumblt::ecs::Transform>(e);
        if (!tf) { luaL_error(L, "entity has no Transform"); return 0; }
        if (key == "Position" || key == "position") {
            crumblt::math::Vec3 pos;
            if (!read_vec3_table(L, 3, pos)) { luaL_error(L, "Transform.Position must be Vector3 {x,y,z}"); return 0; }
            if (!sb->host_ctx.set_entity_transform(ref.owner_id, pos)) {
                luaL_error(L, "ownership denied: Transform.Position entity %u", ref.owner_id);
                return 0;
            }
            return 0;
        }
        if (!entity_owned_for_write(sb, e)) {
            luaL_error(L, "ownership denied: %s entity %u", key.c_str(), ref.owner_id);
            return 0;
        }
        if (key == "Scale" || key == "scale") {
            crumblt::math::Vec3 scl;
            if (!read_vec3_table(L, 3, scl)) { luaL_error(L, "Transform.Scale must be Vector3 {x,y,z}"); return 0; }
            tf->scale = scl;
            return 0;
        }
        if (key == "Rotation" || key == "rotation") {
            if (!lua_istable(L, 3)) { luaL_error(L, "Transform.Rotation must be a table"); return 0; }
            double w = 1.0;
            if (table_get_number(L, 3, "w", w)) {
                double x = 0, y = 0, z = 0;
                table_get_number(L, 3, "x", x); table_get_number(L, 3, "y", y); table_get_number(L, 3, "z", z);
                const double len = std::sqrt(x*x + y*y + z*z + w*w);
                if (len <= 1e-12 || !std::isfinite(len)) { luaL_error(L, "Transform.Rotation quaternion invalid"); return 0; }
                tf->rotation = crumblt::math::Quat(static_cast<float>(x/len), static_cast<float>(y/len),
                                                   static_cast<float>(z/len), static_cast<float>(w/len));
                return 0;
            }
            crumblt::math::Vec3 euler;
            if (!read_vec3_table(L, 3, euler)) { luaL_error(L, "Transform.Rotation must be {x,y,z} (Euler degrees) or quaternion"); return 0; }
            tf->rotation = quat_from_euler_degrees(euler.x, euler.y, euler.z);
            return 0;
        }
        luaL_error(L, "unknown Transform field '%s'", key.c_str());
        return 0;
    }

    if (ref.comp == "Name") {
        if (!require_write("hierarchy_write", "Name")) return 0;
        auto* n = reg->try_get<crumblt::ecs::Name>(e);
        if (!n) { luaL_error(L, "entity has no Name"); return 0; }
        if (key != "Value" && key != "value") { luaL_error(L, "unknown Name field '%s'", key.c_str()); return 0; }
        if (lua_type(L, 3) != LUA_TSTRING) { luaL_error(L, "Name.Value must be a string"); return 0; }
        n->value = lua_tostring(L, 3);
        return 0;
    }
    if (!require_write("hierarchy_write", ref.comp.c_str())) return 0;
    double num = 0.0;
    crumblt::math::Vec3 vec;
    if (ref.comp == "Light") {
        auto* l = reg->try_get<crumblt::ecs::Light>(e);
        if (!l) { luaL_error(L, "entity has no Light"); return 0; }
        if (key == "Enabled" || key == "enabled") {
            if (lua_type(L, 3) != LUA_TBOOLEAN) { luaL_error(L, "Light.Enabled must be a boolean"); return 0; }
            l->enabled = lua_toboolean(L, 3) != 0;
        } else if (key == "Intensity" || key == "intensity") {
            if (lua_type(L, 3) != LUA_TNUMBER) { luaL_error(L, "Light.Intensity must be a number"); return 0; }
            num = lua_tonumber(L, 3);
            if (!std::isfinite(num) || num < 0) { luaL_error(L, "Light.Intensity invalid"); return 0; }
            l->intensity = static_cast<float>(num);
        } else if (key == "Color" || key == "color") {
            if (!read_color_table(L, 3, vec)) { luaL_error(L, "Light.Color must be {r,g,b}"); return 0; }
            l->color = vec;
        } else if (key == "Range" || key == "range") {
            if (lua_type(L, 3) != LUA_TNUMBER) { luaL_error(L, "Light.Range must be a number"); return 0; }
            num = lua_tonumber(L, 3);
            if (!std::isfinite(num) || num <= 0) { luaL_error(L, "Light.Range invalid"); return 0; }
            l->range = static_cast<float>(num);
        } else if (key == "ConeAngle" || key == "cone_angle") {
            if (lua_type(L, 3) != LUA_TNUMBER) { luaL_error(L, "Light.ConeAngle must be a number"); return 0; }
            num = lua_tonumber(L, 3);
            if (!std::isfinite(num) || num < 0 || num > 180) { luaL_error(L, "Light.ConeAngle must be 0..180"); return 0; }
            l->cone_angle = static_cast<float>(num);
        } else { luaL_error(L, "unknown Light field '%s'", key.c_str()); }
        return 0;
    }
    if (ref.comp == "Mesh") {
        auto* m = reg->try_get<crumblt::ecs::Mesh>(e);
        if (!m) { luaL_error(L, "entity has no Mesh"); return 0; }
        if (key == "Asset" || key == "Mesh" || key == "mesh_asset") {
            if (lua_type(L, 3) != LUA_TSTRING) { luaL_error(L, "Mesh.Asset must be a string"); return 0; }
            m->mesh_asset = lua_tostring(L, 3);
        } else if (key == "Material" || key == "material_id") {
            if (lua_type(L, 3) != LUA_TSTRING) { luaL_error(L, "Mesh.Material must be a string"); return 0; }
            m->material_id = lua_tostring(L, 3);
        } else if (key == "Color" || key == "Tint" || key == "tint_color") {
            if (!read_color_table(L, 3, vec)) { luaL_error(L, "Mesh.Color must be {r,g,b}"); return 0; }
            m->tint_color = vec;
        } else if (key == "Visible" || key == "is_visible") {
            if (lua_type(L, 3) != LUA_TBOOLEAN) { luaL_error(L, "Mesh.Visible must be a boolean"); return 0; }
            m->is_visible = lua_toboolean(L, 3) != 0;
        } else if (key == "CastShadows" || key == "cast_shadows") {
            if (lua_type(L, 3) != LUA_TBOOLEAN) { luaL_error(L, "Mesh.CastShadows must be a boolean"); return 0; }
            m->cast_shadows = lua_toboolean(L, 3) != 0;
        } else { luaL_error(L, "unknown Mesh field '%s'", key.c_str()); }
        return 0;
    }
    if (ref.comp == "Sun") {
        auto* s = reg->try_get<crumblt::ecs::SunField>(e);
        if (!s) { luaL_error(L, "entity has no Sun"); return 0; }
        if (key == "Intensity" || key == "intensity") {
            if (lua_type(L, 3) != LUA_TNUMBER) { luaL_error(L, "Sun.Intensity must be a number"); return 0; }
            num = lua_tonumber(L, 3);
            if (!std::isfinite(num) || num < 0) { luaL_error(L, "Sun.Intensity invalid"); return 0; }
            s->intensity = static_cast<float>(num);
        } else if (key == "Color" || key == "color") {
            if (!read_color_table(L, 3, vec)) { luaL_error(L, "Sun.Color must be {r,g,b}"); return 0; }
            s->color = vec;
        } else if (key == "CastShadows" || key == "cast_shadows") {
            if (lua_type(L, 3) != LUA_TBOOLEAN) { luaL_error(L, "Sun.CastShadows must be a boolean"); return 0; }
            s->cast_shadows = lua_toboolean(L, 3) != 0;
        } else if (key == "Direction" || key == "direction") {
            if (!read_vec3_table(L, 3, vec)) { luaL_error(L, "Sun.Direction must be Vector3 {x,y,z}"); return 0; }
            s->direction = vec;
        } else { luaL_error(L, "unknown Sun field '%s'", key.c_str()); }
        return 0;
    }
    if (ref.comp == "PostEffect") {
        auto* p = reg->try_get<crumblt::ecs::PostEffect>(e);
        if (!p) { luaL_error(L, "entity has no PostEffect"); return 0; }
        if (key == "Kind" || key == "kind") {
            if (lua_type(L, 3) != LUA_TSTRING) { luaL_error(L, "PostEffect.Kind must be a string"); return 0; }
            p->kind = lua_tostring(L, 3);
        } else if (key == "Enabled" || key == "enabled") {
            if (lua_type(L, 3) != LUA_TBOOLEAN) { luaL_error(L, "PostEffect.Enabled must be a boolean"); return 0; }
            p->enabled = lua_toboolean(L, 3) != 0;
        } else if (key == "Strength" || key == "strength") {
            if (lua_type(L, 3) != LUA_TNUMBER) { luaL_error(L, "PostEffect.Strength must be a number"); return 0; }
            num = lua_tonumber(L, 3);
            if (!std::isfinite(num)) { luaL_error(L, "PostEffect.Strength invalid"); return 0; }
            p->strength = static_cast<float>(num);
        } else if (key == "Color" || key == "color") {
            if (!read_color_table(L, 3, vec)) { luaL_error(L, "PostEffect.Color must be {r,g,b}"); return 0; }
            p->color = vec;
        } else if (key == "Priority" || key == "priority") {
            if (lua_type(L, 3) != LUA_TNUMBER) { luaL_error(L, "PostEffect.Priority must be a number"); return 0; }
            p->priority = static_cast<int>(lua_tointeger(L, 3));
        } else { luaL_error(L, "unknown PostEffect field '%s'", key.c_str()); }
        return 0;
    }
    if (ref.comp == "Space") {
        auto* sp = reg->try_get<crumblt::ecs::Space>(e);
        if (!sp) { luaL_error(L, "entity has no Space"); return 0; }
        if (key == "Gravity" || key == "gravity") {
            if (!read_vec3_table(L, 3, vec)) { luaL_error(L, "Space.Gravity must be Vector3 {x,y,z}"); return 0; }
            sp->gravity = vec;
        } else if (key == "Name" || key == "name") {
            if (lua_type(L, 3) != LUA_TSTRING) { luaL_error(L, "Space.Name must be a string"); return 0; }
            sp->name = lua_tostring(L, 3);
        } else if (key == "MaxOccupants" || key == "max_occupants") {
            if (lua_type(L, 3) != LUA_TNUMBER) { luaL_error(L, "Space.MaxOccupants must be a number"); return 0; }
            sp->max_occupants = static_cast<uint32_t>(std::max(0, static_cast<int>(lua_tointeger(L, 3))));
        } else { luaL_error(L, "unknown Space field '%s'", key.c_str()); }
        return 0;
    }
    if (ref.comp == "BoxCollider") {
        auto* b = reg->try_get<crumblt::ecs::BoxCollider>(e);
        if (!b) { luaL_error(L, "entity has no BoxCollider"); return 0; }
        if (key == "Center" || key == "center") {
            if (!read_vec3_table(L, 3, vec)) { luaL_error(L, "BoxCollider.Center must be Vector3 {x,y,z}"); return 0; }
            b->center = vec;
        } else if (key == "HalfExtents" || key == "Size" || key == "half_extents") {
            if (!read_vec3_table(L, 3, vec)) { luaL_error(L, "BoxCollider.Size must be Vector3 {x,y,z}"); return 0; }
            b->half_extents = vec;
        } else if (key == "Static" || key == "is_static") {
            if (lua_type(L, 3) != LUA_TBOOLEAN) { luaL_error(L, "BoxCollider.Static must be a boolean"); return 0; }
            b->is_static = lua_toboolean(L, 3) != 0;
        } else { luaL_error(L, "unknown BoxCollider field '%s'", key.c_str()); }
        return 0;
    }
    luaL_error(L, "unknown component field '%s'", key.c_str());
    return 0;
}

// env.has_capability(name) / env.can(name) -> bool. Reports the effective
// capability set the host passed to init(); a null set means the internal
// full-trust harness, which may query any canonical capability but is never
// granted unknown names.
int fn_env_has_capability(lua_State* L) {
    auto* sb = sandbox_of(L);
    if (!sb || lua_gettop(L) < 1) { lua_pushboolean(L, 0); return 1; }
    const char* name = lua_tostring(L, 1);
    bool allowed = false;
    if (name && *name) {
        if (sb->host_ctx.capabilities) {
            allowed = sb->host_ctx.capabilities->find(name) != sb->host_ctx.capabilities->end();
        } else {
            allowed = crumblt::capabilities::is_known_capability(name);
        }
    }
    lua_pushboolean(L, allowed ? 1 : 0);
    return 1;
}

// env.list_capabilities() -> { "name", ... } (sorted, read-only content).
int fn_env_list_capabilities(lua_State* L) {
    auto* sb = sandbox_of(L);
    std::vector<std::string> names;
    if (sb) {
        if (sb->host_ctx.capabilities) {
            names.assign(sb->host_ctx.capabilities->begin(), sb->host_ctx.capabilities->end());
        } else {
            for (const auto& info : crumblt::capabilities::all_capabilities()) {
                names.emplace_back(info.name);
            }
        }
    }
    std::sort(names.begin(), names.end());
    lua_createtable(L, static_cast<int>(names.size()), 0);
    int idx = 1;
    for (const auto& name : names) {
        lua_pushlstring(L, name.data(), name.size());
        lua_rawseti(L, -2, idx++);
    }
    return 1;
}

void bind_host(lua_State* L, LuauSandbox* sb) {
    lua_pushlightuserdata(L, sb);
    lua_setglobal(L, "__crumblt_sandbox__");
    lua_newtable(L);
    auto bind = [&](const char* name, lua_CFunction fn) {
        lua_pushlightuserdata(L, sb);
        lua_pushcclosure(L, fn, name, 1);
        lua_setfield(L, -2, name);
    };
    bind("spawn_prop", fn_spawn_prop);
    bind("set_transform", fn_set_transform);
    bind("get_local_user", fn_get_local_user);
    bind("get_users", fn_get_users);
    bind("get_owned_count", fn_get_owned_count);
    bind("get_owned_entity", fn_get_owned_entity);
    bind("get_entity_x", fn_get_entity_x);
    bind("get_entity_y", fn_get_entity_y);
    bind("get_entity_z", fn_get_entity_z);
    bind("has_capability", fn_env_has_capability);
    bind("can", fn_env_has_capability);
    bind("list_capabilities", fn_env_list_capabilities);
    // ABI v2 host version (mirrors WASM env.api_version()).
    lua_pushinteger(L, static_cast<lua_Integer>(crumblt::capabilities::kScriptAbiVersion));
    lua_setfield(L, -2, "api_version");
    lua_setglobal(L, "env");
    // print/warn: C closures with this sandbox as upvalue 1, same pattern
    // as env.*. Bound after strip_globals ran, before any chunk loads.
    auto bind_global = [&](const char* name, lua_CFunction fn) {
        lua_pushlightuserdata(L, sb);
        lua_pushcclosure(L, fn, name, 1);
        lua_setglobal(L, name);
    };
    bind_global("print", fn_print);
    bind_global("warn", fn_warn);
    bind_global("require", fn_require);
    // Scripting API v2 services table: service nodes (World/Atmosphere/
    // Shared/...). Hidden services (ServerModules/ServerVault on a real
    // client) are simply absent (nil), and PlayerSpace maps to the local
    // player's PlayerStorage[<uid>].
    lua_newtable(L);
    static const struct { const char* field; const char* canonical; } svc_fields[] = {
        {"ServerModules", "ServerScriptStorage"},
        {"ServerScriptStorage", "ServerScriptStorage"},
        {"ServerVault", "ServerStorage"},
        {"ServerStorage", "ServerStorage"},
        {"Shared", "ReplicatedStorage"},
        {"ReplicatedStorage", "ReplicatedStorage"},
        {"World", "Workspace"},
        {"Workspace", "Workspace"},
        {"Atmosphere", "Lighting"},
        {"Lighting", "Lighting"},
        {"Players", "Players"},
        {"StarterGui", "StarterGui"},
        {"StarterPlayer", "StarterPlayer"},
        {"PlayerGui", "PlayerGui"},
    };
    for (const auto& f : svc_fields) {
        if (!sb->service_visible(f.canonical)) continue;
        push_node(L, sb, true, f.canonical, 0);
        lua_setfield(L, -2, f.field);
    }
    if (!sb->player_service.empty() && sb->service_visible(sb->player_service)) {
        push_node(L, sb, true, sb->player_service, 0);
        lua_setfield(L, -2, "PlayerSpace");
    }
    lua_setglobal(L, "services");
}

void strip_globals(lua_State* L) {
    // Never opened: io, os, package (no require/loadstring in sandboxed
    // base either). Defense in depth: nil out anything dangerous that a
    // future lib might add, and remove file/network entry points.
    static const char* const banned[] = {
        "io", "os", "package", "require", "loadstring", "loadfile", "dofile",
        "open", "socket", "load", "loadmodule"
    };
    for (const char* name : banned) {
        lua_pushnil(L);
        lua_setglobal(L, name);
    }
    // print/warn are bound below as sandboxed closures (upvalue = this
    // sandbox) that queue + log lines for the host instead of writing to
    // stdout directly (see emit_output). luau_load runs after this, so
    // script chunks see the closures.
    // getfenv/setfenv/newproxy are escape-adjacent in Luau base; drop them.
    lua_pushnil(L); lua_setglobal(L, "getfenv");
    lua_pushnil(L); lua_setglobal(L, "setfenv");
    lua_pushnil(L); lua_setglobal(L, "newproxy");
}

void refresh_exports(lua_State* L, LuauSandbox* sb) {
    auto has = [&](const char* n) { lua_getglobal(L, n); const bool ok = lua_isfunction(L, -1); lua_pop(L, 1); return ok; };
    sb->has_init = has("init");
    sb->has_on_tick = has("on_tick");
    sb->has_on_user_enter = has("on_user_enter");
    sb->has_on_user_leave = has("on_user_leave");
    sb->has_on_serialize = has("on_serialize");
    sb->has_on_deserialize = has("on_deserialize");
}

bool safe_pcall(lua_State* L, int nargs, int nresults, int errfunc, std::string& out_error) {
    auto* cb = lua_callbacks(L);
    auto* sb = static_cast<LuauSandbox*>(cb ? cb->userdata : nullptr);
    LuauSandbox::HostEntryGuard entry_guard(sb);
    try {
        const int status = lua_pcall(L, nargs, nresults, errfunc);
        if (status != LUA_OK) {
            const char* msg = lua_tostring(L, -1);
            out_error = msg ? msg : "unknown Luau error";
            lua_pop(L, 1);
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        out_error = e.what();
        return false;
    } catch (...) {
        out_error = "unknown Luau exception";
        return false;
    }
}

bool pcall_global(LuauSandbox* sb, const char* name, double arg, bool has_arg, const char* label) {
    // Callbacks run on a managed coroutine so they may yield via task.wait;
    // run_script_callback keeps the old "<label>: <err>" error contract,
    // emits failures at level 2, pumps the task scheduler afterwards, and is
    // exception-guarded against allocation failures under a hard memory cap.
    return run_script_callback(sb, name, arg, has_arg, label);
}

// ModuleScript lookup for require(arg): numeric arg = entity id; string arg =
// exact module_path, then name, then path stem, then "id:<n>", then
// service-qualified "Service.Name" / "Service/Name". Modules living in a
// service that is hidden in this context (e.g. ServerModules on a client) are
// never resolvable.
const ModuleSource* find_module(const LuauSandbox* sb, bool numeric, lua_Integer id, const std::string& key) {
    if (!sb) return nullptr;
    auto visible = [&](const ModuleSource& m) {
        return m.service.empty() || sb->service_visible(m.service);
    };
    auto by_id = [&](uint32_t want) -> const ModuleSource* {
        for (const auto& m : sb->modules) {
            if (m.entity_id == want && want != 0 && visible(m)) return &m;
        }
        return nullptr;
    };
    if (numeric) return id > 0 ? by_id(static_cast<uint32_t>(id)) : nullptr;
    for (const auto& m : sb->modules) if (!m.path.empty() && m.path == key && visible(m)) return &m;
    for (const auto& m : sb->modules) if (!m.name.empty() && m.name == key && visible(m)) return &m;
    // Service-qualified Roblox-style reference: "sm.MyModule",
    // "ServerModules.MyModule", "shared.Foo", "World.Bar", "Shared/Config".
    size_t sep = key.find('.');
    const size_t slash = key.find('/');
    if (slash != std::string::npos && (sep == std::string::npos || slash < sep)) sep = slash;
    if (sep != std::string::npos && sep > 0 && sep + 1 < key.size()) {
        std::string svc;
        if (crumblt::ecs::resolve_service_token(key.substr(0, sep), svc) && sb->service_visible(svc)) {
            const std::string rest = key.substr(sep + 1);
            for (const auto& m : sb->modules) {
                if (m.name == rest && !m.service.empty() && m.service == svc) return &m;
            }
            for (const auto& m : sb->modules) {
                if (!m.path.empty() && m.path == rest && !m.service.empty() && m.service == svc) return &m;
            }
        }
    }
    for (const auto& m : sb->modules) {
        if (m.path.empty() || !visible(m)) continue;
        const std::string stem = std::filesystem::path(m.path).stem().string();
        if (!stem.empty() && stem == key) return &m;
    }
    if (key.rfind("id:", 0) == 0) {
        try { return by_id(static_cast<uint32_t>(std::stoul(key.substr(3)))); } catch (...) { return nullptr; }
    }
    return nullptr;
}

int require_fail(lua_State* L, LuauSandbox* sb, const std::string& msg) {
    if (sb) emit_output(sb, 2, "require: " + msg);
    luaL_error(L, "require: %s", msg.c_str());
    return 0;
}

struct ScriptTargetInfo {
    uint32_t id{0};
    std::string context;
    std::string service;
};

bool script_context_canonical(const crumblt::ecs::Script& sc, std::string& out) {
    if (sc.is_module) { out = "Module"; return true; }
    crumblt::ecs::ScriptContext ctx = crumblt::ecs::ScriptContext::Server;
    if (sc.script_context.empty()) { out = "Server"; return true; }
    if (!crumblt::ecs::script_context_from_name(sc.script_context, ctx)) return false;
    out = crumblt::ecs::script_context_name(ctx);
    return true;
}

bool find_script_target(const LuauSandbox* sb, bool numeric, lua_Integer id, const std::string& key,
                        ScriptTargetInfo& out) {
    if (!sb || !sb->host_ctx.registry) return false;
    const auto& reg = *sb->host_ctx.registry;
    auto visible_entity = [&](entt::entity e) {
        const std::string svc = canonical_entity_service(reg, e);
        return sb->service_visible(svc);
    };
    auto consider = [&](entt::entity e, bool& found, uint32_t& best) {
        if (!visible_entity(e)) return;
        const uint32_t eid = static_cast<uint32_t>(e);
        if (!found || eid < best) {
            best = eid;
            found = true;
        }
    };
    bool found = false;
    uint32_t best = 0;
    if (numeric) {
        const auto e = node_entity(sb, static_cast<uint32_t>(id));
        if (e == entt::null) return false;
        const auto* sc = reg.try_get<crumblt::ecs::Script>(e);
        if (!sc) return false;
        std::string ctx;
        if (!script_context_canonical(*sc, ctx) || ascii_lower(ctx) == "module") return false;
        out.id = static_cast<uint32_t>(e);
        out.context = ctx;
        out.service = canonical_entity_service(reg, e);
        return true;
    }
    auto matches_key = [&](entt::entity e, const crumblt::ecs::Script& sc, const std::string& k) {
        const std::string svc = canonical_entity_service(reg, e);
        const std::string name = entity_name_str(reg, e);
        if (!name.empty() && name == k) return true;
        if (!sc.module_path.empty() && sc.module_path == k) return true;
        if (!sc.module_path.empty() && std::filesystem::path(sc.module_path).stem().string() == k) return true;
        size_t sep = k.find('.');
        const size_t slash = k.find('/');
        if (slash != std::string::npos && (sep == std::string::npos || slash < sep)) sep = slash;
        if (sep != std::string::npos && sep > 0 && sep + 1 < k.size()) {
            std::string token;
            if (crumblt::ecs::resolve_service_token(k.substr(0, sep), token) &&
                crumblt::ecs::canonical_service_name(token) == svc) {
                const std::string rest = k.substr(sep + 1);
                if (name == rest) return true;
                if (!sc.module_path.empty() && (sc.module_path == rest ||
                    std::filesystem::path(sc.module_path).stem().string() == rest)) return true;
            }
        }
        return false;
    };
    for (auto [e, sc] : reg.view<const crumblt::ecs::Script>().each()) {
        if (!sc.is_active) continue;
        std::string ctx;
        if (!script_context_canonical(sc, ctx) || ascii_lower(ctx) == "module") continue;
        if (matches_key(e, sc, key)) consider(e, found, best);
    }
    if (!found) return false;
    const auto be = static_cast<entt::entity>(best);
    const auto* sc = reg.try_get<crumblt::ecs::Script>(be);
    if (!sc) return false;
    std::string ctx;
    if (!script_context_canonical(*sc, ctx)) return false;
    out.id = best;
    out.context = ctx;
    out.service = canonical_entity_service(reg, be);
    return true;
}

int fn_require(lua_State* L) {
    auto* sb = sandbox_of(L);
    if (!sb) { luaL_error(L, "require: no sandbox"); return 0; }
    const bool plugin_mode = sb->host_ctx.plugin_instance != nullptr;
    const bool plugin_pkg_only = plugin_mode && !sb->has_object_capability("call_scripts");
    if (!sb->has_object_capability("call_scripts") && !plugin_mode)
        return require_fail(L, sb, "capability denied: call_scripts");
    bool numeric = false;
    lua_Integer numeric_id = 0;
    std::string key;
    const int t = lua_type(L, 1);
    if (t == LUA_TNUMBER) {
        numeric = true;
        numeric_id = lua_tointeger(L, 1);
        key = "id:" + std::to_string(static_cast<long long>(numeric_id));
    } else if (t == LUA_TSTRING) {
        key = lua_tostring(L, 1);
    } else if (t == LUA_TTABLE) {
        NodeInfo node;
        bool is_node = read_node(L, 1, node);
        if (is_node) {
            if (node.is_service) {
                return require_fail(L, sb, "expected a ModuleScript node, got a service");
            }
            numeric = true;
            numeric_id = static_cast<lua_Integer>(node.id);
            key = "id:" + std::to_string(static_cast<long long>(numeric_id));
        } else {
            // Legacy shallow module handle from services.<Service>.<Name>.
            lua_getfield(L, 1, "__crumblt_module_id");
            if (lua_isnumber(L, -1)) {
                numeric = true;
                numeric_id = lua_tointeger(L, -1);
                key = "id:" + std::to_string(static_cast<long long>(numeric_id));
            }
            lua_pop(L, 1);
            if (!numeric) {
                return require_fail(L, sb, "expected an entity id (number), a module name/path (string), or a node handle");
            }
        }
    } else {
        return require_fail(L, sb, "expected an entity id (number), a module name/path (string), or a node handle");
    }

    ModuleSource temp_mod;
    const ModuleSource* mod = find_module(sb, numeric, numeric_id, key);
    if (!mod && numeric && numeric_id > 0) {
        // Registry-backed ModuleScript node that was not registered explicitly
        // (e.g. a module created/resolved through the scene object model).
        const auto* reg = sb->host_ctx.registry;
        const auto e = node_entity(sb, static_cast<uint32_t>(numeric_id));
        if (reg && e != entt::null) {
            const auto* sc = reg->try_get<crumblt::ecs::Script>(e);
            if (sc) {
                const bool is_mod = sc->is_module || sc->script_context == "Module";
                const std::string svc = canonical_entity_service(*reg, e);
                if (is_mod && sc->runtime == "luau" && sb->service_visible(svc)) {
                    temp_mod.name = entity_name_str(*reg, e);
                    temp_mod.path = sc->module_path;
                    temp_mod.runtime = sc->runtime;
                    temp_mod.source = sc->script_source;
                    temp_mod.entity_id = static_cast<uint32_t>(numeric_id);
                    temp_mod.service = svc;
                    mod = &temp_mod;
                }
            }
        }
    }
    if (!mod) {
        // Plugin sandboxes may require modules bundled inside their own
        // package only; scene ModuleScripts are never reachable this way.
        if (plugin_pkg_only) return require_fail(L, sb, "module '" + key + "' not found");
        ScriptTargetInfo target;
        if (find_script_target(sb, numeric, numeric_id, key, target)) {
            const std::string caller = ascii_lower(sb->caller_context);
            const std::string tgt = ascii_lower(target.context);
            if (!context_allows_require_script(sb->caller_context, target.context, target.service,
                                               sb->bridge_server_instance)) {
                return require_fail(L, sb, "require_denied: " + caller + " cannot require " + tgt);
            }
            const auto cached_script = sb->script_require_refs.find(target.id);
            if (cached_script != sb->script_require_refs.end()) {
                lua_getref(L, cached_script->second);
                return 1;
            }
            push_script_proxy(L, sb, target.id);
            const int ref = lua_ref(L, -1);
            lua_pop(L, 1);
            sb->script_require_refs[target.id] = ref;
            lua_getref(L, ref);
            return 1;
        }
        return require_fail(L, sb, "module '" + key + "' not found");
    }
    if (!context_allows_require_script(sb->caller_context, "Module", mod->service, sb->bridge_server_instance)) {
        const std::string caller = ascii_lower(sb->caller_context);
        return require_fail(L, sb, "require_denied: " + caller + " cannot require module");
    }
    const std::string display = !mod->path.empty() ? mod->path : (!mod->name.empty() ? mod->name : key);
    if (mod->runtime != "luau") {
        return require_fail(L, sb, "module '" + display + "' uses runtime '" + mod->runtime +
                                   "'; only Luau modules can be required");
    }
    // Cache key prefers module_path, then name, then id.
    std::string cache_key = !mod->path.empty() ? mod->path : (!mod->name.empty() ? mod->name : key);
    auto cached = sb->module_refs.find(cache_key);
    if (cached != sb->module_refs.end()) {
        lua_getref(L, cached->second);
        return 1;
    }
    if (sb->module_loading.count(cache_key) != 0) {
        return require_fail(L, sb, "cyclic module dependency on '" + display + "'");
    }
    if (sb->max_module_depth != 0 && sb->module_loading.size() >= sb->max_module_depth) {
        return require_fail(L, sb, "module nesting limit reached (" +
                                   std::to_string(sb->max_module_depth) + ")");
    }
    struct LoadGuard {
        std::unordered_set<std::string>& loading;
        std::string key;
        ~LoadGuard() { loading.erase(key); }
    } guard{sb->module_loading, cache_key};
    sb->module_loading.insert(cache_key);

    Luau::CompileOptions opts;
    opts.optimizationLevel = 1;
    opts.debugLevel = 1;
    std::string bytecode;
    try {
        bytecode = Luau::compile(mod->source, opts);
    } catch (const Luau::CompileError& e) {
        return require_fail(L, sb, "module '" + display + "': compile error: " + e.what());
    }
    if (bytecode.empty()) {
        return require_fail(L, sb, "module '" + display + "': empty bytecode");
    }
    // Fresh module environment: reads fall through to globals via __index,
    // writes stay local to the module (does not pollute _G).
    lua_newtable(L);
    lua_newtable(L);
    lua_pushvalue(L, LUA_GLOBALSINDEX);
    lua_setfield(L, -2, "__index");
    lua_setmetatable(L, -2);
    const int env_index = lua_gettop(L);
    const std::string chunk_name = "@" + display;
    int status = LUA_OK;
    try {
        status = luau_load(L, chunk_name.c_str(), bytecode.data(), bytecode.size(), env_index);
    } catch (const std::exception& e) {
        return require_fail(L, sb, "module '" + display + "': load error: " + e.what());
    }
    if (status != LUA_OK) {
        const char* msg = lua_tostring(L, -1);
        std::string err = msg ? msg : "unknown load error";
        return require_fail(L, sb, "module '" + display + "': load error: " + err);
    }
    // Keep the module env on the stack under the chunk (stack: arg, env, chunk):
    // it doubles as the implied exports table when the module has no return.
    std::string perr;
    if (!safe_pcall(L, 0, 1, 0, perr)) {
        return require_fail(L, sb, "module '" + display + "': " + perr);
    }
    if (lua_isnil(L, -1)) {
        // Roblox-style ModuleScript: no explicit return -> the module's own
        // globals (e.g. "function init() ... end") become the exports table.
        lua_pop(L, 1);
        lua_pushvalue(L, env_index);
    }
    const int ref = lua_ref(L, -1);
    lua_pop(L, 1);
    sb->module_refs[cache_key] = ref;
    lua_getref(L, ref);
    return 1;
}


} // namespace

namespace {

std::vector<LuauSandbox*> runtime_event_targets(LuauSandbox* sb) {
    std::vector<LuauSandbox*> out;
    auto add = [&](LuauSandbox* s) {
        if (!s || !s->L) return;
        if (std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
    };
    add(sb);
    if (sb && sb->bridge) {
        std::vector<uint32_t> keys;
        keys.reserve(sb->bridge->peers.size());
        for (const auto& kv : sb->bridge->peers) keys.push_back(kv.first);
        std::sort(keys.begin(), keys.end());
        for (uint32_t k : keys) {
            auto it = sb->bridge->peers.find(k);
            if (it != sb->bridge->peers.end()) add(it->second.sandbox);
        }
    }
    return out;
}

bool runtime_fire_node_event(lua_State* L, LuauSandbox* t, const std::string& key, int argpos) {
    if (!L || !t) return false;
    // Only events that actually reach a listener count against the per-tick
    // budget; unobserved ChildAdded/DescendantAdded notifications must not
    // starve the ones a script subscribed to.
    auto it = t->signal_states.find(key);
    if (it == t->signal_states.end() || it->second.listeners.empty()) return true;
    if (t->child_events_this_tick >= 64) {
        if (!t->child_event_warned) {
            t->child_event_warned = true;
            emit_output(t, 1, "instance event rate limit exceeded (64 per tick)");
        }
        return false;
    }
    signal_fire(L, t, key, key, argpos, 1);
    ++t->child_events_this_tick;
    return true;
}

void runtime_notify_child(LuauSandbox* sb, uint32_t parent_id, uint32_t child_id, bool added) {
    if (!sb) return;
    const std::vector<LuauSandbox*> targets = runtime_event_targets(sb);
    const crumblt::Registry* reg = sb->host_ctx.registry;

    std::string child_name;
    std::string parent_key;
    std::vector<std::string> ancestor_keys;
    if (parent_id != 0) {
        parent_key = "e:" + std::to_string(parent_id);
    } else {
        std::string svc = "Workspace";
        if (reg) {
            const auto ce = node_entity(sb, child_id);
            if (ce != entt::null) {
                if (const auto* pl = reg->try_get<crumblt::ecs::Placement>(ce)) {
                    svc = crumblt::ecs::canonical_service_name(pl->service);
                }
            }
        }
        parent_key = "s:" + svc;
    }
    if (reg) {
        const auto ce = node_entity(sb, child_id);
        if (ce != entt::null) child_name = entity_name_str(*reg, ce);
    }
    ancestor_keys.push_back(parent_key);
    if (parent_id != 0 && reg) {
        uint32_t cur = parent_id;
        for (int guard = 0; guard < 64; ++guard) {
            const auto pe = node_entity(sb, cur);
            if (pe == entt::null) break;
            const auto* pl = reg->try_get<crumblt::ecs::Placement>(pe);
            if (!pl) {
                const std::string key = "s:Workspace";
                if (std::find(ancestor_keys.begin(), ancestor_keys.end(), key) == ancestor_keys.end())
                    ancestor_keys.push_back(key);
                break;
            }
            const std::string svc = crumblt::ecs::canonical_service_name(pl->service);
            if (pl->has_parent && pl->parent_id != 0 && pl->parent_id != cur) {
                cur = pl->parent_id;
                const std::string key = "e:" + std::to_string(cur);
                if (std::find(ancestor_keys.begin(), ancestor_keys.end(), key) == ancestor_keys.end())
                    ancestor_keys.push_back(key);
            } else {
                const std::string key = "s:" + svc;
                if (std::find(ancestor_keys.begin(), ancestor_keys.end(), key) == ancestor_keys.end())
                    ancestor_keys.push_back(key);
                break;
            }
        }
    }

    const std::string child_event = added ? "ChildAdded" : "ChildRemoved";
    const std::string desc_event = added ? "DescendantAdded" : "DescendantRemoved";
    for (LuauSandbox* t : targets) {
        if (!t || !t->L) continue;
        lua_State* L = t->L;
        const int base = lua_gettop(L);
        try {
            push_node(L, t, false, "", child_id);
            const int argpos = lua_gettop(L);
            const std::string ck = "node:" + parent_key + ":" + child_event;
            if (runtime_fire_node_event(L, t, ck, argpos)) {
                for (const std::string& ak : ancestor_keys) {
                    const std::string dk = "node:" + ak + ":" + desc_event;
                    if (!runtime_fire_node_event(L, t, dk, argpos)) break;
                }
            }
            if (added) {
                wake_signal_waiters(L, t, "wfc:" + parent_key + ":" + child_name, argpos, 1);
            }
            lua_settop(L, base);
        } catch (...) {
            try { lua_settop(L, base); } catch (...) {}
        }
    }
}


// ============================================================================
// M5 GUI Luau API: instance metatables, properties, methods, signals, focus,
// TweenService:Create for GUI instances and per-tick event dispatch.
// ============================================================================

namespace gui = crumblt::gui;

gui::GuiScriptHost* gui_host_of(LuauSandbox* sb) {
    return sb ? sb->gui_host() : nullptr;
}

// ---- Enum metadata (mirrors gui::enums ids and Enum.* in luau_stdlib) ------

struct GuiEnumInfo {
    const char* type_name;
    const char* const* names;
    int count;
};

template <size_t N>
constexpr int gui_enum_count(const char* const (&)[N]) { return static_cast<int>(N); }

const char* const kGuiTextXAlign[] = {"Left", "Right", "Center"};
const char* const kGuiTextYAlign[] = {"Top", "Center", "Bottom"};
const char* const kGuiHAlign[] = {"Left", "Center", "Right"};
const char* const kGuiVAlign[] = {"Top", "Center", "Bottom"};
const char* const kGuiScaleType[] = {"Stretch", "Slice", "Tile", "Fit"};
const char* const kGuiSortOrder[] = {"LayoutOrder", "Name", "Index"};
const char* const kGuiFillDir[] = {"Horizontal", "Vertical"};
const char* const kGuiAutoSize[] = {"None", "X", "Y", "XY"};
const char* const kGuiMouseFilter[] = {"Stop", "Pass", "Ignore"};
const char* const kGuiZIndexBehavior[] = {"Sibling", "Global"};
const char* const kGuiAspectType[] = {"FitWithinMaxSize", "ScaleWithParentSize"};
const char* const kGuiDominantAxis[] = {"Width", "Height"};
const char* const kGuiSafeArea[] = {"None", "Fullscreen", "Legacy"};
const char* const kGuiTextTruncate[] = {"None", "AtEnd", "SplitWord"};
const char* const kGuiResample[] = {"Default", "Pixelated"};
const char* const kGuiAutoCanvas[] = {"None", "X", "Y", "XY"};
const char* const kGuiFace[] = {"Front", "Back", "Left", "Right", "Top", "Bottom"};
const char* const kGuiSizingMode[] = {"FixedSize", "PixelsPerStud"};

const GuiEnumInfo* gui_enum_for_prop(const std::string& prop) {
    static const GuiEnumInfo infos[] = {
        {"TextXAlignment", kGuiTextXAlign, gui_enum_count(kGuiTextXAlign)},
        {"TextYAlignment", kGuiTextYAlign, gui_enum_count(kGuiTextYAlign)},
        {"HorizontalAlignment", kGuiHAlign, gui_enum_count(kGuiHAlign)},
        {"VerticalAlignment", kGuiVAlign, gui_enum_count(kGuiVAlign)},
        {"ScaleType", kGuiScaleType, gui_enum_count(kGuiScaleType)},
        {"SortOrder", kGuiSortOrder, gui_enum_count(kGuiSortOrder)},
        {"FillDirection", kGuiFillDir, gui_enum_count(kGuiFillDir)},
        {"AutomaticSize", kGuiAutoSize, gui_enum_count(kGuiAutoSize)},
        {"MouseFilter", kGuiMouseFilter, gui_enum_count(kGuiMouseFilter)},
        {"ZIndexBehavior", kGuiZIndexBehavior, gui_enum_count(kGuiZIndexBehavior)},
        {"AspectType", kGuiAspectType, gui_enum_count(kGuiAspectType)},
        {"DominantAxis", kGuiDominantAxis, gui_enum_count(kGuiDominantAxis)},
        {"SafeAreaCompatibility", kGuiSafeArea, gui_enum_count(kGuiSafeArea)},
        {"TextTruncate", kGuiTextTruncate, gui_enum_count(kGuiTextTruncate)},
        {"ResampleMode", kGuiResample, gui_enum_count(kGuiResample)},
        {"AutomaticCanvasSize", kGuiAutoCanvas, gui_enum_count(kGuiAutoCanvas)},
        {"Face", kGuiFace, gui_enum_count(kGuiFace)},
        {"SizingMode", kGuiSizingMode, gui_enum_count(kGuiSizingMode)},
    };
    for (const auto& info : infos) {
        if (prop == info.type_name) return &info;
    }
    return nullptr;
}

void push_gui_enum_item(lua_State* L, const GuiEnumInfo* info, int value) {
    if (!info || value < 0 || value >= info->count) {
        lua_pushnumber(L, static_cast<double>(value));
        return;
    }
    lua_getglobal(L, "Enum");
    if (!lua_istable(L, -1)) { lua_pop(L, 1); lua_pushnumber(L, static_cast<double>(value)); return; }
    lua_getfield(L, -1, info->type_name);
    if (!lua_istable(L, -1)) { lua_pop(L, 2); lua_pushnumber(L, static_cast<double>(value)); return; }
    lua_getfield(L, -1, info->names[value]);
    lua_remove(L, -2);
    lua_remove(L, -2);
    if (lua_isnil(L, -1)) {
        lua_pop(L, 1);
        lua_pushnumber(L, static_cast<double>(value));
    }
}

// ---- Value conversion: GuiValue <-> Lua -----------------------------------

bool gui_field_num(lua_State* L, int idx, const char* name, double& out) {
    lua_getfield(L, idx, name);
    const bool ok = lua_type(L, -1) == LUA_TNUMBER;
    if (ok) out = static_cast<double>(lua_tonumber(L, -1));
    lua_pop(L, 1);
    return ok;
}

bool gui_field_num2(lua_State* L, int idx, const char* a, const char* b, double& out) {
    return gui_field_num(L, idx, a, out) || gui_field_num(L, idx, b, out);
}

bool gui_read_udim_at(lua_State* L, int idx, double& scale, double& offset) {
    const bool s = gui_field_num2(L, idx, "Scale", "scale", scale);
    const bool o = gui_field_num2(L, idx, "Offset", "offset", offset);
    return s && o && std::isfinite(scale) && std::isfinite(offset);
}

bool gui_read_vec2_at(lua_State* L, int idx, double& x, double& y) {
    const bool hx = gui_field_num2(L, idx, "x", "X", x);
    const bool hy = gui_field_num2(L, idx, "y", "Y", y);
    return hx && hy && std::isfinite(x) && std::isfinite(y);
}

bool gui_read_udim2_at(lua_State* L, int idx, gui::GuiUDim2& out) {
    if (!lua_istable(L, idx) && !lua_isuserdata(L, idx)) return false;
    double xs = 0, xo = 0, ys = 0, yo = 0;
    lua_getfield(L, idx, "X");
    bool have_x = false;
    if (lua_istable(L, -1) || lua_isuserdata(L, -1)) {
        have_x = gui_read_udim_at(L, lua_gettop(L), xs, xo);
    }
    lua_pop(L, 1);
    if (have_x) {
        lua_getfield(L, idx, "Y");
        bool have_y = false;
        if (lua_istable(L, -1) || lua_isuserdata(L, -1)) {
            have_y = gui_read_udim_at(L, lua_gettop(L), ys, yo);
        }
        lua_pop(L, 1);
        if (!have_y) return false;
        out.x.scale = static_cast<float>(xs);
        out.x.offset = static_cast<float>(xo);
        out.y.scale = static_cast<float>(ys);
        out.y.offset = static_cast<float>(yo);
        return true;
    }
    // Plain array fallback: {xScale, xOffset, yScale, yOffset}.
    if (lua_istable(L, idx)) {
        double v[4] = {0, 0, 0, 0};
        for (int i = 1; i <= 4; ++i) {
            lua_rawgeti(L, idx, i);
            if (lua_type(L, -1) != LUA_TNUMBER) { lua_pop(L, 1); return false; }
            v[i - 1] = static_cast<double>(lua_tonumber(L, -1));
            lua_pop(L, 1);
        }
        if (!std::isfinite(v[0]) || !std::isfinite(v[1]) || !std::isfinite(v[2]) || !std::isfinite(v[3])) return false;
        out.x.scale = static_cast<float>(v[0]);
        out.x.offset = static_cast<float>(v[1]);
        out.y.scale = static_cast<float>(v[2]);
        out.y.offset = static_cast<float>(v[3]);
        return true;
    }
    return false;
}

// Reads a Lua value into a GuiValue for the given property kind. Accepts
// EnumItems (their .Value) for enum/number properties.
bool gui_value_from_lua(lua_State* L, int idx, gui::PropKind kind, const std::string& prop,
                        gui::GuiValue& out, std::string& err) {
    switch (kind) {
        case gui::PropKind::Bool: {
            if (lua_type(L, idx) != LUA_TBOOLEAN) { err = "expected a boolean for " + prop; return false; }
            out = gui::GuiValue::make_bool(lua_toboolean(L, idx) != 0);
            return true;
        }
        case gui::PropKind::Number: {
            if (lua_type(L, idx) == LUA_TNUMBER) {
                const double n = static_cast<double>(lua_tonumber(L, idx));
                if (!std::isfinite(n)) { err = prop + " must be a finite number"; return false; }
                out = gui::GuiValue::make_number(n);
                return true;
            }
            if (lua_istable(L, idx) || lua_isuserdata(L, idx)) {
                double n = 0.0;
                if (gui_field_num(L, idx, "Value", n) || gui_field_num(L, idx, "value", n)) {
                    if (!std::isfinite(n)) { err = prop + " must be a finite number"; return false; }
                    const GuiEnumInfo* expected = gui_enum_for_prop(prop);
                    if (expected) {
                        lua_getfield(L, idx, "EnumType");
                        const bool has_type = lua_type(L, -1) == LUA_TSTRING;
                        const std::string got = has_type ? lua_tostring(L, -1) : std::string();
                        lua_pop(L, 1);
                        if (has_type && got != expected->type_name) {
                            err = prop + " expects Enum." + expected->type_name;
                            return false;
                        }
                    }
                    out = gui::GuiValue::make_number(n);
                    return true;
                }
            }
            err = prop + " expects a number or EnumItem";
            return false;
        }
        case gui::PropKind::String: {
            if (lua_type(L, idx) != LUA_TSTRING) { err = prop + " expects a string"; return false; }
            size_t len = 0;
            const char* s = lua_tolstring(L, idx, &len);
            out = gui::GuiValue::make_string(std::string(s ? s : "", len));
            return true;
        }
        case gui::PropKind::Color3: {
            if (!lua_istable(L, idx) && !lua_isuserdata(L, idx)) { err = prop + " expects a Color3"; return false; }
            double r = 0, g = 0, b = 0;
            const bool hr = gui_field_num2(L, idx, "r", "R", r);
            const bool hg = gui_field_num2(L, idx, "g", "G", g);
            const bool hb = gui_field_num2(L, idx, "b", "B", b);
            if (!hr || !hg || !hb || !std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) {
                err = prop + " expects a Color3";
                return false;
            }
            out = gui::GuiValue::make_color(gui::GuiColor3{static_cast<float>(r), static_cast<float>(g), static_cast<float>(b)});
            return true;
        }
        case gui::PropKind::Vector2: {
            if (!lua_istable(L, idx) && !lua_isuserdata(L, idx)) { err = prop + " expects a Vector2"; return false; }
            double x = 0, y = 0;
            if (!gui_read_vec2_at(L, idx, x, y)) { err = prop + " expects a Vector2"; return false; }
            out = gui::GuiValue::make_vec2(gui::GuiVec2{static_cast<float>(x), static_cast<float>(y)});
            return true;
        }
        case gui::PropKind::UDim: {
            if (!lua_istable(L, idx) && !lua_isuserdata(L, idx)) { err = prop + " expects a UDim"; return false; }
            double s = 0, o = 0;
            if (!gui_read_udim_at(L, idx, s, o)) { err = prop + " expects a UDim"; return false; }
            out = gui::GuiValue::make_udim(gui::GuiUDim{static_cast<float>(s), static_cast<float>(o)});
            return true;
        }
        case gui::PropKind::UDim2: {
            gui::GuiUDim2 u;
            if (!gui_read_udim2_at(L, idx, u)) { err = prop + " expects a UDim2"; return false; }
            out = gui::GuiValue::make_udim2(u);
            return true;
        }
        default:
            err = prop + " is not a settable property";
            return false;
    }
}

void gui_push_ctor(lua_State* L, const char* ctor, const double* args, int nargs) {
    lua_getglobal(L, ctor);
    lua_getfield(L, -1, "new");
    for (int i = 0; i < nargs; ++i) lua_pushnumber(L, args[i]);
    lua_call(L, nargs, 1);
    lua_remove(L, -2);
}

void gui_push_value(lua_State* L, const std::string& prop, const gui::GuiValue& v) {
    switch (v.kind) {
        case gui::PropKind::Bool:
            lua_pushboolean(L, v.b ? 1 : 0);
            break;
        case gui::PropKind::Number: {
            const GuiEnumInfo* info = gui_enum_for_prop(prop);
            if (info) push_gui_enum_item(L, info, static_cast<int>(v.n));
            else lua_pushnumber(L, v.n);
            break;
        }
        case gui::PropKind::String:
            lua_pushlstring(L, v.s.data(), v.s.size());
            break;
        case gui::PropKind::Color3: {
            const double a[3] = {v.color.r, v.color.g, v.color.b};
            gui_push_ctor(L, "Color3", a, 3);
            break;
        }
        case gui::PropKind::Vector2: {
            const double a[2] = {v.v2.x, v.v2.y};
            gui_push_ctor(L, "Vector2", a, 2);
            break;
        }
        case gui::PropKind::UDim: {
            const double a[2] = {v.u.scale, v.u.offset};
            gui_push_ctor(L, "UDim", a, 2);
            break;
        }
        case gui::PropKind::UDim2: {
            const double a[4] = {v.u2.x.scale, v.u2.x.offset, v.u2.y.scale, v.u2.y.offset};
            gui_push_ctor(L, "UDim2", a, 4);
            break;
        }
        default:
            lua_pushnil(L);
            break;
    }
}

// ---- Instance cache + host connection bookkeeping --------------------------

bool read_gui_handle(lua_State* L, int idx, int32_t& out) {
    if (!lua_istable(L, idx)) return false;
    lua_pushliteral(L, "__crumblt_gui_handle");
    lua_rawget(L, idx);
    const bool ok = lua_type(L, -1) == LUA_TNUMBER;
    if (ok) out = static_cast<int32_t>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    return ok;
}

bool is_gui_instance_table(lua_State* L, int idx) {
    if (!lua_istable(L, idx)) return false;
    lua_pushliteral(L, "__crumblt_gui");
    lua_rawget(L, idx);
    const bool ok = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    return ok;
}

bool push_gui_instance(lua_State* L, LuauSandbox* sb, int32_t handle);
std::string gui_class_or_error(lua_State* L, LuauSandbox* sb, int32_t handle);

void push_gui_signal(lua_State* L, LuauSandbox* sb, int32_t handle, const std::string& event, const std::string& key);

bool gui_has_listeners_with_prefix(const LuauSandbox* sb, const std::string& prefix) {
    if (!sb) return false;
    for (const auto& kv : sb->signal_states) {
        if (kv.first.rfind(prefix, 0) == 0 && !kv.second.listeners.empty()) return true;
    }
    return false;
}

size_t gui_listener_count(const LuauSandbox* sb) {
    if (!sb) return 0;
    size_t n = 0;
    for (const auto& kv : sb->signal_states) {
        if (kv.first.rfind("gui:", 0) == 0) n += kv.second.listeners.size();
    }
    return n;
}

int32_t gui_ensure_host_conn(LuauSandbox* sb, int32_t handle, const std::string& event) {
    auto* host = gui_host_of(sb);
    if (!host) return -static_cast<int32_t>(gui::GuiScriptError::InvalidState);
    const std::string ck = std::to_string(handle) + ":" + event;
    auto it = sb->gui_host_conns.find(ck);
    if (it != sb->gui_host_conns.end()) return it->second;
    const int32_t conn = host->connect(handle, event);
    if (conn > 0) sb->gui_host_conns[ck] = conn;
    return conn;
}

void gui_sync_host_conn(LuauSandbox* sb, int32_t handle, const std::string& event) {
    auto* host = gui_host_of(sb);
    if (!host) return;
    const std::string ck = std::to_string(handle) + ":" + event;
    auto it = sb->gui_host_conns.find(ck);
    if (it == sb->gui_host_conns.end()) return;
    const std::string prefix = "gui:" + std::to_string(handle) + ":" + event;
    if (gui_has_listeners_with_prefix(sb, prefix)) return;
    host->disconnect(it->second);
    sb->gui_host_conns.erase(it);
}

void gui_after_listener_removed(lua_State* L, LuauSandbox* sb, const std::string& key) {
    (void)L;
    if (!sb) return;
    if (key.rfind("gui:", 0) != 0) return;
    const size_t h_end = key.find(':', 4);
    if (h_end == std::string::npos) return;
    int32_t handle = 0;
    try { handle = static_cast<int32_t>(std::stoi(key.substr(4, h_end - 4))); } catch (...) { return; }
    if (handle <= 0) return;
    size_t e_end = key.find(':', h_end + 1);
    const std::string event = (e_end == std::string::npos) ? key.substr(h_end + 1)
                                                           : key.substr(h_end + 1, e_end - h_end - 1);
    if (event.empty()) return;
    gui_sync_host_conn(sb, handle, event);
}

// ---- Signal object ---------------------------------------------------------

int fn_gui_signal_tostring(lua_State* L) { lua_pushliteral(L, "GuiSignal"); return 1; }

int fn_gui_connect(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    auto* host = gui_host_of(sb);
    if (!sb || !host) { luaL_error(L, "Connect: GUI is not available"); return 0; }
    const char* key_ptr = lua_tostring(L, lua_upvalueindex(2));
    const std::string key = key_ptr ? key_ptr : std::string();
    const int32_t handle = static_cast<int32_t>(lua_tointeger(L, lua_upvalueindex(3)));
    const char* base_ptr = lua_tostring(L, lua_upvalueindex(4));
    const std::string base_event = base_ptr ? base_ptr : std::string();
    const bool once = lua_toboolean(L, lua_upvalueindex(5)) != 0;
    const int fn_idx = lua_isfunction(L, 1) ? 1 : 2;
    if (!lua_isfunction(L, fn_idx)) {
        luaL_error(L, "%s: expected a function", once ? "Once" : "Connect");
        return 0;
    }
    if (key.empty() || base_event.empty()) {
        luaL_error(L, "Connect: invalid GUI signal");
        return 0;
    }
    const size_t limit = host->runtime() ? host->runtime()->document().limits.max_listeners_per_script : size_t(256);
    if (gui_listener_count(sb) >= limit ||
        sb->total_signal_entries() >= sb->max_signal_listeners) {
        luaL_error(L, "ERR_LIMIT: maximum GUI listeners per script");
        return 0;
    }
    const int32_t conn = gui_ensure_host_conn(sb, handle, base_event);
    if (conn <= 0) {
        const std::string e = host->last_error();
        luaL_error(L, "Connect: %s", e.empty() ? "ERR_INVALID_HANDLE" : e.c_str());
        return 0;
    }
    lua_pushvalue(L, fn_idx);
    const int ref = lua_ref(L, -1);
    lua_pop(L, 1);
    const int id = sb->next_listener_id++;
    sb->signal_states[key].listeners.push_back(LuauSandbox::SignalListener{id, ref, once});
    push_connection(L, sb, key, id);
    return 1;
}

void push_gui_signal(lua_State* L, LuauSandbox* sb, int32_t handle, const std::string& event, const std::string& key) {
    lua_newtable(L);
    lua_pushboolean(L, 1);
    lua_setfield(L, -2, "__crumblt_gui_signal");
    auto add = [&](const char* name, bool once) {
        lua_pushlightuserdata(L, sb);
        lua_pushlstring(L, key.data(), key.size());
        lua_pushinteger(L, static_cast<lua_Integer>(handle));
        lua_pushlstring(L, event.data(), event.size());
        lua_pushboolean(L, once ? 1 : 0);
        lua_pushcclosure(L, fn_gui_connect, name, 5);
        lua_setfield(L, -2, name);
    };
    add("Connect", false);
    add("Once", true);
    lua_newtable(L);
    lua_pushcfunction(L, fn_gui_signal_tostring, "__tostring");
    lua_setfield(L, -2, "__tostring");
    lua_setmetatable(L, -2);
}

// ---- Property/state helpers ------------------------------------------------

std::string gui_class_or_error(lua_State* L, LuauSandbox* sb, int32_t handle) {
    auto* host = gui_host_of(sb);
    if (!host) { luaL_error(L, "GUI is not available"); return {}; }
    if (handle <= 0 || !host->handle_alive(handle)) {
        luaL_error(L, "ERR_INVALID_HANDLE: GUI instance is no longer valid");
        return {};
    }
    std::string cls = host->class_name(handle);
    if (cls.empty()) {
        if (!host->has_capability("gui_read")) luaL_error(L, "ERR_CAPABILITY capability denied: gui_read");
        else luaL_error(L, "ERR_INVALID_HANDLE: GUI instance is no longer valid");
    }
    return cls;
}

void gui_drop_handle(LuauSandbox* sb, lua_State* L, int32_t handle, bool host_alive);
void gui_clear_listeners_for_prefix(lua_State* L, LuauSandbox* sb, const std::string& prefix);
void gui_destroy_tweens_for(LuauSandbox* sb, lua_State* L, int32_t handle);
void gui_push_children(LuauSandbox* sb, int32_t handle, bool recursive, std::vector<int32_t>& out, int depth);

// ---- GUI instance object ---------------------------------------------------

int fn_gui_index(lua_State* L);
int fn_gui_newindex(lua_State* L);
int fn_gui_tostring(lua_State* L);
int fn_gui_method(lua_State* L);

// Maps signal field names to the runtime event name.
const char* gui_signal_event_name(const std::string& field) {
    static const struct { const char* field; const char* event; } kSignals[] = {
        {"Activated", "activated"},
        {"MouseEnter", "mouse_entered"},
        {"MouseLeave", "mouse_left"},
        {"MouseButton1Down", "mouse_down"},
        {"MouseButton1Up", "mouse_up"},
        {"Focused", "focus_gained"},
        {"FocusLost", "focus_lost"},
        {"TextChanged", "text_changed"},
        {"TextSubmitted", "text_submitted"},
        {"Scrolled", "scroll"},
        {"SelectionChanged", "selection_changed"},
        {"CanvasPositionChanged", "canvas_position_changed"},
        {"Destroying", "destroying"},
        {"Changed", "property_changed"},
    };
    for (const auto& s : kSignals) if (field == s.field) return s.event;
    return nullptr;
}

bool gui_is_method_name(const std::string& key) {
    static const char* const kMethods[] = {
        "Destroy", "IsA", "FindFirstChild", "WaitForChild", "GetChildren", "GetDescendants",
        "Clone", "SetAttribute", "GetAttribute", "GetPropertyChangedSignal",
        "CaptureFocus", "ReleaseFocus", "IsFocused", "GetFullName",
    };
    for (const char* m : kMethods) if (key == m) return true;
    return false;
}

bool push_gui_instance(lua_State* L, LuauSandbox* sb, int32_t handle) {
    if (!sb || handle <= 0) { lua_pushnil(L); return false; }
    auto* host = gui_host_of(sb);
    if (!host || !host->handle_alive(handle)) { lua_pushnil(L); return false; }
    const std::string cache_key = "gui:" + std::to_string(handle);
    auto cached = sb->node_refs.find(cache_key);
    if (cached != sb->node_refs.end()) { lua_getref(L, cached->second); return true; }
    lua_newtable(L);
    lua_pushboolean(L, 1);
    lua_setfield(L, -2, "__crumblt_gui");
    lua_pushinteger(L, static_cast<lua_Integer>(handle));
    lua_setfield(L, -2, "__crumblt_gui_handle");
    lua_newtable(L);
    lua_setfield(L, -2, "__attributes");
    lua_newtable(L); // metatable
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn_gui_index, "__index", 1);
    lua_setfield(L, -2, "__index");
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn_gui_newindex, "__newindex", 1);
    lua_setfield(L, -2, "__newindex");
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn_gui_tostring, "__tostring", 1);
    lua_setfield(L, -2, "__tostring");
    lua_pushliteral(L, "CrumbltGuiInstance");
    lua_setfield(L, -2, "__metatable");
    lua_setmetatable(L, -2);
    const int ref = lua_ref(L, -1);
    lua_pop(L, 1);
    sb->node_refs[cache_key] = ref;
    lua_getref(L, ref);
    return true;
}

int fn_gui_tostring(lua_State* L) {
    auto* sb = sandbox_of(L);
    int32_t handle = 0;
    if (!sb || !read_gui_handle(L, 1, handle)) { lua_pushliteral(L, "GuiInstance"); return 1; }
    auto* host = gui_host_of(sb);
    std::string out = "GuiInstance";
    if (host && host->handle_alive(handle)) {
        const std::string cls = host->class_name(handle);
        const uint32_t node_id = host->node_of(handle);
        const std::string name = (host->runtime() && node_id != 0)
            ? host->runtime()->document().get_string(node_id, "Name", "") : std::string();
        if (!cls.empty()) out = name.empty() ? cls : name;
    }
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

int fn_gui_index(lua_State* L) {
    auto* sb = sandbox_of(L);
    auto* host = gui_host_of(sb);
    int32_t handle = 0;
    if (!sb || !host || !read_gui_handle(L, 1, handle)) { lua_pushnil(L); return 1; }
    if (lua_type(L, 2) != LUA_TSTRING) { lua_pushnil(L); return 1; }
    const std::string key = lua_tostring(L, 2);

    if (key == "ClassName") {
        const std::string cls = gui_class_or_error(L, sb, handle);
        lua_pushlstring(L, cls.data(), cls.size());
        return 1;
    }
    if (const char* event = gui_signal_event_name(key)) {
        const std::string ev = event;
        push_gui_signal(L, sb, handle, ev, "gui:" + std::to_string(handle) + ":" + ev);
        return 1;
    }
    if (gui_is_method_name(key)) {
        lua_pushlightuserdata(L, sb);
        lua_pushlstring(L, key.data(), key.size());
        lua_pushcclosure(L, fn_gui_method, key.c_str(), 2);
        return 1;
    }
    if (key == "Parent") {
        const int32_t parent = host->parent_handle(handle);
        if (parent < 0) { luaL_error(L, "%s", host->last_error().c_str()); return 0; }
        if (parent == 0) { lua_pushnil(L); return 1; }
        if (push_gui_instance(L, sb, parent)) return 1;
        lua_pushnil(L);
        return 1;
    }
    const std::string cls = gui_class_or_error(L, sb, handle);
    const auto kind = gui::gui_property_kind(gui::gui_class_from_name(cls), key);
    if (kind && *kind != gui::PropKind::None) {
        gui::GuiValue v;
        if (host->get_value(handle, key, &v) < 0) {
            luaL_error(L, "%s", host->last_error().c_str());
            return 0;
        }
        gui_push_value(L, key, v);
        return 1;
    }
    lua_pushnil(L);
    return 1;
}

int fn_gui_newindex(lua_State* L) {
    auto* sb = sandbox_of(L);
    auto* host = gui_host_of(sb);
    int32_t handle = 0;
    if (!sb || !host || !read_gui_handle(L, 1, handle)) { luaL_error(L, "GUI is not available"); return 0; }
    if (lua_type(L, 2) != LUA_TSTRING) { luaL_error(L, "GUI properties must be strings"); return 0; }
    const std::string key = lua_tostring(L, 2);
    if (key == "Parent") {
        int32_t parent = 0;
        if (!is_gui_instance_table(L, 3) || !read_gui_handle(L, 3, parent)) {
            luaL_error(L, "Parent must be a GUI instance");
            return 0;
        }
        if (host->set_parent(handle, parent) < 0) {
            luaL_error(L, "%s", host->last_error().c_str());
            return 0;
        }
        return 0;
    }
    const std::string cls = gui_class_or_error(L, sb, handle);
    const auto kind = gui::gui_property_kind(gui::gui_class_from_name(cls), key);
    if (!kind || *kind == gui::PropKind::None) {
        luaL_error(L, "ERR_UNKNOWN_PROPERTY %s.%s", cls.c_str(), key.c_str());
        return 0;
    }
    gui::GuiValue v;
    std::string err;
    if (!gui_value_from_lua(L, 3, *kind, key, v, err)) {
        luaL_error(L, "%s", err.c_str());
        return 0;
    }
    if (host->set_value(handle, key, v) < 0) {
        luaL_error(L, "%s", host->last_error().c_str());
        return 0;
    }
    return 0;
}

// ---- GUI methods -----------------------------------------------------------

// Reads the GUI handle from self (arg 1); raises on stale handles.
int32_t gui_self_handle(lua_State* L, LuauSandbox* sb, int arg = 1) {
    auto* host = gui_host_of(sb);
    int32_t handle = 0;
    if (!host || !read_gui_handle(L, arg, handle)) {
        luaL_error(L, "GUI is not available");
        return 0;
    }
    if (handle <= 0 || !host->handle_alive(handle)) {
        luaL_error(L, "ERR_INVALID_HANDLE: GUI instance is no longer valid");
        return 0;
    }
    return handle;
}

void gui_clear_listeners_for_prefix(lua_State* L, LuauSandbox* sb, const std::string& prefix) {
    if (!sb) return;
    for (auto it = sb->signal_states.begin(); it != sb->signal_states.end(); ) {
        if (it->first.rfind(prefix, 0) == 0) {
            if (L) for (const auto& l : it->second.listeners) if (l.fn_ref != 0) lua_unref(L, l.fn_ref);
            it = sb->signal_states.erase(it);
        } else {
            ++it;
        }
    }
}

void gui_destroy_tweens_for(LuauSandbox* sb, lua_State* L, int32_t handle) {
    if (!sb) return;
    for (auto it = sb->gui_tweens.begin(); it != sb->gui_tweens.end(); ) {
        if (it->handle == handle) {
            const std::string key = "gui_tween:" + std::to_string(it->id) + ":Completed";
            clear_signal_listeners(L, sb, key);
            sb->signal_states.erase(key);
            it = sb->gui_tweens.erase(it);
        } else {
            ++it;
        }
    }
}

void gui_drop_handle(LuauSandbox* sb, lua_State* L, int32_t handle, bool host_alive) {
    if (!sb || handle <= 0) return;
    const std::string prefix = "gui:" + std::to_string(handle) + ":";
    gui_clear_listeners_for_prefix(L, sb, prefix);
    gui_destroy_tweens_for(sb, L, handle);
    auto* host = gui_host_of(sb);
    const std::string ck_prefix = std::to_string(handle) + ":";
    for (auto it = sb->gui_host_conns.begin(); it != sb->gui_host_conns.end(); ) {
        if (it->first.rfind(ck_prefix, 0) == 0) {
            if (host && host_alive && it->second > 0) host->disconnect(it->second);
            it = sb->gui_host_conns.erase(it);
        } else {
            ++it;
        }
    }
    const std::string cache_key = "gui:" + std::to_string(handle);
    auto ref_it = sb->node_refs.find(cache_key);
    if (ref_it != sb->node_refs.end()) {
        if (L && ref_it->second != 0) lua_unref(L, ref_it->second);
        sb->node_refs.erase(ref_it);
    }
}

// Collects the subtree under handle (preorder, inclusive) as handles.
void gui_push_children(LuauSandbox* sb, int32_t handle, bool recursive, std::vector<int32_t>& out, int depth) {
    auto* host = gui_host_of(sb);
    if (!host || depth > 64) return;
    const int32_t count = host->child_count(handle);
    if (count <= 0) return;
    for (int32_t i = 0; i < count; ++i) {
        const int32_t child = host->child(handle, i);
        if (child <= 0) continue;
        out.push_back(child);
        if (recursive) gui_push_children(sb, child, true, out, depth + 1);
    }
}

// Fires destroying for an owned subtree and releases all Luau-side state.
void gui_destroy_owned_tree(lua_State* L, LuauSandbox* sb, int32_t handle) {
    auto* host = gui_host_of(sb);
    if (!host) return;
    gui::GuiDocument& doc = host->runtime()->document();
    const uint32_t node_id = host->node_of(handle);
    const gui::GuiNode* node = doc.find(node_id);
    if (!node || host->owner_script() == 0 || node->owner_script != host->owner_script()) {
        // Not owned (or protected): delegate to the host so it reports the
        // precise error (ERR_OWNERSHIP / ERR_PROTECTED / ERR_INVALID_HANDLE).
        const int32_t rc = host->destroy(handle);
        if (rc < 0) luaL_error(L, "%s", host->last_error().c_str());
        return;
    }
    // Preorder subtree node ids.
    const std::vector<uint32_t> all = doc.preorder();
    const size_t node_depth = doc.depth_of(node_id);
    std::vector<int32_t> handles;
    handles.push_back(handle);
    bool in_subtree = false;
    for (uint32_t id : all) {
        if (id == node_id) { in_subtree = true; continue; }
        if (!in_subtree) continue;
        if (id == doc.root() || doc.depth_of(id) <= node_depth) { in_subtree = false; continue; }
        if (id == node_id) continue;
        const int32_t h = host->intern_node(id);
        if (h > 0) handles.push_back(h);
    }
    const int base = lua_gettop(L);
    for (int32_t h : handles) {
        if (!host->handle_alive(h)) continue;
        const std::string key = "gui:" + std::to_string(h) + ":destroying";
        signal_fire(L, sb, key, key, 1, 0);
        lua_settop(L, base);
    }
    if (host->handle_alive(handle)) {
        const int32_t rc = host->destroy(handle);
        if (rc < 0) {
            const std::string err = host->last_error();
            // Node vanished reentrantly (listener destroyed it): treat as done.
            if (err.rfind("ERR_INVALID_HANDLE", 0) != 0 && err.rfind("ERR_NOT_FOUND", 0) != 0) {
                luaL_error(L, "%s", err.c_str());
                return;
            }
        }
    }
    for (int32_t h : handles) {
        gui_drop_handle(sb, L, h, false);
    }
}

bool gui_class_is_a(const std::string& cls, const std::string& what) {
    if (cls == what) return true;
    const gui::GuiClass c = gui::gui_class_from_name(cls);
    if (what == "GuiObject") return gui::gui_class_is_element(c);
    if (what == "GuiBase2d") {
        return gui::gui_class_is_element(c) || c == gui::GuiClass::ScreenGui || gui::gui_class_is_world(c);
    }
    if (what == "LayerCollector") return c == gui::GuiClass::ScreenGui || gui::gui_class_is_world(c);
    if (what == "UILayout") return gui::gui_class_is_layout(c);
    return false;
}

int fn_gui_method(lua_State* L) {
    auto* sb = sandbox_of(L);
    auto* host = gui_host_of(sb);
    const char* mptr = lua_tostring(L, lua_upvalueindex(2));
    if (!sb || !host || !mptr) { lua_pushnil(L); return 1; }
    const std::string method = mptr;
    const int32_t handle = gui_self_handle(L, sb, 1);

    if (method == "Destroy") {
        gui_destroy_owned_tree(L, sb, handle);
        // Drop the cached reference so a later lookup starts from a fresh,
        // invalid handle instead of holding the destroyed table forever.
        const std::string cache_key = "gui:" + std::to_string(handle);
        auto ref_it = sb->node_refs.find(cache_key);
        if (ref_it != sb->node_refs.end()) {
            if (L && ref_it->second != 0) lua_unref(L, ref_it->second);
            sb->node_refs.erase(ref_it);
        }
        return 0;
    }
    if (method == "IsA") {
        if (lua_type(L, 2) != LUA_TSTRING) { lua_pushboolean(L, 0); return 1; }
        const std::string cls = gui_class_or_error(L, sb, handle);
        lua_pushboolean(L, gui_class_is_a(cls, lua_tostring(L, 2)) ? 1 : 0);
        return 1;
    }
    if (method == "FindFirstChild" || method == "WaitForChild") {
        if (lua_type(L, 2) != LUA_TSTRING) { lua_pushnil(L); return 1; }
        const std::string name = lua_tostring(L, 2);
        const bool recursive = lua_toboolean(L, 3) != 0;
        const int32_t found = host->find_child(handle, name);
        if (found < 0) { luaL_error(L, "%s", host->last_error().c_str()); return 0; }
        if (found > 0) {
            if (push_gui_instance(L, sb, found)) return 1;
            lua_pushnil(L);
            return 1;
        }
        if (recursive) {
            std::vector<int32_t> kids;
            gui_push_children(sb, handle, true, kids, 0);
            for (int32_t kh : kids) {
                const int32_t f = host->find_child(kh, name);
                if (f < 0) { luaL_error(L, "%s", host->last_error().c_str()); return 0; }
                if (f > 0) {
                    if (push_gui_instance(L, sb, f)) return 1;
                    lua_pushnil(L);
                    return 1;
                }
            }
        }
        lua_pushnil(L);
        return 1;
    }
    if (method == "GetChildren" || method == "GetDescendants") {
        std::vector<int32_t> kids;
        gui_push_children(sb, handle, method == "GetDescendants", kids, 0);
        // Any query failure (capability denial / stale handle) surfaces here.
        if (kids.empty() && host->last_error_code() != gui::GuiScriptError::Ok) {
            // Distinguish a real error from an empty child list.
            const int32_t cc = host->child_count(handle);
            if (cc < 0) { luaL_error(L, "%s", host->last_error().c_str()); return 0; }
        }
        lua_newtable(L);
        const int out = lua_gettop(L);
        lua_Integer i = 1;
        for (int32_t kh : kids) {
            if (!push_gui_instance(L, sb, kh)) continue;
            lua_rawseti(L, out, i++);
        }
        return 1;
    }
    if (method == "Clone") {
        const int32_t copy = host->clone(handle);
        if (copy <= 0) { luaL_error(L, "%s", host->last_error().c_str()); return 0; }
        if (!push_gui_instance(L, sb, copy)) luaL_error(L, "Clone: failed to wrap GUI instance");
        return 1;
    }
    if (method == "GetAttribute") {
        if (lua_type(L, 2) != LUA_TSTRING) { lua_pushnil(L); return 1; }
        (void)gui_class_or_error(L, sb, handle);
        lua_pushliteral(L, "__attributes");
        lua_rawget(L, 1);
        lua_pushvalue(L, 2);
        lua_rawget(L, -2);
        return 1;
    }
    if (method == "SetAttribute") {
        if (!host->has_capability("gui_write")) {
            luaL_error(L, "ERR_CAPABILITY capability denied: gui_write");
            return 0;
        }
        const uint32_t node_id = host->node_of(handle);
        const gui::GuiNode* node = node_id ? host->runtime()->document().find(node_id) : nullptr;
        if (!node || host->owner_script() == 0 || node->owner_script != host->owner_script()) {
            luaL_error(L, "ERR_OWNERSHIP SetAttribute: node is not owned by this script");
            return 0;
        }
        if (lua_type(L, 2) != LUA_TSTRING) { luaL_error(L, "SetAttribute: name must be a string"); return 0; }
        const int vt = lua_type(L, 3);
        if (vt == LUA_TNUMBER) {
            if (!std::isfinite(static_cast<double>(lua_tonumber(L, 3)))) {
                luaL_error(L, "SetAttribute: non-finite number");
                return 0;
            }
        } else if (vt == LUA_TFUNCTION || vt == LUA_TTHREAD) {
            luaL_error(L, "SetAttribute: unsupported attribute type");
            return 0;
        }
        lua_pushliteral(L, "__attributes");
        lua_rawget(L, 1);
        if (!lua_istable(L, -1)) {
            lua_pop(L, 1);
            lua_newtable(L);
            lua_pushliteral(L, "__attributes");
            lua_pushvalue(L, -2);
            lua_rawset(L, 1);
        }
        lua_pushvalue(L, 2);
        lua_pushvalue(L, 3);
        lua_rawset(L, -3);
        return 0;
    }
    if (method == "GetPropertyChangedSignal") {
        if (lua_type(L, 2) != LUA_TSTRING) { luaL_error(L, "GetPropertyChangedSignal: property name must be a string"); return 0; }
        const std::string prop = lua_tostring(L, 2);
        const std::string cls = gui_class_or_error(L, sb, handle);
        const auto kind = gui::gui_property_kind(gui::gui_class_from_name(cls), prop);
        if (!kind || *kind == gui::PropKind::None) {
            luaL_error(L, "ERR_UNKNOWN_PROPERTY %s.%s", cls.c_str(), prop.c_str());
            return 0;
        }
        push_gui_signal(L, sb, handle, "property_changed",
                        "gui:" + std::to_string(handle) + ":property_changed:" + prop);
        return 1;
    }
    if (method == "CaptureFocus") {
        if (host->capture_focus(handle) < 0) { luaL_error(L, "%s", host->last_error().c_str()); return 0; }
        return 0;
    }
    if (method == "ReleaseFocus") {
        if (host->release_focus(handle) < 0) { luaL_error(L, "%s", host->last_error().c_str()); return 0; }
        return 0;
    }
    if (method == "IsFocused") {
        bool focused = false;
        if (host->is_focused(handle, &focused) < 0) { luaL_error(L, "%s", host->last_error().c_str()); return 0; }
        lua_pushboolean(L, focused ? 1 : 0);
        return 1;
    }
    if (method == "GetFullName") {
        const std::string cls = gui_class_or_error(L, sb, handle);
        const uint32_t node_id = host->node_of(handle);
        const gui::GuiDocument& doc = host->runtime()->document();
        std::string path;
        if (node_id == doc.root()) {
            path = cls;
        } else {
            uint32_t cur = node_id;
            int guard = 0;
            while (cur != 0 && cur != doc.root() && guard++ < 64) {
                const std::string nm = doc.get_string(cur, "Name", "");
                path = (path.empty() ? nm : nm + "." + path);
                const gui::GuiNode* n = doc.find(cur);
                cur = n ? n->parent : 0;
            }
            path = cls + "." + path;
        }
        lua_pushlstring(L, path.data(), path.size());
        return 1;
    }
    lua_pushnil(L);
    return 1;
}

// ---- Instance.new / PlayerGui / gui.get_player_gui -------------------------

bool fn_gui_instance_new(lua_State* L, LuauSandbox* sb, const std::string& class_name) {
    auto* host = gui_host_of(sb);
    if (!host) {
        // Unbound sandboxes do not know GUI classes; let the caller fall back.
        const gui::GuiClass cls_probe = gui::gui_class_from_name(class_name);
        if (cls_probe == gui::GuiClass::None || cls_probe == gui::GuiClass::Count) return false;
        luaL_error(L, "Instance.new: GUI is not available");
        return true;
    }
    const gui::GuiClass cls = gui::gui_class_from_name(class_name);
    if (cls == gui::GuiClass::None || cls == gui::GuiClass::Count || cls == gui::GuiClass::PlayerGui ||
        cls == gui::GuiClass::StarterGui) {
        if (cls != gui::GuiClass::PlayerGui && cls != gui::GuiClass::StarterGui) return false;
        const int32_t root = host->root_handle();
        if (root <= 0) { luaL_error(L, "Instance.new: %s", host->last_error().c_str()); return true; }
        const std::string root_cls = host->class_name(root);
        if (root_cls != class_name) {
            luaL_error(L, "Instance.new: cannot create %s (root is %s)", class_name.c_str(), root_cls.c_str());
            return true;
        }
        if (!push_gui_instance(L, sb, root)) luaL_error(L, "Instance.new: %s", host->last_error().c_str());
        return true;
    }
    int32_t parent = 0;
    if (lua_gettop(L) >= 2 && !lua_isnil(L, 2)) {
        int32_t ph = 0;
        if (!is_gui_instance_table(L, 2) || !read_gui_handle(L, 2, ph)) {
            luaL_error(L, "Instance.new: parent must be a GUI instance");
            return true;
        }
        parent = ph;
    } else if (cls == gui::GuiClass::ScreenGui || gui::gui_class_is_world(cls)) {
        parent = host->root_handle();
        if (parent <= 0) { luaL_error(L, "Instance.new: %s", host->last_error().c_str()); return true; }
    } else {
        luaL_error(L, "Instance.new: %s requires a parent (pass it as the second argument)", class_name.c_str());
        return true;
    }
    const int32_t h = host->create(class_name, parent);
    if (h <= 0) { luaL_error(L, "Instance.new: %s", host->last_error().c_str()); return true; }
    if (!push_gui_instance(L, sb, h)) luaL_error(L, "Instance.new: failed to wrap GUI instance");
    return true;
}

bool push_gui_player_gui(lua_State* L, LuauSandbox* sb) {
    auto* host = gui_host_of(sb);
    if (!host) return false;
    if (!host->has_capability("gui_read")) return false;
    const int32_t root = host->root_handle();
    if (root <= 0) return false;
    return push_gui_instance(L, sb, root);
}

int fn_gui_get_player_gui(lua_State* L) {
    auto* sb = sandbox_of(L);
    auto* host = gui_host_of(sb);
    if (!sb || !host) { luaL_error(L, "gui.get_player_gui: GUI is not available"); return 0; }
    const int32_t root = host->root_handle();
    if (root <= 0) { luaL_error(L, "gui.get_player_gui: %s", host->last_error().c_str()); return 0; }
    if (!push_gui_instance(L, sb, root)) luaL_error(L, "gui.get_player_gui: failed to wrap GUI root");
    return 1;
}

// ---- GUI tweens ------------------------------------------------------------

LuauSandbox::GuiTween* find_gui_tween(LuauSandbox* sb, int id) {
    if (!sb) return nullptr;
    for (auto& t : sb->gui_tweens) if (t.id == id) return &t;
    return nullptr;
}

bool read_gui_tween_id(lua_State* L, int idx, int& out) {
    if (!lua_istable(L, idx)) return false;
    lua_pushliteral(L, "__crumblt_gui_tween");
    lua_rawget(L, idx);
    const bool is_tween = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    if (!is_tween) return false;
    lua_pushliteral(L, "__crumblt_gtween_id");
    lua_rawget(L, idx);
    const bool ok = lua_type(L, -1) == LUA_TNUMBER;
    if (ok) out = static_cast<int>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    return ok;
}

int fn_gui_tween_tostring(lua_State* L) { (void)L; lua_pushliteral(L, "Tween"); return 1; }
int fn_gui_tween_index(lua_State* L);
int fn_gui_tween_play(lua_State* L);
int fn_gui_tween_pause(lua_State* L);
int fn_gui_tween_cancel(lua_State* L);
int fn_gui_tween_destroy(lua_State* L);

void push_gui_tween_handle(lua_State* L, LuauSandbox* sb, int id) {
    lua_newtable(L);
    lua_pushboolean(L, 1);
    lua_setfield(L, -2, "__crumblt_gui_tween");
    lua_pushinteger(L, static_cast<lua_Integer>(id));
    lua_setfield(L, -2, "__crumblt_gtween_id");
    lua_newtable(L);
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn_gui_tween_index, "__index", 1);
    lua_setfield(L, -2, "__index");
    lua_pushcfunction(L, fn_gui_tween_tostring, "__tostring");
    lua_setfield(L, -2, "__tostring");
    lua_pushliteral(L, "CrumbltGuiTween");
    lua_setfield(L, -2, "__metatable");
    lua_setmetatable(L, -2);
}

int fn_gui_tween_index(lua_State* L) {
    auto* sb = sandbox_of(L);
    int id = 0;
    if (!sb || !read_gui_tween_id(L, 1, id)) { lua_pushnil(L); return 1; }
    if (!find_gui_tween(sb, id)) { luaL_error(L, "Tween has been destroyed"); return 0; }
    if (lua_type(L, 2) != LUA_TSTRING) { lua_pushnil(L); return 1; }
    const std::string field = lua_tostring(L, 2);
    auto push_method = [&](lua_CFunction fn, const char* name) {
        lua_pushlightuserdata(L, sb);
        lua_pushinteger(L, static_cast<lua_Integer>(id));
        lua_pushcclosure(L, fn, name, 2);
        return 1;
    };
    if (field == "Play") return push_method(fn_gui_tween_play, "Play");
    if (field == "Pause") return push_method(fn_gui_tween_pause, "Pause");
    if (field == "Cancel") return push_method(fn_gui_tween_cancel, "Cancel");
    if (field == "Destroy") return push_method(fn_gui_tween_destroy, "Destroy");
    if (field == "Completed") {
        push_signal_handle(L, sb, "gui_tween:" + std::to_string(id) + ":Completed", "tween", "Completed", 0);
        return 1;
    }
    if (field == "PlaybackState") {
        const auto* st = find_gui_tween(sb, id);
        const char* s = "Idle";
        if (st) {
            if (st->playing) s = "Playing";
            else if (st->paused) s = "Paused";
            else if (st->finished) s = "Completed";
            else if (st->cancelled) s = "Cancelled";
        }
        lua_pushstring(L, s);
        return 1;
    }
    lua_pushnil(L);
    return 1;
}

int fn_gui_tween_play(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    const int id = static_cast<int>(lua_tointeger(L, lua_upvalueindex(2)));
    auto* st = find_gui_tween(sb, id);
    if (!st) { luaL_error(L, "Tween has been destroyed"); return 0; }
    if (st->playing) return 0;
    if (!st->started || st->finished || st->cancelled) st->base_elapsed = 0.0;
    st->started = true;
    st->started_at = sb->host_ctx.clock_seconds;
    st->playing = true;
    st->paused = false;
    st->finished = false;
    st->cancelled = false;
    return 0;
}

int fn_gui_tween_pause(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    const int id = static_cast<int>(lua_tointeger(L, lua_upvalueindex(2)));
    auto* st = find_gui_tween(sb, id);
    if (!st) { luaL_error(L, "Tween has been destroyed"); return 0; }
    if (st->playing) {
        const double now = sb->host_ctx.clock_seconds;
        st->base_elapsed += now - st->started_at;
        st->playing = false;
        st->paused = true;
    }
    return 0;
}

int fn_gui_tween_cancel(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    const int id = static_cast<int>(lua_tointeger(L, lua_upvalueindex(2)));
    auto* st = find_gui_tween(sb, id);
    if (!st) { luaL_error(L, "Tween has been destroyed"); return 0; }
    st->playing = false;
    st->base_elapsed = 0.0;
    st->paused = false;
    st->finished = false;
    st->cancelled = true;
    return 0;
}

int fn_gui_tween_destroy(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    const int id = static_cast<int>(lua_tointeger(L, lua_upvalueindex(2)));
    auto* st = find_gui_tween(sb, id);
    if (!st) { luaL_error(L, "Tween has been destroyed"); return 0; }
    if (st->playing) {
        const double now = sb->host_ctx.clock_seconds;
        st->base_elapsed += now - st->started_at;
        st->playing = false;
    }
    st->paused = false;
    st->cancelled = true;
    const std::string key = "gui_tween:" + std::to_string(id) + ":Completed";
    clear_signal_listeners(L, sb, key);
    sb->signal_states.erase(key);
    auto& v = sb->gui_tweens;
    v.erase(std::remove_if(v.begin(), v.end(), [id](const LuauSandbox::GuiTween& t) { return t.id == id; }), v.end());
    return 0;
}

gui::GuiValue gui_lerp_value(const gui::GuiValue& a, const gui::GuiValue& b, double t) {
    gui::GuiValue v = a;
    switch (a.kind) {
        case gui::PropKind::Bool:
            v.b = t >= 0.5 ? b.b : a.b;
            break;
        case gui::PropKind::Number:
            v.n = a.n + (b.n - a.n) * t;
            break;
        case gui::PropKind::Color3:
            v.color.r = static_cast<float>(a.color.r + (b.color.r - a.color.r) * t);
            v.color.g = static_cast<float>(a.color.g + (b.color.g - a.color.g) * t);
            v.color.b = static_cast<float>(a.color.b + (b.color.b - a.color.b) * t);
            break;
        case gui::PropKind::Vector2:
            v.v2.x = static_cast<float>(a.v2.x + (b.v2.x - a.v2.x) * t);
            v.v2.y = static_cast<float>(a.v2.y + (b.v2.y - a.v2.y) * t);
            break;
        case gui::PropKind::UDim:
            v.u.scale = static_cast<float>(a.u.scale + (b.u.scale - a.u.scale) * t);
            v.u.offset = static_cast<float>(a.u.offset + (b.u.offset - a.u.offset) * t);
            break;
        case gui::PropKind::UDim2:
            v.u2.x.scale = static_cast<float>(a.u2.x.scale + (b.u2.x.scale - a.u2.x.scale) * t);
            v.u2.x.offset = static_cast<float>(a.u2.x.offset + (b.u2.x.offset - a.u2.x.offset) * t);
            v.u2.y.scale = static_cast<float>(a.u2.y.scale + (b.u2.y.scale - a.u2.y.scale) * t);
            v.u2.y.offset = static_cast<float>(a.u2.y.offset + (b.u2.y.offset - a.u2.y.offset) * t);
            break;
        default:
            break;
    }
    return v;
}

int create_gui_tween(lua_State* L, LuauSandbox* sb, int target_idx, int info_idx, int goals_idx) {
    auto* host = gui_host_of(sb);
    if (!host || !host->runtime()) { luaL_error(L, "TweenService:Create: GUI is not available"); return 0; }
    if (!host->has_capability("gui_tween")) { luaL_error(L, "ERR_CAPABILITY capability denied: gui_tween"); return 0; }
    if (!host->has_capability("gui_read")) { luaL_error(L, "ERR_CAPABILITY capability denied: gui_read"); return 0; }
    if (!host->has_capability("gui_write")) { luaL_error(L, "ERR_CAPABILITY capability denied: gui_write"); return 0; }
    int32_t handle = 0;
    if (!read_gui_handle(L, target_idx, handle) || !host->handle_alive(handle)) {
        luaL_error(L, "ERR_INVALID_HANDLE: GUI instance is no longer valid");
        return 0;
    }
    const std::string cls = host->class_name(handle);
    if (cls.empty()) { luaL_error(L, "%s", host->last_error().c_str()); return 0; }
    const gui::GuiClass gcls = gui::gui_class_from_name(cls);
    const uint32_t node_id = host->node_of(handle);
    gui::GuiDocument& doc = host->runtime()->document();
    const gui::GuiNode* node = node_id ? doc.find(node_id) : nullptr;
    if (!node || host->owner_script() == 0 || node->owner_script != host->owner_script()) {
        luaL_error(L, "ERR_OWNERSHIP TweenService: GUI instance is not owned by this script");
        return 0;
    }
    TweenInfoValues info;
    if (!read_tween_info(L, info_idx, info)) {
        luaL_error(L, "TweenService:Create: expected a TweenInfo");
        return 0;
    }
    if (!lua_istable(L, goals_idx)) {
        luaL_error(L, "TweenService:Create: goals must be a table");
        return 0;
    }
    lua_pushnil(L);
    if (lua_next(L, goals_idx) == 0) {
        luaL_error(L, "TweenService:Create: goals table is empty");
        return 0;
    }
    lua_pop(L, 2);
    std::vector<LuauSandbox::GuiTweenGoal> goals;
    lua_pushnil(L);
    while (lua_next(L, goals_idx) != 0) {
        if (lua_type(L, -2) != LUA_TSTRING) {
            luaL_error(L, "TweenService: unsupported property '<invalid>'");
            return 0;
        }
        const std::string prop = lua_tostring(L, -2);
        const auto kind_opt = gui::gui_property_kind(gcls, prop);
        if (!kind_opt || *kind_opt == gui::PropKind::None) {
            luaL_error(L, "TweenService: unsupported property '%s'", prop.c_str());
            return 0;
        }
        const gui::PropKind kind = *kind_opt;
        if (kind != gui::PropKind::Bool && kind != gui::PropKind::Number &&
            kind != gui::PropKind::Color3 && kind != gui::PropKind::Vector2 &&
            kind != gui::PropKind::UDim && kind != gui::PropKind::UDim2) {
            luaL_error(L, "TweenService: property '%s' is not tweenable", prop.c_str());
            return 0;
        }
        gui::GuiValue goal;
        std::string err;
        if (!gui_value_from_lua(L, -1, kind, prop, goal, err)) {
            luaL_error(L, "TweenService: %s", err.c_str());
            return 0;
        }
        // Validate/normalise the target through a scratch copy of the doc so
        // enum ranges, non-finite values and text/image rules match set_property.
        gui::GuiDocument scratch = doc;
        if (!scratch.set_property(node_id, prop, goal, &err)) {
            luaL_error(L, "TweenService: %s", err.c_str());
            return 0;
        }
        LuauSandbox::GuiTweenGoal tg;
        tg.prop = prop;
        tg.from = doc.get_property(node_id, prop);
        tg.to = scratch.get_property(node_id, prop);
        goals.push_back(std::move(tg));
        lua_pop(L, 1);
    }
    size_t active = 0;
    for (const auto& t : sb->gui_tweens) if (!t.finished && !t.cancelled) ++active;
    if (active >= doc.limits.max_tweens_per_script) {
        luaL_error(L, "ERR_LIMIT: maximum GUI tweens per script");
        return 0;
    }
    const int id = sb->next_gui_tween_id++;
    LuauSandbox::GuiTween st;
    st.id = id;
    st.handle = handle;
    st.goals = std::move(goals);
    st.info = info;
    sb->gui_tweens.push_back(std::move(st));
    push_gui_tween_handle(L, sb, id);
    return 1;
}

// Advances Luau-side GUI tweens (TweenService:Create), applying values
// through the host (each write consumes the mutation budget) and firing
// Completed signals. Never touches a tween after firing.
void gui_tick_tweens(lua_State* L, LuauSandbox* sb) {
    if (!L || !sb) return;
    auto* host = gui_host_of(sb);
    if (!host) return;
    const int base = lua_gettop(L);
    std::vector<int> ids;
    ids.reserve(sb->gui_tweens.size());
    for (const auto& t : sb->gui_tweens) ids.push_back(t.id);
    std::sort(ids.begin(), ids.end());
    for (int id : ids) {
        host = gui_host_of(sb);
        if (!host) return;
        auto* st = find_gui_tween(sb, id);
        if (!st || !st->playing) continue;
        if (!host->handle_alive(st->handle)) {
            st->playing = false;
            st->paused = false;
            st->cancelled = true;
            continue;
        }
        const TweenInfoValues info = st->info;
        const double now = sb->host_ctx.clock_seconds;
        const double elapsed = st->base_elapsed + (now - st->started_at);
        const double t = elapsed - info.delay;
        if (t < 0.0) continue;
        const double cycles = info.repeat_count + 1.0;
        bool done = false;
        double alpha = 0.0;
        if (info.time <= 0.0) {
            done = true;
            alpha = info.reverses ? 0.0 : 1.0;
        } else {
            const double cycle_span = info.reverses ? info.time * 2.0 : info.time;
            const double total = cycle_span * cycles;
            if (t >= total) {
                done = true;
                alpha = info.reverses ? 0.0 : 1.0;
            } else if (info.reverses) {
                double in_cycle = std::fmod(t, cycle_span);
                if (in_cycle < 0.0) in_cycle = 0.0;
                alpha = in_cycle <= info.time ? in_cycle / info.time : 2.0 - in_cycle / info.time;
            } else {
                double in_cycle = std::fmod(t, cycle_span);
                if (in_cycle < 0.0) in_cycle = 0.0;
                alpha = in_cycle / info.time;
            }
        }
        if (alpha < 0.0) alpha = 0.0;
        if (alpha > 1.0) alpha = 1.0;
        const double eased = tween_ease(info.easing_style, info.easing_direction, alpha);
        for (const auto& goal : st->goals) {
            const gui::GuiValue v = gui_lerp_value(goal.from, goal.to, eased);
            (void)host->set_value(st->handle, goal.prop, v);
        }
        if (done) {
            st->playing = false;
            st->finished = true;
            st->paused = false;
            const std::string key = "gui_tween:" + std::to_string(id) + ":Completed";
            // Never touch st after firing: a listener may Destroy or Play it.
            signal_fire(L, sb, key, key, 1, 0);
            lua_settop(L, base);
        }
    }
}

// Pops host-delivered GUI events and fires matching Luau signal listeners.
size_t gui_dispatch_events(lua_State* L, LuauSandbox* sb) {
    if (!L || !sb) return 0;
    auto* host = gui_host_of(sb);
    if (!host) return 0;
    const int base = lua_gettop(L);
    size_t dispatched = 0;
    gui::GuiScriptEvent se;
    for (;;) {
        host = gui_host_of(sb);
        if (!host || !host->pop_event(se)) break;
        const int32_t h = se.handle;
        if (h <= 0) continue;
        const std::string hk = "gui:" + std::to_string(h) + ":" + se.name;
        auto fire_one = [&](const std::string& key, int arg_kind, const std::string& text, double num) {
            if (arg_kind == 1) lua_pushlstring(L, text.data(), text.size());
            else if (arg_kind == 2) lua_pushnumber(L, num);
            const int first_arg = lua_gettop(L);
            signal_fire(L, sb, key, key, first_arg, arg_kind == 0 ? 0 : 1);
            lua_settop(L, base);
        };
        int arg_kind = 0; // 0 none, 1 string, 2 number
        if (se.name == "mouse_down" || se.name == "mouse_up") {
            arg_kind = 2;
            fire_one(hk, arg_kind, std::string(), static_cast<double>(se.button));
        } else if (se.name == "text_changed" || se.name == "text_submitted") {
            arg_kind = 1;
            fire_one(hk, arg_kind, se.text, 0.0);
        } else if (se.name == "scroll") {
            arg_kind = 2;
            fire_one(hk, arg_kind, std::string(), static_cast<double>(se.scroll_delta));
        } else if (se.name == "property_changed") {
            arg_kind = 1;
            fire_one(hk, arg_kind, se.property, 0.0);
            if (!se.property.empty()) {
                const std::string pk = hk + ":" + se.property;
                if (sb->signal_states.find(pk) != sb->signal_states.end()) {
                    fire_one(pk, 1, se.property, 0.0);
                }
            }
        } else {
            fire_one(hk, 0, std::string(), 0.0);
        }
        ++dispatched;
    }
    lua_settop(L, base);
    return dispatched;
}

} // namespace

void LuauSandbox::bind_gui(crumblt::gui::GuiRuntime* runtime, uint32_t owner_script) {
    unbind_gui();
    host_ctx.gui_runtime = runtime;
    host_ctx.gui_host = nullptr;
    if (runtime && owner_script != 0) {
        gui_host_storage = std::make_unique<crumblt::gui::GuiScriptHost>(
            runtime, owner_script, host_ctx.capabilities);
        host_ctx.gui_host = gui_host_storage.get();
    }
}

void LuauSandbox::unbind_gui() {
    if (L) {
        for (auto it = node_refs.begin(); it != node_refs.end(); ) {
            if (it->first.rfind("gui:", 0) == 0) { lua_unref(L, it->second); it = node_refs.erase(it); }
            else ++it;
        }
        for (auto it = signal_states.begin(); it != signal_states.end(); ) {
            if (it->first.rfind("gui:", 0) == 0 || it->first.rfind("gui_tween:", 0) == 0) {
                for (const auto& l : it->second.listeners) if (l.fn_ref != 0) lua_unref(L, l.fn_ref);
                it = signal_states.erase(it);
            } else ++it;
        }
    } else {
        for (auto it = node_refs.begin(); it != node_refs.end(); ) {
            if (it->first.rfind("gui:", 0) == 0) it = node_refs.erase(it); else ++it;
        }
        for (auto it = signal_states.begin(); it != signal_states.end(); ) {
            if (it->first.rfind("gui:", 0) == 0 || it->first.rfind("gui_tween:", 0) == 0) it = signal_states.erase(it);
            else ++it;
        }
    }
    gui_host_conns.clear();
    gui_tweens.clear();
    next_gui_tween_id = 1;
    gui_host_storage.reset();
    host_ctx.gui_host = nullptr;
    host_ctx.gui_runtime = nullptr;
}

size_t LuauSandbox::pump_gui(int64_t tick, double dt_seconds) {
    auto* host = gui_host();
    if (!host || !host->runtime() || !L) return 0;
    std::vector<crumblt::gui::GuiEvent> evs;
    host->runtime()->drain_events(evs);
    return pump_gui_events(tick, dt_seconds, evs);
}

size_t LuauSandbox::pump_gui_events(int64_t tick, double dt_seconds,
                                    const std::vector<crumblt::gui::GuiEvent>& events) {
    auto* host = gui_host();
    if (!host || !host->runtime() || !L) return 0;
    host->begin_tick(tick);
    if (std::isfinite(dt_seconds) && dt_seconds > 0.0) host->advance(dt_seconds);
    const int base = lua_gettop(L);
    gui_tick_tweens(L, this);
    lua_settop(L, base);
    host = gui_host();
    if (!host || !host->runtime()) return 0;
    for (const auto& ev : events) host->deliver_event(ev);
    gui_dispatch_events(L, this);
    lua_settop(L, base);
    return events.size();
}

void notify_child_added(LuauSandbox* sb, uint32_t parent_id, uint32_t child_id) {
    runtime_notify_child(sb, parent_id, child_id, true);
}

void notify_child_removed(LuauSandbox* sb, uint32_t parent_id, uint32_t child_id) {
    runtime_notify_child(sb, parent_id, child_id, false);
}

// ---- M7 DataStore (room-scoped persistent key-value store) -----------------
// Global table `datastore`: get(ns,key), set(ns,key,value), remove(ns,key),
// increment(ns,key,delta), list(ns), bytes_used(). Requires capability
// "datastore" (server-machine contexts only, enforced by the capability table)
// and a DataStore attached to the host. Every mutation saves the backing file
// atomically (when the host configured one) before returning.
crumblt::datastore::DataStore* require_datastore(lua_State* L, LuauSandbox* sb) {
    if (!sb) { luaL_error(L, "ERR_INVALID_STATE datastore unavailable"); return nullptr; }
    if (!sb->host_ctx.has_capability("datastore")) { deny_object(L, sb, "datastore"); return nullptr; }
    auto* ds = sb->host_ctx.datastore;
    if (!ds) { luaL_error(L, "ERR_INVALID_STATE datastore is not attached to this host"); return nullptr; }
    return ds;
}

bool datastore_read_args(lua_State* L, std::string& ns, std::string& key) {
    if (lua_gettop(L) < 2 || lua_type(L, 1) != LUA_TSTRING || lua_type(L, 2) != LUA_TSTRING) {
        luaL_error(L, "ERR_INVALID_ARG datastore expects string namespace and key");
        return false;
    }
    size_t nlen = 0, klen = 0;
    const char* n = lua_tolstring(L, 1, &nlen);
    const char* k = lua_tolstring(L, 2, &klen);
    ns.assign(n ? n : "", n ? nlen : 0);
    key.assign(k ? k : "", k ? klen : 0);
    return true;
}

int fn_datastore_get(lua_State* L) {
    LuauSandbox* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    auto* ds = require_datastore(L, sb);
    if (!ds) return 0;
    std::string ns, key;
    if (!datastore_read_args(L, ns, key)) return 0;
    std::string out, err;
    bool found = false;
    if (!ds->get(ns, key, out, found, err)) luaL_error(L, "%s", err.c_str());
    if (!found) { lua_pushnil(L); return 1; }
    crumblt::json::Value parsed;
    std::string perr;
    if (!crumblt::json::Value::parse(out, parsed, perr)) {
        luaL_error(L, "ERR_SERIALIZE stored datastore value is corrupt");
        return 0;
    }
    push_json_value(L, parsed);
    return 1;
}

int fn_datastore_set(lua_State* L) {
    LuauSandbox* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    auto* ds = require_datastore(L, sb);
    if (!ds) return 0;
    std::string ns, key;
    if (!datastore_read_args(L, ns, key)) return 0;
    if (lua_gettop(L) < 3 || lua_isnil(L, 3)) {
        luaL_error(L, "ERR_INVALID_ARG datastore.set value must not be nil");
        return 0;
    }
    std::string text, err;
    if (!encode_lua_json(L, 3, text, err, crumblt::datastore::kMaxValueBytes)) {
        luaL_error(L, "ERR_SERIALIZE %s", err.c_str());
        return 0;
    }
    if (!ds->set(ns, key, text, err)) luaL_error(L, "%s", err.c_str());
    if (!ds->save(err)) luaL_error(L, "ERR_SERIALIZE datastore save failed: %s", err.c_str());
    lua_pushboolean(L, 1);
    return 1;
}

int fn_datastore_remove(lua_State* L) {
    LuauSandbox* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    auto* ds = require_datastore(L, sb);
    if (!ds) return 0;
    std::string ns, key;
    if (!datastore_read_args(L, ns, key)) return 0;
    bool removed = false;
    std::string err;
    if (!ds->remove(ns, key, removed, err)) luaL_error(L, "%s", err.c_str());
    if (removed && !ds->save(err)) luaL_error(L, "ERR_SERIALIZE datastore save failed: %s", err.c_str());
    lua_pushboolean(L, removed ? 1 : 0);
    return 1;
}

int fn_datastore_increment(lua_State* L) {
    LuauSandbox* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    auto* ds = require_datastore(L, sb);
    if (!ds) return 0;
    std::string ns, key;
    if (!datastore_read_args(L, ns, key)) return 0;
    if (lua_gettop(L) < 3 || lua_type(L, 3) != LUA_TNUMBER) {
        luaL_error(L, "ERR_INVALID_ARG datastore.increment expects a number delta");
        return 0;
    }
    double out = 0.0;
    std::string err;
    if (!ds->increment(ns, key, lua_tonumber(L, 3), out, err)) luaL_error(L, "%s", err.c_str());
    if (!ds->save(err)) luaL_error(L, "ERR_SERIALIZE datastore save failed: %s", err.c_str());
    lua_pushnumber(L, out);
    return 1;
}

int fn_datastore_list(lua_State* L) {
    LuauSandbox* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    auto* ds = require_datastore(L, sb);
    if (!ds) return 0;
    if (lua_gettop(L) < 1 || lua_type(L, 1) != LUA_TSTRING) {
        luaL_error(L, "ERR_INVALID_ARG datastore.list expects a string namespace");
        return 0;
    }
    size_t nlen = 0;
    const char* n = lua_tolstring(L, 1, &nlen);
    std::vector<std::string> keys;
    std::string err;
    if (!ds->list_keys(std::string(n ? n : "", n ? nlen : 0), keys, err)) luaL_error(L, "%s", err.c_str());
    lua_newtable(L);
    int i = 1;
    for (const auto& k : keys) {
        lua_pushlstring(L, k.data(), k.size());
        lua_rawseti(L, -2, i++);
    }
    return 1;
}

int fn_datastore_bytes_used(lua_State* L) {
    LuauSandbox* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    auto* ds = require_datastore(L, sb);
    if (!ds) return 0;
    lua_pushnumber(L, static_cast<double>(ds->bytes_used()));
    return 1;
}

void install_datastore_table(lua_State* L, LuauSandbox* sb) {
    lua_newtable(L);
    struct Entry { const char* name; lua_CFunction fn; };
    const Entry entries[] = {
        {"get", fn_datastore_get}, {"set", fn_datastore_set}, {"remove", fn_datastore_remove},
        {"increment", fn_datastore_increment}, {"list", fn_datastore_list},
        {"bytes_used", fn_datastore_bytes_used},
    };
    for (const auto& e : entries) {
        lua_pushlightuserdata(L, sb);
        lua_pushcclosure(L, e.fn, e.name, 1);
        lua_setfield(L, -2, e.name);
    }
    lua_setglobal(L, "datastore");
}

void install_runtime_extensions(lua_State* L, LuauSandbox* sb) {
    if (!L) return;
    // Override Instance.new (installed by install_stdlib) with the M1 stage 2
    // BindableEvent/BindableFunction factory.
    lua_getglobal(L, "Instance");
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushvalue(L, -1);
        lua_setglobal(L, "Instance");
    }
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn_instance_new, "new", 1);
    lua_setfield(L, -2, "new");
    lua_pop(L, 1);

    push_game(L, sb);
    lua_setglobal(L, "game");

    push_tween_service(L, sb);
    lua_pushvalue(L, -1);
    lua_setglobal(L, "TweenService");
    lua_getglobal(L, "services");
    if (lua_istable(L, -1)) {
        lua_pushvalue(L, -2);
        lua_setfield(L, -2, "TweenService");
    }
    lua_pop(L, 1); // services (or nil)
    lua_pop(L, 1); // TweenService

    // M5 GUI convenience namespace: gui.get_player_gui().
    lua_newtable(L);
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn_gui_get_player_gui, "get_player_gui", 1);
    lua_setfield(L, -2, "get_player_gui");
    lua_setglobal(L, "gui");

    // M7 DataStore (capability-checked; server-machine contexts only).
    install_datastore_table(L, sb);
}

bool pump_runtime_events(lua_State* L, LuauSandbox* sb) {
    if (!sb) return true;
    sb->child_events_this_tick = 0;
    sb->child_event_warned = false;
    if (!L) return true;
    bool ok = true;
    const int base = lua_gettop(L);
    try {
        const double now = sb->host_ctx.clock_seconds;
        std::vector<int> ids;
        ids.reserve(sb->tweens.size());
        for (const auto& t : sb->tweens) ids.push_back(t.id);
        std::sort(ids.begin(), ids.end());
        for (int id : ids) {
            LuauSandbox::TweenState* st = find_tween_state(sb, id);
            if (!st || !st->playing) continue;
            const uint32_t target_id = st->target_id;
            if (node_entity(sb, target_id) == entt::null) {
                st->playing = false;
                st->paused = false;
                st->cancelled = true;
                clear_signal_listeners(L, sb, "tween:" + std::to_string(id) + ":Completed");
                continue;
            }
            const TweenInfoValues info = st->info;
            const double elapsed = st->base_elapsed + (now - st->started_at);
            const double t = elapsed - info.delay;
            if (t < 0.0) continue;
            const double cycles = info.repeat_count + 1.0;
            bool done = false;
            double alpha = 0.0;
            if (info.time <= 0.0) {
                done = true;
                alpha = info.reverses ? 0.0 : 1.0;
            } else {
                const double cycle_span = info.reverses ? info.time * 2.0 : info.time;
                const double total = cycle_span * cycles;
                if (t >= total) {
                    done = true;
                    alpha = info.reverses ? 0.0 : 1.0;
                } else if (info.reverses) {
                    double in_cycle = std::fmod(t, cycle_span);
                    if (in_cycle < 0.0) in_cycle = 0.0;
                    alpha = in_cycle <= info.time ? in_cycle / info.time
                                                  : 2.0 - in_cycle / info.time;
                } else {
                    double in_cycle = std::fmod(t, cycle_span);
                    if (in_cycle < 0.0) in_cycle = 0.0;
                    alpha = in_cycle / info.time;
                }
            }
            if (alpha < 0.0) alpha = 0.0;
            if (alpha > 1.0) alpha = 1.0;
            const double eased = tween_ease(info.easing_style, info.easing_direction, alpha);
            for (const auto& prop : st->props) {
                LuauSandbox::TweenPropValue v;
                if (prop.goal.kind == 0) {
                    v.kind = 0;
                    v.n = prop.from.n + (prop.goal.n - prop.from.n) * eased;
                    v.b = v.n >= 0.5;
                } else if (prop.goal.kind == 1) {
                    v.kind = 1;
                    v.x = prop.from.x + (prop.goal.x - prop.from.x) * eased;
                    v.y = prop.from.y + (prop.goal.y - prop.from.y) * eased;
                    v.z = prop.from.z + (prop.goal.z - prop.from.z) * eased;
                } else {
                    v.kind = 2;
                    v.b = eased >= 0.5 ? prop.goal.b : prop.from.b;
                    v.n = v.b ? 1.0 : 0.0;
                }
                apply_tween_value(sb, target_id, prop, v);
            }
            if (done) {
                const std::string key = "tween:" + std::to_string(id) + ":Completed";
                st->playing = false;
                st->finished = true;
                st->paused = false;
                // Never touch st after firing: a listener may Destroy or Play it.
                signal_fire(L, sb, key, key, 1, 0);
                lua_settop(L, base);
            }
        }
        lua_settop(L, base);
    } catch (const std::exception& e) {
        try { lua_settop(L, base); } catch (...) {}
        sb->last_error = std::string("runtime events: ") + e.what();
        ok = false;
    } catch (...) {
        try { lua_settop(L, base); } catch (...) {}
        sb->last_error = "runtime events: unknown Luau exception";
        ok = false;
    }
    return ok;
}

void emit_sandbox_output(LuauSandbox* sb, int level, const std::string& text) {
    emit_output(sb, level, text);
}

void push_node_handle(lua_State* L, LuauSandbox* sb, uint32_t entity_id) {
    push_node(L, sb, false, "", entity_id);
}

bool bridge_call_export(ScriptBridge& bridge, uint32_t caller_id, const std::string& caller_context,
                        bool caller_server_instance, uint32_t target_id, const std::string& fn,
                        const ScriptValue& arg, bool has_arg, ScriptValue* out, std::string& error) {
    const auto it = bridge.peers.find(target_id);
    if (it == bridge.peers.end() || !it->second.sandbox) {
        error = "script peer is not loaded";
        return false;
    }
    ScriptPeer peer = it->second;
    if (!context_allows_direct(caller_context, caller_server_instance, peer.context, peer.server_instance,
                               caller_id != 0 && caller_id == target_id)) {
        error = std::string("context_denied: ") + ascii_lower(caller_context) + " cannot call " + ascii_lower(peer.context);
        return false;
    }
    std::vector<ScriptValue> args;
    if (has_arg) args.push_back(arg);
    return invoke_export(peer.sandbox, peer, fn, args, out, error);
}

bool bridge_require_allowed(const ScriptBridge& bridge, uint32_t caller_id, const std::string& caller_context,
                            bool caller_server_instance, uint32_t target_id) {
    (void)caller_id;
    const auto it = bridge.peers.find(target_id);
    if (it == bridge.peers.end() || !it->second.sandbox) return false;
    const ScriptPeer& peer = it->second;
    return context_allows_require_script(caller_context, peer.context, peer.service, caller_server_instance);
}

LuauSandbox::~LuauSandbox() { cleanup(); }

bool LuauSandbox::has_object_capability(const char* cap) const {
    const auto* caps = host_ctx.capabilities;
    if (!caps) return true;
    if (caps->find(cap) != caps->end()) return true;
    // Studio plugins never get the legacy full-trust fallback: their sandbox
    // capability set is mapped explicitly from granted plugin capabilities.
    if (host_ctx.plugin_instance != nullptr) return false;
    // Legacy-manifest trust is carried explicitly from manifest parsing and
    // per-script resolution; it is never inferred from the absence of a few
    // capability names (explicit allow lists and v1 manifests are exact).
    return host_ctx.legacy_full_object_trust;
}

bool LuauSandbox::service_visible(const std::string& canonical_service) const {
    const std::string canon = crumblt::ecs::canonical_service_name(canonical_service);
    if (canon == "Workspace" || canon == "Lighting" || canon == "ReplicatedStorage") return true;
    if (canon == "Players" || canon == "StarterGui" || canon == "StarterPlayer" || canon == "PlayerGui") return true;
    if (canon.rfind("PlayerStorage", 0) == 0) {
        if (allow_server_services) return true;
        return !player_service.empty() &&
               crumblt::ecs::canonical_service_name(player_service) == canon;
    }
    return allow_server_services;
}

void LuauSandbox::clear_node_refs() {
    if (L) {
        for (auto& kv : node_refs) lua_unref(L, kv.second);
    }
    node_refs.clear();
}

void LuauSandbox::bind_bridge(ScriptBridge* b, uint32_t entity_id, std::string service, bool server_instance) {
    unbind_bridge();
    bridge = b;
    bridge_service = std::move(service);
    bridge_server_instance = server_instance;
    bridge_entity_id = entity_id;
    if (bridge && entity_id != 0) {
        ScriptPeer peer;
        peer.sandbox = this;
        peer.context = caller_context;
        peer.service = bridge_service;
        peer.server_instance = bridge_server_instance;
        bridge->peers[entity_id] = std::move(peer);
    }
}

void LuauSandbox::unbind_bridge() {
    if (bridge && bridge_entity_id != 0) {
        auto it = bridge->peers.find(bridge_entity_id);
        if (it != bridge->peers.end() && it->second.sandbox == this) it->second.sandbox = nullptr;
    }
    bridge = nullptr;
    bridge_entity_id = 0;
}

void LuauSandbox::dispatch_event(const std::string& name, const ScriptValue& payload) {
    if (!L) return;
    const std::string key = "evt:" + name;
    if (signal_states.find(key) == signal_states.end()) return;
    const int base = lua_gettop(L);
    push_value(L, payload);
    signal_fire(L, this, key, "event " + name, base + 1, 1);
    lua_settop(L, base);
}

bool LuauSandbox::dispatch_remote_event(const std::string& name, const std::string& payload_json,
                                         uint32_t caller_id, bool include_caller) {
    if (!L) return false;
    uint32_t rid = 0;
    find_remote_entity(this, name, "RemoteEvent", rid);
    if (rid != 0) {
        const std::string key = "remote:" + std::to_string(rid) + ":" +
                                (include_caller ? "OnServerEvent" : "OnClientEvent");
        auto it = signal_states.find(key);
        const bool has_listeners = it != signal_states.end() &&
            (!it->second.listeners.empty() || !it->second.waiters.empty());
        if (has_listeners) {
            const int base = lua_gettop(L);
            const ScriptValue payload = script_value_from_json(payload_json);
            if (include_caller) {
                lua_pushnumber(L, static_cast<double>(caller_id));
                push_value(L, payload);
                signal_fire(L, this, key, "remote " + name, base + 1, 2);
            } else {
                push_value(L, payload);
                signal_fire(L, this, key, "remote " + name, base + 1, 1);
            }
            lua_settop(L, base);
            return true;
        }
    }
    const int base = lua_gettop(L);
    lua_getglobal(L, "on_remote_event");
    if (!lua_isfunction(L, -1)) { lua_settop(L, base); return false; }
    lua_pushlstring(L, name.data(), name.size());
    push_value(L, script_value_from_json(payload_json));
    lua_pushnumber(L, static_cast<double>(caller_id));
    if (!consume_tick_callback()) {
        lua_settop(L, base);
        return false;
    }
    std::string perr;
    if (!safe_pcall(L, 3, 0, 0, perr)) {
        emit_output(this, 1, "on_remote_event error (cid=0): " + perr);
    }
    lua_settop(L, base);
    return true;
}

bool LuauSandbox::dispatch_remote_invoke(const std::string& name, const std::string& payload_json,
                                          uint32_t caller_id, bool include_caller,
                                          std::string& result_json, std::string& error) {
    result_json.clear();
    error.clear();
    if (!L) { error = "ERR_NO_HANDLER no Luau runtime"; return false; }
    uint32_t rid = 0;
    find_remote_entity(this, name, "RemoteFunction", rid);
    const int base = lua_gettop(L);
    auto read_return = [&](std::string& out_err) -> bool {
        ScriptValue val;
        if (!remote_value_from_lua(L, -1, val, 0, out_err)) return false;
        result_json = script_value_to_json(val);
        return true;
    };
    if (rid != 0) {
        const std::string ckey = std::to_string(rid) + (include_caller ? ":OnServerInvoke" : ":OnClientInvoke");
        auto it = remote_callbacks.find(ckey);
        if (it != remote_callbacks.end() && it->second != 0) {
            lua_getref(L, it->second);
            if (lua_isfunction(L, -1)) {
                int nargs = 0;
                if (include_caller) {
                    lua_pushnumber(L, static_cast<double>(caller_id));
                    ++nargs;
                }
                push_value(L, script_value_from_json(payload_json));
                ++nargs;
                if (!consume_tick_callback()) {
                    lua_settop(L, base);
                    error = "ERR_LIMIT callback rate limit exceeded";
                    return false;
                }
                std::string perr;
                if (!safe_pcall(L, nargs, 1, 0, perr)) {
                    lua_settop(L, base);
                    error = "ERR_SCRIPT invoke handler failed: " + perr;
                    return false;
                }
                std::string conv_err;
                if (!read_return(conv_err)) {
                    lua_settop(L, base);
                    error = conv_err;
                    return false;
                }
                lua_settop(L, base);
                return true;
            }
            lua_pop(L, 1);
        }
    }
    lua_getglobal(L, "on_remote_invoke");
    if (!lua_isfunction(L, -1)) {
        lua_settop(L, base);
        error = "ERR_NO_HANDLER no remote invoke handler";
        return false;
    }
    lua_pushlstring(L, name.data(), name.size());
    push_value(L, script_value_from_json(payload_json));
    lua_pushnumber(L, static_cast<double>(caller_id));
    if (!consume_tick_callback()) {
        lua_settop(L, base);
        error = "ERR_LIMIT callback rate limit exceeded";
        return false;
    }
    std::string perr;
    if (!safe_pcall(L, 3, 1, 0, perr)) {
        lua_settop(L, base);
        error = "ERR_SCRIPT invoke handler failed: " + perr;
        return false;
    }
    std::string conv_err;
    if (!read_return(conv_err)) {
        lua_settop(L, base);
        error = conv_err;
        return false;
    }
    lua_settop(L, base);
    return true;
}

void LuauSandbox::resolve_remote_invoke(uint32_t cid, bool ok, const std::string& result_json,
                                        const std::string& error) {
    if (cid == 0) return;
    auto it = pending_remote_invokes.find(cid);
    if (it == pending_remote_invokes.end()) {
        if (resolved_remote_invokes.size() > 256) resolved_remote_invokes.clear();
        ResolvedRemoteInvoke r;
        r.ok = ok;
        r.result_json = result_json.empty() ? std::string("null") : result_json;
        r.error = error;
        resolved_remote_invokes[cid] = std::move(r);
        return;
    }
    const int entry_id = it->second;
    pending_remote_invokes.erase(it);
    if (!L) return;
    const int base = lua_gettop(L);
    if (ok) {
        push_value(L, script_value_from_json(result_json.empty() ? std::string("null") : result_json));
    } else {
        emit_output(this, 1, "remote invoke error (cid=" + std::to_string(cid) + "): " + error);
        lua_pushnil(L);
    }
    (void)scheduler_wake_entry(L, entry_id, base + 1, 1);
    lua_settop(L, base);
}

void LuauSandbox::cancel_pending_remote_invokes() {
    pending_remote_invokes.clear();
    resolved_remote_invokes.clear();
}
void LuauSandbox::remove_signal_waiter(int entry_id) {
    if (entry_id == 0) return;
    for (auto& kv : signal_states) {
        auto& w = kv.second.waiters;
        w.erase(std::remove(w.begin(), w.end(), entry_id), w.end());
    }
}



void LuauSandbox::register_module(const ModuleSource& module) {
    // Re-registering the same module (by path, name, or id) replaces it so
    // a changed source never resolves to a stale entry.
    for (auto& existing : modules) {
        const bool same_path = !module.path.empty() && existing.path == module.path;
        const bool same_id = module.entity_id != 0 && existing.entity_id == module.entity_id;
        const bool same_name = !module.name.empty() && existing.name == module.name && existing.path == module.path;
        if (same_path || same_id || same_name) { existing = module; return; }
        (void)same_name;
    }
    modules.push_back(module);
}

void LuauSandbox::clear_modules() {
    modules.clear();
    module_refs.clear();
    module_loading.clear();
}

bool LuauSandbox::init(crumblt::RoomState* room, uint64_t budget, size_t max_memory_bytes,
                       crumblt::Registry* registry,
                       std::unordered_map<uint32_t, entt::entity>* id_to_entity,
                       uint32_t* next_ugc_id,
                       const std::unordered_set<std::string>* capabilities,
                       std::vector<uint32_t>* online_user_ids,
                       const std::string& script_id,
                       uint64_t instance_generation,
                       bool persist_across_reload,
                       uint32_t owner_entity_id,
                       uint32_t spawn_limit_in) {
    // Wrapped: under a tiny hard cap, luaL_openlibs itself can throw
    // lua_exception; a script load must never take down the host.
    try { return init_inner(room, budget, max_memory_bytes, registry, id_to_entity, next_ugc_id, capabilities, online_user_ids, script_id, instance_generation, persist_across_reload, owner_entity_id, spawn_limit_in); }
    catch (const std::exception& e) { last_error = std::string("init: ") + e.what(); cleanup(); return false; }
    catch (...) { last_error = "init: unknown exception"; cleanup(); return false; }
}

bool LuauSandbox::init_inner(crumblt::RoomState* room, uint64_t budget, size_t max_memory_bytes,
                       crumblt::Registry* registry,
                       std::unordered_map<uint32_t, entt::entity>* id_to_entity,
                       uint32_t* next_ugc_id,
                       const std::unordered_set<std::string>* capabilities,
                       std::vector<uint32_t>* online_user_ids,
                       const std::string& script_id,
                       uint64_t instance_generation,
                       bool persist_across_reload,
                       uint32_t owner_entity_id,
                       uint32_t spawn_limit_in) {
    cleanup();
    if (max_memory_bytes < kMinMemoryLimitBytes) max_memory_bytes = kMinMemoryLimitBytes;
    if (max_memory_bytes > kMaxMemoryLimitBytes) max_memory_bytes = kMaxMemoryLimitBytes;
    instruction_budget = budget;
    memory_limit = max_memory_bytes;
    spawn_limit = spawn_limit_in;
    owned_entity_ids.clear();
    modules.clear();
    module_refs.clear();
    module_loading.clear();
    node_refs.clear();
    signal_states.clear();
    next_listener_id = 1;
    next_instance_id = 1;
    bindable_destroyed.clear();
    tweens.clear();
    next_tween_id = 1;
    child_events_this_tick = 0;
    child_event_warned = false;
    script_require_refs.clear();
    stdlib_rng_state = 0;
    last_error.clear(); loaded_path.clear(); module_name.clear(); module_byte_size = 0;
    has_init = has_on_tick = has_on_user_enter = has_on_user_leave = has_on_serialize = has_on_deserialize = false;

    host_ctx.room = room;
    host_ctx.registry = registry;
    host_ctx.id_to_entity = id_to_entity;
    host_ctx.next_ugc_id = next_ugc_id;
    host_ctx.capabilities = capabilities;
    host_ctx.legacy_full_object_trust = false;
    host_ctx.online_user_ids = online_user_ids;
    host_ctx.script_id = script_id;
    host_ctx.instance_generation = instance_generation;
    host_ctx.persist_across_reload = persist_across_reload;
    host_ctx.owner_entity_id = owner_entity_id;
    host_ctx.spawn_limit = spawn_limit_in;
    host_ctx.owned_entity_ids = &owned_entity_ids;
    host_ctx.script_name.clear();
    host_ctx.script_context = caller_context;
    host_ctx.current_tick = 0;
    host_ctx.logged_capability_denials.clear();
    host_ctx.log_limiter.reset();

    auto* alloc = new AllocState{0, memory_limit, false};
    L = lua_newstate(capped_alloc, alloc);
    if (!L) { delete alloc; last_error = "lua_newstate failed"; return false; }
    luaL_openlibs(L); // base+stdlib; io/os/package were never registered by Luau's openlibs
    strip_globals(L);
    bind_host(L, this);
    // M1 stdlib (types, task scheduler, clock, JSON, RNG, raycast) installs
    // after the host hooks and before the global freeze loop below.
    install_stdlib(L, this);
    // M1 stage 2 runtime: Instance.new (BindableEvent/BindableFunction),
    // TweenService, game:GetService and services.TweenService. Must run
    // before the readonly freeze below so services.TweenService can be added.
    install_runtime_extensions(L, this);
    // NOTE: intentionally NOT luaL_sandbox(L) -- it freezes the globals
    // table readonly, so a chunk could never define init/on_tick.
    // Instead: freeze the stdlib tables (they stay readable) and keep
    // _G writable (scripts define their exports there); dangerous
    // globals were already stripped above and io/os/package are never
    // opened by Luau's luaL_openlibs.
    {
        lua_pushnil(L);
        while (lua_next(L, LUA_GLOBALSINDEX) != 0) {
            // Skip _G itself: it IS the globals table and must stay writable
            // so chunks can define init/on_tick exports.
            const char* key = lua_tostring(L, -2);
            const bool is_globals_self = key && std::strcmp(key, "_G") == 0;
            if (!is_globals_self && lua_istable(L, -1)) lua_setreadonly(L, -1, true);
            lua_pop(L, 1);
        }
        lua_pushliteral(L, "");
        if (lua_getmetatable(L, -1)) { lua_setreadonly(L, -1, true); lua_pop(L, 2); }
        else lua_pop(L, 1);
        lua_getglobal(L, "env");
        if (lua_istable(L, -1)) lua_setreadonly(L, -1, true);
        lua_pop(L, 1);
    }
    // Per-tick instruction budget via Luau's interrupt callback (the
    // lua_sethook equivalent). Counter resets in pcall_global per call.
    if (auto* cb = lua_callbacks(L)) {
        cb->userdata = this;
        cb->interrupt = instruction_interrupt;
        cb->debugprotectederror = protected_error_callback;
    }
    return true;
}

bool LuauSandbox::load_source(const std::string& source, const std::string& name, bool run_init) {
    if (!L) { last_error = "no Luau state"; return false; }
    module_name = name;
    host_ctx.script_name = name;
    module_byte_size = source.size();
    Luau::CompileOptions opts;
    opts.optimizationLevel = 1;
    opts.debugLevel = 1;
    std::string bytecode;
    try {
        bytecode = Luau::compile(source, opts);
    } catch (const Luau::CompileError& e) {
        last_error = std::string("compile error: ") + e.what();
        emit_output(this, 2, last_error);
        return false;
    }
    if (bytecode.empty()) { last_error = "empty bytecode"; return false; }
    int status = 0;
    try { status = luau_load(L, name.c_str(), bytecode.data(), bytecode.size(), LUA_GLOBALSINDEX); } catch (const std::exception& e) { last_error = std::string("load error: ") + e.what(); return false; } // chunks define init/on_tick directly in _G
    if (status != LUA_OK) {
        const char* msg = lua_tostring(L, -1);
        last_error = std::string("load error: ") + (msg ? msg : "unknown");
        emit_output(this, 2, last_error);
        if (status != 0) lua_pop(L, 1);
        return false;
    }
    {
        std::string perr;
        if (!safe_pcall(L, 0, 0, 0, perr)) {
            last_error = "chunk error: " + perr;
            emit_output(this, 2, last_error);
            return false;
        }
    }
    refresh_exports(L, this);
    if (!pending_restore_blob.empty()) {
        if (!restore_state_blob(pending_restore_blob)) {
            emit_output(this, 2, "state restore failed: " + last_error);
            pending_restore_blob.clear();
            return false;
        }
        pending_restore_blob.clear();
    }
    if (run_init && has_init) {
        // init runs on a managed coroutine: if it calls task.wait/task.spawn
        // it yields and stays scheduled; load_source still returns success.
        if (!pcall_global(this, "init", 0, false, "init")) return false;
    }
    return true;
}

bool LuauSandbox::load_file(const std::string& path, const std::string& name, bool run_init) {
    std::ifstream in(path, std::ios::binary);
    if (!in) { last_error = "cannot open script file: " + path; return false; }
    std::string source((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    loaded_path = path;
    return load_source(source, name, run_init);
}

bool LuauSandbox::call_global(const char* name, double arg1, bool has_arg, const char* label) {
    return pcall_global(this, name, arg1, has_arg, label);
}

bool LuauSandbox::execute_on_tick(double dt_seconds) {
    HostEntryGuard entry_guard(this);
    tick_callbacks = 0;
    tick_callback_limit_warned = false;
    bool ok = true;
    if (!has_on_tick) {
        if (L) ok = pump_task_scheduler(L, this);
    } else {
        ok = pcall_global(this, "on_tick", dt_seconds, true, "on_tick");
    }
    if (L) {
        if (!pump_runtime_events(L, this)) ok = false;
    }
    return ok;
}

bool LuauSandbox::execute_on_user_enter(uint32_t user_entity_id) {
    host_ctx.local_user_entity_id = user_entity_id;
    if (!has_on_user_enter) return true;
    return pcall_global(this, "on_user_enter", static_cast<double>(user_entity_id), true, "on_user_enter");
}

bool LuauSandbox::execute_on_user_leave(uint32_t user_entity_id) {
    host_ctx.local_user_entity_id = user_entity_id;
    if (!has_on_user_leave) return true;
    return pcall_global(this, "on_user_leave", static_cast<double>(user_entity_id), true, "on_user_leave");
}

bool LuauSandbox::capture_state_blob(std::vector<uint8_t>& out_blob) {
    out_blob.clear();
    if (!L || !has_on_serialize) return false;
    lua_getglobal(L, "on_serialize");
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return false; }
    {
        std::string perr;
        if (!safe_pcall(L, 0, 1, 0, perr)) { last_error = "on_serialize: " + perr; return false; }
    }
    if (false) {
        const char* msg = lua_tostring(L, -1);
        last_error = std::string("on_serialize: ") + (msg ? msg : "unknown");
        lua_pop(L, 1);
        return false;
    }
    size_t len = 0;
    const char* data = lua_tolstring(L, -1, &len);
    if (!data) { lua_pop(L, 1); last_error = "on_serialize must return a string"; return false; }
    out_blob.assign(reinterpret_cast<const uint8_t*>(data), reinterpret_cast<const uint8_t*>(data) + len);
    lua_pop(L, 1);
    return true;
}

bool LuauSandbox::restore_state_blob(const std::vector<uint8_t>& blob) {
    if (blob.empty()) return true;
    if (!L || !has_on_deserialize) { last_error = "no on_deserialize export"; return false; }
    lua_getglobal(L, "on_deserialize");
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); last_error = "on_deserialize missing"; return false; }
    lua_pushlstring(L, reinterpret_cast<const char*>(blob.data()), blob.size());
    {
        std::string perr;
        if (!safe_pcall(L, 1, 0, 0, perr)) { last_error = "on_deserialize: " + perr; return false; }
    }
    if (false) {
        const char* msg = lua_tostring(L, -1);
        last_error = std::string("on_deserialize: ") + (msg ? msg : "unknown");
        lua_pop(L, 1);
        return false;
    }
    return true;
}

void LuauSandbox::cleanup() {
    unbind_bridge();
    unbind_gui();
    if (!L) {
        host_entry_depth = 0;
        budget_error_unwinding = false;
        tick_callbacks = 0;
        tick_callback_limit_warned = false;
        stdlib_rng_state = 0;
        signal_states.clear();
        bindable_destroyed.clear();
        tweens.clear();
        remote_callbacks.clear();
        pending_remote_invokes.clear();
        resolved_remote_invokes.clear();
        next_listener_id = 1;
        next_instance_id = 1;
        next_tween_id = 1;
        child_events_this_tick = 0;
        child_event_warned = false;
        return;
    }
    if (has_on_serialize) { /* server captures before cleanup; nothing to do here */ }
    cancel_task_scheduler(L);
    stdlib_rng_state = 0;
    lua_State* st = L;
    void* alloc_ud = nullptr;
    lua_getallocf(st, &alloc_ud);
    try { lua_close(st); } catch (...) { /* GC callbacks must never crash the room */ }
    delete static_cast<AllocState*>(alloc_ud);
    L = nullptr;
    module_refs.clear();
    module_loading.clear();
    node_refs.clear();
    // State is closed: drop signal/tween bookkeeping without lua_unref.
    signal_states.clear();
    next_listener_id = 1;
    next_instance_id = 1;
    bindable_destroyed.clear();
    tweens.clear();
    next_tween_id = 1;
    child_events_this_tick = 0;
    child_event_warned = false;
    script_require_refs.clear();
    remote_callbacks.clear();
    pending_remote_invokes.clear();
    resolved_remote_invokes.clear();
    host_entry_depth = 0;
    budget_error_unwinding = false;
    tick_callbacks = 0;
    tick_callback_limit_warned = false;
    has_init = has_on_tick = has_on_user_enter = has_on_user_leave = has_on_serialize = has_on_deserialize = false;
}

size_t LuauSandbox::despawn_owned_entities() {
    size_t removed = 0;
    if (!host_ctx.registry) { owned_entity_ids.clear(); return 0; }
    for (uint32_t id : owned_entity_ids) {
        entt::entity entity = host_ctx.resolve_entity(id);
        if (entity == entt::null || !host_ctx.registry->valid(entity)) continue;
        const auto* owner = host_ctx.registry->try_get<crumblt::ecs::UgcOwner>(entity);
        if (!owner || owner->script_id != host_ctx.script_id || owner->instance_generation != host_ctx.instance_generation) continue;
        host_ctx.registry->destroy(entity);
        if (host_ctx.id_to_entity)
            for (auto it = host_ctx.id_to_entity->begin(); it != host_ctx.id_to_entity->end(); ) {
                if (it->second == entity) it = host_ctx.id_to_entity->erase(it); else ++it;
            }
        ++removed;
    }
    owned_entity_ids.clear();
    return removed;
}

size_t LuauSandbox::despawn_owned(crumblt::Registry& registry,
                                  std::unordered_map<uint32_t, entt::entity>& id_to_entity,
                                  const std::string& script_id,
                                  std::optional<uint64_t> generation) {
    size_t removed = 0;
    std::vector<entt::entity> victims;
    for (auto [entity, owner] : registry.view<const crumblt::ecs::UgcOwner>().each()) {
        if (owner.script_id != script_id) continue;
        if (generation && owner.instance_generation != *generation) continue;
        victims.push_back(entity);
    }
    for (entt::entity e : victims) {
        registry.destroy(e);
        for (auto it = id_to_entity.begin(); it != id_to_entity.end(); ) {
            if (it->second == e) it = id_to_entity.erase(it); else ++it;
        }
        ++removed;
    }
    return removed;
}

} // namespace crumblt::luau
