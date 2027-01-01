#include "crumblt/core/luau_stdlib.hpp"
#include "crumblt/core/luau_sandbox.hpp"

#include "crumblt/core/ecs.hpp"
#include "crumblt/core/ecs/components.hpp"
#include "crumblt/core/json.hpp"
#include "crumblt/core/physics.hpp"

#include <lua.h>
#include <lualib.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace crumblt::luau {
namespace {

// ===========================================================================
// Constants
// ===========================================================================

constexpr int kMaxScheduledCoroutines = 128;
inline int sched_limit_for(const LuauSandbox* sb) {
    if (sb && sb->host_ctx.max_coroutines > 0) {
        return static_cast<int>(sb->host_ctx.max_coroutines);
    }
    return kMaxScheduledCoroutines;
}
constexpr int kMaxResumesPerPump = 64;
constexpr size_t kMaxJsonBytes = 64u * 1024u;
constexpr int kMaxJsonDepth = 32;
constexpr double kMaxRaycastDistance = 1000.0;
constexpr double kPi = 3.14159265358979323846;
constexpr double kDegToRad = kPi / 180.0;
constexpr double kRadToDeg = 180.0 / kPi;

const char* const kSchedRegistryKey = "__crumblt_sched";

// ===========================================================================
// Small helpers
// ===========================================================================

bool finite_num(double v) { return std::isfinite(v); }

std::string fmt_num(double v) {
    if (v == 0.0) v = 0.0; // normalize -0
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.14g", v);
    return std::string(buf);
}

double clamp_num(double v, double lo, double hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

void push_registry(lua_State* L, const char* key) {
    lua_getfield(L, LUA_REGISTRYINDEX, key);
}

// ---- userdata type descriptor ---------------------------------------------

struct TypeDef {
    const char* name;
    const char* mt_key;
    const char* methods_key;
    // Pushes a built-in field for key; returns true when handled.
    bool (*get_field)(lua_State* L, void* data, const char* key);
};

void* get_ud(lua_State* L, int idx, const TypeDef& def) {
    if (lua_type(L, idx) != LUA_TUSERDATA) return nullptr;
    if (!lua_getmetatable(L, idx)) return nullptr;
    push_registry(L, def.mt_key);
    const bool match = lua_rawequal(L, -1, -2) != 0;
    lua_pop(L, 2);
    return match ? lua_touserdata(L, idx) : nullptr;
}

void* new_ud(lua_State* L, const TypeDef& def, size_t size) {
    void* p = lua_newuserdata(L, size);
    std::memset(p, 0, size);
    push_registry(L, def.mt_key);
    lua_setmetatable(L, -2);
    return p;
}

int fn_ud_index(lua_State* L) {
    const auto* def = static_cast<const TypeDef*>(lua_touserdata(L, lua_upvalueindex(1)));
    if (!def) { lua_pushnil(L); return 1; }
    void* data = get_ud(L, 1, *def);
    if (!data) { lua_pushnil(L); return 1; }
    if (lua_type(L, 2) == LUA_TSTRING && def->get_field) {
        const char* key = lua_tostring(L, 2);
        if (key && def->get_field(L, data, key)) return 1;
    }
    push_registry(L, def->methods_key);
    lua_pushvalue(L, 2);
    lua_rawget(L, -2);
    return 1;
}

int fn_ud_newindex(lua_State* L) {
    const auto* def = static_cast<const TypeDef*>(lua_touserdata(L, lua_upvalueindex(1)));
    luaL_error(L, "%s is immutable", def ? def->name : "value");
    return 0;
}

// Stack: metatable on top. Registers it (and an empty method table) in the
// registry under the descriptor keys and pops it.
void register_type(lua_State* L, const TypeDef& def) {
    lua_pushlightuserdata(L, const_cast<TypeDef*>(&def));
    lua_pushcclosure(L, fn_ud_index, "__index", 1);
    lua_setfield(L, -2, "__index");
    lua_pushlightuserdata(L, const_cast<TypeDef*>(&def));
    lua_pushcclosure(L, fn_ud_newindex, "__newindex", 1);
    lua_setfield(L, -2, "__newindex");
    lua_pushstring(L, def.name);
    lua_setfield(L, -2, "__type");
    lua_pushstring(L, def.name);
    lua_setfield(L, -2, "__metatable");
    lua_pushvalue(L, -1);
    lua_setfield(L, LUA_REGISTRYINDEX, def.mt_key);
    lua_newtable(L);
    lua_setfield(L, LUA_REGISTRYINDEX, def.methods_key);
}

// Methods are registered into the type method table; expects that table on
// top of the stack.
void method(lua_State* L, const char* name, lua_CFunction fn) {
    lua_pushcfunction(L, fn, name);
    lua_setfield(L, -2, name);
}

// Pushes the method table for def (leaves it on the stack).
void push_methods(lua_State* L, const TypeDef& def) {
    push_registry(L, def.methods_key);
}

// ===========================================================================
// Vector3
// ===========================================================================

struct V3 { double x, y, z; };

bool v3_get_field(lua_State* L, void* data, const char* key);
const TypeDef kVector3Def{"Vector3", "crumblt.mt.Vector3", "crumblt.m.Vector3", &v3_get_field};

V3* to_v3(lua_State* L, int idx) { return static_cast<V3*>(get_ud(L, idx, kVector3Def)); }

void push_v3(lua_State* L, const V3& v) {
    auto* out = static_cast<V3*>(new_ud(L, kVector3Def, sizeof(V3)));
    *out = v;
}

int v3_new(lua_State* L) {
    const int n = lua_gettop(L);
    double x = 0.0, y = 0.0, z = 0.0;
    if (n == 1) {
        if (const V3* v = to_v3(L, 1)) { x = v->x; y = v->y; z = v->z; }
        else x = luaL_checknumber(L, 1);
    } else if (n >= 2) {
        x = luaL_checknumber(L, 1);
        y = luaL_checknumber(L, 2);
        z = luaL_optnumber(L, 3, 0.0);
    }
    if (!finite_num(x) || !finite_num(y) || !finite_num(z)) { luaL_error(L, "Vector3.new: components must be finite"); return 0; }
    push_v3(L, V3{x, y, z});
    return 1;
}

bool v3_get_field(lua_State* L, void* data, const char* key) {
    const auto* v = static_cast<const V3*>(data);
    if (std::strcmp(key, "x") == 0 || std::strcmp(key, "X") == 0) { lua_pushnumber(L, v->x); return true; }
    if (std::strcmp(key, "y") == 0 || std::strcmp(key, "Y") == 0) { lua_pushnumber(L, v->y); return true; }
    if (std::strcmp(key, "z") == 0 || std::strcmp(key, "Z") == 0) { lua_pushnumber(L, v->z); return true; }
    if (std::strcmp(key, "magnitude") == 0 || std::strcmp(key, "Magnitude") == 0) {
        lua_pushnumber(L, std::sqrt(v->x * v->x + v->y * v->y + v->z * v->z));
        return true;
    }
    if (std::strcmp(key, "unit") == 0 || std::strcmp(key, "Unit") == 0) {
        const double len = std::sqrt(v->x * v->x + v->y * v->y + v->z * v->z);
        if (len > 1e-12) push_v3(L, V3{v->x / len, v->y / len, v->z / len});
        else push_v3(L, V3{0.0, 0.0, 0.0});
        return true;
    }
    return false;
}

int v3_dot(lua_State* L) {
    const V3* a = to_v3(L, 1); const V3* b = to_v3(L, 2);
    if (!a || !b) { luaL_error(L, "Dot expects two Vector3 values"); return 0; }
    lua_pushnumber(L, a->x * b->x + a->y * b->y + a->z * b->z);
    return 1;
}

int v3_cross(lua_State* L) {
    const V3* a = to_v3(L, 1); const V3* b = to_v3(L, 2);
    if (!a || !b) { luaL_error(L, "Cross expects two Vector3 values"); return 0; }
    push_v3(L, V3{a->y * b->z - a->z * b->y, a->z * b->x - a->x * b->z, a->x * b->y - a->y * b->x});
    return 1;
}

int v3_lerp(lua_State* L) {
    const V3* a = to_v3(L, 1); const V3* b = to_v3(L, 2);
    if (!a || !b) { luaL_error(L, "Lerp expects two Vector3 values"); return 0; }
    const double t = luaL_checknumber(L, 3);
    push_v3(L, V3{a->x + (b->x - a->x) * t, a->y + (b->y - a->y) * t, a->z + (b->z - a->z) * t});
    return 1;
}

int v3_abs(lua_State* L) {
    const V3* a = to_v3(L, 1);
    if (!a) { luaL_error(L, "Abs expects a Vector3 value"); return 0; }
    push_v3(L, V3{std::fabs(a->x), std::fabs(a->y), std::fabs(a->z)});
    return 1;
}

int v3_floor(lua_State* L) {
    const V3* a = to_v3(L, 1);
    if (!a) { luaL_error(L, "Floor expects a Vector3 value"); return 0; }
    push_v3(L, V3{std::floor(a->x), std::floor(a->y), std::floor(a->z)});
    return 1;
}

int v3_ceil(lua_State* L) {
    const V3* a = to_v3(L, 1);
    if (!a) { luaL_error(L, "Ceil expects a Vector3 value"); return 0; }
    push_v3(L, V3{std::ceil(a->x), std::ceil(a->y), std::ceil(a->z)});
    return 1;
}

int v3_max(lua_State* L) {
    const V3* a = to_v3(L, 1); const V3* b = to_v3(L, 2);
    if (!a || !b) { luaL_error(L, "Max expects two Vector3 values"); return 0; }
    push_v3(L, V3{std::max(a->x, b->x), std::max(a->y, b->y), std::max(a->z, b->z)});
    return 1;
}

int v3_min(lua_State* L) {
    const V3* a = to_v3(L, 1); const V3* b = to_v3(L, 2);
    if (!a || !b) { luaL_error(L, "Min expects two Vector3 values"); return 0; }
    push_v3(L, V3{std::min(a->x, b->x), std::min(a->y, b->y), std::min(a->z, b->z)});
    return 1;
}

int v3_fuzzy_eq(lua_State* L) {
    const V3* a = to_v3(L, 1); const V3* b = to_v3(L, 2);
    if (!a || !b) { luaL_error(L, "FuzzyEq expects two Vector3 values"); return 0; }
    const double eps = luaL_optnumber(L, 3, 1e-5);
    const bool eq = std::fabs(a->x - b->x) <= eps && std::fabs(a->y - b->y) <= eps && std::fabs(a->z - b->z) <= eps;
    lua_pushboolean(L, eq ? 1 : 0);
    return 1;
}

int v3_add(lua_State* L) {
    const V3* a = to_v3(L, 1); const V3* b = to_v3(L, 2);
    if (!a || !b) { luaL_error(L, "Vector3 addition expects two Vector3 values"); return 0; }
    push_v3(L, V3{a->x + b->x, a->y + b->y, a->z + b->z});
    return 1;
}

int v3_sub(lua_State* L) {
    const V3* a = to_v3(L, 1); const V3* b = to_v3(L, 2);
    if (!a || !b) { luaL_error(L, "Vector3 subtraction expects two Vector3 values"); return 0; }
    push_v3(L, V3{a->x - b->x, a->y - b->y, a->z - b->z});
    return 1;
}

int v3_mul(lua_State* L) {
    const V3* a = to_v3(L, 1); const V3* b = to_v3(L, 2);
    if (a && b) { push_v3(L, V3{a->x * b->x, a->y * b->y, a->z * b->z}); return 1; }
    if (a && lua_isnumber(L, 2)) {
        const double s = lua_tonumber(L, 2);
        push_v3(L, V3{a->x * s, a->y * s, a->z * s});
        return 1;
    }
    if (b && lua_isnumber(L, 1)) {
        const double s = lua_tonumber(L, 1);
        push_v3(L, V3{b->x * s, b->y * s, b->z * s});
        return 1;
    }
    luaL_error(L, "Vector3 multiplication expects Vector3 or number operands");
    return 0;
}

int v3_div(lua_State* L) {
    const V3* a = to_v3(L, 1); const V3* b = to_v3(L, 2);
    if (a && b) { push_v3(L, V3{a->x / b->x, a->y / b->y, a->z / b->z}); return 1; }
    if (a && lua_isnumber(L, 2)) {
        const double s = lua_tonumber(L, 2);
        push_v3(L, V3{a->x / s, a->y / s, a->z / s});
        return 1;
    }
    if (b && lua_isnumber(L, 1)) {
        const double s = lua_tonumber(L, 1);
        push_v3(L, V3{s / b->x, s / b->y, s / b->z});
        return 1;
    }
    luaL_error(L, "Vector3 division expects Vector3 or number operands");
    return 0;
}

int v3_unm(lua_State* L) {
    const V3* a = to_v3(L, 1);
    if (!a) { luaL_error(L, "Vector3 negation expects a Vector3 value"); return 0; }
    push_v3(L, V3{-a->x, -a->y, -a->z});
    return 1;
}

int v3_eq(lua_State* L) {
    const V3* a = to_v3(L, 1); const V3* b = to_v3(L, 2);
    lua_pushboolean(L, (a && b && a->x == b->x && a->y == b->y && a->z == b->z) ? 1 : 0);
    return 1;
}

int v3_tostring(lua_State* L) {
    const V3* a = to_v3(L, 1);
    if (!a) { lua_pushstring(L, "Vector3"); return 1; }
    const std::string s = fmt_num(a->x) + ", " + fmt_num(a->y) + ", " + fmt_num(a->z);
    lua_pushlstring(L, s.data(), s.size());
    return 1;
}

void install_vector3(lua_State* L) {
    lua_newtable(L); // metatable
    lua_pushcfunction(L, v3_add, "__add"); lua_setfield(L, -2, "__add");
    lua_pushcfunction(L, v3_sub, "__sub"); lua_setfield(L, -2, "__sub");
    lua_pushcfunction(L, v3_mul, "__mul"); lua_setfield(L, -2, "__mul");
    lua_pushcfunction(L, v3_div, "__div"); lua_setfield(L, -2, "__div");
    lua_pushcfunction(L, v3_unm, "__unm"); lua_setfield(L, -2, "__unm");
    lua_pushcfunction(L, v3_eq, "__eq"); lua_setfield(L, -2, "__eq");
    lua_pushcfunction(L, v3_tostring, "__tostring"); lua_setfield(L, -2, "__tostring");
    register_type(L, kVector3Def);
    lua_pop(L, 1);

    push_methods(L, kVector3Def);
    method(L, "Dot", v3_dot);
    method(L, "Cross", v3_cross);
    method(L, "Lerp", v3_lerp);
    method(L, "Abs", v3_abs);
    method(L, "Floor", v3_floor);
    method(L, "Ceil", v3_ceil);
    method(L, "Max", v3_max);
    method(L, "Min", v3_min);
    method(L, "FuzzyEq", v3_fuzzy_eq);
    lua_pop(L, 1);

    lua_newtable(L);
    lua_pushcfunction(L, v3_new, "new");
    lua_setfield(L, -2, "new");
    push_v3(L, V3{0.0, 0.0, 0.0}); lua_setfield(L, -2, "zero");
    push_v3(L, V3{1.0, 1.0, 1.0}); lua_setfield(L, -2, "one");
    push_v3(L, V3{1.0, 0.0, 0.0}); lua_setfield(L, -2, "xAxis");
    push_v3(L, V3{0.0, 1.0, 0.0}); lua_setfield(L, -2, "yAxis");
    push_v3(L, V3{0.0, 0.0, 1.0}); lua_setfield(L, -2, "zAxis");
    lua_setglobal(L, "Vector3");
}

// ===========================================================================
// Vector2
// ===========================================================================

struct V2 { double x, y; };

bool v2_get_field(lua_State* L, void* data, const char* key);
const TypeDef kVector2Def{"Vector2", "crumblt.mt.Vector2", "crumblt.m.Vector2", &v2_get_field};

V2* to_v2(lua_State* L, int idx) { return static_cast<V2*>(get_ud(L, idx, kVector2Def)); }

void push_v2(lua_State* L, const V2& v) {
    auto* out = static_cast<V2*>(new_ud(L, kVector2Def, sizeof(V2)));
    *out = v;
}

int v2_new(lua_State* L) {
    const int n = lua_gettop(L);
    double x = 0.0, y = 0.0;
    if (n == 1) {
        if (const V2* v = to_v2(L, 1)) { x = v->x; y = v->y; }
        else x = luaL_checknumber(L, 1);
    } else if (n >= 2) {
        x = luaL_checknumber(L, 1);
        y = luaL_checknumber(L, 2);
    }
    if (!finite_num(x) || !finite_num(y)) { luaL_error(L, "Vector2.new: components must be finite"); return 0; }
    push_v2(L, V2{x, y});
    return 1;
}

bool v2_get_field(lua_State* L, void* data, const char* key) {
    const auto* v = static_cast<const V2*>(data);
    if (std::strcmp(key, "x") == 0 || std::strcmp(key, "X") == 0) { lua_pushnumber(L, v->x); return true; }
    if (std::strcmp(key, "y") == 0 || std::strcmp(key, "Y") == 0) { lua_pushnumber(L, v->y); return true; }
    if (std::strcmp(key, "magnitude") == 0 || std::strcmp(key, "Magnitude") == 0) {
        lua_pushnumber(L, std::sqrt(v->x * v->x + v->y * v->y));
        return true;
    }
    if (std::strcmp(key, "unit") == 0 || std::strcmp(key, "Unit") == 0) {
        const double len = std::sqrt(v->x * v->x + v->y * v->y);
        if (len > 1e-12) push_v2(L, V2{v->x / len, v->y / len});
        else push_v2(L, V2{0.0, 0.0});
        return true;
    }
    return false;
}

int v2_dot(lua_State* L) {
    const V2* a = to_v2(L, 1); const V2* b = to_v2(L, 2);
    if (!a || !b) { luaL_error(L, "Dot expects two Vector2 values"); return 0; }
    lua_pushnumber(L, a->x * b->x + a->y * b->y);
    return 1;
}

int v2_cross(lua_State* L) {
    const V2* a = to_v2(L, 1); const V2* b = to_v2(L, 2);
    if (!a || !b) { luaL_error(L, "Cross expects two Vector2 values"); return 0; }
    lua_pushnumber(L, a->x * b->y - a->y * b->x);
    return 1;
}

int v2_lerp(lua_State* L) {
    const V2* a = to_v2(L, 1); const V2* b = to_v2(L, 2);
    if (!a || !b) { luaL_error(L, "Lerp expects two Vector2 values"); return 0; }
    const double t = luaL_checknumber(L, 3);
    push_v2(L, V2{a->x + (b->x - a->x) * t, a->y + (b->y - a->y) * t});
    return 1;
}

int v2_add(lua_State* L) {
    const V2* a = to_v2(L, 1); const V2* b = to_v2(L, 2);
    if (!a || !b) { luaL_error(L, "Vector2 addition expects two Vector2 values"); return 0; }
    push_v2(L, V2{a->x + b->x, a->y + b->y});
    return 1;
}

int v2_sub(lua_State* L) {
    const V2* a = to_v2(L, 1); const V2* b = to_v2(L, 2);
    if (!a || !b) { luaL_error(L, "Vector2 subtraction expects two Vector2 values"); return 0; }
    push_v2(L, V2{a->x - b->x, a->y - b->y});
    return 1;
}

int v2_mul(lua_State* L) {
    const V2* a = to_v2(L, 1); const V2* b = to_v2(L, 2);
    if (a && b) { push_v2(L, V2{a->x * b->x, a->y * b->y}); return 1; }
    if (a && lua_isnumber(L, 2)) {
        const double s = lua_tonumber(L, 2);
        push_v2(L, V2{a->x * s, a->y * s});
        return 1;
    }
    if (b && lua_isnumber(L, 1)) {
        const double s = lua_tonumber(L, 1);
        push_v2(L, V2{b->x * s, b->y * s});
        return 1;
    }
    luaL_error(L, "Vector2 multiplication expects Vector2 or number operands");
    return 0;
}

int v2_div(lua_State* L) {
    const V2* a = to_v2(L, 1); const V2* b = to_v2(L, 2);
    if (a && b) { push_v2(L, V2{a->x / b->x, a->y / b->y}); return 1; }
    if (a && lua_isnumber(L, 2)) {
        const double s = lua_tonumber(L, 2);
        push_v2(L, V2{a->x / s, a->y / s});
        return 1;
    }
    if (b && lua_isnumber(L, 1)) {
        const double s = lua_tonumber(L, 1);
        push_v2(L, V2{s / b->x, s / b->y});
        return 1;
    }
    luaL_error(L, "Vector2 division expects Vector2 or number operands");
    return 0;
}

int v2_unm(lua_State* L) {
    const V2* a = to_v2(L, 1);
    if (!a) { luaL_error(L, "Vector2 negation expects a Vector2 value"); return 0; }
    push_v2(L, V2{-a->x, -a->y});
    return 1;
}

int v2_eq(lua_State* L) {
    const V2* a = to_v2(L, 1); const V2* b = to_v2(L, 2);
    lua_pushboolean(L, (a && b && a->x == b->x && a->y == b->y) ? 1 : 0);
    return 1;
}

int v2_tostring(lua_State* L) {
    const V2* a = to_v2(L, 1);
    if (!a) { lua_pushstring(L, "Vector2"); return 1; }
    const std::string s = fmt_num(a->x) + ", " + fmt_num(a->y);
    lua_pushlstring(L, s.data(), s.size());
    return 1;
}

void install_vector2(lua_State* L) {
    lua_newtable(L);
    lua_pushcfunction(L, v2_add, "__add"); lua_setfield(L, -2, "__add");
    lua_pushcfunction(L, v2_sub, "__sub"); lua_setfield(L, -2, "__sub");
    lua_pushcfunction(L, v2_mul, "__mul"); lua_setfield(L, -2, "__mul");
    lua_pushcfunction(L, v2_div, "__div"); lua_setfield(L, -2, "__div");
    lua_pushcfunction(L, v2_unm, "__unm"); lua_setfield(L, -2, "__unm");
    lua_pushcfunction(L, v2_eq, "__eq"); lua_setfield(L, -2, "__eq");
    lua_pushcfunction(L, v2_tostring, "__tostring"); lua_setfield(L, -2, "__tostring");
    register_type(L, kVector2Def);
    lua_pop(L, 1);

    push_methods(L, kVector2Def);
    method(L, "Dot", v2_dot);
    method(L, "Cross", v2_cross);
    method(L, "Lerp", v2_lerp);
    lua_pop(L, 1);

    lua_newtable(L);
    lua_pushcfunction(L, v2_new, "new");
    lua_setfield(L, -2, "new");
    push_v2(L, V2{0.0, 0.0}); lua_setfield(L, -2, "zero");
    push_v2(L, V2{1.0, 1.0}); lua_setfield(L, -2, "one");
    push_v2(L, V2{1.0, 0.0}); lua_setfield(L, -2, "xAxis");
    push_v2(L, V2{0.0, 1.0}); lua_setfield(L, -2, "yAxis");
    lua_setglobal(L, "Vector2");
}

// ===========================================================================
// Color3
// ===========================================================================

struct Col3 { double r, g, b; };

bool col3_get_field(lua_State* L, void* data, const char* key);
const TypeDef kColor3Def{"Color3", "crumblt.mt.Color3", "crumblt.m.Color3", &col3_get_field};

Col3* to_col3(lua_State* L, int idx) { return static_cast<Col3*>(get_ud(L, idx, kColor3Def)); }

void push_col3(lua_State* L, const Col3& c) {
    auto* out = static_cast<Col3*>(new_ud(L, kColor3Def, sizeof(Col3)));
    *out = c;
}

int col3_new(lua_State* L) {
    const double r = luaL_optnumber(L, 1, 0.0);
    const double g = luaL_optnumber(L, 2, 0.0);
    const double b = luaL_optnumber(L, 3, 0.0);
    if (!finite_num(r) || !finite_num(g) || !finite_num(b)) { luaL_error(L, "Color3.new: components must be finite"); return 0; }
    push_col3(L, Col3{r, g, b});
    return 1;
}

int col3_from_rgb(lua_State* L) {
    const double r = clamp_num(luaL_checknumber(L, 1), 0.0, 255.0);
    const double g = clamp_num(luaL_checknumber(L, 2), 0.0, 255.0);
    const double b = clamp_num(luaL_checknumber(L, 3), 0.0, 255.0);
    push_col3(L, Col3{r / 255.0, g / 255.0, b / 255.0});
    return 1;
}

int col3_from_hsv(lua_State* L) {
    const double h = luaL_checknumber(L, 1);
    const double s = clamp_num(luaL_checknumber(L, 2), 0.0, 1.0);
    const double v = clamp_num(luaL_checknumber(L, 3), 0.0, 1.0);
    double hh = std::fmod(h, 1.0);
    if (hh < 0.0) hh += 1.0;
    const double i = std::floor(hh * 6.0);
    const double f = hh * 6.0 - i;
    const double p = v * (1.0 - s);
    const double q = v * (1.0 - f * s);
    const double t = v * (1.0 - (1.0 - f) * s);
    double r = 0.0, g = 0.0, b = 0.0;
    switch (static_cast<int>(i) % 6) {
        case 0: r = v; g = t; b = p; break;
        case 1: r = q; g = v; b = p; break;
        case 2: r = p; g = v; b = t; break;
        case 3: r = p; g = q; b = v; break;
        case 4: r = t; g = p; b = v; break;
        default: r = v; g = p; b = q; break;
    }
    push_col3(L, Col3{r, g, b});
    return 1;
}

int col3_from_hex(lua_State* L) {
    const char* s = luaL_checkstring(L, 1);
    if (!s) { luaL_error(L, "Color3.fromHex expects a hex string"); return 0; }
    std::string hex(s);
    if (!hex.empty() && hex[0] == '#') hex.erase(0, 1);
    if (hex.size() == 3) {
        hex = std::string{hex[0], hex[0], hex[1], hex[1], hex[2], hex[2]};
    }
    if (hex.size() != 6) { luaL_error(L, "Color3.fromHex expects #rrggbb"); return 0; }
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    int vals[6];
    for (int i = 0; i < 6; ++i) {
        vals[i] = nib(hex[static_cast<size_t>(i)]);
        if (vals[i] < 0) { luaL_error(L, "Color3.fromHex expects #rrggbb"); return 0; }
    }
    push_col3(L, Col3{(vals[0] * 16 + vals[1]) / 255.0, (vals[2] * 16 + vals[3]) / 255.0, (vals[4] * 16 + vals[5]) / 255.0});
    return 1;
}

bool col3_get_field(lua_State* L, void* data, const char* key) {
    const auto* c = static_cast<const Col3*>(data);
    if (std::strcmp(key, "r") == 0 || std::strcmp(key, "R") == 0) { lua_pushnumber(L, c->r); return true; }
    if (std::strcmp(key, "g") == 0 || std::strcmp(key, "G") == 0) { lua_pushnumber(L, c->g); return true; }
    if (std::strcmp(key, "b") == 0 || std::strcmp(key, "B") == 0) { lua_pushnumber(L, c->b); return true; }
    return false;
}

int col3_lerp(lua_State* L) {
    const Col3* a = to_col3(L, 1); const Col3* b = to_col3(L, 2);
    if (!a || !b) { luaL_error(L, "Lerp expects two Color3 values"); return 0; }
    const double t = luaL_checknumber(L, 3);
    push_col3(L, Col3{a->r + (b->r - a->r) * t, a->g + (b->g - a->g) * t, a->b + (b->b - a->b) * t});
    return 1;
}

int col3_to_hsv(lua_State* L) {
    const Col3* c = to_col3(L, 1);
    if (!c) { luaL_error(L, "Color3:ToHSV expects a Color3 value"); return 0; }
    const double r = c->r, g = c->g, b = c->b;
    const double maxc = std::max(r, std::max(g, b));
    const double minc = std::min(r, std::min(g, b));
    const double delta = maxc - minc;
    double h = 0.0;
    if (delta > 1e-12) {
        if (maxc == r) h = std::fmod((g - b) / delta, 6.0) / 6.0;
        else if (maxc == g) h = ((b - r) / delta + 2.0) / 6.0;
        else h = ((r - g) / delta + 4.0) / 6.0;
        if (h < 0.0) h += 1.0;
    }
    const double s = maxc > 1e-12 ? delta / maxc : 0.0;
    lua_pushnumber(L, h);
    lua_pushnumber(L, s);
    lua_pushnumber(L, maxc);
    return 3;
}

int col3_add(lua_State* L) {
    const Col3* a = to_col3(L, 1); const Col3* b = to_col3(L, 2);
    if (!a || !b) { luaL_error(L, "Color3 addition expects two Color3 values"); return 0; }
    push_col3(L, Col3{a->r + b->r, a->g + b->g, a->b + b->b});
    return 1;
}

int col3_sub(lua_State* L) {
    const Col3* a = to_col3(L, 1); const Col3* b = to_col3(L, 2);
    if (!a || !b) { luaL_error(L, "Color3 subtraction expects two Color3 values"); return 0; }
    push_col3(L, Col3{a->r - b->r, a->g - b->g, a->b - b->b});
    return 1;
}

int col3_mul(lua_State* L) {
    const Col3* a = to_col3(L, 1); const Col3* b = to_col3(L, 2);
    if (a && b) { push_col3(L, Col3{a->r * b->r, a->g * b->g, a->b * b->b}); return 1; }
    if (a && lua_isnumber(L, 2)) {
        const double s = lua_tonumber(L, 2);
        push_col3(L, Col3{a->r * s, a->g * s, a->b * s});
        return 1;
    }
    if (b && lua_isnumber(L, 1)) {
        const double s = lua_tonumber(L, 1);
        push_col3(L, Col3{b->r * s, b->g * s, b->b * s});
        return 1;
    }
    luaL_error(L, "Color3 multiplication expects Color3 or number operands");
    return 0;
}

int col3_div(lua_State* L) {
    const Col3* a = to_col3(L, 1); const Col3* b = to_col3(L, 2);
    if (a && b) { push_col3(L, Col3{a->r / b->r, a->g / b->g, a->b / b->b}); return 1; }
    if (a && lua_isnumber(L, 2)) {
        const double s = lua_tonumber(L, 2);
        push_col3(L, Col3{a->r / s, a->g / s, a->b / s});
        return 1;
    }
    luaL_error(L, "Color3 division expects Color3 or number operands");
    return 0;
}

int col3_eq(lua_State* L) {
    const Col3* a = to_col3(L, 1); const Col3* b = to_col3(L, 2);
    lua_pushboolean(L, (a && b && a->r == b->r && a->g == b->g && a->b == b->b) ? 1 : 0);
    return 1;
}

int col3_tostring(lua_State* L) {
    const Col3* c = to_col3(L, 1);
    if (!c) { lua_pushstring(L, "Color3"); return 1; }
    const std::string s = fmt_num(c->r) + ", " + fmt_num(c->g) + ", " + fmt_num(c->b);
    lua_pushlstring(L, s.data(), s.size());
    return 1;
}

void install_color3(lua_State* L) {
    lua_newtable(L);
    lua_pushcfunction(L, col3_add, "__add"); lua_setfield(L, -2, "__add");
    lua_pushcfunction(L, col3_sub, "__sub"); lua_setfield(L, -2, "__sub");
    lua_pushcfunction(L, col3_mul, "__mul"); lua_setfield(L, -2, "__mul");
    lua_pushcfunction(L, col3_div, "__div"); lua_setfield(L, -2, "__div");
    lua_pushcfunction(L, col3_eq, "__eq"); lua_setfield(L, -2, "__eq");
    lua_pushcfunction(L, col3_tostring, "__tostring"); lua_setfield(L, -2, "__tostring");
    register_type(L, kColor3Def);
    lua_pop(L, 1);

    push_methods(L, kColor3Def);
    method(L, "Lerp", col3_lerp);
    method(L, "ToHSV", col3_to_hsv);
    lua_pop(L, 1);

    lua_newtable(L);
    lua_pushcfunction(L, col3_new, "new"); lua_setfield(L, -2, "new");
    lua_pushcfunction(L, col3_from_rgb, "fromRGB"); lua_setfield(L, -2, "fromRGB");
    lua_pushcfunction(L, col3_from_hsv, "fromHSV"); lua_setfield(L, -2, "fromHSV");
    lua_pushcfunction(L, col3_from_hex, "fromHex"); lua_setfield(L, -2, "fromHex");
    lua_setglobal(L, "Color3");
}

// ===========================================================================
// CFrame
// ===========================================================================
//
// Rotation is stored as a row-major 3x3 matrix applied to column vectors:
//   world = R * local + p
// LookVector is the negated Z axis (third column): (-r[2], -r[5], -r[8]).

struct CF { double p[3]; double r[9]; };

bool cf_get_field(lua_State* L, void* data, const char* key);
const TypeDef kCFrameDef{"CFrame", "crumblt.mt.CFrame", "crumblt.m.CFrame", &cf_get_field};

CF* to_cf(lua_State* L, int idx) { return static_cast<CF*>(get_ud(L, idx, kCFrameDef)); }

void push_cf(lua_State* L, const CF& c) {
    auto* out = static_cast<CF*>(new_ud(L, kCFrameDef, sizeof(CF)));
    *out = c;
}

void cf_identity(double r[9]) {
    r[0] = 1.0; r[1] = 0.0; r[2] = 0.0;
    r[3] = 0.0; r[4] = 1.0; r[5] = 0.0;
    r[6] = 0.0; r[7] = 0.0; r[8] = 1.0;
}

void cf_mul3(const double a[9], const double b[9], double out[9]) {
    double t[9];
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            t[i * 3 + j] = a[i * 3 + 0] * b[0 * 3 + j] + a[i * 3 + 1] * b[1 * 3 + j] + a[i * 3 + 2] * b[2 * 3 + j];
        }
    }
    std::memcpy(out, t, sizeof(t));
}

V3 cf_mul_vec(const double r[9], const V3& v) {
    return V3{
        r[0] * v.x + r[1] * v.y + r[2] * v.z,
        r[3] * v.x + r[4] * v.y + r[5] * v.z,
        r[6] * v.x + r[7] * v.y + r[8] * v.z,
    };
}

void cf_rot_x(double a, double out[9]) {
    const double c = std::cos(a), s = std::sin(a);
    out[0] = 1.0; out[1] = 0.0; out[2] = 0.0;
    out[3] = 0.0; out[4] = c;   out[5] = -s;
    out[6] = 0.0; out[7] = s;   out[8] = c;
}

void cf_rot_y(double a, double out[9]) {
    const double c = std::cos(a), s = std::sin(a);
    out[0] = c;   out[1] = 0.0; out[2] = s;
    out[3] = 0.0; out[4] = 1.0; out[5] = 0.0;
    out[6] = -s;  out[7] = 0.0; out[8] = c;
}

void cf_rot_z(double a, double out[9]) {
    const double c = std::cos(a), s = std::sin(a);
    out[0] = c;   out[1] = -s;  out[2] = 0.0;
    out[3] = s;   out[4] = c;   out[5] = 0.0;
    out[6] = 0.0; out[7] = 0.0; out[8] = 1.0;
}

// R = Rx * Ry * Rz (radians), matching CFrame.Angles / fromEulerAnglesXYZ.
void cf_from_euler_xyz(double rx, double ry, double rz, double out[9]) {
    double a[9], b[9], c[9];
    cf_rot_x(rx, a);
    cf_rot_y(ry, b);
    cf_rot_z(rz, c);
    cf_mul3(a, b, out);
    cf_mul3(out, c, out);
}

void cf_to_euler_xyz(const double r[9], double& rx, double& ry, double& rz) {
    const double sy = clamp_num(r[2], -1.0, 1.0);
    ry = std::asin(sy);
    if (std::fabs(sy) < 0.999999) {
        rx = std::atan2(-r[5], r[8]);
        rz = std::atan2(-r[1], r[0]);
    } else {
        // Gimbal lock: fold the Z rotation into X.
        const double sign = sy >= 0.0 ? 1.0 : -1.0;
        rz = 0.0;
        rx = std::atan2(sign * r[3], r[4]);
    }
}

void cf_look_at(const V3& eye, const V3& target, const V3& up_in, double out_r[9], double out_p[3]) {
    out_p[0] = eye.x; out_p[1] = eye.y; out_p[2] = eye.z;
    V3 fwd{target.x - eye.x, target.y - eye.y, target.z - eye.z};
    double flen = std::sqrt(fwd.x * fwd.x + fwd.y * fwd.y + fwd.z * fwd.z);
    if (!(flen > 1e-12)) { fwd = V3{0.0, 0.0, -1.0}; flen = 1.0; }
    fwd.x /= flen; fwd.y /= flen; fwd.z /= flen;
    const V3 zaxis{-fwd.x, -fwd.y, -fwd.z};
    auto cross = [](const V3& a, const V3& b) -> V3 {
        return V3{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
    };
    V3 up = up_in;
    V3 xaxis = cross(up, zaxis);
    double xlen = std::sqrt(xaxis.x * xaxis.x + xaxis.y * xaxis.y + xaxis.z * xaxis.z);
    if (!(xlen > 1e-6)) {
        // up parallel to the view direction: pick an alternative up axis.
        up = std::fabs(zaxis.z) < 0.9 ? V3{0.0, 0.0, 1.0} : V3{1.0, 0.0, 0.0};
        xaxis = cross(up, zaxis);
        xlen = std::sqrt(xaxis.x * xaxis.x + xaxis.y * xaxis.y + xaxis.z * xaxis.z);
    }
    if (xlen > 1e-9) { xaxis.x /= xlen; xaxis.y /= xlen; xaxis.z /= xlen; }
    else { xaxis = V3{1.0, 0.0, 0.0}; }
    const V3 yaxis = cross(zaxis, xaxis);
    // Columns are the local frame axes expressed in world space.
    out_r[0] = xaxis.x; out_r[1] = yaxis.x; out_r[2] = zaxis.x;
    out_r[3] = xaxis.y; out_r[4] = yaxis.y; out_r[5] = zaxis.y;
    out_r[6] = xaxis.z; out_r[7] = yaxis.z; out_r[8] = zaxis.z;
}

void cf_to_quat(const double r[9], double q[4]) {
    const double tr = r[0] + r[4] + r[8];
    if (tr > 0.0) {
        const double s = std::sqrt(tr + 1.0) * 2.0;
        q[3] = 0.25 * s;
        q[0] = (r[5] - r[7]) / s;
        q[1] = (r[6] - r[2]) / s;
        q[2] = (r[1] - r[3]) / s;
    } else if (r[0] > r[4] && r[0] > r[8]) {
        const double s = std::sqrt(1.0 + r[0] - r[4] - r[8]) * 2.0;
        q[3] = (r[5] - r[7]) / s;
        q[0] = 0.25 * s;
        q[1] = (r[1] + r[3]) / s;
        q[2] = (r[2] + r[6]) / s;
    } else if (r[4] > r[8]) {
        const double s = std::sqrt(1.0 + r[4] - r[0] - r[8]) * 2.0;
        q[3] = (r[6] - r[2]) / s;
        q[0] = (r[1] + r[3]) / s;
        q[1] = 0.25 * s;
        q[2] = (r[5] + r[7]) / s;
    } else {
        const double s = std::sqrt(1.0 + r[8] - r[0] - r[4]) * 2.0;
        q[3] = (r[1] - r[3]) / s;
        q[0] = (r[2] + r[6]) / s;
        q[1] = (r[5] + r[7]) / s;
        q[2] = 0.25 * s;
    }
}

void cf_from_quat(const double q_in[4], double r[9]) {
    double q[4] = {q_in[0], q_in[1], q_in[2], q_in[3]};
    const double n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (n > 1e-12) { for (int i = 0; i < 4; ++i) q[i] /= n; }
    else { q[0] = q[1] = q[2] = 0.0; q[3] = 1.0; }
    const double x = q[0], y = q[1], z = q[2], w = q[3];
    r[0] = 1.0 - 2.0 * (y * y + z * z); r[1] = 2.0 * (x * y - z * w);       r[2] = 2.0 * (x * z + y * w);
    r[3] = 2.0 * (x * y + z * w);       r[4] = 1.0 - 2.0 * (x * x + z * z); r[5] = 2.0 * (y * z - x * w);
    r[6] = 2.0 * (x * z - y * w);       r[7] = 2.0 * (y * z + x * w);       r[8] = 1.0 - 2.0 * (x * x + y * y);
}

bool cf_all_finite(const CF& c) {
    for (int i = 0; i < 3; ++i) if (!finite_num(c.p[i])) return false;
    for (int i = 0; i < 9; ++i) if (!finite_num(c.r[i])) return false;
    return true;
}

CF cf_identity_value() {
    CF c;
    c.p[0] = c.p[1] = c.p[2] = 0.0;
    cf_identity(c.r);
    return c;
}

int cf_new(lua_State* L) {
    const int n = lua_gettop(L);
    CF c = cf_identity_value();
    if (n == 0) { push_cf(L, c); return 1; }
    if (const V3* pos = to_v3(L, 1)) {
        c.p[0] = pos->x; c.p[1] = pos->y; c.p[2] = pos->z;
        if (n == 1) { push_cf(L, c); return 1; }
        if (n == 2) {
            const V3* look = to_v3(L, 2);
            if (!look) { luaL_error(L, "CFrame.new: second argument must be a Vector3 look-at target"); return 0; }
            cf_look_at(V3{pos->x, pos->y, pos->z}, V3{look->x, look->y, look->z}, V3{0.0, 1.0, 0.0}, c.r, c.p);
            if (!cf_all_finite(c)) { luaL_error(L, "CFrame.new: non-finite values"); return 0; }
            push_cf(L, c);
            return 1;
        }
        if (n == 4) {
            const double rx = luaL_checknumber(L, 2);
            const double ry = luaL_checknumber(L, 3);
            const double rz = luaL_checknumber(L, 4);
            cf_from_euler_xyz(rx, ry, rz, c.r);
            if (!cf_all_finite(c)) { luaL_error(L, "CFrame.new: non-finite angles"); return 0; }
            push_cf(L, c);
            return 1;
        }
        luaL_error(L, "CFrame.new: unsupported argument combination with Vector3");
        return 0;
    }
    if (n == 3) {
        c.p[0] = luaL_checknumber(L, 1);
        c.p[1] = luaL_checknumber(L, 2);
        c.p[2] = luaL_checknumber(L, 3);
        if (!cf_all_finite(c)) { luaL_error(L, "CFrame.new: non-finite position"); return 0; }
        push_cf(L, c);
        return 1;
    }
    if (n == 12) {
        for (int i = 0; i < 3; ++i) c.p[i] = luaL_checknumber(L, i + 1);
        for (int i = 0; i < 9; ++i) c.r[i] = luaL_checknumber(L, i + 4);
        if (!cf_all_finite(c)) { luaL_error(L, "CFrame.new: non-finite values"); return 0; }
        push_cf(L, c);
        return 1;
    }
    luaL_error(L, "CFrame.new: expected (), (x,y,z), (Vector3), (Vector3, Vector3), (Vector3, rx, ry, rz) or 12 numbers");
    return 0;
}

int cf_angles(lua_State* L) {
    const double rx = luaL_checknumber(L, 1);
    const double ry = luaL_checknumber(L, 2);
    const double rz = luaL_checknumber(L, 3);
    CF c = cf_identity_value();
    cf_from_euler_xyz(rx, ry, rz, c.r);
    if (!cf_all_finite(c)) { luaL_error(L, "CFrame.Angles: non-finite angles"); return 0; }
    push_cf(L, c);
    return 1;
}

int cf_from_axis_angle(lua_State* L) {
    const V3* axis = to_v3(L, 1);
    if (!axis) { luaL_error(L, "CFrame.fromAxisAngle expects a Vector3 axis"); return 0; }
    const double angle = luaL_checknumber(L, 2);
    const double len = std::sqrt(axis->x * axis->x + axis->y * axis->y + axis->z * axis->z);
    CF c = cf_identity_value();
    if (len > 1e-12) {
        const double x = axis->x / len, y = axis->y / len, z = axis->z / len;
        const double ca = std::cos(angle), sa = std::sin(angle), t = 1.0 - ca;
        c.r[0] = t * x * x + ca;     c.r[1] = t * x * y - sa * z; c.r[2] = t * x * z + sa * y;
        c.r[3] = t * x * y + sa * z; c.r[4] = t * y * y + ca;     c.r[5] = t * y * z - sa * x;
        c.r[6] = t * x * z - sa * y; c.r[7] = t * y * z + sa * x; c.r[8] = t * z * z + ca;
    }
    if (!cf_all_finite(c)) { luaL_error(L, "CFrame.fromAxisAngle: non-finite values"); return 0; }
    push_cf(L, c);
    return 1;
}

int cf_look_at_fn(lua_State* L) {
    const V3* eye = to_v3(L, 1);
    const V3* target = to_v3(L, 2);
    if (!eye || !target) { luaL_error(L, "CFrame.lookAt expects (eye, target[, up]) Vector3 values"); return 0; }
    V3 up{0.0, 1.0, 0.0};
    if (!lua_isnoneornil(L, 3)) {
        const V3* u = to_v3(L, 3);
        if (!u) { luaL_error(L, "CFrame.lookAt: up must be a Vector3"); return 0; }
        up = *u;
    }
    CF c = cf_identity_value();
    cf_look_at(*eye, *target, up, c.r, c.p);
    push_cf(L, c);
    return 1;
}

bool cf_get_field(lua_State* L, void* data, const char* key) {
    const auto* c = static_cast<const CF*>(data);
    if (std::strcmp(key, "p") == 0 || std::strcmp(key, "P") == 0 || std::strcmp(key, "Position") == 0 || std::strcmp(key, "position") == 0) {
        push_v3(L, V3{c->p[0], c->p[1], c->p[2]});
        return true;
    }
    if (std::strcmp(key, "x") == 0 || std::strcmp(key, "X") == 0) { lua_pushnumber(L, c->p[0]); return true; }
    if (std::strcmp(key, "y") == 0 || std::strcmp(key, "Y") == 0) { lua_pushnumber(L, c->p[1]); return true; }
    if (std::strcmp(key, "z") == 0 || std::strcmp(key, "Z") == 0) { lua_pushnumber(L, c->p[2]); return true; }
    if (std::strcmp(key, "LookVector") == 0 || std::strcmp(key, "lookVector") == 0) {
        push_v3(L, V3{-c->r[2], -c->r[5], -c->r[8]});
        return true;
    }
    if (std::strcmp(key, "RightVector") == 0 || std::strcmp(key, "rightVector") == 0) {
        push_v3(L, V3{c->r[0], c->r[3], c->r[6]});
        return true;
    }
    if (std::strcmp(key, "UpVector") == 0 || std::strcmp(key, "upVector") == 0) {
        push_v3(L, V3{c->r[1], c->r[4], c->r[7]});
        return true;
    }
    if (std::strcmp(key, "XVector") == 0) { push_v3(L, V3{c->r[0], c->r[3], c->r[6]}); return true; }
    if (std::strcmp(key, "YVector") == 0) { push_v3(L, V3{c->r[1], c->r[4], c->r[7]}); return true; }
    if (std::strcmp(key, "ZVector") == 0) { push_v3(L, V3{c->r[2], c->r[5], c->r[8]}); return true; }
    if (std::strcmp(key, "Rotation") == 0) {
        CF out = cf_identity_value();
        std::memcpy(out.r, c->r, sizeof(out.r));
        push_cf(L, out);
        return true;
    }
    return false;
}

int cf_to_euler_angles_xyz(lua_State* L) {
    const CF* c = to_cf(L, 1);
    if (!c) { luaL_error(L, "CFrame:ToEulerAnglesXYZ expects a CFrame"); return 0; }
    double rx = 0.0, ry = 0.0, rz = 0.0;
    cf_to_euler_xyz(c->r, rx, ry, rz);
    lua_pushnumber(L, rx);
    lua_pushnumber(L, ry);
    lua_pushnumber(L, rz);
    return 3;
}

int cf_to_orientation(lua_State* L) {
    const CF* c = to_cf(L, 1);
    if (!c) { luaL_error(L, "CFrame:ToOrientation expects a CFrame"); return 0; }
    double rx = 0.0, ry = 0.0, rz = 0.0;
    cf_to_euler_xyz(c->r, rx, ry, rz);
    lua_pushnumber(L, rx * kRadToDeg);
    lua_pushnumber(L, ry * kRadToDeg);
    lua_pushnumber(L, rz * kRadToDeg);
    return 3;
}

int cf_get_components(lua_State* L) {
    const CF* c = to_cf(L, 1);
    if (!c) { luaL_error(L, "CFrame:GetComponents expects a CFrame"); return 0; }
    for (int i = 0; i < 3; ++i) lua_pushnumber(L, c->p[i]);
    for (int i = 0; i < 9; ++i) lua_pushnumber(L, c->r[i]);
    return 12;
}

int cf_inverse(lua_State* L) {
    const CF* c = to_cf(L, 1);
    if (!c) { luaL_error(L, "CFrame:Inverse expects a CFrame"); return 0; }
    CF out = cf_identity_value();
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) out.r[i * 3 + j] = c->r[j * 3 + i];
    for (int i = 0; i < 3; ++i) {
        out.p[i] = -(c->r[0 * 3 + i] * c->p[0] + c->r[1 * 3 + i] * c->p[1] + c->r[2 * 3 + i] * c->p[2]);
    }
    push_cf(L, out);
    return 1;
}

int cf_lerp(lua_State* L) {
    const CF* a = to_cf(L, 1); const CF* b = to_cf(L, 2);
    if (!a || !b) { luaL_error(L, "CFrame:Lerp expects two CFrame values"); return 0; }
    const double t = luaL_checknumber(L, 3);
    CF out = cf_identity_value();
    for (int i = 0; i < 3; ++i) out.p[i] = a->p[i] + (b->p[i] - a->p[i]) * t;
    double qa[4], qb[4], qo[4];
    cf_to_quat(a->r, qa);
    cf_to_quat(b->r, qb);
    double dot = qa[0] * qb[0] + qa[1] * qb[1] + qa[2] * qb[2] + qa[3] * qb[3];
    if (dot < 0.0) { for (int i = 0; i < 4; ++i) qb[i] = -qb[i]; dot = -dot; }
    if (dot > 0.9995) {
        for (int i = 0; i < 4; ++i) qo[i] = qa[i] + (qb[i] - qa[i]) * t;
        const double n = std::sqrt(qo[0] * qo[0] + qo[1] * qo[1] + qo[2] * qo[2] + qo[3] * qo[3]);
        if (n > 1e-12) for (int i = 0; i < 4; ++i) qo[i] /= n;
    } else {
        const double theta = std::acos(clamp_num(dot, -1.0, 1.0));
        const double sin_theta = std::sin(theta);
        const double wa = std::sin((1.0 - t) * theta) / sin_theta;
        const double wb = std::sin(t * theta) / sin_theta;
        for (int i = 0; i < 4; ++i) qo[i] = qa[i] * wa + qb[i] * wb;
    }
    cf_from_quat(qo, out.r);
    push_cf(L, out);
    return 1;
}

int cf_to_world_space(lua_State* L) {
    const CF* c = to_cf(L, 1);
    if (!c) { luaL_error(L, "CFrame:ToWorldSpace expects a CFrame"); return 0; }
    CF out = *c;
    if (const CF* rel = to_cf(L, 2)) {
        CF r = cf_identity_value();
        cf_mul3(c->r, rel->r, r.r);
        const V3 off = cf_mul_vec(c->r, V3{rel->p[0], rel->p[1], rel->p[2]});
        r.p[0] = c->p[0] + off.x; r.p[1] = c->p[1] + off.y; r.p[2] = c->p[2] + off.z;
        out = r;
    } else if (const V3* v = to_v3(L, 2)) {
        const V3 w = cf_mul_vec(c->r, *v);
        out.p[0] = c->p[0] + w.x; out.p[1] = c->p[1] + w.y; out.p[2] = c->p[2] + w.z;
    } else {
        luaL_error(L, "CFrame:ToWorldSpace expects a CFrame or Vector3");
        return 0;
    }
    push_cf(L, out);
    return 1;
}

int cf_to_object_space(lua_State* L) {
    const CF* c = to_cf(L, 1);
    if (!c) { luaL_error(L, "CFrame:ToObjectSpace expects a CFrame"); return 0; }
    CF inv = cf_identity_value();
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) inv.r[i * 3 + j] = c->r[j * 3 + i];
    for (int i = 0; i < 3; ++i) {
        inv.p[i] = -(c->r[0 * 3 + i] * c->p[0] + c->r[1 * 3 + i] * c->p[1] + c->r[2 * 3 + i] * c->p[2]);
    }
    CF out = cf_identity_value();
    if (const CF* rel = to_cf(L, 2)) {
        cf_mul3(inv.r, rel->r, out.r);
        const V3 off = cf_mul_vec(inv.r, V3{rel->p[0], rel->p[1], rel->p[2]});
        out.p[0] = inv.p[0] + off.x; out.p[1] = inv.p[1] + off.y; out.p[2] = inv.p[2] + off.z;
    } else if (const V3* v = to_v3(L, 2)) {
        const V3 t{v->x - c->p[0], v->y - c->p[1], v->z - c->p[2]};
        push_v3(L, cf_mul_vec(inv.r, t));
        return 1;
    } else {
        luaL_error(L, "CFrame:ToObjectSpace expects a CFrame or Vector3");
        return 0;
    }
    push_cf(L, out);
    return 1;
}

int cf_point_to_world_space(lua_State* L) {
    const CF* c = to_cf(L, 1);
    if (!c) { luaL_error(L, "CFrame:PointToWorldSpace expects a CFrame"); return 0; }
    const V3* v = to_v3(L, 2);
    if (!v) { luaL_error(L, "CFrame:PointToWorldSpace expects a Vector3"); return 0; }
    const V3 w = cf_mul_vec(c->r, *v);
    push_v3(L, V3{c->p[0] + w.x, c->p[1] + w.y, c->p[2] + w.z});
    return 1;
}

int cf_point_to_object_space(lua_State* L) {
    const CF* c = to_cf(L, 1);
    if (!c) { luaL_error(L, "CFrame:PointToObjectSpace expects a CFrame"); return 0; }
    const V3* v = to_v3(L, 2);
    if (!v) { luaL_error(L, "CFrame:PointToObjectSpace expects a Vector3"); return 0; }
    const V3 t{v->x - c->p[0], v->y - c->p[1], v->z - c->p[2]};
    push_v3(L, V3{
        c->r[0] * t.x + c->r[3] * t.y + c->r[6] * t.z,
        c->r[1] * t.x + c->r[4] * t.y + c->r[7] * t.z,
        c->r[2] * t.x + c->r[5] * t.y + c->r[8] * t.z,
    });
    return 1;
}

int cf_mul(lua_State* L) {
    const CF* a = to_cf(L, 1);
    const CF* b = to_cf(L, 2);
    if (a && b) {
        CF out = cf_identity_value();
        cf_mul3(a->r, b->r, out.r);
        const V3 off = cf_mul_vec(a->r, V3{b->p[0], b->p[1], b->p[2]});
        out.p[0] = a->p[0] + off.x; out.p[1] = a->p[1] + off.y; out.p[2] = a->p[2] + off.z;
        push_cf(L, out);
        return 1;
    }
    if (a) {
        if (const V3* v = to_v3(L, 2)) {
            const V3 w = cf_mul_vec(a->r, *v);
            push_v3(L, V3{a->p[0] + w.x, a->p[1] + w.y, a->p[2] + w.z});
            return 1;
        }
    }
    luaL_error(L, "CFrame multiplication expects CFrame * CFrame or CFrame * Vector3");
    return 0;
}

int cf_add(lua_State* L) {
    const CF* a = to_cf(L, 1);
    if (!a) { luaL_error(L, "CFrame addition expects a CFrame and a Vector3"); return 0; }
    const V3* v = to_v3(L, 2);
    if (!v) { luaL_error(L, "CFrame addition expects a CFrame and a Vector3"); return 0; }
    CF out = *a;
    out.p[0] += v->x; out.p[1] += v->y; out.p[2] += v->z;
    push_cf(L, out);
    return 1;
}

int cf_sub(lua_State* L) {
    const CF* a = to_cf(L, 1);
    if (!a) { luaL_error(L, "CFrame subtraction expects a CFrame and a Vector3"); return 0; }
    const V3* v = to_v3(L, 2);
    if (!v) { luaL_error(L, "CFrame subtraction expects a CFrame and a Vector3"); return 0; }
    CF out = *a;
    out.p[0] -= v->x; out.p[1] -= v->y; out.p[2] -= v->z;
    push_cf(L, out);
    return 1;
}

int cf_eq(lua_State* L) {
    const CF* a = to_cf(L, 1); const CF* b = to_cf(L, 2);
    bool eq = a && b;
    if (eq) {
        for (int i = 0; i < 3 && eq; ++i) if (a->p[i] != b->p[i]) eq = false;
        for (int i = 0; i < 9 && eq; ++i) if (a->r[i] != b->r[i]) eq = false;
    }
    lua_pushboolean(L, eq ? 1 : 0);
    return 1;
}

int cf_tostring(lua_State* L) {
    const CF* c = to_cf(L, 1);
    if (!c) { lua_pushstring(L, "CFrame"); return 1; }
    double rx = 0.0, ry = 0.0, rz = 0.0;
    cf_to_euler_xyz(c->r, rx, ry, rz);
    const std::string s = fmt_num(c->p[0]) + ", " + fmt_num(c->p[1]) + ", " + fmt_num(c->p[2]) + ", " +
                          fmt_num(rx * kRadToDeg) + ", " + fmt_num(ry * kRadToDeg) + ", " + fmt_num(rz * kRadToDeg);
    lua_pushlstring(L, s.data(), s.size());
    return 1;
}

void install_cframe(lua_State* L) {
    lua_newtable(L);
    lua_pushcfunction(L, cf_mul, "__mul"); lua_setfield(L, -2, "__mul");
    lua_pushcfunction(L, cf_add, "__add"); lua_setfield(L, -2, "__add");
    lua_pushcfunction(L, cf_sub, "__sub"); lua_setfield(L, -2, "__sub");
    lua_pushcfunction(L, cf_eq, "__eq"); lua_setfield(L, -2, "__eq");
    lua_pushcfunction(L, cf_tostring, "__tostring"); lua_setfield(L, -2, "__tostring");
    register_type(L, kCFrameDef);
    lua_pop(L, 1);

    push_methods(L, kCFrameDef);
    method(L, "Inverse", cf_inverse);
    method(L, "Lerp", cf_lerp);
    method(L, "ToWorldSpace", cf_to_world_space);
    method(L, "ToObjectSpace", cf_to_object_space);
    method(L, "PointToWorldSpace", cf_point_to_world_space);
    method(L, "PointToObjectSpace", cf_point_to_object_space);
    method(L, "ToEulerAnglesXYZ", cf_to_euler_angles_xyz);
    method(L, "ToOrientation", cf_to_orientation);
    method(L, "GetComponents", cf_get_components);
    lua_pop(L, 1);

    lua_newtable(L);
    lua_pushcfunction(L, cf_new, "new"); lua_setfield(L, -2, "new");
    lua_pushcfunction(L, cf_angles, "Angles"); lua_setfield(L, -2, "Angles");
    lua_pushcfunction(L, cf_angles, "fromEulerAnglesXYZ"); lua_setfield(L, -2, "fromEulerAnglesXYZ");
    lua_pushcfunction(L, cf_angles, "fromOrientation"); lua_setfield(L, -2, "fromOrientation");
    lua_pushcfunction(L, cf_from_axis_angle, "fromAxisAngle"); lua_setfield(L, -2, "fromAxisAngle");
    lua_pushcfunction(L, cf_look_at_fn, "lookAt"); lua_setfield(L, -2, "lookAt");
    lua_setglobal(L, "CFrame");
}

// ===========================================================================
// UDim / UDim2
// ===========================================================================

struct UD { double scale, offset; };

bool ud_get_field(lua_State* L, void* data, const char* key);
const TypeDef kUDimDef{"UDim", "crumblt.mt.UDim", "crumblt.m.UDim", &ud_get_field};

UD* to_ud(lua_State* L, int idx) { return static_cast<UD*>(get_ud(L, idx, kUDimDef)); }

void push_ud(lua_State* L, const UD& u) {
    auto* out = static_cast<UD*>(new_ud(L, kUDimDef, sizeof(UD)));
    *out = u;
}

int ud_new(lua_State* L) {
    const double scale = luaL_optnumber(L, 1, 0.0);
    const double offset = luaL_optnumber(L, 2, 0.0);
    if (!finite_num(scale) || !finite_num(offset)) { luaL_error(L, "UDim.new: values must be finite"); return 0; }
    push_ud(L, UD{scale, offset});
    return 1;
}

bool ud_get_field(lua_State* L, void* data, const char* key) {
    const auto* u = static_cast<const UD*>(data);
    if (std::strcmp(key, "Scale") == 0 || std::strcmp(key, "scale") == 0) { lua_pushnumber(L, u->scale); return true; }
    if (std::strcmp(key, "Offset") == 0 || std::strcmp(key, "offset") == 0) { lua_pushnumber(L, u->offset); return true; }
    return false;
}

int ud_lerp(lua_State* L) {
    const UD* a = to_ud(L, 1); const UD* b = to_ud(L, 2);
    if (!a || !b) { luaL_error(L, "UDim:Lerp expects two UDim values"); return 0; }
    const double t = luaL_checknumber(L, 3);
    push_ud(L, UD{a->scale + (b->scale - a->scale) * t, a->offset + (b->offset - a->offset) * t});
    return 1;
}

int ud_add(lua_State* L) {
    const UD* a = to_ud(L, 1); const UD* b = to_ud(L, 2);
    if (!a || !b) { luaL_error(L, "UDim addition expects two UDim values"); return 0; }
    push_ud(L, UD{a->scale + b->scale, a->offset + b->offset});
    return 1;
}

int ud_sub(lua_State* L) {
    const UD* a = to_ud(L, 1); const UD* b = to_ud(L, 2);
    if (!a || !b) { luaL_error(L, "UDim subtraction expects two UDim values"); return 0; }
    push_ud(L, UD{a->scale - b->scale, a->offset - b->offset});
    return 1;
}

int ud_unm(lua_State* L) {
    const UD* a = to_ud(L, 1);
    if (!a) { luaL_error(L, "UDim negation expects a UDim value"); return 0; }
    push_ud(L, UD{-a->scale, -a->offset});
    return 1;
}

int ud_eq(lua_State* L) {
    const UD* a = to_ud(L, 1); const UD* b = to_ud(L, 2);
    lua_pushboolean(L, (a && b && a->scale == b->scale && a->offset == b->offset) ? 1 : 0);
    return 1;
}

int ud_tostring(lua_State* L) {
    const UD* a = to_ud(L, 1);
    if (!a) { lua_pushstring(L, "UDim"); return 1; }
    const std::string s = fmt_num(a->scale) + ", " + fmt_num(a->offset);
    lua_pushlstring(L, s.data(), s.size());
    return 1;
}

void install_udim(lua_State* L) {
    lua_newtable(L);
    lua_pushcfunction(L, ud_add, "__add"); lua_setfield(L, -2, "__add");
    lua_pushcfunction(L, ud_sub, "__sub"); lua_setfield(L, -2, "__sub");
    lua_pushcfunction(L, ud_unm, "__unm"); lua_setfield(L, -2, "__unm");
    lua_pushcfunction(L, ud_eq, "__eq"); lua_setfield(L, -2, "__eq");
    lua_pushcfunction(L, ud_tostring, "__tostring"); lua_setfield(L, -2, "__tostring");
    register_type(L, kUDimDef);
    lua_pop(L, 1);

    push_methods(L, kUDimDef);
    method(L, "Lerp", ud_lerp);
    lua_pop(L, 1);

    lua_newtable(L);
    lua_pushcfunction(L, ud_new, "new"); lua_setfield(L, -2, "new");
    lua_setglobal(L, "UDim");
}

struct UD2 { double xs, xo, ys, yo; };

bool ud2_get_field(lua_State* L, void* data, const char* key);
const TypeDef kUDim2Def{"UDim2", "crumblt.mt.UDim2", "crumblt.m.UDim2", &ud2_get_field};

UD2* to_ud2(lua_State* L, int idx) { return static_cast<UD2*>(get_ud(L, idx, kUDim2Def)); }

void push_ud2(lua_State* L, const UD2& u) {
    auto* out = static_cast<UD2*>(new_ud(L, kUDim2Def, sizeof(UD2)));
    *out = u;
}

int ud2_new(lua_State* L) {
    const int n = lua_gettop(L);
    double xs = 0.0, xo = 0.0, ys = 0.0, yo = 0.0;
    if (n == 2) {
        const UD* x = to_ud(L, 1);
        const UD* y = to_ud(L, 2);
        if (x && y) { xs = x->scale; xo = x->offset; ys = y->scale; yo = y->offset; }
        else { luaL_error(L, "UDim2.new: expected (xScale, xOffset, yScale, yOffset) or (UDim, UDim)"); return 0; }
    } else {
        xs = luaL_optnumber(L, 1, 0.0);
        xo = luaL_optnumber(L, 2, 0.0);
        ys = luaL_optnumber(L, 3, 0.0);
        yo = luaL_optnumber(L, 4, 0.0);
    }
    if (!finite_num(xs) || !finite_num(xo) || !finite_num(ys) || !finite_num(yo)) { luaL_error(L, "UDim2.new: values must be finite"); return 0; }
    push_ud2(L, UD2{xs, xo, ys, yo});
    return 1;
}

int ud2_from_scale(lua_State* L) {
    const double xs = luaL_optnumber(L, 1, 0.0);
    const double ys = luaL_optnumber(L, 2, 0.0);
    if (!finite_num(xs) || !finite_num(ys)) { luaL_error(L, "UDim2.fromScale: values must be finite"); return 0; }
    push_ud2(L, UD2{xs, 0.0, ys, 0.0});
    return 1;
}

int ud2_from_offset(lua_State* L) {
    const double xo = luaL_optnumber(L, 1, 0.0);
    const double yo = luaL_optnumber(L, 2, 0.0);
    if (!finite_num(xo) || !finite_num(yo)) { luaL_error(L, "UDim2.fromOffset: values must be finite"); return 0; }
    push_ud2(L, UD2{0.0, xo, 0.0, yo});
    return 1;
}

bool ud2_get_field(lua_State* L, void* data, const char* key) {
    const auto* u = static_cast<const UD2*>(data);
    if (std::strcmp(key, "X") == 0 || std::strcmp(key, "x") == 0) { push_ud(L, UD{u->xs, u->xo}); return true; }
    if (std::strcmp(key, "Y") == 0 || std::strcmp(key, "y") == 0) { push_ud(L, UD{u->ys, u->yo}); return true; }
    if (std::strcmp(key, "Width") == 0 || std::strcmp(key, "width") == 0) { push_ud(L, UD{u->xs, u->xo}); return true; }
    if (std::strcmp(key, "Height") == 0 || std::strcmp(key, "height") == 0) { push_ud(L, UD{u->ys, u->yo}); return true; }
    return false;
}

int ud2_lerp(lua_State* L) {
    const UD2* a = to_ud2(L, 1); const UD2* b = to_ud2(L, 2);
    if (!a || !b) { luaL_error(L, "UDim2:Lerp expects two UDim2 values"); return 0; }
    const double t = luaL_checknumber(L, 3);
    push_ud2(L, UD2{a->xs + (b->xs - a->xs) * t, a->xo + (b->xo - a->xo) * t,
                    a->ys + (b->ys - a->ys) * t, a->yo + (b->yo - a->yo) * t});
    return 1;
}

int ud2_add(lua_State* L) {
    const UD2* a = to_ud2(L, 1); const UD2* b = to_ud2(L, 2);
    if (!a || !b) { luaL_error(L, "UDim2 addition expects two UDim2 values"); return 0; }
    push_ud2(L, UD2{a->xs + b->xs, a->xo + b->xo, a->ys + b->ys, a->yo + b->yo});
    return 1;
}

int ud2_sub(lua_State* L) {
    const UD2* a = to_ud2(L, 1); const UD2* b = to_ud2(L, 2);
    if (!a || !b) { luaL_error(L, "UDim2 subtraction expects two UDim2 values"); return 0; }
    push_ud2(L, UD2{a->xs - b->xs, a->xo - b->xo, a->ys - b->ys, a->yo - b->yo});
    return 1;
}

int ud2_unm(lua_State* L) {
    const UD2* a = to_ud2(L, 1);
    if (!a) { luaL_error(L, "UDim2 negation expects a UDim2 value"); return 0; }
    push_ud2(L, UD2{-a->xs, -a->xo, -a->ys, -a->yo});
    return 1;
}

int ud2_eq(lua_State* L) {
    const UD2* a = to_ud2(L, 1); const UD2* b = to_ud2(L, 2);
    lua_pushboolean(L, (a && b && a->xs == b->xs && a->xo == b->xo && a->ys == b->ys && a->yo == b->yo) ? 1 : 0);
    return 1;
}

int ud2_tostring(lua_State* L) {
    const UD2* a = to_ud2(L, 1);
    if (!a) { lua_pushstring(L, "UDim2"); return 1; }
    const std::string s = "{" + fmt_num(a->xs) + ", " + fmt_num(a->xo) + "}, {" + fmt_num(a->ys) + ", " + fmt_num(a->yo) + "}";
    lua_pushlstring(L, s.data(), s.size());
    return 1;
}

void install_udim2(lua_State* L) {
    lua_newtable(L);
    lua_pushcfunction(L, ud2_add, "__add"); lua_setfield(L, -2, "__add");
    lua_pushcfunction(L, ud2_sub, "__sub"); lua_setfield(L, -2, "__sub");
    lua_pushcfunction(L, ud2_unm, "__unm"); lua_setfield(L, -2, "__unm");
    lua_pushcfunction(L, ud2_eq, "__eq"); lua_setfield(L, -2, "__eq");
    lua_pushcfunction(L, ud2_tostring, "__tostring"); lua_setfield(L, -2, "__tostring");
    register_type(L, kUDim2Def);
    lua_pop(L, 1);

    push_methods(L, kUDim2Def);
    method(L, "Lerp", ud2_lerp);
    lua_pop(L, 1);

    lua_newtable(L);
    lua_pushcfunction(L, ud2_new, "new"); lua_setfield(L, -2, "new");
    lua_pushcfunction(L, ud2_from_scale, "fromScale"); lua_setfield(L, -2, "fromScale");
    lua_pushcfunction(L, ud2_from_offset, "fromOffset"); lua_setfield(L, -2, "fromOffset");
    lua_setglobal(L, "UDim2");
}

// ===========================================================================
// Enum
// ===========================================================================

enum class EnumType : int {
    EasingStyle = 0,
    EasingDirection,
    KeyCode,
    UserInputType,
    RaycastFilterType,
    Material,
    Font,
    HumanoidStateType,
    NormalId,
    TextXAlignment,
    TextYAlignment,
    ScaleType,
    SortOrder,
    FillDirection,
    HorizontalAlignment,
    VerticalAlignment,
    AutomaticSize,
    MouseFilter,
    ZIndexBehavior,
    AspectType,
    DominantAxis,
    SafeAreaCompatibility,
    TextTruncate,
    ResampleMode,
    AutomaticCanvasSize,
    Face,
    SizingMode,
    Count
};

const char* const kEasingStyleNames[] = {
    "Linear", "Sine", "Back", "Quad", "Quart", "Quint", "Bounce", "Elastic", "Exponential", "Circular", "Cubic"
};
const char* const kEasingDirectionNames[] = {"In", "Out", "InOut"};
const char* const kKeyCodeNames[] = {
    "Unknown", "Backspace", "Tab", "Clear", "Return", "Pause", "Escape", "Space",
    "Quote", "Comma", "Minus", "Period", "Slash",
    "Zero", "One", "Two", "Three", "Four", "Five", "Six", "Seven", "Eight", "Nine",
    "Semicolon", "Equals", "LeftBracket", "RightBracket", "BackSlash",
    "A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M",
    "N", "O", "P", "Q", "R", "S", "T", "U", "V", "W", "X", "Y", "Z",
    "Left", "Right", "Up", "Down",
    "Insert", "Delete", "Home", "End", "PageUp", "PageDown",
    "KeypadZero", "KeypadOne", "KeypadTwo", "KeypadThree", "KeypadFour",
    "KeypadFive", "KeypadSix", "KeypadSeven", "KeypadEight", "KeypadNine",
    "KeypadPeriod", "KeypadDivide", "KeypadMultiply", "KeypadMinus", "KeypadPlus", "KeypadEnter",
    "LeftShift", "RightShift", "LeftAlt", "RightAlt", "LeftCtrl", "RightCtrl",
    "LeftMeta", "RightMeta", "CapsLock", "NumLock", "ScrollLock", "PrintScreen",
    "F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "F10", "F11", "F12",
    "MouseButton1", "MouseButton2", "MouseButton3"
};
const char* const kUserInputTypeNames[] = {
    "MouseButton1", "MouseButton2", "MouseButton3", "MouseWheel", "MouseMovement", "Touch",
    "Keyboard", "Focus", "Accelerometer", "Gyro",
    "Gamepad1", "Gamepad2", "Gamepad3", "Gamepad4", "Gamepad5", "Gamepad6", "Gamepad7", "Gamepad8",
    "TextInput", "InputMethod", "None"
};
const char* const kRaycastFilterTypeNames[] = {"Exclude", "Include"};
const char* const kMaterialNames[] = {
    "Plastic", "SmoothPlastic", "Neon", "Wood", "WoodPlanks", "Marble", "Slate", "Concrete",
    "Granite", "Brick", "Pebble", "Cobblestone", "Rock", "Sandstone", "Basalt", "CrackedLava",
    "Limestone", "Pavement", "CorrodedMetal", "DiamondPlate", "Foil", "Metal", "Grass",
    "LeafyGrass", "Sand", "Fabric", "Snow", "Mud", "Ground", "Asphalt", "Salt", "Ice",
    "Glacier", "Glass", "ForceField", "Air"
};
const char* const kFontNames[] = {
    "Legacy", "Arial", "ArialBold", "SourceSans", "SourceSansBold", "SourceSansSemibold",
    "SourceSansLight", "SourceSansItalic", "Bodoni", "Garamond", "Cartoon", "Code", "Highway",
    "SciFi", "Arcade", "Fantasy", "Antique", "Gotham", "GothamMedium", "GothamBold", "GothamBlack",
    "AmaticSC", "Bangers", "Creepster", "DenkOne", "Fondamento", "FredokaOne", "GrenzeGotisch",
    "IndieFlower", "JosefinSans", "Jura", "Kalam", "LuckiestGuy", "Merriweather", "Michroma",
    "Nunito", "Oswald", "PatrickHand", "PermanentMarker", "Roboto", "RobotoCondensed", "RobotoMono",
    "Sarpanch", "SpecialElite", "TitilliumWeb", "Ubuntu"
};
const char* const kHumanoidStateTypeNames[] = {
    "FallingDown", "Running", "RunningNoPhysics", "Climbing", "StrafingNoPhysics", "Ragdoll",
    "Jumping", "Landed", "Flying", "Swimming", "Freefall", "Seated", "PlatformStanding", "Dead",
    "Physics", "None", "GettingUp"
};
const char* const kNormalIdNames[] = {"Right", "Top", "Back", "Left", "Bottom", "Front"};
// GUI enums (M5): indices match gui::enums::* in gui.hpp.
const char* const kTextXAlignmentNames[] = {"Left", "Right", "Center"};
const char* const kTextYAlignmentNames[] = {"Top", "Center", "Bottom"};
const char* const kScaleTypeNames[] = {"Stretch", "Slice", "Tile", "Fit"};
const char* const kSortOrderNames[] = {"LayoutOrder", "Name", "Index"};
const char* const kFillDirectionNames[] = {"Horizontal", "Vertical"};
const char* const kHorizontalAlignmentNames[] = {"Left", "Center", "Right"};
const char* const kVerticalAlignmentNames[] = {"Top", "Center", "Bottom"};
const char* const kAutomaticSizeNames[] = {"None", "X", "Y", "XY"};
const char* const kMouseFilterNames[] = {"Stop", "Pass", "Ignore"};
const char* const kZIndexBehaviorNames[] = {"Sibling", "Global"};
const char* const kAspectTypeNames[] = {"FitWithinMaxSize", "ScaleWithParentSize"};
const char* const kDominantAxisNames[] = {"Width", "Height"};
const char* const kSafeAreaCompatibilityNames[] = {"None", "Fullscreen", "Legacy"};
const char* const kTextTruncateNames[] = {"None", "AtEnd", "SplitWord"};
const char* const kResampleModeNames[] = {"Default", "Pixelated"};
const char* const kAutomaticCanvasSizeNames[] = {"None", "X", "Y", "XY"};
const char* const kFaceNames[] = {"Front", "Back", "Left", "Right", "Top", "Bottom"};
const char* const kSizingModeNames[] = {"FixedSize", "PixelsPerStud"};

template <size_t N>
constexpr int enum_count(const char* const (&)[N]) { return static_cast<int>(N); }

struct EnumDef {
    const char* type_name;
    const char* const* names;
    int count;
};

const EnumDef kEnumDefs[] = {
    {"EasingStyle", kEasingStyleNames, enum_count(kEasingStyleNames)},
    {"EasingDirection", kEasingDirectionNames, enum_count(kEasingDirectionNames)},
    {"KeyCode", kKeyCodeNames, enum_count(kKeyCodeNames)},
    {"UserInputType", kUserInputTypeNames, enum_count(kUserInputTypeNames)},
    {"RaycastFilterType", kRaycastFilterTypeNames, enum_count(kRaycastFilterTypeNames)},
    {"Material", kMaterialNames, enum_count(kMaterialNames)},
    {"Font", kFontNames, enum_count(kFontNames)},
    {"HumanoidStateType", kHumanoidStateTypeNames, enum_count(kHumanoidStateTypeNames)},
    {"NormalId", kNormalIdNames, enum_count(kNormalIdNames)},
    {"TextXAlignment", kTextXAlignmentNames, enum_count(kTextXAlignmentNames)},
    {"TextYAlignment", kTextYAlignmentNames, enum_count(kTextYAlignmentNames)},
    {"ScaleType", kScaleTypeNames, enum_count(kScaleTypeNames)},
    {"SortOrder", kSortOrderNames, enum_count(kSortOrderNames)},
    {"FillDirection", kFillDirectionNames, enum_count(kFillDirectionNames)},
    {"HorizontalAlignment", kHorizontalAlignmentNames, enum_count(kHorizontalAlignmentNames)},
    {"VerticalAlignment", kVerticalAlignmentNames, enum_count(kVerticalAlignmentNames)},
    {"AutomaticSize", kAutomaticSizeNames, enum_count(kAutomaticSizeNames)},
    {"MouseFilter", kMouseFilterNames, enum_count(kMouseFilterNames)},
    {"ZIndexBehavior", kZIndexBehaviorNames, enum_count(kZIndexBehaviorNames)},
    {"AspectType", kAspectTypeNames, enum_count(kAspectTypeNames)},
    {"DominantAxis", kDominantAxisNames, enum_count(kDominantAxisNames)},
    {"SafeAreaCompatibility", kSafeAreaCompatibilityNames, enum_count(kSafeAreaCompatibilityNames)},
    {"TextTruncate", kTextTruncateNames, enum_count(kTextTruncateNames)},
    {"ResampleMode", kResampleModeNames, enum_count(kResampleModeNames)},
    {"AutomaticCanvasSize", kAutomaticCanvasSizeNames, enum_count(kAutomaticCanvasSizeNames)},
    {"Face", kFaceNames, enum_count(kFaceNames)},
    {"SizingMode", kSizingModeNames, enum_count(kSizingModeNames)},
};
constexpr int kEnumTypeCount = static_cast<int>(EnumType::Count);

const EnumDef& enum_def(int t) {
    if (t < 0 || t >= kEnumTypeCount) return kEnumDefs[0];
    return kEnumDefs[t];
}

struct EnumItem { int enum_type; int value; };

bool enum_item_get_field(lua_State* L, void* data, const char* key);
const TypeDef kEnumItemDef{"EnumItem", "crumblt.mt.EnumItem", "crumblt.m.EnumItem", &enum_item_get_field};

EnumItem* to_enum_item(lua_State* L, int idx) { return static_cast<EnumItem*>(get_ud(L, idx, kEnumItemDef)); }

void push_enum_item(lua_State* L, int enum_type, int value) {
    auto* out = static_cast<EnumItem*>(new_ud(L, kEnumItemDef, sizeof(EnumItem)));
    const EnumDef& def = enum_def(enum_type);
    out->enum_type = (enum_type >= 0 && enum_type < kEnumTypeCount) ? enum_type : 0;
    out->value = (value >= 0 && value < def.count) ? value : 0;
}

bool enum_item_get_field(lua_State* L, void* data, const char* key) {
    const auto* item = static_cast<const EnumItem*>(data);
    const EnumDef& def = enum_def(item->enum_type);
    if (std::strcmp(key, "Name") == 0 || std::strcmp(key, "name") == 0) {
        lua_pushstring(L, def.names[item->value]);
        return true;
    }
    if (std::strcmp(key, "Value") == 0 || std::strcmp(key, "value") == 0) {
        lua_pushinteger(L, static_cast<int>(item->value));
        return true;
    }
    if (std::strcmp(key, "EnumType") == 0 || std::strcmp(key, "enumType") == 0) {
        lua_pushstring(L, def.type_name);
        return true;
    }
    return false;
}

int enum_item_eq(lua_State* L) {
    const EnumItem* a = to_enum_item(L, 1);
    const EnumItem* b = to_enum_item(L, 2);
    lua_pushboolean(L, (a && b && a->enum_type == b->enum_type && a->value == b->value) ? 1 : 0);
    return 1;
}

int enum_item_tostring(lua_State* L) {
    const EnumItem* item = to_enum_item(L, 1);
    if (!item) { lua_pushstring(L, "EnumItem"); return 1; }
    const EnumDef& def = enum_def(item->enum_type);
    const std::string s = std::string("Enum.") + def.type_name + "." + def.names[item->value];
    lua_pushlstring(L, s.data(), s.size());
    return 1;
}

void install_enum(lua_State* L) {
    lua_newtable(L);
    lua_pushcfunction(L, enum_item_eq, "__eq"); lua_setfield(L, -2, "__eq");
    lua_pushcfunction(L, enum_item_tostring, "__tostring"); lua_setfield(L, -2, "__tostring");
    register_type(L, kEnumItemDef);
    lua_pop(L, 1);

    lua_newtable(L); // Enum
    for (int t = 0; t < kEnumTypeCount; ++t) {
        const EnumDef& def = kEnumDefs[t];
        lua_newtable(L);
        for (int i = 0; i < def.count; ++i) {
            push_enum_item(L, t, i);
            lua_setfield(L, -2, def.names[i]);
        }
        lua_setreadonly(L, -1, true);
        lua_setfield(L, -2, def.type_name);
    }
    lua_setglobal(L, "Enum");
}

// ===========================================================================
// TweenInfo
// ===========================================================================

struct TweenInf {
    double time;
    double delay;
    int easing_style;
    int easing_direction;
    double repeat_count;
    bool reverses;
};

bool ti_get_field(lua_State* L, void* data, const char* key);
const TypeDef kTweenInfoDef{"TweenInfo", "crumblt.mt.TweenInfo", "crumblt.m.TweenInfo", &ti_get_field};

TweenInf* to_ti(lua_State* L, int idx) { return static_cast<TweenInf*>(get_ud(L, idx, kTweenInfoDef)); }

void push_ti(lua_State* L, const TweenInf& t) {
    auto* out = static_cast<TweenInf*>(new_ud(L, kTweenInfoDef, sizeof(TweenInf)));
    *out = t;
}

int ti_new(lua_State* L) {
    TweenInf t{};
    t.time = luaL_optnumber(L, 1, 1.0);
    if (!finite_num(t.time) || t.time < 0.0) { luaL_error(L, "TweenInfo.new: time must be a finite non-negative number"); return 0; }
    t.easing_style = 3; // Enum.EasingStyle.Quad
    t.easing_direction = 1; // Enum.EasingDirection.Out
    if (!lua_isnoneornil(L, 2)) {
        const EnumItem* e = to_enum_item(L, 2);
        if (!e || e->enum_type != static_cast<int>(EnumType::EasingStyle)) { luaL_error(L, "TweenInfo.new: expected Enum.EasingStyle"); return 0; }
        t.easing_style = e->value;
    }
    if (!lua_isnoneornil(L, 3)) {
        const EnumItem* e = to_enum_item(L, 3);
        if (!e || e->enum_type != static_cast<int>(EnumType::EasingDirection)) { luaL_error(L, "TweenInfo.new: expected Enum.EasingDirection"); return 0; }
        t.easing_direction = e->value;
    }
    t.repeat_count = luaL_optnumber(L, 4, 0.0);
    if (!finite_num(t.repeat_count) || t.repeat_count < 0.0) { luaL_error(L, "TweenInfo.new: RepeatCount must be a finite non-negative number"); return 0; }
    t.reverses = lua_toboolean(L, 5) != 0;
    t.delay = luaL_optnumber(L, 6, 0.0);
    if (!finite_num(t.delay) || t.delay < 0.0) { luaL_error(L, "TweenInfo.new: DelayTime must be a finite non-negative number"); return 0; }
    push_ti(L, t);
    return 1;
}

bool ti_get_field(lua_State* L, void* data, const char* key) {
    const auto* t = static_cast<const TweenInf*>(data);
    if (std::strcmp(key, "Time") == 0 || std::strcmp(key, "time") == 0) { lua_pushnumber(L, t->time); return true; }
    if (std::strcmp(key, "DelayTime") == 0 || std::strcmp(key, "delayTime") == 0) { lua_pushnumber(L, t->delay); return true; }
    if (std::strcmp(key, "EasingStyle") == 0 || std::strcmp(key, "easingStyle") == 0) {
        push_enum_item(L, static_cast<int>(EnumType::EasingStyle), t->easing_style);
        return true;
    }
    if (std::strcmp(key, "EasingDirection") == 0 || std::strcmp(key, "easingDirection") == 0) {
        push_enum_item(L, static_cast<int>(EnumType::EasingDirection), t->easing_direction);
        return true;
    }
    if (std::strcmp(key, "RepeatCount") == 0 || std::strcmp(key, "repeatCount") == 0) { lua_pushnumber(L, t->repeat_count); return true; }
    if (std::strcmp(key, "Reverses") == 0 || std::strcmp(key, "reverses") == 0) { lua_pushboolean(L, t->reverses ? 1 : 0); return true; }
    return false;
}

int ti_eq(lua_State* L) {
    const TweenInf* a = to_ti(L, 1); const TweenInf* b = to_ti(L, 2);
    const bool eq = a && b && a->time == b->time && a->delay == b->delay &&
                    a->easing_style == b->easing_style && a->easing_direction == b->easing_direction &&
                    a->repeat_count == b->repeat_count && a->reverses == b->reverses;
    lua_pushboolean(L, eq ? 1 : 0);
    return 1;
}

int ti_tostring(lua_State* L) {
    const TweenInf* t = to_ti(L, 1);
    if (!t) { lua_pushstring(L, "TweenInfo"); return 1; }
    const std::string s = "TweenInfo(" + fmt_num(t->time) + ", " + enum_def(static_cast<int>(EnumType::EasingStyle)).names[t->easing_style] +
                          ", " + enum_def(static_cast<int>(EnumType::EasingDirection)).names[t->easing_direction] + ", " +
                          fmt_num(t->repeat_count) + ", " + (t->reverses ? "true" : "false") + ", " + fmt_num(t->delay) + ")";
    lua_pushlstring(L, s.data(), s.size());
    return 1;
}

void install_tweeninfo(lua_State* L) {
    lua_newtable(L);
    lua_pushcfunction(L, ti_eq, "__eq"); lua_setfield(L, -2, "__eq");
    lua_pushcfunction(L, ti_tostring, "__tostring"); lua_setfield(L, -2, "__tostring");
    register_type(L, kTweenInfoDef);
    lua_pop(L, 1);

    lua_newtable(L);
    lua_pushcfunction(L, ti_new, "new"); lua_setfield(L, -2, "new");
    lua_setglobal(L, "TweenInfo");
}

// ===========================================================================
// RaycastParams (plain table + registry metatable so user fields stay raw)
// ===========================================================================

const char* const kRaycastParamsMtKey = "crumblt.mt.RaycastParams";

int rcparams_add_to_filter(lua_State* L) {
    lua_getfield(L, 1, "FilterDescendantsInstances");
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushvalue(L, -1);
        lua_setfield(L, 1, "FilterDescendantsInstances");
    }
    const int list = lua_gettop(L);
    const int n = lua_objlen(L, list);
    lua_pushvalue(L, 2);
    lua_rawseti(L, list, n + 1);
    return 0;
}

int rcparams_remove_from_filter(lua_State* L) {
    lua_getfield(L, 1, "FilterDescendantsInstances");
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return 0; }
    const int list = lua_gettop(L);
    const int n = lua_objlen(L, list);
    lua_newtable(L);
    const int out = lua_gettop(L);
    int write = 1;
    for (int i = 1; i <= n; ++i) {
        lua_rawgeti(L, list, i);
        if (!lua_rawequal(L, -1, 2)) {
            lua_rawseti(L, out, write++);
        } else {
            lua_pop(L, 1);
        }
    }
    lua_pushvalue(L, out);
    lua_setfield(L, 1, "FilterDescendantsInstances");
    return 0;
}

int rcparams_index(lua_State* L) {
    if (lua_type(L, 2) == LUA_TSTRING) {
        const char* key = lua_tostring(L, 2);
        if (key && std::strcmp(key, "AddToFilter") == 0) {
            lua_pushcfunction(L, rcparams_add_to_filter, "AddToFilter");
            return 1;
        }
        if (key && std::strcmp(key, "RemoveFromFilter") == 0) {
            lua_pushcfunction(L, rcparams_remove_from_filter, "RemoveFromFilter");
            return 1;
        }
    }
    lua_pushnil(L);
    return 1;
}

int rcparams_new(lua_State* L) {
    lua_newtable(L);
    push_registry(L, kRaycastParamsMtKey);
    lua_setmetatable(L, -2);
    lua_newtable(L);
    lua_setfield(L, -2, "FilterDescendantsInstances");
    push_enum_item(L, static_cast<int>(EnumType::RaycastFilterType), 0); // Exclude
    lua_setfield(L, -2, "FilterType");
    lua_pushboolean(L, 0);
    lua_setfield(L, -2, "IgnoreWater");
    lua_pushboolean(L, 1);
    lua_setfield(L, -2, "RespectCanCollide");
    lua_pushliteral(L, "Default");
    lua_setfield(L, -2, "CollisionGroup");
    lua_pushboolean(L, 0);
    lua_setfield(L, -2, "BruteForceAllSlow");
    return 1;
}

int rcparams_tostring_fn(lua_State* L) {
    lua_pushliteral(L, "RaycastParams");
    return 1;
}

void install_raycast_params(lua_State* L) {
    lua_newtable(L);
    lua_pushcfunction(L, rcparams_index, "__index");
    lua_setfield(L, -2, "__index");
    lua_pushcfunction(L, rcparams_tostring_fn, "__tostring");
    lua_setfield(L, -2, "__tostring");
    lua_pushliteral(L, "RaycastParams");
    lua_setfield(L, -2, "__type");
    lua_pushliteral(L, "RaycastParams");
    lua_setfield(L, -2, "__metatable");
    lua_setfield(L, LUA_REGISTRYINDEX, kRaycastParamsMtKey);

    lua_newtable(L);
    lua_pushcfunction(L, rcparams_new, "new");
    lua_setfield(L, -2, "new");
    lua_setglobal(L, "RaycastParams");
}

// ===========================================================================
// Instance (minimal global: construction is unsupported by design)
// ===========================================================================

int instance_new(lua_State* L) {
    luaL_error(L, "Instance.new is not supported in this runtime; use Workspace:CreateChild(className, props) or node:CreateChild(...) instead");
    return 0;
}

void install_instance(lua_State* L) {
    lua_newtable(L);
    lua_pushcfunction(L, instance_new, "new");
    lua_setfield(L, -2, "new");
    lua_setglobal(L, "Instance");
}

// ===========================================================================
// Deterministic RNG: splitmix64 seeded per script instance
// ===========================================================================

uint64_t splitmix64_next(uint64_t& state) {
    state += 0x9E3779B97F4A7C15ULL;
    uint64_t z = state;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

uint64_t fnv1a64(const std::string& s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

uint64_t mix_seed(uint64_t x) {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

uint64_t compute_script_seed(const LuauSandbox* sb) {
    const std::string key = "crumblt.luau.rng|" +
                            (sb ? sb->host_ctx.script_id : std::string()) + "|" +
                            std::to_string(sb ? static_cast<unsigned long long>(sb->host_ctx.instance_generation) : 0ULL);
    return fnv1a64(key);
}

// Uniform double in [0, 1) from 53 random bits.
double rand_unit(uint64_t& state) {
    return static_cast<double>(splitmix64_next(state) >> 11) * (1.0 / 9007199254740992.0);
}

bool read_int64_arg(lua_State* L, int idx, int64_t& out) {
    if (!lua_isnumber(L, idx)) return false;
    const double v = lua_tonumber(L, idx);
    if (!finite_num(v) || std::floor(v) != v) return false;
    if (v < -9007199254740992.0 || v > 9007199254740992.0) return false;
    out = static_cast<int64_t>(v);
    return true;
}

struct Rand { uint64_t state; };

const TypeDef kRandomDef{"Random", "crumblt.mt.Random", "crumblt.m.Random", nullptr};

Rand* to_rand(lua_State* L, int idx) { return static_cast<Rand*>(get_ud(L, idx, kRandomDef)); }

void push_rand(lua_State* L, uint64_t state) {
    auto* out = static_cast<Rand*>(new_ud(L, kRandomDef, sizeof(Rand)));
    out->state = state;
}

int random_new(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    uint64_t state = 0;
    if (lua_isnoneornil(L, 1)) {
        state = sb ? splitmix64_next(sb->stdlib_rng_state) : mix_seed(0);
    } else {
        const double seed = luaL_checknumber(L, 1);
        if (!finite_num(seed)) { luaL_error(L, "Random.new: seed must be finite"); return 0; }
        uint64_t bits = 0;
        std::memcpy(&bits, &seed, sizeof(bits));
        state = mix_seed(bits);
    }
    push_rand(L, state);
    return 1;
}

int random_next_number(lua_State* L) {
    auto* r = to_rand(L, 1);
    if (!r) { luaL_error(L, "Random:NextNumber must be called on a Random object"); return 0; }
    const double lo = luaL_optnumber(L, 2, 0.0);
    const double hi = luaL_optnumber(L, 3, 1.0);
    if (!finite_num(lo) || !finite_num(hi)) { luaL_error(L, "Random:NextNumber: bounds must be finite"); return 0; }
    if (hi < lo) { luaL_error(L, "Random:NextNumber: max must be greater than or equal to min"); return 0; }
    const double u = rand_unit(r->state);
    lua_pushnumber(L, lo + (hi - lo) * u);
    return 1;
}

int random_next_integer(lua_State* L) {
    auto* r = to_rand(L, 1);
    if (!r) { luaL_error(L, "Random:NextInteger must be called on a Random object"); return 0; }
    int64_t lo = 0, hi = 0;
    if (!read_int64_arg(L, 2, lo) || !read_int64_arg(L, 3, hi)) {
        luaL_error(L, "Random:NextInteger expects integer min and max");
        return 0;
    }
    if (hi < lo) { luaL_error(L, "Random:NextInteger: max must be greater than or equal to min"); return 0; }
    const uint64_t span = static_cast<uint64_t>(hi - lo) + 1ULL;
    if (span == 0) { luaL_error(L, "Random:NextInteger: range too large"); return 0; }
    uint64_t value = 0;
    if (span > 1) {
        const uint64_t threshold = (0ULL - span) % span;
        uint64_t rv = splitmix64_next(r->state);
        while (rv < threshold) rv = splitmix64_next(r->state);
        value = rv % span;
    }
    lua_pushnumber(L, static_cast<double>(lo + static_cast<int64_t>(value)));
    return 1;
}

int random_next_unit_vector(lua_State* L) {
    auto* r = to_rand(L, 1);
    if (!r) { luaL_error(L, "Random:NextUnitVector must be called on a Random object"); return 0; }
    const double z = 2.0 * rand_unit(r->state) - 1.0;
    const double phi = 2.0 * kPi * rand_unit(r->state);
    const double rad = std::sqrt(std::max(0.0, 1.0 - z * z));
    push_v3(L, V3{rad * std::cos(phi), rad * std::sin(phi), z});
    return 1;
}

int random_clone(lua_State* L) {
    auto* r = to_rand(L, 1);
    if (!r) { luaL_error(L, "Random:Clone must be called on a Random object"); return 0; }
    push_rand(L, r->state);
    return 1;
}

int random_shuffle(lua_State* L) {
    auto* r = to_rand(L, 1);
    if (!r) { luaL_error(L, "Random:Shuffle must be called on a Random object"); return 0; }
    if (!lua_istable(L, 2)) { luaL_error(L, "Random:Shuffle expects a table"); return 0; }
    const int n = lua_objlen(L, 2);
    for (int i = n; i >= 2; --i) {
        const int j = static_cast<int>(splitmix64_next(r->state) % static_cast<uint64_t>(i)) + 1;
        if (j == i) continue;
        lua_rawgeti(L, 2, i);
        lua_rawgeti(L, 2, j);
        lua_rawseti(L, 2, i);
        lua_rawseti(L, 2, j);
    }
    lua_pushvalue(L, 2);
    return 1;
}

void install_random(lua_State* L, LuauSandbox* sb) {
    lua_newtable(L);
    register_type(L, kRandomDef);
    lua_pop(L, 1);

    push_methods(L, kRandomDef);
    method(L, "NextNumber", random_next_number);
    method(L, "NextInteger", random_next_integer);
    method(L, "NextUnitVector", random_next_unit_vector);
    method(L, "Clone", random_clone);
    method(L, "Shuffle", random_shuffle);
    lua_pop(L, 1);

    lua_newtable(L);
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, random_new, "new", 1);
    lua_setfield(L, -2, "new");
    lua_setglobal(L, "Random");
}

// math.random replacement backed by the per-script default generator.
int fn_math_random(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    if (!sb) { lua_pushnumber(L, 0.0); return 1; }
    const int n = lua_gettop(L);
    const double u = rand_unit(sb->stdlib_rng_state);
    if (n == 0) {
        lua_pushnumber(L, u);
        return 1;
    }
    if (n == 1) {
        const double m = luaL_checknumber(L, 1);
        if (!finite_num(m)) { luaL_error(L, "math.random: upper bound must be finite"); return 0; }
        const double hi = std::floor(m);
        if (!(hi >= 1.0)) { luaL_error(L, "math.random: interval is empty"); return 0; }
        const double r = 1.0 + std::floor(u * hi);
        lua_pushnumber(L, r > hi ? hi : r);
        return 1;
    }
    const double a = luaL_checknumber(L, 1);
    const double b = luaL_checknumber(L, 2);
    if (!finite_num(a) || !finite_num(b)) { luaL_error(L, "math.random: bounds must be finite"); return 0; }
    const double lo = std::floor(a);
    const double hi = std::floor(b);
    if (hi < lo) { luaL_error(L, "math.random: interval is empty"); return 0; }
    const double span = hi - lo + 1.0;
    const double r = lo + std::floor(u * span);
    lua_pushnumber(L, r > hi ? hi : r);
    return 1;
}

void install_math_random(lua_State* L, LuauSandbox* sb) {
    lua_getglobal(L, "math");
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return; }
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn_math_random, "random", 1);
    lua_setfield(L, -2, "random");
    lua_pushnil(L);
    lua_setfield(L, -2, "randomseed");
    lua_pop(L, 1);
}

// ===========================================================================
// Clock: time(), tick(), os.clock() -> HostContext::clock_seconds
// ===========================================================================

int fn_clock(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    lua_pushnumber(L, sb ? sb->host_ctx.clock_seconds : 0.0);
    return 1;
}

void bind_clock_fn(lua_State* L, LuauSandbox* sb, const char* name) {
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn_clock, name, 1);
    lua_setglobal(L, name);
}

void install_clock(lua_State* L, LuauSandbox* sb) {
    bind_clock_fn(L, sb, "time");
    bind_clock_fn(L, sb, "tick");
    // Fresh os table with only os.clock(); no wall clock, date, io or package.
    lua_newtable(L);
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn_clock, "clock", 1);
    lua_setfield(L, -2, "clock");
    lua_setglobal(L, "os");
}

// ===========================================================================
// JSON: JSONEncode / JSONDecode over crumblt::json::Value
// ===========================================================================

bool encode_value(lua_State* L, int idx, int depth, crumblt::json::Value& out, std::string& err);

bool encode_table(lua_State* L, int idx, int depth, crumblt::json::Value& out, std::string& err) {
    using JV = crumblt::json::Value;
    idx = lua_absindex(L, idx);
    int total = 0;
    int int_keys = 0;
    int max_key = 0;
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
        ++total;
        if (total > 131072) { lua_pop(L, 2); err = "table has too many entries"; return false; }
        if (lua_type(L, -2) == LUA_TNUMBER) {
            const double kv = lua_tonumber(L, -2);
            if (finite_num(kv) && std::floor(kv) == kv && kv >= 1.0 && kv <= 2147483647.0) {
                ++int_keys;
                const int ki = static_cast<int>(kv);
                if (ki > max_key) max_key = ki;
            }
        }
        lua_pop(L, 1);
    }
    const bool is_array = (total == 0) || (int_keys == total && max_key == total);
    if (is_array) {
        out = JV::make_array();
        for (int i = 1; i <= total; ++i) {
            lua_rawgeti(L, idx, i);
            JV child;
            const bool ok = encode_value(L, -1, depth + 1, child, err);
            lua_pop(L, 1);
            if (!ok) return false;
            out.push_back(std::move(child));
        }
        return true;
    }
    out = JV::make_object();
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
        if (lua_type(L, -2) != LUA_TSTRING) {
            lua_pop(L, 2);
            err = "object keys must be strings (table is neither a 1..n array nor a string-keyed object)";
            return false;
        }
        size_t klen = 0;
        const char* kstr = lua_tolstring(L, -2, &klen);
        const std::string key(kstr ? kstr : "", kstr ? klen : 0);
        JV child;
        const bool ok = encode_value(L, -1, depth + 1, child, err);
        if (!ok) { lua_pop(L, 2); return false; }
        out[key] = std::move(child);
        lua_pop(L, 1);
    }
    return true;
}

bool encode_value(lua_State* L, int idx, int depth, crumblt::json::Value& out, std::string& err) {
    using JV = crumblt::json::Value;
    idx = lua_absindex(L, idx);
    switch (lua_type(L, idx)) {
        case LUA_TNIL:
            out = JV();
            return true;
        case LUA_TBOOLEAN:
            out = JV::make_bool(lua_toboolean(L, idx) != 0);
            return true;
        case LUA_TNUMBER: {
            const double v = lua_tonumber(L, idx);
            if (!finite_num(v)) { err = "cannot encode non-finite number (NaN or infinity)"; return false; }
            out = JV::make_number(v);
            return true;
        }
        case LUA_TSTRING: {
            size_t len = 0;
            const char* s = lua_tolstring(L, idx, &len);
            out = JV::make_string(std::string(s ? s : "", s ? len : 0));
            return true;
        }
        case LUA_TTABLE: {
            if (depth >= kMaxJsonDepth) { err = "maximum nesting depth exceeded (32)"; return false; }
            return encode_table(L, idx, depth, out, err);
        }
        default:
            err = "cannot encode functions, userdata, vectors or threads";
            return false;
    }
}

int fn_json_encode(lua_State* L) {
    if (lua_gettop(L) < 1) {
        luaL_error(L, "ERR_SERIALIZE JSONEncode expects a value");
        return 0;
    }
    std::string err;
    std::string text;
    bool ok = false;
    try {
        crumblt::json::Value out;
        ok = encode_value(L, 1, 0, out, err);
        if (ok) {
            text = out.dump(0);
            if (text.size() > kMaxJsonBytes) {
                ok = false;
                err = "encoded JSON exceeds 65536 bytes";
            }
        }
    } catch (const std::exception& e) {
        ok = false;
        err = std::string("encode failed: ") + e.what();
    } catch (...) {
        ok = false;
        err = "encode failed";
    }
    if (!ok) {
        luaL_error(L, "ERR_SERIALIZE %s", err.c_str());
        return 0;
    }
    lua_pushlstring(L, text.data(), text.size());
    return 1;
}

bool json_value_depth_ok(const crumblt::json::Value& v, int depth) {
    if (v.is_array() || v.is_object()) {
        // Containers may sit at depths 0..31 (32 nested tables max), matching
        // the encoder limit exactly.
        if (depth >= kMaxJsonDepth) return false;
        if (v.is_array()) {
            for (const auto& c : v.as_array()) {
                if (!json_value_depth_ok(c, depth + 1)) return false;
            }
        } else {
            for (const auto& kv : v.as_object()) {
                if (!json_value_depth_ok(kv.second, depth + 1)) return false;
            }
        }
    }
    return true;
}

} // namespace

bool encode_lua_json(lua_State* L, int idx, std::string& out, std::string& err, size_t max_bytes) {
    out.clear();
    try {
        crumblt::json::Value v;
        if (!encode_value(L, idx, 0, v, err)) return false;
        out = v.dump(0);
        if (out.size() > max_bytes) {
            err = "encoded JSON exceeds " + std::to_string(max_bytes) + " bytes";
            out.clear();
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        err = std::string("encode failed: ") + e.what();
    } catch (...) {
        err = "encode failed";
    }
    out.clear();
    return false;
}

void push_json_value(lua_State* L, const crumblt::json::Value& v) {
    using JV = crumblt::json::Value;
    switch (v.type()) {
        case JV::Type::Null:
            lua_pushnil(L);
            return;
        case JV::Type::Bool:
            lua_pushboolean(L, v.as_bool() ? 1 : 0);
            return;
        case JV::Type::Number:
            lua_pushnumber(L, v.as_number());
            return;
        case JV::Type::String: {
            const std::string& s = v.as_string();
            lua_pushlstring(L, s.data(), s.size());
            return;
        }
        case JV::Type::Array: {
            lua_newtable(L);
            const int t = lua_gettop(L);
            int i = 1;
            for (const auto& c : v.as_array()) {
                push_json_value(L, c);
                lua_rawseti(L, t, i++);
            }
            return;
        }
        case JV::Type::Object: {
            lua_newtable(L);
            const int t = lua_gettop(L);
            for (const auto& kv : v.as_object()) {
                if (kv.second.is_null()) continue; // null -> nil (omitted in tables)
                push_json_value(L, kv.second);
                lua_setfield(L, t, kv.first.c_str());
            }
            return;
        }
    }
    lua_pushnil(L);
}

namespace {

int fn_json_decode(lua_State* L) {
    std::string err;
    crumblt::json::Value parsed;
    bool ok = false;
    try {
        if (lua_type(L, 1) != LUA_TSTRING) {
            err = "JSONDecode expects a string";
        } else {
            size_t len = 0;
            const char* data = lua_tolstring(L, 1, &len);
            if (len > kMaxJsonBytes) {
                err = "input exceeds 65536 bytes";
            } else {
                const std::string text(data ? data : "", len);
                std::string perr;
                ok = crumblt::json::Value::parse(text, parsed, perr);
                if (!ok) {
                    err = perr.empty() ? std::string("parse error") : perr;
                } else if (!json_value_depth_ok(parsed, 0)) {
                    ok = false;
                    err = "maximum nesting depth exceeded (32)";
                }
            }
        }
    } catch (const std::exception& e) {
        ok = false;
        err = std::string("decode failed: ") + e.what();
    } catch (...) {
        ok = false;
        err = "decode failed";
    }
    if (!ok) {
        luaL_error(L, "ERR_SERIALIZE %s", err.c_str());
        return 0;
    }
    push_json_value(L, parsed);
    return 1;
}

void install_json(lua_State* L) {
    lua_pushcfunction(L, fn_json_encode, "JSONEncode");
    lua_setglobal(L, "JSONEncode");
    lua_pushcfunction(L, fn_json_decode, "JSONDecode");
    lua_setglobal(L, "JSONDecode");
}

// ===========================================================================
// Task scheduler: task.wait / task.spawn / task.delay / task.defer
// ===========================================================================
//
// State lives in the Lua registry under "__crumblt_sched":
//   { list = { entry... }, epoch = <int>, next_id = <int> }
// entry = { co=thread, wake=<clock>, start=<clock>, ready=<epoch+1>,
//           started=0|1, nargs=<int>, id=<int>, label=<string> }
// A managed coroutine is marked with lua_setthreaddata(co, sb); the main
// thread and script-created coroutines keep threaddata == nullptr.

bool push_sched(lua_State* L) {
    lua_getfield(L, LUA_REGISTRYINDEX, kSchedRegistryKey);
    if (!lua_istable(L, -1)) { lua_pop(L, 1); return false; }
    return true;
}

// Pushes the scheduler table, creating it on first use.
void ensure_sched(lua_State* L) {
    lua_getfield(L, LUA_REGISTRYINDEX, kSchedRegistryKey);
    if (lua_istable(L, -1)) return;
    lua_pop(L, 1);
    lua_newtable(L);
    lua_newtable(L);
    lua_setfield(L, -2, "list");
    lua_pushinteger(L, 0);
    lua_setfield(L, -2, "epoch");
    lua_pushinteger(L, 1);
    lua_setfield(L, -2, "next_id");
    lua_pushvalue(L, -1);
    lua_setfield(L, LUA_REGISTRYINDEX, kSchedRegistryKey);
}

int sched_list_count(lua_State* L) {
    if (!push_sched(L)) return 0;
    lua_getfield(L, -1, "list");
    const int n = lua_istable(L, -1) ? lua_objlen(L, -1) : 0;
    lua_pop(L, 2);
    return n;
}

int sched_current_epoch(lua_State* L) {
    if (!push_sched(L)) return 0;
    lua_getfield(L, -1, "epoch");
    const int e = lua_tointeger(L, -1);
    lua_pop(L, 2);
    return e;
}

// Removes list[idx] with swap-remove. The list table sits at absolute index
// list on L's stack.
void sched_remove_at(lua_State* L, int list, int idx) {
    const int len = lua_objlen(L, list);
    if (idx < 1 || idx > len) return;
    if (idx != len) {
        lua_rawgeti(L, list, len);
        lua_rawseti(L, list, idx);
    }
    lua_pushnil(L);
    lua_rawseti(L, list, len);
}

// Appends an entry for the thread at the top of L's stack. The thread stays
// on top afterwards (the caller pops it). Returns the new entry id.
int sched_add(lua_State* L, int nargs, double wake, int ready, const char* label) {
    const int co_idx = lua_gettop(L);
    ensure_sched(L);
    const int sched = lua_gettop(L);
    lua_getfield(L, sched, "list");
    const int list = lua_gettop(L);
    lua_getfield(L, sched, "next_id");
    int id = lua_tointeger(L, -1);
    lua_pop(L, 1);
    if (id < 1) id = 1;
    lua_pushinteger(L, id + 1);
    lua_setfield(L, sched, "next_id");

    lua_newtable(L);
    const int entry = lua_gettop(L);
    lua_pushvalue(L, co_idx);
    lua_setfield(L, entry, "co");
    lua_pushnumber(L, wake);
    lua_setfield(L, entry, "wake");
    lua_pushnumber(L, wake);
    lua_setfield(L, entry, "start");
    lua_pushinteger(L, ready);
    lua_setfield(L, entry, "ready");
    lua_pushinteger(L, 0);
    lua_setfield(L, entry, "started");
    lua_pushinteger(L, nargs);
    lua_setfield(L, entry, "nargs");
    lua_pushinteger(L, id);
    lua_setfield(L, entry, "id");
    lua_pushstring(L, label ? label : "task");
    lua_setfield(L, entry, "label");

    const int len = lua_objlen(L, list);
    lua_rawseti(L, list, len + 1); // pops entry
    lua_pop(L, 2); // list, sched
    return id;
}

enum class ResumeResult { Finished, Yielded, Errored };

// Resumes list[idx]. On LUA_YIELD the entry stays in the list with updated
// wake/start/ready; on completion or error it is removed. Net stack effect
// on L is zero.
ResumeResult resume_entry(lua_State* L, LuauSandbox* sb, int list, int idx, int current_epoch, double now) {
    lua_rawgeti(L, list, idx);
    const int entry = lua_gettop(L);

    auto label_of = [&]() -> std::string {
        lua_getfield(L, entry, "label");
        const char* lp = lua_tostring(L, -1);
        std::string out = lp ? lp : std::string("task");
        lua_pop(L, 1);
        return out;
    };

    lua_getfield(L, entry, "co");
    lua_State* co = lua_tothread(L, -1);
    lua_pop(L, 1);
    if (!co) {
        sched_remove_at(L, list, idx);
        lua_pop(L, 1);
        return ResumeResult::Finished;
    }

    lua_getfield(L, entry, "started");
    const bool started = lua_tointeger(L, -1) != 0;
    lua_pop(L, 1);

    int nargs = 0;
    if (!started) {
        lua_getfield(L, entry, "nargs");
        nargs = lua_tointeger(L, -1);
        lua_pop(L, 1);
        if (nargs < 0) nargs = 0;
        if (!lua_checkstack(co, nargs + 8)) {
            sched_remove_at(L, list, idx);
            const std::string full = label_of() + ": coroutine stack overflow";
            sb->last_error = full;
            emit_sandbox_output(sb, 2, full);
            lua_pop(L, 1);
            return ResumeResult::Errored;
        }
    } else {
        lua_getfield(L, entry, "wait_mode");
        const int wait_mode = static_cast<int>(lua_tointeger(L, -1));
        lua_pop(L, 1);
        if (wait_mode == 1) {
            // Signal wait (Signal:Wait / WaitForChild): resume with the values
            // delivered by scheduler_wake_entry (pending_args) instead of the
            // elapsed task.wait time; no delivered values -> single nil.
            lua_getfield(L, entry, "id");
            const int entry_id = static_cast<int>(lua_tointeger(L, -1));
            lua_pop(L, 1);
            if (sb) sb->remove_signal_waiter(entry_id);
            lua_getfield(L, entry, "pending_args");
            const int pa = lua_istable(L, -1) ? lua_gettop(L) : 0;
            int n = 0;
            if (pa) {
                lua_getfield(L, pa, "n");
                n = static_cast<int>(lua_tointeger(L, -1));
                lua_pop(L, 1);
            }
            if (n < 0) n = 0;
            if (n > 64) n = 64;
            if (n > 0) {
                if (!lua_checkstack(co, n + 8)) {
                    lua_settop(L, entry);
                    sched_remove_at(L, list, idx);
                    const std::string full = label_of() + ": coroutine stack overflow";
                    sb->last_error = full;
                    emit_sandbox_output(sb, 2, full);
                    lua_pop(L, 1);
                    return ResumeResult::Errored;
                }
                for (int i = 1; i <= n; ++i) {
                    if (pa) lua_rawgeti(L, pa, i); else lua_pushnil(L);
                    lua_xmove(L, co, 1);
                }
                nargs = n;
            } else {
                if (!lua_checkstack(co, 8)) {
                    lua_settop(L, entry);
                    sched_remove_at(L, list, idx);
                    const std::string full = label_of() + ": coroutine stack overflow";
                    sb->last_error = full;
                    emit_sandbox_output(sb, 2, full);
                    lua_pop(L, 1);
                    return ResumeResult::Errored;
                }
                lua_pushnil(co);
                nargs = 1;
            }
            lua_settop(L, entry); // drop the pending_args value/table if pushed
            lua_pushnil(L);
            lua_setfield(L, entry, "pending_args");
            lua_pushinteger(L, 0);
            lua_setfield(L, entry, "wait_mode");
        } else {
            if (!lua_checkstack(co, 8)) {
                sched_remove_at(L, list, idx);
                const std::string full = label_of() + ": coroutine stack overflow";
                sb->last_error = full;
                emit_sandbox_output(sb, 2, full);
                lua_pop(L, 1);
                return ResumeResult::Errored;
            }
            lua_getfield(L, entry, "start");
            const double start = lua_tonumber(L, -1);
            lua_pop(L, 1);
            const double elapsed = now - start;
            lua_pushnumber(co, elapsed > 0.0 ? elapsed : 0.0);
            nargs = 1;
        }
    }

    const int status = lua_resume(co, L, nargs);

    if (status == LUA_OK) {
        lua_settop(co, 0);
        sched_remove_at(L, list, idx);
        lua_pop(L, 1);
        return ResumeResult::Finished;
    }
    if (status == LUA_YIELD) {
        double delay = 0.0;
        bool signal_wait = false;
        double timeout = 1e30;
        if (lua_gettop(co) > 0) {
            if (lua_istable(co, -1)) {
                lua_getfield(co, -1, "__signal_wait");
                signal_wait = lua_toboolean(co, -1) != 0;
                lua_pop(co, 1);
                if (signal_wait) {
                    lua_getfield(co, -1, "timeout");
                    if (lua_isnumber(co, -1)) {
                        const double tv = lua_tonumber(co, -1);
                        if (finite_num(tv)) timeout = tv;
                    }
                    lua_pop(co, 1);
                }
            }
            if (!signal_wait && lua_isnumber(co, -1)) {
                const double d = lua_tonumber(co, -1);
                if (finite_num(d) && d > 0.0) delay = d;
            }
        }
        lua_settop(co, 0);
        double wake_at = now + delay;
        int wait_mode = 0;
        if (signal_wait) {
            if (timeout < 0.0) timeout = 0.0;
            wake_at = now + timeout;
            wait_mode = 1;
        }
        lua_pushnumber(L, wake_at);
        lua_setfield(L, entry, "wake");
        lua_pushnumber(L, now);
        lua_setfield(L, entry, "start");
        lua_pushinteger(L, current_epoch + 1);
        lua_setfield(L, entry, "ready");
        lua_pushinteger(L, 1);
        lua_setfield(L, entry, "started");
        lua_pushinteger(L, wait_mode);
        lua_setfield(L, entry, "wait_mode");
        lua_pop(L, 1);
        return ResumeResult::Yielded;
    }

    // Error status (LUA_ERRRUN / LUA_ERRMEM / LUA_BREAK / ...).
    std::string msg;
    if (status == LUA_BREAK) {
        msg = "coroutine interrupted";
    } else if (lua_gettop(co) > 0) {
        const char* s = lua_tostring(co, -1);
        if (s) {
            msg = s;
        } else {
            msg = "error object of type ";
            msg += lua_typename(co, lua_type(co, -1));
        }
    } else {
        msg = "unknown Luau error";
    }
    lua_settop(co, 0);
    sched_remove_at(L, list, idx);
    const std::string full = label_of() + ": " + msg;
    sb->last_error = full;
    emit_sandbox_output(sb, 2, full);
    lua_pop(L, 1);
    return ResumeResult::Errored;
}

// ---- task.wait ------------------------------------------------------------

int fn_task_wait(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    if (!sb) { luaL_error(L, "task.wait: scheduler is not available"); return 0; }
    if (lua_getthreaddata(L) != sb) {
        luaL_error(L, "task.wait can only be called from a script coroutine");
        return 0;
    }
    if (!lua_isyieldable(L)) {
        luaL_error(L, "task.wait cannot yield here (called across a C-call boundary)");
        return 0;
    }
    double delay = luaL_optnumber(L, 1, 0.0);
    if (!finite_num(delay)) { luaL_error(L, "task.wait: duration must be finite"); return 0; }
    if (delay < 0.0) delay = 0.0;
    lua_pushnumber(L, delay);
    return lua_yield(L, 1);
}

// ---- task.spawn / task.delay / task.defer ---------------------------------

// Moves (fn, ...) from the calling stack into a fresh managed thread co.
// co is left at the top of L's stack. first_arg is the stack slot holding fn.
// Returns false only if a luaL_error was raised (never returns in practice).
bool spawn_new_thread(lua_State* L, LuauSandbox* sb, int first_arg, const char* api_name,
                      lua_State*& out_co, int& out_nargs) {
    const int n = lua_gettop(L);
    if (n < first_arg || !lua_isfunction(L, first_arg)) {
        luaL_error(L, "%s expects a function as its first argument", api_name);
        return false;
    }
    const int nargs = n - first_arg;
    if (nargs > 64) { luaL_error(L, "%s: too many arguments", api_name); return false; }
    lua_State* co = lua_newthread(L);
    lua_setthreaddata(co, sb);
    if (!lua_checkstack(co, nargs + 8)) {
        lua_pop(L, 1); // pop the new thread
        luaL_error(L, "%s: coroutine stack overflow", api_name);
        return false;
    }
    for (int i = first_arg; i <= n; ++i) {
        lua_pushvalue(L, i);
        lua_xmove(L, co, 1);
    }
    out_co = co;
    out_nargs = nargs;
    return true;
}

int fn_task_spawn(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    if (!sb) { luaL_error(L, "task.spawn: scheduler is not available"); return 0; }
    if (sched_list_count(L) >= sched_limit_for(sb)) {
        luaL_error(L, "ERR_LIMIT_SPAWN task scheduler limit reached (%d suspended or scheduled coroutines)", sched_limit_for(sb));
        return 0;
    }
    lua_State* co = nullptr;
    int nargs = 0;
    if (!spawn_new_thread(L, sb, 1, "task.spawn", co, nargs)) return 0;
    (void)co;
    const int co_idx = lua_gettop(L); // thread left here by spawn_new_thread
    const double now = sb->host_ctx.clock_seconds;
    const int epoch = sched_current_epoch(L);
    const int id = sched_add(L, nargs, now, epoch + 1, "task.spawn");
    // Run immediately until the first yield or return.
    try {
        if (push_sched(L)) {
            const int sched = lua_gettop(L);
            lua_getfield(L, sched, "list");
            const int list = lua_gettop(L);
            const int len = lua_objlen(L, list);
            int found = 0;
            for (int i = 1; i <= len; ++i) {
                lua_rawgeti(L, list, i);
                lua_getfield(L, -1, "id");
                const int eid = lua_tointeger(L, -1);
                lua_pop(L, 2);
                if (eid == id) { found = i; break; }
            }
            if (found > 0) {
                // First yield records ready = epoch + 1, so the coroutine is
                // not picked again during the current pump pass.
                resume_entry(L, sb, list, found, epoch, now);
            }
            lua_settop(L, co_idx);
        }
    } catch (const std::exception& e) {
        lua_settop(L, co_idx);
        sb->last_error = std::string("task.spawn: ") + e.what();
    } catch (...) {
        lua_settop(L, co_idx);
        sb->last_error = "task.spawn: unknown Luau exception";
    }
    lua_pop(L, 1); // pop the thread pushed by spawn_new_thread
    return 0;
}

// Shared body of task.delay(seconds, fn, ...) and task.defer(fn, ...).
// first_arg is the stack slot of fn (2 for delay, 1 for defer).
int schedule_deferred(lua_State* L, LuauSandbox* sb, int first_arg, double delay, const char* api_name) {
    if (!finite_num(delay)) { luaL_error(L, "%s: duration must be finite", api_name); return 0; }
    if (delay < 0.0) delay = 0.0;
    if (sched_list_count(L) >= sched_limit_for(sb)) {
        luaL_error(L, "ERR_LIMIT_SPAWN task scheduler limit reached (%d suspended or scheduled coroutines)", sched_limit_for(sb));
        return 0;
    }
    lua_State* co = nullptr;
    int nargs = 0;
    if (!spawn_new_thread(L, sb, first_arg, api_name, co, nargs)) return 0;
    (void)co;
    const double now = sb->host_ctx.clock_seconds;
    const int epoch = sched_current_epoch(L);
    sched_add(L, nargs, now + delay, epoch + 1, api_name);
    lua_pop(L, 1); // thread
    return 0;
}

int fn_task_delay(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    if (!sb) { luaL_error(L, "task.delay: scheduler is not available"); return 0; }
    const double delay = luaL_checknumber(L, 1);
    return schedule_deferred(L, sb, 2, delay, "task.delay");
}

int fn_task_defer(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    if (!sb) { luaL_error(L, "task.defer: scheduler is not available"); return 0; }
    // task.defer(fn, ...) runs at the next pump: equivalent to task.delay(0, fn, ...).
    return schedule_deferred(L, sb, 1, 0.0, "task.defer");
}

} // namespace

// ---- public scheduler / tween helpers (M1 stage 2) ------------------------

int scheduler_current_entry(lua_State* L) {
    if (!L) return 0;
    const int base = lua_gettop(L);
    int result = 0;
    if (!push_sched(L)) return 0;
    lua_getfield(L, -1, "list");
    if (lua_istable(L, -1)) {
        const int list = lua_gettop(L);
        const int len = lua_objlen(L, list);
        for (int i = 1; i <= len; ++i) {
            lua_rawgeti(L, list, i);
            lua_getfield(L, -1, "co");
            lua_State* co = lua_tothread(L, -1);
            lua_pop(L, 1);
            if (co == L) {
                lua_getfield(L, -1, "id");
                result = static_cast<int>(lua_tointeger(L, -1));
            }
            lua_pop(L, 1);
            if (result != 0) break;
        }
    }
    lua_settop(L, base);
    return result;
}

bool scheduler_wake_entry(lua_State* L, int entry_id, int first_arg, int nargs) {
    if (!L || entry_id <= 0) return false;
    if (nargs < 0) nargs = 0;
    if (nargs > 64) nargs = 64;
    const int base = lua_gettop(L);
    bool found = false;
    if (!push_sched(L)) return false;
    lua_getfield(L, -1, "list");
    if (lua_istable(L, -1)) {
        const int list = lua_gettop(L);
        const int len = lua_objlen(L, list);
        for (int i = 1; i <= len; ++i) {
            lua_rawgeti(L, list, i);
            lua_getfield(L, -1, "id");
            const int id = static_cast<int>(lua_tointeger(L, -1));
            lua_pop(L, 1);
            if (id != entry_id) { lua_pop(L, 1); continue; }
            const int entry = lua_gettop(L);
            lua_newtable(L);
            const int pa = lua_gettop(L);
            for (int k = 0; k < nargs; ++k) {
                const int src = first_arg + k;
                if (src >= 1 && src <= base) lua_pushvalue(L, src); else lua_pushnil(L);
                lua_rawseti(L, pa, k + 1);
            }
            lua_pushinteger(L, nargs);
            lua_setfield(L, pa, "n");
            lua_pushvalue(L, pa);
            lua_setfield(L, entry, "pending_args");
            lua_pushnumber(L, -1e300);
            lua_setfield(L, entry, "wake");
            lua_pushinteger(L, static_cast<lua_Integer>(-1000000000));
            lua_setfield(L, entry, "ready");
            lua_pushinteger(L, 1);
            lua_setfield(L, entry, "wait_mode");
            found = true;
            break;
        }
    }
    lua_settop(L, base);
    return found;
}

bool read_tween_info(lua_State* L, int idx, TweenInfoValues& out) {
    const TweenInf* t = to_ti(L, idx);
    if (!t) return false;
    out.time = t->time;
    out.delay = t->delay;
    out.easing_style = t->easing_style;
    out.easing_direction = t->easing_direction;
    out.repeat_count = t->repeat_count;
    out.reverses = t->reverses;
    return true;
}

static double tween_bounce_out(double x) {
    const double n1 = 7.5625;
    const double d1 = 2.75;
    if (x < 1.0 / d1) return n1 * x * x;
    if (x < 2.0 / d1) { x -= 1.5 / d1; return n1 * x * x + 0.75; }
    if (x < 2.5 / d1) { x -= 2.25 / d1; return n1 * x * x + 0.9375; }
    x -= 2.625 / d1;
    return n1 * x * x + 0.984375;
}

double tween_ease(int style, int direction, double alpha) {
    if (!(alpha > 0.0)) return 0.0; // also catches NaN
    if (alpha >= 1.0) return 1.0;
    constexpr double pi = 3.14159265358979323846;
    if (style < 0 || style > 10) style = 0;
    if (direction < 0 || direction > 2) direction = 1;
    const double t = alpha;
    auto in_of = [&](double x) -> double {
        switch (style) {
            case 0: return x;
            case 1: return 1.0 - std::cos(x * pi * 0.5);
            case 2: { const double c1 = 1.70158; const double c3 = c1 + 1.0; return c3 * x * x * x - c1 * x * x; }
            case 3: return x * x;
            case 4: return x * x * x * x;
            case 5: return x * x * x * x * x;
            case 6: return 1.0 - tween_bounce_out(1.0 - x);
            case 7: {
                if (x <= 0.0) return 0.0;
                const double c4 = (2.0 * pi) / 3.0;
                return -std::pow(2.0, 10.0 * x - 10.0) * std::sin((x * 10.0 - 10.75) * c4);
            }
            case 8: return x <= 0.0 ? 0.0 : std::pow(2.0, 10.0 * x - 10.0);
            case 9: return 1.0 - std::sqrt(std::max(0.0, 1.0 - x * x));
            default: return x * x * x;
        }
    };
    auto out_of = [&](double x) -> double {
        switch (style) {
            case 0: return x;
            case 6: return tween_bounce_out(x);
            case 7: {
                if (x >= 1.0) return 1.0;
                const double c4 = (2.0 * pi) / 3.0;
                return std::pow(2.0, -10.0 * x) * std::sin((x * 10.0 - 0.75) * c4) + 1.0;
            }
            case 8: return x >= 1.0 ? 1.0 : 1.0 - std::pow(2.0, -10.0 * x);
            default: return 1.0 - in_of(1.0 - x);
        }
    };
    if (direction == 0) return in_of(t);
    if (direction == 1) return out_of(t);
    if (style == 2) {
        const double c2 = 1.70158 * 1.525;
        if (t < 0.5) { const double u = 2.0 * t; return (u * u * ((c2 + 1.0) * u - c2)) / 2.0; }
        const double u = 2.0 * t - 2.0;
        return (u * u * ((c2 + 1.0) * u + c2) + 2.0) / 2.0;
    }
    if (style == 6) return t < 0.5 ? (1.0 - tween_bounce_out(1.0 - 2.0 * t)) / 2.0 : (1.0 + tween_bounce_out(2.0 * t - 1.0)) / 2.0;
    if (style == 7) {
        const double c5 = (2.0 * pi) / 4.5;
        if (t < 0.5) return -(std::pow(2.0, 20.0 * t - 10.0) * std::sin((20.0 * t - 11.125) * c5)) / 2.0;
        return (std::pow(2.0, -20.0 * t + 10.0) * std::sin((20.0 * t - 11.125) * c5)) / 2.0 + 1.0;
    }
    return t < 0.5 ? in_of(2.0 * t) / 2.0 : 1.0 - in_of(2.0 - 2.0 * t) / 2.0;
}

// ---- public scheduler API --------------------------------------------------

bool pump_task_scheduler(lua_State* L, LuauSandbox* sb) {
    if (!L || !sb) return true;
    LuauSandbox::HostEntryGuard entry_guard(sb);
    bool ok = true;
    const int base = lua_gettop(L);
    try {
        if (!push_sched(L)) return true;
        const int sched = lua_gettop(L);
        lua_getfield(L, sched, "epoch");
        int epoch = lua_tointeger(L, -1) + 1;
        lua_pop(L, 1);
        lua_pushinteger(L, epoch);
        lua_setfield(L, sched, "epoch");

        lua_getfield(L, sched, "list");
        const int list = lua_gettop(L);
        const double now = sb->host_ctx.clock_seconds;
        int resumes = 0;
        int guard = 0;
        while (resumes < kMaxResumesPerPump) {
            if (++guard > 8192) break;
            // Pick the due, ready entry with the smallest wake time (ties: id).
            const int len = lua_objlen(L, list);
            int best = 0;
            double best_wake = 0.0;
            int best_id = 0;
            for (int i = 1; i <= len; ++i) {
                lua_rawgeti(L, list, i);
                const int entry = lua_gettop(L);
                lua_getfield(L, entry, "ready");
                const int ready = lua_tointeger(L, -1);
                lua_pop(L, 1);
                double wake = 0.0;
                int id = 0;
                if (ready <= epoch) {
                    lua_getfield(L, entry, "wake");
                    wake = lua_tonumber(L, -1);
                    lua_pop(L, 1);
                    lua_getfield(L, entry, "id");
                    id = lua_tointeger(L, -1);
                    lua_pop(L, 1);
                }
                lua_pop(L, 1); // entry
                if (ready > epoch) continue;
                if (!finite_num(wake) || wake > now) continue;
                if (best == 0 || wake < best_wake || (wake == best_wake && id < best_id)) {
                    best = i;
                    best_wake = wake;
                    best_id = id;
                }
            }
            if (best == 0) break;
            const ResumeResult res = resume_entry(L, sb, list, best, epoch, now);
            ++resumes;
            if (res == ResumeResult::Errored) ok = false;
        }
        lua_settop(L, base);
    } catch (const std::exception& e) {
        try { lua_settop(L, base); } catch (...) {}
        sb->last_error = std::string("task scheduler: ") + e.what();
        ok = false;
    } catch (...) {
        try { lua_settop(L, base); } catch (...) {}
        sb->last_error = "task scheduler: unknown Luau exception";
        ok = false;
    }
    return ok;
}

bool run_script_callback(LuauSandbox* sb, const char* name, double arg, bool has_arg, const char* label) {
    if (!sb) return false;
    LuauSandbox::HostEntryGuard entry_guard(sb);
    lua_State* L = sb->L;
    const char* lbl = label ? label : (name ? name : "callback");
    if (!L) { sb->last_error = "no Luau state"; return false; }
    const int base = lua_gettop(L);
    bool ok = true;
    try {
        lua_getglobal(L, name);
        if (!lua_isfunction(L, -1)) {
            lua_pop(L, 1);
            sb->last_error = std::string(lbl) + ": missing export";
            (void)pump_task_scheduler(L, sb);
            return false;
        }
        if (sched_list_count(L) >= sched_limit_for(sb)) {
            lua_settop(L, base);
            sb->last_error = std::string(lbl) + ": ERR_LIMIT_SPAWN task scheduler limit reached (" + std::to_string(sched_limit_for(sb)) + " suspended or scheduled coroutines)";
            emit_sandbox_output(sb, 2, sb->last_error);
            (void)pump_task_scheduler(L, sb);
            return false;
        }
        // Stack: [fn]. Move fn into a fresh managed coroutine.
        lua_State* co = lua_newthread(L);
        lua_setthreaddata(co, sb);
        if (!lua_checkstack(co, 8)) {
            lua_settop(L, base);
            sb->last_error = std::string(lbl) + ": coroutine stack overflow";
            emit_sandbox_output(sb, 2, sb->last_error);
            (void)pump_task_scheduler(L, sb);
            return false;
        }
        lua_pushvalue(L, -2); // copy fn
        lua_xmove(L, co, 1);
        if (has_arg) lua_pushnumber(co, arg);
        const int nargs = has_arg ? 1 : 0;
        const int epoch = sched_current_epoch(L);
        const double now = sb->host_ctx.clock_seconds;
        const int id = sched_add(L, nargs, now, epoch + 1, lbl);
        lua_settop(L, base);

        // Resume the new entry now (located by id).
        ResumeResult res = ResumeResult::Finished;
        if (push_sched(L)) {
            const int sched = lua_gettop(L);
            lua_getfield(L, sched, "list");
            const int list = lua_gettop(L);
            const int len = lua_objlen(L, list);
            int found = 0;
            for (int i = 1; i <= len; ++i) {
                lua_rawgeti(L, list, i);
                lua_getfield(L, -1, "id");
                const int eid = lua_tointeger(L, -1);
                lua_pop(L, 2);
                if (eid == id) { found = i; break; }
            }
            if (found > 0) {
                try {
                    res = resume_entry(L, sb, list, found, epoch, now);
                } catch (const std::exception& e) {
                    lua_settop(L, base);
                    sb->last_error = std::string(lbl) + ": " + e.what();
                    emit_sandbox_output(sb, 2, sb->last_error);
                    ok = false;
                    res = ResumeResult::Errored;
                } catch (...) {
                    lua_settop(L, base);
                    sb->last_error = std::string(lbl) + ": unknown Luau exception";
                    emit_sandbox_output(sb, 2, sb->last_error);
                    ok = false;
                    res = ResumeResult::Errored;
                }
            }
            lua_settop(L, base);
        }
        if (res == ResumeResult::Errored) ok = false;
    } catch (const std::exception& e) {
        try { lua_settop(L, base); } catch (...) {}
        sb->last_error = std::string(lbl) + ": " + e.what();
        emit_sandbox_output(sb, 2, sb->last_error);
        ok = false;
    } catch (...) {
        try { lua_settop(L, base); } catch (...) {}
        sb->last_error = std::string(lbl) + ": unknown Luau exception";
        emit_sandbox_output(sb, 2, sb->last_error);
        ok = false;
    }

    // Pump due coroutines after the callback. Keep the callback's own error
    // when it already failed; a pump failure is only reported when the
    // callback itself succeeded.
    const std::string saved_error = sb->last_error;
    const bool pumped = pump_task_scheduler(L, sb);
    if (ok) {
        if (!pumped) ok = false;
    } else {
        sb->last_error = saved_error;
    }
    return ok;
}

bool run_json_callback(LuauSandbox* sb, const char* name, int ref, const std::string& json_arg,
                       bool has_arg, const char* label) {
    if (!sb) return false;
    LuauSandbox::HostEntryGuard entry_guard(sb);
    lua_State* L = sb->L;
    const char* lbl = label ? label : (name ? name : "callback");
    if (!L) { sb->last_error = std::string(lbl) + ": no Luau state"; return false; }
    const int base = lua_gettop(L);
    bool ok = true;
    try {
        if (ref != 0) {
            lua_getref(L, ref);
            if (!lua_isfunction(L, -1)) {
                lua_pop(L, 1);
                sb->last_error = std::string(lbl) + ": invalid callback";
                (void)pump_task_scheduler(L, sb);
                return false;
            }
        } else if (name) {
            lua_getglobal(L, name);
            if (!lua_isfunction(L, -1)) {
                lua_pop(L, 1);
                sb->last_error = std::string(lbl) + ": missing export";
                (void)pump_task_scheduler(L, sb);
                return false;
            }
        } else {
            sb->last_error = std::string(lbl) + ": missing callback";
            return false;
        }
        if (sched_list_count(L) >= sched_limit_for(sb)) {
            lua_settop(L, base);
            sb->last_error = std::string(lbl) + ": ERR_LIMIT_SPAWN task scheduler limit reached (" + std::to_string(sched_limit_for(sb)) + " suspended or scheduled coroutines)";
            emit_sandbox_output(sb, 2, sb->last_error);
            (void)pump_task_scheduler(L, sb);
            return false;
        }
        lua_State* co = lua_newthread(L);
        lua_setthreaddata(co, sb);
        if (!lua_checkstack(co, 8)) {
            lua_settop(L, base);
            sb->last_error = std::string(lbl) + ": coroutine stack overflow";
            emit_sandbox_output(sb, 2, sb->last_error);
            (void)pump_task_scheduler(L, sb);
            return false;
        }
        lua_pushvalue(L, -2); // copy fn
        lua_xmove(L, co, 1);
        int nargs = 0;
        if (has_arg) {
            crumblt::json::Value parsed;
            std::string perr;
            bool parsed_ok = true;
            if (json_arg.empty()) {
                parsed = crumblt::json::Value{};
            } else {
                parsed_ok = crumblt::json::Value::parse(json_arg, parsed, perr);
            }
            if (!parsed_ok) {
                lua_settop(L, base);
                sb->last_error = std::string(lbl) + ": invalid JSON argument: " + perr;
                emit_sandbox_output(sb, 2, sb->last_error);
                return false;
            }
            push_json_value(L, parsed);
            lua_xmove(L, co, 1);
            nargs = 1;
        }
        const int epoch = sched_current_epoch(L);
        const double now = sb->host_ctx.clock_seconds;
        const int id = sched_add(L, nargs, now, epoch + 1, lbl);
        lua_settop(L, base);

        ResumeResult res = ResumeResult::Finished;
        if (push_sched(L)) {
            const int sched = lua_gettop(L);
            lua_getfield(L, sched, "list");
            const int list = lua_gettop(L);
            const int len = lua_objlen(L, list);
            int found = 0;
            for (int i = 1; i <= len; ++i) {
                lua_rawgeti(L, list, i);
                lua_getfield(L, -1, "id");
                const int eid = lua_tointeger(L, -1);
                lua_pop(L, 2);
                if (eid == id) { found = i; break; }
            }
            if (found > 0) {
                try {
                    res = resume_entry(L, sb, list, found, epoch, now);
                } catch (const std::exception& e) {
                    lua_settop(L, base);
                    sb->last_error = std::string(lbl) + ": " + e.what();
                    emit_sandbox_output(sb, 2, sb->last_error);
                    ok = false;
                    res = ResumeResult::Errored;
                } catch (...) {
                    lua_settop(L, base);
                    sb->last_error = std::string(lbl) + ": unknown Luau exception";
                    emit_sandbox_output(sb, 2, sb->last_error);
                    ok = false;
                    res = ResumeResult::Errored;
                }
            }
            lua_settop(L, base);
        }
        if (res == ResumeResult::Errored) ok = false;
    } catch (const std::exception& e) {
        try { lua_settop(L, base); } catch (...) {}
        sb->last_error = std::string(lbl) + ": " + e.what();
        emit_sandbox_output(sb, 2, sb->last_error);
        ok = false;
    } catch (...) {
        try { lua_settop(L, base); } catch (...) {}
        sb->last_error = std::string(lbl) + ": unknown Luau exception";
        emit_sandbox_output(sb, 2, sb->last_error);
        ok = false;
    }
    const std::string saved_error = sb->last_error;
    const bool pumped = pump_task_scheduler(L, sb);
    if (ok) {
        if (!pumped) ok = false;
    } else {
        sb->last_error = saved_error;
    }
    return ok;
}
void cancel_task_scheduler(lua_State* L) {
    if (!L) return;
    try {
        // Drop every entry's coroutine reference, then the scheduler table.
        lua_getfield(L, LUA_REGISTRYINDEX, kSchedRegistryKey);
        if (lua_istable(L, -1)) {
            lua_pushnil(L);
            lua_setfield(L, -2, "list");
        }
        lua_pop(L, 1);
        lua_pushnil(L);
        lua_setfield(L, LUA_REGISTRYINDEX, kSchedRegistryKey);
    } catch (...) {
        // Never let scheduler teardown escape cleanup().
    }
}

namespace {

void install_task(lua_State* L, LuauSandbox* sb) {
    ensure_sched(L);
    lua_pop(L, 1);

    lua_newtable(L);
    auto bind = [&](const char* name, lua_CFunction fn) {
        lua_pushlightuserdata(L, sb);
        lua_pushcclosure(L, fn, name, 1);
        lua_setfield(L, -2, name);
    };
    bind("wait", fn_task_wait);
    bind("spawn", fn_task_spawn);
    bind("delay", fn_task_delay);
    bind("defer", fn_task_defer);
    lua_setglobal(L, "task");
}

// ===========================================================================
// Raycast bridge (env.raycast and Workspace:Raycast share luau_raycast)
// ===========================================================================

int fn_env_raycast(lua_State* L) {
    auto* sb = static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
    if (!sb) { lua_pushnil(L); return 1; }
    double ox = luaL_checknumber(L, 1);
    double oy = luaL_checknumber(L, 2);
    double oz = luaL_checknumber(L, 3);
    double dx = luaL_checknumber(L, 4);
    double dy = luaL_checknumber(L, 5);
    double dz = luaL_checknumber(L, 6);
    if (!finite_num(ox) || !finite_num(oy) || !finite_num(oz) ||
        !finite_num(dx) || !finite_num(dy) || !finite_num(dz)) {
        luaL_error(L, "env.raycast: origin and direction must be finite numbers");
        return 0;
    }
    double maxd = kMaxRaycastDistance;
    if (!lua_isnoneornil(L, 7)) {
        maxd = luaL_checknumber(L, 7);
        if (!finite_num(maxd)) {
            luaL_error(L, "env.raycast: max_distance must be finite");
            return 0;
        }
        if (maxd < 0.0) maxd = 0.0;
        if (maxd > kMaxRaycastDistance) maxd = kMaxRaycastDistance;
    }
    const float fox = static_cast<float>(ox), foy = static_cast<float>(oy), foz = static_cast<float>(oz);
    const float fdx = static_cast<float>(dx), fdy = static_cast<float>(dy), fdz = static_cast<float>(dz);
    if (!std::isfinite(fox) || !std::isfinite(foy) || !std::isfinite(foz) ||
        !std::isfinite(fdx) || !std::isfinite(fdy) || !std::isfinite(fdz)) {
        luaL_error(L, "env.raycast: origin and direction are out of range");
        return 0;
    }
    RaycastQuery q;
    q.origin = crumblt::math::Vec3(fox, foy, foz);
    q.direction = crumblt::math::Vec3(fdx, fdy, fdz);
    q.max_distance = maxd;
    if (!luau_raycast(L, sb, q)) lua_pushnil(L);
    return 1;
}

} // namespace

// ===========================================================================
// Public helpers (namespace crumblt::luau)
// ===========================================================================

void push_vector3(lua_State* L, double x, double y, double z) {
    push_v3(L, V3{x, y, z});
}

bool read_vector3_value(lua_State* L, int idx, double& x, double& y, double& z) {
    if (const V3* v = to_v3(L, idx)) {
        x = v->x; y = v->y; z = v->z;
        return true;
    }
    if (!lua_istable(L, idx)) return false;
    idx = lua_absindex(L, idx);
    const char* names[3] = {"x", "y", "z"};
    double v[3] = {0.0, 0.0, 0.0};
    for (int i = 0; i < 3; ++i) {
        lua_getfield(L, idx, names[i]);
        if (!lua_isnumber(L, -1)) { lua_pop(L, 1); return false; }
        v[i] = lua_tonumber(L, -1);
        lua_pop(L, 1);
        if (!finite_num(v[i])) return false;
    }
    x = v[0]; y = v[1]; z = v[2];
    return true;
}

bool luau_raycast(lua_State* L, LuauSandbox* sb, const RaycastQuery& query) {
    if (!sb) return false;
    if (!sb->host_ctx.has_capability("raycast")) {
        if (sb->host_ctx.note_capability_denial("raycast")) {
            std::cerr << "[Luau Host ABI] Capability denied: raycast by script '"
                      << sb->host_ctx.script_id << "'\n";
        }
        luaL_error(L, "ERR_CAPABILITY capability denied: raycast");
        return false;
    }
    auto* world = sb->host_ctx.physics_world;
    auto* reg = sb->host_ctx.registry;
    if (!world || !reg) return false;
    double maxd = query.max_distance;
    if (!finite_num(maxd)) return false;
    if (maxd <= 0.0) return false;
    if (maxd > kMaxRaycastDistance) maxd = kMaxRaycastDistance;

    try {
        world->sync(*reg);
    } catch (const std::exception&) {
        return false;
    } catch (...) {
        return false;
    }

    std::vector<entt::entity> ignore;
    if (query.include_filter) {
        // Roblox Include filter approximated: ignore every collidable entity
        // that is not present in the filter list.
        std::unordered_set<entt::entity> allow;
        for (uint32_t id : query.filter_ids) {
            const entt::entity e = sb->host_ctx.resolve_entity(id);
            if (e != entt::null) allow.insert(e);
        }
        for (const auto e : reg->view<const crumblt::ecs::Transform>()) {
            if (allow.find(e) == allow.end()) ignore.push_back(e);
        }
    } else {
        // Exclude filter: ignore exactly the listed entities.
        for (uint32_t id : query.filter_ids) {
            const entt::entity e = sb->host_ctx.resolve_entity(id);
            if (e != entt::null) ignore.push_back(e);
        }
    }

    std::optional<crumblt::physics::RaycastHit> hit;
    try {
        hit = world->raycast(query.origin, query.direction, static_cast<float>(maxd), ignore);
    } catch (const std::exception&) {
        return false;
    } catch (...) {
        return false;
    }
    if (!hit) return false;

    lua_newtable(L);
    push_node_handle(L, sb, static_cast<uint32_t>(hit->entity));
    lua_setfield(L, -2, "instance");
    push_v3(L, V3{static_cast<double>(hit->position.x), static_cast<double>(hit->position.y), static_cast<double>(hit->position.z)});
    lua_setfield(L, -2, "position");
    push_v3(L, V3{static_cast<double>(hit->normal.x), static_cast<double>(hit->normal.y), static_cast<double>(hit->normal.z)});
    lua_setfield(L, -2, "normal");
    lua_pushnumber(L, static_cast<double>(hit->distance));
    lua_setfield(L, -2, "distance");
    return true;
}

// ===========================================================================
// Installer
// ===========================================================================

void install_stdlib(lua_State* L, LuauSandbox* sb) {
    if (!L) return;
    if (sb) sb->stdlib_rng_state = compute_script_seed(sb);
    install_vector3(L);
    install_vector2(L);
    install_color3(L);
    install_cframe(L);
    install_udim(L);
    install_udim2(L);
    install_enum(L);
    install_tweeninfo(L);
    install_raycast_params(L);
    install_instance(L);
    install_random(L, sb);
    install_math_random(L, sb);
    install_clock(L, sb);
    install_json(L);
    install_task(L, sb);

    // env.raycast(ox, oy, oz, dx, dy, dz [, max_distance]) -> hit or nil
    lua_getglobal(L, "env");
    if (lua_istable(L, -1)) {
        lua_pushlightuserdata(L, sb);
        lua_pushcclosure(L, fn_env_raycast, "raycast", 1);
        lua_setfield(L, -2, "raycast");
    }
    lua_pop(L, 1);
}

} // namespace crumblt::luau

