#include "crumblt/core/wasm_sandbox.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/wasm_host_abi.hpp"
#include "crumblt/core/logger.hpp"
#include "crumblt/core/capabilities.hpp"
#include "crumblt/core/remotes.hpp"

#include <iostream>
#include <fstream>
#include <cstring>
#include <cmath>
#include <cctype>
#include <algorithm>
#include <iterator>

namespace crumblt::wasm {

namespace {
constexpr size_t kMaxModuleFileBytes = 2u * 1024u * 1024u;
constexpr size_t kMaxWatSourceBytes = 2u * 1024u * 1024u;
constexpr size_t kMaxCompiledWasmBytes = 4u * 1024u * 1024u;
constexpr size_t kMaxLogMessageBytes = 1024;

std::string sanitize_wasm_message(const char* data, size_t size) {
    if (!data) return {};
    std::string out;
    out.reserve(std::min(size, kMaxLogMessageBytes));
    for (size_t i = 0; i < size && out.size() < kMaxLogMessageBytes; ++i) {
        const unsigned char c = static_cast<unsigned char>(data[i]);
        out.push_back((c < 0x20 || c == 0x7f) ? ' ' : static_cast<char>(c));
    }
    return out;
}

bool lifecycle_signature_ok(wasmtime_context_t* context, const wasmtime_func_t& fn,
                            size_t expected_params, bool param_i32, size_t expected_results) {
    if (!context) return false;
    wasm_functype_t* ft = wasmtime_func_type(context, &fn);
    if (!ft) return false;
    const wasm_valtype_vec_t* params = wasm_functype_params(ft);
    const wasm_valtype_vec_t* results = wasm_functype_results(ft);
    bool ok = params && results && params->size == expected_params &&
              results->size == expected_results;
    if (ok && expected_params == 1 && param_i32) {
        ok = params->data[0] && wasm_valtype_kind(params->data[0]) == WASM_I32;
    }
    wasm_functype_delete(ft);
    return ok;
}

bool all_i32_signature_ok(wasmtime_context_t* context, const wasmtime_func_t& fn,
                          size_t expected_params, size_t expected_results) {
    if (!context) return false;
    wasm_functype_t* ft = wasmtime_func_type(context, &fn);
    if (!ft) return false;
    const wasm_valtype_vec_t* params = wasm_functype_params(ft);
    const wasm_valtype_vec_t* results = wasm_functype_results(ft);
    bool ok = params && results && params->size == expected_params &&
              results->size == expected_results;
    if (ok) {
        for (size_t i = 0; i < params->size; ++i) {
            if (!params->data[i] || wasm_valtype_kind(params->data[i]) != WASM_I32) { ok = false; break; }
        }
    }
    if (ok) {
        for (size_t i = 0; i < results->size; ++i) {
            if (!results->data[i] || wasm_valtype_kind(results->data[i]) != WASM_I32) { ok = false; break; }
        }
    }
    wasm_functype_delete(ft);
    return ok;
}
} // namespace

// Host context methods
bool HostContext::avatar_rate_allow(uint32_t entity_id) const {
    constexpr uint32_t kLimit = 10;
    AvatarRateWindow& slot = avatar_rate_windows[entity_id];
    const double now = clock_seconds;
    if (slot.count == 0 || now < slot.window_start || now - slot.window_start >= 1.0) {
        slot.window_start = now;
        slot.count = 1;
        return true;
    }
    if (slot.count >= kLimit) return false;
    ++slot.count;
    return true;
}

entt::entity HostContext::resolve_entity(uint32_t entity_id) const {
    if (!registry) return entt::null;
    if (id_to_entity) {
        auto it = id_to_entity->find(entity_id);
        if (it != id_to_entity->end() && registry->valid(it->second)) {
            return it->second;
        }
    }
    auto entity = static_cast<entt::entity>(entity_id);
    if (registry->valid(entity)) return entity;
    return entt::null;
}

crumblt::ecs::Transform* HostContext::find_transform(uint32_t entity_id) const {
    if (!registry) return nullptr;
    if (id_to_entity) {
        auto it = id_to_entity->find(entity_id);
        if (it != id_to_entity->end() && registry->valid(it->second)) {
            return registry->try_get<crumblt::ecs::Transform>(it->second);
        }
    }
    auto entity = static_cast<entt::entity>(entity_id);
    if (registry->valid(entity)) {
        return registry->try_get<crumblt::ecs::Transform>(entity);
    }
    return nullptr;
}


bool HostContext::note_capability_denial(const char* cap) const {
    const std::string name = cap ? cap : "?";
    return logged_capability_denials.insert(name).second;
}

bool HostContext::emit_log(int level, const std::string& message) const {
    const std::string clean = crumblt::script_errors::sanitize_log_text(message);
    if (!log_limiter.admit(crumblt::script_errors::monotonic_seconds())) {
        return false;
    }
    std::string dropped = log_limiter.take_dropped_summary();
    if (log_sink) {
        if (!dropped.empty()) log_sink(2, dropped);
        log_sink(level, clean);
    }
    const std::string name = script_name.empty() ? script_id : script_name;
    const std::string line = crumblt::script_errors::format_log_line(
        name, script_context, crumblt::script_errors::level_name(level), clean,
        owner_entity_id, current_tick);
    switch (level) {
        case 3: crumblt::log::error(current_tick, -1, -1, "Script", line + (dropped.empty() ? "" : " | " + dropped)); break;
        case 2: crumblt::log::warn(current_tick, -1, -1, "Script", line + (dropped.empty() ? "" : " | " + dropped)); break;
        case 0: crumblt::log::debug(current_tick, -1, -1, "Script", line + (dropped.empty() ? "" : " | " + dropped)); break;
        default: crumblt::log::info(current_tick, -1, -1, "Script", line + (dropped.empty() ? "" : " | " + dropped)); break;
    }
    return true;
}

bool HostContext::set_entity_transform(uint32_t entity_id, const crumblt::math::Vec3& position) const {
    if (!registry) return true;
    entt::entity entity = resolve_entity(entity_id);
    if (entity == entt::null) {
        // Unknown/legacy room-state-only entity: nothing in the ECS to guard.
        return true;
    }
    if (const auto* owner = registry->try_get<crumblt::ecs::UgcOwner>(entity)) {
        if (owner->script_id != script_id) return false;
        if (owner->instance_generation != instance_generation && !persist_across_reload) {
            return false;
        }
    }
    if (auto* tf = registry->try_get<crumblt::ecs::Transform>(entity)) {
        tf->position = position;
    }
    return true;
}

// Sandbox Module Runner with Fuel & Memory Limits
WasmSandbox::~WasmSandbox() {
    cleanup();
}

bool WasmSandbox::init(crumblt::RoomState* room, uint64_t fuel_limit, size_t max_memory_bytes,
              crumblt::Registry* registry, std::unordered_map<uint32_t, entt::entity>* id_to_entity,
              uint32_t* next_ugc_id,
              const std::unordered_set<std::string>* capabilities,
              std::vector<uint32_t>* online_user_ids,
              const std::string& script_id,
              uint64_t instance_generation,
              bool persist_across_reload,
              uint32_t owner_entity_id,
              uint32_t spawn_limit) {
        cleanup();
        has_on_tick = has_on_user_enter = has_on_user_leave = has_init = false;
        has_on_serialize = has_on_deserialize = has_memory = false;
        has_on_remote_event = has_on_remote_invoke = has_on_remote_result = false;
        last_error.clear();
        loaded_path.clear();
        module_name.clear();
        module_byte_size = 0;
        if (max_memory_bytes < kMinMemoryLimitBytes) max_memory_bytes = kMinMemoryLimitBytes;
        if (max_memory_bytes > kMaxMemoryLimitBytes) max_memory_bytes = kMaxMemoryLimitBytes;
        this->fuel_limit = fuel_limit;
        this->memory_limit = max_memory_bytes;
        this->spawn_limit = spawn_limit;
        owned_entity_ids.clear();
        pending_remote_invokes.clear();
        host_ctx.pending_remote_invokes = &pending_remote_invokes;

        host_ctx.room = room;
        host_ctx.registry = registry;
        host_ctx.id_to_entity = id_to_entity;
        host_ctx.next_ugc_id = next_ugc_id;
        host_ctx.capabilities = capabilities;
        host_ctx.online_user_ids = online_user_ids;
        host_ctx.script_id = script_id;
        host_ctx.instance_generation = instance_generation;
        host_ctx.owner_entity_id = owner_entity_id;
        host_ctx.persist_across_reload = persist_across_reload;
        host_ctx.spawn_limit = spawn_limit;
        host_ctx.owned_entity_ids = &owned_entity_ids;

        wasm_config_t* config = wasm_config_new();
        if (!config) {
            std::cerr << "[WASM Host] Failed to allocate Wasmtime config!\n";
            return false;
        }
        wasmtime_config_consume_fuel_set(config, true);
        wasmtime_config_max_wasm_stack_set(config, 512 * 1024);

        engine = wasm_engine_new_with_config(config);
        if (!engine) {
            std::cerr << "[WASM Host] Failed to create Wasmtime engine!\n";
            return false;
        }

        store = wasmtime_store_new(engine, &host_ctx, nullptr);
        if (!store) {
            last_error = "wasmtime_store_new failed";
            std::cerr << "[WASM Host] Failed to create Wasmtime store!\n";
            cleanup();
            return false;
        }
        context = wasmtime_store_context(store);
        if (!context) {
            last_error = "wasmtime_store_context failed";
            std::cerr << "[WASM Host] Failed to obtain Wasmtime context!\n";
            cleanup();
            return false;
        }

        // Limit memory and table/instance allocations for untrusted modules.
        wasmtime_store_limiter(store, static_cast<int64_t>(max_memory_bytes),
                               100000, 4, 16, 8);

        // Set fuel
        wasmtime_error_t* error = wasmtime_context_set_fuel(context, fuel_limit);
        if (error) {
            last_error = format_error(error, "wasmtime_context_set_fuel");
            std::cout << last_error << "\n";
            cleanup();
            return false;
        }

        linker = wasmtime_linker_new(engine);
        if (!linker) {
            last_error = "wasmtime_linker_new failed";
            std::cerr << "[WASM Host] Failed to create Wasmtime linker!\n";
            cleanup();
            return false;
        }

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
            host_abi::host_set_transform,
            &host_ctx,
            nullptr
        );
        wasm_functype_delete(fn_type);

        if (error) {
            last_error = format_error(error, "wasmtime_linker_define_func set_transform");
            std::cout << last_error << "\n";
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
            host_abi::host_spawn_prop,
            &host_ctx,
            nullptr
        );
        wasm_functype_delete(spawn_fn_type);

        if (error) {
            last_error = format_error(error, "wasmtime_linker_define_func spawn_prop");
            std::cout << last_error << "\n";
            return false;
        }

        // Bind Host ABI: env.get_local_user() -> i32
        {
            wasm_valtype_vec_t params;
            wasm_valtype_vec_new_empty(&params);
            wasm_valtype_t* res_types[1] = { wasm_valtype_new_i32() };
            wasm_valtype_vec_t res_vec;
            wasm_valtype_vec_new(&res_vec, 1, res_types);
            wasm_functype_t* ft = wasm_functype_new(&params, &res_vec);
            error = wasmtime_linker_define_func(linker, "env", 3, "get_local_user", 14, ft, host_abi::host_get_local_user, &host_ctx, nullptr);
            wasm_functype_delete(ft);
            if (error) {
                last_error = format_error(error, "wasmtime_linker_define_func get_local_user");
                std::cout << last_error << "\n";
                return false;
            }
        }

        // Bind Host ABI: env.get_users() -> i32
        {
            wasm_valtype_vec_t params;
            wasm_valtype_vec_new_empty(&params);
            wasm_valtype_t* res_types[1] = { wasm_valtype_new_i32() };
            wasm_valtype_vec_t res_vec;
            wasm_valtype_vec_new(&res_vec, 1, res_types);
            wasm_functype_t* ft = wasm_functype_new(&params, &res_vec);
            error = wasmtime_linker_define_func(linker, "env", 3, "get_users", 9, ft, host_abi::host_get_users, &host_ctx, nullptr);
            wasm_functype_delete(ft);
            if (error) {
                last_error = format_error(error, "wasmtime_linker_define_func get_users");
                std::cout << last_error << "\n";
                return false;
            }
        }

        // Bind ownership lookup: env.get_owned_count() -> i32
        {
            wasm_valtype_vec_t params;
            wasm_valtype_vec_new_empty(&params);
            wasm_valtype_t* res_types[1] = { wasm_valtype_new_i32() };
            wasm_valtype_vec_t res_vec;
            wasm_valtype_vec_new(&res_vec, 1, res_types);
            wasm_functype_t* ft = wasm_functype_new(&params, &res_vec);
            error = wasmtime_linker_define_func(linker, "env", 3, "get_owned_count", 15, ft, host_abi::host_get_owned_count, &host_ctx, nullptr);
            wasm_functype_delete(ft);
            if (error) {
                last_error = format_error(error, "wasmtime_linker_define_func get_owned_count");
                std::cout << last_error << "\n";
                return false;
            }
        }

        // Bind ownership lookup: env.get_owned_entity(i32) -> i32
        {
            wasm_valtype_t* p_types[1] = { wasm_valtype_new_i32() };
            wasm_valtype_vec_t p_vec;
            wasm_valtype_vec_new(&p_vec, 1, p_types);
            wasm_valtype_t* r_types[1] = { wasm_valtype_new_i32() };
            wasm_valtype_vec_t r_vec;
            wasm_valtype_vec_new(&r_vec, 1, r_types);
            wasm_functype_t* ft = wasm_functype_new(&p_vec, &r_vec);
            error = wasmtime_linker_define_func(linker, "env", 3, "get_owned_entity", 16, ft, host_abi::host_get_owned_entity, &host_ctx, nullptr);
            wasm_functype_delete(ft);
            if (error) {
                last_error = format_error(error, "wasmtime_linker_define_func get_owned_entity");
                std::cout << last_error << "\n";
                return false;
            }
        }

        // Bind read-only transform queries: env.get_entity_x/y/z(i32) -> f32
        {
            const char* names[3] = { "get_entity_x", "get_entity_y", "get_entity_z" };
            wasmtime_func_callback_t callbacks[3] = { host_abi::host_get_entity_x, host_abi::host_get_entity_y, host_abi::host_get_entity_z };
            for (int i = 0; i < 3; ++i) {
                wasm_valtype_t* p_types[1] = { wasm_valtype_new_i32() };
                wasm_valtype_vec_t p_vec;
                wasm_valtype_vec_new(&p_vec, 1, p_types);
                wasm_valtype_t* r_types[1] = { wasm_valtype_new_f32() };
                wasm_valtype_vec_t r_vec;
                wasm_valtype_vec_new(&r_vec, 1, r_types);
                wasm_functype_t* ft = wasm_functype_new(&p_vec, &r_vec);
                error = wasmtime_linker_define_func(linker, "env", 3, names[i], std::strlen(names[i]), ft, callbacks[i], &host_ctx, nullptr);
                wasm_functype_delete(ft);
                if (error) {
                    print_and_free_error(error, "wasmtime_linker_define_func get_entity_axis");
                    return false;
                }
            }
        }

        // Bind scripting API v2 WASM parity ABI:
        // env.call_script(i32 target_id, i32 fn_ptr, i32 fn_len, i32 args_ptr, i32 args_len) -> i32
        {
            wasm_valtype_t* p_types[5] = {
                wasm_valtype_new_i32(), wasm_valtype_new_i32(), wasm_valtype_new_i32(),
                wasm_valtype_new_i32(), wasm_valtype_new_i32()
            };
            wasm_valtype_vec_t p_vec;
            wasm_valtype_vec_new(&p_vec, 5, p_types);
            wasm_valtype_t* r_types[1] = { wasm_valtype_new_i32() };
            wasm_valtype_vec_t r_vec;
            wasm_valtype_vec_new(&r_vec, 1, r_types);
            wasm_functype_t* ft = wasm_functype_new(&p_vec, &r_vec);
            error = wasmtime_linker_define_func(linker, "env", 3, "call_script", 11, ft, host_abi::host_call_script, &host_ctx, nullptr);
            wasm_functype_delete(ft);
            if (error) {
                last_error = format_error(error, "wasmtime_linker_define_func call_script");
                std::cout << last_error << "\n";
                return false;
            }
        }

        // Bind scripting API v2 WASM parity ABI: env.require(i32 target_id) -> i32
        {
            wasm_valtype_t* p_types[1] = { wasm_valtype_new_i32() };
            wasm_valtype_vec_t p_vec;
            wasm_valtype_vec_new(&p_vec, 1, p_types);
            wasm_valtype_t* r_types[1] = { wasm_valtype_new_i32() };
            wasm_valtype_vec_t r_vec;
            wasm_valtype_vec_new(&r_vec, 1, r_types);
            wasm_functype_t* ft = wasm_functype_new(&p_vec, &r_vec);
            error = wasmtime_linker_define_func(linker, "env", 3, "require", 7, ft, host_abi::host_require, &host_ctx, nullptr);
            wasm_functype_delete(ft);
            if (error) {
                last_error = format_error(error, "wasmtime_linker_define_func require");
                std::cout << last_error << "\n";
                return false;
            }
        }

        // ABI v2 additions: env.log(level, ptr, len) and env.api_version() -> i32.
        {
            wasm_valtype_t* p_types[3] = {
                wasm_valtype_new_i32(), wasm_valtype_new_i32(), wasm_valtype_new_i32()
            };
            wasm_valtype_vec_t p_vec;
            wasm_valtype_vec_new(&p_vec, 3, p_types);
            wasm_valtype_vec_t r_vec;
            wasm_valtype_vec_new_empty(&r_vec);
            wasm_functype_t* ft = wasm_functype_new(&p_vec, &r_vec);
            error = wasmtime_linker_define_func(linker, "env", 3, "log", 3, ft, host_abi::host_log, &host_ctx, nullptr);
            wasm_functype_delete(ft);
            if (error) {
                last_error = format_error(error, "wasmtime_linker_define_func log");
                std::cout << last_error << "\n";
                return false;
            }
        }
        {
            wasm_valtype_vec_t p_vec;
            wasm_valtype_vec_new_empty(&p_vec);
            wasm_valtype_t* r_types[1] = { wasm_valtype_new_i32() };
            wasm_valtype_vec_t r_vec;
            wasm_valtype_vec_new(&r_vec, 1, r_types);
            wasm_functype_t* ft = wasm_functype_new(&p_vec, &r_vec);
            error = wasmtime_linker_define_func(linker, "env", 3, "api_version", 11, ft, host_abi::host_api_version, &host_ctx, nullptr);
            wasm_functype_delete(ft);
            if (error) {
                last_error = format_error(error, "wasmtime_linker_define_func api_version");
                std::cout << last_error << "\n";
                return false;
            }
        }
        // M1 runtime parity imports: clock, JSON text canonicalisation, raycast.
        {
            auto bind_empty = [&](const char* name, wasm_valtype_t* result_type, wasmtime_func_callback_t cb) -> bool {
                wasm_valtype_vec_t p_vec;
                wasm_valtype_vec_new_empty(&p_vec);
                wasm_valtype_t* r_types[1] = { result_type };
                wasm_valtype_vec_t r_vec;
                wasm_valtype_vec_new(&r_vec, 1, r_types);
                wasm_functype_t* ft = wasm_functype_new(&p_vec, &r_vec);
                error = wasmtime_linker_define_func(linker, "env", 3, name, std::strlen(name), ft, cb, &host_ctx, nullptr);
                wasm_functype_delete(ft);
                if (error) {
                    last_error = format_error(error, (std::string("wasmtime_linker_define_func ") + name).c_str());
                    std::cout << last_error << "\n";
                    return false;
                }
                return true;
            };
            if (!bind_empty("clock_ms", wasm_valtype_new_i64(), host_abi::host_clock_ms)) return false;
            if (!bind_empty("clock_seconds", wasm_valtype_new_f64(), host_abi::host_clock_seconds)) return false;
        }
        {
            wasm_valtype_t* p_types[4] = {
                wasm_valtype_new_i32(), wasm_valtype_new_i32(),
                wasm_valtype_new_i32(), wasm_valtype_new_i32()
            };
            wasm_valtype_vec_t p_vec;
            wasm_valtype_vec_new(&p_vec, 4, p_types);
            wasm_valtype_t* r_types[1] = { wasm_valtype_new_i32() };
            wasm_valtype_vec_t r_vec;
            wasm_valtype_vec_new(&r_vec, 1, r_types);
            wasm_functype_t* ft = wasm_functype_new(&p_vec, &r_vec);
            const char* names[2] = { "json_encode", "json_decode" };
            wasmtime_func_callback_t cbs[2] = { host_abi::host_json_encode, host_abi::host_json_decode };
            for (int i = 0; i < 2; ++i) {
                error = wasmtime_linker_define_func(linker, "env", 3, names[i], std::strlen(names[i]), ft, cbs[i], &host_ctx, nullptr);
                if (error) {
                    wasm_functype_delete(ft);
                    last_error = format_error(error, (std::string("wasmtime_linker_define_func ") + names[i]).c_str());
                    std::cout << last_error << "\n";
                    return false;
                }
            }
            wasm_functype_delete(ft);
        }
        {
            wasm_valtype_t* p_types[5] = {
                wasm_valtype_new_i32(), wasm_valtype_new_i32(), wasm_valtype_new_f32(),
                wasm_valtype_new_i32(), wasm_valtype_new_i32()
            };
            wasm_valtype_vec_t p_vec;
            wasm_valtype_vec_new(&p_vec, 5, p_types);
            wasm_valtype_t* r_types[1] = { wasm_valtype_new_i32() };
            wasm_valtype_vec_t r_vec;
            wasm_valtype_vec_new(&r_vec, 1, r_types);
            wasm_functype_t* ft = wasm_functype_new(&p_vec, &r_vec);
            error = wasmtime_linker_define_func(linker, "env", 3, "raycast", 7, ft, host_abi::host_raycast, &host_ctx, nullptr);
            wasm_functype_delete(ft);
            if (error) {
                last_error = format_error(error, "wasmtime_linker_define_func raycast");
                std::cout << last_error << "\n";
                return false;
            }
        }
        // M2 remotes imports: connect, disconnect, fire, invoke, invoke_server,
        // invoke_client. Payloads/blobs are JSON text in guest memory; all
        // errors trap with an ERR_* message.
        {
            auto bind_fn = [&](const char* name, const std::vector<wasm_valtype_t*>& p_types,
                               wasmtime_func_callback_t cb) -> bool {
                wasm_valtype_vec_t p_vec;
                wasm_valtype_vec_new(&p_vec, p_types.size(), p_types.empty() ? nullptr : p_types.data());
                wasm_valtype_t* r_types[1] = { wasm_valtype_new_i32() };
                wasm_valtype_vec_t r_vec;
                wasm_valtype_vec_new(&r_vec, 1, r_types);
                wasm_functype_t* ft = wasm_functype_new(&p_vec, &r_vec);
                error = wasmtime_linker_define_func(linker, "env", 3, name, std::strlen(name), ft, cb, &host_ctx, nullptr);
                wasm_functype_delete(ft);
                if (error) {
                    last_error = format_error(error, (std::string("wasmtime_linker_define_func ") + name).c_str());
                    std::cout << last_error << "\n";
                    return false;
                }
                return true;
            };
            if (!bind_fn("connect", { wasm_valtype_new_i32(), wasm_valtype_new_i32(), wasm_valtype_new_i32() }, host_abi::host_remote_connect)) return false;
            if (!bind_fn("disconnect", { wasm_valtype_new_i32() }, host_abi::host_remote_disconnect)) return false;
            if (!bind_fn("fire", { wasm_valtype_new_i32(), wasm_valtype_new_i32(), wasm_valtype_new_i32(),
                                   wasm_valtype_new_i32(), wasm_valtype_new_i32(), wasm_valtype_new_i32(),
                                   wasm_valtype_new_f32(), wasm_valtype_new_i32() }, host_abi::host_remote_fire)) return false;
            if (!bind_fn("invoke", { wasm_valtype_new_i32(), wasm_valtype_new_i32(), wasm_valtype_new_i32(), wasm_valtype_new_i32() }, host_abi::host_remote_invoke)) return false;
            if (!bind_fn("invoke_server", { wasm_valtype_new_i32(), wasm_valtype_new_i32(), wasm_valtype_new_i32() }, host_abi::host_remote_invoke_server)) return false;
            if (!bind_fn("invoke_client", { wasm_valtype_new_i32(), wasm_valtype_new_i32(), wasm_valtype_new_i32(), wasm_valtype_new_i32() }, host_abi::host_remote_invoke_client)) return false;
        }
        // M4 avatar scripting imports (Luau parity, B7). Results are i32
        // (1/0 or byte count) except the numeric getters which return f32.
        {
            auto bind_avatar = [&](const char* name, const std::vector<wasm_valtype_t*>& p_types,
                                   wasm_valtype_t* result_type, wasmtime_func_callback_t cb) -> bool {
                wasm_valtype_vec_t p_vec;
                wasm_valtype_vec_new(&p_vec, p_types.size(), p_types.empty() ? nullptr : p_types.data());
                wasm_valtype_t* r_types[1] = { result_type };
                wasm_valtype_vec_t r_vec;
                wasm_valtype_vec_new(&r_vec, 1, r_types);
                wasm_functype_t* ft = wasm_functype_new(&p_vec, &r_vec);
                error = wasmtime_linker_define_func(linker, "env", 3, name, std::strlen(name), ft, cb, &host_ctx, nullptr);
                wasm_functype_delete(ft);
                if (error) {
                    last_error = format_error(error, (std::string("wasmtime_linker_define_func ") + name).c_str());
                    std::cout << last_error << "\n";
                    return false;
                }
                return true;
            };
            auto I = []() { return wasm_valtype_new_i32(); };
            auto F = []() { return wasm_valtype_new_f32(); };
            // Reads (avatar_read).
            if (!bind_avatar("avatar_exists", { I() }, I(), host_abi::host_avatar_exists)) return false;
            if (!bind_avatar("avatar_get_model", { I(), I(), I() }, I(), host_abi::host_avatar_get_model)) return false;
            if (!bind_avatar("avatar_get_model_hash", { I(), I(), I() }, I(), host_abi::host_avatar_get_model_hash)) return false;
            if (!bind_avatar("avatar_get_scale", { I() }, F(), host_abi::host_avatar_get_scale)) return false;
            if (!bind_avatar("avatar_get_height", { I() }, F(), host_abi::host_avatar_get_height)) return false;
            if (!bind_avatar("avatar_get_color", { I(), I(), I() }, I(), host_abi::host_avatar_get_color)) return false;
            if (!bind_avatar("avatar_get_clip", { I(), I(), I() }, I(), host_abi::host_avatar_get_clip)) return false;
            if (!bind_avatar("avatar_get_clip_time", { I() }, F(), host_abi::host_avatar_get_clip_time)) return false;
            if (!bind_avatar("avatar_get_speed", { I() }, F(), host_abi::host_avatar_get_speed)) return false;
            if (!bind_avatar("avatar_get_loop", { I() }, I(), host_abi::host_avatar_get_loop)) return false;
            if (!bind_avatar("avatar_get_paused", { I() }, I(), host_abi::host_avatar_get_paused)) return false;
            if (!bind_avatar("avatar_get_state", { I() }, I(), host_abi::host_avatar_get_state)) return false;
            if (!bind_avatar("avatar_get_authority", { I() }, I(), host_abi::host_avatar_get_authority)) return false;
            if (!bind_avatar("avatar_get_queued_clip", { I(), I(), I() }, I(), host_abi::host_avatar_get_queued_clip)) return false;
            if (!bind_avatar("avatar_get_clip_count", { I() }, I(), host_abi::host_avatar_get_clip_count)) return false;
            if (!bind_avatar("avatar_get_clip_name", { I(), I(), I(), I() }, I(), host_abi::host_avatar_get_clip_name)) return false;
            if (!bind_avatar("avatar_has_clip", { I(), I(), I() }, I(), host_abi::host_avatar_has_clip)) return false;
            if (!bind_avatar("avatar_get_joint_count", { I() }, I(), host_abi::host_avatar_get_joint_count)) return false;
            if (!bind_avatar("avatar_get_joint_name", { I(), I(), I(), I() }, I(), host_abi::host_avatar_get_joint_name)) return false;
            if (!bind_avatar("avatar_get_joint_pos", { I(), I(), I(), I() }, I(), host_abi::host_avatar_get_joint_pos)) return false;
            // Appearance mutation (avatar_write).
            if (!bind_avatar("avatar_set_model", { I(), I(), I() }, I(), host_abi::host_avatar_set_model)) return false;
            if (!bind_avatar("avatar_set_model_hash", { I(), I(), I() }, I(), host_abi::host_avatar_set_model_hash)) return false;
            if (!bind_avatar("avatar_set_scale", { I(), F() }, I(), host_abi::host_avatar_set_scale)) return false;
            if (!bind_avatar("avatar_set_height", { I(), F() }, I(), host_abi::host_avatar_set_height)) return false;
            if (!bind_avatar("avatar_set_color", { I(), I(), F(), F(), F() }, I(), host_abi::host_avatar_set_color)) return false;
            // Animation (avatar_animate).
            if (!bind_avatar("avatar_play_clip", { I(), I(), I(), F(), I(), F() }, I(), host_abi::host_avatar_play_clip)) return false;
            if (!bind_avatar("avatar_stop_clip", { I(), F() }, I(), host_abi::host_avatar_stop_clip)) return false;
            if (!bind_avatar("avatar_queue_clip", { I(), I(), I(), F(), I(), F() }, I(), host_abi::host_avatar_queue_clip)) return false;
            if (!bind_avatar("avatar_set_locomotion_clip", { I(), I(), I(), I() }, I(), host_abi::host_avatar_set_locomotion_clip)) return false;
            if (!bind_avatar("avatar_set_clip_time", { I(), F() }, I(), host_abi::host_avatar_set_clip_time)) return false;
            if (!bind_avatar("avatar_set_paused", { I(), I() }, I(), host_abi::host_avatar_set_paused)) return false;
            if (!bind_avatar("avatar_set_loop", { I(), I() }, I(), host_abi::host_avatar_set_loop)) return false;
            if (!bind_avatar("avatar_set_speed", { I(), F() }, I(), host_abi::host_avatar_set_speed)) return false;
            if (!bind_avatar("avatar_set_crossfade", { I(), F() }, I(), host_abi::host_avatar_set_crossfade)) return false;
            if (!bind_avatar("avatar_set_authority", { I(), I() }, I(), host_abi::host_avatar_set_authority)) return false;
        }
        // M5 GUI scripting imports (env.gui_*). Handles are opaque i32
        // values; calls return 0 on success, negative -GuiScriptError on
        // failure, or the handle/byte count/count where noted.
        {
            auto bind_gui_fn = [&](const char* name, const std::vector<wasm_valtype_t*>& p_types,
                                   wasm_valtype_t* result_type, wasmtime_func_callback_t cb) -> bool {
                wasm_valtype_vec_t p_vec;
                wasm_valtype_vec_new(&p_vec, p_types.size(), p_types.empty() ? nullptr : p_types.data());
                wasm_valtype_t* r_types[1] = { result_type };
                wasm_valtype_vec_t r_vec;
                wasm_valtype_vec_new(&r_vec, 1, r_types);
                wasm_functype_t* ft = wasm_functype_new(&p_vec, &r_vec);
                error = wasmtime_linker_define_func(linker, "env", 3, name, std::strlen(name), ft, cb, &host_ctx, nullptr);
                wasm_functype_delete(ft);
                if (error) {
                    last_error = format_error(error, (std::string("wasmtime_linker_define_func ") + name).c_str());
                    std::cout << last_error << "\n";
                    return false;
                }
                return true;
            };
            auto I = []() { return wasm_valtype_new_i32(); };
            auto F = []() { return wasm_valtype_new_f32(); };
            if (!bind_gui_fn("gui_abi_version", {}, I(), host_abi::host_gui_abi_version)) return false;
            if (!bind_gui_fn("gui_class_id", { I(), I() }, I(), host_abi::host_gui_class_id)) return false;
            if (!bind_gui_fn("gui_prop_id", { I(), I() }, I(), host_abi::host_gui_prop_id)) return false;
            if (!bind_gui_fn("gui_root", {}, I(), host_abi::host_gui_root)) return false;
            if (!bind_gui_fn("gui_create", { I(), I() }, I(), host_abi::host_gui_create)) return false;
            if (!bind_gui_fn("gui_destroy", { I() }, I(), host_abi::host_gui_destroy)) return false;
            if (!bind_gui_fn("gui_clone", { I() }, I(), host_abi::host_gui_clone)) return false;
            if (!bind_gui_fn("gui_set_parent", { I(), I() }, I(), host_abi::host_gui_set_parent)) return false;
            if (!bind_gui_fn("gui_set_f32", { I(), I(), F() }, I(), host_abi::host_gui_set_f32)) return false;
            if (!bind_gui_fn("gui_set_i32", { I(), I(), I() }, I(), host_abi::host_gui_set_i32)) return false;
            if (!bind_gui_fn("gui_set_bool", { I(), I(), I() }, I(), host_abi::host_gui_set_bool)) return false;
            if (!bind_gui_fn("gui_set_color", { I(), I(), F(), F(), F() }, I(), host_abi::host_gui_set_color)) return false;
            if (!bind_gui_fn("gui_set_vec2", { I(), I(), F(), F() }, I(), host_abi::host_gui_set_vec2)) return false;
            if (!bind_gui_fn("gui_set_udim2", { I(), I(), F(), F(), F(), F() }, I(), host_abi::host_gui_set_udim2)) return false;
            if (!bind_gui_fn("gui_set_string", { I(), I(), I(), I() }, I(), host_abi::host_gui_set_string)) return false;
            if (!bind_gui_fn("gui_get_f32", { I(), I() }, F(), host_abi::host_gui_get_f32)) return false;
            if (!bind_gui_fn("gui_get_i32", { I(), I() }, I(), host_abi::host_gui_get_i32)) return false;
            if (!bind_gui_fn("gui_get_bool", { I(), I() }, I(), host_abi::host_gui_get_bool)) return false;
            if (!bind_gui_fn("gui_get_color", { I(), I(), I() }, I(), host_abi::host_gui_get_color)) return false;
            if (!bind_gui_fn("gui_get_vec2", { I(), I(), I() }, I(), host_abi::host_gui_get_vec2)) return false;
            if (!bind_gui_fn("gui_get_udim2", { I(), I(), I() }, I(), host_abi::host_gui_get_udim2)) return false;
            if (!bind_gui_fn("gui_get_string", { I(), I(), I(), I() }, I(), host_abi::host_gui_get_string)) return false;
            if (!bind_gui_fn("gui_get_class_name", { I(), I(), I() }, I(), host_abi::host_gui_get_class_name)) return false;
            if (!bind_gui_fn("gui_get_child_count", { I() }, I(), host_abi::host_gui_get_child_count)) return false;
            if (!bind_gui_fn("gui_get_child", { I(), I() }, I(), host_abi::host_gui_get_child)) return false;
            if (!bind_gui_fn("gui_find_child", { I(), I(), I() }, I(), host_abi::host_gui_find_child)) return false;
            if (!bind_gui_fn("gui_get_parent", { I() }, I(), host_abi::host_gui_get_parent)) return false;
            if (!bind_gui_fn("gui_connect_event", { I(), I(), I() }, I(), host_abi::host_gui_connect_event)) return false;
            if (!bind_gui_fn("gui_disconnect_event", { I() }, I(), host_abi::host_gui_disconnect_event)) return false;
            if (!bind_gui_fn("gui_capture_focus", { I() }, I(), host_abi::host_gui_capture_focus)) return false;
            if (!bind_gui_fn("gui_release_focus", { I() }, I(), host_abi::host_gui_release_focus)) return false;
            if (!bind_gui_fn("gui_is_focused", { I() }, I(), host_abi::host_gui_is_focused)) return false;
            if (!bind_gui_fn("gui_tween_f32", { I(), I(), F(), F() }, I(), host_abi::host_gui_tween_f32)) return false;
            if (!bind_gui_fn("gui_tween_color", { I(), I(), F(), F(), F(), F() }, I(), host_abi::host_gui_tween_color)) return false;
            if (!bind_gui_fn("gui_tween_udim2", { I(), I(), F(), F(), F(), F(), F() }, I(), host_abi::host_gui_tween_udim2)) return false;
            if (!bind_gui_fn("gui_poll_event", { I(), I() }, I(), host_abi::host_gui_poll_event)) return false;
        }

        return true;
    }

bool WasmSandbox::load_wat(const std::string& wat_str, const std::string& module_name, bool run_init) {
        if (!engine || !store || !context || !linker) {
            last_error = "sandbox is not initialized";
            std::cerr << "[WASM Sandbox] load_wat called on uninitialized sandbox\n";
            return false;
        }
        if (wat_str.empty() || wat_str.size() > kMaxWatSourceBytes) {
            last_error = "WAT source is empty or exceeds size limit";
            std::cerr << "[WASM Sandbox] [" << sanitize_wasm_message(module_name.data(), module_name.size())
                      << "] WAT source rejected by size policy\n";
            return false;
        }
        wasm_byte_vec_t wasm_bytes{};
        wasmtime_error_t* error = wasmtime_wat2wasm(wat_str.data(), wat_str.size(), &wasm_bytes);
        if (error) {
            std::cout << "[WASM Sandbox] [" << sanitize_wasm_message(module_name.data(), module_name.size())
                      << "] wat2wasm compilation error:\n";
            print_and_free_error(error, "wat2wasm");
            return false;
        }
        if (!wasm_bytes.data || wasm_bytes.size == 0 || wasm_bytes.size > kMaxCompiledWasmBytes) {
            wasm_byte_vec_delete(&wasm_bytes);
            last_error = "compiled module is empty or exceeds size limit";
            std::cerr << "[WASM Sandbox] Compiled module rejected by size policy\n";
            return false;
        }

        bool ok = load_wasm(reinterpret_cast<const uint8_t*>(wasm_bytes.data), wasm_bytes.size, module_name, run_init);
        wasm_byte_vec_delete(&wasm_bytes);
        return ok;
    }

bool WasmSandbox::load_wasm(const uint8_t* wasm_data, size_t wasm_size, const std::string& module_name, bool run_init) {
        if (!engine || !store || !context || !linker) {
            last_error = "sandbox is not initialized";
            std::cerr << "[WASM Sandbox] load_wasm called on uninitialized sandbox\n";
            return false;
        }
        if (!wasm_data || wasm_size == 0 || wasm_size > kMaxCompiledWasmBytes) {
            last_error = "wasm module is empty or exceeds size limit";
            std::cerr << "[WASM Sandbox] Module rejected by size policy\n";
            return false;
        }
        has_init = has_on_tick = has_on_user_enter = has_on_user_leave = false;
        has_on_serialize = has_on_deserialize = has_memory = false;
        has_on_remote_event = has_on_remote_invoke = has_on_remote_result = false;
        deferred_remote_calls.clear();

        wasmtime_module_t* module = nullptr;
        wasmtime_error_t* error = wasmtime_module_new(engine, wasm_data, wasm_size, &module);
        if (error) {
            std::cout << "[WASM Sandbox] [" << sanitize_wasm_message(module_name.data(), module_name.size())
                      << "] Module validation failed as expected:\n";
            print_and_free_error(error, "wasmtime_module_new");
            return false;
        }
        if (!module) {
            last_error = "wasmtime_module_new returned no module";
            return false;
        }

        wasm_trap_t* trap = nullptr;
        error = wasmtime_linker_instantiate(linker, context, module, &instance, &trap);
        wasmtime_module_delete(module);

        if (error) {
            if (trap) wasm_trap_delete(trap);
            std::cout << "[WASM Sandbox] [" << sanitize_wasm_message(module_name.data(), module_name.size())
                      << "] Instantiation rejected (Host Sandbox Protection):\n";
            last_error = "ERR_LOAD instantiation rejected (unknown/incompatible import or type mismatch)";
            print_and_free_error(error, "wasmtime_linker_instantiate");
            return false;
        }
        if (trap) {
            std::cout << "[WASM Sandbox] [" << sanitize_wasm_message(module_name.data(), module_name.size())
                      << "] Instantiation trapped (Host Sandbox Protection):\n";
            last_error = "ERR_LOAD instantiation trapped";
            print_and_free_trap(trap);
            return false;
        }

        // ABI handshake: a module may export abi_version() -> i32 declaring
        // the host API version it expects. Reject incompatible modules with
        // a clear error instead of letting them trap later.
        {
            wasmtime_extern_t abi_item;
            if (wasmtime_instance_export_get(context, &instance, "abi_version", 11, &abi_item) &&
                abi_item.kind == WASMTIME_EXTERN_FUNC &&
                lifecycle_signature_ok(context, abi_item.of.func, 0, false, 1)) {
                wasmtime_val_t abi_result{};
                wasm_trap_t* abi_trap = nullptr;
                wasmtime_error_t* abi_err = wasmtime_func_call(
                    context, &abi_item.of.func, nullptr, 0, &abi_result, 1, &abi_trap);
                if (abi_err || abi_trap) {
                    if (abi_trap) wasm_trap_delete(abi_trap);
                    if (abi_err) wasmtime_error_delete(abi_err);
                    last_error = "ERR_LOAD incompatible ABI version: abi_version() export failed";
                    return false;
                }
                if (abi_result.kind != WASMTIME_I32 || abi_result.of.i32 <= 0 ||
                    static_cast<uint32_t>(abi_result.of.i32) > crumblt::capabilities::kScriptAbiVersion) {
                    last_error = "ERR_LOAD incompatible ABI version " + std::to_string(abi_result.of.i32) +
                                 " (host supports 1.." +
                                 std::to_string(crumblt::capabilities::kScriptAbiVersion) + ")";
                    return false;
                }
            }
        }


        // State migration (item 3): probe memory + blob exports BEFORE init so a
        // captured blob can be restored into the fresh instance first.
        {
            wasmtime_extern_t mem_item;
            if (wasmtime_instance_export_get(context, &instance, "memory", 6, &mem_item) &&
                mem_item.kind == WASMTIME_EXTERN_MEMORY) {
                memory = mem_item.of.memory;
                has_memory = true;
            }
        }
        wasmtime_extern_t ser_item;
        if (wasmtime_instance_export_get(context, &instance, "on_serialize", 12, &ser_item) &&
            ser_item.kind == WASMTIME_EXTERN_FUNC &&
            lifecycle_signature_ok(context, ser_item.of.func, 0, false, 2)) {
            on_serialize_fn = ser_item.of.func;
            has_on_serialize = true;
        }
        if (wasmtime_instance_export_get(context, &instance, "on_deserialize", 14, &ser_item) &&
            ser_item.kind == WASMTIME_EXTERN_FUNC &&
            lifecycle_signature_ok(context, ser_item.of.func, 2, true, 0)) {
            on_deserialize_fn = ser_item.of.func;
            has_on_deserialize = true;
        }
        if (!pending_restore_blob.empty()) {
            if (!restore_state_blob(pending_restore_blob)) {
                std::cout << "[WASM Host] State restore failed (on_deserialize): " << last_error << "\n";
                return false;
            }
            pending_restore_blob.clear();
        }
        // Look for optional init export
        wasmtime_extern_t init_item;
        if (wasmtime_instance_export_get(context, &instance, "init", 4, &init_item) &&
            init_item.kind == WASMTIME_EXTERN_FUNC &&
            lifecycle_signature_ok(context, init_item.of.func, 0, false, 0)) {
            has_init = true;
            if (run_init) {
                wasm_trap_t* init_trap = nullptr;
                wasmtime_error_t* init_err = wasmtime_func_call(context, &init_item.of.func, nullptr, 0, nullptr, 0, &init_trap);
                if (init_err) {
                    if (init_trap) wasm_trap_delete(init_trap);
                    last_error = format_error(init_err, "init func_call");
                    std::cout << "[WASM Host] Execution error caught (init):\n" << last_error << "\n";
                    return false;
                }
                if (init_trap) {
                    last_error = format_trap(init_trap);
                    std::cout << "[WASM Host] Execution trap caught (Sandbox Contained, init):\n" << last_error << "\n";
                    return false;
                }
            }
        }

        // Look for lifecycle exports with validated signatures.
        wasmtime_extern_t item;
        if (wasmtime_instance_export_get(context, &instance, "on_tick", 7, &item) &&
            item.kind == WASMTIME_EXTERN_FUNC &&
            lifecycle_signature_ok(context, item.of.func, 0, false, 0)) {
            on_tick_fn = item.of.func;
            has_on_tick = true;
        }

        if (wasmtime_instance_export_get(context, &instance, "on_user_enter", 13, &item) &&
            item.kind == WASMTIME_EXTERN_FUNC &&
            lifecycle_signature_ok(context, item.of.func, 1, true, 0)) {
            on_user_enter_fn = item.of.func;
            has_on_user_enter = true;
        }

        if (wasmtime_instance_export_get(context, &instance, "on_user_leave", 13, &item) &&
            item.kind == WASMTIME_EXTERN_FUNC &&
            lifecycle_signature_ok(context, item.of.func, 1, true, 0)) {
            on_user_leave_fn = item.of.func;
            has_on_user_leave = true;
        }

        // State-migration exports (item 3): probe memory + blob signatures.
        {
            wasmtime_extern_t mem_item;
            if (wasmtime_instance_export_get(context, &instance, "memory", 6, &mem_item) &&
                mem_item.kind == WASMTIME_EXTERN_MEMORY) {
                memory = mem_item.of.memory;
                has_memory = true;
            }
        }
        if (wasmtime_instance_export_get(context, &instance, "on_serialize", 12, &item) &&
            item.kind == WASMTIME_EXTERN_FUNC &&
            lifecycle_signature_ok(context, item.of.func, 0, false, 2)) {
            on_serialize_fn = item.of.func;
            has_on_serialize = true;
        }
        if (wasmtime_instance_export_get(context, &instance, "on_deserialize", 14, &item) &&
            item.kind == WASMTIME_EXTERN_FUNC &&
            lifecycle_signature_ok(context, item.of.func, 2, true, 0)) {
            on_deserialize_fn = item.of.func;
            has_on_deserialize = true;
        }

        // M2 remote lifecycle exports (all-i32 signatures):
        // on_remote_event(name_ptr, name_len, payload_ptr, payload_len, caller_id)
        // on_remote_invoke(name_ptr, name_len, payload_ptr, payload_len, caller_id) -> (ptr, len)
        // on_remote_result(cid, ok, ptr, len)
        if (wasmtime_instance_export_get(context, &instance, "on_remote_event", 15, &item) &&
            item.kind == WASMTIME_EXTERN_FUNC &&
            all_i32_signature_ok(context, item.of.func, 5, 0)) {
            on_remote_event_fn = item.of.func;
            has_on_remote_event = true;
        }
        if (wasmtime_instance_export_get(context, &instance, "on_remote_invoke", 16, &item) &&
            item.kind == WASMTIME_EXTERN_FUNC &&
            all_i32_signature_ok(context, item.of.func, 5, 2)) {
            on_remote_invoke_fn = item.of.func;
            has_on_remote_invoke = true;
        }
        if (wasmtime_instance_export_get(context, &instance, "on_remote_result", 16, &item) &&
            item.kind == WASMTIME_EXTERN_FUNC &&
            all_i32_signature_ok(context, item.of.func, 4, 0)) {
            on_remote_result_fn = item.of.func;
            has_on_remote_result = true;
        }

        this->module_name = module_name;
        module_byte_size = wasm_size;
        return true;
    }

bool WasmSandbox::load_file(const std::string& path, const std::string& module_name, bool run_init) {
        std::string content;
        std::string read_error;
        if (!crumblt::io::read_file(path, content, &read_error, kMaxModuleFileBytes)) {
            last_error = read_error;
            std::cerr << "[WASM Sandbox] Failed to read script: "
                      << sanitize_wasm_message(path.data(), path.size()) << "\n";
            return false;
        }
        if (content.empty()) {
            last_error = "script file is empty";
            std::cerr << "[WASM Sandbox] Script is empty: "
                      << sanitize_wasm_message(path.data(), path.size()) << "\n";
            return false;
        }

        std::string ext;
        auto dot = path.find_last_of('.');
        if (dot != std::string::npos) ext = path.substr(dot);
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        bool is_wat = (ext == ".wat" || ext == ".wast");
        const bool ok = is_wat
            ? load_wat(content, module_name, run_init)
            : load_wasm(reinterpret_cast<const uint8_t*>(content.data()), content.size(), module_name, run_init);
        if (ok) loaded_path = path;
        return ok;
    }

bool WasmSandbox::call_export(wasmtime_func_t fn, const wasmtime_val_t* args, size_t nargs, uint64_t fuel_to_grant, const char* label) {
        return call_export_with_results(fn, args, nargs, fuel_to_grant, label, nullptr, 0);
    }

bool WasmSandbox::call_export_with_results(wasmtime_func_t fn, const wasmtime_val_t* args, size_t nargs,
                                           uint64_t fuel_to_grant, const char* label,
                                           wasmtime_val_t* out_results, size_t nresults) {
        if (!context) {
            last_error = "sandbox context is unavailable";
            return false;
        }
        wasmtime_error_t* fuel_err = wasmtime_context_set_fuel(context, fuel_to_grant);
        if (fuel_err) {
            last_error = format_error(fuel_err, "wasmtime_context_set_fuel");
            std::cout << "[WASM Host] Execution error caught (" << label << "):\n" << last_error << "\n";
            return false;
        }

        wasm_functype_t* fn_type = wasmtime_func_type(context, &fn);
        if (!fn_type) {
            last_error = "exported function type is unavailable";
            return false;
        }
        const wasm_valtype_vec_t* fn_results = wasm_functype_results(fn_type);
        size_t num_results = fn_results ? fn_results->size : 0;
        wasm_functype_delete(fn_type);

        std::vector<wasmtime_val_t> local_results(num_results > 0 ? num_results : 1);
        wasmtime_val_t* dest = nullptr;
        if (num_results > 0) {
            dest = (out_results && nresults >= num_results) ? out_results : local_results.data();
        }
        wasm_trap_t* trap = nullptr;
        ++guest_call_depth;
        wasmtime_error_t* error = wasmtime_func_call(
            context,
            &fn,
            args,
            nargs,
            dest,
            num_results,
            &trap
        );
        --guest_call_depth;

        if (error) {
            last_error = format_error(error, "wasmtime_func_call");
            std::cout << "[WASM Host] Execution error caught (" << label << "):\n" << last_error << "\n";
            return false;
        }
        if (trap) {
            last_error = format_trap(trap);
            std::cout << "[WASM Host] Execution trap caught (Sandbox Contained, " << label << "):\n" << last_error << "\n";
            return false;
        }
        return true;
    }

namespace {
bool remote_write_guest_blob(wasmtime_context_t* context, const wasmtime_memory_t& memory,
                             size_t offset, const char* data, size_t len) {
    if (!context) return false;
    uint8_t* base = wasmtime_memory_data(context, &memory);
    const size_t size = wasmtime_memory_data_size(context, &memory);
    if (!base || static_cast<uint64_t>(offset) + static_cast<uint64_t>(len) > size) return false;
    if (len > 0) std::memcpy(base + offset, data, len);
    return true;
}

bool remote_read_guest_blob(wasmtime_context_t* context, const wasmtime_memory_t& memory,
                            uint32_t offset, uint32_t len, std::string& out) {
    out.clear();
    if (!context || len > 65536) return false;
    const uint8_t* base = wasmtime_memory_data(context, &memory);
    const size_t size = wasmtime_memory_data_size(context, &memory);
    if (!base || static_cast<uint64_t>(offset) + static_cast<uint64_t>(len) > size) return false;
    out.assign(reinterpret_cast<const char*>(base + offset), len);
    return true;
}
} // namespace

// M2 remotes: write name + payload (JSON text) into guest memory at offset 0
// and a 4-byte aligned offset after the name, then invoke the optional export.
bool WasmSandbox::dispatch_remote_event(const std::string& name, const std::string& payload_json,
                                        uint32_t caller_id, bool include_caller) {
    if (!has_on_remote_event || !context || !has_memory) return false;
    if (guest_call_depth > 0) {
        if (deferred_remote_calls.size() < 256) {
            DeferredRemoteCall call;
            call.kind = DeferredRemoteCall::Kind::Event;
            call.name = name;
            call.payload_json = payload_json;
            call.caller_id = caller_id;
            call.include_caller = include_caller;
            deferred_remote_calls.push_back(std::move(call));
        }
        return true;
    }
    const std::string payload = payload_json.empty() ? std::string("null") : payload_json;
    if (name.size() > 128 || payload.size() > 65536) return false;
    const size_t payload_offset = (name.size() + 3u) & ~size_t(3u);
    if (!remote_write_guest_blob(context, memory, 0, name.data(), name.size()) ||
        !remote_write_guest_blob(context, memory, payload_offset, payload.data(), payload.size())) {
        last_error = "ERR_SERIALIZE remote event does not fit in guest memory";
        return false;
    }
    wasmtime_val_t args[5]{};
    for (int i = 0; i < 5; ++i) args[i].kind = WASMTIME_I32;
    args[0].of.i32 = 0;
    args[1].of.i32 = static_cast<int32_t>(name.size());
    args[2].of.i32 = static_cast<int32_t>(payload_offset);
    args[3].of.i32 = static_cast<int32_t>(payload.size());
    args[4].of.i32 = static_cast<int32_t>(caller_id);
    const bool ok = call_export_with_results(on_remote_event_fn, args, 5, fuel_limit,
                                             "on_remote_event", nullptr, 0);
    if (!flushing_deferred_remote) flush_deferred_remote_calls();
    return ok;
}

bool WasmSandbox::dispatch_remote_invoke(const std::string& name, const std::string& payload_json,
                                         uint32_t caller_id, bool include_caller,
                                         std::string& result_json, std::string& error) {
    (void)include_caller;
    result_json.clear();
    error.clear();
    if (!has_on_remote_invoke || !context || !has_memory) {
        error = "ERR_NO_HANDLER no remote invoke handler";
        return false;
    }
    if (guest_call_depth > 0) {
        error = "ERR_SCRIPT remote invoke re-entry";
        return false;
    }
    const std::string payload = payload_json.empty() ? std::string("null") : payload_json;
    if (name.size() > 128 || payload.size() > 65536) {
        error = "ERR_SERIALIZE remote invoke request exceeds byte cap";
        return false;
    }
    const size_t payload_offset = (name.size() + 3u) & ~size_t(3u);
    if (!remote_write_guest_blob(context, memory, 0, name.data(), name.size()) ||
        !remote_write_guest_blob(context, memory, payload_offset, payload.data(), payload.size())) {
        error = "ERR_SERIALIZE remote invoke request does not fit in guest memory";
        return false;
    }
    wasmtime_val_t args[5]{};
    for (int i = 0; i < 5; ++i) args[i].kind = WASMTIME_I32;
    args[0].of.i32 = 0;
    args[1].of.i32 = static_cast<int32_t>(name.size());
    args[2].of.i32 = static_cast<int32_t>(payload_offset);
    args[3].of.i32 = static_cast<int32_t>(payload.size());
    args[4].of.i32 = static_cast<int32_t>(caller_id);
    wasmtime_val_t results[2]{};
    const bool ok = call_export_with_results(on_remote_invoke_fn, args, 5, fuel_limit,
                                             "on_remote_invoke", results, 2);
    if (!ok) {
        error = (last_error.rfind("ERR_", 0) == 0) ? last_error : ("ERR_SCRIPT " + last_error);
        if (!flushing_deferred_remote) flush_deferred_remote_calls();
        return false;
    }
    if (results[0].kind != WASMTIME_I32 || results[1].kind != WASMTIME_I32) {
        error = "ERR_SCRIPT on_remote_invoke returned an invalid signature result";
        if (!flushing_deferred_remote) flush_deferred_remote_calls();
        return false;
    }
    const uint32_t ptr = static_cast<uint32_t>(results[0].of.i32);
    const uint32_t len = static_cast<uint32_t>(results[1].of.i32);
    if (len > 65536) {
        error = "ERR_SERIALIZE remote invoke result exceeds byte cap";
    } else if (len == 0) {
        result_json = "null";
    } else {
        std::string text;
        if (!remote_read_guest_blob(context, memory, ptr, len, text)) {
            error = "ERR_SERIALIZE remote invoke result pointer out of bounds";
        } else {
            crumblt::json::Value value;
            std::string parse_error;
            if (!crumblt::json::Value::parse(text, value, parse_error)) {
                error = "ERR_SERIALIZE remote invoke result is not valid JSON";
            } else {
                result_json = value.dump(0);
            }
        }
    }
    if (!flushing_deferred_remote) flush_deferred_remote_calls();
    return error.empty();
}

void WasmSandbox::resolve_remote_invoke(uint32_t cid, bool ok, const std::string& result_json,
                                        const std::string& error) {
    if (cid == 0) return;
    if (host_ctx.pending_remote_invokes && pending_remote_invokes.count(cid) == 0) return;
    if (!has_on_remote_result || !context || !has_memory) {
        pending_remote_invokes.erase(cid);
        return;
    }
    if (guest_call_depth > 0) {
        if (deferred_remote_calls.size() < 256) {
            DeferredRemoteCall call;
            call.kind = DeferredRemoteCall::Kind::Result;
            call.cid = cid;
            call.ok = ok;
            call.payload_json = result_json;
            call.error = error;
            deferred_remote_calls.push_back(std::move(call));
        }
        return;
    }
    pending_remote_invokes.erase(cid);
    std::string blob = ok ? (result_json.empty() ? std::string("null") : result_json) : error;
    if (blob.size() > 65536) {
        if (ok) return;
        blob.resize(65536);
    }
    if (!remote_write_guest_blob(context, memory, 0, blob.data(), blob.size())) return;
    wasmtime_val_t args[4]{};
    for (int i = 0; i < 4; ++i) args[i].kind = WASMTIME_I32;
    args[0].of.i32 = static_cast<int32_t>(cid);
    args[1].of.i32 = ok ? 1 : 0;
    args[2].of.i32 = 0;
    args[3].of.i32 = static_cast<int32_t>(blob.size());
    (void)call_export_with_results(on_remote_result_fn, args, 4, fuel_limit,
                                   "on_remote_result", nullptr, 0);
    if (!flushing_deferred_remote) flush_deferred_remote_calls();
}

void WasmSandbox::flush_deferred_remote_calls() {
    if (flushing_deferred_remote) return;
    flushing_deferred_remote = true;
    while (!deferred_remote_calls.empty() && guest_call_depth == 0) {
        DeferredRemoteCall call = std::move(deferred_remote_calls.front());
        deferred_remote_calls.erase(deferred_remote_calls.begin());
        if (call.kind == DeferredRemoteCall::Kind::Event) {
            dispatch_remote_event(call.name, call.payload_json, call.caller_id, call.include_caller);
        } else {
            resolve_remote_invoke(call.cid, call.ok, call.payload_json, call.error);
        }
    }
    flushing_deferred_remote = false;
}

bool WasmSandbox::execute_on_tick(uint64_t fuel_to_grant) {
        if (!has_on_tick) return false;
        return call_export(on_tick_fn, nullptr, 0, fuel_to_grant, "on_tick");
    }

bool WasmSandbox::execute_on_user_enter(uint32_t user_entity_id, uint64_t fuel_to_grant) {
        if (!has_on_user_enter) return false;
        host_ctx.local_user_entity_id = user_entity_id;
        wasmtime_val_t arg{};
        arg.kind = WASMTIME_I32;
        arg.of.i32 = static_cast<int32_t>(user_entity_id);
        bool ok = call_export(on_user_enter_fn, &arg, 1, fuel_to_grant, "on_user_enter");
        host_ctx.local_user_entity_id = 0;
        return ok;
    }

bool WasmSandbox::execute_on_user_leave(uint32_t user_entity_id, uint64_t fuel_to_grant) {
        if (!has_on_user_leave) return false;
        host_ctx.local_user_entity_id = user_entity_id;
        wasmtime_val_t arg{};
        arg.kind = WASMTIME_I32;
        arg.of.i32 = static_cast<int32_t>(user_entity_id);
        bool ok = call_export(on_user_leave_fn, &arg, 1, fuel_to_grant, "on_user_leave");
        host_ctx.local_user_entity_id = 0;
        return ok;
    }


bool WasmSandbox::capture_state_blob(std::vector<uint8_t>& out_blob) {
    out_blob.clear();
    if (!has_on_serialize || !has_memory || !context) return false;
    // on_serialize() -> (ptr i32, len i32): module fills its own memory.
    wasmtime_val_t results[2]{};
    wasmtime_error_t* fuel_err = wasmtime_context_set_fuel(context, fuel_limit);
    if (fuel_err) { last_error = format_error(fuel_err, "capture_state_blob fuel"); return false; }
    wasm_trap_t* trap = nullptr;
    wasmtime_error_t* err = wasmtime_func_call(context, &on_serialize_fn, nullptr, 0, results, 2, &trap);
    if (err) {
        if (trap) wasm_trap_delete(trap);
        last_error = format_error(err, "on_serialize");
        std::cout << "[WASM Host] Execution error caught (on_serialize): " << last_error << "\n";
        return false;
    }
    if (trap) {
        last_error = format_trap(trap);
        std::cout << "[WASM Host] Execution trap caught (on_serialize): " << last_error << "\n";
        return false;
    }
    if (results[0].kind != WASMTIME_I32 || results[1].kind != WASMTIME_I32) {
        last_error = "on_serialize returned non-i32 results";
        return false;
    }
    const int32_t ptr = results[0].of.i32;
    const int32_t len = results[1].of.i32;
    if (ptr < 0 || len < 0 || len > 1024 * 1024) {
        last_error = "on_serialize returned out-of-range blob";
        return false;
    }
    uint8_t* data = wasmtime_memory_data(context, &memory);
    const size_t size = wasmtime_memory_data_size(context, &memory);
    if (!data || static_cast<size_t>(ptr) + static_cast<size_t>(len) > size) {
        last_error = "on_serialize blob outside memory";
        return false;
    }
    out_blob.assign(data + ptr, data + ptr + len);
    return true;
}

bool WasmSandbox::restore_state_blob(const std::vector<uint8_t>& blob, uint64_t fuel_to_grant) {
    if (blob.empty()) return true; // nothing captured: init proceeds as today
    if (!has_on_deserialize || !has_memory || !context) return false;
    // on_deserialize(ptr i32, len i32): host writes blob into module memory,
    // module reads it. Blob larger than memory can never fit: fail load.
    uint8_t* data = wasmtime_memory_data(context, &memory);
    const size_t size = wasmtime_memory_data_size(context, &memory);
    if (!data || blob.size() > size) {
        last_error = "state blob does not fit module memory";
        return false;
    }
    // Write at offset 0; the module contract is to copy out during the call.
    std::memcpy(data, blob.data(), blob.size());
    wasmtime_val_t args[2]{};
    args[0].kind = WASMTIME_I32; args[0].of.i32 = 0;
    args[1].kind = WASMTIME_I32; args[1].of.i32 = static_cast<int32_t>(blob.size());
    return call_export(on_deserialize_fn, args, 2, fuel_to_grant, "on_deserialize");
}
size_t WasmSandbox::despawn_owned_entities() {
        size_t removed = 0;
        auto* reg = host_ctx.registry;
        auto* map = host_ctx.id_to_entity;
        if (!reg) {
            owned_entity_ids.clear();
            return 0;
        }
        for (uint32_t id : owned_entity_ids) {
            entt::entity entity = host_ctx.resolve_entity(id);
            if (entity == entt::null || !reg->valid(entity)) {
                if (map) {
                    auto it = map->find(id);
                    if (it != map->end()) map->erase(it);
                }
                continue;
            }
            const auto* owner = reg->try_get<crumblt::ecs::UgcOwner>(entity);
            if (!owner) continue;
            if (owner->script_id != host_ctx.script_id) continue;
            if (owner->instance_generation != host_ctx.instance_generation) continue;
            reg->destroy(entity);
            if (map) {
                for (auto it = map->begin(); it != map->end(); ) {
                    if (it->second == entity) it = map->erase(it);
                    else ++it;
                }
            }
            ++removed;
        }
        owned_entity_ids.clear();
        return removed;
    }

size_t WasmSandbox::despawn_owned(crumblt::Registry& registry,
                                  std::unordered_map<uint32_t, entt::entity>& id_to_entity,
                                  const std::string& script_id,
                                  std::optional<uint64_t> generation) {
        if (script_id.empty()) return 0;
        std::vector<entt::entity> victims;
        for (auto [entity, owner] : registry.view<const crumblt::ecs::UgcOwner>().each()) {
            if (owner.script_id != script_id) continue;
            if (generation.has_value() && owner.instance_generation != *generation) continue;
            victims.push_back(entity);
        }
        size_t removed = 0;
        for (entt::entity entity : victims) {
            if (!registry.valid(entity)) continue;
            registry.destroy(entity);
            for (auto it = id_to_entity.begin(); it != id_to_entity.end(); ) {
                if (it->second == entity) it = id_to_entity.erase(it);
                else ++it;
            }
            ++removed;
        }
        return removed;
    }

void WasmSandbox::bind_gui(crumblt::gui::GuiRuntime* runtime, uint32_t owner_script) {
        gui_host_storage.reset();
        host_ctx.gui_runtime = runtime;
        host_ctx.gui_host = nullptr;
        if (runtime && owner_script != 0) {
            gui_host_storage = std::make_unique<crumblt::gui::GuiScriptHost>(
                runtime, owner_script, host_ctx.capabilities);
            host_ctx.gui_host = gui_host_storage.get();
        }
    }

void WasmSandbox::unbind_gui() {
        gui_host_storage.reset();
        host_ctx.gui_host = nullptr;
        host_ctx.gui_runtime = nullptr;
    }

size_t WasmSandbox::pump_gui(int64_t tick, double dt_seconds) {
        if (!host_ctx.gui_runtime || !host_ctx.gui_host) return 0;
        std::vector<crumblt::gui::GuiEvent> evs;
        host_ctx.gui_runtime->drain_events(evs);
        return pump_gui_events(tick, dt_seconds, evs);
    }

size_t WasmSandbox::pump_gui_events(int64_t tick, double dt_seconds,
                                    const std::vector<crumblt::gui::GuiEvent>& events) {
        if (!host_ctx.gui_runtime || !host_ctx.gui_host) return 0;
        host_ctx.gui_host->begin_tick(tick);
        host_ctx.gui_host->advance(dt_seconds);
        for (const auto& ev : events) host_ctx.gui_host->deliver_event(ev);
        return events.size();
    }

void WasmSandbox::cleanup() {
        unbind_gui();
        if (linker) { wasmtime_linker_delete(linker); linker = nullptr; }
        if (store) { wasmtime_store_delete(store); store = nullptr; context = nullptr; }
        if (engine) { wasm_engine_delete(engine); engine = nullptr; }
        host_ctx.connected_remotes.clear();
        pending_remote_invokes.clear();
        deferred_remote_calls.clear();
        guest_call_depth = 0;
        flushing_deferred_remote = false;
    }

void WasmSandbox::print_and_free_error(wasmtime_error_t* error, const char* context_name) {
        if (!error) return;
        wasm_name_t message{};
        wasmtime_error_message(error, &message);
        std::cout << "  -> [" << context_name << " Error]: "
                  << sanitize_wasm_message(message.data, message.size) << "\n";
        wasm_byte_vec_delete(&message);
        wasmtime_error_delete(error);
    }

void WasmSandbox::print_and_free_trap(wasm_trap_t* trap) {
        if (!trap) return;
        wasm_byte_vec_t trap_msg{};
        wasm_trap_message(trap, &trap_msg);
        std::cout << "  -> [Trap Message]: "
                  << sanitize_wasm_message(reinterpret_cast<const char*>(trap_msg.data), trap_msg.size) << "\n";
        wasm_byte_vec_delete(&trap_msg);
        wasm_trap_delete(trap);
    }

std::string WasmSandbox::format_error(wasmtime_error_t* error, const char* context_name) {
    if (!error) return std::string("-> [") + context_name + " Error]";
    wasm_name_t message{};
    wasmtime_error_message(error, &message);
    std::string out = std::string("-> [") + context_name + " Error]: " +
        sanitize_wasm_message(message.data, message.size);
    wasm_byte_vec_delete(&message);
    wasmtime_error_delete(error);
    return out;
}

std::string WasmSandbox::format_trap(wasm_trap_t* trap) {
    if (!trap) return "-> [Trap Message]";
    wasm_byte_vec_t trap_msg{};
    wasm_trap_message(trap, &trap_msg);
    std::string out = "-> [Trap Message]: " +
        sanitize_wasm_message(reinterpret_cast<const char*>(trap_msg.data), trap_msg.size);
    wasm_byte_vec_delete(&trap_msg);
    wasm_trap_delete(trap);
    return out;
}

std::vector<std::string> WasmSandbox::export_names() const {
    std::vector<std::string> names;
    if (!context) return names;
    // Wasmtime does not expose an instance export iterator in this C API version;
    // report the lifecycle exports we probe for.
    if (has_init) names.push_back("init");
    if (has_on_tick) names.push_back("on_tick");
    if (has_on_user_enter) names.push_back("on_user_enter");
    if (has_on_user_leave) names.push_back("on_user_leave");
    if (has_on_serialize) names.push_back("on_serialize");
    if (has_on_deserialize) names.push_back("on_deserialize");
    return names;
}

} // namespace crumblt::wasm
