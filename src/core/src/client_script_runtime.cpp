#include "crumblt/core/client_script_runtime.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

#include "crumblt/core/logger.hpp"

namespace crumblt::client_script {

namespace {

std::string read_file_limited(const std::string& path, size_t max_bytes) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return "";
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (data.size() > max_bytes) return "";
    return data;
}

std::string resolve_client_script_file(const std::string& raw) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (raw.empty() || raw.size() > 512) return "";
    if (fs::is_regular_file(raw, ec)) return raw;
    // Portable room paths look like "scripts/foo.luau"; fall back to the
    // same file name under a local scripts/ directory.
    const fs::path p(raw);
    const fs::path local = fs::path("scripts") / p.filename();
    if (fs::is_regular_file(local, ec)) return local.generic_string();
    return "";
}

bool has_suffix(const std::string& s, const char* suffix) {
    const size_t n = std::char_traits<char>::length(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

void append_field(std::string& sig, const std::string& value) {
    sig += std::to_string(value.size());
    sig += ':';
    sig += value;
    sig += ';';
}

} // namespace

ClientScriptRuntime::ClientScriptRuntime(crumblt::Registry& registry, uint32_t my_entity_id,
                                         Options options)
    : registry_(registry), my_entity_id_(my_entity_id), options_(std::move(options)),
      remotes_(crumblt::remotes::RemoteSide::Client) {
    remotes_.set_max_payload_bytes(static_cast<size_t>(
        crumblt::capabilities::clamp_limits(options_.limits).max_payload_bytes));
    if (next_ugc_id_ < kLocalEntityIdBase) next_ugc_id_ = kLocalEntityIdBase;
    // Per-client PlayerGui root (never replicated). Room StarterGui templates
    // are cloned into it via apply_room_ui().
    gui_runtime_.document().reset(crumblt::gui::GuiClass::PlayerGui);

    remotes_.set_remote_resolver([this](const std::string& name, crumblt::remotes::RemoteKind kind,
                                        uint32_t& out_id) {
        return crumblt::remotes::find_remote_entity_in_registry(registry_, &id_to_entity_, name, kind, out_id);
    });

    crumblt::remotes::RemoteHooks hooks;
    hooks.on_event = [this](const std::string& name, const std::string& payload_json, uint32_t caller_id) {
        for (auto& entry : entries_) {
            if (!entry.loaded) continue;
            if (entry.luau) {
                entry.luau->host_ctx.current_tick = room_.tick;
                entry.luau->host_ctx.clock_seconds = clock_seconds_;
                entry.luau->host_ctx.physics_world = physics_world_;
                entry.luau->dispatch_remote_event(name, payload_json, caller_id, false);
            } else if (entry.wasm) {
                entry.wasm->host_ctx.current_tick = room_.tick;
                entry.wasm->host_ctx.clock_seconds = clock_seconds_;
                entry.wasm->host_ctx.physics_world = physics_world_;
                entry.wasm->dispatch_remote_event(name, payload_json, caller_id, false);
            }
        }
    };
    hooks.on_invoke = [this](const std::string& name, const std::string& payload_json,
                             uint32_t caller_id, std::string& result_json,
                             std::string& error) -> bool {
        std::string last_no_handler = "ERR_NO_HANDLER no remote invoke handler";
        for (auto& entry : entries_) {
            if (!entry.loaded) continue;
            std::string res;
            std::string err;
            bool handled = false;
            if (entry.luau) {
                entry.luau->host_ctx.current_tick = room_.tick;
                entry.luau->host_ctx.clock_seconds = clock_seconds_;
                entry.luau->host_ctx.physics_world = physics_world_;
                handled = entry.luau->dispatch_remote_invoke(name, payload_json, caller_id, false, res, err);
            } else if (entry.wasm) {
                entry.wasm->host_ctx.current_tick = room_.tick;
                entry.wasm->host_ctx.clock_seconds = clock_seconds_;
                entry.wasm->host_ctx.physics_world = physics_world_;
                handled = entry.wasm->dispatch_remote_invoke(name, payload_json, caller_id, false, res, err);
            }
            if (handled) {
                result_json = res.empty() ? std::string("null") : res;
                return true;
            }
            if (!err.empty() && err.rfind("ERR_NO_HANDLER", 0) != 0) {
                error = err;
                return false;
            }
            if (!err.empty()) last_no_handler = err;
        }
        error = last_no_handler;
        return false;
    };
    hooks.on_result = [this](uint32_t cid, bool ok, const std::string& result_json,
                             const std::string& error) {
        for (auto& entry : entries_) {
            if (!entry.loaded) continue;
            if (entry.luau) {
                if (entry.luau->pending_remote_invokes.count(cid) == 0) continue;
                entry.luau->host_ctx.current_tick = room_.tick;
                entry.luau->host_ctx.clock_seconds = clock_seconds_;
                entry.luau->host_ctx.physics_world = physics_world_;
                entry.luau->resolve_remote_invoke(cid, ok, result_json, error);
            } else if (entry.wasm) {
                entry.wasm->host_ctx.current_tick = room_.tick;
                entry.wasm->host_ctx.clock_seconds = clock_seconds_;
                entry.wasm->host_ctx.physics_world = physics_world_;
                entry.wasm->resolve_remote_invoke(cid, ok, result_json, error);
            }
        }
    };
    hooks.on_error = [this](uint32_t cid, const std::string& error) {
        crumblt::log::warn(room_.tick, static_cast<int32_t>(my_entity_id_),
            static_cast<int32_t>(my_entity_id_), "Remote",
            "remote error (cid=" + std::to_string(cid) + "): " + error);
    };
    remotes_.set_hooks(std::move(hooks));
}

void ClientScriptRuntime::set_remote_transport(std::function<void(const std::string& json, bool reliable)> cb) {
    remotes_.set_send_to_server(std::move(cb));
}

void ClientScriptRuntime::on_remote_packet(const std::string& json) {
    remotes_.set_time(clock_seconds_);
    remotes_.on_server_packet(json);
}

void ClientScriptRuntime::on_disconnect(const std::string& reason) {
    remotes_.on_disconnect(reason);
}

ClientScriptRuntime::~ClientScriptRuntime() {
    stop();
}

void ClientScriptRuntime::prune_id_map() {
    for (auto it = id_to_entity_.begin(); it != id_to_entity_.end(); ) {
        if (!registry_.valid(it->second)) it = id_to_entity_.erase(it);
        else ++it;
    }
}

std::unordered_set<uint32_t> ClientScriptRuntime::local_entity_ids() const {
    std::unordered_set<uint32_t> ids;
    const size_t prefix_len = std::char_traits<char>::length(kClientScriptIdPrefix);
    for (auto [entity, owner] : registry_.view<const crumblt::ecs::UgcOwner>().each()) {
        if (owner.script_id.size() >= prefix_len &&
            owner.script_id.compare(0, prefix_len, kClientScriptIdPrefix) == 0) {
            ids.insert(static_cast<uint32_t>(entity));
        }
    }
    return ids;
}

void ClientScriptRuntime::drain_output(const Entry& entry) {
    if (entry.luau) {
        std::vector<crumblt::luau::LuauSandbox::OutputLine> lines;
        entry.luau->drain_output(lines);
        for (const auto& line : lines) {
            const char* tag = line.level == 2 ? "[ClientScript Error] "
                            : (line.level == 1 ? "[ClientScript Warn] " : "[ClientScript] ");
            const std::string source = entry.name.empty() ? entry.script_id : entry.name;
            std::cout << tag << source << ": " << line.text << "\n";
            if (options_.output_sink) options_.output_sink(line.level, source, line.text);
        }
    }
}

void ClientScriptRuntime::notify_enter(uint32_t avatar_id) {
    for (auto& entry : entries_) {
        if (!entry.loaded) continue;
        if (entry.luau) {
            entry.luau->host_ctx.current_tick = room_.tick;
            entry.luau->host_ctx.clock_seconds = clock_seconds_;
            entry.luau->host_ctx.physics_world = physics_world_;
            if (entry.luau->has_on_user_enter && !entry.luau->execute_on_user_enter(avatar_id)) {
                crumblt::log::warn(room_.tick, static_cast<int32_t>(avatar_id),
                    static_cast<int32_t>(my_entity_id_), "ClientScript",
                    "on_user_enter failed for " + entry.script_id + ": " + entry.luau->last_error);
                entry.luau->despawn_owned_entities();
            }
            drain_output(entry);
        } else if (entry.wasm) {
            entry.wasm->host_ctx.current_tick = room_.tick;
            entry.wasm->host_ctx.clock_seconds = clock_seconds_;
            entry.wasm->host_ctx.physics_world = physics_world_;
            if (entry.wasm->has_on_user_enter &&
                !entry.wasm->execute_on_user_enter(avatar_id, 25000)) {
                crumblt::log::warn(room_.tick, static_cast<int32_t>(avatar_id),
                    static_cast<int32_t>(my_entity_id_), "ClientScript",
                    "on_user_enter failed for " + entry.script_id);
                entry.wasm->despawn_owned_entities();
            }
        }
    }
}

void ClientScriptRuntime::notify_leave(uint32_t avatar_id) {
    for (auto& entry : entries_) {
        if (!entry.loaded) continue;
        if (entry.luau) {
            entry.luau->host_ctx.current_tick = room_.tick;
            entry.luau->host_ctx.clock_seconds = clock_seconds_;
            entry.luau->host_ctx.physics_world = physics_world_;
            if (entry.luau->has_on_user_leave && !entry.luau->execute_on_user_leave(avatar_id)) {
                crumblt::log::warn(room_.tick, static_cast<int32_t>(avatar_id),
                    static_cast<int32_t>(my_entity_id_), "ClientScript",
                    "on_user_leave failed for " + entry.script_id + ": " + entry.luau->last_error);
                entry.luau->despawn_owned_entities();
            }
            drain_output(entry);
        } else if (entry.wasm) {
            entry.wasm->host_ctx.clock_seconds = clock_seconds_;
            entry.wasm->host_ctx.physics_world = physics_world_;
            if (entry.wasm->has_on_user_leave &&
                !entry.wasm->execute_on_user_leave(avatar_id, 25000)) {
                crumblt::log::warn(room_.tick, static_cast<int32_t>(avatar_id),
                    static_cast<int32_t>(my_entity_id_), "ClientScript",
                    "on_user_leave failed for " + entry.script_id);
                entry.wasm->despawn_owned_entities();
            }
        }
    }
}

bool ClientScriptRuntime::apply_room_ui(const std::string& starter_gui_json, std::string* error) {
    crumblt::gui::GuiDocument parsed;
    if (!starter_gui_json.empty()) {
        std::string perr;
        if (!crumblt::gui::GuiDocument::from_json(starter_gui_json, parsed, &perr)) {
            if (error) *error = perr;
            return false;
        }
        if (parsed.root_class() != crumblt::gui::GuiClass::StarterGui) {
            if (error) *error = "ERR_INVALID_CLASS: starter GUI document root must be StarterGui";
            return false;
        }
    } else {
        parsed.reset(crumblt::gui::GuiClass::StarterGui);
    }
    std::string aerr;
    if (!crumblt::gui::gui_apply_starter_gui(parsed, gui_runtime_.document(), false, &aerr) &&
        !aerr.empty()) {
        if (error) *error = aerr;
        return false;
    }
    starter_gui_ = std::move(parsed);
    has_starter_gui_ = true;
    gui_runtime_.mark_dirty();
    return true;
}

size_t ClientScriptRuntime::respawn_player_gui(std::string* error) {
    if (!has_starter_gui_) return 0;
    std::string aerr;
    const size_t n = crumblt::gui::gui_apply_starter_gui(
        starter_gui_, gui_runtime_.document(), true, &aerr);
    if (aerr.empty()) gui_runtime_.mark_dirty();
    else if (error) *error = aerr;
    return n;
}

void ClientScriptRuntime::stop_sandboxes() {
    for (auto& entry : entries_) {
        if (entry.luau) {
            entry.luau->despawn_owned_entities();
            entry.luau->cleanup();
        }
        if (entry.wasm) {
            entry.wasm->despawn_owned_entities();
            entry.wasm->cleanup();
        }
        // GUI nodes are owned per script entity; a failed or stopped script
        // must not leave orphaned elements behind (PlayerGui itself and
        // room clones owned by 0 persist across rebuilds).
        if (entry.entity_id != 0) gui_runtime_.document().destroy_owned_by(entry.entity_id);
    }
    entries_.clear();
    bridge_.peers.clear();
    // Fail any pending invokes quietly (no entries remain to wake) and reset
    // rate-limit buckets so a script rebuild starts clean.
    remotes_.on_disconnect("client scripts restarted");
}

void ClientScriptRuntime::dispatch_event(const std::string& name, const std::string& payload_json) {
    const crumblt::luau::ScriptValue payload = crumblt::luau::script_value_from_json(payload_json);
    for (auto& entry : entries_) {
        if (!entry.loaded || !entry.luau) continue;
        entry.luau->host_ctx.current_tick = room_.tick;
        entry.luau->host_ctx.clock_seconds = clock_seconds_;
        entry.luau->host_ctx.physics_world = physics_world_;
        entry.luau->dispatch_event(name, payload);
    }
}

bool ClientScriptRuntime::sync(const crumblt::WorldSnapshot& snapshot) {
    room_.tick = snapshot.tick;
    room_.room_name = snapshot.room_name;
    prune_id_map();
    for (const auto& e : snapshot.entities) {
        if (e.id == 0) continue;
        entt::entity ent = static_cast<entt::entity>(e.id);
        if (registry_.valid(ent) && id_to_entity_.find(e.id) == id_to_entity_.end()) {
            id_to_entity_[e.id] = ent;
        }
    }

    const crumblt::capabilities::ScriptLimits limits =
        crumblt::capabilities::clamp_limits(options_.limits);
    std::vector<ModuleData> modules;
    std::vector<ScriptCandidate> scripts;
    std::unordered_set<uint32_t> avatars;
    std::string local_user_id;
    for (const auto& e : snapshot.entities) {
        if (e.id == my_entity_id_ && e.has_avatar) local_user_id = e.avatar.user_id;
    }
    player_service_.clear();
    if (!local_user_id.empty()) player_service_ = "PlayerStorage[" + local_user_id + "]";

    for (const auto& e : snapshot.entities) {
        if (e.has_avatar) avatars.insert(e.id);
        if (!e.has_script || !e.script.is_active) continue;
        const auto& sc = e.script;
        const std::string name = e.has_name ? e.name.value : "";

        std::string source = sc.script_source;
        bool from_file = false;
        if (source.empty() && !sc.module_path.empty()) {
            const std::string resolved = resolve_client_script_file(sc.module_path);
            if (!resolved.empty()) {
                source = read_file_limited(resolved, kMaxClientScriptBytes);
                from_file = !source.empty();
            }
        }
        if (source.empty()) continue;
        if (source.size() > kMaxClientScriptBytes) {
            crumblt::log::warn(room_.tick, static_cast<int32_t>(e.id),
                static_cast<int32_t>(my_entity_id_), "ClientScript",
                "Script source exceeds size limit; ignored");
            continue;
        }

        const std::string runtime = sc.runtime.empty() ? "wasm" : sc.runtime;
        if (sc.is_module) {
            modules.push_back(ModuleData{name, sc.module_path, runtime, source, e.id,
                                         crumblt::ecs::canonical_service_name(e.service)});
            continue;
        }

        crumblt::ecs::ScriptContext ctx = crumblt::ecs::ScriptContext::Server;
        if (!crumblt::ecs::script_context_from_name(sc.script_context, ctx)) {
            // Absent/empty legacy context defaults to Server; an unknown value
            // is rejected at parse time, so never guess at run time either.
            if (sc.script_context.empty()) ctx = crumblt::ecs::ScriptContext::Server;
            else continue;
        }
        if (!crumblt::ecs::script_context_runs_on_client(ctx, options_.allow_editor)) continue;

        ScriptCandidate cand;
        cand.entity_id = e.id;
        cand.name = name;
        cand.path = sc.module_path;
        cand.runtime = runtime;
        cand.source = std::move(source);
        cand.fuel_limit = std::max<uint64_t>(10000ULL, sc.fuel_limit);
        cand.tick_interval = std::max<uint32_t>(1u, sc.tick_interval);
        cand.binary_wasm = from_file && has_suffix(sc.module_path, ".wasm");
        cand.context = crumblt::ecs::script_context_name(ctx);
        cand.service = crumblt::ecs::canonical_service_name(e.service);
        scripts.push_back(std::move(cand));
    }

    std::sort(modules.begin(), modules.end(),
              [](const ModuleData& a, const ModuleData& b) { return a.entity_id < b.entity_id; });
    std::sort(scripts.begin(), scripts.end(),
              [](const ScriptCandidate& a, const ScriptCandidate& b) { return a.entity_id < b.entity_id; });
    if (scripts.size() > limits.max_scripts_per_room) {
        crumblt::log::warn(room_.tick, static_cast<int32_t>(my_entity_id_),
            static_cast<int32_t>(my_entity_id_), "ClientScript",
            "Client script limit (" + std::to_string(limits.max_scripts_per_room) +
            ") reached; extra scripts ignored");
        scripts.resize(limits.max_scripts_per_room);
    }

    std::string sig;
    append_field(sig, std::string("editor:") + (options_.allow_editor ? "1" : "0"));
    append_field(sig, "me:" + std::to_string(my_entity_id_));
    for (const auto& m : modules) {
        append_field(sig, "M");
        append_field(sig, std::to_string(m.entity_id));
        append_field(sig, m.name);
        append_field(sig, m.path);
        append_field(sig, m.runtime);
        append_field(sig, m.service);
        append_field(sig, m.source);
    }
    for (const auto& s : scripts) {
        append_field(sig, "S");
        append_field(sig, std::to_string(s.entity_id));
        append_field(sig, s.name);
        append_field(sig, s.path);
        append_field(sig, s.runtime);
        append_field(sig, std::to_string(s.tick_interval));
        append_field(sig, s.binary_wasm ? "1" : "0");
        append_field(sig, s.source);
    }

    if (sig == snapshot_signature_) {
        // Same runnable set: only deliver avatar presence changes.
        for (uint32_t id : avatars) {
            if (seen_avatars_.count(id) == 0) notify_enter(id);
        }
        for (auto it = seen_avatars_.begin(); it != seen_avatars_.end(); ) {
            if (avatars.count(*it) == 0) {
                notify_leave(*it);
                it = seen_avatars_.erase(it);
            } else {
                ++it;
            }
        }
        for (uint32_t id : avatars) seen_avatars_.insert(id);
        online_user_ids_.assign(seen_avatars_.begin(), seen_avatars_.end());
        std::sort(online_user_ids_.begin(), online_user_ids_.end());
        return false;
    }

    stop_sandboxes();
    modules_ = std::move(modules);
    snapshot_signature_ = std::move(sig);
    seen_avatars_.clear();

    online_user_ids_.assign(avatars.begin(), avatars.end());
    std::sort(online_user_ids_.begin(), online_user_ids_.end());

    for (const auto& cand : scripts) {
        Entry entry;
        entry.entity_id = cand.entity_id;
        entry.script_id = std::string(kClientScriptIdPrefix) + std::to_string(cand.entity_id);
        entry.name = cand.name.empty() ? entry.script_id : cand.name;
        entry.runtime = cand.runtime;
        entry.service = cand.service;
        entry.fuel_limit = std::min<uint64_t>(cand.fuel_limit, limits.wasm_tick_fuel);
        entry.tick_interval = cand.tick_interval;
        entry.generation = ++generation_counter_;
        // Client runtimes always run on the client machine; gui_*/input/camera
        // and other client-scoped capabilities require Client/Editor contexts.
        entry.caps = std::make_shared<std::unordered_set<std::string>>(
            crumblt::capabilities::filter_for_context(
                options_.capabilities, cand.context, /*on_client_machine=*/true));

        if (cand.runtime == "luau") {
            auto sb = std::make_unique<crumblt::luau::LuauSandbox>();
            sb->caller_context = cand.context;
            sb->allow_server_services = options_.allow_editor;
            sb->player_service = player_service_;
            if (!sb->init(&room_, limits.luau_instruction_budget,
                          static_cast<size_t>(std::min<uint64_t>(limits.memory_limit_bytes,
                              crumblt::luau::kMaxMemoryLimitBytes)),
                          &registry_, &id_to_entity_, &next_ugc_id_,
                          entry.caps.get(), &online_user_ids_,
                          entry.script_id, entry.generation, false, cand.entity_id,
                          limits.spawn_limit)) {
                crumblt::log::warn(room_.tick, static_cast<int32_t>(cand.entity_id),
                    static_cast<int32_t>(my_entity_id_), "ClientScript",
                    "Failed to initialize Luau sandbox for " + entry.script_id + ": " + sb->last_error);
                continue;
            }
            sb->host_ctx.local_user_entity_id = my_entity_id_;
            sb->host_ctx.script_name = entry.name;
            sb->host_ctx.script_context = cand.context;
            sb->host_ctx.current_tick = room_.tick;
            sb->host_ctx.clock_seconds = clock_seconds_;
            sb->host_ctx.physics_world = physics_world_;
            sb->host_ctx.log_limiter.set_limits(limits.log_lines_per_sec, 1.0);
            sb->max_module_depth = limits.max_module_depth;
            sb->max_tick_callbacks = limits.max_tick_callbacks;
            sb->set_remote_runtime(&remotes_);
            sb->bind_bridge(&bridge_, cand.entity_id, cand.service, false);
            sb->bind_gui(&gui_runtime_, entry.entity_id);
            for (const auto& m : modules_) {
                crumblt::luau::ModuleSource ms;
                ms.name = m.name;
                ms.path = m.path;
                ms.runtime = m.runtime;
                ms.source = m.source;
                ms.entity_id = m.entity_id;
                ms.service = m.service;
                sb->register_module(ms);
            }
            const std::string chunk_name = cand.name.empty() ? "ClientScript" : cand.name;
            const bool loaded = sb->load_source(cand.source, chunk_name);
            entry.luau = std::move(sb);
            drain_output(entry);
            if (!loaded) {
                crumblt::log::warn(room_.tick, static_cast<int32_t>(cand.entity_id),
                    static_cast<int32_t>(my_entity_id_), "ClientScript",
                    "Failed to load Luau client script " + entry.script_id + ": " +
                    (entry.luau ? entry.luau->last_error : std::string("unknown error")));
                if (entry.luau) entry.luau->cleanup();
                entry.luau.reset();
                gui_runtime_.document().destroy_owned_by(entry.entity_id);
                continue;
            }
            entry.loaded = true;
        } else {
            auto sb = std::make_unique<crumblt::wasm::WasmSandbox>();
            const uint64_t init_fuel = std::min<uint64_t>(cand.fuel_limit, limits.wasm_fuel_limit);
            if (!sb->init(&room_, init_fuel,
                          static_cast<size_t>(std::min<uint64_t>(limits.memory_limit_bytes,
                              crumblt::wasm::kMaxMemoryLimitBytes)),
                          &registry_, &id_to_entity_, &next_ugc_id_,
                          entry.caps.get(), &online_user_ids_,
                          entry.script_id, entry.generation, false, cand.entity_id,
                          limits.spawn_limit)) {
                crumblt::log::warn(room_.tick, static_cast<int32_t>(cand.entity_id),
                    static_cast<int32_t>(my_entity_id_), "ClientScript",
                    "Failed to initialize WASM sandbox for " + entry.script_id + ": " + sb->last_error);
                continue;
            }
            sb->host_ctx.local_user_entity_id = my_entity_id_;
            sb->host_ctx.script_name = entry.name;
            sb->host_ctx.script_context = cand.context;
            sb->host_ctx.current_tick = room_.tick;
            sb->host_ctx.clock_seconds = clock_seconds_;
            sb->host_ctx.physics_world = physics_world_;
            sb->host_ctx.log_limiter.set_limits(limits.log_lines_per_sec, 1.0);
            sb->host_ctx.remote_runtime = &remotes_;
            sb->bind_gui(&gui_runtime_, entry.entity_id);
            const std::string chunk_name = cand.name.empty() ? "ClientScript" : cand.name;
            const bool loaded = cand.binary_wasm
                ? sb->load_wasm(reinterpret_cast<const uint8_t*>(cand.source.data()),
                                cand.source.size(), chunk_name)
                : sb->load_wat(cand.source, chunk_name);
            entry.wasm = std::move(sb);
            if (!loaded) {
                crumblt::log::warn(room_.tick, static_cast<int32_t>(cand.entity_id),
                    static_cast<int32_t>(my_entity_id_), "ClientScript",
                    "Failed to load WASM client script " + entry.script_id + ": " +
                    entry.wasm->last_error);
                entry.wasm->cleanup();
                entry.wasm.reset();
                gui_runtime_.document().destroy_owned_by(entry.entity_id);
                continue;
            }
            entry.loaded = true;
        }
        entries_.push_back(std::move(entry));
    }

    // Newly built scripts learn about every avatar already present.
    for (uint32_t id : online_user_ids_) notify_enter(id);
    seen_avatars_ = avatars;
    return true;
}

void ClientScriptRuntime::tick(double dt_seconds) {
    if (std::isfinite(dt_seconds) && dt_seconds > 0.0) clock_seconds_ += dt_seconds;
    remotes_.set_time(clock_seconds_);
    gui_runtime_.set_tick(static_cast<int64_t>(room_.tick));
    // Drain runtime-originated GUI events (hover/click/text/focus) once per
    // tick and fan them out to every sandbox, so one script cannot consume
    // events meant for another script's listeners. Draining even with no
    // scripts keeps the bounded queue from filling with stale events.
    std::vector<crumblt::gui::GuiEvent> frame_gui_events;
    gui_runtime_.drain_events(frame_gui_events);
    for (auto& entry : entries_) {
        if (!entry.loaded) continue;
        entry.tick_counter++;
        const uint64_t tick_value = static_cast<uint64_t>(room_.tick);
        // M5 GUI pump runs every tick (even on skipped script intervals) so
        // host tweens and queued input events stay in sync with the frame.
        const bool run_this_tick = !(entry.tick_interval > 1 &&
            (entry.tick_counter % entry.tick_interval) != 0);
        if (entry.luau) {
            entry.luau->host_ctx.current_tick = room_.tick;
            entry.luau->host_ctx.clock_seconds = clock_seconds_;
            entry.luau->host_ctx.physics_world = physics_world_;
            entry.luau->pump_gui_events(static_cast<int64_t>(tick_value), dt_seconds,
                                        frame_gui_events);
            if (!run_this_tick) continue;
            // execute_on_tick also pumps the task scheduler when on_tick is absent.
            if (!entry.luau->execute_on_tick(dt_seconds)) {
                crumblt::log::warn(room_.tick, static_cast<int32_t>(entry.entity_id),
                    static_cast<int32_t>(my_entity_id_), "ClientScript",
                    "on_tick failed for " + entry.script_id + ": " + entry.luau->last_error);
                entry.luau->despawn_owned_entities();
                gui_runtime_.document().destroy_owned_by(entry.entity_id);
            }
            drain_output(entry);
        } else if (entry.wasm) {
            entry.wasm->host_ctx.current_tick = room_.tick;
            entry.wasm->host_ctx.clock_seconds = clock_seconds_;
            entry.wasm->host_ctx.physics_world = physics_world_;
            entry.wasm->pump_gui_events(static_cast<int64_t>(tick_value), dt_seconds,
                                        frame_gui_events);
            if (!run_this_tick) continue;
            if (!entry.wasm->has_on_tick) continue;
            if (!entry.wasm->execute_on_tick(entry.fuel_limit)) {
                crumblt::log::warn(room_.tick, static_cast<int32_t>(entry.entity_id),
                    static_cast<int32_t>(my_entity_id_), "ClientScript",
                    "on_tick failed for " + entry.script_id);
                entry.wasm->despawn_owned_entities();
                gui_runtime_.document().destroy_owned_by(entry.entity_id);
            }
        }
    }
}

void ClientScriptRuntime::stop() {
    stop_sandboxes();
    // Safety sweep: remove any remaining entities owned by client scripts
    // (e.g. a script that re-tagged an entity or was unloaded mid-flight).
    std::vector<entt::entity> leftovers;
    const size_t prefix_len = std::char_traits<char>::length(kClientScriptIdPrefix);
    for (auto [entity, owner] : registry_.view<const crumblt::ecs::UgcOwner>().each()) {
        if (owner.script_id.size() >= prefix_len &&
            owner.script_id.compare(0, prefix_len, kClientScriptIdPrefix) == 0) {
            leftovers.push_back(entity);
        }
    }
    for (entt::entity entity : leftovers) {
        if (registry_.valid(entity)) registry_.destroy(entity);
    }
    prune_id_map();
    modules_.clear();
    snapshot_signature_.clear();
    seen_avatars_.clear();
    online_user_ids_.clear();
}

} // namespace crumblt::client_script
