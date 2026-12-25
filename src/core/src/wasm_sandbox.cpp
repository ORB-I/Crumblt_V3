#include "crumblt/core/wasm_sandbox.hpp"
#include "crumblt/core/io.hpp"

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
} // namespace

// Host context methods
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

static wasm_trap_t* capability_denied_trap(const char* capability) {
    std::string msg = std::string("capability denied: ") + capability;
    return wasmtime_trap_new(msg.c_str(), msg.size());
}

static wasm_trap_t* ownership_denied_trap(const char* operation, uint32_t entity_id, const std::string& script_id) {
    std::string msg = std::string("ownership denied: ") + operation + " entity " +
        std::to_string(entity_id) + " by script '" + script_id + "'";
    return wasmtime_trap_new(msg.c_str(), msg.size());
}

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

    if (!ctx->has_capability("set_transform")) {
        std::cerr << "[WASM Host ABI] Capability denied: set_transform\n";
        return capability_denied_trap("set_transform");
    }

    uint32_t entity_id = static_cast<uint32_t>(args[0].of.i32);
    float x = args[1].of.f32;
    float y = args[2].of.f32;
    float z = args[3].of.f32;
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) {
        return nullptr;
    }

    if (!ctx->set_entity_transform(entity_id, crumblt::math::Vec3(x, y, z))) {
        std::cerr << "[WASM Host ABI] Ownership denied: set_transform on entity " << entity_id
                  << " by script '" << ctx->script_id << "' (generation "
                  << ctx->instance_generation << ")\n";
        return ownership_denied_trap("set_transform", entity_id, ctx->script_id);
    }

    if (ctx->room) {
        for (auto& entity : ctx->room->entities) {
            if (entity.id == entity_id) {
                entity.transform.position = crumblt::math::Vec3(x, y, z);
                break;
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
    if (nresults < 1) {
        return nullptr;
    }
    results[0].kind = WASMTIME_I32;
    results[0].of.i32 = 0;

    if (nargs < 4) {
        return nullptr;
    }

    auto* ctx = static_cast<HostContext*>(env);
    if (!ctx || !ctx->registry || !ctx->id_to_entity) {
        return nullptr;
    }

    if (!ctx->has_capability("spawn_prop")) {
        std::cerr << "[WASM Host ABI] Capability denied: spawn_prop\n";
        return capability_denied_trap("spawn_prop");
    }

    int32_t prop_type = args[0].of.i32;
    float x = args[1].of.f32;
    float y = args[2].of.f32;
    float z = args[3].of.f32;
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) {
        return nullptr;
    }

    // Bound the number of props a single script instance can own so a buggy or
    // malicious module cannot exhaust entity IDs/memory before cleanup runs.
    const uint32_t owned_count = ctx->owned_entity_ids
        ? static_cast<uint32_t>(ctx->owned_entity_ids->size()) : 0u;
    if (ctx->spawn_limit > 0 && owned_count >= ctx->spawn_limit) {
        std::cerr << "[WASM Host ABI] spawn_prop limit reached (" << ctx->spawn_limit
                  << ") for script '" << ctx->script_id << "' generation "
                  << ctx->instance_generation << "; rejecting spawn\n";
        return nullptr;
    }

    uint32_t new_id = ctx->next_ugc_id ? *ctx->next_ugc_id : 500;
    if (new_id < 500) new_id = 500;
    while (ctx->id_to_entity->count(new_id) != 0 ||
           ctx->registry->valid(static_cast<entt::entity>(new_id))) {
        ++new_id;
    }
    if (ctx->next_ugc_id) {
        *ctx->next_ugc_id = new_id + 1;
    }

    // Use the logical ID as the EnTT entity handle so persistence and replication
    // keep the same entity ID across restarts and script reconnects.
    auto entity = ctx->registry->create(static_cast<entt::entity>(new_id));
    (*ctx->id_to_entity)[new_id] = entity;

    ctx->registry->emplace<crumblt::ecs::Transform>(
        entity,
        crumblt::math::Vec3(x, y, z),
        crumblt::math::Quat::identity(),
        crumblt::math::Vec3(0.8f, 0.8f, 0.8f)
    );

    std::string mesh_asset = "models/ugc_prop.obj";
    std::string mat_id = "materials/ugc_gold.mat";
    crumblt::math::Vec3 tint(0.95f, 0.85f, 0.2f);

    if (prop_type == 1) {
        mesh_asset = "models/ugc_cube.obj";
        tint = crumblt::math::Vec3(0.9f, 0.4f, 0.2f);
    } else if (prop_type == 2) {
        mesh_asset = "models/ugc_orb.obj";
        tint = crumblt::math::Vec3(0.2f, 0.75f, 0.95f);
    } else if (prop_type == 3) {
        mesh_asset = "models/ugc_pyramid.obj";
        tint = crumblt::math::Vec3(0.85f, 0.25f, 0.85f);
    }

    auto& mesh = ctx->registry->emplace<crumblt::ecs::Mesh>(entity, mesh_asset, mat_id);
    mesh.tint_color = tint;
    ctx->registry->emplace<crumblt::ecs::BoxCollider>(entity);

    // Tag the spawned entity with the owning script instance (script ID +
    // instance generation) so reload cleanup, persistence re-acquisition, and
    // ownership checks all operate on the same authoritative tag.
    ctx->registry->emplace<crumblt::ecs::UgcOwner>(
        entity, ctx->script_id, ctx->instance_generation, ctx->owner_entity_id
    );
    if (ctx->owned_entity_ids) {
        ctx->owned_entity_ids->push_back(new_id);
    }

    std::cout << "[WASM Host ABI] env.spawn_prop: Spawned UGC Prop Entity " << new_id
              << " (type " << prop_type << ", asset: " << mesh_asset << ") at ["
              << x << ", " << y << ", " << z << "] owner='" << ctx->script_id
              << "' generation=" << ctx->instance_generation << "\n";

    results[0].of.i32 = static_cast<int32_t>(new_id);
    return nullptr;
}

// Read-only identity API: get_local_user() -> entity_id of user in current callback
static wasm_trap_t* host_get_local_user(
    void* env,
    wasmtime_caller_t* caller,
    const wasmtime_val_t* args,
    size_t nargs,
    wasmtime_val_t* results,
    size_t nresults
) {
    (void)caller;
    (void)args;
    (void)nargs;
    if (nresults < 1) return nullptr;
    results[0].kind = WASMTIME_I32;
    results[0].of.i32 = 0;

    auto* ctx = static_cast<HostContext*>(env);
    if (!ctx) return nullptr;
    if (!ctx->has_capability("identity")) {
        std::cerr << "[WASM Host ABI] Capability denied: get_local_user (identity)\n";
        return capability_denied_trap("identity");
    }
    results[0].of.i32 = static_cast<int32_t>(ctx->local_user_entity_id);
    return nullptr;
}

// Read-only identity API: get_users() -> number of currently connected users
static wasm_trap_t* host_get_users(
    void* env,
    wasmtime_caller_t* caller,
    const wasmtime_val_t* args,
    size_t nargs,
    wasmtime_val_t* results,
    size_t nresults
) {
    (void)caller;
    (void)args;
    (void)nargs;
    if (nresults < 1) return nullptr;
    results[0].kind = WASMTIME_I32;
    results[0].of.i32 = 0;

    auto* ctx = static_cast<HostContext*>(env);
    if (!ctx) return nullptr;
    if (!ctx->has_capability("identity")) {
        std::cerr << "[WASM Host ABI] Capability denied: get_users (identity)\n";
        return capability_denied_trap("identity");
    }
    if (ctx->online_user_ids) {
        results[0].of.i32 = static_cast<int32_t>(ctx->online_user_ids->size());
    }
    return nullptr;
}

// Collect entity IDs owned by this script ID. With persist_across_reload,
// entities from earlier generations are included so a fresh instance can
// re-acquire them by tag instead of coordinates.
static std::vector<uint32_t> collect_owned_entity_ids(const HostContext& ctx) {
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

// Read-only ownership lookup: get_owned_count() -> number of owned entities.
static wasm_trap_t* host_get_owned_count(
    void* env,
    wasmtime_caller_t* caller,
    const wasmtime_val_t* args,
    size_t nargs,
    wasmtime_val_t* results,
    size_t nresults
) {
    (void)caller;
    (void)args;
    (void)nargs;
    if (nresults < 1) return nullptr;
    results[0].kind = WASMTIME_I32;
    results[0].of.i32 = 0;

    auto* ctx = static_cast<HostContext*>(env);
    if (!ctx) return nullptr;
    if (!ctx->has_capability("spawn_prop")) {
        std::cerr << "[WASM Host ABI] Capability denied: get_owned_count (spawn_prop)\n";
        return capability_denied_trap("spawn_prop");
    }
    results[0].of.i32 = static_cast<int32_t>(collect_owned_entity_ids(*ctx).size());
    return nullptr;
}

// Read-only ownership lookup: get_owned_entity(index) -> entity_id (0 if out of range).
static wasm_trap_t* host_get_owned_entity(
    void* env,
    wasmtime_caller_t* caller,
    const wasmtime_val_t* args,
    size_t nargs,
    wasmtime_val_t* results,
    size_t nresults
) {
    (void)caller;
    if (nresults < 1) return nullptr;
    results[0].kind = WASMTIME_I32;
    results[0].of.i32 = 0;

    auto* ctx = static_cast<HostContext*>(env);
    if (!ctx) return nullptr;
    if (!ctx->has_capability("spawn_prop")) {
        std::cerr << "[WASM Host ABI] Capability denied: get_owned_entity (spawn_prop)\n";
        return capability_denied_trap("spawn_prop");
    }
    if (nargs < 1) return nullptr;
    const int32_t index = args[0].of.i32;
    if (index < 0) return nullptr;
    auto ids = collect_owned_entity_ids(*ctx);
    if (static_cast<size_t>(index) < ids.size()) {
        results[0].of.i32 = static_cast<int32_t>(ids[static_cast<size_t>(index)]);
    }
    return nullptr;
}

static wasm_trap_t* host_get_entity_axis(
    void* env,
    const wasmtime_val_t* args,
    size_t nargs,
    wasmtime_val_t* results,
    size_t nresults,
    int axis,
    const char* cap
) {
    if (nresults < 1) return nullptr;
    results[0].kind = WASMTIME_F32;
    results[0].of.f32 = 0.0f;
    if (nargs < 1) return nullptr;

    auto* ctx = static_cast<HostContext*>(env);
    if (!ctx) return nullptr;
    if (!ctx->has_capability(cap)) {
        std::cerr << "[WASM Host ABI] Capability denied: " << cap << "\n";
        return capability_denied_trap(cap);
    }

    uint32_t entity_id = static_cast<uint32_t>(args[0].of.i32);
    if (auto* tf = ctx->find_transform(entity_id)) {
        if (axis == 0) results[0].of.f32 = tf->position.x;
        else if (axis == 1) results[0].of.f32 = tf->position.y;
        else results[0].of.f32 = tf->position.z;
    }
    return nullptr;
}

static wasm_trap_t* host_get_entity_x(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults) {
    return host_get_entity_axis(env, args, nargs, results, nresults, 0, "read_transform");
}
static wasm_trap_t* host_get_entity_y(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults) {
    return host_get_entity_axis(env, args, nargs, results, nresults, 1, "read_transform");
}
static wasm_trap_t* host_get_entity_z(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults) {
    return host_get_entity_axis(env, args, nargs, results, nresults, 2, "read_transform");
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
            host_set_transform,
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
            host_spawn_prop,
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
            error = wasmtime_linker_define_func(linker, "env", 3, "get_local_user", 14, ft, host_get_local_user, &host_ctx, nullptr);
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
            error = wasmtime_linker_define_func(linker, "env", 3, "get_users", 9, ft, host_get_users, &host_ctx, nullptr);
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
            error = wasmtime_linker_define_func(linker, "env", 3, "get_owned_count", 15, ft, host_get_owned_count, &host_ctx, nullptr);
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
            error = wasmtime_linker_define_func(linker, "env", 3, "get_owned_entity", 16, ft, host_get_owned_entity, &host_ctx, nullptr);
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
            wasmtime_func_callback_t callbacks[3] = { host_get_entity_x, host_get_entity_y, host_get_entity_z };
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
            print_and_free_error(error, "wasmtime_linker_instantiate");
            return false;
        }
        if (trap) {
            std::cout << "[WASM Sandbox] [" << sanitize_wasm_message(module_name.data(), module_name.size())
                      << "] Instantiation trapped (Host Sandbox Protection):\n";
            print_and_free_trap(trap);
            return false;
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

        std::vector<wasmtime_val_t> results(num_results > 0 ? num_results : 1);
        wasm_trap_t* trap = nullptr;
        wasmtime_error_t* error = wasmtime_func_call(
            context,
            &fn,
            args,
            nargs,
            num_results > 0 ? results.data() : nullptr,
            num_results,
            &trap
        );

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

void WasmSandbox::cleanup() {
        if (linker) { wasmtime_linker_delete(linker); linker = nullptr; }
        if (store) { wasmtime_store_delete(store); store = nullptr; context = nullptr; }
        if (engine) { wasm_engine_delete(engine); engine = nullptr; }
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
    return names;
}

} // namespace crumblt::wasm
