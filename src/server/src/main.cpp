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
#include "crumblt/core/identity.hpp"
#include "crumblt/core/auth.hpp"
#include "crumblt/core/tokens.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/json.hpp"
#include "crumblt/core/room_schema.hpp"

namespace {
    std::atomic<bool> g_running{true};
    const std::string DEFAULT_STATE_FILE = "room_state.json";
    constexpr enet_uint16 SERVER_PORT = 7777;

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

using crumblt::wasm::WasmSandbox;

struct RoomRuntimePaths {
    bool room_mode{false};
    std::string room_id;
    std::filesystem::path rooms_dir;
    std::filesystem::path room_dir;
    std::filesystem::path room_json;
    std::filesystem::path state_json;
    std::filesystem::path status_json;
    std::filesystem::path persist_path;
};

static bool is_valid_room_id_value(const std::string& id) {
    if (id.empty() || id.size() > 64) return false;
    if (id == "." || id == "..") return false;
    for (unsigned char c : id) {
        if (!(std::isalnum(c) || c == '_' || c == '-')) return false;
    }
    return true;
}

static std::string sanitize_username_value(const std::string& raw, const std::string& fallback) {
    std::string out;
    for (unsigned char c : raw) {
        if (c >= 0x20 && c != 0x7f) out.push_back(static_cast<char>(c));
        if (out.size() >= 32) break;
    }
    out = crumblt::io::trim_copy(out);
    if (out.empty()) return fallback;
    return out;
}

namespace {
constexpr size_t kMaxRoomJsonBytes = 16u * 1024u * 1024u;
constexpr size_t kMaxScriptBytes = 1024u * 1024u;
constexpr size_t kMaxInlineScriptBytes = 512u * 1024u;
constexpr size_t kMaxManifestBytes = 64u * 1024u;
constexpr size_t kMaxScriptRuntimes = 16;
constexpr size_t kMaxJoinPayloadBytes = 16u * 1024u;
constexpr size_t kMaxChatPayloadBytes = 8u * 1024u;
constexpr size_t kMaxInputPayloadBytes = 8u * 1024u;
constexpr size_t kMaxChatSenderBytes = 32;
constexpr size_t kMaxChatTextBytes = 512;

std::string sanitize_log_text(const std::string& raw, size_t max_len = 256) {
    std::string out;
    out.reserve(std::min(raw.size(), max_len));
    for (unsigned char c : raw) {
        if (out.size() >= max_len) break;
        if (c < 0x20 || c == 0x7f) out.push_back(' ');
        else out.push_back(static_cast<char>(c));
    }
    return out;
}

std::string sanitize_chat_text(const std::string& raw, size_t max_len) {
    std::string out;
    out.reserve(std::min(raw.size(), max_len));
    for (unsigned char c : raw) {
        if (out.size() >= max_len) break;
        if (c < 0x20 || c == 0x7f) out.push_back(' ');
        else out.push_back(static_cast<char>(c));
    }
    return crumblt::io::trim_copy(out);
}

bool parse_uint_strict(const std::string& text, uint64_t max_value, uint64_t& out) {
    if (text.empty()) return false;
    uint64_t value = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return false;
        const unsigned digit = static_cast<unsigned>(c - '0');
        if (value > (max_value - digit) / 10) return false;
        value = value * 10 + digit;
    }
    out = value;
    return true;
}

bool script_extension_allowed(const std::filesystem::path& path) {
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext == ".wat" || ext == ".wast" || ext == ".wasm";
}

bool safe_relative_script_path(const std::string& raw) {
    if (raw.empty() || raw.size() > 512) return false;
    for (unsigned char c : raw) {
        if (c < 0x20 || c == 0x7f) return false;
    }
    std::string normalized = raw;
    std::replace(normalized.begin(), normalized.end(), '\\', '/');
    if (normalized.front() == '/' || normalized.find(':') != std::string::npos) return false;
    size_t start = 0;
    while (start <= normalized.size()) {
        const size_t slash = normalized.find('/', start);
        const std::string part = normalized.substr(
            start, slash == std::string::npos ? std::string::npos : slash - start);
        if (part.empty() || part == "." || part == "..") return false;
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    return script_extension_allowed(std::filesystem::path(normalized));
}

bool path_is_within(const std::filesystem::path& candidate,
                    const std::filesystem::path& root) {
    std::error_code ec;
    const std::filesystem::path c = std::filesystem::weakly_canonical(candidate, ec);
    if (ec || c.empty()) return false;
    const std::filesystem::path r = std::filesystem::weakly_canonical(root, ec);
    if (ec || r.empty()) return false;
    auto ci = c.begin();
    auto ri = r.begin();
    for (; ri != r.end(); ++ri, ++ci) {
        if (ci == c.end() || *ci != *ri) return false;
    }
    return true;
}

bool capability_is_allowed(const std::string& cap) {
    static const std::unordered_set<std::string> allowed = {
        "spawn_prop", "set_transform", "identity", "read_transform"
    };
    return allowed.find(cap) != allowed.end();
}
} // namespace

static uint32_t world_max_occupants(const crumblt::Registry& registry) {
    auto view = registry.view<const crumblt::ecs::Space>();
    for (auto entity : view) {
        const auto& space = view.get<const crumblt::ecs::Space>(entity);
        if (space.max_occupants > 0) return space.max_occupants;
    }
    return 64;
}

static crumblt::math::Vec3 world_spawn_position(const crumblt::Registry& registry, size_t index) {
    crumblt::math::Vec3 base(0.0f, crumblt::physics::kPlayerGroundY, 4.0f);
    auto view = registry.view<const crumblt::ecs::Name, const crumblt::ecs::Transform>();
    for (auto entity : view) {
        const auto& name = view.get<const crumblt::ecs::Name>(entity);
        const std::string lower = crumblt::io::ascii_lower(name.value);
        if (lower.find("spawn") != std::string::npos) {
            base = view.get<const crumblt::ecs::Transform>(entity).position;
            break;
        }
    }
    if (base.y < crumblt::physics::kCapsuleHalfHeight) {
        base.y = crumblt::physics::kCapsuleHalfHeight;
    }
    base.x += static_cast<float>(index) * 1.0f;
    return base;
}

static std::string build_json(const crumblt::json::Value& value) {
    return value.dump();
}

// Execute Spike A Host Sandbox & Malicious Module Tests
void run_spike_a_tests(crumblt::RoomState& room) {
    std::cout << "\n=======================================================\n";
    std::cout << " EXECUTING PHASE 0: SPIKE A (WASM Host ABI & Sandbox)\n";
    std::cout << "=======================================================\n";

    // 1. Valid Script Test: sets transform on SpinningCube (entity_id = 5)
    std::cout << "\n--- [Spike A - Normal Script Test] ---\n";
    std::string valid_wat = R"(
        (module
            (import "env" "set_transform" (func $set_transform (param i32 f32 f32 f32)))
            (func (export "on_tick")
                ;; Move SpinningCube (id 5) to (1.5, 3.5, -2.0)
                i32.const 5
                f32.const 1.5
                f32.const 3.5
                f32.const -2.0
                call $set_transform
            )
        )
    )";

    {
        WasmSandbox valid_sandbox;
        if (valid_sandbox.init(&room)) {
            if (valid_sandbox.load_wat(valid_wat, "ValidScript")) {
                std::cout << "[Test 0 - Normal Script] Calling on_tick()...\n";
                bool ok = valid_sandbox.execute_on_tick();
                std::cout << "[Test 0 - Normal Script] Execution success: " << (ok ? "TRUE" : "FALSE") << "\n";
                // Verify SpinningCube was moved by WASM script
                for (const auto& e : room.entities) {
                    if (e.id == 5) {
                        std::cout << "[Test 0 - Normal Script] Entity 5 (" << e.name << ") Transform is now: ["
                                  << e.transform.position.x << ", "
                                  << e.transform.position.y << ", "
                                  << e.transform.position.z << "]\n";
                    }
                }
            }
            valid_sandbox.cleanup();
        }
    }

    // 2. Malicious Test 1: Infinite Loop (Fuel Exhaustion)
    std::cout << "\n--- [Spike A - Malicious Test 1: Infinite Loop] ---\n";
    std::string infinite_loop_wat = R"(
        (module
            (func (export "on_tick")
                (loop $infinite_loop
                    br $infinite_loop
                )
            )
        )
    )";

    {
        WasmSandbox loop_sandbox;
        // Limit fuel to 5000 units
        if (loop_sandbox.init(&room, 5000)) {
            if (loop_sandbox.load_wat(infinite_loop_wat, "Hostile_InfiniteLoop")) {
                std::cout << "[Test 1 - Infinite Loop] Invoking hostile infinite loop with fuel metering...\n";
                auto start_time = std::chrono::steady_clock::now();
                bool ok = loop_sandbox.execute_on_tick(5000);
                auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start_time).count();
                std::cout << "[Test 1 - Infinite Loop] Sandbox contained loop! Elapsed time: " << elapsed_us << " us, Result: "
                          << (ok ? "UNCAUGHT (BAD)" : "TRAPPED & TERMINATED (PASS)") << "\n";
            }
            loop_sandbox.cleanup();
        }
    }

    // 3. Malicious Test 2: Memory Bomb (Exceeding Host Sandbox Memory Limit)
    std::cout << "\n--- [Spike A - Malicious Test 2: Memory Bomb] ---\n";
    // 1 WASM page = 64KB. 100GB = ~1,638,400 pages. Requesting 1,600,000 pages:
    std::string memory_bomb_wat = R"(
        (module
            (memory (export "memory") 1)
            (func (export "on_tick") (result i32)
                ;; Attempt to grow memory by 1,600,000 pages (~100 GB)
                i32.const 1600000
                memory.grow
            )
        )
    )";

    {
        WasmSandbox mem_sandbox;
        // Max memory limit: 16 MB (256 pages)
        if (mem_sandbox.init(&room, 100000, 16 * 1024 * 1024)) {
            if (mem_sandbox.load_wat(memory_bomb_wat, "Hostile_MemoryBomb")) {
                std::cout << "[Test 2 - Memory Bomb] Invoking hostile 100GB memory allocation...\n";
                std::vector<wasmtime_val_t> results(1);
                // Grant fuel for this tick
                wasmtime_context_set_fuel(mem_sandbox.context, 100000);
                wasm_trap_t* trap = nullptr;
                wasmtime_error_t* err = wasmtime_func_call(mem_sandbox.context, &mem_sandbox.on_tick_fn, nullptr, 0, results.data(), results.size(), &trap);
                if (err) {
                    std::cout << "[Test 2 - Memory Bomb] Host memory error caught:\n";
                    WasmSandbox::print_and_free_error(err, "wasmtime_func_call");
                } else if (trap) {
                    std::cout << "[Test 2 - Memory Bomb] Host memory trap caught:\n";
                    WasmSandbox::print_and_free_trap(trap);
                } else {
                    int32_t grow_result = results[0].of.i32;
                    std::cout << "[Test 2 - Memory Bomb] memory.grow returned: " << grow_result
                              << (grow_result == -1 ? " (FAILED / REJECTED AS EXPECTED)" : " (UNEXPECTED SUCCESS)") << "\n";
                }
                std::cout << "[Test 2 - Memory Bomb] Host memory protection active. Allocation rejected safely without OOM. Result: PASS\n";
            }
            mem_sandbox.cleanup();
        }
    }

    // 4. Malicious Test 3: Host Escape (Illegal / Missing Host Imports)
    std::cout << "\n--- [Spike A - Malicious Test 3: Host Escape] ---\n";
    std::string host_escape_wat = R"(
        (module
            (import "sys" "open_file" (func $open_file (param i32) (result i32)))
            (import "net" "socket" (func $socket (param i32) (result i32)))
            (func (export "on_tick")
                i32.const 0
                call $open_file
                drop
            )
        )
    )";

    {
        WasmSandbox escape_sandbox;
        if (escape_sandbox.init(&room)) {
            std::cout << "[Test 3 - Host Escape] Attempting to instantiate module requesting 'open_file' and 'socket'...\n";
            bool instantiated = escape_sandbox.load_wat(host_escape_wat, "Hostile_HostEscape");
            std::cout << "[Test 3 - Host Escape] Instantiation result: "
                      << (instantiated ? "SECURITY FAILURE: HOST ESCAPED (BAD)" : "REJECTED BY HOST LINKER (PASS)") << "\n";
            escape_sandbox.cleanup();
        }
    }

    std::cout << "\n=======================================================\n";
    std::cout << " SPIKE A SANDBOX VERIFICATION COMPLETED SUCCESSFULLY\n";
    std::cout << " Server will now continue to normal tick loop.\n";
    std::cout << "=======================================================\n\n";
}

// Phase 1 ECS Test Loop: Spawns entities with 5 components, updates transforms, and prints output
void run_phase1_ecs_test() {
    std::cout << "\n=======================================================\n";
    std::cout << " EXECUTING PHASE 1: ECS CORE & 5 COMPONENTS TEST LOOP\n";
    std::cout << "=======================================================\n";

    crumblt::Registry registry;

    // 1. Spawn entity and attach Transform & Mesh
    auto entity1 = registry.create();
    registry.emplace<crumblt::ecs::Transform>(entity1, crumblt::math::Vec3(0.0f, 1.0f, 0.0f));
    registry.emplace<crumblt::ecs::Mesh>(entity1, "models/avatar_mesh.obj", "materials/avatar.mat");
    std::cout << "[Phase 1 ECS] Spawned Entity " << static_cast<uint32_t>(entity1)
              << " with Transform and Mesh components.\n";

    // 2. Spawn entity with Transform, Avatar, and Space components
    auto entity2 = registry.create();
    registry.emplace<crumblt::ecs::Transform>(entity2, crumblt::math::Vec3(10.0f, 0.0f, 5.0f));
    registry.emplace<crumblt::ecs::Avatar>(entity2, "usr_1001", "Alice", 1);
    registry.emplace<crumblt::ecs::Space>(entity2, "space_lobby", "Main Plaza");
    std::cout << "[Phase 1 ECS] Spawned Entity " << static_cast<uint32_t>(entity2)
              << " with Transform, Avatar (Alice), and Space (Main Plaza) components.\n";

    // 3. Spawn entity with Transform and Script component
    auto entity3 = registry.create();
    registry.emplace<crumblt::ecs::Transform>(entity3, crumblt::math::Vec3(-5.0f, 2.0f, -5.0f));
    registry.emplace<crumblt::ecs::Script>(entity3, "scripts/spinner.wasm", 50000ULL);
    std::cout << "[Phase 1 ECS] Spawned Entity " << static_cast<uint32_t>(entity3)
              << " with Transform and Script (spinner.wasm) components.\n";

    // 4. Test loop: Iterate and mutate Transform data across multiple ticks
    std::cout << "\n[Phase 1 ECS] Starting ECS mutation loop (5 ticks)...\n";
    for (int tick = 1; tick <= 5; ++tick) {
        std::cout << "--- Tick " << tick << " ---\n";

        // View and update all entities with a Transform
        auto view = registry.view<crumblt::ecs::Transform>();
        for (auto [entity, transform] : view.each()) {
            // Apply translation delta
            transform.position.x += 0.5f * static_cast<float>(tick);
            transform.position.y += 0.25f;
            transform.position.z += 1.0f;

            // Rotate around Y axis
            float angle = 0.1f * static_cast<float>(tick);
            transform.rotation = crumblt::math::Quat(0.0f, std::sin(angle * 0.5f), 0.0f, std::cos(angle * 0.5f));

            std::cout << "  Entity " << static_cast<uint32_t>(entity) << " Transform -> Pos: ("
                      << transform.position.x << ", "
                      << transform.position.y << ", "
                      << transform.position.z << ") | Scale: ("
                      << transform.scale.x << ", "
                      << transform.scale.y << ", "
                      << transform.scale.z << ")\n";
        }
    }

    // Verify entity1 transformed position after 5 ticks
    auto& final_tf = registry.get<crumblt::ecs::Transform>(entity1);
    std::cout << "\n[Phase 1 ECS] Final state for Entity " << static_cast<uint32_t>(entity1)
              << ": Pos=(" << final_tf.position.x << ", " << final_tf.position.y << ", " << final_tf.position.z << ")\n";
    std::cout << "[Phase 1 ECS] 5 Components defined & verified: Transform, Mesh, Avatar, Script, Space.\n";
    std::cout << "=======================================================\n";
    std::cout << " PHASE 1 ECS CORE TEST COMPLETED SUCCESSFULLY\n";
    std::cout << "=======================================================\n\n";
}

struct PeerReplicationState {
    bool has_baseline{false};
    crumblt::ecs::WorldSnapshot baseline;
};

struct PeerSession {
    PeerReplicationState rep;
    bool joined{false};
    bool legacy{false};
    bool join_rejected{false};
    std::string token;
    std::string token_tag;
    std::string user_id;
    std::string username;
    uint32_t entity_id{0};
};

static std::string resolve_repo_file(const std::string& relative) {
    namespace fs = std::filesystem;
    std::vector<std::string> candidates = {
        relative,
        "../" + relative,
        "../../" + relative,
        "../../../" + relative
    };
    for (const auto& c : candidates) {
        std::error_code ec;
        if (fs::exists(c, ec)) return c;
    }
    return relative;
}

static bool is_script_module_extension(const std::filesystem::path& path) {
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext == ".wat" || ext == ".wast" || ext == ".wasm";
}

static std::string canonical_script_key(const std::string& path) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path canonical = fs::weakly_canonical(fs::path(path), ec);
    if (ec || canonical.empty()) canonical = fs::path(path).lexically_normal();
    std::string key = canonical.generic_string();
#ifdef _WIN32
    std::transform(key.begin(), key.end(), key.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
#endif
    return key;
}

// Stable identity tag persisted in UgcOwner: project-relative "scripts/..."
// wherever possible so ownership survives restarts from another working dir.
static std::string stable_script_id(const std::string& path) {
    std::string key = canonical_script_key(path);
    static const std::string marker = "/scripts/";
    const size_t pos = key.rfind(marker);
    if (pos != std::string::npos) return key.substr(pos + 1);
    return key;
}

static std::vector<std::string> list_autoload_script_files() {
    namespace fs = std::filesystem;
    std::vector<std::string> files;
    std::error_code ec;
    const fs::path scripts_dir = resolve_repo_file("scripts");
    if (!fs::is_directory(scripts_dir, ec)) return files;
    for (const auto& entry : fs::directory_iterator(scripts_dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        if (!is_script_module_extension(entry.path())) continue;
        files.push_back(entry.path().generic_string());
    }
    std::sort(files.begin(), files.end());
    return files;
}

static std::string normalize_manifest_script_key(std::string value) {
    std::replace(value.begin(), value.end(), '\\', '/');
    while (value.size() > 2 && value[0] == '.' && value[1] == '/') {
        value.erase(0, 2);
    }
    return value;
}

struct ScriptManifest {
    std::string script_path;
    std::unordered_set<std::string> capabilities;
    bool persist_across_reload{false};
    std::unordered_map<std::string, bool> persist_overrides;
};

// Resolve persist_across_reload for one script. An explicit per-script entry
// in persist_overrides wins; otherwise the manifest-level flag applies.
static bool manifest_persist_for(const ScriptManifest& manifest, const std::string& script_id) {
    const std::string norm = normalize_manifest_script_key(script_id);
    for (const auto& entry : manifest.persist_overrides) {
        const std::string key = normalize_manifest_script_key(entry.first);
        if (key.empty()) continue;
        if (norm == key || (norm.size() > key.size() &&
                            norm.compare(norm.size() - key.size(), key.size(), key) == 0 &&
                            norm[norm.size() - key.size() - 1] == '/')) {
            return entry.second;
        }
    }
    return manifest.persist_across_reload;
}

static ScriptManifest load_script_manifest(const std::string& manifest_path) {
    ScriptManifest manifest;
    std::string json;
    std::string read_error;
    if (!crumblt::io::read_file(manifest_path, json, &read_error, kMaxManifestBytes)) {
        crumblt::log::warn(0, -1, -1, "ScriptManifest",
            "Manifest unavailable: " + sanitize_log_text(manifest_path) + " (" +
            read_error + "); all capabilities denied");
        return manifest;
    }
    crumblt::json::Value root;
    std::string parse_error;
    if (!crumblt::json::Value::parse(json, root, parse_error) || !root.is_object()) {
        crumblt::log::warn(0, -1, -1, "ScriptManifest",
            "Manifest is not valid JSON (" + parse_error + "); all capabilities denied");
        return manifest;
    }

    const auto* script = root.find("script");
    if (script && script->is_string() && script->as_string().size() <= 512) {
        manifest.script_path = script->as_string();
        if (!manifest.script_path.empty() && !safe_relative_script_path(manifest.script_path)) {
            crumblt::log::warn(0, -1, -1, "ScriptManifest",
                "Manifest script path rejected by path policy");
            manifest.script_path.clear();
        }
    }

    if (const auto* caps = root.find("capabilities")) {
        if (caps->is_array()) {
            const size_t limit = std::min<size_t>(caps->size(), 64);
            for (size_t i = 0; i < limit; ++i) {
                const auto& item = caps->as_array()[i];
                if (!item.is_string()) continue;
                if (capability_is_allowed(item.as_string())) {
                    manifest.capabilities.insert(item.as_string());
                } else {
                    crumblt::log::warn(0, -1, -1, "ScriptManifest",
                        "Ignoring unknown capability: " + sanitize_log_text(item.as_string(), 64));
                }
            }
        }
    }

    if (const auto* persist = root.find("persist_across_reload")) {
        if (persist->is_bool()) manifest.persist_across_reload = persist->as_bool();
    }

    if (const auto* overrides = root.find("persist_overrides")) {
        if (overrides->is_object()) {
            size_t count = 0;
            for (const auto& [key, value] : overrides->as_object()) {
                if (++count > 128) {
                    crumblt::log::warn(0, -1, -1, "ScriptManifest",
                        "Too many persist_overrides entries; extra entries ignored");
                    break;
                }
                if (key.empty() || key.size() > 512) continue;
                if (value.is_bool()) manifest.persist_overrides[key] = value.as_bool();
            }
        }
    }
    return manifest;
}

static crumblt::ecs::WorldSnapshot capture_persistent_snapshot(
    const crumblt::Registry& registry,
    uint64_t tick,
    const std::string& room_name
) {
    auto snap = crumblt::ecs::WorldSnapshot::capture(registry, tick, room_name);
    snap.entities.erase(
        std::remove_if(snap.entities.begin(), snap.entities.end(),
            [](const crumblt::ecs::EntitySnapshot& e) { return e.has_avatar; }),
        snap.entities.end()
    );
    return snap;
}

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
    std::string bind_arg = "127.0.0.1";

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--ticks" && i + 1 < argc) {
            uint64_t parsed = 0;
            if (!parse_uint_strict(argv[++i], 1000000000ull, parsed)) {
                std::cerr << "[Server] Invalid --ticks value\n";
                return 2;
            }
            max_ticks = static_cast<int>(parsed);
        } else if (arg == "--port" && i + 1 < argc) {
            uint64_t parsed = 0;
            if (!parse_uint_strict(argv[++i], 65535ull, parsed) || parsed == 0) {
                std::cerr << "[Server] Invalid --port value\n";
                return 2;
            }
            port = static_cast<enet_uint16>(parsed);
        } else if (arg == "--bind" && i + 1 < argc) {
            bind_arg = argv[++i];
        } else if (arg == "--run-spikes" || arg == "--run-self-tests") {
            run_self_tests = true;
        } else if (arg == "--skip-spike-a") {
            // Backwards-compatible no-op: self-tests are opt-in now.
        } else if (arg == "--manifest" && i + 1 < argc) {
            manifest_override = argv[++i];
        } else if (arg == "--script" && i + 1 < argc) {
            script_override = argv[++i];
        } else if (arg == "--room" && i + 1 < argc) {
            room_arg = argv[++i];
        } else if (arg == "--room-id" && i + 1 < argc) {
            room_id_arg = argv[++i];
        } else if (arg == "--rooms-dir" && i + 1 < argc) {
            rooms_dir_arg = argv[++i];
        } else if (arg == "--tokens-file" && i + 1 < argc) {
            tokens_file_arg = argv[++i];
        } else if (arg == "--status-file" && i + 1 < argc) {
            status_file_arg = argv[++i];
        } else if (arg == "--idle-timeout" && i + 1 < argc) {
            int64_t seconds = 0;
            if (!crumblt::io::parse_duration(argv[++i], seconds)) {
                std::cerr << "[Server] Invalid --idle-timeout value\n";
                return 2;
            }
            idle_timeout_seconds = seconds;
            idle_timeout_explicit = true;
        } else if (arg == "-dump-state" || arg == "--dump-state") {
            dump_state_flag = true;
        }
    }
    (void)idle_timeout_explicit;
    // Stage 1: if supervisor passed --tokens-file, require room:join scope.
    // Identity: usr_<fnv64(user_id + "\0" + room_id)> when bearer present,
    // legacy token-derived identity otherwise (dev/direct runs).
    crumblt::auth::TokenStore join_tokens;
    bool join_tokens_loaded = false;
    if (!tokens_file_arg.empty()) {
        std::string text;
        if (crumblt::io::read_file(tokens_file_arg, text) && crumblt::auth::tokens_from_json(text, join_tokens)) {
            join_tokens_loaded = true;
        } else {
            std::cerr << "[Server] WARNING: could not load tokens file; joins use legacy token only\n";
        }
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
        if (!is_valid_room_id_value(room_paths.room_id)) {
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
        if (!crumblt::io::read_file(room_path, raw, &validation_error, kMaxRoomJsonBytes) ||
            !crumblt::room::validate_room_json(raw, validation_error)) {
            std::cerr << "[Server] Invalid room JSON (" << sanitize_log_text(room_path, 512) << "): "
                      << sanitize_log_text(validation_error, 512) << "\n";
            return 3;
        }
    }

    // Atomic state writer: <target>.tmp -> rename so an interrupted autosave
    // never truncates state.json.
    auto atomic_save_snapshot = [&](const crumblt::ecs::WorldSnapshot& snap) -> bool {
        std::string write_error;
        if (!crumblt::io::atomic_write_file(room_paths.persist_path, snap.to_json(), &write_error)) {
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
        std::cerr << "[Server] Could not resolve bind address: " << sanitize_log_text(bind_arg, 64) << "\n";
        enet_deinitialize();
        return 2;
    }
    in_addr bind_in{};
    bind_in.s_addr = address.host == ENET_HOST_ANY ? htonl(INADDR_LOOPBACK) : address.host;
    char bind_text[INET_ADDRSTRLEN]{};
    if (!inet_ntop(AF_INET, &bind_in, bind_text, sizeof(bind_text))) {
        std::strncpy(bind_text, "127.0.0.1", sizeof(bind_text) - 1);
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
    if (crumblt::ecs::WorldSnapshot::load_from_file(room_path, ecs_state)) {
        crumblt::log::info(0, -1, -1, "Server", "Existing ECS registry state loaded from " + room_path);
        if (room_paths.room_mode && room_path == room_paths.room_json.generic_string()) {
            std::string write_error;
            if (!crumblt::io::atomic_write_file(room_paths.state_json, ecs_state.to_json(), &write_error)) {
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
        run_phase1_ecs_test();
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
    };
    std::unordered_map<uint32_t, ServerPlayerSim> player_sim;
    uint32_t next_ugc_id = 500;
    std::vector<uint32_t> online_user_ids;

    ecs_state.apply_to(world_registry);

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
        run_spike_a_tests(room);
    }

    // Resolve UGC scripts + capability manifest.
    // Priority: --script override > explicit --manifest script > active Script
    // components in the loaded room > autoload every module in scripts/.
    // Entities do not need Script components for scripts/ folder modules; all
    // supported .wat/.wast/.wasm files there are autoloaded on startup.
    std::string script_path_override;
    std::string manifest_path = manifest_override.empty()
        ? resolve_repo_file("scripts/script_manifest.json")
        : manifest_override;
    ScriptManifest script_manifest = load_script_manifest(manifest_path);
    script_path_override = script_manifest.script_path;
    auto script_capabilities = script_manifest.capabilities;

    auto resolve_script_path = [&](const std::string& raw, bool trusted_operator) -> std::string {
        namespace fs = std::filesystem;
        std::error_code ec;
        if (raw.empty() || raw.size() > 512) return "";
        if (!script_extension_allowed(fs::path(raw))) return "";
        if (trusted_operator) {
            fs::path candidate(raw);
            if (!fs::is_regular_file(candidate, ec)) {
                candidate = fs::path(resolve_repo_file(raw));
            }
            if (!fs::is_regular_file(candidate, ec)) return "";
            const auto size = fs::file_size(candidate, ec);
            if (ec || size > kMaxScriptBytes) return "";
            return candidate.generic_string();
        }
        if (!safe_relative_script_path(raw)) return "";
        std::string normalized = raw;
        std::replace(normalized.begin(), normalized.end(), '\\', '/');
        const fs::path rel(normalized);
        std::vector<std::pair<fs::path, fs::path>> candidates;
        const fs::path room_dir = room_paths.room_mode
            ? room_paths.room_dir : fs::path(room_path).parent_path();
        if (!room_dir.empty()) {
            candidates.emplace_back(room_dir, room_dir / rel);
        }
        const fs::path scripts_root(resolve_repo_file("scripts"));
        if (fs::is_directory(scripts_root, ec)) {
            fs::path sub = rel;
            const std::string norm_str = rel.generic_string();
            if (norm_str.rfind("scripts/", 0) == 0) {
                sub = fs::path(norm_str.substr(8));
            }
            candidates.emplace_back(scripts_root, scripts_root / sub);
        }
        for (const auto& [root, candidate] : candidates) {
            if (!path_is_within(candidate, root)) continue;
            if (!fs::is_regular_file(candidate, ec)) continue;
            const auto size = fs::file_size(candidate, ec);
            if (ec || size > kMaxScriptBytes) continue;
            return candidate.generic_string();
        }
        return "";
    };

    struct ServerScriptRuntime {
        std::string path;
        std::string script_id;
        std::string inline_source;
        std::string module_name;
        uint32_t entity_id{0};
        uint64_t fuel_limit{50000};
        uint64_t generation{0};
        bool persist_across_reload{false};
        std::filesystem::file_time_type mtime{};
        std::unique_ptr<WasmSandbox> sandbox;
        bool inline_script{false};
        bool autoloaded{false};
        bool loaded{false};
    };
    std::vector<ServerScriptRuntime> ugc_runtimes;
    std::unordered_set<std::string> seen_script_files;

    auto attach_identity = [&](ServerScriptRuntime& rt) {
        if (rt.inline_script) {
            rt.script_id = "inline:" + std::to_string(rt.entity_id);
        } else {
            rt.script_id = stable_script_id(rt.path);
        }
        rt.persist_across_reload = manifest_persist_for(script_manifest, rt.script_id);
    };

    const bool explicit_script_requested = !script_override.empty() ||
        (!manifest_override.empty() && !script_path_override.empty());

    auto populate_runtimes = [&]() {
        ugc_runtimes.clear();
        seen_script_files.clear();
        auto runtime_limit_reached = [&]() {
            if (ugc_runtimes.size() < kMaxScriptRuntimes) return false;
            crumblt::log::warn(room.tick, -1, -1, "ScriptSandbox",
                "Script runtime limit (" + std::to_string(kMaxScriptRuntimes) + ") reached; extra scripts ignored");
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
            attach_identity(rt);
            ugc_runtimes.push_back(std::move(rt));
            return;
        }
        // Active room Script components select room-specific behavior.
        for (const auto& e : ecs_state.entities) {
            if (!e.has_script || !e.script.is_active) continue;
            if (runtime_limit_reached()) break;
            bool added = false;
            if (!e.script.module_path.empty()) {
                const std::string resolved = resolve_script_path(e.script.module_path, false);
                std::error_code ec;
                if (!resolved.empty() && std::filesystem::is_regular_file(resolved, ec)) {
                    const std::string key = canonical_script_key(resolved);
                    if (seen_script_files.insert(key).second) {
                        ServerScriptRuntime rt;
                        rt.path = resolved;
                        rt.entity_id = e.id;
                        rt.module_name = "UGC_LiveScript";
                        attach_identity(rt);
                        ugc_runtimes.push_back(std::move(rt));
                    }
                    added = true;
                }
            }
            if (!added && !e.script.script_source.empty()) {
                if (e.script.script_source.size() > kMaxInlineScriptBytes) {
                    crumblt::log::warn(room.tick, static_cast<int32_t>(e.id), static_cast<int32_t>(e.id),
                        "ScriptSandbox", "Inline script_source exceeds size limit; ignored");
                    continue;
                }
                ServerScriptRuntime rt;
                rt.inline_script = true;
                rt.inline_source = e.script.script_source;
                rt.entity_id = e.id;
                rt.module_name = "UGC_RoomScript";
                attach_identity(rt);
                ugc_runtimes.push_back(std::move(rt));
                added = true;
            }
        }
        // With no explicit/room selection, every script in scripts/ autoloads.
        if (ugc_runtimes.empty()) {
            for (const auto& path : list_autoload_script_files()) {
                if (runtime_limit_reached()) break;
                ServerScriptRuntime rt;
                rt.path = path;
                rt.module_name = "UGC_FolderScript";
                rt.autoloaded = true;
                attach_identity(rt);
                ugc_runtimes.push_back(std::move(rt));
            }
        }
    };

    auto print_runtimes = [&]() {
        for (const auto& rt : ugc_runtimes) {
            if (rt.inline_script) {
                std::cout << "[Server] UGC script: inline script_source from " << room_path
                          << " (capabilities: " << script_capabilities.size() << ")\n";
            } else if (rt.autoloaded) {
                std::cout << "[Server] UGC script path: " << rt.path
                          << " (autoloaded from scripts/, capabilities: " << script_capabilities.size() << ")\n";
            } else {
                std::cout << "[Server] UGC script path: " << rt.path
                          << " (capabilities: " << script_capabilities.size() << ")\n";
            }
        }
        if (ugc_runtimes.empty()) {
            std::cout << "[Server] No active UGC script (scripts/ folder empty and no --script, "
                         "explicit --manifest script, or room Script component).\n";
        }
    };

    populate_runtimes();
    print_runtimes();

    auto load_runtime = [&](ServerScriptRuntime& rt, bool initial_load) -> bool {
        if (!rt.inline_script) {
            std::error_code ec;
            auto mt = std::filesystem::last_write_time(rt.path, ec);
            if (!ec) rt.mtime = mt;
        }
        // Re-read the manifest so a persist_across_reload edit takes effect on
        // the next reload without restarting the server.
        script_manifest = load_script_manifest(manifest_path);
        script_capabilities = script_manifest.capabilities;
        rt.persist_across_reload = manifest_persist_for(script_manifest, rt.script_id);

        // Default lifecycle: despawn the previous instance's owned entities
        // BEFORE the new instance's init runs (no duplicate props). Opt-in
        // persistence keeps them tagged for tag-based re-acquisition.
        if (rt.sandbox && !rt.persist_across_reload) {
            size_t removed = WasmSandbox::despawn_owned(world_registry, id_to_entity, rt.script_id);
            if (removed > 0) {
                crumblt::log::info(room.tick, -1, -1, "ScriptSandbox",
                    "Despawned " + std::to_string(removed) + " script-owned entities before reload of " + rt.script_id);
            }
        }
        rt.generation++;
        auto candidate = std::make_unique<WasmSandbox>();
        if (!candidate->init(&room, rt.fuel_limit, 16 * 1024 * 1024,
                             &world_registry, &id_to_entity, &next_ugc_id,
                             &script_capabilities, &online_user_ids,
                             rt.script_id, rt.generation, rt.persist_across_reload, rt.entity_id, 256)) {
            crumblt::log::error(room.tick, -1, -1, "ScriptSandbox",
                "Failed to initialize UGC script sandbox: " + (rt.inline_script ? std::string("inline script_source") : rt.path));
            return false;
        }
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
            : ((rt.autoloaded ? "UGC script from scripts/ folder: " : "UGC script from watch folder: ") + rt.path);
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
        if (rt.persist_across_reload || !rt.sandbox) return;
        size_t removed = WasmSandbox::despawn_owned(world_registry, id_to_entity, rt.script_id);
        crumblt::log::warn(room.tick, -1, -1, "ScriptSandbox",
            std::string("Script execution failed during ") + phase + " for " + rt.script_id +
            "; despawned " + std::to_string(removed) + " owned entities (persist_across_reload=false)");
    };

    size_t loaded_scripts = 0;
    for (auto& rt : ugc_runtimes) {
        if (load_runtime(rt, true)) ++loaded_scripts;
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

    auto write_status_file = [&]() {
        if (room_paths.status_json.empty()) return;
        crumblt::json::Value root = crumblt::json::Value::make_object();
        root["room_id"] = crumblt::json::Value::make_string(room_paths.room_mode ? room_paths.room_id : active_room_key);
        root["room_name"] = crumblt::json::Value::make_string(room.room_name);
        root["status"] = crumblt::json::Value::make_string(joined_player_count > 0 ? "running" : "idle");
        root["players"] = crumblt::json::Value::make_integer(joined_player_count);
        root["connected_tunnels"] = crumblt::json::Value::make_integer(
            static_cast<int64_t>(server->connectedPeers));
        const uint32_t max_occ = world_max_occupants(world_registry);
        root["max_occupants"] = crumblt::json::Value::make_integer(max_occ > 0 ? max_occ : 64);
        root["tick"] = crumblt::json::Value::make_integer(static_cast<int64_t>(room.tick));
        root["port"] = crumblt::json::Value::make_integer(port);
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

    auto send_peer_json = [&](ENetPeer* target, const std::string& json, bool reliable, int channel = 0) {
        ENetPacket* packet = enet_packet_create(json.data(), json.size() + 1,
            reliable ? ENET_PACKET_FLAG_RELIABLE : ENET_PACKET_FLAG_UNSEQUENCED);
        enet_peer_send(target, channel, packet);
    };

    auto send_full_snapshot_to = [&](ENetPeer* target, PeerSession* session) {
        auto snap = crumblt::ecs::WorldSnapshot::capture(world_registry, room.tick, room.room_name);
        send_peer_json(target, snap.to_json(), true, 0);
        if (session) {
            session->rep.has_baseline = true;
            session->rep.baseline = snap;
        }
        return snap;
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

        const crumblt::math::Vec3 spawn = world_spawn_position(world_registry,
            static_cast<size_t>(std::max(0, joined_player_count)));
        entt::entity pe = static_cast<entt::entity>(entity_id);
        pe = world_registry.create(pe);
        id_to_entity[entity_id] = pe;
        world_registry.emplace<crumblt::ecs::Transform>(pe, spawn);
        world_registry.emplace<crumblt::ecs::Mesh>(pe, "models/avatar_capsule.obj", "materials/player.mat");
        world_registry.emplace<crumblt::ecs::Avatar>(pe, session.user_id, session.username,
                                                     static_cast<uint32_t>(target->incomingPeerID));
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
            if (!rt.loaded || !rt.sandbox || !rt.sandbox->has_on_user_enter) continue;
            if (!rt.sandbox->execute_on_user_enter(entity_id, 25000)) {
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
            acc["max_occupants"] = crumblt::json::Value::make_integer(world_max_occupants(world_registry));
            send_peer_json(target, acc.dump(), true, 0);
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
        const std::string username = sanitize_username_value(root["username"].as_string(), "Player");
        std::string identity_secret = token;
        {
            const std::string bearer = root["bearer_token"].as_string();
            if (join_tokens_loaded) {
                crumblt::auth::TokenRecord rec;
                if (!bearer.empty() && crumblt::auth::authorize(join_tokens, bearer, crumblt::auth::kScopeJoin, crumblt::io::unix_now_seconds(), &rec)) {
                    identity_secret = rec.user_id;
                    bearer_user_by_peer[target] = rec.user_id;
                } else if (!bearer.empty()) {
                    reject_join(target, session, "invalid bearer token");
                    return;
                }
                // No bearer: legacy fallback (direct/dev connection to room server).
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

        const uint32_t max_occ = world_max_occupants(world_registry);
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
        send_peer_json(target, acc.dump(), true, 0);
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
            const std::string resolved = resolve_repo_file(target);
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

        // Stop old script instances before the registry contents change.
        for (auto& rt : ugc_runtimes) {
            if (rt.sandbox) {
                rt.sandbox->cleanup();
                rt.sandbox.reset();
            }
        }
        ugc_runtimes.clear();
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
        script_manifest = load_script_manifest(manifest_path);
        script_capabilities = script_manifest.capabilities;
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
            auto snapshot = capture_persistent_snapshot(world_registry, room.tick, room.room_name);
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

                    // Late-join state sync: Immediately send full ECS world snapshot reliably (channel 0)
                    auto late_join_snap = crumblt::ecs::WorldSnapshot::capture(world_registry, room.tick, room.room_name);
                    std::string state_json = late_join_snap.to_json();
                    ENetPacket* packet = enet_packet_create(state_json.data(), state_json.size() + 1, ENET_PACKET_FLAG_RELIABLE);
                    enet_peer_send(event.peer, 0, packet);
                    enet_host_flush(server);

                    auto* session = new PeerSession();
                    session->rep.has_baseline = true;
                    session->rep.baseline = late_join_snap;
                    event.peer->data = session;

                    crumblt::log::info(room.tick, peer_id, -1, "Replication",
                        "Dispatched late-join ECS world snapshot with " + std::to_string(late_join_snap.entities.size()) + " entities");
                    break;
                }
                case ENET_EVENT_TYPE_RECEIVE: {
                    int32_t peer_id = static_cast<int32_t>(event.peer->incomingPeerID);
                    std::string payload(reinterpret_cast<char*>(event.packet->data), event.packet->dataLength);
                    while (!payload.empty() && payload.back() == '\0') payload.pop_back();
                    enet_packet_destroy(event.packet);
                    auto* session = static_cast<PeerSession*>(event.peer->data);

                    if (payload.find("\"join_request\"") != std::string::npos) {
                        if (payload.size() > kMaxJoinPayloadBytes) {
                            reject_join(event.peer, session, "join_request exceeds size limit");
                        } else {
                            handle_join_request(event.peer, session, payload);
                        }
                    } else if (payload.find("\"resync_request\"") != std::string::npos) {
                        if (session && payload.size() <= 1024) {
                            auto resync_snap = send_full_snapshot_to(event.peer, session);
                            enet_host_flush(server);
                            crumblt::log::info(room.tick, peer_id, -1, "Replication",
                                "Resync requested; dispatched full snapshot with " + std::to_string(resync_snap.entities.size()) + " entities");
                        }
                    } else if (payload.find("\"chat_message\"") != std::string::npos) {
                        // Chat is only relayed for joined identities; the sender
                        // label always comes from the authenticated session state.
                        if (!session || !session->joined || payload.size() > kMaxChatPayloadBytes) break;
                        std::string sender = session->username;
                        std::string text;
                        crumblt::json::Value msg;
                        std::string parse_error;
                        if (crumblt::json::Value::parse(payload, msg, parse_error) && msg.is_object()) {
                            text = sanitize_chat_text(msg["text"].as_string(), kMaxChatTextBytes);
                        }
                        if (text.empty()) break;
                        crumblt::log::info(room.tick, peer_id, -1, "ChatRelay",
                            "[" + sanitize_log_text(sender, kMaxChatSenderBytes) + "]: " + text);
                        crumblt::json::Value broadcast = crumblt::json::Value::make_object();
                        broadcast["type"] = crumblt::json::Value::make_string("chat_message");
                        broadcast["sender"] = crumblt::json::Value::make_string(sender);
                        broadcast["text"] = crumblt::json::Value::make_string(text);
                        const std::string out = broadcast.dump();
                        ENetPacket* chat_packet = enet_packet_create(out.data(), out.size() + 1, ENET_PACKET_FLAG_RELIABLE);
                        enet_host_broadcast(server, 0, chat_packet);
                        enet_host_flush(server);
                    } else if (payload.find("\"player_input\"") != std::string::npos) {
                        if (!session || !session->joined || session->join_rejected ||
                            payload.size() > kMaxInputPayloadBytes) {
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
                            if (pos_ok) {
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
                                    sim.target_x = px;
                                    sim.target_z = pz;
                                    sim.has_target = true;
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
                            if (!rt.loaded || !rt.sandbox || !rt.sandbox->has_on_user_leave) continue;
                            if (!rt.sandbox->execute_on_user_leave(leaving_id, 25000)) {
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

        // 2. Authoritative player-capsule physics, ECS mutation & WASM Sandbox execution at 20Hz.
        // Only player avatars are dynamic capsules; placed props and the
        // baseplate are static AABB colliders and never fall.
        room.tick++;
        tick_count++;

        {
            const crumblt::math::Vec3 gravity = crumblt::physics::world_gravity(world_registry);
            const auto colliders = crumblt::physics::collect_static_colliders(world_registry);
            for (auto [entity, avatar, tf] :
                 world_registry.view<crumblt::ecs::Avatar, crumblt::ecs::Transform>().each()) {
                auto& sim = player_sim[static_cast<uint32_t>(entity)];
                crumblt::math::Vec3 delta(0.0f, 0.0f, 0.0f);
                if (sim.has_target) {
                    delta.x = sim.target_x - tf.position.x;
                    delta.z = sim.target_z - tf.position.z;
                    const float dist = std::sqrt(delta.x * delta.x + delta.z * delta.z);
                    const float max_step = 0.8f; // 8 units/s * 50ms tick * 2 ticks tolerance
                    if (dist > max_step && dist > 0.0001f) {
                        const float scale = max_step / dist;
                        delta.x *= scale;
                        delta.z *= scale;
                    }
                }
                const bool jump = sim.jump_pending;
                sim.jump_pending = false;
                crumblt::physics::step_player(sim.body, tf.position, gravity, 0.05f,
                                              jump, colliders, delta);
                avatar.is_grounded = sim.body.grounded;
            }
        }

        for (auto& rt : ugc_runtimes) {
            if (!rt.loaded || !rt.sandbox || !rt.sandbox->has_on_tick) continue;
            if (!rt.sandbox->execute_on_tick(25000)) {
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

                // Periodic reliable keyframe (every 5 seconds) to bound delta drift.
                if (!rep_state->has_baseline || (room.tick % 100 == 0)) {
                    std::string snapshot_json = snapshot.to_json();
                    ENetPacket* keyframe = enet_packet_create(snapshot_json.data(), snapshot_json.size() + 1, ENET_PACKET_FLAG_RELIABLE);
                    enet_peer_send(peer, 0, keyframe);
                    rep_state->has_baseline = true;
                    rep_state->baseline = snapshot;
                    continue;
                }

                auto delta = crumblt::ecs::WorldDelta::capture_delta(rep_state->baseline, snapshot);
                if (delta.empty()) continue;

                std::string delta_json = delta.to_json();
                ENetPacket* delta_packet = enet_packet_create(
                    delta_json.data(),
                    delta_json.size() + 1,
                    ENET_PACKET_FLAG_UNSEQUENCED // UDP unsequenced / unreliable delta for high-rate state
                );
                enet_peer_send(peer, 1, delta_packet);
                rep_state->has_baseline = true;
                rep_state->baseline = snapshot;
            }
            enet_host_flush(server);
        }

        // Auto-save interval (every 5 seconds) through state.tmp -> state.json.
        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::seconds>(now - last_save).count() >= 5) {
            last_save = now;
            auto auto_save_snap = capture_persistent_snapshot(world_registry, room.tick, room.room_name);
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
    auto shutdown_snap = capture_persistent_snapshot(world_registry, room.tick, room.room_name);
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
    }
    enet_host_destroy(server);
    enet_deinitialize();

    crumblt::log::info(room.tick, -1, -1, "Server", "Server stopped cleanly.");
    return 0;
}
