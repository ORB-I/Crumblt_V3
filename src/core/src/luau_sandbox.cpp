#include "crumblt/core/luau_sandbox.hpp"
#include "crumblt/core/ecs.hpp"
#include "crumblt/core/ecs/snapshot.hpp"
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <algorithm>

#include "crumblt/core/logger.hpp"

#include <Luau/Compiler.h>
#include <lua.h>
#include <lualib.h>

namespace crumblt::luau {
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
    const std::string tag = (level == 2 ? "[Luau error]" : level == 1 ? "[Luau warn]" : "[Luau print]");
    const std::string msg = sb ? (tag + " (script '" + sb->host_ctx.script_id + "') " + clean)
                               : (tag + " " + clean);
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
    std::cerr << "[Luau Host ABI] Capability denied: " << cap << " by script '"
              << (sb ? sb->host_ctx.script_id : std::string("?")) << "'\n";
    luaL_error(L, "capability denied: %s", cap); return 0;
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

// ModuleScript lookup for require(arg): numeric arg = entity id;
// string arg = exact module_path, then name, then path stem, then "id:<n>".
const ModuleSource* find_module(const LuauSandbox* sb, bool numeric, lua_Integer id, const std::string& key) {
    if (!sb) return nullptr;
    auto by_id = [&](uint32_t want) -> const ModuleSource* {
        for (const auto& m : sb->modules) if (m.entity_id == want && want != 0) return &m;
        return nullptr;
    };
    if (numeric) return id > 0 ? by_id(static_cast<uint32_t>(id)) : nullptr;
    for (const auto& m : sb->modules) if (!m.path.empty() && m.path == key) return &m;
    for (const auto& m : sb->modules) if (!m.name.empty() && m.name == key) return &m;
    // Service-qualified Roblox-style reference: "sm.MyModule",
    // "ServerModules.MyModule", "shared.Foo", "World.Bar".
    const size_t dot = key.find('.');
    if (dot != std::string::npos && dot > 0 && dot + 1 < key.size()) {
        std::string svc;
        if (crumblt::ecs::resolve_service_token(key.substr(0, dot), svc)) {
            const std::string rest = key.substr(dot + 1);
            for (const auto& m : sb->modules) {
                if (m.name == rest && !m.service.empty() && m.service == svc) return &m;
            }
        }
    }
    for (const auto& m : sb->modules) {
        if (m.path.empty()) continue;
        const std::string stem = std::filesystem::path(m.path).stem().string();
        if (!stem.empty() && stem == key) return &m;
    }
    if (key.rfind("id:", 0) == 0) {
        try { return by_id(static_cast<uint32_t>(std::stoul(key.substr(3)))); } catch (...) { return nullptr; }
    }
    return nullptr;
}

int fn_require(lua_State* L) {
    auto* sb = sandbox_of(L);
    if (!sb) { luaL_error(L, "require: no sandbox"); return 0; }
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
        // Module handle from services.<Service>.<Name> (e.g. require(sm.MyModule)).
        lua_getfield(L, 1, "__crumblt_module_id");
        if (lua_isnumber(L, -1)) {
            numeric = true;
            numeric_id = lua_tointeger(L, -1);
            key = "id:" + std::to_string(static_cast<long long>(numeric_id));
        }
        lua_pop(L, 1);
        if (!numeric) {
            luaL_error(L, "require expects an entity id (number), a module name/path (string), or services.<Service>.<Name>");
            return 0;
        }
    } else {
        luaL_error(L, "require expects an entity id (number), a module name/path (string), or services.<Service>.<Name>");
        return 0;
    }
    const ModuleSource* mod = find_module(sb, numeric, numeric_id, key);
    if (!mod) {
        luaL_error(L, "require: module '%s' not found", key.c_str());
        return 0;
    }
    const std::string display = !mod->path.empty() ? mod->path : (!mod->name.empty() ? mod->name : key);
    if (mod->runtime != "luau") {
        luaL_error(L, "require: module '%s' uses runtime '%s'; only Luau modules can be required",
                   display.c_str(), mod->runtime.c_str());
        return 0;
    }
    // Cache key prefers module_path, then name, then id.
    std::string cache_key = !mod->path.empty() ? mod->path : (!mod->name.empty() ? mod->name : key);
    auto cached = sb->module_refs.find(cache_key);
    if (cached != sb->module_refs.end()) {
        lua_getref(L, cached->second);
        return 1;
    }
    if (sb->module_loading.count(cache_key) != 0) {
        luaL_error(L, "require: cyclic module dependency on '%s'", display.c_str());
        return 0;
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
        luaL_error(L, "require '%s': compile error: %s", display.c_str(), e.what());
        return 0;
    }
    if (bytecode.empty()) {
        luaL_error(L, "require '%s': empty bytecode", display.c_str());
        return 0;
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
        luaL_error(L, "require '%s': load error: %s", display.c_str(), e.what());
        return 0;
    }
    if (status != LUA_OK) {
        const char* msg = lua_tostring(L, -1);
        std::string err = msg ? msg : "unknown load error";
        luaL_error(L, "require '%s': load error: %s", display.c_str(), err.c_str());
        return 0;
    }
    // Keep the module env on the stack under the chunk (stack: arg, env, chunk):
    // it doubles as the implied exports table when the module has no return.
    std::string perr;
    if (!safe_pcall(L, 0, 1, 0, perr)) {
        luaL_error(L, "require '%s': %s", display.c_str(), perr.c_str());
        return 0;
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

// services.<Service>.<Name> lookup: returns a module handle table that
// require() accepts. Upvalue 1 = sandbox, upvalue 2 = canonical service.
int fn_services_index(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    const char* svc = lua_tostring(L, lua_upvalueindex(2));
    // __index metamethod args: (table, key).
    const char* key = lua_tostring(L, 2);
    if (!sb || !svc || !key) { lua_pushnil(L); return 1; }
    for (const auto& m : sb->modules) {
        if (!m.service.empty() && m.service == svc && m.name == key) {
            lua_newtable(L);
            lua_pushinteger(L, static_cast<lua_Integer>(m.entity_id));
            lua_setfield(L, -2, "__crumblt_module_id");
            lua_pushstring(L, key);
            lua_setfield(L, -2, "__crumblt_module_name");
            lua_pushstring(L, svc);
            lua_setfield(L, -2, "__crumblt_module_service");
            lua_newtable(L);
            lua_pushcclosure(L, fn_module_handle_tostring, "__tostring", 0);
            lua_setfield(L, -2, "__tostring");
            lua_setmetatable(L, -2);
            return 1;
        }
    }
    lua_pushnil(L);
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
    // Roblox-style services table: services.ServerModules.MyModule yields a
    // module handle accepted by require(). Lookup is live against the
    // sandbox's module registry.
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
        lua_newtable(L); // service proxy
        lua_newtable(L); // proxy metatable
        lua_pushlightuserdata(L, sb);
        lua_pushstring(L, f.canonical);
        lua_pushcclosure(L, fn_services_index, f.field, 2);
        lua_setfield(L, -2, "__index");
        lua_pushliteral(L, "CrumbltService");
        lua_setfield(L, -2, "__metatable");
        lua_setmetatable(L, -2);
        lua_setfield(L, -2, f.field);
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
    // Entire body is exception-guarded: under a hard memory cap, Luau
    // throws lua_exception from allocations anywhere (getglobal, push,
    // pcall internals); none of it may escape into the server tick.
    try {
    lua_State* L = sb->L;
    if (!L) { sb->last_error = "no Luau state"; return false; }
    try { lua_getglobal(L, name); } catch (const std::exception& e) { sb->last_error = std::string(label) + ": " + e.what(); return false; }
    if (!lua_isfunction(L, -1)) { lua_pop(L, 1); sb->last_error = std::string(label) + ": missing export"; return false; }
    sb->instructions_used = 0;
    if (has_arg) lua_pushnumber(L, arg);
    std::string perr;
    if (!safe_pcall(L, has_arg ? 1 : 0, 0, 0, perr)) {
        sb->last_error = std::string(label) + ": " + perr;
        emit_output(sb, 2, sb->last_error);
        return false;
    }
    return true;
    } catch (const std::exception& e) {
        sb->last_error = std::string(label) + ": " + e.what();
        emit_output(sb, 2, sb->last_error);
        return false;
    } catch (...) {
        sb->last_error = std::string(label) + ": unknown Luau exception";
        return false;
    }
}

} // namespace

LuauSandbox::~LuauSandbox() { cleanup(); }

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

    auto* alloc = new AllocState{0, memory_limit, false};
    L = lua_newstate(capped_alloc, alloc);
    if (!L) { delete alloc; last_error = "lua_newstate failed"; return false; }
    luaL_openlibs(L); // base+stdlib; io/os/package were never registered by Luau's openlibs
    strip_globals(L);
    bind_host(L, this);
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
    if (!has_on_tick) return true;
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
    if (!L) return;
    if (has_on_serialize) { /* server captures before cleanup; nothing to do here */ }
    lua_State* st = L;
    void* alloc_ud = nullptr;
    lua_getallocf(st, &alloc_ud);
    try { lua_close(st); } catch (...) { /* GC callbacks must never crash the room */ }
    delete static_cast<AllocState*>(alloc_ud);
    L = nullptr;
    module_refs.clear();
    module_loading.clear();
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
