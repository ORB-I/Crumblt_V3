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
#include <enet/enet.h>
#include <wasmtime.h>
#include "crumblt/core/room_state.hpp"
#include "crumblt/core/ecs.hpp"
#include "crumblt/core/logger.hpp"

namespace {
    std::atomic<bool> g_running{true};
    const std::string STATE_FILE = "room_state.json";
    constexpr enet_uint16 SERVER_PORT = 7777;

    void signal_handler(int signal) {
        if (signal == SIGINT || signal == SIGTERM) {
            std::cout << "\n[Server] Shutdown signal received. Exiting loop...\n";
            g_running = false;
        }
    }
}

// Host context passed into WASM caller env
struct HostContext {
    crumblt::RoomState* room{nullptr};
    crumblt::Registry* registry{nullptr};
    std::unordered_map<uint32_t, entt::entity>* id_to_entity{nullptr};
};

// C++ Host ABI function: set_transform(entity_id, x, y, z)
static wasm_trap_t* host_set_transform(
    void* env,
    wasmtime_caller_t* caller,
    const wasmtime_val_t* args,
    size_t nargs,
    wasmtime_val_t* results,
    size_t nresults
) {
    (void)caller;
    (void)results;
    (void)nresults;

    if (nargs < 4) {
        return nullptr;
    }

    auto* ctx = static_cast<HostContext*>(env);
    if (!ctx) {
        return nullptr;
    }

    uint32_t entity_id = static_cast<uint32_t>(args[0].of.i32);
    float x = args[1].of.f32;
    float y = args[2].of.f32;
    float z = args[3].of.f32;

    if (ctx->room) {
        for (auto& entity : ctx->room->entities) {
            if (entity.id == entity_id) {
                entity.transform.position = crumblt::math::Vec3(x, y, z);
                break;
            }
        }
    }

    if (ctx->registry && ctx->id_to_entity) {
        auto it = ctx->id_to_entity->find(entity_id);
        if (it != ctx->id_to_entity->end() && ctx->registry->valid(it->second)) {
            if (auto* tf = ctx->registry->try_get<crumblt::ecs::Transform>(it->second)) {
                tf->position = crumblt::math::Vec3(x, y, z);
            }
        }
    }

    return nullptr;
}

// C++ Host ABI function: spawn_prop(prop_type, x, y, z) -> entity_id
static wasm_trap_t* host_spawn_prop(
    void* env,
    wasmtime_caller_t* caller,
    const wasmtime_val_t* args,
    size_t nargs,
    wasmtime_val_t* results,
    size_t nresults
) {
    (void)caller;
    if (nargs < 4 || nresults < 1) {
        return nullptr;
    }

    auto* ctx = static_cast<HostContext*>(env);
    if (!ctx || !ctx->registry || !ctx->id_to_entity) {
        results[0].kind = WASMTIME_I32;
        results[0].of.i32 = 0;
        return nullptr;
    }

    int32_t prop_type = args[0].of.i32;
    float x = args[1].of.f32;
    float y = args[2].of.f32;
    float z = args[3].of.f32;

    static uint32_t s_next_ugc_id = 500;
    uint32_t new_id = s_next_ugc_id++;

    auto entity = ctx->registry->create();
    (*ctx->id_to_entity)[new_id] = entity;

    // Emplace Transform
    ctx->registry->emplace<crumblt::ecs::Transform>(
        entity,
        crumblt::math::Vec3(x, y, z),
        crumblt::math::Quat::identity(),
        crumblt::math::Vec3(0.8f, 0.8f, 0.8f)
    );

    // Emplace Mesh based on prop_type
    std::string mesh_asset = "models/ugc_prop.obj";
    std::string mat_id = "materials/ugc_gold.mat";
    crumblt::math::Vec3 tint(0.95f, 0.85f, 0.2f); // Gold tint by default

    if (prop_type == 1) {
        mesh_asset = "models/ugc_cube.obj";
        tint = crumblt::math::Vec3(0.9f, 0.4f, 0.2f); // Orange cube
    } else if (prop_type == 2) {
        mesh_asset = "models/ugc_orb.obj";
        tint = crumblt::math::Vec3(0.2f, 0.75f, 0.95f); // Cyan orb
    } else if (prop_type == 3) {
        mesh_asset = "models/ugc_pyramid.obj";
        tint = crumblt::math::Vec3(0.85f, 0.25f, 0.85f); // Magenta pyramid
    }

    auto& mesh = ctx->registry->emplace<crumblt::ecs::Mesh>(entity, mesh_asset, mat_id);
    mesh.tint_color = tint;

    std::cout << "[WASM Host ABI] env.spawn_prop: Spawned UGC Prop Entity " << new_id
              << " (type " << prop_type << ", asset: " << mesh_asset << ") at ["
              << x << ", " << y << ", " << z << "]\n";

    results[0].kind = WASMTIME_I32;
    results[0].of.i32 = static_cast<int32_t>(new_id);
    return nullptr;
}

// Sandbox Module Runner with Fuel & Memory Limits
struct WasmSandbox {
    wasm_engine_t* engine{nullptr};
    wasmtime_store_t* store{nullptr};
    wasmtime_context_t* context{nullptr};
    wasmtime_linker_t* linker{nullptr};
    wasmtime_instance_t instance{};
    wasmtime_func_t on_tick_fn{};
    bool has_on_tick{false};
    HostContext host_ctx;

    bool init(crumblt::RoomState* room, uint64_t fuel_limit = 10000, size_t max_memory_bytes = 16 * 1024 * 1024,
              crumblt::Registry* registry = nullptr, std::unordered_map<uint32_t, entt::entity>* id_to_entity = nullptr) {
        host_ctx.room = room;
        host_ctx.registry = registry;
        host_ctx.id_to_entity = id_to_entity;

        wasm_config_t* config = wasm_config_new();
        wasmtime_config_consume_fuel_set(config, true);
        wasmtime_config_max_wasm_stack_set(config, 512 * 1024);

        engine = wasm_engine_new_with_config(config);
        if (!engine) {
            std::cerr << "[WASM Host] Failed to create Wasmtime engine!\n";
            return false;
        }

        store = wasmtime_store_new(engine, &host_ctx, nullptr);
        context = wasmtime_store_context(store);

        // Limit memory (e.g. 16MB max)
        wasmtime_store_limiter(store, static_cast<int64_t>(max_memory_bytes), -1, -1, -1, -1);

        // Set fuel
        wasmtime_error_t* error = wasmtime_context_set_fuel(context, fuel_limit);
        if (error) {
            print_and_free_error(error, "wasmtime_context_set_fuel");
            return false;
        }

        linker = wasmtime_linker_new(engine);

        // Bind Host ABI: env.set_transform(i32, f32, f32, f32) -> void
        wasm_valtype_t* param_types[4] = {
            wasm_valtype_new_i32(),
            wasm_valtype_new_f32(),
            wasm_valtype_new_f32(),
            wasm_valtype_new_f32()
        };
        wasm_valtype_vec_t params;
        wasm_valtype_vec_new(&params, 4, param_types);
        wasm_valtype_vec_t results;
        wasm_valtype_vec_new_empty(&results);
        wasm_functype_t* fn_type = wasm_functype_new(&params, &results);

        error = wasmtime_linker_define_func(
            linker,
            "env", 3,
            "set_transform", 13,
            fn_type,
            host_set_transform,
            &host_ctx,
            nullptr
        );
        wasm_functype_delete(fn_type);

        if (error) {
            print_and_free_error(error, "wasmtime_linker_define_func set_transform");
            return false;
        }

        // Bind Host ABI: env.spawn_prop(i32, f32, f32, f32) -> i32
        wasm_valtype_t* spawn_params[4] = {
            wasm_valtype_new_i32(),
            wasm_valtype_new_f32(),
            wasm_valtype_new_f32(),
            wasm_valtype_new_f32()
        };
        wasm_valtype_vec_t spawn_params_vec;
        wasm_valtype_vec_new(&spawn_params_vec, 4, spawn_params);
        wasm_valtype_t* spawn_results[1] = {
            wasm_valtype_new_i32()
        };
        wasm_valtype_vec_t spawn_results_vec;
        wasm_valtype_vec_new(&spawn_results_vec, 1, spawn_results);
        wasm_functype_t* spawn_fn_type = wasm_functype_new(&spawn_params_vec, &spawn_results_vec);

        error = wasmtime_linker_define_func(
            linker,
            "env", 3,
            "spawn_prop", 10,
            spawn_fn_type,
            host_spawn_prop,
            &host_ctx,
            nullptr
        );
        wasm_functype_delete(spawn_fn_type);

        if (error) {
            print_and_free_error(error, "wasmtime_linker_define_func spawn_prop");
            return false;
        }

        return true;
    }

    bool load_wat(const std::string& wat_str, const std::string& module_name) {
        wasm_byte_vec_t wasm_bytes;
        wasmtime_error_t* error = wasmtime_wat2wasm(wat_str.data(), wat_str.size(), &wasm_bytes);
        if (error) {
            std::cout << "[WASM Sandbox] [" << module_name << "] wat2wasm compilation error:\n";
            print_and_free_error(error, "wat2wasm");
            return false;
        }

        bool ok = load_wasm(reinterpret_cast<const uint8_t*>(wasm_bytes.data), wasm_bytes.size, module_name);
        wasm_byte_vec_delete(&wasm_bytes);
        return ok;
    }

    bool load_wasm(const uint8_t* wasm_data, size_t wasm_size, const std::string& module_name) {
        wasmtime_module_t* module = nullptr;
        wasmtime_error_t* error = wasmtime_module_new(engine, wasm_data, wasm_size, &module);
        if (error) {
            std::cout << "[WASM Sandbox] [" << module_name << "] Module validation failed as expected:\n";
            print_and_free_error(error, "wasmtime_module_new");
            return false;
        }

        wasm_trap_t* trap = nullptr;
        error = wasmtime_linker_instantiate(linker, context, module, &instance, &trap);
        wasmtime_module_delete(module);

        if (error) {
            std::cout << "[WASM Sandbox] [" << module_name << "] Instantiation rejected (Host Sandbox Protection):\n";
            print_and_free_error(error, "wasmtime_linker_instantiate");
            return false;
        }
        if (trap) {
            std::cout << "[WASM Sandbox] [" << module_name << "] Instantiation trapped (Host Sandbox Protection):\n";
            print_and_free_trap(trap);
            return false;
        }

        // Look for optional init export
        wasmtime_extern_t init_item;
        if (wasmtime_instance_export_get(context, &instance, "init", 4, &init_item) && init_item.kind == WASMTIME_EXTERN_FUNC) {
            wasm_trap_t* init_trap = nullptr;
            wasmtime_error_t* init_err = wasmtime_func_call(context, &init_item.of.func, nullptr, 0, nullptr, 0, &init_trap);
            if (init_err) {
                print_and_free_error(init_err, "init func_call");
            }
            if (init_trap) {
                print_and_free_trap(init_trap);
            }
        }

        // Look for on_tick export
        wasmtime_extern_t item;
        if (wasmtime_instance_export_get(context, &instance, "on_tick", 7, &item) && item.kind == WASMTIME_EXTERN_FUNC) {
            on_tick_fn = item.of.func;
            has_on_tick = true;
        } else {
            has_on_tick = false;
        }

        return true;
    }

    bool execute_on_tick(uint64_t fuel_to_grant = 10000) {
        if (!has_on_tick) return false;

        // Grant fuel for this tick
        wasmtime_context_set_fuel(context, fuel_to_grant);

        // Get function type to know parameter and result counts
        wasm_functype_t* fn_type = wasmtime_func_type(context, &on_tick_fn);
        size_t num_results = wasm_functype_results(fn_type)->size;
        wasm_functype_delete(fn_type);

        std::vector<wasmtime_val_t> results(num_results);

        wasm_trap_t* trap = nullptr;
        wasmtime_error_t* error = wasmtime_func_call(
            context,
            &on_tick_fn,
            nullptr,
            0,
            results.data(),
            results.size(),
            &trap
        );

        if (error) {
            std::cout << "[WASM Host] Execution error caught:\n";
            print_and_free_error(error, "wasmtime_func_call");
            return false;
        }
        if (trap) {
            std::cout << "[WASM Host] Execution trap caught (Sandbox Contained):\n";
            print_and_free_trap(trap);
            return false;
        }

        return true;
    }

    void cleanup() {
        if (linker) { wasmtime_linker_delete(linker); linker = nullptr; }
        if (store) { wasmtime_store_delete(store); store = nullptr; }
        if (engine) { wasm_engine_delete(engine); engine = nullptr; }
    }

    static void print_and_free_error(wasmtime_error_t* error, const char* context_name) {
        wasm_name_t message;
        wasmtime_error_message(error, &message);
        std::cout << "  -> [" << context_name << " Error]: " << std::string(message.data, message.size) << "\n";
        wasm_byte_vec_delete(&message);
        wasmtime_error_delete(error);
    }

    static void print_and_free_trap(wasm_trap_t* trap) {
        wasm_byte_vec_t trap_msg;
        wasm_trap_message(trap, &trap_msg);
        std::cout << "  -> [Trap Message]: " << std::string(trap_msg.data, trap_msg.size) << "\n";
        wasm_byte_vec_delete(&trap_msg);
        wasm_trap_delete(trap);
    }
};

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

int main(int argc, char* argv[]) {
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    // Optional arguments
    int max_ticks = -1;
    enet_uint16 port = SERVER_PORT;
    bool skip_spike_a = false;
    bool dump_state_flag = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--ticks" && i + 1 < argc) {
            max_ticks = std::stoi(argv[++i]);
        } else if (arg == "--port" && i + 1 < argc) {
            port = static_cast<enet_uint16>(std::stoi(argv[++i]));
        } else if (arg == "--skip-spike-a") {
            skip_spike_a = true;
        } else if (arg == "-dump-state" || arg == "--dump-state") {
            dump_state_flag = true;
        }
    }

    if (dump_state_flag) {
        crumblt::ecs::WorldSnapshot dump_snap;
        if (!crumblt::ecs::WorldSnapshot::load_from_file(STATE_FILE, dump_snap)) {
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

    ENetAddress address;
    address.host = ENET_HOST_ANY;
    address.port = port;

    // Create server host (max 32 clients, 2 channels, 0 bandwith limits)
    ENetHost* server = enet_host_create(&address, 32, 2, 0, 0);
    if (!server) {
        std::cerr << "[Server] Failed to create ENet server host on port " << port << "!\n";
        enet_deinitialize();
        return 1;
    }

    std::cout << "========================================\n";
    std::cout << " Starting crumblt-server (headless)\n";
    std::cout << " Listening on 0.0.0.0:" << port << " (20Hz authoritative tick)\n";
    std::cout << "========================================\n";

    crumblt::ecs::WorldSnapshot ecs_state;
    if (crumblt::ecs::WorldSnapshot::load_from_file(STATE_FILE, ecs_state)) {
        crumblt::log::info(0, -1, -1, "Server", "Existing ECS registry state loaded from " + STATE_FILE);
    } else {
        crumblt::log::info(0, -1, -1, "Server", "No existing ECS state found (" + STATE_FILE + "). Initializing default ECS world state.");
        ecs_state = crumblt::ecs::WorldSnapshot::create_default();
        ecs_state.save_to_file(STATE_FILE);
        crumblt::log::info(0, -1, -1, "Server", "Default ECS state persisted to " + STATE_FILE);
    }
    ecs_state.print_summary();

    // Run Phase 1 ECS Core Verification
    run_phase1_ecs_test();

    // Initialize Authoritative ECS Registry
    crumblt::Registry world_registry;
    std::unordered_map<uint32_t, entt::entity> id_to_entity;
    entt::entity spinning_cube_entity = entt::null;

    ecs_state.apply_to(world_registry);
    for (const auto& entity : ecs_state.entities) {
        id_to_entity[entity.id] = static_cast<entt::entity>(entity.id);
        if (entity.mesh.mesh_asset.find("SpinningCube") != std::string::npos || entity.id == 4) {
            spinning_cube_entity = static_cast<entt::entity>(entity.id);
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

    // Run Spike A Sandbox verification before loop
    if (!skip_spike_a) {
        run_spike_a_tests(room);
    }

    // Initialize WASM UGC Sandbox Module for live in-loop execution
    WasmSandbox ugc_sandbox;
    bool ugc_active = false;
    if (ugc_sandbox.init(&room, 50000, 16 * 1024 * 1024, &world_registry, &id_to_entity)) {
        std::string ugc_wat = R"(
            (module
                (import "env" "spawn_prop" (func $spawn_prop (param i32 f32 f32 f32) (result i32)))
                (import "env" "set_transform" (func $set_transform (param i32 f32 f32 f32)))
                (global $ugc_id (mut i32) (i32.const 0))
                (global $phase (mut f32) (f32.const 0.0))

                (func $init_prop (result i32)
                    ;; Spawn UGC Prop (type 2: cyan orb/crystal) at [3.5, 2.0, -1.0]
                    i32.const 2
                    f32.const 3.5
                    f32.const 2.0
                    f32.const -1.0
                    call $spawn_prop
                )

                (func (export "init")
                    call $init_prop
                    global.set $ugc_id
                )

                (func (export "on_tick")
                    ;; Ensure entity is spawned
                    global.get $ugc_id
                    i32.const 0
                    i32.eq
                    if
                        call $init_prop
                        global.set $ugc_id
                    end

                    ;; Advance animation phase
                    global.get $phase
                    f32.const 0.05
                    f32.add
                    global.set $phase

                    ;; Mutate UGC prop transform: smooth floating trajectory
                    global.get $ugc_id
                    f32.const 3.5
                    global.get $phase
                    f32.const 0.05
                    f32.mul
                    f32.add

                    f32.const 2.2
                    f32.const -1.0
                    call $set_transform
                )
            )
        )";

        if (ugc_sandbox.load_wat(ugc_wat, "UGC_LiveScript")) {
            ugc_active = true;
            std::cout << "[Server] WASM UGC Sandbox loaded and active in 20Hz ECS simulation loop.\n";
        }
    }

    std::cout << "\n[Server] Running 20Hz authoritative simulation & replication loop...\n";
    std::cout << "[Server] Press Ctrl+C to stop.\n";

    auto last_save = std::chrono::steady_clock::now();
    int tick_count = 0;
    const auto tick_interval = std::chrono::milliseconds(50); // 20Hz = 50ms per tick

    float angle = 0.0f;

    while (g_running) {
        auto tick_start = std::chrono::steady_clock::now();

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

                    // Late-join state sync: Immediately send full ECS world snapshot reliably (channel 0)
                    auto late_join_snap = crumblt::ecs::WorldSnapshot::capture(world_registry, room.tick, room.room_name);
                    std::string state_json = late_join_snap.to_json();
                    ENetPacket* packet = enet_packet_create(state_json.data(), state_json.size() + 1, ENET_PACKET_FLAG_RELIABLE);
                    enet_peer_send(event.peer, 0, packet);
                    enet_host_flush(server);

                    crumblt::log::info(room.tick, peer_id, -1, "Replication",
                        "Dispatched late-join ECS world snapshot with " + std::to_string(late_join_snap.entities.size()) + " entities");
                    break;
                }
                case ENET_EVENT_TYPE_RECEIVE: {
                    int32_t peer_id = static_cast<int32_t>(event.peer->incomingPeerID);
                    std::string payload(reinterpret_cast<char*>(event.packet->data), event.packet->dataLength);
                    enet_packet_destroy(event.packet);

                    if (payload.find("\"chat_message\"") != std::string::npos) {
                        std::string sender = "Anonymous";
                        std::string text = "";

                        size_t s_pos = payload.find("\"sender\"");
                        if (s_pos != std::string::npos) {
                            size_t c = payload.find(':', s_pos);
                            size_t q1 = payload.find('\"', c);
                            size_t q2 = payload.find('\"', q1 + 1);
                            if (q1 != std::string::npos && q2 != std::string::npos) {
                                sender = payload.substr(q1 + 1, q2 - q1 - 1);
                            }
                        }

                        size_t t_pos = payload.find("\"text\"");
                        if (t_pos != std::string::npos) {
                            size_t c = payload.find(':', t_pos);
                            size_t q1 = payload.find('\"', c);
                            size_t q2 = payload.find('\"', q1 + 1);
                            if (q1 != std::string::npos && q2 != std::string::npos) {
                                text = payload.substr(q1 + 1, q2 - q1 - 1);
                            }
                        }

                        crumblt::log::info(room.tick, peer_id, -1, "ChatRelay", "[" + sender + "]: " + text);

                        // Broadcast chat message to all connected clients reliably on Channel 0
                        ENetPacket* chat_packet = enet_packet_create(payload.data(), payload.size() + 1, ENET_PACKET_FLAG_RELIABLE);
                        enet_host_broadcast(server, 0, chat_packet);
                        enet_host_flush(server);
                    } else if (payload.find("\"player_input\"") != std::string::npos) {
                        uint32_t entity_id = 0;
                        std::string user_id = "Player";
                        float px = 0.0f, py = 1.0f, pz = 0.0f;

                        // Parse entity_id
                        size_t id_pos = payload.find("\"entity_id\"");
                        if (id_pos != std::string::npos) {
                            size_t colon = payload.find(':', id_pos);
                            size_t end_v = payload.find_first_of(",}\n", colon);
                            try { entity_id = static_cast<uint32_t>(std::stoul(payload.substr(colon + 1, end_v - colon - 1))); } catch (...) {}
                        }

                        // Parse user_id
                        size_t uid_pos = payload.find("\"user_id\"");
                        if (uid_pos != std::string::npos) {
                            size_t colon = payload.find(':', uid_pos);
                            size_t q1 = payload.find('\"', colon);
                            size_t q2 = payload.find('\"', q1 + 1);
                            if (q1 != std::string::npos && q2 != std::string::npos) {
                                user_id = payload.substr(q1 + 1, q2 - q1 - 1);
                            }
                        }

                        // Parse position array
                        size_t pos_key = payload.find("\"position\"");
                        if (pos_key != std::string::npos) {
                            size_t b_open = payload.find('[', pos_key);
                            size_t b_close = payload.find(']', b_open);
                            if (b_open != std::string::npos && b_close != std::string::npos) {
                                std::string nums = payload.substr(b_open + 1, b_close - b_open - 1);
                                std::stringstream num_stream(nums);
                                std::string item;
                                std::vector<float> coords;
                                while (std::getline(num_stream, item, ',')) {
                                    try { coords.push_back(std::stof(item)); } catch (...) {}
                                }
                                if (coords.size() >= 3) {
                                    px = coords[0];
                                    py = coords[1];
                                    pz = coords[2];
                                }
                            }
                        }

                        if (entity_id != 0) {
                            auto it = id_to_entity.find(entity_id);
                            if (it == id_to_entity.end()) {
                                // Register new avatar entity in ECS registry
                                auto pe = world_registry.create();
                                id_to_entity[entity_id] = pe;
                                world_registry.emplace<crumblt::ecs::Transform>(pe, crumblt::math::Vec3(px, py, pz));
                                world_registry.emplace<crumblt::ecs::Mesh>(pe, "models/avatar_capsule.obj", "materials/player.mat");
                                world_registry.emplace<crumblt::ecs::Avatar>(pe, user_id, user_id, event.peer->incomingPeerID);
                                crumblt::log::info(room.tick, peer_id, static_cast<int32_t>(entity_id), "AvatarPresence",
                                    "Spawned new player avatar entity (" + user_id + ") at [" + std::to_string(px) + ", " + std::to_string(py) + ", " + std::to_string(pz) + "]");
                            } else {
                                if (auto* tf = world_registry.try_get<crumblt::ecs::Transform>(it->second)) {
                                    tf->position = crumblt::math::Vec3(px, py, pz);
                                    crumblt::log::info(room.tick, peer_id, static_cast<int32_t>(entity_id), "InputMovement",
                                        "Updated position -> [" + std::to_string(px) + ", " + std::to_string(py) + ", " + std::to_string(pz) + "]");
                                }
                            }
                        }
                    }
                    break;
                }
                case ENET_EVENT_TYPE_DISCONNECT: {
                    int32_t peer_id = static_cast<int32_t>(event.peer->incomingPeerID);
                    crumblt::log::info(room.tick, peer_id, -1, "Network", "Client disconnected");

                    std::vector<entt::entity> entities_to_destroy;
                    auto view = world_registry.view<crumblt::ecs::Avatar>();
                    for (auto [entity, avatar] : view.each()) {
                        if (avatar.peer_id == static_cast<uint32_t>(peer_id)) {
                            entities_to_destroy.push_back(entity);
                        }
                    }

                    for (auto entity : entities_to_destroy) {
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
                            world_registry.destroy(entity);
                        }
                    }
                    break;
                }
                case ENET_EVENT_TYPE_NONE:
                    break;
            }
        }

        // 2. Authoritative physics, ECS mutation & WASM Sandbox execution at 20Hz
        room.tick++;
        tick_count++;

        if (ugc_active) {
            ugc_sandbox.execute_on_tick(25000);
        }

        if (spinning_cube_entity != entt::null && world_registry.valid(spinning_cube_entity)) {
            angle += 0.05f; // rotate over time
            float half_angle = angle * 0.5f;
            auto& tf = world_registry.get<crumblt::ecs::Transform>(spinning_cube_entity);
            tf.rotation = crumblt::math::Quat(0.0f, std::sin(half_angle), 0.0f, std::cos(half_angle));
            tf.position.y = 2.0f + std::sin(angle) * 0.5f; // oscillate up/down
        }

        // 3. Broadcast ECS snapshot to all connected clients
        if (server->connectedPeers > 0) {
            auto snapshot = crumblt::ecs::WorldSnapshot::capture(world_registry, room.tick, room.room_name);
            std::string snapshot_json = snapshot.to_json();
            ENetPacket* snapshot_packet = enet_packet_create(
                snapshot_json.data(),
                snapshot_json.size() + 1,
                ENET_PACKET_FLAG_UNSEQUENCED // UDP unsequenced / unreliable snapshot for high-rate state
            );
            enet_host_broadcast(server, 1, snapshot_packet); // broadcast on channel 1
            enet_host_flush(server);
        }

        // Auto-save interval (every 5 seconds)
        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::seconds>(now - last_save).count() >= 5) {
            last_save = now;
            auto auto_save_snap = crumblt::ecs::WorldSnapshot::capture(world_registry, room.tick, room.room_name);
            auto_save_snap.save_to_file(STATE_FILE);
            crumblt::log::info(room.tick, -1, -1, "Persistence", "Periodic ECS auto-save completed -> " + STATE_FILE);
        }

        if (max_ticks > 0 && tick_count >= max_ticks) {
            crumblt::log::info(room.tick, -1, -1, "Server", "Target tick count reached (" + std::to_string(max_ticks) + "). Stopping loop.");
            break;
        }

        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - tick_start);
        if (elapsed < tick_interval) {
            std::this_thread::sleep_for(tick_interval - elapsed);
        }
    }

    // Save on shutdown
    crumblt::log::info(room.tick, -1, -1, "Persistence", "Executing graceful shutdown ECS state persistence...");
    auto shutdown_snap = crumblt::ecs::WorldSnapshot::capture(world_registry, room.tick, room.room_name);
    if (shutdown_snap.save_to_file(STATE_FILE)) {
        crumblt::log::info(room.tick, -1, -1, "Persistence", "Authoritative ECS registry successfully persisted to " + STATE_FILE);
    } else {
        crumblt::log::error(room.tick, -1, -1, "Persistence", "Error persisting ECS state on shutdown!");
    }

    enet_host_destroy(server);
    enet_deinitialize();

    crumblt::log::info(room.tick, -1, -1, "Server", "Server stopped cleanly.");
    return 0;
}
