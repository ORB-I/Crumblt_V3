#include "crumblt/core/studio_plugins.hpp"

#include "crumblt/core/http_client.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/json.hpp"
#include "crumblt/core/luau_sandbox.hpp"
#include "crumblt/core/luau_stdlib.hpp"

#include <lua.h>
#include <lualib.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

// M8 Studio plugin Luau API: the read-only "studio" and "plugin" globals.
// Every function is a C closure with upvalue 1 = LuauSandbox*; optional
// upvalue 2 = signal name for signal methods. Methods accept both dot and
// colon call syntax: the owning API table carries a "__studio_api" marker.

namespace crumblt::studio_plugins {
namespace {

using crumblt::json::Value;
using crumblt::luau::LuauSandbox;

constexpr size_t kMaxWidgetNodes = 200;
constexpr int kMaxWidgetDepth = 16;
constexpr size_t kMaxPanelContentBytes = 128u * 1024u;
constexpr size_t kMaxWidgetPropBytes = 16u * 1024u;
constexpr size_t kMaxFileBytes = 1024u * 1024u;
constexpr size_t kMaxClipboardBytes = 256u * 1024u;
constexpr size_t kMaxSettingKeyBytes = 64;
constexpr size_t kMaxNetworkBodyBytes = 1024u * 1024u;
constexpr size_t kMaxListenersPerSignal = 32;
constexpr size_t kMaxWaitersPerSignal = 32;

LuauSandbox* up_sb(lua_State* L) {
    return static_cast<LuauSandbox*>(lua_touserdata(L, lua_upvalueindex(1)));
}

// The plugin instance owning this sandbox. Rejects stale closures from a
// previous instance after a hot reload (inst->sandbox already points at the
// new runtime) and entry-chunk calls made before inst->sandbox is assigned.
PluginInstance* active_inst(lua_State* L, LuauSandbox* sb) {
    if (!sb) return nullptr;
    PluginInstance* inst = sb->host_ctx.plugin_instance;
    if (!inst || !inst->manager) return nullptr;
    if (inst->sandbox.get() != sb) return nullptr;
    return inst;
}

void push_cfunc(lua_State* L, LuauSandbox* sb, lua_CFunction fn, const char* name) {
    lua_pushlightuserdata(L, sb);
    lua_pushcclosure(L, fn, name, 1);
}

const std::string* up_signal(lua_State* L) {
    if (lua_type(L, lua_upvalueindex(2)) != LUA_TSTRING) return nullptr;
    static thread_local std::string tmp;
    size_t len = 0;
    const char* s = lua_tolstring(L, lua_upvalueindex(2), &len);
    if (!s) return nullptr;
    tmp.assign(s, len);
    return &tmp;
}

bool read_string(lua_State* L, int idx, std::string& out) {
    if (lua_type(L, idx) != LUA_TSTRING) return false;
    size_t len = 0;
    const char* s = lua_tolstring(L, idx, &len);
    if (!s) return false;
    out.assign(s, len);
    return true;
}

int abs_index(lua_State* L, int idx) {
    return idx > 0 ? idx : lua_gettop(L) + idx + 1;
}

bool field_string(lua_State* L, int table_idx, const char* key, std::string& out) {
    const int abs = abs_index(L, table_idx);
    lua_getfield(L, abs, key);
    const bool ok = read_string(L, -1, out);
    lua_pop(L, 1);
    return ok;
}

bool is_self_table(lua_State* L, int idx) {
    if (idx < 1 || idx > lua_gettop(L) || !lua_istable(L, idx)) return false;
    lua_getfield(L, idx, "__studio_api");
    const bool self = lua_type(L, -1) == LUA_TSTRING;
    lua_pop(L, 1);
    return self;
}

// First argument that is not the owning API table (colon call support).
int arg_start(lua_State* L) { return is_self_table(L, 1) ? 2 : 1; }

bool lua_to_json_value(lua_State* L, int idx, Value& out, std::string& err, size_t max_bytes) {
    std::string text;
    if (!crumblt::luau::encode_lua_json(L, idx, text, err, max_bytes)) return false;
    return Value::parse(text, out, err);
}

// Returns the active instance or raises ERR_INVALID_STATE. The bool signals
// whether the caller should continue.
PluginInstance* need_inst(lua_State* L, LuauSandbox* sb) {
    PluginInstance* inst = active_inst(L, sb);
    if (!inst) luaL_error(L, "ERR_INVALID_STATE plugin instance is not active");
    return inst;
}

bool require_cap(lua_State* L, PluginInstance* inst, const char* cap, const char* action) {
    std::string err;
    if (!inst->manager->check_capability(*inst, cap, action, err)) {
        luaL_error(L, "%s", err.c_str());
        return false;
    }
    return true;
}

bool require_ui(lua_State* L, PluginInstance* inst, const char* action) {
    return require_cap(L, inst, "studio_ui", action);
}

bool require_scene_read(lua_State* L, PluginInstance* inst, const char* action) {
    return require_cap(L, inst, "studio_scene_read", action);
}

bool require_scene_access(lua_State* L, PluginInstance* inst, const char* action) {
    if (inst->manager->has_effective_capability(*inst, "studio_scene_read") ||
        inst->manager->has_effective_capability(*inst, "studio_scene_write")) {
        return true;
    }
    return require_cap(L, inst, "studio_scene_read", action);
}

// Scene writes need studio_scene_write and are refused while Play Mode runs.
bool require_scene_write(lua_State* L, PluginInstance* inst, const char* action) {
    if (!inst->manager->has_effective_capability(*inst, "studio_scene_write")) {
        return require_cap(L, inst, "studio_scene_write", action);
    }
    if (inst->manager->play_active()) {
        luaL_error(L, "ERR_CAPABILITY studio_scene_write is blocked during Play Mode");
        return false;
    }
    return true;
}

bool require_project_write(lua_State* L, PluginInstance* inst, const char* action) {
    return require_cap(L, inst, "studio_project_write", action);
}

// ---------------------------------------------------------------------------
// plugin table: identity + per-plugin persisted settings
// ---------------------------------------------------------------------------

int fn_plugin_get_setting(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    const int base = arg_start(L);
    std::string key;
    if (!read_string(L, base, key) || key.empty() || key.size() > kMaxSettingKeyBytes) {
        luaL_error(L, "ERR_INVALID_ARG setting key must be a non-empty string of at most 64 bytes");
        return 0;
    }
    auto it = inst->settings.find(key);
    if (it == inst->settings.end()) {
        if (lua_gettop(L) >= base + 1) {
            lua_pushvalue(L, base + 1);
            return 1;
        }
        lua_pushnil(L);
        return 1;
    }
    crumblt::luau::push_json_value(L, it->second);
    return 1;
}

int fn_plugin_set_setting(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    const int base = arg_start(L);
    std::string key;
    if (!read_string(L, base, key) || key.empty() || key.size() > kMaxSettingKeyBytes) {
        luaL_error(L, "ERR_INVALID_ARG setting key must be a non-empty string of at most 64 bytes");
        return 0;
    }
    std::string err;
    if (lua_isnil(L, base + 1) || lua_gettop(L) < base + 1) {
        if (!inst->manager->set_plugin_setting(*inst, key, nullptr, err)) {
            luaL_error(L, "ERR_LIMIT %s", err.c_str());
            return 0;
        }
        return 0;
    }
    Value value;
    if (!lua_to_json_value(L, base + 1, value, err, kMaxSettingBytes)) {
        luaL_error(L, "ERR_SERIALIZE setting value is not JSON-serializable: %s", err.c_str());
        return 0;
    }
    if (!inst->manager->set_plugin_setting(*inst, key, &value, err)) {
        luaL_error(L, "%s", err.c_str());
        return 0;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Handles (toolbar items, menu items, signal connections, panels)
// ---------------------------------------------------------------------------

void set_handle_fields(lua_State* L, const char* kind, const std::string& id) {
    lua_pushliteral(L, "handle");
    lua_setfield(L, -2, "__studio_api");
    lua_pushstring(L, kind);
    lua_setfield(L, -2, "__handle_kind");
    lua_pushlstring(L, id.data(), id.size());
    lua_setfield(L, -2, "__handle_id");
}

void clear_panel_callbacks(lua_State* L, PluginInstance& inst, const std::string& handle) {
    const std::string prefix = handle + "|";
    for (auto it = inst.ui_callbacks.begin(); it != inst.ui_callbacks.end();) {
        if (it->first.rfind(prefix, 0) == 0) {
            if (it->second != 0 && L) lua_unref(L, it->second);
            it = inst.ui_callbacks.erase(it);
        } else {
            ++it;
        }
    }
}

void discard_panel(PluginInstance& inst, PluginPanel& panel, lua_State* L, const std::string& handle) {
    clear_panel_callbacks(L, inst, handle);
    if (panel.on_event_ref != 0 && L) lua_unref(L, panel.on_event_ref);
}

PluginPanel* find_panel(PluginInstance& inst, const std::string& handle) {
    for (auto& panel : inst.panels) {
        if (panel.handle == handle) return &panel;
    }
    return nullptr;
}

int fn_handle_destroy(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    std::string kind, id;
    field_string(L, 1, "__handle_kind", kind);
    field_string(L, 1, "__handle_id", id);
    lua_State* SL = sb->L ? sb->L : L;
    if (kind == "toolbar") {
        auto& items = inst->toolbar;
        for (auto it = items.begin(); it != items.end(); ++it) {
            if (it->handle == id) {
                if (it->on_click_ref != 0) lua_unref(SL, it->on_click_ref);
                items.erase(it);
                inst->manager->touch_ui();
                break;
            }
        }
    } else if (kind == "menu") {
        auto& items = inst->menus;
        for (auto it = items.begin(); it != items.end(); ++it) {
            if (it->handle == id) {
                if (it->on_click_ref != 0) lua_unref(SL, it->on_click_ref);
                items.erase(it);
                inst->manager->touch_ui();
                break;
            }
        }
    } else if (kind == "panel") {
        auto& panels = inst->panels;
        for (auto it = panels.begin(); it != panels.end(); ++it) {
            if (it->handle == id) {
                discard_panel(*inst, *it, SL, id);
                panels.erase(it);
                inst->manager->touch_ui();
                break;
            }
        }
    } else if (kind == "connection") {
        std::string sig;
        field_string(L, 1, "__signal_name", sig);
        lua_getfield(L, 1, "__listener_ref");
        const int ref = lua_isnumber(L, -1) ? static_cast<int>(lua_tointeger(L, -1)) : 0;
        lua_pop(L, 1);
        if (ref != 0) {
            auto sit = inst->signal_listeners.find(sig);
            if (sit != inst->signal_listeners.end()) {
                auto& vec = sit->second;
                for (auto vit = vec.begin(); vit != vec.end(); ++vit) {
                    if (vit->first == ref) {
                        vec.erase(vit);
                        lua_unref(SL, ref);
                        break;
                    }
                }
            }
        }
    }
    // Handle fields stay intact; a second call is a harmless no-op because
    // the registry entry is already gone.
    return 0;
}

void push_handle_table(lua_State* L, LuauSandbox* sb, const char* kind, const std::string& id) {
    lua_newtable(L);
    set_handle_fields(L, kind, id);
    lua_pushlstring(L, id.data(), id.size());
    lua_setfield(L, -2, "Handle");
    push_cfunc(L, sb, fn_handle_destroy, "Destroy");
    lua_setfield(L, -2, "Destroy");
    lua_setreadonly(L, -1, true);
}

// ---------------------------------------------------------------------------
// Studio UI: toolbar, menus, panels
// ---------------------------------------------------------------------------

int fn_toolbar_add_button(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    if (!require_ui(L, inst, "Toolbar:AddButton")) return 0;
    const int base = arg_start(L);
    if (lua_type(L, base) != LUA_TTABLE) {
        luaL_error(L, "ERR_INVALID_ARG Toolbar:AddButton expects a spec table {text, tooltip, on_click}");
        return 0;
    }
    std::string text, tooltip;
    if (!field_string(L, base, "text", text) || text.empty()) {
        luaL_error(L, "ERR_INVALID_ARG Toolbar:AddButton requires a non-empty 'text' string");
        return 0;
    }
    field_string(L, base, "tooltip", tooltip);
    text = io::sanitize_log_text(text, 64);
    tooltip = io::sanitize_log_text(tooltip, 128);
    const int abs = abs_index(L, base);
    lua_getfield(L, abs, "on_click");
    const bool has_fn = lua_type(L, -1) == LUA_TFUNCTION;
    if (!has_fn) {
        lua_pop(L, 1);
        luaL_error(L, "ERR_INVALID_ARG Toolbar:AddButton requires an 'on_click' function");
        return 0;
    }
    if (inst->toolbar.size() >= 32) {
        lua_pop(L, 1);
        luaL_error(L, "ERR_LIMIT too many toolbar items (max 32)");
        return 0;
    }
    const int ref = lua_ref(L, -1);
    lua_pop(L, 1);
    const std::string handle = inst->manager->alloc_handle("toolbar");
    PluginToolbarItem item;
    item.handle = handle;
    item.text = text;
    item.tooltip = tooltip;
    item.on_click_ref = ref;
    inst->toolbar.push_back(std::move(item));
    inst->manager->touch_ui();
    push_handle_table(L, sb, "toolbar", handle);
    return 1;
}

int fn_menus_add_item(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    if (!require_ui(L, inst, "Menus:AddItem")) return 0;
    const int base = arg_start(L);
    if (lua_type(L, base) != LUA_TTABLE) {
        luaL_error(L, "ERR_INVALID_ARG Menus:AddItem expects a spec table {menu, label, on_click}");
        return 0;
    }
    std::string label, menu;
    if (!field_string(L, base, "label", label) || label.empty()) {
        if (!field_string(L, base, "text", label) || label.empty()) {
            luaL_error(L, "ERR_INVALID_ARG Menus:AddItem requires a non-empty 'label' string");
            return 0;
        }
    }
    if (!field_string(L, base, "menu", menu) || menu.empty()) menu = "Plugins";
    label = io::sanitize_log_text(label, 64);
    menu = io::sanitize_log_text(menu, 48);
    const int abs = abs_index(L, base);
    lua_getfield(L, abs, "on_click");
    const bool has_fn = lua_type(L, -1) == LUA_TFUNCTION;
    if (!has_fn) {
        lua_pop(L, 1);
        luaL_error(L, "ERR_INVALID_ARG Menus:AddItem requires an 'on_click' function");
        return 0;
    }
    if (inst->menus.size() >= 64) {
        lua_pop(L, 1);
        luaL_error(L, "ERR_LIMIT too many menu items (max 64)");
        return 0;
    }
    const int ref = lua_ref(L, -1);
    lua_pop(L, 1);
    const std::string handle = inst->manager->alloc_handle("menu");
    PluginMenuItem item;
    item.handle = handle;
    item.menu = menu;
    item.label = label;
    item.on_click_ref = ref;
    inst->menus.push_back(std::move(item));
    inst->manager->touch_ui();
    push_handle_table(L, sb, "menu", handle);
    return 1;
}

// ---------------------------------------------------------------------------
// Declarative widget tree validation -> panel.content_json
// ---------------------------------------------------------------------------

const std::set<std::string>& widget_types() {
    static const std::set<std::string> kTypes = {
        "Panel", "Row", "Column", "Label", "Button", "TextInput", "TextArea",
        "Checkbox", "Slider", "Dropdown", "List", "Separator", "Spacer"};
    return kTypes;
}

bool valid_widget_id(const std::string& id) {
    if (id.empty() || id.size() > 48) return false;
    for (char c : id) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (!(std::isalnum(uc) || c == '_' || c == '-')) return false;
    }
    return true;
}

struct WidgetBuild {
    std::set<std::string> ids;
    // (widget id + "|" + event name, lua registry ref)
    std::vector<std::pair<std::string, int>> refs;
    int nodes{0};
    std::string error;
};

void release_widget_refs(lua_State* L, WidgetBuild& wb) {
    for (auto& ref : wb.refs) {
        if (ref.second != 0) lua_unref(L, ref.second);
    }
    wb.refs.clear();
}

bool build_widget_node(lua_State* L, int idx, int depth, WidgetBuild& wb, Value& out) {
    if (depth > kMaxWidgetDepth) {
        wb.error = "ERR_LIMIT widget tree depth exceeds 16";
        return false;
    }
    const int abs = abs_index(L, idx);
    if (!lua_istable(L, abs)) {
        wb.error = "ERR_INVALID_ARG widget node must be a table";
        return false;
    }
    if (++wb.nodes > static_cast<int>(kMaxWidgetNodes)) {
        wb.error = "ERR_LIMIT widget tree exceeds 200 nodes";
        return false;
    }
    std::string type;
    if (!field_string(L, abs, "type", type) || type.empty()) {
        wb.error = "ERR_INVALID_ARG widget node requires a 'type' string";
        return false;
    }
    if (!widget_types().count(type)) {
        wb.error = "ERR_INVALID_ARG unknown widget type '" + io::sanitize_log_text(type, 48) + "'";
        return false;
    }
    std::string id;
    if (!field_string(L, abs, "id", id) || id.empty()) id = "w" + std::to_string(wb.nodes);
    if (!valid_widget_id(id)) {
        wb.error = "ERR_INVALID_ARG invalid widget id '" + io::sanitize_log_text(id, 48) +
                   "' (1-48 chars of letters, digits, '_' or '-')";
        return false;
    }
    if (!wb.ids.insert(id).second) {
        wb.error = "ERR_INVALID_ARG duplicate widget id '" + id + "'";
        return false;
    }

    Value node = Value::make_object();
    node["id"] = Value::make_string(id);
    node["type"] = Value::make_string(type);
    Value props = Value::make_object();
    Value events = Value::make_array();

    lua_pushnil(L);
    while (lua_next(L, abs) != 0) {
        std::string key;
        if (lua_type(L, -2) == LUA_TSTRING) read_string(L, -2, key);
        if (lua_type(L, -2) == LUA_TSTRING) {
            if (key == "type" || key == "id" || key == "children" || key == "__studio_api") {
                lua_pop(L, 1);
                continue;
            }
            const bool is_cb = (key == "on_click" || key == "on_change" || key == "on_submit");
            if (is_cb) {
                if (lua_type(L, -1) == LUA_TFUNCTION) {
                    const std::string ev = key.substr(3);
                    const int ref = lua_ref(L, -1);
                    wb.refs.emplace_back(id + "|" + ev, ref);
                    for (auto& existing : events.as_array()) {
                        if (existing.is_string() && existing.as_string() == ev) {
                            wb.error = "ERR_INVALID_ARG duplicate widget event '" + ev + "'";
                            lua_pop(L, 1);
                            return false;
                        }
                    }
                    events.as_array().push_back(Value::make_string(ev));
                } else if (!lua_isnil(L, -1)) {
                    wb.error = "ERR_INVALID_ARG widget '" + id + "' " + key + " must be a function";
                    lua_pop(L, 1);
                    return false;
                }
            } else if (lua_type(L, -1) == LUA_TFUNCTION) {
                wb.error = "ERR_INVALID_ARG widget '" + id + "' property '" + key +
                           "' cannot be a function (use on_click/on_change/on_submit)";
                lua_pop(L, 1);
                return false;
            } else if (lua_type(L, -1) != LUA_TNIL) {
                Value pv;
                std::string perr;
                if (!lua_to_json_value(L, -1, pv, perr, kMaxWidgetPropBytes)) {
                    wb.error = "ERR_INVALID_ARG widget '" + id + "' property '" + key + "': " + perr;
                    lua_pop(L, 1);
                    return false;
                }
                if (!pv.is_null()) props[key] = pv;
            }
        }
        lua_pop(L, 1);
    }
    node["props"] = props;
    node["events"] = events;

    lua_getfield(L, abs, "children");
    if (!lua_isnil(L, -1)) {
        const int cabs = lua_gettop(L);
        if (!lua_istable(L, cabs) || lua_objlen(L, cabs) == 0) {
            wb.error = "ERR_INVALID_ARG widget '" + id + "' children must be a non-empty array of nodes";
            lua_pop(L, 2);
            return false;
        }
        const int cn = static_cast<int>(lua_objlen(L, cabs));
        Value kids = Value::make_array();
        for (int i = 1; i <= cn; ++i) {
            lua_rawgeti(L, cabs, i);
            Value child;
            if (!build_widget_node(L, lua_gettop(L), depth + 1, wb, child)) {
                lua_pop(L, 2);
                return false;
            }
            lua_pop(L, 1);
            kids.as_array().push_back(std::move(child));
        }
        node["children"] = kids;
    }
    lua_pop(L, 1);
    out = std::move(node);
    return true;
}

bool build_content_tree(lua_State* L, int idx, WidgetBuild& wb, std::string& json_out) {
    wb = WidgetBuild{};
    const int abs = abs_index(L, idx);
    if (!lua_istable(L, abs)) {
        wb.error = "ERR_INVALID_ARG content must be a widget tree table";
        return false;
    }
    bool has_type = false;
    lua_getfield(L, abs, "type");
    has_type = lua_type(L, -1) == LUA_TSTRING;
    lua_pop(L, 1);
    Value root;
    if (has_type) {
        if (!build_widget_node(L, abs, 0, wb, root)) return false;
    } else {
        const int n = static_cast<int>(lua_objlen(L, abs));
        if (n <= 0) {
            wb.error = "ERR_INVALID_ARG content must be a widget node (with 'type') or a non-empty array of nodes";
            return false;
        }
        if (++wb.nodes > static_cast<int>(kMaxWidgetNodes)) {
            wb.error = "ERR_LIMIT widget tree exceeds 200 nodes";
            return false;
        }
        wb.ids.insert("root");
        root = Value::make_object();
        root["id"] = Value::make_string("root");
        root["type"] = Value::make_string("Column");
        root["props"] = Value::make_object();
        root["events"] = Value::make_array();
        Value kids = Value::make_array();
        for (int i = 1; i <= n; ++i) {
            lua_rawgeti(L, abs, i);
            Value child;
            if (!build_widget_node(L, lua_gettop(L), 1, wb, child)) {
                lua_pop(L, 1);
                return false;
            }
            lua_pop(L, 1);
            kids.as_array().push_back(std::move(child));
        }
        root["children"] = kids;
    }
    json_out = root.dump();
    if (json_out.size() > kMaxPanelContentBytes) {
        wb.error = "ERR_LIMIT panel content exceeds 128 KiB";
        return false;
    }
    return true;
}

void commit_panel_callbacks(lua_State* L, PluginInstance& inst, const std::string& handle,
                            WidgetBuild& wb) {
    clear_panel_callbacks(L, inst, handle);
    for (auto& ref : wb.refs) {
        if (ref.second != 0) inst.ui_callbacks[handle + "|" + ref.first] = ref.second;
    }
    wb.refs.clear();
}

void push_panel_handle(lua_State* L, LuauSandbox* sb, const std::string& handle);

int fn_panel_destroy(lua_State* L) { return fn_handle_destroy(L); }

int fn_panel_set_content(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    std::string handle;
    if (!field_string(L, 1, "__panel_handle", handle)) return 0;
    PluginPanel* panel = find_panel(*inst, handle);
    if (!panel) {
        luaL_error(L, "ERR_INVALID_HANDLE panel has been destroyed");
        return 0;
    }
    const int base = arg_start(L);
    WidgetBuild wb;
    std::string json;
    if (!build_content_tree(L, base, wb, json)) {
        release_widget_refs(L, wb);
        luaL_error(L, "%s", wb.error.c_str());
        return 0;
    }
    commit_panel_callbacks(L, *inst, handle, wb);
    panel->content_json = std::move(json);
    inst->manager->touch_ui();
    return 0;
}

int fn_panel_set_title(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    std::string handle;
    if (!field_string(L, 1, "__panel_handle", handle)) return 0;
    PluginPanel* panel = find_panel(*inst, handle);
    if (!panel) {
        luaL_error(L, "ERR_INVALID_HANDLE panel has been destroyed");
        return 0;
    }
    const int base = arg_start(L);
    std::string title;
    if (!read_string(L, base, title) || title.empty()) {
        luaL_error(L, "ERR_INVALID_ARG SetTitle expects a non-empty string");
        return 0;
    }
    panel->title = io::sanitize_log_text(title, 96);
    inst->manager->touch_ui();
    return 0;
}

bool find_widget_node(Value& node, const std::string& id, Value*& out) {
    if (!node.is_object()) return false;
    const Value* nid = node.find("id");
    if (nid && nid->is_string() && nid->as_string() == id) {
        out = &node;
        return true;
    }
    Value* children = node.find("children");
    if (children && children->is_array()) {
        for (auto& child : children->as_array()) {
            if (find_widget_node(child, id, out)) return true;
        }
    }
    return false;
}

int fn_panel_update(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    std::string handle;
    if (!field_string(L, 1, "__panel_handle", handle)) return 0;
    PluginPanel* panel = find_panel(*inst, handle);
    if (!panel) {
        luaL_error(L, "ERR_INVALID_HANDLE panel has been destroyed");
        return 0;
    }
    const int base = arg_start(L);
    std::string widget_id;
    if (!read_string(L, base, widget_id) || widget_id.empty()) {
        luaL_error(L, "ERR_INVALID_ARG Update expects (widget_id, props)");
        return 0;
    }
    if (lua_type(L, base + 1) != LUA_TTABLE) {
        luaL_error(L, "ERR_INVALID_ARG Update expects (widget_id, props) where props is a table");
        return 0;
    }
    Value root;
    std::string perr;
    if (!Value::parse(panel->content_json, root, perr)) {
        luaL_error(L, "ERR_INVALID_STATE panel content is corrupted: %s", perr.c_str());
        return 0;
    }
    Value* node = nullptr;
    if (!find_widget_node(root, widget_id, node)) {
        luaL_error(L, "ERR_NOT_FOUND widget '%s' is not part of this panel", widget_id.c_str());
        return 0;
    }
    const int props_idx = base + 1;
    const int abs = abs_index(L, props_idx);
    // Collect callbacks first so an invalid prop leaves the panel untouched.
    std::vector<std::pair<std::string, int>> new_refs;
    std::vector<std::pair<std::string, Value>> new_props;
    lua_pushnil(L);
    while (lua_next(L, abs) != 0) {
        std::string key;
        if (lua_type(L, -2) == LUA_TSTRING) read_string(L, -2, key);
        if (lua_type(L, -2) == LUA_TSTRING) {
            const bool is_cb = (key == "on_click" || key == "on_change" || key == "on_submit");
            if (is_cb) {
                if (lua_type(L, -1) == LUA_TFUNCTION) {
                    const int ref = lua_ref(L, -1);
                    new_refs.emplace_back(key.substr(3), ref);
                } else if (lua_isnil(L, -1)) {
                    new_refs.emplace_back(key.substr(3), 0);
                } else {
                    for (auto& r : new_refs) if (r.second) lua_unref(L, r.second);
                    lua_pop(L, 1);
                    luaL_error(L, "ERR_INVALID_ARG widget event '%s' must be a function", key.c_str());
                    return 0;
                }
            } else {
                Value pv;
                if (!lua_to_json_value(L, -1, pv, perr, kMaxWidgetPropBytes)) {
                    for (auto& r : new_refs) if (r.second) lua_unref(L, r.second);
                    lua_pop(L, 1);
                    luaL_error(L, "ERR_INVALID_ARG widget property '%s': %s", key.c_str(), perr.c_str());
                    return 0;
                }
                if (!key.empty()) new_props.emplace_back(key, std::move(pv));
            }
        }
        lua_pop(L, 1);
    }
    Value* props = node->find("props");
    if (!props || !props->is_object()) {
        (*node)["props"] = Value::make_object();
        props = node->find("props");
    }
    for (auto& kv : new_props) {
        if (kv.second.is_null()) {
            // JSON null removes the property.
            props->as_object().erase(kv.first);
        } else {
            (*props)[kv.first] = kv.second;
        }
    }
    Value* events = node->find("events");
    if (!events || !events->is_array()) {
        (*node)["events"] = Value::make_array();
        events = node->find("events");
    }
    for (auto& r : new_refs) {
        const std::string full_key = handle + "|" + widget_id + "|" + r.first;
        auto existing = inst->ui_callbacks.find(full_key);
        if (r.second == 0) {
            if (existing != inst->ui_callbacks.end()) {
                if (existing->second != 0) lua_unref(L, existing->second);
                inst->ui_callbacks.erase(existing);
            }
            auto& evs = events->as_array();
            evs.erase(std::remove_if(evs.begin(), evs.end(), [&](const Value& v) {
                          return v.is_string() && v.as_string() == r.first;
                      }),
                      evs.end());
        } else {
            if (existing != inst->ui_callbacks.end() && existing->second != 0) {
                lua_unref(L, existing->second);
            }
            inst->ui_callbacks[full_key] = r.second;
            bool present = false;
            for (const auto& v : events->as_array()) {
                if (v.is_string() && v.as_string() == r.first) { present = true; break; }
            }
            if (!present) events->as_array().push_back(Value::make_string(r.first));
        }
    }
    const std::string json = root.dump();
    if (json.size() > kMaxPanelContentBytes) {
        luaL_error(L, "ERR_LIMIT panel content exceeds 128 KiB");
        return 0;
    }
    panel->content_json = json;
    inst->manager->touch_ui();
    return 0;
}

void push_panel_handle(lua_State* L, LuauSandbox* sb, const std::string& handle) {
    lua_newtable(L);
    set_handle_fields(L, "panel", handle);
    lua_pushlstring(L, handle.data(), handle.size());
    lua_setfield(L, -2, "__panel_handle");
    lua_pushlstring(L, handle.data(), handle.size());
    lua_setfield(L, -2, "Handle");
    push_cfunc(L, sb, fn_panel_destroy, "Destroy");
    lua_setfield(L, -2, "Destroy");
    push_cfunc(L, sb, fn_panel_set_content, "SetContent");
    lua_setfield(L, -2, "SetContent");
    push_cfunc(L, sb, fn_panel_update, "Update");
    lua_setfield(L, -2, "Update");
    push_cfunc(L, sb, fn_panel_set_title, "SetTitle");
    lua_setfield(L, -2, "SetTitle");
    lua_setreadonly(L, -1, true);
}

int fn_studio_create_panel(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    if (!require_ui(L, inst, "CreatePanel")) return 0;
    const int base = arg_start(L);
    if (lua_type(L, base) != LUA_TTABLE) {
        luaL_error(L, "ERR_INVALID_ARG CreatePanel expects a spec table {title, dock, content, on_event}");
        return 0;
    }
    if (inst->panels.size() >= 8) {
        luaL_error(L, "ERR_LIMIT too many panels (max 8)");
        return 0;
    }
    std::string title, dock;
    if (!field_string(L, base, "title", title) || title.empty()) title = inst->manifest.name.empty() ? "Plugin" : inst->manifest.name;
    if (!field_string(L, base, "dock", dock) || dock.empty()) dock = "right";
    title = io::sanitize_log_text(title, 96);
    if (dock != "left" && dock != "right" && dock != "bottom" && dock != "floating" && dock != "tabbed") {
        luaL_error(L, "ERR_INVALID_ARG CreatePanel dock must be left, right, bottom, tabbed or floating");
        return 0;
    }
    const int abs = abs_index(L, base);
    lua_getfield(L, abs, "content");
    const bool has_content = lua_istable(L, -1);
    std::string content_json = "{}";
    WidgetBuild wb;
    if (has_content) {
        std::string json;
        if (!build_content_tree(L, lua_gettop(L), wb, json)) {
            release_widget_refs(L, wb);
            const std::string e = wb.error;
            lua_pop(L, 1);
            luaL_error(L, "%s", e.c_str());
            return 0;
        }
        content_json = std::move(json);
    } else if (!lua_isnil(L, -1)) {
        lua_pop(L, 1);
        luaL_error(L, "ERR_INVALID_ARG CreatePanel content must be a widget tree table");
        return 0;
    }
    lua_pop(L, 1);
    lua_getfield(L, abs, "on_event");
    int on_event_ref = 0;
    if (lua_type(L, -1) == LUA_TFUNCTION) {
        on_event_ref = lua_ref(L, -1);
    } else if (!lua_isnil(L, -1)) {
        release_widget_refs(L, wb);
        lua_pop(L, 1);
        luaL_error(L, "ERR_INVALID_ARG CreatePanel on_event must be a function");
        return 0;
    }
    lua_pop(L, 1);

    PluginPanel panel;
    panel.handle = inst->manager->alloc_handle("panel");
    panel.title = title;
    panel.dock = dock;
    panel.content_json = std::move(content_json);
    panel.on_event_ref = on_event_ref;
    const std::string handle = panel.handle;
    inst->panels.push_back(std::move(panel));
    commit_panel_callbacks(L, *inst, handle, wb);
    inst->manager->touch_ui();
    push_panel_handle(L, sb, handle);
    return 1;
}

// ---------------------------------------------------------------------------
// Signals: studio.<Signal>:Connect/Once/Wait
// ---------------------------------------------------------------------------

int fn_signal_connect_impl(lua_State* L, bool once) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    const std::string* sig = up_signal(L);
    if (!sig) {
        luaL_error(L, "ERR_INVALID_STATE signal is unavailable");
        return 0;
    }
    const int base = arg_start(L);
    if (lua_gettop(L) < base || lua_type(L, base) != LUA_TFUNCTION) {
        luaL_error(L, "ERR_INVALID_ARG %s expects a function", once ? "Once" : "Connect");
        return 0;
    }
    auto& listeners = inst->signal_listeners[*sig];
    if (listeners.size() >= kMaxListenersPerSignal) {
        luaL_error(L, "ERR_LIMIT too many listeners for signal %s (max 32)", sig->c_str());
        return 0;
    }
    const int ref = lua_ref(L, base);
    listeners.emplace_back(ref, once);

    lua_newtable(L);
    set_handle_fields(L, "connection", *sig + "#" + std::to_string(ref));
    lua_pushlstring(L, sig->data(), sig->size());
    lua_setfield(L, -2, "__signal_name");
    lua_pushinteger(L, static_cast<lua_Integer>(ref));
    lua_setfield(L, -2, "__listener_ref");
    push_cfunc(L, sb, fn_handle_destroy, "Disconnect");
    lua_setfield(L, -2, "Disconnect");
    push_cfunc(L, sb, fn_handle_destroy, "Destroy");
    lua_setfield(L, -2, "Destroy");
    lua_setreadonly(L, -1, true);
    return 1;
}

int fn_signal_connect(lua_State* L) { return fn_signal_connect_impl(L, false); }
int fn_signal_once(lua_State* L) { return fn_signal_connect_impl(L, true); }

int fn_signal_wait(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    const std::string* sig = up_signal(L);
    if (!sig) {
        luaL_error(L, "ERR_INVALID_STATE signal is unavailable");
        return 0;
    }
    const int base = arg_start(L);
    double timeout = 1e30;
    if (lua_gettop(L) >= base && !lua_isnil(L, base)) {
        if (lua_type(L, base) != LUA_TNUMBER) {
            luaL_error(L, "ERR_INVALID_ARG Wait: timeout must be a finite non-negative number");
            return 0;
        }
        timeout = static_cast<double>(lua_tonumber(L, base));
        if (!std::isfinite(timeout) || timeout < 0.0) {
            luaL_error(L, "ERR_INVALID_ARG Wait: timeout must be a finite non-negative number");
            return 0;
        }
    }
    auto& waiters = inst->signal_waiters[*sig];
    if (waiters.size() >= kMaxWaitersPerSignal) {
        luaL_error(L, "ERR_LIMIT too many waiters for signal %s (max 32)", sig->c_str());
        return 0;
    }
    const int entry_id = crumblt::luau::scheduler_current_entry(L);
    if (entry_id == 0) {
        luaL_error(L, "ERR_INVALID_STATE Wait can only be called from a plugin callback or task coroutine");
        return 0;
    }
    if (!lua_isyieldable(L)) {
        luaL_error(L, "ERR_INVALID_STATE Wait cannot yield here (called across a C-call boundary)");
        return 0;
    }
    waiters.push_back(entry_id);
    lua_newtable(L);
    lua_pushboolean(L, 1);
    lua_setfield(L, -2, "__signal_wait");
    lua_pushnumber(L, timeout);
    lua_setfield(L, -2, "timeout");
    return lua_yield(L, 1);
}

void push_signal_table(lua_State* L, LuauSandbox* sb, const char* name) {
    lua_newtable(L);
    lua_pushliteral(L, "signal");
    lua_setfield(L, -2, "__studio_api");
    lua_pushstring(L, name);
    lua_setfield(L, -2, "__signal_name");
    lua_pushstring(L, name);
    lua_setfield(L, -2, "Name");
    lua_pushlightuserdata(L, sb);
    lua_pushstring(L, name);
    lua_pushcclosure(L, fn_signal_connect, "Connect", 2);
    lua_setfield(L, -2, "Connect");
    lua_pushlightuserdata(L, sb);
    lua_pushstring(L, name);
    lua_pushcclosure(L, fn_signal_once, "Once", 2);
    lua_setfield(L, -2, "Once");
    lua_pushlightuserdata(L, sb);
    lua_pushstring(L, name);
    lua_pushcclosure(L, fn_signal_wait, "Wait", 2);
    lua_setfield(L, -2, "Wait");
    lua_setreadonly(L, -1, true);
}

// ---------------------------------------------------------------------------
// Scene access: selection and services
// ---------------------------------------------------------------------------

entt::entity resolve_plugin_entity(PluginManager& mgr, uint32_t id) {
    crumblt::Registry* reg = mgr.registry();
    if (!reg) return entt::null;
    if (auto* map = mgr.id_to_entity()) {
        auto it = map->find(id);
        if (it != map->end() && reg->valid(it->second)) return it->second;
    }
    const auto e = static_cast<entt::entity>(id);
    return reg->valid(e) ? e : entt::null;
}

int fn_selection_get(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    if (!require_scene_read(L, inst, "Selection:Get")) return 0;
    entt::entity* sel = inst->manager->selected_entity();
    crumblt::Registry* reg = inst->manager->registry();
    if (!sel || !reg || *sel == entt::null || !reg->valid(*sel)) {
        lua_pushnil(L);
        return 1;
    }
    crumblt::luau::push_node_handle(L, sb, static_cast<uint32_t>(*sel));
    return 1;
}

int fn_selection_set(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    if (!require_scene_write(L, inst, "Selection:Set")) return 0;
    entt::entity* sel = inst->manager->selected_entity();
    if (!sel || !inst->manager->registry()) {
        luaL_error(L, "ERR_INVALID_STATE no scene is attached to Studio");
        return 0;
    }
    const int base = arg_start(L);
    std::vector<uint32_t> ids;
    bool cleared = false;
    auto read_one = [&](int idx, uint32_t& out) -> bool {
        if (lua_type(L, idx) == LUA_TNUMBER) {
            const double d = lua_tonumber(L, idx);
            if (!std::isfinite(d) || d < 0.0 || d > 4294967295.0 || d != std::floor(d)) return false;
            out = static_cast<uint32_t>(d);
            return true;
        }
        uint32_t id = 0;
        if (crumblt::luau::read_node_handle_id(L, idx, id)) {
            out = id;
            return true;
        }
        return false;
    };
    if (lua_gettop(L) < base || lua_isnil(L, base)) {
        cleared = true;
    } else if (lua_type(L, base) == LUA_TNUMBER || lua_type(L, base) == LUA_TUSERDATA) {
        uint32_t id = 0;
        if (!read_one(base, id)) {
            luaL_error(L, "ERR_INVALID_ARG Selection:Set expects a valid entity id or node handle");
            return 0;
        }
        ids.push_back(id);
    } else if (lua_istable(L, base)) {
        const int n = static_cast<int>(lua_objlen(L, base));
        if (n > 256) {
            luaL_error(L, "ERR_LIMIT Selection:Set accepts at most 256 entities");
            return 0;
        }
        for (int i = 1; i <= n; ++i) {
            lua_rawgeti(L, base, i);
            uint32_t id = 0;
            const bool ok = read_one(lua_gettop(L), id);
            lua_pop(L, 1);
            if (!ok) {
                luaL_error(L, "ERR_INVALID_ARG Selection:Set expects entity ids or node handles");
                return 0;
            }
            ids.push_back(id);
        }
    } else {
        luaL_error(L, "ERR_INVALID_ARG Selection:Set expects nil, an entity id, a node handle or an array of them");
        return 0;
    }
    if (cleared || ids.empty()) {
        *sel = entt::null;
    } else {
        const auto e = resolve_plugin_entity(*inst->manager, ids.front());
        if (e == entt::null) {
            luaL_error(L, "ERR_INVALID_ARG Selection:Set entity is not part of the open scene");
            return 0;
        }
        *sel = e;
    }
    inst->manager->touch_ui();
    inst->manager->notify_selection_changed();
    return 0;
}

int fn_studio_get_service(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    if (!require_scene_access(L, inst, "GetService")) return 0;
    const int base = arg_start(L);
    std::string name;
    if (lua_gettop(L) < base || !read_string(L, base, name) || name.empty()) {
        luaL_error(L, "ERR_INVALID_ARG GetService expects a service name string");
        return 0;
    }
    const int top = lua_gettop(L);
    lua_getglobal(L, "game");
    if (!lua_istable(L, -1)) {
        lua_settop(L, top);
        luaL_error(L, "ERR_INVALID_STATE game table is unavailable");
        return 0;
    }
    lua_getfield(L, -1, "GetService");
    if (!lua_isfunction(L, -1)) {
        lua_settop(L, top);
        luaL_error(L, "ERR_INVALID_STATE GetService is unavailable");
        return 0;
    }
    lua_pushvalue(L, -2);
    lua_pushlstring(L, name.data(), name.size());
    if (lua_pcall(L, 2, 1, 0) != 0) {
        const char* em = lua_tostring(L, -1);
        const std::string msg = em ? em : "GetService failed";
        lua_settop(L, top);
        luaL_error(L, "%s", msg.c_str());
        return 0;
    }
    return 1;
}

int fn_studio_get_root(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    if (!require_scene_access(L, inst, "GetRoot")) return 0;
    lua_getglobal(L, "game");
    if (!lua_istable(L, -1)) {
        lua_pop(L, 1);
        luaL_error(L, "ERR_INVALID_STATE game table is unavailable");
        return 0;
    }
    return 1;
}

// ---------------------------------------------------------------------------
// Assets
// ---------------------------------------------------------------------------

int fn_assets_list(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    if (!require_scene_read(L, inst, "Assets:List")) return 0;
    const int base = arg_start(L);
    std::string filter;
    if (lua_gettop(L) >= base && !lua_isnil(L, base)) {
        if (!read_string(L, base, filter)) {
            luaL_error(L, "ERR_INVALID_ARG Assets:List filter must be a string");
            return 0;
        }
    }
    const auto names = inst->manager->list_assets(inst->manifest.id, filter);
    lua_newtable(L);
    int i = 1;
    for (const auto& n : names) {
        lua_pushlstring(L, n.data(), n.size());
        lua_rawseti(L, -2, i++);
    }
    return 1;
}

int fn_assets_import(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    if (!require_project_write(L, inst, "Assets:Import")) return 0;
    const int base = arg_start(L);
    std::string path;
    bool use_dialog = false;
    if (lua_gettop(L) < base || lua_isnil(L, base)) {
        use_dialog = true;
    } else if (lua_type(L, base) == LUA_TSTRING) {
        read_string(L, base, path);
        if (path == "dialog") {
            use_dialog = true;
            path.clear();
        }
    } else {
        luaL_error(L, "ERR_INVALID_ARG Assets:Import expects nil, 'dialog' or a picked file path");
        return 0;
    }
    std::string name_hint;
    if (lua_gettop(L) >= base + 1 && lua_istable(L, base + 1)) {
        field_string(L, base + 1, "name", name_hint);
    }
    if (use_dialog) {
        if (!inst->manager->file_pick_hook) {
            luaL_error(L, "ERR_INVALID_STATE host file dialog is not available");
            return 0;
        }
        std::string picked;
        bool ok = false;
        try {
            ok = inst->manager->file_pick_hook("read", "Import Asset", "", picked);
        } catch (...) {
            ok = false;
        }
        if (!ok || picked.empty()) {
            lua_pushnil(L);
            return 1;
        }
        inst->picked_read.insert(picked);
        path = picked;
    } else {
        if (!require_cap(L, inst, "studio_files_read", "Assets:Import")) return 0;
        if (!inst->picked_read.count(path)) {
            luaL_error(L, "ERR_INVALID_ARG Assets:Import path was not picked through studio:PickFile");
            return 0;
        }
    }
    std::string out_name, err;
    if (!inst->manager->import_asset(inst->manifest.id, path, name_hint, out_name, err)) {
        luaL_error(L, "ERR_INVALID_ARG %s", err.c_str());
        return 0;
    }
    lua_pushlstring(L, out_name.data(), out_name.size());
    return 1;
}

// ---------------------------------------------------------------------------
// Editor services: notify, log, dialogs, theme, clipboard, network
// ---------------------------------------------------------------------------

int fn_studio_notify(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    if (!require_ui(L, inst, "Notify")) return 0;
    const int base = arg_start(L);
    std::string text, level;
    if (!read_string(L, base, text) || text.empty()) {
        luaL_error(L, "ERR_INVALID_ARG Notify expects a non-empty message string");
        return 0;
    }
    if (lua_gettop(L) >= base + 1 && !lua_isnil(L, base + 1)) {
        if (!read_string(L, base + 1, level)) {
            luaL_error(L, "ERR_INVALID_ARG Notify level must be 'info', 'warn' or 'error'");
            return 0;
        }
    }
    if (level.empty()) level = "info";
    if (level == "warning") level = "warn";
    if (level != "info" && level != "warn" && level != "error") {
        luaL_error(L, "ERR_INVALID_ARG Notify level must be 'info', 'warn' or 'error'");
        return 0;
    }
    inst->manager->push_notification(inst->manifest.id, text, level);
    return 0;
}

int fn_studio_log(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    const int start = (lua_gettop(L) >= 1 && is_self_table(L, 1)) ? 2 : 1;
    const int top = lua_gettop(L);
    std::string line;
    for (int i = start; i <= top; ++i) {
        if (i > start) line += " ";
        if (lua_type(L, i) == LUA_TSTRING) {
            std::string s;
            read_string(L, i, s);
            line += s;
        } else {
            lua_getglobal(L, "tostring");
            lua_pushvalue(L, i);
            if (lua_pcall(L, 1, 1, 0) == 0) {
                std::string s;
                if (read_string(L, -1, s)) line += s;
                lua_pop(L, 1);
            } else {
                lua_pop(L, 1);
                line += "<value>";
            }
        }
        if (line.size() > 1024) line.resize(1024);
    }
    if (!line.empty()) inst->manager->add_log(*inst, "info", line);
    return 0;
}

int fn_studio_prompt(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    if (!require_ui(L, inst, "Prompt")) return 0;
    const int base = arg_start(L);
    if (lua_gettop(L) < base || !lua_istable(L, base)) {
        luaL_error(L, "ERR_INVALID_ARG Prompt expects a table {title, message, default}");
        return 0;
    }
    std::string title, message, out;
    field_string(L, base, "title", title);
    field_string(L, base, "message", message);
    field_string(L, base, "default", out);
    if (!inst->manager->prompt_hook) {
        luaL_error(L, "ERR_INVALID_STATE host prompt dialog is not available");
        return 0;
    }
    bool ok = false;
    try {
        ok = inst->manager->prompt_hook(io::sanitize_log_text(title, 96),
                                        io::sanitize_log_text(message, 2000), out);
    } catch (...) {
        ok = false;
    }
    if (!ok) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

int fn_studio_confirm(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    if (!require_ui(L, inst, "Confirm")) return 0;
    const int base = arg_start(L);
    if (lua_gettop(L) < base || !lua_istable(L, base)) {
        luaL_error(L, "ERR_INVALID_ARG Confirm expects a table {title, message}");
        return 0;
    }
    std::string title, message;
    field_string(L, base, "title", title);
    field_string(L, base, "message", message);
    if (!inst->manager->confirm_hook) {
        luaL_error(L, "ERR_INVALID_STATE host confirm dialog is not available");
        return 0;
    }
    int rc = 0;
    try {
        rc = inst->manager->confirm_hook(io::sanitize_log_text(title, 96),
                                         io::sanitize_log_text(message, 2000));
    } catch (...) {
        rc = 0;
    }
    lua_pushboolean(L, rc == 1 ? 1 : 0);
    return 1;
}

int fn_studio_get_theme(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    lua_newtable(L);
    auto set = [&](const char* k, const char* v) {
        lua_pushstring(L, v);
        lua_setfield(L, -2, k);
    };
    set("background", "#1e1f22");
    set("surface", "#2b2d31");
    set("surfaceAlt", "#313338");
    set("border", "#3f4147");
    set("text", "#f2f3f5");
    set("textMuted", "#b5bac1");
    set("accent", "#5865f2");
    set("accentText", "#ffffff");
    set("danger", "#f23f42");
    set("warning", "#f0b232");
    set("success", "#3ba55c");
    set("inputBackground", "#1e1f22");
    lua_setreadonly(L, -1, true);
    return 1;
}

int fn_studio_has_capability(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    const int base = arg_start(L);
    std::string cap;
    if (!read_string(L, base, cap) || cap.empty()) {
        luaL_error(L, "ERR_INVALID_ARG HasCapability expects a capability name string");
        return 0;
    }
    lua_pushboolean(L, inst->manager->has_effective_capability(*inst, cap) ? 1 : 0);
    return 1;
}

int fn_studio_http_get(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    if (!require_cap(L, inst, "studio_network", "HttpGet")) return 0;
    const int base = arg_start(L);
    std::string url;
    if (lua_gettop(L) < base || !read_string(L, base, url) || url.empty() || url.size() > 2048) {
        luaL_error(L, "ERR_INVALID_ARG HttpGet expects a URL string of at most 2048 bytes");
        return 0;
    }
    std::string detail;
    if (!crumblt::http::validate_public_https_url(url, detail)) {
        luaL_error(L, "ERR_INVALID_ARG HttpGet: %s",
                   detail.empty() ? "invalid URL" : detail.c_str());
        return 0;
    }
    if (!inst->manager->network_hook) {
        luaL_error(L, "ERR_INVALID_STATE host network transport is not available");
        return 0;
    }
    std::string body, err;
    bool ok = false;
    try {
        ok = inst->manager->network_hook(url, body, err);
    } catch (...) {
        ok = false;
        err = "network request threw";
    }
    if (!ok) {
        const std::string msg = err.empty() ? "network request failed" : err;
        if (msg.rfind("ERR_", 0) == 0) luaL_error(L, "%s", msg.c_str());
        else luaL_error(L, "ERR_INTERNAL %s", msg.c_str());
        return 0;
    }
    if (body.size() > kMaxNetworkBodyBytes) {
        luaL_error(L, "ERR_LIMIT HttpGet response exceeds 1 MiB");
        return 0;
    }
    lua_pushlstring(L, body.data(), body.size());
    return 1;
}

int fn_studio_copy_to_clipboard(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    if (!require_cap(L, inst, "studio_clipboard", "CopyToClipboard")) return 0;
    const int base = arg_start(L);
    std::string text;
    if (lua_gettop(L) < base || !read_string(L, base, text)) {
        luaL_error(L, "ERR_INVALID_ARG CopyToClipboard expects a string");
        return 0;
    }
    if (text.size() > kMaxClipboardBytes) {
        luaL_error(L, "ERR_LIMIT CopyToClipboard text exceeds 256 KiB");
        return 0;
    }
    if (!inst->manager->clipboard_set_hook) {
        luaL_error(L, "ERR_INVALID_STATE host clipboard is not available");
        return 0;
    }
    try {
        inst->manager->clipboard_set_hook(text);
    } catch (...) {
        luaL_error(L, "ERR_INTERNAL clipboard write failed");
        return 0;
    }
    return 0;
}

int fn_studio_get_clipboard(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    if (!require_cap(L, inst, "studio_clipboard", "GetClipboard")) return 0;
    if (!inst->manager->clipboard_get_hook) {
        luaL_error(L, "ERR_INVALID_STATE host clipboard is not available");
        return 0;
    }
    std::string text;
    bool ok = false;
    try {
        ok = inst->manager->clipboard_get_hook(text);
    } catch (...) {
        ok = false;
    }
    if (!ok) {
        lua_pushnil(L);
        return 1;
    }
    if (text.size() > kMaxClipboardBytes) text.resize(kMaxClipboardBytes);
    lua_pushlstring(L, text.data(), text.size());
    return 1;
}

// ---------------------------------------------------------------------------
// Picked-path files and project files
// ---------------------------------------------------------------------------

bool normalize_picked_path(const std::string& in, std::string& out, std::string& error) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path p(in);
    if (in.empty() || !p.is_absolute()) {
        error = "picked path must be absolute";
        return false;
    }
    const fs::file_status st = fs::symlink_status(p, ec);
    if (!ec && fs::is_symlink(st)) {
        error = "picked path is a symlink";
        return false;
    }
#ifdef _WIN32
    const DWORD attrs = GetFileAttributesW(p.wstring().c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
        error = "picked path is a reparse point";
        return false;
    }
#endif
    const fs::path canonical = fs::weakly_canonical(p, ec);
    if (ec || canonical.empty()) {
        error = "cannot resolve picked path";
        return false;
    }
    out = canonical.string();
    return true;
}

int fn_studio_pick_file(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    const int base = arg_start(L);
    std::string title, mode = "read", filter;
    if (lua_gettop(L) >= base && lua_istable(L, base)) {
        field_string(L, base, "title", title);
        field_string(L, base, "mode", mode);
        field_string(L, base, "filter", filter);
    } else if (lua_gettop(L) >= base && lua_type(L, base) == LUA_TSTRING) {
        read_string(L, base, mode);
    }
    if (mode == "save") mode = "write";
    if (mode != "read" && mode != "write") {
        luaL_error(L, "ERR_INVALID_ARG PickFile mode must be 'read' or 'write'");
        return 0;
    }
    if (mode == "write") {
        if (!require_cap(L, inst, "studio_files_write", "PickFile")) return 0;
    } else {
        if (!require_cap(L, inst, "studio_files_read", "PickFile")) return 0;
    }
    if (!inst->manager->file_pick_hook) {
        luaL_error(L, "ERR_INVALID_STATE host file dialog is not available");
        return 0;
    }
    std::string picked;
    bool ok = false;
    try {
        ok = inst->manager->file_pick_hook(mode, io::sanitize_log_text(title, 96),
                                           io::sanitize_log_text(filter, 200), picked);
    } catch (...) {
        ok = false;
    }
    if (!ok || picked.empty()) {
        lua_pushnil(L);
        return 1;
    }
    std::string normalized, nerr;
    if (!normalize_picked_path(picked, normalized, nerr)) {
        lua_pushnil(L);
        return 1;
    }
    if (mode == "write") inst->picked_write.insert(normalized);
    else inst->picked_read.insert(normalized);
    lua_pushlstring(L, normalized.data(), normalized.size());
    return 1;
}

int fn_studio_read_file(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    if (!require_cap(L, inst, "studio_files_read", "ReadFile")) return 0;
    const int base = arg_start(L);
    std::string path;
    if (lua_gettop(L) < base || !read_string(L, base, path) || path.empty()) {
        luaL_error(L, "ERR_INVALID_ARG ReadFile expects a picked file path");
        return 0;
    }
    std::string resolved, nerr;
    if (!normalize_picked_path(path, resolved, nerr) || !inst->picked_read.count(resolved)) {
        luaL_error(L, "ERR_INVALID_ARG ReadFile path was not picked through studio:PickFile");
        return 0;
    }
    std::string data, err;
    if (!io::read_file(resolved, data, &err, kMaxFileBytes)) {
        luaL_error(L, "ERR_INVALID_ARG cannot read file: %s", err.c_str());
        return 0;
    }
    if (data.size() > kMaxFileBytes) {
        luaL_error(L, "ERR_LIMIT file exceeds 1 MiB");
        return 0;
    }
    lua_pushlstring(L, data.data(), data.size());
    return 1;
}

int fn_studio_write_file(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    if (!require_cap(L, inst, "studio_files_write", "WriteFile")) return 0;
    const int base = arg_start(L);
    std::string path, content;
    if (lua_gettop(L) < base + 1 || !read_string(L, base, path) || path.empty() ||
        !read_string(L, base + 1, content)) {
        luaL_error(L, "ERR_INVALID_ARG WriteFile expects (picked_path, string_content)");
        return 0;
    }
    std::string resolved, nerr;
    if (!normalize_picked_path(path, resolved, nerr) || !inst->picked_write.count(resolved)) {
        luaL_error(L, "ERR_INVALID_ARG WriteFile path was not picked through studio:PickFile");
        return 0;
    }
    if (content.size() > kMaxFileBytes) {
        luaL_error(L, "ERR_LIMIT WriteFile content exceeds 1 MiB");
        return 0;
    }
    std::string err;
    if (!io::atomic_write_file(resolved, content, &err)) {
        luaL_error(L, "ERR_INTERNAL cannot write file: %s", err.c_str());
        return 0;
    }
    return 0;
}

bool inspect_project_path_component(const std::filesystem::path& path, bool& exists,
                                       bool& is_dir, bool& is_reparse, std::string& error) {
    exists = false;
    is_dir = false;
    is_reparse = false;
#ifdef _WIN32
    const DWORD attrs = GetFileAttributesW(path.wstring().c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        const DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return true;
        error = "cannot inspect project path component";
        return false;
    }
    exists = true;
    is_reparse = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    return true;
#else
    std::error_code ec;
    const std::filesystem::file_status st = std::filesystem::symlink_status(path, ec);
    if (ec) {
        if (ec == std::errc::no_such_file_or_directory ||
            ec == std::errc::not_a_directory) {
            return true;
        }
        error = "cannot inspect project path component";
        return false;
    }
    if (st.type() == std::filesystem::file_type::not_found) return true;
    exists = true;
    is_reparse = st.type() == std::filesystem::file_type::symlink;
    is_dir = st.type() == std::filesystem::file_type::directory;
    return true;
#endif
}

bool resolve_project_file_path(const std::string& root, const std::string& rel,
                               std::string& out_path, std::string& error) {
    namespace fs = std::filesystem;
    error.clear();
    std::error_code ec;
    const fs::path canon_root = fs::canonical(fs::path(root), ec);
    if (ec || canon_root.empty() || !fs::is_directory(canon_root, ec) || ec) {
        error = "cannot resolve the project root";
        return false;
    }
    const fs::path rel_path(rel);
    const size_t part_count = static_cast<size_t>(std::distance(rel_path.begin(), rel_path.end()));
    if (part_count == 0) {
        error = "project file path is empty";
        return false;
    }
    fs::path current = canon_root;
    size_t index = 0;
    for (const fs::path& part : rel_path) {
        ++index;
        current /= part;
        bool exists = false, is_dir = false, is_reparse = false;
        if (!inspect_project_path_component(current, exists, is_dir, is_reparse, error)) {
            return false;
        }
        if (!exists) break;
        if (is_reparse) {
            error = "project file path traverses a symlink or junction";
            return false;
        }
        if (index < part_count && !is_dir) {
            error = "project file path component is not a directory";
            return false;
        }
        if (index == part_count && is_dir) {
            error = "project file path is a directory";
            return false;
        }
    }
    const fs::path target = fs::weakly_canonical(canon_root / rel_path, ec);
    if (ec || target.empty()) {
        error = "cannot resolve project file path";
        return false;
    }
    const fs::path inside = target.lexically_relative(canon_root);
    if (inside.empty() || inside == "." || inside.is_absolute()) {
        error = "project file path escapes the project root";
        return false;
    }
    for (const fs::path& part : inside) {
        if (part == "..") {
            error = "project file path escapes the project root";
            return false;
        }
    }
    out_path = target.string();
    return true;
}

bool read_project_file_secure(const std::string& path, std::string& out, std::string& error,
                              size_t max_bytes) {
    out.clear();
    error.clear();
#ifdef _WIN32
    const std::wstring wpath = std::filesystem::path(path).wstring();
    HANDLE handle = CreateFileW(wpath.c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        error = "could not open project file";
        return false;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle, &info)) {
        CloseHandle(handle);
        error = "could not inspect project file";
        return false;
    }
    if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        CloseHandle(handle);
        error = "project file is a symlink or junction";
        return false;
    }
    if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        CloseHandle(handle);
        error = "project file is a directory";
        return false;
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(handle, &size) || size.QuadPart < 0) {
        CloseHandle(handle);
        error = "could not measure project file";
        return false;
    }
    if (static_cast<unsigned long long>(size.QuadPart) > max_bytes) {
        CloseHandle(handle);
        error = "project file exceeds 1 MiB";
        return false;
    }
    out.resize(static_cast<size_t>(size.QuadPart));
    size_t total = 0;
    while (total < out.size()) {
        const DWORD want = static_cast<DWORD>(
            std::min<size_t>(out.size() - total, 1024u * 1024u));
        DWORD got = 0;
        if (!ReadFile(handle, out.data() + total, want, &got, nullptr)) {
            CloseHandle(handle);
            out.clear();
            error = "failed while reading project file";
            return false;
        }
        if (got == 0) break;
        total += static_cast<size_t>(got);
    }
    CloseHandle(handle);
    out.resize(total);
    return true;
#else
    int flags = O_RDONLY;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    const int fd = ::open(path.c_str(), flags);
    if (fd < 0) {
        error = (errno == ELOOP) ? "project file is a symlink" : "could not open project file";
        return false;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        error = "project file is not a regular file";
        return false;
    }
    if (st.st_size < 0 || static_cast<uint64_t>(st.st_size) > max_bytes) {
        ::close(fd);
        error = "project file exceeds 1 MiB";
        return false;
    }
    out.resize(static_cast<size_t>(st.st_size));
    size_t total = 0;
    while (total < out.size()) {
        const ssize_t n = ::read(fd, out.data() + total, out.size() - total);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            out.clear();
            error = "failed while reading project file";
            return false;
        }
        if (n == 0) break;
        total += static_cast<size_t>(n);
    }
    ::close(fd);
    out.resize(total);
    return true;
#endif
}

bool read_project_file_args(lua_State* L, PluginInstance* inst, std::string& rel,
                            std::string& path, bool& ok) {
    ok = false;
    const int base = arg_start(L);
    if (lua_gettop(L) < base || !read_string(L, base, rel) || rel.empty()) {
        luaL_error(L, "ERR_INVALID_ARG expected a relative project file path");
        return false;
    }
    std::string perr;
    if (!is_valid_relative_path(rel, &perr)) {
        luaL_error(L, "ERR_INVALID_ARG invalid project file path: %s", perr.c_str());
        return false;
    }
    const std::string& root = inst->manager->project_root();
    if (root.empty()) {
        luaL_error(L, "ERR_INVALID_STATE no project is open");
        return false;
    }
    std::string rerr;
    if (!resolve_project_file_path(root, rel, path, rerr)) {
        luaL_error(L, "ERR_INVALID_ARG invalid project file path: %s", rerr.c_str());
        return false;
    }
    ok = true;
    return true;
}

int fn_studio_read_project_file(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    if (!require_project_write(L, inst, "ReadProjectFile")) return 0;
    std::string rel, path;
    bool ok = false;
    if (!read_project_file_args(L, inst, rel, path, ok) || !ok) return 0;
    std::string data, err;
    if (!read_project_file_secure(path, data, err, kMaxFileBytes)) {
        if (err.find("exceeds 1 MiB") != std::string::npos) {
            luaL_error(L, "ERR_LIMIT project file exceeds 1 MiB");
            return 0;
        }
        lua_pushnil(L);
        return 1;
    }
    lua_pushlstring(L, data.data(), data.size());
    return 1;
}

int fn_studio_write_project_file(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    if (!require_project_write(L, inst, "WriteProjectFile")) return 0;
    std::string rel, path;
    bool ok = false;
    if (!read_project_file_args(L, inst, rel, path, ok) || !ok) return 0;
    const int base = arg_start(L);
    std::string content;
    if (lua_gettop(L) < base + 1 || !read_string(L, base + 1, content)) {
        luaL_error(L, "ERR_INVALID_ARG WriteProjectFile expects (relative_path, string_content)");
        return 0;
    }
    if (content.size() > kMaxFileBytes) {
        luaL_error(L, "ERR_LIMIT WriteProjectFile content exceeds 1 MiB");
        return 0;
    }
    const std::string parent = std::filesystem::path(path).parent_path().string();
    if (!parent.empty()) io::ensure_directory(parent);
    std::string after_err;
    if (!resolve_project_file_path(inst->manager->project_root(), rel, path, after_err)) {
        luaL_error(L, "ERR_INVALID_ARG invalid project file path: %s", after_err.c_str());
        return 0;
    }
    std::string err;
    if (!io::atomic_write_file(path, content, &err)) {
        luaL_error(L, "ERR_INTERNAL cannot write project file: %s", err.c_str());
        return 0;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Undo scopes
// ---------------------------------------------------------------------------

int fn_studio_begin_undo(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    if (!require_cap(L, inst, "studio_scene_write", "BeginUndo")) return 0;
    const int base = arg_start(L);
    std::string label;
    if (lua_gettop(L) >= base && lua_type(L, base) == LUA_TSTRING) read_string(L, base, label);
    inst->manager->begin_undo(label, inst->state_key);
    return 0;
}

int fn_studio_end_undo(lua_State* L) {
    LuauSandbox* sb = up_sb(L);
    PluginInstance* inst = need_inst(L, sb);
    if (!inst) return 0;
    if (!require_cap(L, inst, "studio_scene_write", "EndUndo")) return 0;
    inst->manager->end_undo(inst->state_key);
    return 0;
}

// ---------------------------------------------------------------------------
// Installation
// ---------------------------------------------------------------------------

void push_api_marker(lua_State* L, const char* kind) {
    lua_pushstring(L, kind);
    lua_setfield(L, -2, "__studio_api");
}

void push_studio_table(lua_State* L, LuauSandbox* sb) {
    lua_newtable(L);
    push_api_marker(L, "studio");

    // Toolbar
    lua_newtable(L);
    push_api_marker(L, "toolbar");
    push_cfunc(L, sb, fn_toolbar_add_button, "AddButton");
    lua_setfield(L, -2, "AddButton");
    lua_setreadonly(L, -1, true);
    lua_setfield(L, -2, "Toolbar");

    // Menus
    lua_newtable(L);
    push_api_marker(L, "menus");
    push_cfunc(L, sb, fn_menus_add_item, "AddItem");
    lua_setfield(L, -2, "AddItem");
    lua_setreadonly(L, -1, true);
    lua_setfield(L, -2, "Menus");

    // Selection (with the unified signal API bound to SelectionChanged)
    lua_newtable(L);
    push_api_marker(L, "selection");
    push_cfunc(L, sb, fn_selection_get, "Get");
    lua_setfield(L, -2, "Get");
    push_cfunc(L, sb, fn_selection_set, "Set");
    lua_setfield(L, -2, "Set");
    lua_pushlightuserdata(L, sb);
    lua_pushstring(L, "SelectionChanged");
    lua_pushcclosure(L, fn_signal_connect, "Connect", 2);
    lua_setfield(L, -2, "Connect");
    lua_pushlightuserdata(L, sb);
    lua_pushstring(L, "SelectionChanged");
    lua_pushcclosure(L, fn_signal_once, "Once", 2);
    lua_setfield(L, -2, "Once");
    lua_pushlightuserdata(L, sb);
    lua_pushstring(L, "SelectionChanged");
    lua_pushcclosure(L, fn_signal_wait, "Wait", 2);
    lua_setfield(L, -2, "Wait");
    lua_setreadonly(L, -1, true);
    lua_setfield(L, -2, "Selection");

    // Assets
    lua_newtable(L);
    push_api_marker(L, "assets");
    push_cfunc(L, sb, fn_assets_list, "List");
    lua_setfield(L, -2, "List");
    push_cfunc(L, sb, fn_assets_import, "Import");
    lua_setfield(L, -2, "Import");
    lua_setreadonly(L, -1, true);
    lua_setfield(L, -2, "Assets");

    // Functions
    struct Entry { const char* name; lua_CFunction fn; };
    static const Entry kFns[] = {
        {"CreatePanel", fn_studio_create_panel},
        {"GetService", fn_studio_get_service},
        {"GetRoot", fn_studio_get_root},
        {"Notify", fn_studio_notify},
        {"Log", fn_studio_log},
        {"Prompt", fn_studio_prompt},
        {"Confirm", fn_studio_confirm},
        {"GetTheme", fn_studio_get_theme},
        {"HasCapability", fn_studio_has_capability},
        {"HttpGet", fn_studio_http_get},
        {"CopyToClipboard", fn_studio_copy_to_clipboard},
        {"GetClipboard", fn_studio_get_clipboard},
        {"PickFile", fn_studio_pick_file},
        {"ReadFile", fn_studio_read_file},
        {"WriteFile", fn_studio_write_file},
        {"ReadProjectFile", fn_studio_read_project_file},
        {"WriteProjectFile", fn_studio_write_project_file},
        {"BeginUndo", fn_studio_begin_undo},
        {"EndUndo", fn_studio_end_undo},
    };
    for (const auto& e : kFns) {
        push_cfunc(L, sb, e.fn, e.name);
        lua_setfield(L, -2, e.name);
    }

    // Signals: exposed on studio directly and grouped under studio.Signals.
    static const char* const kSignals[] = {
        "RoomOpened", "RoomClosed", "SelectionChanged", "PlayModeStarted", "PlayModeStopped"};
    lua_newtable(L);
    const int signals_idx = lua_gettop(L);
    for (const char* sig : kSignals) {
        push_signal_table(L, sb, sig);
        lua_pushvalue(L, -1);
        lua_setfield(L, signals_idx, sig);         // studio.Signals.<Signal>
        lua_setfield(L, signals_idx - 1, sig);     // studio.<Signal>
    }
    lua_setreadonly(L, -1, true);
    lua_setfield(L, -2, "Signals");

    lua_setreadonly(L, -1, true);
}

void push_plugin_table(lua_State* L, LuauSandbox* sb, PluginInstance& inst) {
    lua_newtable(L);
    push_api_marker(L, "plugin");
    auto set_str = [&](const char* k, const std::string& v) {
        lua_pushlstring(L, v.data(), v.size());
        lua_setfield(L, -2, k);
    };
    set_str("Id", inst.manifest.id);
    set_str("Name", inst.manifest.name.empty() ? inst.manifest.id : inst.manifest.name);
    set_str("Version", inst.manifest.version);
    set_str("Description", inst.manifest.description);
    set_str("Author", inst.manifest.author);
    set_str("Scope", inst.scope);
    push_cfunc(L, sb, fn_plugin_get_setting, "GetSetting");
    lua_setfield(L, -2, "GetSetting");
    push_cfunc(L, sb, fn_plugin_set_setting, "SetSetting");
    lua_setfield(L, -2, "SetSetting");
    lua_setreadonly(L, -1, true);
}

} // namespace

void install_studio_plugin_api(lua_State* L, crumblt::luau::LuauSandbox* sb) {
    if (!L || !sb) return;
    PluginInstance* inst = sb->host_ctx.plugin_instance;
    if (!inst) return;
    const int top = lua_gettop(L);
    push_plugin_table(L, sb, *inst);
    lua_setglobal(L, "plugin");
    push_studio_table(L, sb);
    lua_setglobal(L, "studio");
    lua_settop(L, top);
}

} // namespace crumblt::studio_plugins
