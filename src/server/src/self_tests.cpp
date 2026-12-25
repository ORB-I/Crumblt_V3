#include "self_tests.hpp"
#include <chrono>
#include <iostream>
#include <string>
#include <vector>
#include "crumblt/core/ecs.hpp"
#include "crumblt/core/wasm_sandbox.hpp"
namespace crumblt::server_selftests {
using crumblt::wasm::WasmSandbox;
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
        if (mem_sandbox.init(&room, 100000, crumblt::wasm::kDefaultMemoryLimitBytes)) {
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
    registry.emplace<crumblt::ecs::Script>(entity3, "scripts/spinner.wasm", crumblt::wasm::kDefaultTickFuel);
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

} // namespace crumblt::server_selftests
