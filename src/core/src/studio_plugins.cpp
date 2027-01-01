#include "crumblt/core/studio_plugins.hpp"

#include "crumblt/core/ecs/snapshot.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/logger.hpp"
#include "crumblt/core/luau_sandbox.hpp"
#include "crumblt/core/luau_stdlib.hpp"
#include "crumblt/core/sha256.hpp"

#include <lua.h>
#include <lualib.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <system_error>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace crumblt::studio_plugins {

namespace fs = std::filesystem;
using crumblt::json::Value;
using crumblt::luau::LuauSandbox;

namespace {

int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::string lower_copy(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

std::string join_set(const std::set<std::string>& items, const char* sep = ",") {
    std::string out;
    for (const auto& s : items) {
        if (!out.empty()) out += sep;
        out += s;
    }
    return out;
}

bool parse_json_text(const std::string& text, Value& out) {
    std::string err;
    return Value::parse(text, out, err);
}

bool has_global_function(LuauSandbox* sb, const char* name) {
    if (!sb || !sb->L || !name) return false;
    lua_getglobal(sb->L, name);
    const bool ok = lua_isfunction(sb->L, -1) != 0;
    lua_pop(sb->L, 1);
    return ok;
}

void drain_output_to_logs(PluginManager& mgr, PluginInstance& inst) {
    if (!inst.sandbox) return;
    std::vector<LuauSandbox::OutputLine> lines;
    inst.sandbox->drain_output(lines);
    for (const auto& line : lines) {
        const char* level = line.level >= 2 ? "error" : (line.level == 1 ? "warn" : "info");
        mgr.add_log(inst, level, line.text);
    }
}

fs::path record_path(const fs::path& sdir, const std::string& id) {
    return sdir / ".records" / (id + ".json");
}

bool read_plugin_record(const fs::path& sdir, const std::string& id, std::string& hash,
                        std::string& version, bool& dev) {
    std::string text;
    if (!io::read_file(record_path(sdir, id), text, nullptr, 64u * 1024u)) return false;
    Value root;
    if (!parse_json_text(text, root) || !root.is_object()) return false;
    const Value* h = root.find("hash");
    const Value* v = root.find("version");
    const Value* d = root.find("dev");
    if (!h || !h->is_string()) return false;
    hash = h->as_string();
    version = (v && v->is_string()) ? v->as_string() : std::string();
    dev = (d && d->is_bool()) ? d->as_bool() : false;
    return !hash.empty();
}

bool write_plugin_record(const fs::path& sdir, const std::string& id, const std::string& hash,
                         const std::string& version, bool dev, std::string& error) {
    const fs::path rec_dir = sdir / ".records";
    io::ensure_directory(rec_dir);
    Value rec = Value::make_object();
    rec["hash"] = Value::make_string(hash);
    rec["version"] = Value::make_string(version);
    rec["dev"] = Value::make_bool(dev);
    return io::atomic_write_file(record_path(sdir, id), rec.dump(), &error);
}

// Newest write timestamp in a package directory, as raw ticks. On Windows
// this uses the Win32 100 ns FILETIME because MinGW's std::filesystem
// last_write_time here only has 1 s resolution, which would hide edits made
// in the same second as a reload.
uint64_t latest_mtime(const fs::path& dir) {
    std::error_code ec;
    uint64_t latest = 0;
    bool any = false;
    if (!fs::exists(dir, ec)) return 0;
    for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
         it != end; it.increment(ec)) {
        if (ec) break;
        if (!it->is_regular_file(ec)) continue;
#ifdef _WIN32
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        const std::wstring wpath = it->path().wstring();
        if (!GetFileAttributesExW(wpath.c_str(), GetFileExInfoStandard, &fad)) continue;
        const uint64_t t = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                           static_cast<uint64_t>(fad.ftLastWriteTime.dwLowDateTime);
#else
        const auto t = static_cast<uint64_t>(it->last_write_time(ec).time_since_epoch().count());
        if (ec) continue;
#endif
        if (!any || t > latest) { latest = t; any = true; }
    }
    return latest;
}

std::string file_stem(const std::string& rel) {
    const fs::path p(rel);
    return p.stem().string();
}

bool copy_package_files(const fs::path& source_dir, const std::vector<std::string>& files,
                        const fs::path& dest_dir, std::string& error) {
    std::error_code ec;
    for (const auto& rel : files) {
        const fs::path target = dest_dir / fs::path(rel);
        if (target.has_parent_path()) {
            fs::create_directories(target.parent_path(), ec);
            if (ec) { error = "cannot create package directory: " + ec.message(); return false; }
        }
        fs::copy_file(source_dir / fs::path(rel), target, fs::copy_options::overwrite_existing, ec);
        if (ec) { error = "cannot copy '" + rel + "': " + ec.message(); return false; }
    }
    return true;
}

std::vector<std::string> split_command_line(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    bool in_quotes = false;
    bool started = false;
    for (char c : line) {
        if (c == '"') {
            in_quotes = !in_quotes;
            started = true;
            continue;
        }
        if (!in_quotes && (c == ' ' || c == '\t' || c == '\r' || c == '\n')) {
            if (started) {
                out.push_back(cur);
                cur.clear();
                started = false;
            }
            continue;
        }
        cur.push_back(c);
        started = true;
    }
    if (started) out.push_back(cur);
    return out;
}

} // namespace

PluginManager::PluginManager() = default;
PluginManager::~PluginManager() = default;

// ---------------------------------------------------------------------------
// Configuration and state
// ---------------------------------------------------------------------------

bool PluginManager::configure(const std::string& config_dir, const std::string& project_root,
                              std::string& error) {
    error.clear();
    const std::string cfg = io::trim_copy(config_dir);
    if (cfg.empty()) {
        error = "plugin manager requires a config directory";
        return false;
    }
    std::error_code ec;
    config_dir_ = fs::absolute(fs::path(cfg), ec).lexically_normal().string();
    if (ec) {
        error = "cannot resolve plugin config directory: " + ec.message();
        return false;
    }
    std::string derr;
    if (!io::ensure_directory(fs::path(config_dir_), &derr)) {
        error = "cannot create plugin config directory: " + derr;
        return false;
    }
    project_root_.clear();
    asset_dir_.clear();
    const std::string proj = io::trim_copy(project_root);
    if (!proj.empty()) {
        std::error_code pec;
        project_root_ = fs::absolute(fs::path(proj), pec).lexically_normal().string();
        if (!pec) asset_dir_ = (fs::path(project_root_) / "assets").string();
    }
    configured_ = true;
    load_state();
    return true;
}

std::string PluginManager::project_hash() const {
    if (project_root_.empty()) return "";
    const std::string lowered = io::ascii_lower(fs::path(project_root_).lexically_normal().generic_string());
    return crumblt::crypto::sha256_hex(lowered).substr(0, 16);
}

std::string PluginManager::state_key_for(bool project_scope, const std::string& id) const {
    if (project_scope) return "project:" + project_hash() + ":" + id;
    return "user:" + id;
}

fs::path PluginManager::scope_dir(bool project_scope) const {
    if (project_scope) return fs::path(project_root_) / "plugins";
    return fs::path(config_dir_) / "plugins";
}

PluginManager::StateEntry& PluginManager::state_for(const std::string& key) {
    return state_[key];
}

void PluginManager::load_state() {
    state_.clear();
    if (config_dir_.empty()) return;
    const fs::path path = fs::path(config_dir_) / "plugin_state.json";
    std::string text;
    if (!io::read_file(path, text, nullptr, 4u * 1024u * 1024u)) return;
    Value root;
    if (!parse_json_text(text, root) || !root.is_object()) {
        std::cerr << "[StudioPlugins] plugin_state.json is corrupt; starting with empty plugin state\n";
        return;
    }
    const Value* version = root.find("version");
    if (!version || !version->is_number() || version->as_int64() != 1) {
        std::cerr << "[StudioPlugins] unsupported plugin_state.json version; starting with empty plugin state\n";
        return;
    }
    const Value* plugins = root.find("plugins");
    if (!plugins || !plugins->is_object()) return;
    for (const auto& kv : plugins->as_object()) {
        if (!kv.second.is_object()) continue;
        StateEntry entry;
        if (const Value* e = kv.second.find("enabled"); e && e->is_bool()) entry.enabled = e->as_bool();
        if (const Value* d = kv.second.find("dev"); d && d->is_bool()) entry.dev = d->as_bool();
        if (const Value* g = kv.second.find("granted"); g && g->is_array()) {
            for (const auto& item : g->as_array()) {
                if (item.is_string()) entry.granted.insert(item.as_string());
            }
        }
        if (const Value* s = kv.second.find("settings"); s && s->is_object()) {
            for (const auto& skv : s->as_object()) entry.settings[skv.first] = skv.second;
        }
        state_[kv.first] = std::move(entry);
    }
}

void PluginManager::save_state() {
    if (!configured_ || config_dir_.empty()) return;
    Value root = Value::make_object();
    root["version"] = Value::make_integer(1);
    Value plugins = Value::make_object();
    for (const auto& kv : state_) {
        Value entry = Value::make_object();
        entry["enabled"] = Value::make_bool(kv.second.enabled);
        entry["dev"] = Value::make_bool(kv.second.dev);
        Value granted = Value::make_array();
        for (const auto& cap : kv.second.granted) granted.push_back(Value::make_string(cap));
        entry["granted"] = std::move(granted);
        Value settings = Value::make_object();
        for (const auto& skv : kv.second.settings) settings[skv.first] = skv.second;
        entry["settings"] = std::move(settings);
        plugins[kv.first] = std::move(entry);
    }
    root["plugins"] = std::move(plugins);
    std::string err;
    if (!io::atomic_write_file(fs::path(config_dir_) / "plugin_state.json", root.dump(2), &err)) {
        std::cerr << "[StudioPlugins] failed to write plugin_state.json: " << err << "\n";
    }
}

void PluginManager::persist_state() { save_state(); }

bool PluginManager::set_plugin_setting(PluginInstance& inst, const std::string& key,
                                       const crumblt::json::Value* value, std::string& error) {
    error.clear();
    if (key.empty() || key.size() > 64) {
        error = "ERR_INVALID_ARG setting key must be a non-empty string of at most 64 bytes";
        return false;
    }
    std::map<std::string, Value> candidate = inst.settings;
    if (value == nullptr) candidate.erase(key);
    else candidate[key] = *value;
    Value obj = Value::make_object();
    for (const auto& kv : candidate) obj[kv.first] = kv.second;
    if (obj.dump().size() > kMaxSettingBytes) {
        error = "ERR_LIMIT plugin settings exceed 16384 bytes";
        return false;
    }
    inst.settings = std::move(candidate);
    StateEntry& se = state_for(inst.state_key);
    se.settings = inst.settings;
    se.dev = inst.dev;
    persist_state();
    touch_ui();
    return true;
}

// ---------------------------------------------------------------------------
// Scene binding, capabilities, helpers
// ---------------------------------------------------------------------------

void PluginManager::set_scene(crumblt::Registry* registry,
                              std::unordered_map<uint32_t, entt::entity>* id_to_entity,
                              uint32_t* next_id, entt::entity* selected, bool* play_active) {
    registry_ = registry;
    id_to_entity_ = id_to_entity;
    next_entity_id_ = next_id;
    selected_entity_ = selected;
    play_active_ = play_active;
}

bool PluginManager::has_effective_capability(const PluginInstance& inst, const std::string& cap) const {
    if (!is_plugin_capability(cap)) return false;
    return inst.declared.count(cap) != 0 && inst.granted.count(cap) != 0 &&
           inst.manifest.deny.count(cap) == 0;
}

bool PluginManager::check_capability(PluginInstance& inst, const std::string& cap,
                                     const std::string& action, std::string& error) {
    if (has_effective_capability(inst, cap)) return true;
    if (inst.denied_once.insert(cap).second) {
        add_log(inst, "warn", "capability denied: " + cap + (action.empty() ? "" : " (action: " + action + ")"));
    }
    error = "ERR_CAPABILITY capability denied: " + cap;
    return false;
}

std::string PluginManager::alloc_handle(const char* prefix) {
    return std::string(prefix) + "_" + std::to_string(++handle_counter_);
}

void PluginManager::touch_ui() { ++ui_revision_; }

std::unordered_set<std::string> PluginManager::sandbox_capabilities(const PluginInstance& inst) const {
    std::unordered_set<std::string> caps;
    const bool read = has_effective_capability(inst, "studio_scene_read");
    const bool write = has_effective_capability(inst, "studio_scene_write");
    const bool playing = play_active() || play_active_manual_;
    if (read || write) {
        for (const char* c : {"hierarchy_read", "scene_query", "attributes", "read_component",
                              "read_transform", "identity", "log"}) {
            caps.insert(c);
        }
    }
    if (write && !playing) {
        for (const char* c : {"hierarchy_write", "spawn_prop", "set_transform", "destroy_entity",
                              "clone_entity", "write_component", "call_scripts", "instance_events"}) {
            caps.insert(c);
        }
    }
    return caps;
}

PluginInstance* PluginManager::find(const std::string& id) {
    for (auto& inst : instances_) {
        if (inst && inst->manifest.id == id) return inst.get();
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Undo + scene snapshots
// ---------------------------------------------------------------------------

std::string PluginManager::snapshot_scene() {
    if (!registry_) return std::string();
    const WorldSnapshot snap = WorldSnapshot::capture(*registry_, 0, "studio");
    return snap.to_json();
}

bool PluginManager::restore_scene(const std::string& snapshot_json, std::string& error) {
    if (!registry_) { error = "no scene is attached to the plugin manager"; return false; }
    WorldSnapshot snap;
    if (!WorldSnapshot::from_json(snapshot_json, snap)) {
        error = "failed to parse undo snapshot";
        return false;
    }
    snap.apply_to(*registry_);
    internal_idmap_.clear();
    internal_next_id_ = 500;
    if (selected_entity_ && *selected_entity_ != entt::null && !registry_->valid(*selected_entity_)) {
        *selected_entity_ = entt::null;
    }
    return true;
}

void PluginManager::begin_undo(const std::string& label, const std::string& owner) {
    std::string clean = io::sanitize_log_text(label, 96);
    if (clean.empty()) clean = "plugin edit";
    if (hook_depth_ > 0) {
        manual_undo_label_ = clean;
        return;
    }
    if (in_undo_scope_) return;
    undo_scope_before_ = registry_ ? snapshot_scene() : std::string();
    in_undo_scope_ = true;
    manual_undo_label_ = clean;
    manual_undo_owner_ = owner;
}

void PluginManager::end_undo(const std::string& owner) {
    if (!in_undo_scope_ || hook_depth_ > 0) return;
    // Only the plugin that opened the manual transaction may close it.
    if (!owner.empty() && !manual_undo_owner_.empty() && owner != manual_undo_owner_) return;
    in_undo_scope_ = false;
    if (registry_ && !undo_scope_before_.empty()) {
        const std::string after = snapshot_scene();
        if (after != undo_scope_before_) {
            undo_stack_.push_back(UndoEntry{manual_undo_label_.empty() ? "plugin edit" : manual_undo_label_,
                                            undo_scope_before_});
            if (undo_stack_.size() > 256) undo_stack_.erase(undo_stack_.begin());
        }
    }
    undo_scope_before_.clear();
    manual_undo_label_.clear();
    manual_undo_owner_.clear();
}

bool PluginManager::undo_last(std::string& error) {
    if (undo_stack_.empty()) { error = "nothing to undo"; return false; }
    UndoEntry entry = std::move(undo_stack_.back());
    undo_stack_.pop_back();
    if (!restore_scene(entry.snapshot_json, error)) return false;
    touch_ui();
    return true;
}

// ---------------------------------------------------------------------------
// Discovery
// ---------------------------------------------------------------------------

void PluginManager::scan() {
    if (!configured_) return;
    for (size_t i = instances_.size(); i-- > 0;) {
        unload_instance(*instances_[i], true);
    }
    instances_.clear();
    load_state();
    std::vector<std::shared_ptr<PluginInstance>> found;
    for (int scope_index = 0; scope_index < 2; ++scope_index) {
        const bool project = scope_index == 1;
        if (project && project_root_.empty()) continue;
        const fs::path sdir = scope_dir(project);
        std::error_code ec;
        if (!fs::exists(sdir, ec) || !fs::is_directory(sdir, ec)) continue;
        std::vector<std::string> names;
        for (fs::directory_iterator it(sdir, ec), end; it != end; it.increment(ec)) {
            if (ec) break;
            std::error_code dec;
            if (!it->is_directory(dec)) continue;
            const std::string name = it->path().filename().string();
            if (name.empty() || name[0] == '.') continue;
            names.push_back(name);
        }
        std::sort(names.begin(), names.end());
        for (const auto& name : names) {
            const fs::path dir = sdir / name;
            auto inst = std::make_shared<PluginInstance>();
            inst->manager = this;
            inst->scope = project ? "project" : "user";
            inst->package_dir = dir.string();
            PluginManifest manifest;
            std::string hash, verr;
            const bool valid = validate_plugin_directory(dir, manifest, hash, verr);
            if (!valid) {
                manifest = PluginManifest{};
                manifest.valid = false;
                manifest.id = name;
                manifest.name = name;
                manifest.version = "-";
                manifest.studio_api = "1";
                manifest.entry.clear();
                inst->manifest = manifest;
                inst->package_ok = false;
                inst->status = "error";
                inst->last_error = verr.empty() ? "invalid plugin package" : verr;
                inst->state_key = state_key_for(project, name);
                StateEntry& se = state_for(inst->state_key);
                inst->granted = se.granted;
                inst->settings = se.settings;
                found.push_back(inst);
                continue;
            }
            inst->manifest = manifest;
            inst->declared = manifest.capabilities;
            inst->content_hash = hash;
            const std::string key = state_key_for(project, manifest.id);
            inst->state_key = key;
            std::string rhash, rversion;
            bool rdev = false;
            const bool have_rec = read_plugin_record(sdir, manifest.id, rhash, rversion, rdev);
            inst->dev = have_rec ? rdev : false;
            StateEntry& se = state_for(key);
            inst->granted = se.granted;
            inst->settings = se.settings;
            se.dev = inst->dev;
            bool declared_subset = true;
            for (const auto& cap : inst->declared) {
                if (!inst->granted.count(cap)) { declared_subset = false; break; }
            }
            inst->needs_consent = !declared_subset;
            if (!have_rec) {
                inst->package_ok = false;
                inst->status = "error";
                inst->last_error = "plugin install record is missing; reinstall the plugin";
            } else if (!inst->dev && rhash != hash) {
                inst->package_ok = false;
                inst->status = "error";
                inst->last_error = "plugin content hash mismatch (package was modified or corrupted); reinstall the plugin";
            } else if (!declared_subset) {
                inst->status = "consent_required";
            } else if (se.enabled) {
                inst->status = "enabled";
            } else {
                inst->status = "disabled";
            }
            found.push_back(inst);
        }
    }
    std::map<std::string, int> counts;
    for (const auto& inst : found) counts[inst->manifest.id]++;
    for (auto& inst : found) {
        if (counts[inst->manifest.id] > 1) {
            inst->status = "duplicate";
            inst->enabled = false;
            inst->last_error = "duplicate plugin id '" + inst->manifest.id +
                               "' is installed more than once; remove or rename one of the packages";
        }
    }
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) {
        if (a->manifest.id != b->manifest.id) return a->manifest.id < b->manifest.id;
        return a->scope < b->scope;
    });
    instances_ = std::move(found);
    touch_ui();
}

// ---------------------------------------------------------------------------
// Runtime creation / teardown
// ---------------------------------------------------------------------------

std::unique_ptr<LuauSandbox> PluginManager::create_sandbox(PluginInstance& inst, std::string& error) {
    error.clear();
    auto sb = std::make_unique<LuauSandbox>();
    inst.sandbox_caps = sandbox_capabilities(inst);
    inst.denied_once.clear();
    inst.picked_read.clear();
    inst.picked_write.clear();
    const bool playing = play_active_manual_ || (play_active_ && *play_active_);
    inst.play_blocked = playing && has_effective_capability(inst, "studio_scene_write");
    const PluginLimits& lim = inst.manifest.limits;
    const size_t mem = std::min<size_t>(std::max<size_t>(static_cast<size_t>(lim.memory_bytes),
                                                         crumblt::luau::kMinMemoryLimitBytes),
                                        crumblt::luau::kMaxMemoryLimitBytes);
    const std::string script_id = "plugin:" + inst.manifest.id;
    auto* map = id_to_entity_ ? id_to_entity_ : &internal_idmap_;
    uint32_t* next_id = next_entity_id_ ? next_entity_id_ : &internal_next_id_;
    if (!sb->init(nullptr, lim.instruction_budget, mem, registry_, map, next_id, &inst.sandbox_caps,
                  nullptr, script_id, ++generation_counter_, true, 0, 256)) {
        error = sb->last_error.empty() ? "failed to initialize plugin sandbox" : sb->last_error;
        return nullptr;
    }
    sb->host_ctx.plugin_instance = &inst;
    sb->host_ctx.script_context = "Studio";
    sb->caller_context = "Studio";
    sb->host_ctx.max_coroutines = lim.max_coroutines;
    sb->host_ctx.log_limiter.set_limits(lim.log_lines_per_sec, 1.0);
    install_studio_plugin_api(sb->L, sb.get());
    return sb;
}

bool PluginManager::create_runtime(PluginInstance& inst, bool call_enable, std::string& error) {
    error.clear();
    unload_instance(inst, false);
    std::string serr;
    auto sb = create_sandbox(inst, serr);
    if (!sb) { error = serr; return false; }

    {
        std::error_code ec;
        const fs::path root(inst.package_dir);
        std::vector<std::pair<std::string, fs::path>> mods;
        if (fs::exists(root, ec) && fs::is_directory(root, ec)) {
            for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
                 it != end; it.increment(ec)) {
                if (ec) break;
                if (!it->is_regular_file(ec)) continue;
                std::error_code rec_ec;
                const std::string rel = fs::relative(it->path(), root, rec_ec).generic_string();
                if (rec_ec || rel == inst.manifest.entry) continue;
                const std::string ext = lower_copy(it->path().extension().string());
                if (ext != ".luau" && ext != ".lua") continue;
                mods.emplace_back(rel, it->path());
            }
        }
        std::sort(mods.begin(), mods.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (const auto& m : mods) {
            std::string src, rerr;
            if (!io::read_file(m.second, src, &rerr, kMaxPackageBytes)) {
                error = "cannot read plugin module '" + m.first + "': " + rerr;
                return false;
            }
            crumblt::luau::ModuleSource ms;
            ms.name = file_stem(m.first);
            ms.path = m.first;
            ms.runtime = "luau";
            ms.source = std::move(src);
            ms.entity_id = 0;
            ms.service.clear();
            sb->register_module(ms);
        }
    }

    std::string entry_src, rerr;
    const fs::path entry_path = fs::path(inst.package_dir) / fs::path(inst.manifest.entry);
    if (!io::read_file(entry_path, entry_src, &rerr, kMaxPackageBytes)) {
        error = "cannot read plugin entry: " + rerr;
        return false;
    }
    const std::string mod_name = "plugin:" + inst.manifest.id + "/" + inst.manifest.entry;
    // Assign before running the entry chunk so active_inst() can verify that
    // API calls come from the current sandbox (and reject stale closures from
    // a previous instance) while still allowing top-level plugin setup.
    inst.sandbox = std::move(sb);
    if (!inst.sandbox->load_source(entry_src, mod_name, false)) {
        error = inst.sandbox->last_error.empty() ? "plugin entry failed to load"
                                                 : inst.sandbox->last_error;
        inst.sandbox.reset();
        return false;
    }
    drain_output_to_logs(*this, inst);

    if (call_enable && has_global_function(inst.sandbox.get(), "on_enable")) {
        std::string herr;
        if (!raw_call(inst, "on_enable", "", false, herr)) {
            error = herr.empty() ? "on_enable failed" : herr;
            unload_instance(inst, false);
            return false;
        }
    }
    return true;
}

void PluginManager::clear_runtime_ui(PluginInstance& inst, lua_State* L) {
    if (L) {
        for (auto& kv : inst.signal_listeners) {
            for (auto& listener : kv.second) {
                if (listener.first != 0) lua_unref(L, listener.first);
            }
        }
        for (auto& kv : inst.ui_callbacks) {
            if (kv.second != 0) lua_unref(L, kv.second);
        }
        for (auto& panel : inst.panels) {
            if (panel.on_event_ref != 0) lua_unref(L, panel.on_event_ref);
        }
        for (auto& item : inst.toolbar) {
            if (item.on_click_ref != 0) lua_unref(L, item.on_click_ref);
        }
        for (auto& item : inst.menus) {
            if (item.on_click_ref != 0) lua_unref(L, item.on_click_ref);
        }
    }
    inst.signal_listeners.clear();
    inst.signal_waiters.clear();
    inst.ui_callbacks.clear();
    inst.panels.clear();
    inst.toolbar.clear();
    inst.menus.clear();
    touch_ui();
}

void PluginManager::unload_instance(PluginInstance& inst, bool call_hooks) {
    if (inst.sandbox) {
        if (call_hooks) {
            for (const char* hook : {"on_disable", "on_unload"}) {
                if (!inst.sandbox) break;
                if (has_global_function(inst.sandbox.get(), hook)) {
                    std::string err;
                    (void)raw_call(inst, hook, "", false, err);
                }
            }
        }
        if (inst.sandbox) {
            drain_output_to_logs(*this, inst);
            clear_runtime_ui(inst, inst.sandbox->L);
            inst.sandbox.reset();
        }
    }
    if (!inst.panels.empty() || !inst.toolbar.empty() || !inst.menus.empty() ||
        !inst.ui_callbacks.empty() || !inst.signal_listeners.empty()) {
        clear_runtime_ui(inst, nullptr);
    }
    inst.enabled = false;
    inst.play_blocked = false;
    inst.sandbox_caps.clear();
    inst.denied_once.clear();
    if (hook_depth_ == 0) {
        in_undo_scope_ = false;
        undo_scope_before_.clear();
        manual_undo_label_.clear();
    }
}

void PluginManager::startup() {
    if (!configured_) return;
    std::vector<std::shared_ptr<PluginInstance>> order = instances_;
    std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) {
        if (a->manifest.id != b->manifest.id) return a->manifest.id < b->manifest.id;
        return a->scope < b->scope;
    });
    for (auto& inst : order) {
        if (inst->dev && inst->package_ok) {
            dev_mtimes_[inst->state_key] = latest_mtime(fs::path(inst->package_dir));
            dev_changed_at_.erase(inst->state_key);
        }
        if (inst->status == "enabled" && !inst->enabled && inst->package_ok && !inst->needs_consent) {
            std::string err;
            if (!enable_plugin(inst->manifest.id, err)) {
                std::cerr << "[StudioPlugins] failed to enable plugin '" << inst->manifest.id << "': " << err << "\n";
            }
        }
    }
    last_dev_poll_ = std::chrono::steady_clock::now();
}

void PluginManager::shutdown() {
    for (auto& inst : instances_) {
        if (inst->enabled || inst->sandbox) unload_instance(*inst, true);
    }
    persist_state();
}

// ---------------------------------------------------------------------------
// Consent and lifecycle operations
// ---------------------------------------------------------------------------

bool PluginManager::consent_required(const std::string& id) {
    PluginInstance* inst = find(id);
    if (!inst) return false;
    for (const auto& cap : inst->declared) {
        if (!inst->granted.count(cap)) return true;
    }
    return false;
}

bool PluginManager::grant_consent(const std::string& id, std::string& error) {
    PluginInstance* inst = find(id);
    if (!inst) { error = "plugin not found: " + id; return false; }
    if (inst->status == "duplicate") { error = "plugin id is duplicated across scopes; resolve the duplicate first"; return false; }
    if (!inst->package_ok) { error = "cannot grant consent: plugin package is invalid (" + inst->last_error + ")"; return false; }
    StateEntry& se = state_for(inst->state_key);
    for (const auto& cap : inst->declared) se.granted.insert(cap);
    inst->granted = se.granted;
    inst->needs_consent = false;
    se.dev = inst->dev;
    if (!inst->enabled && !inst->sandbox) inst->status = "disabled";
    persist_state();
    touch_ui();
    return true;
}

bool PluginManager::enable_plugin(const std::string& id, std::string& error) {
    PluginInstance* inst = find(id);
    if (!inst) { error = "plugin not found: " + id; return false; }
    if (inst->status == "duplicate") {
        error = "plugin id is duplicated across scopes; resolve the duplicate before enabling";
        return false;
    }
    if (!inst->package_ok) {
        error = "plugin package is invalid: " + inst->last_error;
        return false;
    }
    if (inst->needs_consent) {
        error = "consent required: plugin '" + id + "' declares capabilities that are not yet granted";
        return false;
    }
    if (inst->enabled && inst->sandbox) return true;
    std::string rerr;
    if (!create_runtime(*inst, true, rerr)) {
        inst->enabled = false;
        inst->status = "error";
        inst->last_error = rerr.empty() ? "plugin failed to start" : rerr;
        add_log(*inst, "error", "enable failed: " + inst->last_error);
        StateEntry& se = state_for(inst->state_key);
        se.enabled = false;
        se.dev = inst->dev;
        persist_state();
        touch_ui();
        error = inst->last_error;
        return false;
    }
    inst->enabled = true;
    inst->status = "enabled";
    inst->last_error.clear();
    inst->error_times.clear();
    StateEntry& se = state_for(inst->state_key);
    se.enabled = true;
    se.dev = inst->dev;
    persist_state();
    if (inst->dev) {
        dev_mtimes_[inst->state_key] = latest_mtime(fs::path(inst->package_dir));
        dev_changed_at_.erase(inst->state_key);
    }
    touch_ui();
    return true;
}

bool PluginManager::disable_plugin(const std::string& id, std::string& error) {
    PluginInstance* inst = find(id);
    if (!inst) { error = "plugin not found: " + id; return false; }
    if (inst->status == "duplicate") { error = "plugin id is duplicated across scopes; resolve the duplicate first"; return false; }
    if (inst->enabled || inst->sandbox) unload_instance(*inst, true);
    inst->enabled = false;
    inst->error_times.clear();
    if (!inst->package_ok) inst->status = "error";
    else if (inst->needs_consent) inst->status = "consent_required";
    else inst->status = "disabled";
    StateEntry& se = state_for(inst->state_key);
    se.enabled = false;
    se.dev = inst->dev;
    persist_state();
    touch_ui();
    return true;
}

bool PluginManager::reload_plugin(const std::string& id, std::string& error) {
    PluginInstance* inst = find(id);
    if (!inst) { error = "plugin not found: " + id; return false; }
    if (inst->status == "duplicate") { error = "plugin id is duplicated across scopes; resolve the duplicate first"; return false; }
    const bool running = inst->enabled && inst->sandbox != nullptr;
    const fs::path pkg_dir(inst->package_dir);

    PluginManifest nm;
    std::string nhash, verr;
    if (!validate_plugin_directory(pkg_dir, nm, nhash, verr)) {
        if (running) {
            inst->last_error = "reload failed (previous instance kept): " + verr;
            add_log(*inst, "error", inst->last_error);
        } else {
            inst->last_error = verr;
            inst->status = "error";
            inst->package_ok = false;
        }
        error = verr;
        touch_ui();
        return false;
    }
    if (nm.id != inst->manifest.id) {
        error = "plugin id changed from '" + inst->manifest.id + "' to '" + nm.id +
                "'; install it as a separate plugin instead";
        return false;
    }
    const fs::path sdir = scope_dir(inst->scope == "project");
    std::string rhash, rversion;
    bool rdev = false;
    const bool have_rec = read_plugin_record(sdir, nm.id, rhash, rversion, rdev);
    const bool dev = have_rec ? rdev : inst->dev;
    if (!dev && (!have_rec || rhash != nhash)) {
        const std::string msg = !have_rec
            ? "plugin install record is missing; reinstall the plugin"
            : "plugin content hash mismatch (package was modified or corrupted); reinstall the plugin";
        if (running) {
            inst->last_error = "reload failed (previous instance kept): " + msg;
            add_log(*inst, "error", inst->last_error);
        } else {
            inst->last_error = msg;
            inst->status = "error";
            inst->package_ok = false;
        }
        error = msg;
        touch_ui();
        return false;
    }

    std::set<std::string> added_caps;
    for (const auto& cap : nm.capabilities) {
        if (!inst->granted.count(cap)) added_caps.insert(cap);
    }
    if (!added_caps.empty()) {
        if (inst->sandbox) unload_instance(*inst, running);
        inst->manifest = nm;
        inst->declared = nm.capabilities;
        inst->content_hash = nhash;
        inst->package_ok = true;
        inst->dev = dev;
        inst->needs_consent = true;
        inst->enabled = false;
        inst->status = "consent_required";
        inst->last_error.clear();
        StateEntry& se = state_for(inst->state_key);
        se.enabled = false;
        se.dev = dev;
        persist_state();
        error = "reload requires re-consent for new capabilities: " + join_set(added_caps);
        touch_ui();
        return false;
    }

    if (!running) {
        inst->manifest = nm;
        inst->declared = nm.capabilities;
        inst->content_hash = nhash;
        inst->package_ok = true;
        inst->dev = dev;
        inst->needs_consent = false;
        inst->status = "disabled";
        inst->last_error.clear();
        StateEntry& se = state_for(inst->state_key);
        se.enabled = false;
        se.dev = dev;
        persist_state();
        if (dev) {
            std::string rerr;
            write_plugin_record(sdir, nm.id, nhash, nm.version, true, rerr);
            dev_mtimes_[inst->state_key] = latest_mtime(pkg_dir);
            dev_changed_at_.erase(inst->state_key);
        }
        touch_ui();
        return true;
    }

    // Swap: move the previous runtime aside; a failed new instance restores
    // it untouched (no half-reloaded state).
    auto old_sandbox = std::move(inst->sandbox);
    auto old_panels = std::move(inst->panels);
    auto old_toolbar = std::move(inst->toolbar);
    auto old_menus = std::move(inst->menus);
    auto old_callbacks = std::move(inst->ui_callbacks);
    auto old_listeners = std::move(inst->signal_listeners);
    auto old_waiters = std::move(inst->signal_waiters);
    inst->panels.clear();
    inst->toolbar.clear();
    inst->menus.clear();
    inst->ui_callbacks.clear();
    inst->signal_listeners.clear();
    inst->signal_waiters.clear();
    const PluginManifest old_manifest = inst->manifest;
    const std::set<std::string> old_declared = inst->declared;
    const std::string old_hash = inst->content_hash;
    const std::unordered_set<std::string> old_caps = inst->sandbox_caps;
    const bool old_dev = inst->dev;

    inst->manifest = nm;
    inst->declared = nm.capabilities;
    inst->content_hash = nhash;
    inst->package_ok = true;
    inst->dev = dev;
    std::string rerr;
    if (!create_runtime(*inst, true, rerr)) {
        inst->manifest = old_manifest;
        inst->declared = old_declared;
        inst->content_hash = old_hash;
        inst->dev = old_dev;
        inst->sandbox_caps = old_caps;
        inst->sandbox = std::move(old_sandbox);
        inst->panels = std::move(old_panels);
        inst->toolbar = std::move(old_toolbar);
        inst->menus = std::move(old_menus);
        inst->ui_callbacks = std::move(old_callbacks);
        inst->signal_listeners = std::move(old_listeners);
        inst->signal_waiters = std::move(old_waiters);
        inst->enabled = true;
        inst->status = "enabled";
        inst->last_error = "reload failed (previous instance kept): " + (rerr.empty() ? "unknown error" : rerr);
        add_log(*inst, "error", inst->last_error);
        touch_ui();
        error = inst->last_error;
        return false;
    }
    // New instance is live: run the old instance's disable/unload hooks, then
    // release the old sandbox and its registry references.
    if (old_sandbox) {
        lua_State* oldL = old_sandbox->L;
        for (const char* hook : {"on_disable", "on_unload"}) {
            if (has_global_function(old_sandbox.get(), hook)) {
                (void)crumblt::luau::run_json_callback(old_sandbox.get(), hook, 0, "", false, hook);
                std::vector<LuauSandbox::OutputLine> lines;
                old_sandbox->drain_output(lines);
                for (const auto& line : lines) {
                    const char* level = line.level >= 2 ? "error" : (line.level == 1 ? "warn" : "info");
                    add_log(*inst, level, line.text);
                }
            }
        }
        if (oldL) {
            for (auto& kv : old_listeners) {
                for (auto& listener : kv.second) {
                    if (listener.first != 0) lua_unref(oldL, listener.first);
                }
            }
            for (auto& kv : old_callbacks) {
                if (kv.second != 0) lua_unref(oldL, kv.second);
            }
            for (auto& panel : old_panels) {
                if (panel.on_event_ref != 0) lua_unref(oldL, panel.on_event_ref);
            }
            for (auto& item : old_toolbar) {
                if (item.on_click_ref != 0) lua_unref(oldL, item.on_click_ref);
            }
            for (auto& item : old_menus) {
                if (item.on_click_ref != 0) lua_unref(oldL, item.on_click_ref);
            }
        }
        old_sandbox.reset();
    }
    inst->enabled = true;
    inst->status = "enabled";
    inst->needs_consent = false;
    inst->last_error.clear();
    inst->error_times.clear();
    StateEntry& se = state_for(inst->state_key);
    se.enabled = true;
    se.dev = dev;
    persist_state();
    if (dev) {
        std::string rerr2;
        write_plugin_record(sdir, nm.id, nhash, nm.version, true, rerr2);
    }
    dev_mtimes_[inst->state_key] = latest_mtime(pkg_dir);
    dev_changed_at_.erase(inst->state_key);
    touch_ui();
    return true;
}

bool PluginManager::install_plugin(const fs::path& source, bool project_scope, std::string& error) {
    error.clear();
    if (!configured_) { error = "plugin manager is not configured"; return false; }
    if (project_scope && project_root_.empty()) {
        error = "project-scoped install requires an open project";
        return false;
    }
    std::error_code ec;
    if (!fs::exists(source, ec)) {
        error = "install source not found: " + source.string();
        return false;
    }
    const fs::path sdir = scope_dir(project_scope);
    std::string terr;
    if (!io::ensure_directory(sdir, &terr)) {
        error = "cannot create plugin directory: " + terr;
        return false;
    }
    static uint64_t staging_counter = 0;
    const std::string suffix = std::to_string(steady_ms()) + "-" + std::to_string(++staging_counter);
    const fs::path staging = sdir / (".staging-" + suffix);

    const bool is_dir = fs::is_directory(source, ec);
    if (is_dir) {
        PluginManifest sm;
        std::string shash, sverr;
        std::vector<std::string> files;
        if (!validate_plugin_directory(source, sm, shash, sverr, &files)) {
            error = "plugin package is invalid: " + sverr;
            return false;
        }
        if (!io::ensure_directory(staging, &terr)) {
            error = "cannot create staging directory: " + terr;
            return false;
        }
        if (!copy_package_files(source, files, staging, sverr)) {
            std::error_code rec_ec;
            fs::remove_all(staging, rec_ec);
            error = sverr;
            return false;
        }
    } else {
        std::string xerr;
        if (!extract_plugin_package(source, staging, xerr)) {
            std::error_code rec_ec;
            fs::remove_all(staging, rec_ec);
            error = xerr;
            return false;
        }
    }
    PluginManifest manifest;
    std::string hash, verr;
    if (!validate_plugin_directory(staging, manifest, hash, verr)) {
        std::error_code rec_ec;
        fs::remove_all(staging, rec_ec);
        error = "plugin package is invalid: " + verr;
        return false;
    }
    const bool dev = is_dir;
    const fs::path target = sdir / manifest.id;
    fs::path backup;
    const bool target_exists = fs::exists(target, ec);
    if (target_exists) {
        backup = sdir / (".backup-" + manifest.id + "-" + suffix);
        fs::rename(target, backup, ec);
        if (ec) {
            std::error_code rec_ec;
            fs::remove_all(staging, rec_ec);
            error = "cannot replace existing plugin package: " + ec.message();
            return false;
        }
    }
    fs::rename(staging, target, ec);
    if (ec) {
        if (target_exists) {
            std::error_code rec_ec;
            fs::rename(backup, target, rec_ec);
        }
        std::error_code rec_ec2;
        fs::remove_all(staging, rec_ec2);
        error = "cannot install plugin package: " + ec.message();
        return false;
    }
    std::string rerr;
    if (!write_plugin_record(sdir, manifest.id, hash, manifest.version, dev, rerr)) {
        std::error_code rec_ec;
        fs::remove_all(target, rec_ec);
        if (target_exists) {
            std::error_code rec_ec2;
            fs::rename(backup, target, rec_ec2);
        }
        error = "cannot write plugin install record: " + rerr;
        return false;
    }
    if (target_exists) {
        std::error_code rec_ec;
        fs::remove_all(backup, rec_ec);
    }

    const std::string key = state_key_for(project_scope, manifest.id);
    StateEntry& se = state_for(key);
    bool new_capability = false;
    for (const auto& cap : manifest.capabilities) {
        if (!se.granted.count(cap)) new_capability = true;
    }
    if (manifest.capabilities.empty()) se.enabled = true;
    else if (new_capability) se.enabled = false;
    se.dev = dev;
    persist_state();
    last_installed_id_ = manifest.id;
    scan();
    startup();
    touch_ui();
    return true;
}

bool PluginManager::remove_plugin(const std::string& id, std::string& error, bool remove_settings) {
    PluginInstance* inst = find(id);
    if (!inst) { error = "plugin not found: " + id; return false; }
    if (inst->status == "duplicate") {
        error = "plugin id is duplicated across scopes; remove the extra package folder manually";
        return false;
    }
    const fs::path pkg(inst->package_dir);
    const fs::path sdir = scope_dir(inst->scope == "project");
    const std::string fname = pkg.filename().string();
    if (pkg.parent_path().lexically_normal() != sdir.lexically_normal() || fname.empty() || fname[0] == '.') {
        error = "refusing to remove a package outside the plugin scope directory";
        return false;
    }
    const std::string key = inst->state_key;
    if (inst->enabled || inst->sandbox) unload_instance(*inst, true);
    std::error_code ec;
    fs::remove_all(pkg, ec);
    if (ec) { error = "failed to remove plugin files: " + ec.message(); return false; }
    std::error_code rec_ec;
    fs::remove(record_path(sdir, id), rec_ec);
    if (remove_settings) {
        state_.erase(key);
    } else if (auto it = state_.find(key); it != state_.end()) {
        it->second.enabled = false;
        it->second.granted.clear();
    }
    persist_state();
    instances_.erase(std::remove_if(instances_.begin(), instances_.end(),
                                    [&](const auto& p) { return p.get() == inst; }),
                     instances_.end());
    touch_ui();
    return true;
}

bool PluginManager::package_plugin(const std::filesystem::path& dir,
                                   const std::filesystem::path& out_zip, std::string& error) {
    error.clear();
    std::error_code ec;
    if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec)) {
        error = "plugin directory not found: " + dir.string();
        return false;
    }
    const fs::path out = out_zip.empty() ? fs::path(dir.string() + ".crumblt-plugin") : out_zip;
    if (fs::is_directory(out, ec)) {
        error = "package output path is a directory";
        return false;
    }
    std::error_code ec2, ec3;
    const fs::path abs_dir = fs::absolute(dir, ec2).lexically_normal();
    const fs::path abs_out = fs::absolute(out, ec3).lexically_normal();
    if (!ec2 && !ec3) {
        auto di = abs_dir.begin();
        auto oi = abs_out.begin();
        bool inside = true;
        for (; di != abs_dir.end(); ++di, ++oi) {
            if (oi == abs_out.end() || *di != *oi) { inside = false; break; }
        }
        if (inside) {
            error = "package output must be outside the plugin directory";
            return false;
        }
    }
    std::string hash;
    return write_plugin_package(dir, out, hash, error);
}

bool PluginManager::import_asset(const std::string& plugin_id, const std::string& source_path,
                                 const std::string& name_hint, std::string& out_name,
                                 std::string& error) {
    error.clear();
    out_name.clear();
    PluginInstance* inst = find(plugin_id);
    if (!inst) { error = "plugin not found"; return false; }
    std::string cerr;
    if (!check_capability(*inst, "studio_project_write", "Assets:Import", cerr)) { error = cerr; return false; }
    if (asset_dir_.empty()) { error = "no project asset directory is configured"; return false; }
    const fs::path src(source_path);
    std::error_code ec;
    if (!fs::exists(src, ec) || !fs::is_regular_file(src, ec)) {
        error = "asset source not found or not a regular file";
        return false;
    }
    const auto size = fs::file_size(src, ec);
    if (ec || size > 64ull * 1024ull * 1024ull) {
        error = "asset file is too large (max 64 MiB)";
        return false;
    }
    std::string data, rerr;
    if (!io::read_file(src, data, &rerr, 64u * 1024u * 1024u)) {
        error = "cannot read asset: " + rerr;
        return false;
    }
    std::string name = name_hint.empty() ? src.filename().string() : fs::path(name_hint).filename().string();
    for (char& c : name) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (!(std::isalnum(uc) || c == '.' || c == '_' || c == '-')) c = '_';
    }
    while (!name.empty() && name.front() == '.') name.erase(name.begin());
    if (name.empty()) name = "asset";
    if (name.size() > 96) {
        const std::string ext = fs::path(name).extension().string();
        const std::string safe_ext = ext.size() > 16 ? ext.substr(0, 16) : ext;
        name = name.substr(0, 96 - safe_ext.size()) + safe_ext;
    }
    if (!io::ensure_directory(fs::path(asset_dir_), &rerr)) {
        error = "cannot create asset directory: " + rerr;
        return false;
    }
    const std::string hash = crumblt::crypto::sha256_hex(data).substr(0, 8);
    fs::path target = fs::path(asset_dir_) / name;
    if (fs::exists(target, ec)) {
        std::string existing;
        if (io::read_file(target, existing, nullptr, 64u * 1024u * 1024u) && existing == data) {
            out_name = name;
            return true;
        }
        name = fs::path(name).stem().string() + "_" + hash + fs::path(name).extension().string();
        target = fs::path(asset_dir_) / name;
        if (fs::exists(target, ec)) {
            std::string existing2;
            if (io::read_file(target, existing2, nullptr, 64u * 1024u * 1024u) && existing2 == data) {
                out_name = name;
                return true;
            }
            error = "asset with the same name already exists";
            return false;
        }
    }
    if (!io::atomic_write_file(target, data, &rerr)) {
        error = "cannot write asset: " + rerr;
        return false;
    }
    out_name = name;
    return true;
}

std::vector<std::string> PluginManager::list_assets(const std::string& plugin_id,
                                                    const std::string& filter) {
    std::vector<std::string> names;
    if (asset_dir_.empty()) return names;
    if (PluginInstance* inst = find(plugin_id)) {
        std::string cerr;
        if (!check_capability(*inst, "studio_scene_read", "Assets:List", cerr)) return names;
    }
    std::error_code ec;
    const fs::path dir(asset_dir_);
    if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec)) return names;
    const std::string needle = lower_copy(filter);
    for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
         it != end; it.increment(ec)) {
        if (ec) break;
        if (!it->is_regular_file(ec)) continue;
        std::error_code rec_ec;
        const std::string rel = fs::relative(it->path(), dir, rec_ec).generic_string();
        if (rec_ec) continue;
        if (!needle.empty() && lower_copy(rel).find(needle) == std::string::npos) continue;
        names.push_back(rel);
    }
    std::sort(names.begin(), names.end());
    if (names.size() > 1000) names.resize(1000);
    return names;
}

// ---------------------------------------------------------------------------
// Events, play state and ticking
// ---------------------------------------------------------------------------

void PluginManager::apply_play_state(bool active) {
    static const char* const kWrites[] = {"hierarchy_write", "spawn_prop", "set_transform",
                                          "destroy_entity", "clone_entity", "write_component",
                                          "call_scripts", "instance_events"};
    for (auto& inst : instances_) {
        if (active) {
            if (has_effective_capability(*inst, "studio_scene_write")) inst->play_blocked = true;
            for (const char* w : kWrites) inst->sandbox_caps.erase(w);
        } else {
            inst->play_blocked = false;
            inst->sandbox_caps = sandbox_capabilities(*inst);
        }
    }
    play_applied_ = active;
}

void PluginManager::mark_play_active(bool active) {
    play_active_manual_ = active;
    const bool want = play_active();
    if (want != play_applied_) apply_play_state(want);
}

void PluginManager::tick(double dt) {
    if (!configured_) return;
    if (!std::isfinite(dt) || dt < 0.0) dt = 0.0;
    if (dt > 3600.0) dt = 3600.0;
    const bool want_play = play_active();
    if (want_play != play_applied_) apply_play_state(want_play);
    std::vector<std::shared_ptr<PluginInstance>> order = instances_;
    std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) {
        if (a->manifest.id != b->manifest.id) return a->manifest.id < b->manifest.id;
        return a->scope < b->scope;
    });
    for (auto& inst : order) {
        if (!inst->enabled || !inst->sandbox) continue;
        LuauSandbox* sb = inst->sandbox.get();
        sb->host_ctx.clock_seconds += dt;
        if (sb->has_on_tick) {
            const std::string arg = Value::make_number(dt).dump();
            (void)run_callback(*inst, "on_tick", "on_tick", 0, arg, true);
        } else {
            const bool ok = crumblt::luau::pump_task_scheduler(sb->L, sb);
            drain_output_to_logs(*this, *inst);
            if (!ok) {
                const std::string msg = sb->last_error.empty() ? "task scheduler error" : sb->last_error;
                record_error(*inst, msg);
            }
        }
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - last_dev_poll_ >= std::chrono::milliseconds(100)) {
        last_dev_poll_ = now;
        std::vector<std::shared_ptr<PluginInstance>> dev_order = instances_;
        for (auto& inst : dev_order) {
            if (!inst->dev || !inst->package_ok) continue;
            const auto mt = latest_mtime(fs::path(inst->package_dir));
            auto it = dev_mtimes_.find(inst->state_key);
            if (it == dev_mtimes_.end()) {
                dev_mtimes_[inst->state_key] = mt;
                continue;
            }
            if (mt != it->second) {
                it->second = mt;
                dev_changed_at_[inst->state_key] = now;
            }
            auto ct = dev_changed_at_.find(inst->state_key);
            if (ct != dev_changed_at_.end() && now - ct->second >= std::chrono::milliseconds(300)) {
                dev_changed_at_.erase(ct);
                if (inst->enabled) {
                    std::string rerr;
                    (void)reload_plugin(inst->manifest.id, rerr);
                }
            }
        }
    }
}

void PluginManager::notify_room_opened(const std::string& room_json) {
    const std::string arg = room_json.empty() ? std::string("{}") : room_json;
    std::vector<std::shared_ptr<PluginInstance>> order = instances_;
    std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) {
        return a->manifest.id < b->manifest.id;
    });
    for (auto& inst : order) {
        if (!inst->enabled || !inst->sandbox) continue;
        call_hook(*inst, "on_room_open", arg, true);
        if (inst->enabled && inst->sandbox) fire_signal(*inst, "RoomOpened", arg);
    }
}

void PluginManager::notify_room_closed() {
    for (auto& inst : instances_) {
        if (!inst->enabled || !inst->sandbox) continue;
        call_hook(*inst, "on_room_close", "", false);
        if (inst->enabled && inst->sandbox) fire_signal(*inst, "RoomClosed", "");
    }
}

void PluginManager::notify_selection_changed() {
    std::string payload = "null";
    if (registry_ && selected_entity_ && *selected_entity_ != entt::null && registry_->valid(*selected_entity_)) {
        payload = std::to_string(static_cast<uint32_t>(*selected_entity_));
    }
    for (auto& inst : instances_) {
        if (!inst->enabled || !inst->sandbox) continue;
        fire_signal(*inst, "SelectionChanged", payload);
    }
}

void PluginManager::notify_play_started(const std::string& mode) {
    play_active_manual_ = true;
    if (!play_applied_) apply_play_state(true);
    const std::string arg = mode.empty() ? std::string("{}") : Value::make_string(mode).dump();
    for (auto& inst : instances_) {
        if (!inst->enabled || !inst->sandbox) continue;
        call_hook(*inst, "on_play_start", arg, true);
        if (inst->enabled && inst->sandbox) fire_signal(*inst, "PlayModeStarted", arg);
    }
}

void PluginManager::notify_play_stopped() {
    play_active_manual_ = false;
    const bool want = play_active();
    if (want != play_applied_) apply_play_state(want);
    for (auto& inst : instances_) {
        if (!inst->enabled || !inst->sandbox) continue;
        call_hook(*inst, "on_play_stop", "", false);
        if (inst->enabled && inst->sandbox) fire_signal(*inst, "PlayModeStopped", "");
    }
}

// ---------------------------------------------------------------------------
// Callbacks, signals and undo transactions
// ---------------------------------------------------------------------------

bool PluginManager::raw_call(PluginInstance& inst, const char* hook, const std::string& json_arg,
                             bool has_arg, std::string& error) {
    error.clear();
    if (!inst.sandbox || !inst.sandbox->L) {
        error = "plugin is not running";
        return false;
    }
    if (!has_global_function(inst.sandbox.get(), hook)) return true;
    LuauSandbox* sb = inst.sandbox.get();
    const bool ok = crumblt::luau::run_json_callback(sb, hook, 0, json_arg, has_arg, hook);
    drain_output_to_logs(*this, inst);
    if (!ok) {
        error = sb->last_error.empty() ? (std::string(hook) + " failed") : sb->last_error;
        return false;
    }
    return true;
}

bool PluginManager::run_callback(PluginInstance& inst, const std::string& label, const char* name,
                                 int ref, const std::string& json_arg, bool has_arg) {
    if (!inst.sandbox || !inst.sandbox->L) return false;
    LuauSandbox* sb = inst.sandbox.get();
    const bool own = (hook_depth_ == 0 && !in_undo_scope_);
    std::string before;
    if (own) before = snapshot_scene();
    ++hook_depth_;
    const auto t0 = std::chrono::steady_clock::now();
    const bool ok = crumblt::luau::run_json_callback(sb, name, ref, json_arg, has_arg, label.c_str());
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    --hook_depth_;
    const std::string saved_error = sb->last_error;
    drain_output_to_logs(*this, inst);
    if (!inst.sandbox) return false; // unloaded by a nested call

    if (!ok) {
        const std::string msg = saved_error.empty() ? (label + " failed") : saved_error;
        if (own && registry_ && !before.empty()) {
            std::string rerr;
            restore_scene(before, rerr);
        }
        if (own) {
            manual_undo_label_.clear();
            in_undo_scope_ = false;
            undo_scope_before_.clear();
        }
        record_error(inst, msg);
        return false;
    }
    if (ms > static_cast<double>(inst.manifest.limits.callback_limit_ms)) {
        if (own && registry_ && !before.empty()) {
            std::string rerr;
            restore_scene(before, rerr);
        }
        if (own) {
            manual_undo_label_.clear();
            in_undo_scope_ = false;
            undo_scope_before_.clear();
        }
        char buf[160];
        std::snprintf(buf, sizeof(buf), "%s exceeded callback wall-clock limit (%.1f ms > %u ms)", label.c_str(),
                      ms, inst.manifest.limits.callback_limit_ms);
        record_error(inst, buf);
        return false;
    }
    if (ms > static_cast<double>(inst.manifest.limits.callback_warn_ms)) {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "%s took %.1f ms (warning threshold %u ms)", label.c_str(), ms,
                      inst.manifest.limits.callback_warn_ms);
        add_log(inst, "warn", buf);
    }
    if (own && registry_ && !before.empty()) {
        const std::string after = snapshot_scene();
        if (after != before) {
            undo_stack_.push_back(UndoEntry{manual_undo_label_.empty() ? label : manual_undo_label_, before});
            if (undo_stack_.size() > 256) undo_stack_.erase(undo_stack_.begin());
        }
    }
    if (own) manual_undo_label_.clear();
    return true;
}

bool PluginManager::call_hook(PluginInstance& inst, const std::string& hook, const std::string& json_arg,
                              bool has_arg) {
    if (!inst.enabled || !inst.sandbox) return false;
    if (!has_global_function(inst.sandbox.get(), hook.c_str())) return true;
    return run_callback(inst, hook, hook.c_str(), 0, json_arg, has_arg);
}

bool PluginManager::fire_signal(PluginInstance& inst, const std::string& signal, const std::string& json_arg) {
    if (!inst.sandbox) return false;
    bool any = false;
    auto lit = inst.signal_listeners.find(signal);
    if (lit != inst.signal_listeners.end() && !lit->second.empty()) {
        const auto listeners = lit->second;
        for (const auto& listener : listeners) {
            if (!inst.sandbox) return any;
            // Remove once-listeners before running them.
            if (listener.second) {
                auto& vec = inst.signal_listeners[signal];
                vec.erase(std::remove_if(vec.begin(), vec.end(), [&](const auto& p) { return p.first == listener.first; }),
                          vec.end());
            }
            any = true;
            const bool ok = run_callback(inst, signal, nullptr, listener.first, json_arg, !json_arg.empty());
            if (listener.second) {
                if (inst.sandbox && inst.sandbox->L) lua_unref(inst.sandbox->L, listener.first);
            }
            if (!ok && !inst.sandbox) return any;
        }
    }
    auto wit = inst.signal_waiters.find(signal);
    if (wit != inst.signal_waiters.end() && !wit->second.empty()) {
        std::vector<int> waiters = wit->second;
        wit->second.clear();
        if (inst.sandbox && inst.sandbox->L) {
            lua_State* L = inst.sandbox->L;
            const int base = lua_gettop(L);
            bool pushed = false;
            if (!json_arg.empty()) {
                Value parsed;
                if (parse_json_text(json_arg, parsed)) {
                    crumblt::luau::push_json_value(L, parsed);
                    pushed = true;
                }
            }
            if (!pushed) lua_pushnil(L);
            for (int entry_id : waiters) {
                (void)crumblt::luau::scheduler_wake_entry(L, entry_id, base + 1, 1);
                any = true;
            }
            lua_settop(L, base);
            if (inst.sandbox && inst.sandbox->L && inst.enabled) {
                (void)crumblt::luau::pump_task_scheduler(inst.sandbox->L, inst.sandbox.get());
                drain_output_to_logs(*this, inst);
            }
        }
    }
    return any;
}

bool PluginManager::trigger_panel_event(const std::string& id, const std::string& handle,
                                        const std::string& event_name, const std::string& value_json) {
    PluginInstance* inst = find(id);
    if (!inst || !inst->enabled || !inst->sandbox) return false;
    int ref = 0;
    for (const auto& panel : inst->panels) {
        if (panel.handle == handle) { ref = panel.on_event_ref; break; }
    }
    if (ref == 0) return false;
    Value payload = Value::make_object();
    payload["handle"] = Value::make_string(handle);
    payload["event"] = Value::make_string(event_name);
    Value val;
    if (!value_json.empty() && parse_json_text(value_json, val)) payload["value"] = val;
    else payload["value"] = Value{};
    return run_callback(*inst, "panel:" + handle, nullptr, ref, payload.dump(), true);
}

bool PluginManager::trigger_widget_event(const std::string& id, const std::string& panel_handle,
                                         const std::string& widget_id, const std::string& event_name,
                                         const std::string& value_json) {
    PluginInstance* inst = find(id);
    if (!inst || !inst->enabled || !inst->sandbox) return false;
    const std::string key = panel_handle + "|" + widget_id + "|" + event_name;
    auto it = inst->ui_callbacks.find(key);
    if (it == inst->ui_callbacks.end() || it->second == 0) return false;
    Value payload = Value::make_object();
    payload["handle"] = Value::make_string(panel_handle);
    payload["widget"] = Value::make_string(widget_id);
    payload["event"] = Value::make_string(event_name);
    Value val;
    if (!value_json.empty() && parse_json_text(value_json, val)) payload["value"] = val;
    else payload["value"] = Value{};
    return run_callback(*inst, "widget:" + widget_id, nullptr, it->second, payload.dump(), true);
}

bool PluginManager::trigger_ui_click(const std::string& id, const std::string& handle) {
    PluginInstance* inst = find(id);
    if (!inst || !inst->enabled || !inst->sandbox) return false;
    int ref = 0;
    for (const auto& item : inst->toolbar) {
        if (item.handle == handle) { ref = item.on_click_ref; break; }
    }
    if (ref == 0) {
        for (const auto& item : inst->menus) {
            if (item.handle == handle) { ref = item.on_click_ref; break; }
        }
    }
    if (ref == 0) return false;
    return run_callback(*inst, "click:" + handle, nullptr, ref, "", false);
}

// ---------------------------------------------------------------------------
// Errors, logs and notifications
// ---------------------------------------------------------------------------

void PluginManager::record_error(PluginInstance& inst, const std::string& message, bool quarantine_check) {
    const std::string clean = io::sanitize_log_text(message, 512);
    inst.last_error = clean;
    add_log(inst, "error", clean);
    if (!quarantine_check) {
        inst.status = "error";
        return;
    }
    const int64_t now = steady_ms();
    const int64_t cutoff = now - static_cast<int64_t>(kQuarantineWindowSeconds) * 1000;
    inst.error_times.erase(std::remove_if(inst.error_times.begin(), inst.error_times.end(),
                                          [&](int64_t t) { return t < cutoff; }),
                           inst.error_times.end());
    inst.error_times.push_back(now);
    if (static_cast<uint32_t>(inst.error_times.size()) >= kQuarantineErrors) {
        inst.status = "quarantined";
        inst.enabled = false;
        unload_instance(inst, false);
        StateEntry& se = state_for(inst.state_key);
        se.enabled = false;
        se.dev = inst.dev;
        persist_state();
        push_notification(inst.manifest.id,
                          "disabled after repeated errors (quarantined); re-enable or reload to retry", "error");
        touch_ui();
        return;
    }
    inst.status = "error";
    touch_ui();
}

void PluginManager::add_log(PluginInstance& inst, const std::string& level, const std::string& text) {
    const int64_t now = steady_ms();
    auto& times = inst.log_times;
    times.erase(std::remove_if(times.begin(), times.end(), [&](int64_t t) { return t <= now - 1000; }), times.end());
    const uint32_t max_lines = inst.manifest.limits.log_lines_per_sec;
    const bool is_error = level == "error";
    if (!(is_error && max_lines == 0) && max_lines > 0 && times.size() >= max_lines) return;
    if (times.size() >= static_cast<size_t>(max_lines) + 1) return;
    times.push_back(now);
    const std::string clean = io::sanitize_log_text(text, 400);
    std::string line = "[plugin:" + inst.manifest.id + "] ";
    if (level == "warn") line += "warning: ";
    else if (level == "error") line += "error: ";
    line += clean;
    if (inst.log_lines.size() >= 200) inst.log_lines.erase(inst.log_lines.begin());
    inst.log_lines.push_back(line);
    if (level == "error") crumblt::log::error(0, -1, -1, "plugin:" + inst.manifest.id, clean);
    else if (level == "warn") crumblt::log::warn(0, -1, -1, "plugin:" + inst.manifest.id, clean);
    else crumblt::log::info(0, -1, -1, "plugin:" + inst.manifest.id, clean);
    touch_ui();
}

void PluginManager::push_notification(const std::string& plugin_id, const std::string& text,
                                      const std::string& level) {
    PluginNotification n;
    n.plugin_id = plugin_id;
    n.text = io::sanitize_log_text(text, 240);
    n.level = level.empty() ? "info" : level;
    if (notifications.size() >= 100) notifications.erase(notifications.begin());
    notifications.push_back(std::move(n));
    touch_ui();
}

// ---------------------------------------------------------------------------
// Console surface
// ---------------------------------------------------------------------------

std::string PluginManager::handle_command(const std::string& line) {
    std::vector<std::string> args = split_command_line(line);
    if (!args.empty() && (args[0] == "plugins" || args[0] == "plugin")) args.erase(args.begin());
    if (args.empty()) args.push_back("list");
    for (auto& a : args) {
        if (a != "--project" && a != "--keep-settings" && a.rfind("--", 0) != 0 && a != "list" && a != "enable" &&
            a != "disable" && a != "reload" && a != "consent" && a != "install" && a != "package" &&
            a != "remove" && a != "undo" && a != "notifications" && a != "logs") {
            // subcommands are case-sensitive lowercase; ids stay untouched
            break;
        }
    }
    const std::string sub = lower_copy(args[0]);
    auto join_lines = [](const std::vector<std::string>& lines) {
        std::string out;
        for (size_t i = 0; i < lines.size(); ++i) {
            if (i > 0) out += "\n";
            out += lines[i];
        }
        return out;
    };
    if (sub == "list" || sub == "ls") {
        std::vector<std::string> lines;
        for (const auto& inst : instances_) {
            std::string caps = join_set(inst->declared);
            std::string granted;
            for (const auto& c : inst->declared) {
                if (inst->granted.count(c)) { if (!granted.empty()) granted += ","; granted += c; }
            }
            std::string entry = inst->manifest.id + " " + (inst->manifest.version.empty() ? "-" : inst->manifest.version) +
                                " [" + inst->scope + "] " + inst->status +
                                (inst->enabled ? " (running)" : "") +
                                " declared=" + (caps.empty() ? "-" : caps) +
                                " granted=" + (granted.empty() ? "-" : granted);
            if (!inst->last_error.empty()) entry += " error=" + inst->last_error;
            lines.push_back(entry);
        }
        if (lines.empty()) lines.push_back("no studio plugins installed");
        return join_lines(lines);
    }
    if (sub == "enable") {
        if (args.size() < 2) return "error: usage: plugins enable <id>";
        std::string err;
        if (!enable_plugin(args[1], err)) return "error: " + err;
        return "enabled " + args[1];
    }
    if (sub == "disable") {
        if (args.size() < 2) return "error: usage: plugins disable <id>";
        std::string err;
        if (!disable_plugin(args[1], err)) return "error: " + err;
        return "disabled " + args[1];
    }
    if (sub == "reload") {
        if (args.size() < 2) return "error: usage: plugins reload <id>";
        std::string err;
        if (!reload_plugin(args[1], err)) return "error: " + err;
        return "reloaded " + args[1];
    }
    if (sub == "consent") {
        if (args.size() < 2) return "error: usage: plugins consent <id>";
        std::string err;
        if (!grant_consent(args[1], err)) return "error: " + err;
        PluginInstance* inst = find(args[1]);
        return "consent granted for " + args[1] + " (" +
               (inst ? join_set(inst->declared) : std::string()) + "); run 'plugins enable " + args[1] + "'";
    }
    if (sub == "install") {
        if (args.size() < 2) return "error: usage: plugins install <path> [--project]";
        bool project_scope = false;
        std::string source;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--project") project_scope = true;
            else if (source.empty()) source = args[i];
        }
        if (source.empty()) return "error: usage: plugins install <path> [--project]";
        std::string err;
        if (!install_plugin(fs::path(source), project_scope, err)) return "error: " + err;
        PluginInstance* inst = find(last_installed_id_);
        std::string state = "installed " + last_installed_id_ + (project_scope ? " [project]" : " [user]");
        if (inst) {
            state += " status=" + inst->status;
            if (inst->needs_consent) {
                state += " (consent required: run 'plugins consent " + last_installed_id_ + "' then 'plugins enable " +
                         last_installed_id_ + "')";
            }
        }
        return state;
    }
    if (sub == "package") {
        if (args.size() < 2) return "error: usage: plugins package <dir> [out.crumblt-plugin]";
        const fs::path dir(args[1]);
        const fs::path out = args.size() >= 3 ? fs::path(args[2]) : fs::path();
        std::string err;
        if (!package_plugin(dir, out, err)) return "error: " + err;
        const fs::path final_out = out.empty() ? fs::path(dir.string() + ".crumblt-plugin") : out;
        return "packaged " + final_out.string();
    }
    if (sub == "remove" || sub == "uninstall") {
        if (args.size() < 2) return "error: usage: plugins remove <id> [--keep-settings]";
        bool keep = false;
        for (size_t i = 2; i < args.size(); ++i) {
            if (args[i] == "--keep-settings") keep = true;
        }
        std::string err;
        if (!remove_plugin(args[1], err, !keep)) return "error: " + err;
        return "removed " + args[1];
    }
    if (sub == "undo") {
        std::string err;
        if (!undo_last(err)) return "error: " + err;
        return "undone";
    }
    if (sub == "notifications") {
        std::vector<std::string> lines;
        for (const auto& n : notifications) lines.push_back("[" + n.level + "] " + n.plugin_id + ": " + n.text);
        if (lines.empty()) lines.push_back("no plugin notifications");
        return join_lines(lines);
    }
    if (sub == "logs") {
        std::vector<std::string> lines;
        if (args.size() >= 2) {
            PluginInstance* inst = find(args[1]);
            if (!inst) return "error: plugin not found: " + args[1];
            lines = inst->log_lines;
        } else {
            for (const auto& inst : instances_) {
                for (const auto& l : inst->log_lines) lines.push_back(l);
            }
        }
        if (lines.empty()) lines.push_back("no plugin log lines");
        return join_lines(lines);
    }
    return "error: unknown plugins subcommand '" + args[0] +
           "'; usage: plugins list|enable <id>|disable <id>|reload <id>|consent <id>|install <path>|package <dir>|remove <id>|undo|notifications|logs";
}

} // namespace crumblt::studio_plugins
