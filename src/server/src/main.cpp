#include <iostream>
#include <fstream>
#include <chrono>
#include <thread>
#include <csignal>
#include <atomic>
#include <cmath>
#include <vector>
#include <string>
#include <cstring>
#include <sstream>
#include <set>
#include <algorithm>
#include <cctype>
#include <unordered_set>
#include <unordered_map>
#include <filesystem>
#include <iterator>
#include <memory>
#include <mutex>
#include <deque>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <timeapi.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#endif
#include "crumblt/core/net_ws.hpp"
#include <wasmtime.h>
#include "crumblt/core/room_state.hpp"
#include "crumblt/core/ecs.hpp"
#include "crumblt/core/logger.hpp"
#include "crumblt/core/physics.hpp"
#include "crumblt/core/datastore.hpp"
#include "crumblt/core/identity.hpp"
#include "crumblt/core/auth.hpp"
#include "crumblt/core/tokens.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/json.hpp"
#include "crumblt/core/room_schema.hpp"
#include "crumblt/core/gui.hpp"
#include "self_tests.hpp"

namespace {
    std::atomic<bool> g_running{true};
    const std::string DEFAULT_STATE_FILE = "room_state.json";
    constexpr enet_uint16 SERVER_PORT = crumblt::io::kDefaultRoomPort;

    void signal_handler(int signal) {
        if (signal == SIGINT || signal == SIGTERM) {
            std::cout << "\n[Server] Shutdown signal received. Exiting loop...\n";
            g_running = false;
        }
    }

    // Keep Windows timer resolution at 1 ms so the absolute 50 ms tick
    // deadline isn't quantized to the default 15.625 ms quantum.
    struct TimerResolutionGuard {
#ifdef _WIN32
        bool active{false};
        TimerResolutionGuard() { active = (timeBeginPeriod(1) == TIMERR_NOERROR); }
        ~TimerResolutionGuard() { if (active) timeEndPeriod(1); }
#endif
    };
}

#include "crumblt/core/wasm_sandbox.hpp"
#include "crumblt/core/luau_sandbox.hpp"
#include "crumblt/core/remotes.hpp"
#include "crumblt/core/avatar_animation.hpp"
#include "crumblt/core/native_plugin.hpp"
#include "server_helpers.hpp"
#include "server_peer.hpp"
using crumblt::server_peer::RoomRuntimePaths;
using crumblt::server_peer::PeerReplicationState;
using crumblt::server_peer::PeerSession;

using crumblt::wasm::WasmSandbox;

int main(int argc, char* argv[]) {
    TimerResolutionGuard timer_resolution;
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    // Optional arguments
    int max_ticks = -1;
    enet_uint16 port = SERVER_PORT;
    bool run_self_tests = false;
    bool dump_state_flag = false;
    std::string manifest_override;
    std::string script_override;
    std::string room_arg;
    std::string room_id_arg;
    std::string rooms_dir_arg;
    std::string status_file_arg;
    std::string tokens_file_arg;
    int64_t idle_timeout_seconds = 30 * 60;
    bool idle_timeout_explicit = false;
    std::string bind_arg = crumblt::io::kLoopbackHost;

    auto print_server_usage = []() { std::cout << "Usage: crumblt-server [options]\n  --port <n>  --bind <addr>  --room <id|path>  --room-id <id>  --rooms-dir <p>\n  --tokens-file <p>  --status-file <p>  --manifest <p>  --script <p>\n  --idle-timeout <d>  --ticks <n>  --run-self-tests  --dump-state  --help\n"; };
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto need_value = [&](const char* flag) -> std::string { if (i + 1 >= argc) { std::cerr << "[Server] Missing value for " << flag << "\n"; print_server_usage(); std::exit(2); } return argv[++i]; };
        if (arg == "--help" || arg == "-h") { print_server_usage(); return 0; } else if (arg == "--ticks") {
            uint64_t parsed = 0;
            if (!crumblt::server_helpers::parse_uint_strict(need_value("--ticks"), 1000000000ull, parsed)) {
                std::cerr << "[Server] Invalid --ticks value\n";
                return 2;
            }
            max_ticks = static_cast<int>(parsed);
        } else if (arg == "--port") {
            uint64_t parsed = 0;
            if (!crumblt::server_helpers::parse_uint_strict(need_value("--port"), 65535ull, parsed) || parsed == 0) {
                std::cerr << "[Server] Invalid --port value\n";
                return 2;
            }
            port = static_cast<enet_uint16>(parsed);
        } else if (arg == "--bind") {
            bind_arg = need_value("--bind");
        } else if (arg == "--run-spikes" || arg == "--run-self-tests") {
            run_self_tests = true;
        } else if (arg == "--skip-spike-a") {
            // Backwards-compatible no-op: self-tests are opt-in now.
        } else if (arg == "--manifest") {
            manifest_override = need_value("--manifest");
        } else if (arg == "--script") {
            script_override = need_value("--script");
        } else if (arg == "--room") {
            room_arg = need_value("--room");
        } else if (arg == "--room-id") {
            room_id_arg = need_value("--room-id");
        } else if (arg == "--rooms-dir") {
            rooms_dir_arg = need_value("--rooms-dir");
        } else if (arg == "--tokens-file") {
            tokens_file_arg = need_value("--tokens-file");
        } else if (arg == "--status-file") {
            status_file_arg = need_value("--status-file");
        } else if (arg == "--idle-timeout") {
            int64_t seconds = 0;
            if (!crumblt::io::parse_duration(need_value("--idle-timeout"), seconds)) {
                std::cerr << "[Server] Invalid --idle-timeout value\n";
                return 2;
            }
            idle_timeout_seconds = seconds;
            idle_timeout_explicit = true;
        } else if (arg == "-dump-state" || arg == "--dump-state") {
            dump_state_flag = true;
        } else { std::cerr << "[Server] Unknown argument: " << arg << "\n"; print_server_usage(); return 2; }
    }
    (void)idle_timeout_explicit;
    // Stage 1: if supervisor passed --tokens-file, require room:join scope.
    // Identity: usr_<fnv64(user_id + "\0" + room_id)> when bearer present,
    // legacy token-derived identity otherwise (dev/direct runs).
    crumblt::auth::TokenStore join_tokens;
    bool join_tokens_loaded = false;
    if (!tokens_file_arg.empty()) {
        std::string text;
        if (!crumblt::io::read_file(tokens_file_arg, text) ||
            !crumblt::auth::tokens_from_json(text, join_tokens)) {
            // Fail closed: a supervisor-launched room server must never fall
            // back to client-claimed identities when its token store is
            // missing or unreadable.
            std::cerr << "[Server] ERROR: could not load --tokens-file; refusing to start\n";
            return 2;
        }
        join_tokens_loaded = true;
    }
    // resolved user_id per peer is filled in handle_join_request below via this map keyed by pointer.
    std::unordered_map<ENetPeer*, std::string> bearer_user_by_peer;

    // Room-ID mode: --room <id> (or --room-id <id>) loads
    // rooms/<id>/room.json and rooms/<id>/state.json. A --room value that
    // contains a path separator or ends in .json keeps the legacy path mode.
    RoomRuntimePaths room_paths;
    std::string room_path = DEFAULT_STATE_FILE;
    if (!room_id_arg.empty()) {
        room_paths.room_mode = true;
        room_paths.room_id = room_id_arg;
    } else if (!room_arg.empty()) {
        const bool has_separator = room_arg.find('/') != std::string::npos ||
                                   room_arg.find('\\') != std::string::npos;
        const bool ends_json = room_arg.size() >= 5 &&
                               room_arg.compare(room_arg.size() - 5, 5, ".json") == 0;
        if (has_separator || ends_json) {
            room_path = room_arg;
        } else {
            room_paths.room_mode = true;
            room_paths.room_id = room_arg;
        }
    }
    if (room_paths.room_mode) {
        if (!crumblt::server_peer::is_valid_room_id_value(room_paths.room_id)) {
            std::cerr << "[Server] Invalid room id: " << room_paths.room_id << "\n";
            return 2;
        }
        namespace fs = std::filesystem;
        room_paths.rooms_dir = rooms_dir_arg.empty() ? fs::path("rooms") : fs::path(rooms_dir_arg);
        room_paths.room_dir = room_paths.rooms_dir / room_paths.room_id;
        room_paths.room_json = room_paths.room_dir / "room.json";
        room_paths.state_json = room_paths.room_dir / "state.json";
        room_paths.status_json = status_file_arg.empty()
            ? (room_paths.room_dir / "status.json")
            : fs::path(status_file_arg);
        std::error_code ec;
        if (fs::is_regular_file(room_paths.state_json, ec)) {
            room_path = room_paths.state_json.generic_string();
        } else if (fs::is_regular_file(room_paths.room_json, ec)) {
            room_path = room_paths.room_json.generic_string();
        } else {
            std::cerr << "[Server] Room '" << room_paths.room_id
                      << "' not found under " << room_paths.rooms_dir.generic_string() << "\n";
            return 2;
        }
        room_paths.persist_path = room_paths.state_json;
    } else {
        room_paths.persist_path = room_path;
        if (!status_file_arg.empty()) room_paths.status_json = status_file_arg;
    }

    // Refuse to run a room whose JSON no longer satisfies the ECS schema.
    if (room_paths.room_mode) {
        std::string raw;
        std::string validation_error;
        if (!crumblt::io::read_file(room_path, raw, &validation_error, crumblt::server_helpers::kMaxRoomJsonBytes) ||
            !crumblt::room::validate_room_json(raw, validation_error)) {
            std::cerr << "[Server] Invalid room JSON (" << crumblt::io::sanitize_log_text(room_path, 512) << "): "
                      << crumblt::io::sanitize_log_text(validation_error, 512) << "\n";
            return 3;
        }
    }

    // M5: room-level StarterGui document lives in the optional top-level "ui"
    // section of the room/state JSON. It is never part of WorldSnapshot or
    // the wire snapshot; gui-capable clients receive it once via ui_sync.
    crumblt::gui::GuiDocument room_ui_doc;
    bool has_room_ui = false;
    auto read_room_ui_section = [&](const std::string& path, crumblt::gui::GuiDocument& out, bool& present) -> bool {
        present = false;
        std::string raw;
        std::string rerr;
        if (!crumblt::io::read_file(path, raw, &rerr, crumblt::server_helpers::kMaxRoomJsonBytes)) return false;
        std::string uerr;
        bool p = false;
        if (!crumblt::gui::gui_room_ui_from_json(raw, out, p, &uerr)) {
            std::cerr << "[Server] Invalid room ui section in " << crumblt::io::sanitize_log_text(path, 512)
                      << ": " << crumblt::io::sanitize_log_text(uerr, 512) << "\n";
            return false;
        }
        present = p;
        return true;
    };
    {
        bool loaded_ok = read_room_ui_section(room_path, room_ui_doc, has_room_ui);
        // An older state.json may predate the room's ui section; fall back to
        // room.json (room-id mode) so the authored StarterGui is not lost.
        if (loaded_ok && !has_room_ui && room_paths.room_mode &&
            room_paths.state_json.generic_string() == room_path &&
            std::filesystem::is_regular_file(room_paths.room_json)) {
            crumblt::gui::GuiDocument from_room;
            bool p = false;
            if (read_room_ui_section(room_paths.room_json.generic_string(), from_room, p) && p) {
                room_ui_doc = std::move(from_room);
                has_room_ui = true;
            }
        }
    }
    auto serialize_state_with_ui = [&](const crumblt::ecs::WorldSnapshot& snap) -> std::string {
        std::string text = snap.to_json();
        if (has_room_ui) {
            std::string embedded = crumblt::gui::gui_room_ui_embed(text, &room_ui_doc);
            if (!embedded.empty()) text = std::move(embedded);
        }
        return text;
    };
    // Atomic state writer: <target>.tmp -> rename so an interrupted autosave
    // never truncates state.json.
    auto atomic_save_snapshot = [&](const crumblt::ecs::WorldSnapshot& snap) -> bool {
        std::string write_error;
        if (!crumblt::io::atomic_write_file(room_paths.persist_path, serialize_state_with_ui(snap), &write_error)) {
            std::cerr << "[Server] Failed to persist state to "
                      << room_paths.persist_path.generic_string() << ": " << write_error << "\n";
            return false;
        }
        return true;
    };

    if (dump_state_flag) {
        crumblt::ecs::WorldSnapshot dump_snap;
        if (!crumblt::ecs::WorldSnapshot::load_from_file(room_path, dump_snap)) {
            if (room_paths.room_mode) {
                std::cerr << "[Server] Could not load room state: " << room_path << "\n";
                return 2;
            }
            dump_snap = crumblt::ecs::WorldSnapshot::create_default();
        }
        dump_snap.print_summary();
        std::cout << "[Server] State dump complete. Exiting.\n";
        return 0;
    }

    if (enet_initialize() != 0) {
        std::cerr << "[Server] Failed to initialize ENet!\n";
        return 1;
    }

    if (bind_arg.empty() || bind_arg.size() > 255) {
        std::cerr << "[Server] Invalid --bind value\n";
        enet_deinitialize();
        return 2;
    }
    ENetAddress address{};
    address.host = ENET_HOST_ANY;
    address.port = port;
    if (enet_address_set_host(&address, bind_arg.c_str()) != 0) {
        std::cerr << "[Server] Could not resolve bind address: " << crumblt::io::sanitize_log_text(bind_arg, 64) << "\n";
        enet_deinitialize();
        return 2;
    }
    in_addr bind_in{};
    bind_in.s_addr = address.host == ENET_HOST_ANY ? htonl(INADDR_LOOPBACK) : address.host;
    char bind_text[INET_ADDRSTRLEN]{};
    if (!inet_ntop(AF_INET, &bind_in, bind_text, sizeof(bind_text))) {
        std::strncpy(bind_text, crumblt::io::kLoopbackHost, sizeof(bind_text) - 1);
    }

    // Create server host (max 64 clients, 2 channels, 0 bandwith limits)
    ENetHost* server = enet_host_create(&address, 64, 2, 0, 0);
    if (!server) {
        std::cerr << "[Server] Failed to create ENet server host on " << bind_text << ":" << port << "!\n";
        enet_deinitialize();
        return 1;
    }
    // Room servers are reached through the supervisor tunnel at /room/<id>;
    // direct loopback diagnostics may still dial "/".
    if (room_paths.room_mode) {
        enet_host_set_expected_path(server, "/room/" + room_paths.room_id);
    }

    std::cout << "========================================\n";
    std::cout << " Starting crumblt-server (headless)\n";
    std::cout << " Listening on " << bind_text << ":" << port << " (20Hz authoritative tick)\n";
    if (room_paths.room_mode) {
        std::cout << " Room ID: " << room_paths.room_id
                  << " | State: " << room_paths.state_json.generic_string()
                  << " | Idle timeout: " << idle_timeout_seconds << "s\n";
    }
    std::cout << "========================================\n";

    crumblt::ecs::WorldSnapshot ecs_state;
    bool room_state_loaded_from_file = false;
    if (crumblt::ecs::WorldSnapshot::load_from_file(room_path, ecs_state)) {
        room_state_loaded_from_file = true;
        crumblt::log::info(0, -1, -1, "Server", "Existing ECS registry state loaded from " + room_path);
        if (room_paths.room_mode && room_path == room_paths.room_json.generic_string()) {
            std::string write_error;
            if (!crumblt::io::atomic_write_file(room_paths.state_json, serialize_state_with_ui(ecs_state), &write_error)) {
                crumblt::log::warn(0, -1, -1, "Persistence",
                    "Could not seed state.json from room.json: " + write_error);
            }
        }
    } else {
        if (room_paths.room_mode) {
            std::cerr << "[Server] Failed to load room state from " << room_path << "\n";
            enet_host_destroy(server);
            enet_deinitialize();
            return 2;
        }
        crumblt::log::info(0, -1, -1, "Server", "No existing ECS state found (" + room_path + "). Initializing default ECS world state.");
        ecs_state = crumblt::ecs::WorldSnapshot::create_default();
        atomic_save_snapshot(ecs_state);
        crumblt::log::info(0, -1, -1, "Server", "Default ECS state persisted to " + room_path);
    }
    ecs_state.print_summary();

    // Run Phase 1 ECS Core Verification (opt-in self-test)
    if (run_self_tests) {
        crumblt::server_selftests::run_phase1_ecs_test();
    }

    // Initialize Authoritative ECS Registry
    crumblt::Registry world_registry;
    std::unordered_map<uint32_t, entt::entity> id_to_entity;
    struct ServerPlayerSim {
        crumblt::physics::PlayerBody body;
        float target_x{0.0f};
        float target_z{0.0f};
        bool has_target{false};
        bool jump_pending{false};
        // Phase 2b: queued relative movement inputs (move_delta) from newer
        // clients, with the seq stamped on ack at apply time. Summed and
        // speed-capped per tick; empty = fall back to position-target chase
        // (released-client compat path).
        crumblt::math::Vec3 pending_move_delta{0.0f, 0.0f, 0.0f};
        uint64_t pending_move_seq{0};
        bool jump_pending_seq_valid{false};
    };
    std::unordered_map<uint32_t, ServerPlayerSim> player_sim;
    // Native Jolt world: static colliders, dynamic (unanchored) parts, and
    // player capsules all live in this persistent Jolt PhysicsSystem.
    crumblt::physics::PhysicsWorld physics_world;
    // M7 room-scoped persistent key-value store (capability "datastore"):
    // one JSON file next to the room state file.
    std::string room_datastore_path = "room_datastore.json";
    {
        std::filesystem::path rp(room_path);
        if (rp.has_parent_path()) room_datastore_path = (rp.parent_path() / "room_datastore.json").string();
    }
    crumblt::datastore::DataStore room_datastore(room_datastore_path);
    {
        std::string ds_err;
        if (!room_datastore.load(ds_err)) {
            crumblt::log::warn(0, -1, -1, "Datastore", "datastore load failed (starting empty): " + ds_err);
        }
    }
    uint32_t next_ugc_id = 500;
    std::vector<uint32_t> online_user_ids;

    ecs_state.apply_to(world_registry);

    // M4/B6: new rooms (no room file yet) and rooms that already reference an
    // animated avatar use the default animated rig for spawned players.
    // v1.5.0-era rooms loaded without any avatar model field keep the capsule.
    bool room_avatar_anim_enabled = true;
    if (room_state_loaded_from_file) {
        room_avatar_anim_enabled = false;
        for (const auto& e : ecs_state.entities) {
            if (e.has_appearance && !e.appearance.model_asset.empty()) {
                room_avatar_anim_enabled = true;
                break;
            }
        }
    }

    // Avatars are connection-scoped; never carry stale avatars across a restart.
    {
        std::vector<entt::entity> stale_avatars;
        auto avatar_view = world_registry.view<crumblt::ecs::Avatar>();
        for (auto entity : avatar_view) stale_avatars.push_back(entity);
        for (auto entity : stale_avatars) {
            if (world_registry.valid(entity)) world_registry.destroy(entity);
        }
    }

    id_to_entity.clear();
    {
        auto tf_view = world_registry.view<crumblt::ecs::Transform>();
        for (auto entity : tf_view) {
            uint32_t id = static_cast<uint32_t>(entity);
            id_to_entity[id] = entity;
            if (id >= next_ugc_id) next_ugc_id = id + 1;
        }
    }

    // Keep legacy room state in sync for spike A tests if needed
    crumblt::RoomState room;
    room.tick = ecs_state.tick;
    room.room_name = ecs_state.room_name;
    for (const auto& e : ecs_state.entities) {
        crumblt::EntityState es;
        es.id = e.id;
        es.name = e.mesh.mesh_asset;
        if (e.has_transform) es.transform = e.transform.to_math();
        room.entities.push_back(es);
    }

    // Run Spike A Sandbox verification only when explicitly requested
    if (run_self_tests) {
        crumblt::server_selftests::run_spike_a_tests(room);
    }

    // Resolve UGC scripts + capability manifest.
    // Priority: --script override > explicit --manifest script > active Script
    // components on entities in the loaded room. Files sitting in scripts/ are
    // module storage only; they never autoload without a room Script entity.
    std::string script_path_override;
    std::string manifest_path = manifest_override.empty()
        ? crumblt::server_helpers::resolve_repo_file("scripts/script_manifest.json")
        : manifest_override;
    crumblt::server_helpers::ScriptManifest script_manifest = crumblt::server_helpers::load_script_manifest(manifest_path);
    script_path_override = script_manifest.script_path;
    auto script_capabilities = script_manifest.capabilities;

    auto resolve_script_path = [&](const std::string& raw, bool trusted_operator) -> std::string {
        namespace fs = std::filesystem;
        std::error_code ec;
        if (raw.empty() || raw.size() > 512) return "";
        if (!crumblt::server_helpers::script_extension_allowed(fs::path(raw))) return "";
        if (trusted_operator) {
            fs::path candidate(raw);
            if (!fs::is_regular_file(candidate, ec)) {
                candidate = fs::path(crumblt::server_helpers::resolve_repo_file(raw));
            }
            if (!fs::is_regular_file(candidate, ec)) return "";
            const auto size = fs::file_size(candidate, ec);
            if (ec || size > crumblt::server_helpers::kMaxScriptBytes) return "";
            return candidate.generic_string();
        }
        if (!crumblt::server_helpers::safe_relative_script_path(raw)) return "";
        std::string normalized = raw;
        std::replace(normalized.begin(), normalized.end(), '\\', '/');
        const fs::path rel(normalized);
        std::vector<std::pair<fs::path, fs::path>> candidates;
        const fs::path room_dir = room_paths.room_mode
            ? room_paths.room_dir : fs::path(room_path).parent_path();
        if (!room_dir.empty()) {
            candidates.emplace_back(room_dir, room_dir / rel);
        }
        const fs::path scripts_root(crumblt::server_helpers::resolve_repo_file("scripts"));
        if (fs::is_directory(scripts_root, ec)) {
            fs::path sub = rel;
            const std::string norm_str = rel.generic_string();
            if (norm_str.rfind("scripts/", 0) == 0) {
                sub = fs::path(norm_str.substr(8));
            }
            candidates.emplace_back(scripts_root, scripts_root / sub);
        }
        for (const auto& [root, candidate] : candidates) {
            if (!crumblt::server_helpers::path_is_within(candidate, root)) continue;
            if (!fs::is_regular_file(candidate, ec)) continue;
            const auto size = fs::file_size(candidate, ec);
            if (ec || size > crumblt::server_helpers::kMaxScriptBytes) continue;
            return candidate.generic_string();
        }
        return "";
    };

    // Read a script file for either a raw room-relative path or an already
    // resolved absolute path, bounded by the inline script size limit.
    auto read_script_file_text = [&](const std::string& raw) -> std::string {
        std::error_code ec;
        if (raw.empty()) return "";
        std::string path = raw;
        if (!std::filesystem::is_regular_file(path, ec)) {
            path = resolve_script_path(raw, false);
        }
        if (path.empty() || !std::filesystem::is_regular_file(path, ec)) return "";
        const auto size = std::filesystem::file_size(path, ec);
        if (ec || size > crumblt::server_helpers::kMaxInlineScriptBytes) return "";
        std::ifstream in(path, std::ios::binary);
        if (!in.is_open()) return "";
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    };

    // Replicated script/module entities that only carry a module_path need
    // their source in the registry snapshot so clients (and the Studio Play
    // host) can run Client/Replicated/Editor scripts and require() modules.
    auto backfill_replicated_script_sources = [&]() {
        for (auto [entity, sc] : world_registry.view<crumblt::ecs::Script>().each()) {
            if (!sc.script_source.empty() || sc.module_path.empty()) continue;
            const auto* pl = world_registry.try_get<crumblt::ecs::Placement>(entity);
            const std::string svc = pl ? crumblt::ecs::canonical_service_name(pl->service) : "Workspace";
            if (svc != "Workspace" && svc != "ReplicatedStorage" &&
                svc.rfind("PlayerStorage", 0) != 0) {
                continue;
            }
            std::string src = read_script_file_text(sc.module_path);
            if (!src.empty()) sc.script_source = std::move(src);
        }
    };

    struct ServerScriptRuntime {
        std::string path;
        std::string script_id;
        std::string inline_source;
        std::string module_name;
        uint32_t entity_id{0};
        uint64_t fuel_limit{crumblt::wasm::kDefaultTickFuel};
        uint64_t generation{0};
        bool persist_across_reload{false};
        std::filesystem::file_time_type mtime{};
        std::unique_ptr<WasmSandbox> sandbox;
        std::unique_ptr<crumblt::luau::LuauSandbox> luau_sandbox;
        std::string runtime{"wasm"}; // wasm | luau (per Script.runtime / .luau extension)
        std::string context{"Server"};
        std::string service{"ServerScriptStorage"}; // canonical home service (bridge visibility)
        bool inline_script{false};
        bool loaded{false};
        std::vector<uint8_t> state_blob;
        // Effective (context-filtered) capability set and clamped limits for
        // this script instance. shared_ptr keeps the set address stable when
        // ugc_runtimes reallocates.
        std::shared_ptr<std::unordered_set<std::string>> capabilities_set;
        bool legacy_full_object_trust{false};
        crumblt::capabilities::ScriptLimits limits{};
    };
    std::vector<ServerScriptRuntime> ugc_runtimes;
    std::unordered_set<std::string> seen_script_files;

    // Scripting API v2 (slices 2/3): one bridge for every runnable Luau
    // Script instance in this server process. Server -> client relay for
    // services.Shared.Events rides the reliable control channel as a
    // script_event packet ahead of snapshots.
    crumblt::luau::ScriptBridge script_bridge;
    script_bridge.network_fire = [&](const std::string& event_name, const crumblt::luau::ScriptValue& payload) {
        crumblt::json::Value packet_json = crumblt::json::Value::make_object();
        packet_json["type"] = crumblt::json::Value::make_string("script_event");
        packet_json["name"] = crumblt::json::Value::make_string(event_name);
        const std::string payload_text = crumblt::luau::script_value_to_json(payload);
        crumblt::json::Value payload_value;
        std::string payload_error;
        if (crumblt::json::Value::parse(payload_text, payload_value, payload_error)) {
            packet_json["payload"] = payload_value;
        } else {
            packet_json["payload"] = crumblt::json::Value::make_object();
        }
        const std::string out = packet_json.dump();
        if (out.size() > 65536) return;
        ENetPacket* packet = enet_packet_create(out.data(), out.size() + 1, ENET_PACKET_FLAG_RELIABLE);
        enet_host_broadcast(server, 0, packet);
        enet_host_flush(server);
    };

    auto attach_identity = [&](ServerScriptRuntime& rt) {
        if (rt.inline_script) {
            rt.script_id = "inline:" + std::to_string(rt.entity_id);
        } else {
            rt.script_id = crumblt::server_helpers::stable_script_id(rt.path);
        }
        rt.persist_across_reload = crumblt::server_helpers::manifest_persist_for(script_manifest, rt.script_id);
        rt.capabilities_set = std::make_shared<std::unordered_set<std::string>>(
            crumblt::server_helpers::effective_capabilities_for(
                script_manifest, rt.script_id, rt.context, /*on_client_machine=*/false));
        rt.limits = crumblt::server_helpers::manifest_limits(script_manifest);
    };

    const bool explicit_script_requested = !script_override.empty() ||
        (!manifest_override.empty() && !script_path_override.empty());

    auto populate_runtimes = [&]() {
        ugc_runtimes.clear();
        seen_script_files.clear();
        const size_t script_runtime_limit = std::max<size_t>(1,
            crumblt::server_helpers::manifest_limits(script_manifest).max_scripts_per_room);
        auto runtime_limit_reached = [&]() {
            if (ugc_runtimes.size() < script_runtime_limit) return false;
            crumblt::log::warn(room.tick, -1, -1, "ScriptSandbox",
                "Script runtime limit (" + std::to_string(script_runtime_limit) + ") reached; extra scripts ignored");
            return true;
        };
        if (!script_override.empty()) {
            ServerScriptRuntime rt;
            rt.path = resolve_script_path(script_override, true);
            if (rt.path.empty()) {
                crumblt::log::warn(room.tick, -1, -1, "ScriptSandbox",
                    "Script override rejected by path/size policy");
                return;
            }
            rt.module_name = "UGC_LiveScript";
            rt.runtime = std::filesystem::path(rt.path).extension().string() == ".luau" ? "luau" : "wasm";
            attach_identity(rt);
            ugc_runtimes.push_back(std::move(rt));
            return;
        }
        if (!manifest_override.empty() && !script_path_override.empty()) {
            ServerScriptRuntime rt;
            rt.path = resolve_script_path(script_path_override, false);
            if (rt.path.empty()) {
                crumblt::log::warn(room.tick, -1, -1, "ScriptSandbox",
                    "Manifest script rejected by path/size policy");
                return;
            }
            rt.module_name = "UGC_LiveScript";
            rt.runtime = std::filesystem::path(rt.path).extension().string() == ".luau" ? "luau" : "wasm";
            attach_identity(rt);
            ugc_runtimes.push_back(std::move(rt));
            return;
        }
        // Active room Script components select room-specific behavior.
        for (const auto& e : ecs_state.entities) {
            if (!e.has_script || !e.script.is_active) continue;
            // ModuleScripts never auto-run; they are required on demand.
            if (e.script.is_module) continue;
            // Context decides which machine runs a script: only Server and
            // Replicated contexts execute on the server process.
            std::string spec_context = "Server";
            {
                crumblt::ecs::ScriptContext ctx = crumblt::ecs::ScriptContext::Server;
                if (!crumblt::ecs::script_context_from_name(e.script.script_context, ctx)) {
                    if (!e.script.script_context.empty()) {
                        crumblt::log::warn(room.tick, static_cast<int32_t>(e.id),
                            static_cast<int32_t>(e.id), "ScriptSandbox",
                            "Unknown Script.context '" + e.script.script_context + "'; script ignored");
                        continue;
                    }
                    ctx = crumblt::ecs::ScriptContext::Server; // legacy absent = Server
                }
                if (!crumblt::ecs::script_context_runs_on_server(ctx)) continue;
                spec_context = crumblt::ecs::script_context_name(ctx);
            }
            if (runtime_limit_reached()) break;
            bool added = false;
            if (!e.script.module_path.empty()) {
                const std::string resolved = resolve_script_path(e.script.module_path, false);
                std::error_code ec;
                if (!resolved.empty() && std::filesystem::is_regular_file(resolved, ec)) {
                    const std::string key = crumblt::server_helpers::canonical_script_key(resolved);
                    if (seen_script_files.insert(key).second) {
                        ServerScriptRuntime rt;
                        rt.runtime = e.script.runtime;
                        rt.path = resolved;
                        rt.entity_id = e.id;
                        rt.context = spec_context;
                        rt.module_name = "UGC_LiveScript";
                        attach_identity(rt);
                        ugc_runtimes.push_back(std::move(rt));
                    }
                    added = true;
                }
            }
            if (!added && !e.script.script_source.empty()) {
                if (e.script.script_source.size() > crumblt::server_helpers::kMaxInlineScriptBytes) {
                    crumblt::log::warn(room.tick, static_cast<int32_t>(e.id), static_cast<int32_t>(e.id),
                        "ScriptSandbox", "Inline script_source exceeds size limit; ignored");
                    continue;
                }
                ServerScriptRuntime rt;
                rt.runtime = e.script.runtime;
                rt.inline_script = true;
                rt.inline_source = e.script.script_source;
                rt.entity_id = e.id;
                rt.context = spec_context;
                rt.module_name = "UGC_RoomScript";
                attach_identity(rt);
                ugc_runtimes.push_back(std::move(rt));
                added = true;
            }
        }
    };

    auto print_runtimes = [&]() {
        for (const auto& rt : ugc_runtimes) {
            const size_t cap_count = rt.capabilities_set ? rt.capabilities_set->size() : 0;
            if (rt.inline_script) {
                std::cout << "[Server] UGC script: inline script_source from " << room_path
                          << " (capabilities: " << cap_count << ")\n";
            } else {
                std::cout << "[Server] UGC script path: " << rt.path
                          << " (capabilities: " << cap_count << ")\n";
            }
        }
        if (ugc_runtimes.empty()) {
            std::cout << "[Server] No active UGC script (no --script, explicit --manifest "
                         "script, or active Script component in the room).\n";
        }
    };

    backfill_replicated_script_sources();
    populate_runtimes();
    print_runtimes();
    // Amendment slice 3: every script runtime is materialized as a
    // ServerScriptStorage entity in the server registry (Script + Placement +
    // Name). It is NEVER replicated (slice 2 predicate drops the service), so
    // capturing snapshots only sees it through the registry: capture() iterates
    // Transform entities, and these script entities carry none -- they are
    // filtered twice over. Owned Workspace props keep a NUMERIC owner_entity_id
    // pointing back here; despawn_owned matches on script_id string server-side.
    // Entities loaded from old flat rooms keep their Script components and now
    // also get Placement(ServerScriptStorage inherited from their service field
    // default Workspace -- compat: room Script selection above still works
    // because populate_runtimes reads ecs_state, not registry service).
    {
        uint32_t next_sss_id = 900000;
        const auto name_of = [](size_t pos) { return "ServerScript_" + std::to_string(pos); };
        for (size_t i = 0; i < ugc_runtimes.size(); ++i) {
            auto& rt = ugc_runtimes[i];
            uint32_t sid = rt.entity_id != 0 ? rt.entity_id : next_sss_id++;
            if (rt.entity_id == 0) rt.entity_id = sid;
            while (id_to_entity.count(sid) != 0 && !(rt.entity_id != 0 && sid == rt.entity_id && world_registry.valid(id_to_entity[sid]))) { sid = next_sss_id++; rt.entity_id = sid; }
            // Room-loaded script entities already exist in the registry:
            // keep their Script (source/context/module) and their Placement
            // (a Workspace/ReplicatedStorage script must keep replicating to
            // clients). Explicit overrides get a fresh ServerScriptStorage
            // entity with no Transform (capture() skips it, and the slice-2
            // service filter is the second gate if one appears).
            entt::entity se;
            auto existing = id_to_entity.find(sid);
            if (existing != id_to_entity.end() && world_registry.valid(existing->second)) {
                se = existing->second;
                if (!world_registry.all_of<crumblt::ecs::Script>(se)) {
                    crumblt::ecs::Script sc;
                    sc.runtime = rt.runtime;
                    sc.module_path = rt.inline_script ? std::string{} : rt.path;
                    sc.is_active = true;
                    world_registry.emplace<crumblt::ecs::Script>(se, sc);
                }
            } else {
                se = world_registry.create(static_cast<entt::entity>(sid));
                id_to_entity[sid] = se;
                crumblt::ecs::Script sc;
                sc.runtime = rt.runtime;
                sc.module_path = rt.inline_script ? std::string{} : rt.path;
                sc.is_active = true;
                world_registry.emplace<crumblt::ecs::Script>(se, sc);
                world_registry.emplace<crumblt::ecs::Name>(se, name_of(i));
                crumblt::ecs::Placement pl;
                pl.service = "ServerScriptStorage";
                pl.has_parent = false;
                world_registry.emplace<crumblt::ecs::Placement>(se, pl);
            }
            if (const auto* pl = world_registry.try_get<crumblt::ecs::Placement>(se)) {
                rt.service = crumblt::ecs::canonical_service_name(pl->service);
            }
        }
        if (!ugc_runtimes.empty()) {
            crumblt::log::info(room.tick, -1, -1, "ScriptSandbox",
                "Materialized " + std::to_string(ugc_runtimes.size()) +
                " script entit(y/ies) under ServerScriptStorage (amendment slice 3)");
        }
    }



    auto send_peer_json = [&](ENetPeer* target, const std::string& json, bool reliable, int channel = 0) {
        ENetPacket* packet = enet_packet_create(json.data(), json.size() + 1,
            reliable ? ENET_PACKET_FLAG_RELIABLE : ENET_PACKET_FLAG_UNSEQUENCED);
        enet_peer_send(target, channel, packet);
    };

    // M2 remotes: server-side RemoteRuntime shared by every script runtime in
    // this room. peer ids are joined avatar entity ids. Reliable hint maps to
    // control channel 0; unreliable to channel 1 (same split as replication).
    crumblt::remotes::RemoteRuntime room_remotes(crumblt::remotes::RemoteSide::Server);
    room_remotes.set_max_payload_bytes(static_cast<size_t>(
        crumblt::server_helpers::manifest_limits(script_manifest).max_payload_bytes));
    room_remotes.set_remote_resolver([&](const std::string& name, crumblt::remotes::RemoteKind kind, uint32_t& out_id) {
        return crumblt::remotes::find_remote_entity_in_registry(world_registry, &id_to_entity, name, kind, out_id);
    });
    room_remotes.set_send_to_client([&](uint32_t peer_id, const std::string& json, bool reliable) {
        for (size_t i = 0; i < server->peerCount; ++i) {
            ENetPeer* peer = &server->peers[i];
            if (peer->state != ENET_PEER_STATE_CONNECTED) continue;
            auto* ps = static_cast<PeerSession*>(peer->data);
            if (!ps || !ps->joined || !ps->remotes || ps->entity_id != peer_id) continue;
            send_peer_json(peer, json, reliable, reliable ? 0 : 1);
            enet_host_flush(server);
            return;
        }
    });
    room_remotes.set_peer_provider([&]() {
        std::vector<uint32_t> ids;
        for (size_t i = 0; i < server->peerCount; ++i) {
            ENetPeer* peer = &server->peers[i];
            if (peer->state != ENET_PEER_STATE_CONNECTED) continue;
            auto* ps = static_cast<PeerSession*>(peer->data);
            if (ps && ps->joined && ps->remotes && ps->entity_id != 0) ids.push_back(ps->entity_id);
        }
        return ids;
    });
    room_remotes.set_peer_position([&](uint32_t peer_id, crumblt::math::Vec3& out) -> bool {
        auto it = id_to_entity.find(peer_id);
        if (it == id_to_entity.end() || !world_registry.valid(it->second)) return false;
        const auto* tf = world_registry.try_get<crumblt::ecs::Transform>(it->second);
        if (!tf) return false;
        out = tf->position;
        return true;
    });
    {
        crumblt::remotes::RemoteHooks rh;
        auto prepare_ctx = [&](ServerScriptRuntime& rt) {
            if (rt.luau_sandbox) {
                rt.luau_sandbox->host_ctx.current_tick = room.tick;
                rt.luau_sandbox->host_ctx.clock_seconds = static_cast<double>(room.tick) / 20.0;
                rt.luau_sandbox->host_ctx.physics_world = &physics_world;
                rt.luau_sandbox->host_ctx.datastore = &room_datastore;
            } else if (rt.sandbox) {
                rt.sandbox->host_ctx.current_tick = room.tick;
                rt.sandbox->host_ctx.clock_seconds = static_cast<double>(room.tick) / 20.0;
                rt.sandbox->host_ctx.physics_world = &physics_world;
                rt.sandbox->host_ctx.datastore = &room_datastore;
            }
        };
        rh.on_event = [&](const std::string& name, const std::string& payload_json, uint32_t caller_id) {
            for (auto& rt : ugc_runtimes) {
                if (!rt.loaded) continue;
                prepare_ctx(rt);
                if (rt.luau_sandbox) (void)rt.luau_sandbox->dispatch_remote_event(name, payload_json, caller_id, true);
                else if (rt.sandbox) (void)rt.sandbox->dispatch_remote_event(name, payload_json, caller_id, true);
            }
        };
        rh.on_invoke = [&](const std::string& name, const std::string& payload_json, uint32_t caller_id,
                           std::string& result_json, std::string& error) -> bool {
            std::string last_no_handler = "ERR_NO_HANDLER no remote invoke handler";
            for (auto& rt : ugc_runtimes) {
                if (!rt.loaded) continue;
                prepare_ctx(rt);
                std::string res, err;
                bool handled = false;
                if (rt.luau_sandbox) handled = rt.luau_sandbox->dispatch_remote_invoke(name, payload_json, caller_id, true, res, err);
                else if (rt.sandbox) handled = rt.sandbox->dispatch_remote_invoke(name, payload_json, caller_id, true, res, err);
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
        rh.on_result = [&](uint32_t cid, bool ok, const std::string& result_json, const std::string& error) {
            for (auto& rt : ugc_runtimes) {
                if (!rt.loaded) continue;
                prepare_ctx(rt);
                if (rt.luau_sandbox) {
                    if (rt.luau_sandbox->pending_remote_invokes.count(cid) == 0) continue;
                    rt.luau_sandbox->resolve_remote_invoke(cid, ok, result_json, error);
                } else if (rt.sandbox) {
                    rt.sandbox->resolve_remote_invoke(cid, ok, result_json, error);
                }
            }
        };
        rh.on_error = [&](uint32_t cid, const std::string& error) {
            crumblt::log::warn(room.tick, -1, -1, "Remote",
                "remote error (cid=" + std::to_string(cid) + "): " + error);
        };
        room_remotes.set_hooks(std::move(rh));
    }

    auto load_runtime = [&](ServerScriptRuntime& rt, bool initial_load) -> bool {
        if (!rt.inline_script) {
            std::error_code ec;
            auto mt = std::filesystem::last_write_time(rt.path, ec);
            if (!ec) rt.mtime = mt;
        }
        // Re-read the manifest so a persist_across_reload edit takes effect on
        // the next reload without restarting the server.
        script_manifest = crumblt::server_helpers::load_script_manifest(manifest_path);
        script_capabilities = script_manifest.capabilities;
        rt.persist_across_reload = crumblt::server_helpers::manifest_persist_for(script_manifest, rt.script_id);
        rt.capabilities_set = std::make_shared<std::unordered_set<std::string>>(
            crumblt::server_helpers::effective_capabilities_for(
                script_manifest, rt.script_id, rt.context, /*on_client_machine=*/false));
        rt.limits = crumblt::server_helpers::manifest_limits(script_manifest);

        // Item 3: capture state blob BEFORE despawn/cleanup (persist-gated).
        if (rt.persist_across_reload && rt.sandbox) {
            std::vector<uint8_t> blob;
            if (rt.sandbox->capture_state_blob(blob)) rt.state_blob = std::move(blob);
            else if (rt.sandbox->has_on_serialize) {
                crumblt::log::warn(room.tick, -1, -1, "ScriptSandbox",
                    "State capture failed for " + rt.script_id + ": " + rt.sandbox->last_error);
            }
        }
        if (rt.persist_across_reload && rt.luau_sandbox) {
            std::vector<uint8_t> blob;
            if (rt.luau_sandbox->capture_state_blob(blob)) rt.state_blob = std::move(blob);
            else if (rt.luau_sandbox->has_on_serialize) {
                crumblt::log::warn(room.tick, -1, -1, "ScriptSandbox",
                    "Luau state capture failed for " + rt.script_id + ": " + rt.luau_sandbox->last_error);
            }
        }
        // Default lifecycle: despawn the previous instance's owned entities
        // BEFORE the new instance's init runs (no duplicate props). Opt-in
        // persistence keeps them tagged for tag-based re-acquisition.
        if ((rt.sandbox || rt.luau_sandbox) && !rt.persist_across_reload) {
            size_t removed = WasmSandbox::despawn_owned(world_registry, id_to_entity, rt.script_id);
            if (removed > 0) {
                crumblt::log::info(room.tick, -1, -1, "ScriptSandbox",
                    "Despawned " + std::to_string(removed) + " script-owned entities before reload of " + rt.script_id);
            }
        }
        rt.generation++;
        if (rt.runtime == "luau") {
            auto candidate = std::make_unique<crumblt::luau::LuauSandbox>();
            candidate->caller_context = rt.context;
            candidate->allow_server_services = true;
            if (!rt.capabilities_set) {
                rt.capabilities_set = std::make_shared<std::unordered_set<std::string>>(
                    crumblt::server_helpers::effective_capabilities_for(
                        script_manifest, rt.script_id, rt.context, false));
                rt.legacy_full_object_trust = crumblt::server_helpers::legacy_full_object_trust_for(
                    script_manifest, rt.script_id);
            }
            const auto& limits = rt.limits;
            if (!candidate->init(&room, limits.luau_instruction_budget,
                                 static_cast<size_t>(std::min<uint64_t>(limits.memory_limit_bytes,
                                     crumblt::luau::kMaxMemoryLimitBytes)),
                                 &world_registry, &id_to_entity, &next_ugc_id,
                                 rt.capabilities_set.get(), &online_user_ids,
                                 rt.script_id, rt.generation, rt.persist_across_reload, rt.entity_id,
                                 limits.spawn_limit)) {
                crumblt::log::error(room.tick, -1, -1, "ScriptSandbox",
                    "Failed to initialize Luau script sandbox: " + (rt.inline_script ? std::string("inline script_source") : rt.path));
                return false;
            }
            candidate->host_ctx.script_name = rt.module_name.empty() ? rt.script_id : rt.module_name;
            candidate->host_ctx.script_context = rt.context;
            candidate->host_ctx.current_tick = room.tick;
            candidate->host_ctx.clock_seconds = static_cast<double>(room.tick) / 20.0;
            candidate->host_ctx.physics_world = &physics_world;
            candidate->host_ctx.datastore = &room_datastore;
            candidate->host_ctx.legacy_full_object_trust = rt.legacy_full_object_trust;
            candidate->host_ctx.log_limiter.set_limits(limits.log_lines_per_sec, 1.0);
            candidate->max_module_depth = limits.max_module_depth;
            candidate->max_tick_callbacks = limits.max_tick_callbacks;
            candidate->set_remote_runtime(&room_remotes);
            if (rt.persist_across_reload && !rt.state_blob.empty()) candidate->pending_restore_blob = rt.state_blob;
            candidate->bind_bridge(&script_bridge, rt.entity_id, rt.service, true);
            // Register every active ModuleScript entity for require(). Modules
            // never auto-run; Luau modules load lazily in the requirer's sandbox.
            for (auto [ment, msc] : world_registry.view<const crumblt::ecs::Script>().each()) {
                if (!msc.is_module || !msc.is_active) continue;
                std::string msrc = msc.script_source;
                if (msrc.empty() && !msc.module_path.empty()) {
                    msrc = read_script_file_text(msc.module_path);
                }
                if (msrc.empty()) continue;
                crumblt::luau::ModuleSource ms;
                if (const auto* mn = world_registry.try_get<crumblt::ecs::Name>(ment)) {
                    ms.name = mn->value;
                }
                ms.path = msc.module_path;
                ms.runtime = msc.runtime.empty() ? "wasm" : msc.runtime;
                ms.source = std::move(msrc);
                ms.entity_id = static_cast<uint32_t>(ment);
                if (const auto* mpl = world_registry.try_get<crumblt::ecs::Placement>(ment)) {
                    ms.service = crumblt::ecs::canonical_service_name(mpl->service);
                }
                candidate->register_module(ms);
            }
            bool loaded = rt.inline_script
                ? candidate->load_source(rt.inline_source, rt.module_name)
                : candidate->load_file(rt.path, rt.module_name);
            if (!loaded) {
                if (!rt.persist_across_reload) crumblt::luau::LuauSandbox::despawn_owned(world_registry, id_to_entity, rt.script_id);
                candidate->cleanup();
                if (rt.luau_sandbox) rt.luau_sandbox->bind_bridge(&script_bridge, rt.entity_id, rt.service, true);
                crumblt::log::error(room.tick, -1, -1, "ScriptSandbox",
                    "Failed to load Luau script: " + (rt.inline_script ? std::string("inline script_source") : rt.path) + " (" + candidate->last_error + ")");
                return false;
            }
            if (rt.sandbox) rt.sandbox->cleanup();
            if (rt.luau_sandbox) rt.luau_sandbox->cleanup();
            rt.sandbox.reset();
            rt.luau_sandbox = std::move(candidate);
            rt.loaded = true;
            std::string where = rt.inline_script
                ? ("inline room script from " + room_path)
                : ("Luau script from room entity: " + rt.path);
            crumblt::log::info(room.tick, -1, -1, "ScriptSandbox",
                std::string(initial_load ? "Loaded " : "Reloaded ") + where);
            return true;
        }
        auto candidate = std::make_unique<WasmSandbox>();
        if (!rt.capabilities_set) {
            rt.capabilities_set = std::make_shared<std::unordered_set<std::string>>(
                crumblt::server_helpers::effective_capabilities_for(
                    script_manifest, rt.script_id, rt.context, false));
            rt.legacy_full_object_trust = crumblt::server_helpers::legacy_full_object_trust_for(
                script_manifest, rt.script_id);
        }
        const auto& limits = rt.limits;
        const uint64_t init_fuel = std::min<uint64_t>(rt.fuel_limit, limits.wasm_fuel_limit);
        if (!candidate->init(&room, init_fuel,
                             static_cast<size_t>(std::min<uint64_t>(limits.memory_limit_bytes,
                                 crumblt::wasm::kMaxMemoryLimitBytes)),
                             &world_registry, &id_to_entity, &next_ugc_id,
                             rt.capabilities_set.get(), &online_user_ids,
                             rt.script_id, rt.generation, rt.persist_across_reload, rt.entity_id,
                             limits.spawn_limit)) {
            crumblt::log::error(room.tick, -1, -1, "ScriptSandbox",
                "Failed to initialize UGC script sandbox: " + (rt.inline_script ? std::string("inline script_source") : rt.path));
            return false;
        }
        candidate->host_ctx.script_name = rt.module_name.empty() ? rt.script_id : rt.module_name;
        candidate->host_ctx.script_context = rt.context;
        candidate->host_ctx.current_tick = room.tick;
        candidate->host_ctx.clock_seconds = static_cast<double>(room.tick) / 20.0;
        candidate->host_ctx.physics_world = &physics_world;
        candidate->host_ctx.datastore = &room_datastore;
        candidate->host_ctx.legacy_full_object_trust = rt.legacy_full_object_trust;
        candidate->host_ctx.log_limiter.set_limits(limits.log_lines_per_sec, 1.0);
        candidate->host_ctx.remote_runtime = &room_remotes;
        if (rt.persist_across_reload && !rt.state_blob.empty()) candidate->pending_restore_blob = rt.state_blob;
        // Scripting API v2 WASM parity (section 7): WASM stays server-only
        // and reaches Luau server scripts through the same bridge/context
        // rules as env.call_script / env.require.
        candidate->host_ctx.call_script_host = [&](uint32_t target_id, const std::string& fn_name,
                                                   const std::string& args_json) -> bool {
            const crumblt::luau::ScriptValue arg = crumblt::luau::script_value_from_json(args_json);
            const bool has_arg = arg.type != crumblt::luau::ScriptValue::Type::Nil;
            std::string err;
            if (!crumblt::luau::bridge_call_export(script_bridge, rt.entity_id, "Server", true,
                                                   target_id, fn_name, arg, has_arg, nullptr, err)) {
                crumblt::log::warn(room.tick, -1, -1, "ScriptSandbox",
                    "WASM env.call_script failed (" + rt.script_id + "): " + err);
                return false;
            }
            return true;
        };
        candidate->host_ctx.require_script_host = [&](uint32_t target_id) -> bool {
            if (crumblt::luau::bridge_require_allowed(script_bridge, rt.entity_id, "Server", true, target_id)) {
                return true;
            }
            entt::entity target = entt::null;
            const auto found = id_to_entity.find(target_id);
            if (found != id_to_entity.end() && world_registry.valid(found->second)) {
                target = found->second;
            } else if (world_registry.valid(static_cast<entt::entity>(target_id))) {
                target = static_cast<entt::entity>(target_id);
            }
            if (target == entt::null) return false;
            const auto* sc = world_registry.try_get<crumblt::ecs::Script>(target);
            if (!sc || !sc->is_active || !sc->is_module) return false;
            std::string svc = "Workspace";
            if (const auto* pl = world_registry.try_get<crumblt::ecs::Placement>(target)) {
                svc = crumblt::ecs::canonical_service_name(pl->service);
            }
            return crumblt::luau::context_allows_require_script("Server", "Module", svc, true);
        };
        bool loaded = rt.inline_script
            ? candidate->load_wat(rt.inline_source, rt.module_name)
            : candidate->load_file(rt.path, rt.module_name);
        if (!loaded) {
            if (!rt.persist_across_reload) {
                WasmSandbox::despawn_owned(world_registry, id_to_entity, rt.script_id);
            }
            candidate->cleanup();
            crumblt::log::error(room.tick, -1, -1, "ScriptSandbox",
                "Failed to load UGC script: " + (rt.inline_script ? std::string("inline script_source") : rt.path));
            return false;
        }
        if (rt.sandbox) rt.sandbox->cleanup();
        rt.sandbox = std::move(candidate);
        rt.loaded = true;
        std::string where = rt.inline_script
            ? ("inline room script from " + room_path)
            : ("UGC script from room entity: " + rt.path);
        crumblt::log::info(room.tick, -1, -1, "ScriptSandbox",
            std::string(initial_load ? "Loaded " : "Reloaded ") + where);
        return true;
    };

    // A previous server run leaves its spawned props in the persistent room.
    // For default (non-persistent) scripts, remove those stale owned entities
    // before init so a restart does not stack duplicate props.
    for (const auto& rt : ugc_runtimes) {
        if (rt.persist_across_reload) continue;
        size_t removed = WasmSandbox::despawn_owned(world_registry, id_to_entity, rt.script_id);
        if (removed > 0) {
            crumblt::log::info(room.tick, -1, -1, "ScriptSandbox",
                "Removed " + std::to_string(removed) + " stale script-owned entities from previous run of " + rt.script_id);
        }
    }

    auto handle_runtime_failure = [&](ServerScriptRuntime& rt, const char* phase) {
        if (rt.persist_across_reload || (!rt.sandbox && !rt.luau_sandbox)) return;
        size_t removed = WasmSandbox::despawn_owned(world_registry, id_to_entity, rt.script_id);
        crumblt::log::warn(room.tick, -1, -1, "ScriptSandbox",
            std::string("Script execution failed during ") + phase + " for " + rt.script_id +
            "; despawned " + std::to_string(removed) + " owned entities (persist_across_reload=false)");
    };

    size_t loaded_scripts = 0;
    for (auto& rt : ugc_runtimes) {
        if (load_runtime(rt, true)) ++loaded_scripts;
    }
    // Item 5: trusted native plugins (operator-installed, manifest-listed).
    // Loaded once at startup; changing the list requires a server restart
    // (documented fallback). Native code is NOT sandboxed - unlike WASM,
    // it runs with full process privileges; only operator-placed files
    // listed in trusted_native under a native/ directory ever load.
    std::vector<crumblt::native::NativePlugin> native_plugins;
    for (const auto& np_path : script_manifest.trusted_native) {
        crumblt::native::NativePlugin plugin;
        std::string np_error;
        if (crumblt::native::load_native_plugin(np_path, plugin, np_error)) {
            crumblt::log::info(room.tick, -1, -1, "NativePlugin",
                "Loaded trusted native plugin " + plugin.name + " (" + plugin.path + "); restart the server to reload it");
            native_plugins.push_back(std::move(plugin));
        } else {
            crumblt::log::warn(room.tick, -1, -1, "NativePlugin",
                "Native plugin refused: " + np_error);
        }
    }
    const bool script_requested = explicit_script_requested || !ugc_runtimes.empty();
    if (loaded_scripts > 0) {
        std::cout << "[Server] WASM UGC Sandbox loaded and active in 20Hz ECS simulation loop ("
                  << loaded_scripts << " script(s)).\n";
    } else if (script_requested) {
        std::cerr << "[Server] Failed to load one or more UGC scripts.\n";
    }

    // --- Room hosting state: deterministic identity, occupancy, idle lifecycle ---
    std::string active_room_key = room_paths.room_mode
        ? room_paths.room_id
        : (room.room_name.empty() ? std::string("default") : room.room_name);
    int joined_player_count = 0;
    // Driven only by transport disconnect events: 0 means no disconnect has
    // happened yet (the idle timer does not run for a freshly spawned room).
    int64_t last_player_left_at = 0;
    bool status_dirty = true;
    // In-process tick timing (Phase 1 re-baseline CPU gap, 2026-12-26): OS
    // process-CPU counters read 0 for supervisor-spawned (Job Object) servers,
    // so the server self-reports tick work. tick_work_us covers the whole
    // per-tick body (events..replication); cpu_pct_1core = work/budget.
    int64_t tick_work_us_total = 0;
    int64_t tick_work_us_max = 0;
    int64_t tick_budget_us_total = 0;
    int tick_timed_count = 0;
    // Item 2 trigger probe: in-tick JSON wire serialization only (keyframe +
    // delta to_json). Binary swap is warranted only if ser_pct_of_work > 5%.
    int64_t ser_us_total = 0;
    int64_t ser_us_max = 0;

    auto write_status_file = [&]() {
        if (room_paths.status_json.empty()) return;
        crumblt::json::Value root = crumblt::json::Value::make_object();
        root["room_id"] = crumblt::json::Value::make_string(room_paths.room_mode ? room_paths.room_id : active_room_key);
        root["room_name"] = crumblt::json::Value::make_string(room.room_name);
        root["status"] = crumblt::json::Value::make_string(joined_player_count > 0 ? "running" : "idle");
        root["players"] = crumblt::json::Value::make_integer(joined_player_count);
        root["connected_tunnels"] = crumblt::json::Value::make_integer(
            static_cast<int64_t>(server->connectedPeers));
        const uint32_t max_occ = crumblt::server_peer::world_max_occupants(world_registry);
        root["max_occupants"] = crumblt::json::Value::make_integer(max_occ > 0 ? max_occ : 64);
        root["tick"] = crumblt::json::Value::make_integer(static_cast<int64_t>(room.tick));
        root["tick_work_us_total"] = crumblt::json::Value::make_integer(tick_work_us_total);
        root["tick_work_us_max"] = crumblt::json::Value::make_integer(tick_work_us_max);
        root["tick_budget_us_total"] = crumblt::json::Value::make_integer(tick_budget_us_total);
        root["tick_timed_count"] = crumblt::json::Value::make_integer(tick_timed_count);
        root["cpu_pct_1core"] = crumblt::json::Value::make_number(tick_budget_us_total > 0
            ? 100.0 * static_cast<double>(tick_work_us_total) / static_cast<double>(tick_budget_us_total) : 0.0);
        root["ser_us_total"] = crumblt::json::Value::make_integer(ser_us_total);
        root["ser_us_max"] = crumblt::json::Value::make_integer(ser_us_max);
        root["ser_pct_of_work"] = crumblt::json::Value::make_number(tick_work_us_total > 0
            ? 100.0 * static_cast<double>(ser_us_total) / static_cast<double>(tick_work_us_total) : 0.0);
        root["port"] = crumblt::json::Value::make_integer(port);
        // Interest (Phase 2b item 1): aggregate replication counters.
        {
            uint64_t tot_pkts = 0, tot_bytes = 0; uint32_t vis_sum = 0; uint32_t vis_n = 0;
            for (size_t i = 0; i < server->peerCount; ++i) {
                auto* s = static_cast<PeerSession*>(server->peers[i].data);
                if (!s) continue;
                tot_pkts += s->rep.sent_packets; tot_bytes += s->rep.sent_bytes;
                vis_sum += s->rep.last_visible_entities; if (s->rep.last_visible_entities) ++vis_n;
            }
            root["replication_packets"] = crumblt::json::Value::make_unsigned(tot_pkts);
            root["replication_bytes"] = crumblt::json::Value::make_unsigned(tot_bytes);
            root["avg_visible_entities"] = crumblt::json::Value::make_number(vis_n ? static_cast<double>(vis_sum) / vis_n : 0.0);
            root["interest_radius"] = crumblt::json::Value::make_number(crumblt::ecs::room_settings_or_default(world_registry).interest_radius);
        }
        root["last_player_left_at"] = crumblt::json::Value::make_integer(last_player_left_at);
        root["idle_timeout_seconds"] = crumblt::json::Value::make_integer(idle_timeout_seconds);
        root["updated_at"] = crumblt::json::Value::make_string(crumblt::io::utc_now_iso8601());
        std::string write_error;
        if (!crumblt::io::atomic_write_file(room_paths.status_json, root.dump(2), &write_error)) {
            // Avoid spamming logs every tick if the status path is unwritable.
            static int64_t last_status_error_log = 0;
            const int64_t now_s = crumblt::io::unix_now_seconds();
            if (now_s - last_status_error_log >= 10) {
                last_status_error_log = now_s;
                crumblt::log::warn(room.tick, -1, -1, "Persistence",
                    "Could not write status file: " + write_error);
            }
        }
    };

    // Interest (Phase 2b item 1): recipient avatar position from the
    // authoritative snapshot (registry identity == session entity_id).
    auto interest_pos_for = [&](const crumblt::ecs::WorldSnapshot& snap, PeerSession* session) -> std::optional<crumblt::math::Vec3> {
        if (!session || session->entity_id == 0) return std::nullopt;
        for (const auto& e : snap.entities) {
            if (e.id == session->entity_id && e.has_transform) return e.transform.position;
        }
        return std::nullopt;
    };
    auto filtered_for = [&](const crumblt::ecs::WorldSnapshot& snap, PeerSession* session) {
        const std::string recipient = session ? session->user_id : std::string{};
        const float radius = snap.room_settings.interest_radius;
        crumblt::ecs::WorldSnapshot out;
        if (radius <= 0.0f || !session) out = crumblt::ecs::filter_snapshot_for_recipient(snap, recipient);
        else {
            auto pos = interest_pos_for(snap, session);
            if (!pos) out = crumblt::ecs::filter_snapshot_for_recipient(snap, recipient);
            else out = crumblt::ecs::filter_snapshot_for_recipient_interest(snap, recipient, pos, radius, &session->rep.interest_kept);
        }
        // M4: peers that did not advertise avatar_anim_v1 never receive the
        // avatar extension components; their baseline/deltas stay byte-for-byte
        // legacy-shaped.
        if (!session || !session->avatar_anim) {
            for (auto& e : out.entities) {
                e.has_appearance = false;
                e.appearance = crumblt::ecs::AvatarAppearance{};
                e.has_animator = false;
                e.animator = crumblt::ecs::AvatarAnimator{};
            }
        }
        return out;
    };
    auto send_full_snapshot_to = [&](ENetPeer* target, PeerSession* session) {
        // Amendment §2: every wire snapshot goes through is_replicated_entity.
        // Pre-join (no user_id yet) the recipient is anonymous: PlayerStorage
        // is dropped, server-only services are always dropped.
        const std::string recipient = session ? session->user_id : std::string{};
        auto raw_snap = crumblt::ecs::WorldSnapshot::capture(world_registry, room.tick, room.room_name);
        auto snap = filtered_for(raw_snap, session);
        const bool send_avatar = session && session->avatar_anim;
        if (session && session->binary_wire) { const std::string bin = snap.to_binary(session->remotes, send_avatar); ENetPacket* pkt = enet_packet_create(bin.data(), bin.size() + 1, ENET_PACKET_FLAG_RELIABLE); enet_peer_send(target, 0, pkt); }
        else send_peer_json(target, snap.to_json(send_avatar), true, 0);
        if (session) {
            session->rep.has_baseline = true;
            session->rep.sent_history.clear();
            const uint32_t visible = static_cast<uint32_t>(snap.entities.size());
            session->rep.interest_kept.clear();
            for (const auto& e : snap.entities) session->rep.interest_kept.insert(e.id);
            session->rep.last_visible_entities = visible;
            session->rep.push_sent_snapshot(snap);
        }
        return snap;
    };

    // M5: reliable channel-0 JSON carrying the room StarterGui document to
    // gui-capable peers only (peers that advertised "gui_v1":1). Older
    // clients never see it; the world snapshot wire format is unchanged.
    auto send_ui_sync = [&](ENetPeer* target, PeerSession* session) {
        if (!target || !session || !session->gui) return;
        crumblt::json::Value msg = crumblt::json::Value::make_object();
        msg["type"] = crumblt::json::Value::make_string("ui_sync");
        msg["version"] = crumblt::json::Value::make_integer(1);
        msg["present"] = crumblt::json::Value::make_bool(has_room_ui);
        std::string doc_json;
        if (has_room_ui) {
            std::string derr;
            doc_json = room_ui_doc.to_json(&derr);
        }
        msg["document"] = crumblt::json::Value::make_string(doc_json);
        send_peer_json(target, msg.dump(), true, 0);
    };

    auto reject_join = [&](ENetPeer* target, PeerSession* session, const std::string& reason) {
        if (session) session->join_rejected = true;
        crumblt::json::Value rej = crumblt::json::Value::make_object();
        rej["type"] = crumblt::json::Value::make_string("join_rejected");
        rej["reason"] = crumblt::json::Value::make_string(reason);
        send_peer_json(target, rej.dump(), true, 0);
        enet_host_flush(server);
        crumblt::log::warn(room.tick, static_cast<int32_t>(target->incomingPeerID), -1, "Join",
            "Rejected join: " + reason);
    };

    auto avatar_slot_free = [&](uint32_t candidate) -> bool {
        if (candidate < 100 || candidate >= 500) return false;
        if (id_to_entity.count(candidate) != 0) return false;
        const entt::entity probe = static_cast<entt::entity>(candidate);
        if (world_registry.valid(probe)) return false;
        return true;
    };

    auto create_avatar_for_session = [&](ENetPeer* target, PeerSession& session, uint32_t preferred_entity_id) -> bool {
        uint32_t entity_id = preferred_entity_id;
        if (!avatar_slot_free(entity_id)) {
            entity_id = 0;
            for (uint32_t candidate = 100; candidate < 500; ++candidate) {
                if (avatar_slot_free(candidate)) {
                    entity_id = candidate;
                    break;
                }
            }
        }
        if (entity_id == 0) return false;

        const crumblt::math::Vec3 spawn = crumblt::server_peer::world_spawn_position(world_registry,
            static_cast<size_t>(std::max(0, joined_player_count)));
        entt::entity pe = static_cast<entt::entity>(entity_id);
        pe = world_registry.create(pe);
        id_to_entity[entity_id] = pe;
        world_registry.emplace<crumblt::ecs::Transform>(pe, spawn);
        world_registry.emplace<crumblt::ecs::Mesh>(pe, "models/avatar_capsule.obj", "materials/player.mat");
        world_registry.emplace<crumblt::ecs::Avatar>(pe, session.user_id, session.username,
                                                     static_cast<uint32_t>(target->incomingPeerID));
        if (room_avatar_anim_enabled) {
            // Default animated rig (Addendum B6). Mesh stays as legacy-peer and
            // missing-asset capsule fallback.
            world_registry.emplace<crumblt::ecs::AvatarAppearance>(pe, crumblt::avatar::default_animated_appearance());
            world_registry.emplace<crumblt::ecs::AvatarAnimator>(pe, crumblt::avatar::default_avatar_animator());
        }
        {
            auto& sim = player_sim[entity_id];
            sim = ServerPlayerSim{};
            sim.body = crumblt::physics::PlayerBody{};
            sim.target_x = spawn.x;
            sim.target_z = spawn.z;
            sim.has_target = true;
        }
        online_user_ids.push_back(entity_id);
        session.entity_id = entity_id;
        session.joined = true;
        if (joined_player_count == 0) last_player_left_at = 0;
        ++joined_player_count;
        status_dirty = true;

        crumblt::log::info(room.tick, static_cast<int32_t>(target->incomingPeerID),
            static_cast<int32_t>(entity_id), "AvatarPresence",
            "Spawned avatar for " + session.user_id + " (" + session.username + ") at [" +
            std::to_string(spawn.x) + ", " + std::to_string(spawn.y) + ", " + std::to_string(spawn.z) + "]");
        for (auto& rt : ugc_runtimes) {
            if (!rt.loaded) continue;
            if (rt.luau_sandbox) {
                rt.luau_sandbox->host_ctx.current_tick = room.tick;
                rt.luau_sandbox->host_ctx.clock_seconds = static_cast<double>(room.tick) / 20.0;
                rt.luau_sandbox->host_ctx.physics_world = &physics_world;
                rt.luau_sandbox->host_ctx.datastore = &room_datastore;
                if (!rt.luau_sandbox->has_on_user_enter) continue;
                if (!rt.luau_sandbox->execute_on_user_enter(entity_id)) handle_runtime_failure(rt, "on_user_enter");
                continue;
            }
            if (!rt.sandbox || !rt.sandbox->has_on_user_enter) continue;
            rt.sandbox->host_ctx.current_tick = room.tick;
            rt.sandbox->host_ctx.clock_seconds = static_cast<double>(room.tick) / 20.0;
            rt.sandbox->host_ctx.physics_world = &physics_world;
            rt.sandbox->host_ctx.datastore = &room_datastore;
            if (!rt.sandbox->execute_on_user_enter(entity_id,
                    std::min<uint64_t>(25000, rt.limits.wasm_tick_fuel))) {
                handle_runtime_failure(rt, "on_user_enter");
            }
        }
        return true;
    };

    auto handle_join_request = [&](ENetPeer* target, PeerSession* session, const std::string& payload) {
        if (!session) return;
        if (session->joined) {
            crumblt::json::Value acc = crumblt::json::Value::make_object();
            acc["type"] = crumblt::json::Value::make_string("join_accepted");
            acc["room_id"] = crumblt::json::Value::make_string(room_paths.room_mode ? room_paths.room_id : active_room_key);
            acc["user_id"] = crumblt::json::Value::make_string(session->user_id);
            acc["entity_id"] = crumblt::json::Value::make_integer(session->entity_id);
            acc["username"] = crumblt::json::Value::make_string(session->username);
            acc["players"] = crumblt::json::Value::make_integer(joined_player_count);
            acc["max_occupants"] = crumblt::json::Value::make_integer(crumblt::server_peer::world_max_occupants(world_registry));
            acc["remotes"] = crumblt::json::Value::make_integer(1);
            if (session->avatar_anim) acc["avatar_anim_v1"] = crumblt::json::Value::make_integer(1);
            if (session->gui) acc["gui_v1"] = crumblt::json::Value::make_integer(1);
            send_peer_json(target, acc.dump(), true, 0);
            send_ui_sync(target, session);
            enet_host_flush(server);
            return;
        }
        if (session->join_rejected) return;

        crumblt::json::Value root;
        std::string parse_error;
        if (!crumblt::json::Value::parse(payload, root, parse_error) || !root.is_object()) {
            reject_join(target, session, "malformed join_request: " + parse_error);
            return;
        }
        const std::string token = root["token"].as_string();
        std::string token_ok = "ok";
        if (token.size() < 8 || token.size() > 256) {
            token_ok.clear();
        } else {
            for (unsigned char c : token) {
                if (c < 0x21 || c > 0x7e) { token_ok.clear(); break; }
            }
        }
        if (token_ok.empty()) {
            reject_join(target, session, "invalid client token (must be 8-256 printable non-space characters)");
            return;
        }
        {
            std::string auth_error;
            if (!crumblt::auth::join_allowed(active_room_key, token, auth_error)) {
                reject_join(target, session, auth_error.empty() ? "join rejected by auth hook" : auth_error);
                return;
            }
        }
        const std::string username = crumblt::io::sanitize_username(root["username"].as_string(), "Player");
        // Item 2: binary wire opt-in (new clients send binary_wire=1; older
        // released clients never do and keep JSON).
        session->binary_wire = root["binary_wire"].as_int64(0) != 0;
        // M2 remotes opt-in (new clients send remotes=1; older clients never do).
        session->remotes = root["remotes"].as_int64(0) != 0;
        // M4 avatar animation extension opt-in + M5 GUI advertisement.
        session->avatar_anim = root["avatar_anim_v1"].as_int64(0) != 0;
        session->gui = root["gui_v1"].as_int64(0) != 0;
        std::string identity_secret = token;
        {
            const std::string bearer = root["bearer_token"].as_string();
            if (join_tokens_loaded) {
                // Supervisor mints fresh bearers into tokens.json AFTER we
                // start, so the startup copy misses later mints ("invalid
                // bearer token" on every join). Re-read on cache miss, retry.
                crumblt::auth::TokenRecord rec;
                const int64_t now_s = crumblt::io::unix_now_seconds();
                bool authed = !bearer.empty() && crumblt::auth::authorize(join_tokens, bearer, crumblt::auth::kScopeJoin, now_s, &rec);
                if (!authed && !bearer.empty() && !tokens_file_arg.empty()) {
                    std::string fresh;
                    if (crumblt::io::read_file(tokens_file_arg, fresh) && crumblt::auth::tokens_from_json(fresh, join_tokens)) {
                        authed = crumblt::auth::authorize(join_tokens, bearer, crumblt::auth::kScopeJoin, now_s, &rec);
                    }
                }
                if (authed) {
                    identity_secret = rec.user_id;
                    bearer_user_by_peer[target] = rec.user_id;
                } else {
                    // A token store is configured: every join must present a
                    // valid room:join bearer. No anonymous fallback.
                    reject_join(target, session, bearer.empty() ? "bearer token required"
                                                                 : "invalid bearer token");
                    return;
                }
            } else if (!bearer.empty()) {
                // No store configured: treat bearer presence as opaque identity secret.
                identity_secret = bearer;
            }
        }
        const std::string user_id = crumblt::identity::player_user_id(active_room_key, identity_secret);

        // The same deterministic identity cannot be present twice at once.
        for (size_t i = 0; i < server->peerCount; ++i) {
            ENetPeer* other = &server->peers[i];
            if (other == target || other->state != ENET_PEER_STATE_CONNECTED) continue;
            auto* other_session = static_cast<PeerSession*>(other->data);
            if (other_session && other_session->joined && other_session->user_id == user_id) {
                reject_join(target, session, "identity is already connected to this room");
                return;
            }
        }

        const uint32_t max_occ = crumblt::server_peer::world_max_occupants(world_registry);
        if (max_occ > 0 && joined_player_count >= static_cast<int>(max_occ)) {
            reject_join(target, session, "room is full (" + std::to_string(max_occ) + " max occupants)");
            return;
        }

        session->legacy = false;
        session->token = token;
        session->token_tag = crumblt::identity::token_tag(token);
        session->user_id = user_id;
        session->username = username;
        const uint32_t preferred_slot = crumblt::identity::player_slot(active_room_key, token);
        if (!create_avatar_for_session(target, *session, preferred_slot)) {
            reject_join(target, session, "could not allocate avatar slot");
            return;
        }

        crumblt::json::Value acc = crumblt::json::Value::make_object();
        acc["type"] = crumblt::json::Value::make_string("join_accepted");
        acc["room_id"] = crumblt::json::Value::make_string(room_paths.room_mode ? room_paths.room_id : active_room_key);
        acc["user_id"] = crumblt::json::Value::make_string(session->user_id);
        acc["entity_id"] = crumblt::json::Value::make_integer(session->entity_id);
        acc["username"] = crumblt::json::Value::make_string(session->username);
        acc["players"] = crumblt::json::Value::make_integer(joined_player_count);
        acc["max_occupants"] = crumblt::json::Value::make_integer(max_occ > 0 ? max_occ : 64);
        acc["tick"] = crumblt::json::Value::make_integer(static_cast<int64_t>(room.tick));
        acc["remotes"] = crumblt::json::Value::make_integer(1);
        if (session->avatar_anim) acc["avatar_anim_v1"] = crumblt::json::Value::make_integer(1);
        if (session->gui) acc["gui_v1"] = crumblt::json::Value::make_integer(1);
        send_peer_json(target, acc.dump(), true, 0);
        send_ui_sync(target, session);
        // Follow the acceptance with a fresh snapshot containing this avatar so
        // the client can leave "waiting for snapshot" with a consistent world.
        send_full_snapshot_to(target, session);
        enet_host_flush(server);

        crumblt::log::info(room.tick, static_cast<int32_t>(target->incomingPeerID),
            static_cast<int32_t>(session->entity_id), "Join",
            "Accepted " + user_id + " (" + username + ") token_tag=" + session->token_tag +
            " room=" + active_room_key + " port=" + std::to_string(port) +
            " players=" + std::to_string(joined_player_count));
    };

    // Publish initial status and persist periodically.
    write_status_file();
    int64_t last_status_write_ms = 0;
    auto status_now_ms = []() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };

    std::cout << "\n[Server] Running 20Hz authoritative simulation & replication loop...\n";
    std::cout << "[Server] Press Ctrl+C to stop.\n";

    auto last_save = std::chrono::steady_clock::now();
    int tick_count = 0;
    const auto tick_interval = std::chrono::microseconds(50000); // 20Hz = 50ms per tick
    auto next_tick_deadline = std::chrono::steady_clock::now();

    auto trim_copy = [](std::string value) {
        const auto not_space = [](unsigned char c) { return !std::isspace(c); };
        value.erase(value.begin(), std::find_if(value.begin(), value.end(), not_space));
        value.erase(std::find_if(value.rbegin(), value.rend(), not_space).base(), value.end());
        return value;
    };

    // Replace the authoritative world with a room snapshot loaded from disk.
    // Connected clients are disconnected so they reconnect and resync against
    // the new world instead of holding stale avatar/entity IDs.
    auto load_room_file = [&](const std::string& requested) -> bool {
        namespace fs = std::filesystem;
        std::string target = requested;
        std::error_code ec;
        fs::path path(target);
        if (!fs::exists(path, ec)) {
            const std::string resolved = crumblt::server_helpers::resolve_repo_file(target);
            if (resolved != target) {
                target = resolved;
                path = fs::path(target);
            }
        }
        if (!fs::exists(path, ec) || !fs::is_regular_file(path, ec)) {
            std::cerr << "[Server] load failed: file not found: " << requested << "\n";
            return false;
        }

        crumblt::ecs::WorldSnapshot loaded;
        if (!crumblt::ecs::WorldSnapshot::load_from_file(path.generic_string(), loaded)) {
            std::cerr << "[Server] load failed: not a valid room JSON: " << path.generic_string() << "\n";
            return false;
        }

        size_t disconnected = 0;
        for (size_t i = 0; i < server->peerCount; ++i) {
            ENetPeer* peer = &server->peers[i];
            if (auto* session = static_cast<PeerSession*>(peer->data)) {
                delete session;
                peer->data = nullptr;
            }
            if (peer->state == ENET_PEER_STATE_CONNECTED) {
                enet_peer_disconnect_now(peer, 0);
                ++disconnected;
            }
        }
        if (joined_player_count > 0) {
            last_player_left_at = crumblt::io::unix_now_seconds();
        }
        joined_player_count = 0;
        status_dirty = true;
        online_user_ids.clear();
        player_sim.clear();
        physics_world.reset();

        // Stop old script instances before the registry contents change.
        for (auto& rt : ugc_runtimes) {
            if (rt.sandbox) {
                rt.sandbox->cleanup();
                rt.sandbox.reset();
            }
        }
        for (auto& rt : ugc_runtimes) {
            if (rt.luau_sandbox) {
                rt.luau_sandbox->cleanup();
                rt.luau_sandbox.reset();
            }
        }
        ugc_runtimes.clear();
        script_bridge.peers.clear();
        seen_script_files.clear();

        world_registry.clear();
        id_to_entity.clear();
        next_ugc_id = 500;
        loaded.apply_to(world_registry);

        // Avatars are connection-scoped; a loaded room file never owns them.
        std::vector<entt::entity> stale_avatars;
        for (auto entity : world_registry.view<crumblt::ecs::Avatar>()) {
            stale_avatars.push_back(entity);
        }
        for (auto entity : stale_avatars) {
            if (world_registry.valid(entity)) world_registry.destroy(entity);
        }

        size_t world_entities = 0;
        for (auto entity : world_registry.view<crumblt::ecs::Transform>()) {
            const uint32_t id = static_cast<uint32_t>(entity);
            id_to_entity[id] = entity;
            if (id >= next_ugc_id) next_ugc_id = id + 1;
            ++world_entities;
        }

        // Room-level StarterGui document follows the loaded room file.
        {
            crumblt::gui::GuiDocument loaded_ui;
            bool loaded_has_ui = false;
            if (read_room_ui_section(path.generic_string(), loaded_ui, loaded_has_ui) && loaded_has_ui) {
                room_ui_doc = std::move(loaded_ui);
                has_room_ui = true;
            } else {
                has_room_ui = false;
                room_ui_doc = crumblt::gui::GuiDocument{};
            }
        }

        ecs_state = loaded;
        ecs_state.entities.erase(
            std::remove_if(ecs_state.entities.begin(), ecs_state.entities.end(),
                [](const crumblt::ecs::EntitySnapshot& e) { return e.has_avatar; }),
            ecs_state.entities.end()
        );
        room_path = path.generic_string();
        room_paths.persist_path = path;
        active_room_key = room_paths.room_mode
            ? room_paths.room_id
            : (loaded.room_name.empty() ? std::string("default") : loaded.room_name);
        room.tick = loaded.tick;
        room.room_name = loaded.room_name.empty() ? "Room-Alpha" : loaded.room_name;
        room.entities.clear();
        for (const auto& e : loaded.entities) {
            crumblt::EntityState es;
            es.id = e.id;
            es.name = e.mesh.mesh_asset;
            if (e.has_transform) es.transform = e.transform.to_math();
            room.entities.push_back(es);
        }

        // Re-select and reload scripts for the loaded room.
        script_manifest = crumblt::server_helpers::load_script_manifest(manifest_path);
        script_capabilities = script_manifest.capabilities;
        backfill_replicated_script_sources();
        populate_runtimes();
        print_runtimes();
        size_t loaded_scripts_now = 0;
        for (auto& rt : ugc_runtimes) {
            if (load_runtime(rt, true)) ++loaded_scripts_now;
        }
        last_save = std::chrono::steady_clock::now();

        std::cout << "[Server] Loaded room JSON: " << room_path
                  << " (" << world_entities << " entities, "
                  << loaded_scripts_now << " script(s)).\n";
        if (disconnected > 0) {
            std::cout << "[Server] Disconnected " << disconnected
                      << " client(s) to resync against the loaded room.\n";
        }
        std::cout << "[Server] Active room file is now " << room_path
                  << " (autosaves and save write here).\n";
        return true;
    };

    auto process_command = [&](std::string line) {
        line = trim_copy(std::move(line));
        if (line.empty()) return;

        const size_t split = line.find_first_of(" \t");
        std::string command = split == std::string::npos ? line : line.substr(0, split);
        std::string argument = split == std::string::npos ? std::string{} : trim_copy(line.substr(split + 1));
        std::transform(command.begin(), command.end(), command.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

        if (command == "load") {
            if (argument.empty()) {
                std::cerr << "[Server] Usage: load <path-to-room.json>\n";
                return;
            }
            if (argument.size() >= 2 &&
                ((argument.front() == '"' && argument.back() == '"') ||
                 (argument.front() == '\'' && argument.back() == '\''))) {
                argument = argument.substr(1, argument.size() - 2);
            }
            load_room_file(argument);
            return;
        }
        if (command == "save") {
            auto snapshot = crumblt::server_peer::capture_persistent_snapshot(world_registry, room.tick, room.room_name);
            if (atomic_save_snapshot(snapshot)) {
                std::cout << "[Server] Saved authoritative world to "
                          << room_paths.persist_path.generic_string() << ".\n";
                last_save = std::chrono::steady_clock::now();
            } else {
                std::cerr << "[Server] save failed: could not write "
                          << room_paths.persist_path.generic_string() << "\n";
            }
            return;
        }
        if (command == "status") {
            size_t world_entities = 0;
            for (auto entity : world_registry.view<crumblt::ecs::Transform>()) {
                (void)entity;
                ++world_entities;
            }
            size_t loaded_scripts_now = 0;
            for (const auto& rt : ugc_runtimes) {
                if (rt.loaded) ++loaded_scripts_now;
            }
            std::cout << "[Server] room=" << room_path
                      << " name=" << room.room_name
                      << " tick=" << room.tick
                      << " entities=" << world_entities
                      << " scripts=" << loaded_scripts_now
                      << " clients=" << server->connectedPeers << "\n";
            return;
        }
        if (command == "help" || command == "?") {
            std::cout << "[Server] Commands:\n"
                         "  load <path-to-room.json>  Replace the world with a room JSON file\n"
                         "  save                      Write the current world to the active room file\n"
                         "  status                    Show active room, tick, entity/script/client counts\n"
                         "  help                      Show this command list\n"
                         "  quit                      Stop the server\n";
            return;
        }
        if (command == "quit" || command == "exit" || command == "stop") {
            std::cout << "[Server] Shutdown command received. Exiting loop...\n";
            g_running = false;
            return;
        }
        std::cerr << "[Server] Unknown command: " << command
                  << " (type help for the command list)\n";
    };

    // Read terminal commands on a background thread so the 20Hz loop never
    // blocks waiting for input. The mailbox outlives this scope via shared_ptr.
    struct CommandMailbox {
        std::mutex mutex;
        std::deque<std::string> queue;
        std::atomic<bool> active{true};
    };
    auto command_mailbox = std::make_shared<CommandMailbox>();
    std::thread command_reader([command_mailbox]() {
        std::string line;
        while (command_mailbox->active.load() && std::getline(std::cin, line)) {
            std::lock_guard<std::mutex> lock(command_mailbox->mutex);
            command_mailbox->queue.push_back(std::move(line));
        }
    });
    command_reader.detach();

    std::cout << "[Server] Terminal commands enabled. Type 'help' for load/save/status/quit.\n";

    while (g_running) {
        // 0. Process terminal commands (load/save/status/help/quit).
        {
            std::deque<std::string> pending;
            {
                std::lock_guard<std::mutex> lock(command_mailbox->mutex);
                pending.swap(command_mailbox->queue);
            }
            for (auto& command : pending) {
                if (!g_running) break;
                process_command(std::move(command));
            }
        }
        if (!g_running) break;

        // Idle lifecycle: stay alive for idle_timeout_seconds after the last
        // player leaves, then flush and exit cleanly (supervisor marks inactive).
        if (idle_timeout_seconds >= 0 && joined_player_count == 0 &&
            server->connectedPeers == 0 && last_player_left_at > 0) {
            const int64_t now_unix = crumblt::io::unix_now_seconds();
            if (now_unix - last_player_left_at >= idle_timeout_seconds) {
                crumblt::log::info(room.tick, -1, -1, "Server",
                    "Room idle for " + std::to_string(idle_timeout_seconds) +
                    "s with 0 players; flushing and exiting cleanly.");
                std::cout << "[Server] Idle timeout reached (" << idle_timeout_seconds
                          << "s); shutting down cleanly.\n";
                g_running = false;
                break;
            }
        }

        // 1. Service ENet events
        ENetEvent event;
        while (enet_host_service(server, &event, 0) > 0) {
            switch (event.type) {
                case ENET_EVENT_TYPE_CONNECT: {
                    int32_t peer_id = static_cast<int32_t>(event.peer->incomingPeerID);
                    enet_peer_timeout(event.peer, 0, 3000, 5000);
                    std::string client_addr = std::to_string(event.peer->address.host & 0xFF) + "." +
                                              std::to_string((event.peer->address.host >> 8) & 0xFF) + "." +
                                              std::to_string((event.peer->address.host >> 16) & 0xFF) + "." +
                                              std::to_string((event.peer->address.host >> 24) & 0xFF) + ":" +
                                              std::to_string(event.peer->address.port);

                    crumblt::log::info(room.tick, peer_id, -1, "Network", "Client connected from " + client_addr);
                    status_dirty = true;

                    // Late-join state sync: Immediately send full ECS world snapshot reliably (channel 0).
                    // Anonymous at connect (identity arrives with join_request): filter to
                    // replicated services only -- PlayerStorage/server-only never leak here.
                    auto late_join_snap = crumblt::ecs::filter_snapshot_for_recipient(
                        crumblt::ecs::WorldSnapshot::capture(world_registry, room.tick, room.room_name), "");
                    std::string state_json = late_join_snap.to_json(false);
                    ENetPacket* packet = enet_packet_create(state_json.data(), state_json.size() + 1, ENET_PACKET_FLAG_RELIABLE);
                    enet_peer_send(event.peer, 0, packet);
                    enet_host_flush(server);

                    auto* session = new PeerSession();
                    session->rep.has_baseline = true;
                    const size_t late_join_count = late_join_snap.entities.size();
                    session->rep.sent_history.clear();
                    session->rep.push_sent_snapshot(std::move(late_join_snap));
                    event.peer->data = session;

                    crumblt::log::info(room.tick, peer_id, -1, "Replication",
                        "Dispatched late-join ECS world snapshot with " + std::to_string(late_join_count) + " entities");
                    break;
                }
                case ENET_EVENT_TYPE_RECEIVE: {
                    int32_t peer_id = static_cast<int32_t>(event.peer->incomingPeerID);
                    std::string payload(reinterpret_cast<char*>(event.packet->data), event.packet->dataLength);
                    while (!payload.empty() && payload.back() == '\0') payload.pop_back();
                    enet_packet_destroy(event.packet);
                    auto* session = static_cast<PeerSession*>(event.peer->data);

                    // Parse the message type once and dispatch on the exact
                    // value. Substring matching let a peer smuggle another
                    // message's type name into a payload to trigger extra
                    // handlers (for example "join_request" inside chat).
                    std::string msg_type;
                    if (payload.size() <= crumblt::server_helpers::kMaxJoinPayloadBytes) {
                        crumblt::json::Value hdr;
                        std::string hdr_err;
                        if (crumblt::json::Value::parse(payload, hdr, hdr_err) && hdr.is_object()) {
                            const crumblt::json::Value* tv = hdr.find("type");
                            if (tv && tv->is_string()) msg_type = tv->as_string();
                        }
                    }
                    if (msg_type == "join_request") {
                        if (payload.size() > crumblt::server_helpers::kMaxJoinPayloadBytes) {
                            reject_join(event.peer, session, "join_request exceeds size limit");
                        } else {
                            handle_join_request(event.peer, session, payload);
                        }
                    } else if (msg_type == "resync_request") {
                        if (session && payload.size() <= 1024) {
                            uint64_t have_tick = 0;
                            bool have_tick_ok = false;
                            crumblt::json::Value req;
                            std::string req_err;
                            if (crumblt::json::Value::parse(payload, req, req_err) && req.is_object()) {
                                if (const crumblt::json::Value* hv = req.find("have_tick");
                                    hv && hv->is_number()) {
                                    const double d = hv->as_number();
                                    if (d >= 0.0 && d < 9007199254740992.0) {
                                        have_tick = static_cast<uint64_t>(d);
                                        have_tick_ok = true;
                                    }
                                }
                            }
                            const crumblt::ecs::WorldSnapshot* resync_base = nullptr;
                            if (have_tick_ok) {
                                auto& hist = session->rep.sent_history;
                                for (auto it = hist.rbegin(); it != hist.rend(); ++it) {
                                    if (it->tick == have_tick) { resync_base = &*it; break; }
                                }
                            }
                            if (resync_base) {
                                auto raw_snap = crumblt::ecs::WorldSnapshot::capture(world_registry, room.tick, room.room_name);
                                auto cur_snap = filtered_for(raw_snap, session);
                                auto resync_delta = crumblt::ecs::WorldDelta::capture_delta(*resync_base, cur_snap);
                                if (!resync_delta.empty()) {
                                    const std::string wire = session->binary_wire ? resync_delta.to_binary(session->remotes, session->avatar_anim) : resync_delta.to_json(session->avatar_anim);
                                    session->rep.sent_packets++;
                                    session->rep.sent_bytes += wire.size() + 1;
                                    ENetPacket* pkt = enet_packet_create(wire.data(), wire.size() + 1, ENET_PACKET_FLAG_RELIABLE);
                                    enet_peer_send(event.peer, 0, pkt);
                                    // Restart the chain from the current snapshot;
                                    // earlier history entries are no longer valid baselines.
                                    session->rep.sent_history.clear();
                                    session->rep.push_sent_snapshot(std::move(cur_snap));
                                    session->rep.has_baseline = true;
                                }
                                enet_host_flush(server);
                                crumblt::log::info(room.tick, peer_id, -1, "Replication",
                                    "Resync requested from tick " + std::to_string(have_tick) +
                                    "; dispatched recovery delta (" + std::to_string(resync_delta.entities.size()) + " changed)");
                            } else {
                                auto resync_snap = send_full_snapshot_to(event.peer, session);
                                enet_host_flush(server);
                                crumblt::log::info(room.tick, peer_id, -1, "Replication",
                                    "Resync requested; dispatched full snapshot with " + std::to_string(resync_snap.entities.size()) + " entities");
                            }
                        }
                    } else if (msg_type.rfind("remote_", 0) == 0) {
                        // M2 remotes: only joined, opted-in peers may call remotes.
                        // Size/rate/payload validation lives in RemoteRuntime.
                        if (!session || !session->joined || !session->remotes) break;
                        room_remotes.set_time(static_cast<double>(room.tick) / 20.0);
                        room_remotes.on_client_packet(session->entity_id, payload);
                    } else if (msg_type == "chat_message") {
                        // Chat is only relayed for joined identities; the sender
                        // label always comes from the authenticated session state.
                        if (!session || !session->joined || payload.size() > crumblt::server_helpers::kMaxChatPayloadBytes) break;
                        std::string sender = session->username;
                        std::string text;
                        crumblt::json::Value msg;
                        std::string parse_error;
                        if (crumblt::json::Value::parse(payload, msg, parse_error) && msg.is_object()) {
                            text = crumblt::io::sanitize_chat_text(msg["text"].as_string(), crumblt::server_helpers::kMaxChatTextBytes);
                        }
                        if (text.empty()) break;
                        crumblt::log::info(room.tick, peer_id, -1, "ChatRelay",
                            "[" + crumblt::io::sanitize_log_text(sender, crumblt::server_helpers::kMaxChatSenderBytes) + "]: " + text);
                        crumblt::json::Value broadcast = crumblt::json::Value::make_object();
                        broadcast["type"] = crumblt::json::Value::make_string("chat_message");
                        broadcast["sender"] = crumblt::json::Value::make_string(sender);
                        broadcast["text"] = crumblt::json::Value::make_string(text);
                        const std::string out = broadcast.dump();
                        // Senders append their own chat line locally; echoing it
                        // back to the source peer would show every message twice.
                        for (size_t i = 0; i < server->peerCount; ++i) {
                            ENetPeer* other = &server->peers[i];
                            if (other == event.peer || other->state != ENET_PEER_STATE_CONNECTED) continue;
                            auto* other_session = static_cast<PeerSession*>(other->data);
                            if (!other_session || !other_session->joined) continue;
                            ENetPacket* chat_packet = enet_packet_create(
                                out.data(), out.size() + 1, ENET_PACKET_FLAG_RELIABLE);
                            if (enet_peer_send(other, 0, chat_packet) < 0) enet_packet_destroy(chat_packet);
                        }
                        enet_host_flush(server);
                    } else if (msg_type == "player_input") {
                        if (!session || !session->joined || session->join_rejected ||
                            payload.size() > crumblt::server_helpers::kMaxInputPayloadBytes) {
                            break;
                        }
                        crumblt::json::Value input;
                        std::string parse_error;
                        if (crumblt::json::Value::parse(payload, input, parse_error) &&
                            input.is_object()) {
                            float px = 0.0f, py = 1.0f, pz = 0.0f;
                            bool pos_ok = false;
                            const crumblt::json::Value* position = input.find("position");
                            if (position && position->is_array() && position->size() >= 3) {
                                const auto& coords = position->as_array();
                                if (coords[0].is_number() && coords[1].is_number() && coords[2].is_number()) {
                                    px = static_cast<float>(coords[0].as_number());
                                    py = static_cast<float>(coords[1].as_number());
                                    pz = static_cast<float>(coords[2].as_number());
                                    pos_ok = std::isfinite(px) && std::isfinite(py) && std::isfinite(pz);
                                }
                            }
                            const bool jump_requested = input["jump"].as_bool(false);
                            const int64_t sent_ms = input["sent_ms"].as_int64(0);
                            const uint64_t input_seq = input["seq"].as_uint64(0);
                            // Phase 2b: optional relative movement delta
                            // (move_delta:[dx,dz] -- client-frame horizontal
                            // displacement for this input). Newer clients send
                            // deltas for replayable reconciliation; the server
                            // validates/clamps them and acks via Avatar.
                            // Released clients omit it -> position chase below.
                            bool move_delta_ok = false;
                            float mdx = 0.0f, mdz = 0.0f;
                            if (const crumblt::json::Value* mv = input.find("move_delta"); mv && mv->is_array() && mv->size() >= 2) {
                                const auto& mc = mv->as_array();
                                if (mc[0].is_number() && mc[1].is_number()) {
                                    const double vx = mc[0].as_number(), vz = mc[1].as_number();
                                    if (std::isfinite(vx) && std::isfinite(vz)) {
                                        mdx = static_cast<float>(vx);
                                        mdz = static_cast<float>(vz);
                                        move_delta_ok = true;
                                    }
                                }
                            }
                            if (pos_ok || move_delta_ok) {
                                // Ignore client-supplied entity_id/user_id: the avatar
                                // identity always comes from session->entity_id.
                                px = std::max(-100.0f, std::min(100.0f, px));
                                py = std::max(0.0f, std::min(100.0f, py));
                                pz = std::max(-100.0f, std::min(100.0f, pz));
                                const uint32_t entity_id = session->entity_id;
                                auto it = id_to_entity.find(entity_id);
                                if (it == id_to_entity.end() ||
                                    world_registry.try_get<crumblt::ecs::Avatar>(it->second) == nullptr) {
                                    crumblt::log::warn(room.tick, peer_id, static_cast<int32_t>(entity_id), "InputMovement",
                                        "Rejected player_input without a session-owned avatar entity");
                                } else {
                                    auto& sim = player_sim[entity_id];
                                    if (move_delta_ok) {
                                        // Queue for this tick's authoritative step.
                                        // Clamp magnitude to a sane per-input bound
                                        // (server re-caps the summed tick total);
                                        // reject NaN/inf already filtered above.
                                        const float mlen = std::sqrt(mdx * mdx + mdz * mdz);
                                        constexpr float kMaxInputDelta = 2.0f; // units per input packet
                                        if (mlen > kMaxInputDelta && mlen > 1e-6f) {
                                            mdx *= kMaxInputDelta / mlen;
                                            mdz *= kMaxInputDelta / mlen;
                                        }
                                        sim.pending_move_delta.x += mdx;
                                        sim.pending_move_delta.z += mdz;
                                        if (input_seq > sim.pending_move_seq) sim.pending_move_seq = input_seq;
                                        sim.has_target = false; // delta mode supersedes chase
                                    } else {
                                        sim.target_x = px;
                                        sim.target_z = pz;
                                        sim.has_target = true;
                                    }
                                    if (jump_requested) sim.jump_pending = true;
                                    // Carry the client send timestamp/sequence into
                                    // replication so remote clients can measure
                                    // input-to-remote-render latency.
                                    if (auto* avatar = world_registry.try_get<crumblt::ecs::Avatar>(it->second)) {
                                        if (sent_ms > 0 && sent_ms < (1LL << 50) &&
                                            input_seq >= avatar->last_input_seq) {
                                            avatar->last_input_sent_ms = sent_ms;
                                            avatar->last_input_seq = input_seq;
                                        }
                                    }
                                }
                            }
                        }
                    }
                    break;
                }
                case ENET_EVENT_TYPE_DISCONNECT: {
                    int32_t peer_id = static_cast<int32_t>(event.peer->incomingPeerID);
                    crumblt::log::info(room.tick, peer_id, -1, "Network", "Client disconnected");

                    bool session_was_joined = false;
                    std::string leaving_identity;
                    if (auto* session = static_cast<PeerSession*>(event.peer->data)) {
                        session_was_joined = session->joined;
                        leaving_identity = session->user_id;
                        if (session->entity_id != 0) room_remotes.on_peer_disconnect(session->entity_id);
                        delete session;
                        event.peer->data = nullptr;
                    }

                    std::vector<entt::entity> entities_to_destroy;
                    auto view = world_registry.view<crumblt::ecs::Avatar>();
                    for (auto [entity, avatar] : view.each()) {
                        if (avatar.peer_id == static_cast<uint32_t>(peer_id)) {
                            entities_to_destroy.push_back(entity);
                        }
                    }

                    for (auto entity : entities_to_destroy) {
                        uint32_t leaving_id = static_cast<uint32_t>(entity);
                        for (auto& rt : ugc_runtimes) {
                            if (!rt.loaded) continue;
                            if (rt.luau_sandbox) {
                                rt.luau_sandbox->host_ctx.current_tick = room.tick;
                                rt.luau_sandbox->host_ctx.clock_seconds = static_cast<double>(room.tick) / 20.0;
                                rt.luau_sandbox->host_ctx.physics_world = &physics_world;
                                rt.luau_sandbox->host_ctx.datastore = &room_datastore;
                                if (!rt.luau_sandbox->has_on_user_leave) continue;
                                if (!rt.luau_sandbox->execute_on_user_leave(leaving_id)) handle_runtime_failure(rt, "on_user_leave");
                                continue;
                            }
                            if (!rt.sandbox || !rt.sandbox->has_on_user_leave) continue;
                            rt.sandbox->host_ctx.current_tick = room.tick;
                            rt.sandbox->host_ctx.clock_seconds = static_cast<double>(room.tick) / 20.0;
                            rt.sandbox->host_ctx.physics_world = &physics_world;
                            rt.sandbox->host_ctx.datastore = &room_datastore;
                            if (!rt.sandbox->execute_on_user_leave(leaving_id,
                                    std::min<uint64_t>(25000, rt.limits.wasm_tick_fuel))) {
                                handle_runtime_failure(rt, "on_user_leave");
                            }
                        }
                        online_user_ids.erase(
                            std::remove(online_user_ids.begin(), online_user_ids.end(), leaving_id),
                            online_user_ids.end()
                        );
                        for (auto it = id_to_entity.begin(); it != id_to_entity.end(); ) {
                            if (it->second == entity) {
                                crumblt::log::info(room.tick, peer_id, static_cast<int32_t>(it->first), "AvatarCleanup",
                                    "Removed avatar entity ID " + std::to_string(it->first) + " from registry for disconnected peer " + std::to_string(peer_id));
                                it = id_to_entity.erase(it);
                            } else {
                                ++it;
                            }
                        }
                        if (world_registry.valid(entity)) {
                            player_sim.erase(static_cast<uint32_t>(entity));
                            world_registry.destroy(entity);
                        }
                    }
                    if (session_was_joined) {
                        if (joined_player_count > 0) --joined_player_count;
                    }
                    // The idle clock is anchored to transport disconnect events,
                    // not to join bookkeeping, so raw tunnel churn also refreshes
                    // it. The timer itself only runs once no tunnel remains open.
                    if (joined_player_count == 0) {
                        last_player_left_at = crumblt::io::unix_now_seconds();
                        if (session_was_joined) {
                            crumblt::log::info(room.tick, peer_id, -1, "Join",
                                "Last player left (" + leaving_identity + "); last_player_left_at=" +
                                std::to_string(last_player_left_at));
                        } else {
                            crumblt::log::info(room.tick, peer_id, -1, "Network",
                                "Transport disconnected with 0 players; last_player_left_at=" +
                                std::to_string(last_player_left_at));
                        }
                    }
                    status_dirty = true;
                    break;
                }
                case ENET_EVENT_TYPE_NONE:
                    break;
            }
        }

        const auto tick_work_start = std::chrono::steady_clock::now();
        int64_t tick_ser_us = 0;
        // 1b. Watch-folder script swap (simple module swap on file change)
        for (auto& rt : ugc_runtimes) {
            if (rt.inline_script || rt.path.empty()) continue;
            std::error_code ec;
            auto current_mtime = std::filesystem::last_write_time(rt.path, ec);
            if (!ec && current_mtime != rt.mtime) {
                rt.mtime = current_mtime;
                crumblt::log::info(room.tick, -1, -1, "ScriptSandbox", "Script file changed; reloading " + rt.path);
                if (!load_runtime(rt, false)) {
                    crumblt::log::error(room.tick, -1, -1, "ScriptSandbox", "Script reload failed; keeping previous module if available");
                }
            }
        }

        // 2. Authoritative physics, ECS mutation & WASM Sandbox execution at 20Hz.
        // One native Jolt world owns static colliders, dynamic unanchored parts
        // (BoxCollider Static off), and the player capsules stepped against it.
        room.tick++;
        tick_count++;

        {
            const crumblt::math::Vec3 gravity = crumblt::physics::world_gravity(world_registry);
            physics_world.step_dynamics(world_registry, 0.05f);
            for (auto [entity, avatar, tf] :
                 world_registry.view<crumblt::ecs::Avatar, crumblt::ecs::Transform>().each()) {
                auto& sim = player_sim[static_cast<uint32_t>(entity)];
                crumblt::math::Vec3 delta(0.0f, 0.0f, 0.0f);
                bool applied_input = false;
                // Phase 2b delta mode first: summed queued move_deltas,
                // speed-capped to the same 8 u/s budget as the chase path.
                const float queued_len = std::sqrt(sim.pending_move_delta.x * sim.pending_move_delta.x +
                                                   sim.pending_move_delta.z * sim.pending_move_delta.z);
                // Zero-horizontal queued inputs (standing jump) still count
                // as applied so the ack advances for airborne replay.
                if (queued_len > 1e-8f || sim.pending_move_seq > avatar.acked_input_seq) {
                    delta.x = sim.pending_move_delta.x;
                    delta.z = sim.pending_move_delta.z;
                    constexpr float kMaxTickStep = 0.8f; // 8 units/s * 50ms tick * 2 tolerance
                    if (queued_len > kMaxTickStep) {
                        const float scale = kMaxTickStep / queued_len;
                        delta.x *= scale;
                        delta.z *= scale;
                    }
                    sim.pending_move_delta = crumblt::math::Vec3(0.0f, 0.0f, 0.0f);
                    applied_input = true;
                } else if (sim.has_target) {
                    delta.x = sim.target_x - tf.position.x;
                    delta.z = sim.target_z - tf.position.z;
                    const float dist = std::sqrt(delta.x * delta.x + delta.z * delta.z);
                    const float max_step = 0.8f; // 8 units/s * 50ms tick * 2 ticks tolerance
                    if (dist > max_step && dist > 0.0001f) {
                        const float scale = max_step / dist;
                        delta.x *= scale;
                        delta.z *= scale;
                    }
                    applied_input = true;
                }
                const bool jump = sim.jump_pending;
                sim.jump_pending = false;
                physics_world.step_capsule(sim.body, tf.position, gravity, 0.05f,
                                           jump, delta);
                // Unanchored parts touched by a moving capsule get shoved.
                physics_world.push_from_capsule(tf.position, delta, 0.05f);
                avatar.is_grounded = sim.body.grounded;
                if (auto* animator = world_registry.try_get<crumblt::ecs::AvatarAnimator>(entity)) {
                    static const crumblt::avatar::StateMachineConfig kAvatarStateCfg;
                    const crumblt::math::Vec3 vel(delta.x / 0.05f, sim.body.vertical_velocity, delta.z / 0.05f);
                    animator->locomotion_state = static_cast<uint8_t>(
                        crumblt::avatar::compute_locomotion_state(avatar.is_grounded, vel, kAvatarStateCfg));
                }
                // Phase 2b ack: publish last applied input for reconciliation.
                // Delta mode acks the newest queued seq; chase mode acks the
                // latency-carried seq. Idle ticks leave the ack unchanged.
                if (applied_input) {
                    if (sim.pending_move_seq > avatar.acked_input_seq) {
                        avatar.acked_input_seq = sim.pending_move_seq;
                        avatar.acked_tick = room.tick;
                    } else if (avatar.last_input_seq > avatar.acked_input_seq) {
                        avatar.acked_input_seq = avatar.last_input_seq;
                        avatar.acked_tick = room.tick;
                    }
                }
            }
        }

        room_remotes.set_time(static_cast<double>(room.tick) / 20.0);
        for (auto& rt : ugc_runtimes) {
            if (!rt.loaded) continue;
            const double dt = 1.0 / 20.0; // server tick rate (20 Hz)
            if (rt.luau_sandbox) {
                rt.luau_sandbox->host_ctx.current_tick = room.tick;
                rt.luau_sandbox->host_ctx.clock_seconds = static_cast<double>(room.tick) / 20.0;
                rt.luau_sandbox->host_ctx.physics_world = &physics_world;
                rt.luau_sandbox->host_ctx.datastore = &room_datastore;
                // Also pumps task scheduler when the script has no on_tick.
                if (!rt.luau_sandbox->execute_on_tick(dt)) handle_runtime_failure(rt, "on_tick");
                continue;
            }
            if (!rt.sandbox || !rt.sandbox->has_on_tick) continue;
            rt.sandbox->host_ctx.current_tick = room.tick;
            rt.sandbox->host_ctx.clock_seconds = static_cast<double>(room.tick) / 20.0;
            rt.sandbox->host_ctx.physics_world = &physics_world;
            rt.sandbox->host_ctx.datastore = &room_datastore;
            if (!rt.sandbox->execute_on_tick(std::min<uint64_t>(25000, rt.limits.wasm_tick_fuel))) {
                handle_runtime_failure(rt, "on_tick");
            }
        }

        // 3. Replicate authoritative state (full snapshot + per-peer deltas)
        if (server->connectedPeers > 0) {
            auto snapshot = crumblt::ecs::WorldSnapshot::capture(world_registry, room.tick, room.room_name);
            for (size_t i = 0; i < server->peerCount; ++i) {
                ENetPeer* peer = &server->peers[i];
                if (peer->state != ENET_PEER_STATE_CONNECTED) continue;
                auto* session = static_cast<PeerSession*>(peer->data);
                if (!session) continue;
                auto* rep_state = &session->rep;

                // Per-recipient filtered view (amendment §2): baseline stored per-peer
                // is the FILTERED snapshot, so keyframes/deltas can never carry
                // server-only or another player's PlayerStorage data.
                auto recipient_snap = filtered_for(snapshot, session);
                session->rep.last_visible_entities = static_cast<uint32_t>(recipient_snap.entities.size());

                // Periodic reliable keyframe (every 5 seconds) to bound delta drift.
                if (!rep_state->has_baseline || rep_state->sent_history.empty() || (room.tick % 100 == 0)) {
                    const auto ser_t0 = std::chrono::steady_clock::now();
                    const std::string snapshot_wire = session->binary_wire ? recipient_snap.to_binary(session->remotes, session->avatar_anim) : recipient_snap.to_json(session->avatar_anim);
                    tick_ser_us += std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - ser_t0).count();
                    rep_state->sent_packets++; rep_state->sent_bytes += snapshot_wire.size() + 1;
                    ENetPacket* keyframe = enet_packet_create(snapshot_wire.data(), snapshot_wire.size() + 1, ENET_PACKET_FLAG_RELIABLE);
                    enet_peer_send(peer, 0, keyframe);
                    rep_state->has_baseline = true;
                    rep_state->interest_kept.clear();
                    for (const auto& e : recipient_snap.entities) rep_state->interest_kept.insert(e.id);
                    rep_state->sent_history.clear();
                    rep_state->push_sent_snapshot(std::move(recipient_snap));
                    continue;
                }

                auto delta = crumblt::ecs::WorldDelta::capture_delta(rep_state->sent_history.back(), recipient_snap);
                if (delta.empty()) continue;

                const auto ser_t0 = std::chrono::steady_clock::now();
                const std::string delta_wire = session->binary_wire ? delta.to_binary(session->remotes, session->avatar_anim) : delta.to_json(session->avatar_anim);
                tick_ser_us += std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - ser_t0).count();
                rep_state->sent_packets++; rep_state->sent_bytes += delta_wire.size() + 1;
                ENetPacket* delta_packet = enet_packet_create(
                    delta_wire.data(),
                    delta_wire.size() + 1,
                    ENET_PACKET_FLAG_UNSEQUENCED // UDP unsequenced / unreliable delta for high-rate state
                );
                enet_peer_send(peer, 1, delta_packet);
                rep_state->has_baseline = true;
                rep_state->push_sent_snapshot(std::move(recipient_snap));
            }
            enet_host_flush(server);
        }

        {
            const int64_t work_us = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - tick_work_start).count();
            tick_work_us_total += work_us;
            if (work_us > tick_work_us_max) tick_work_us_max = work_us;
            ser_us_total += tick_ser_us;
            if (tick_ser_us > ser_us_max) ser_us_max = tick_ser_us;
            tick_budget_us_total += 50000;
            ++tick_timed_count;
        }

        // Auto-save interval (every 5 seconds) through state.tmp -> state.json.
        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::seconds>(now - last_save).count() >= 5) {
            last_save = now;
            auto auto_save_snap = crumblt::server_peer::capture_persistent_snapshot(world_registry, room.tick, room.room_name);
            if (atomic_save_snapshot(auto_save_snap)) {
                crumblt::log::info(room.tick, -1, -1, "Persistence",
                    "Periodic ECS auto-save completed -> " + room_paths.persist_path.generic_string());
            } else {
                crumblt::log::error(room.tick, -1, -1, "Persistence", "Periodic ECS auto-save failed");
            }
        }

        // Publish status.json for the supervisor (players/tick/idle clock).
        {
            const int64_t now_ms_s = status_now_ms();
            if (status_dirty || now_ms_s - last_status_write_ms >= 250) {
                write_status_file();
                status_dirty = false;
                last_status_write_ms = now_ms_s;
            }
        }

        if (max_ticks > 0 && tick_count >= max_ticks) {
            crumblt::log::info(room.tick, -1, -1, "Server", "Target tick count reached (" + std::to_string(max_ticks) + "). Stopping loop.");
            break;
        }

        // Absolute 20 Hz deadline: advances by exactly 50 ms per tick so
        // work duration doesn't drift or sawtooth the update cadence. If the
        // tick overruns, keep catching up; re-anchor only after a large stall.
        next_tick_deadline += tick_interval;
        const auto after_tick = std::chrono::steady_clock::now();
        if (after_tick < next_tick_deadline) {
            std::this_thread::sleep_until(next_tick_deadline);
        } else if (after_tick - next_tick_deadline > tick_interval * 4) {
            next_tick_deadline = after_tick;
        }
    }

    command_mailbox->active = false;

    // Save on shutdown (connection-scoped avatars are excluded from persistent state)
    crumblt::log::info(room.tick, -1, -1, "Persistence", "Executing graceful shutdown ECS state persistence...");
    auto shutdown_snap = crumblt::server_peer::capture_persistent_snapshot(world_registry, room.tick, room.room_name);
    if (atomic_save_snapshot(shutdown_snap)) {
        crumblt::log::info(room.tick, -1, -1, "Persistence",
            "Authoritative ECS registry successfully persisted to " + room_paths.persist_path.generic_string());
    } else {
        crumblt::log::error(room.tick, -1, -1, "Persistence", "Error persisting ECS state on shutdown!");
    }
    write_status_file();

    for (size_t i = 0; i < server->peerCount; ++i) {
        if (auto* session = static_cast<PeerSession*>(server->peers[i].data)) {
            delete session;
            server->peers[i].data = nullptr;
        }
    }
    for (auto& rt : ugc_runtimes) {
        if (rt.sandbox) {
            rt.sandbox->cleanup();
            rt.sandbox.reset();
        }
        if (rt.luau_sandbox) {
            rt.luau_sandbox->cleanup();
            rt.luau_sandbox.reset();
        }
    }
    for (auto& np : native_plugins) crumblt::native::unload_native_plugin(np);
    enet_host_destroy(server);
    enet_deinitialize();

    crumblt::log::info(room.tick, -1, -1, "Server",
        "Tick timing: ticks=" + std::to_string(tick_timed_count) +
        " work_us_total=" + std::to_string(tick_work_us_total) +
        " work_us_max=" + std::to_string(tick_work_us_max) +
        " budget_us_total=" + std::to_string(tick_budget_us_total) +
        " cpu_pct_1core=" + std::to_string(tick_budget_us_total > 0
            ? 100.0 * static_cast<double>(tick_work_us_total) / static_cast<double>(tick_budget_us_total) : 0.0) +
        " ser_us_total=" + std::to_string(ser_us_total) +
        " ser_us_max=" + std::to_string(ser_us_max) +
        " ser_pct_of_work=" + std::to_string(tick_work_us_total > 0
            ? 100.0 * static_cast<double>(ser_us_total) / static_cast<double>(tick_work_us_total) : 0.0));

    crumblt::log::info(room.tick, -1, -1, "Server", "Server stopped cleanly.");
    return 0;
}
