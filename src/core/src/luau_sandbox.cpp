#include "crumblt/core/luau_sandbox.hpp"
#include "crumblt/core/luau_stdlib.hpp"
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
        // Error ONCE: raising again at every safepoint during unwind
        // recurses into nested errors and blows the C++ stack.
        sb->instructions_used = 0;
        luaL_error(L, "Luau instruction budget exceeded");
    }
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
    if (!sb || !sb->host_ctx.registry || id == 0) return entt::null;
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
    return false;
}

void push_component_proxy(lua_State* L, LuauSandbox* sb, uint32_t owner_id, const char* comp);

int deny_object(lua_State* L, LuauSandbox* sb, const char* cap) {
    if (!sb || sb->host_ctx.note_capability_denial(cap)) {
        std::cerr << "[Luau Host ABI] Capability denied: " << cap << " by script '"
                  << (sb ? sb->host_ctx.script_id : std::string("?")) << "'\n";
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
    target->instructions_used = 0;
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
    target->instructions_used = 0;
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
    (void)key;
    return has;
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

int fn_event_connect(lua_State* L);
int fn_event_object_index(lua_State* L);

void push_event_object(lua_State* L, LuauSandbox* sb, const std::string& name) {
    lua_newtable(L);
    lua_pushlstring(L, name.data(), name.size());
    lua_setfield(L, -2, "__crumblt_event");
    lua_newtable(L);
    lua_pushlightuserdata(L, sb);
    lua_pushlstring(L, name.data(), name.size());
    lua_pushcclosure(L, fn_event_object_index, "__index", 2);
    lua_setfield(L, -2, "__index");
    lua_pushliteral(L, "CrumbltEvent");
    lua_setfield(L, -2, "__metatable");
    lua_setmetatable(L, -2);
}

int fn_events_index(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    if (!sb || lua_type(L, 2) != LUA_TSTRING) { lua_pushnil(L); return 1; }
    const std::string name = lua_tostring(L, 2);
    push_event_object(L, sb, name);
    return 1;
}

int fn_event_object_index(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    const char* name_ptr = lua_tostring(L, lua_upvalueindex(2));
    if (!sb || !name_ptr || lua_type(L, 2) != LUA_TSTRING) { lua_pushnil(L); return 1; }
    const std::string key = lua_tostring(L, 2);
    if (key == "Connect") {
        lua_pushlightuserdata(L, sb);
        lua_pushlstring(L, name_ptr, std::strlen(name_ptr));
        lua_pushcclosure(L, fn_event_connect, "Connect", 2);
        return 1;
    }
    lua_pushnil(L);
    return 1;
}

int fn_event_connect(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    const char* name_ptr = lua_tostring(L, lua_upvalueindex(2));
    if (!sb || !name_ptr) { lua_pushnil(L); return 1; }
    if (!sb->has_object_capability("call_scripts")) { deny_object(L, sb, "call_scripts"); return 0; }
    if (!lua_isfunction(L, 2)) {
        luaL_error(L, "Connect: expected a function");
        return 0;
    }
    lua_pushvalue(L, 2);
    const int ref = lua_ref(L, -1);
    lua_pop(L, 1);
    sb->event_refs[name_ptr].push_back(ref);
    lua_pushboolean(L, 1);
    return 1;
}

bool is_node_method(const char* key) {
    static const char* const methods[] = {
        "FindFirstChild", "GetChildren", "GetDescendants", "IsA",
        "GetFullName", "GetAttribute", "SetAttribute", "GetComponent",
        "CreateChild", "Destroy", "Fire", "Raycast"
    };
    for (const char* m : methods) if (std::strcmp(key, m) == 0) return true;
    return false;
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

    if (is_node_method(key.c_str())) {
        lua_pushlightuserdata(L, sb);
        lua_pushlstring(L, key.data(), key.size());
        lua_pushcclosure(L, fn_node_method, key.c_str(), 2);
        return 1;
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

    if (node.is_service) {
        if (node.service == "ReplicatedStorage" && key == "Events") {
            push_events_hub(L, sb);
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
        if (!check_object_cap(L, sb, "hierarchy_write")) return 0;
        if (lua_type(L, 2) != LUA_TSTRING) { luaL_error(L, "CreateChild: className must be a string"); return 0; }
        const std::string cls = lua_tostring(L, 2);
        if (cls != "Part" && cls != "Entity" && cls != "Folder" && cls != "Model" && cls != "Light") {
            luaL_error(L, "CreateChild: unsupported class '%s'", cls.c_str());
            return 0;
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

        if (cls == "Folder" || cls == "Model") {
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
        for (uint32_t did : destroy_ids) {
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
    if (!sb->has_object_capability("call_scripts")) return require_fail(L, sb, "capability denied: call_scripts");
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
    // Legacy manifests (written before the scene object model) declared none
    // of the object capabilities; they keep full trust. A manifest that opts
    // into any object capability is enforced exactly.
    const bool any_object_cap = caps->find("hierarchy_read") != caps->end() ||
                                caps->find("hierarchy_write") != caps->end() ||
                                caps->find("call_scripts") != caps->end();
    return !any_object_cap;
}

bool LuauSandbox::service_visible(const std::string& canonical_service) const {
    const std::string canon = crumblt::ecs::canonical_service_name(canonical_service);
    if (canon == "Workspace" || canon == "Lighting" || canon == "ReplicatedStorage") return true;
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
    auto it = event_refs.find(name);
    if (it == event_refs.end()) return;
    const std::vector<int> refs = it->second;
    for (const int ref : refs) {
        lua_getref(L, ref);
        if (!lua_isfunction(L, -1)) { lua_pop(L, 1); continue; }
        push_value(L, payload);
        instructions_used = 0;
        std::string perr;
        if (!safe_pcall(L, 1, 0, 0, perr)) {
            emit_output(this, 1, "event " + name + " listener error: " + perr);
        }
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
    event_refs.clear();
    script_require_refs.clear();
    stdlib_rng_state = 0;
    last_error.clear(); loaded_path.clear(); module_name.clear(); module_byte_size = 0;
    has_init = has_on_tick = has_on_user_enter = has_on_user_leave = has_on_serialize = has_on_deserialize = false;

    host_ctx.room = room;
    host_ctx.registry = registry;
    host_ctx.id_to_entity = id_to_entity;
    host_ctx.next_ugc_id = next_ugc_id;
    host_ctx.capabilities = capabilities;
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
    if (auto* cb = lua_callbacks(L)) { cb->userdata = this; cb->interrupt = instruction_interrupt; }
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
    instructions_used = 0;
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
    if (!has_on_tick) return L ? pump_task_scheduler(L, this) : true;
    return pcall_global(this, "on_tick", dt_seconds, true, "on_tick");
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
    instructions_used = 0;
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
    instructions_used = 0;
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
    if (!L) { stdlib_rng_state = 0; return; }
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
    event_refs.clear();
    script_require_refs.clear();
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
