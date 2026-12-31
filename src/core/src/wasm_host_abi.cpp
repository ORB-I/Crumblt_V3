#include "crumblt/core/wasm_host_abi.hpp"
#include "crumblt/core/capabilities.hpp"
#include "crumblt/core/json.hpp"
#include "crumblt/core/physics.hpp"
#include "crumblt/core/remotes.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
namespace crumblt::wasm::host_abi {
using crumblt::wasm::HostContext;
static wasm_trap_t* capability_denied_trap(HostContext* ctx, const char* capability) {
    // Log the first denial of each capability per script instance; repeated
    // denials still trap so a loop cannot silently keep calling.
    if (!ctx || ctx->note_capability_denial(capability)) {
        std::cerr << "[WASM Host ABI] Capability denied: " << capability;
        if (ctx && !ctx->script_id.empty()) std::cerr << " (script '" << ctx->script_id << "')";
        std::cerr << "\n";
    }
    std::string msg = std::string("ERR_CAPABILITY capability denied: ") + capability;
    return wasmtime_trap_new(msg.c_str(), msg.size());
}

static wasm_trap_t* ownership_denied_trap(const char* operation, uint32_t entity_id, const std::string& script_id) {
    std::string msg = std::string("ownership denied: ") + operation + " entity " +
        std::to_string(entity_id) + " by script '" + script_id + "'";
    return wasmtime_trap_new(msg.c_str(), msg.size());
}

// C++ Host ABI function: set_transform(entity_id, x, y, z)
wasm_trap_t* host_set_transform(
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
        return capability_denied_trap(ctx, "set_transform");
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
wasm_trap_t* host_spawn_prop(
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
        return capability_denied_trap(ctx, "spawn_prop");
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
wasm_trap_t* host_get_local_user(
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
        return capability_denied_trap(ctx, "identity");
    }
    results[0].of.i32 = static_cast<int32_t>(ctx->local_user_entity_id);
    return nullptr;
}

// Read-only identity API: get_users() -> number of currently connected users
wasm_trap_t* host_get_users(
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
        return capability_denied_trap(ctx, "identity");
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
wasm_trap_t* host_get_owned_count(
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
        return capability_denied_trap(ctx, "spawn_prop");
    }
    results[0].of.i32 = static_cast<int32_t>(collect_owned_entity_ids(*ctx).size());
    return nullptr;
}

// Read-only ownership lookup: get_owned_entity(index) -> entity_id (0 if out of range).
wasm_trap_t* host_get_owned_entity(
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
        return capability_denied_trap(ctx, "spawn_prop");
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

wasm_trap_t* host_get_entity_axis(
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
        return capability_denied_trap(ctx, cap);
    }

    uint32_t entity_id = static_cast<uint32_t>(args[0].of.i32);
    if (auto* tf = ctx->find_transform(entity_id)) {
        if (axis == 0) results[0].of.f32 = tf->position.x;
        else if (axis == 1) results[0].of.f32 = tf->position.y;
        else results[0].of.f32 = tf->position.z;
    }
    return nullptr;
}

wasm_trap_t* host_get_entity_x(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults) {
    return host_get_entity_axis(env, args, nargs, results, nresults, 0, "read_transform");
}
wasm_trap_t* host_get_entity_y(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults) {
    return host_get_entity_axis(env, args, nargs, results, nresults, 1, "read_transform");
}
wasm_trap_t* host_get_entity_z(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults) {
    return host_get_entity_axis(env, args, nargs, results, nresults, 2, "read_transform");
}

// Scripting API v2 WASM parity (section 7): read a guest memory slice bounded
// by a small cap so a hostile module cannot blow up host memory.
static bool read_guest_bytes(wasmtime_caller_t* caller, uint32_t ptr, uint32_t len, std::string& out) {
    out.clear();
    if (len == 0) return true;
    if (len > 65536 || !caller) return false;
    wasmtime_extern_t item;
    if (!wasmtime_caller_export_get(caller, "memory", 6, &item) || item.kind != WASMTIME_EXTERN_MEMORY) {
        return false;
    }
    wasmtime_context_t* context = wasmtime_caller_context(caller);
    uint8_t* data = wasmtime_memory_data(context, &item.of.memory);
    const size_t size = wasmtime_memory_data_size(context, &item.of.memory);
    if (!data || static_cast<uint64_t>(ptr) + static_cast<uint64_t>(len) > size) return false;
    out.assign(reinterpret_cast<const char*>(data + ptr), len);
    return true;
}

// env.call_script(target_id: i32, fn_ptr: i32, fn_len: i32, args_ptr: i32, args_len: i32) -> i32
// fn name + JSON-encoded argument live in guest memory; 1 = invoked, 0 = denied/failed.
wasm_trap_t* host_call_script(
    void* env,
    wasmtime_caller_t* caller,
    const wasmtime_val_t* args,
    size_t nargs,
    wasmtime_val_t* results,
    size_t nresults
) {
    if (nresults < 1) return nullptr;
    results[0].kind = WASMTIME_I32;
    results[0].of.i32 = 0;
    auto* ctx = static_cast<HostContext*>(env);
    if (!ctx) return nullptr;
    if (!ctx->has_capability("call_scripts")) {
        return capability_denied_trap(ctx, "call_scripts");
    }
    if (!ctx->call_script_host || nargs < 5) return nullptr;
    const uint32_t target_id = static_cast<uint32_t>(args[0].of.i32);
    const uint32_t fn_ptr = static_cast<uint32_t>(args[1].of.i32);
    const uint32_t fn_len = static_cast<uint32_t>(args[2].of.i32);
    const uint32_t args_ptr = static_cast<uint32_t>(args[3].of.i32);
    const uint32_t args_len = static_cast<uint32_t>(args[4].of.i32);
    std::string fn_name;
    std::string args_json;
    if (!read_guest_bytes(caller, fn_ptr, fn_len, fn_name)) return nullptr;
    if (!read_guest_bytes(caller, args_ptr, args_len, args_json)) return nullptr;
    if (fn_name.empty() || fn_name.size() > 128) return nullptr;
    if (args_json.empty()) args_json = "null";
    results[0].of.i32 = ctx->call_script_host(target_id, fn_name, args_json) ? 1 : 0;
    return nullptr;
}

// env.require(target_id: i32) -> i32 (1 = permitted and loaded/registered)
wasm_trap_t* host_require(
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
    if (!ctx->has_capability("call_scripts")) {
        return capability_denied_trap(ctx, "call_scripts");
    }
    if (!ctx->require_script_host || nargs < 1) return nullptr;
    const uint32_t target_id = static_cast<uint32_t>(args[0].of.i32);
    results[0].of.i32 = ctx->require_script_host(target_id) ? 1 : 0;
    return nullptr;
}

// env.log(level: i32, ptr: i32, len: i32): structured script log line.
// level: 0=debug, 1=info, 2=warn, 3=error. Message bytes are read from guest
// memory, sanitized, rate-limited and emitted through HostContext::emit_log.
wasm_trap_t* host_log(
    void* env,
    wasmtime_caller_t* caller,
    const wasmtime_val_t* args,
    size_t nargs,
    wasmtime_val_t* results,
    size_t nresults
) {
    (void)results;
    (void)nresults;
    auto* ctx = static_cast<HostContext*>(env);
    if (!ctx) return nullptr;
    if (!ctx->has_capability("log")) {
        return capability_denied_trap(ctx, "log");
    }
    if (nargs < 3) return nullptr;
    const int32_t raw_level = args[0].of.i32;
    const uint32_t ptr = static_cast<uint32_t>(args[1].of.i32);
    uint32_t len = static_cast<uint32_t>(args[2].of.i32);
    if (len > 4096) len = 4096;
    std::string msg;
    if (!read_guest_bytes(caller, ptr, len, msg)) return nullptr;
    const int level = raw_level < 0 ? 1 : (raw_level > 3 ? 3 : static_cast<int>(raw_level));
    ctx->emit_log(level, msg);
    return nullptr;
}

// env.api_version() -> i32: host scripting ABI version (currently 2).
wasm_trap_t* host_api_version(
    void* env,
    wasmtime_caller_t* caller,
    const wasmtime_val_t* args,
    size_t nargs,
    wasmtime_val_t* results,
    size_t nresults
) {
    (void)env;
    (void)caller;
    (void)args;
    (void)nargs;
    if (nresults < 1) return nullptr;
    results[0].kind = WASMTIME_I32;
    results[0].of.i32 = static_cast<int32_t>(crumblt::capabilities::kScriptAbiVersion);
    return nullptr;
}

// --- M1 runtime parity -------------------------------------------------------

static bool guest_memory(wasmtime_caller_t* caller, uint8_t*& data, size_t& size) {
    data = nullptr;
    size = 0;
    if (!caller) return false;
    wasmtime_extern_t item;
    if (!wasmtime_caller_export_get(caller, "memory", 6, &item) || item.kind != WASMTIME_EXTERN_MEMORY) {
        return false;
    }
    wasmtime_context_t* context = wasmtime_caller_context(caller);
    data = wasmtime_memory_data(context, &item.of.memory);
    size = wasmtime_memory_data_size(context, &item.of.memory);
    return data != nullptr;
}

static bool guest_range(wasmtime_caller_t* caller, uint32_t ptr, uint32_t len, uint8_t*& out) {
    uint8_t* data = nullptr;
    size_t size = 0;
    if (!guest_memory(caller, data, size)) return false;
    if (static_cast<uint64_t>(ptr) + static_cast<uint64_t>(len) > size) return false;
    out = data + ptr;
    return true;
}

static bool read_guest_f32(wasmtime_caller_t* caller, uint32_t ptr, float out[3]) {
    uint8_t* p = nullptr;
    if (!guest_range(caller, ptr, 12, p)) return false;
    std::memcpy(out, p, 12);
    return true;
}

// env.clock_ms() -> i64. Elapsed room seconds * 1000, from the host's
// injectable/deterministic script clock.
wasm_trap_t* host_clock_ms(void* env, wasmtime_caller_t*, const wasmtime_val_t*, size_t, wasmtime_val_t* results, size_t nresults) {
    if (nresults < 1) return nullptr;
    results[0].kind = WASMTIME_I64;
    const auto* ctx = static_cast<const HostContext*>(env);
    const double sec = ctx ? ctx->clock_seconds : 0.0;
    const double ms = std::isfinite(sec) ? std::max(0.0, sec) * 1000.0 : 0.0;
    results[0].of.i64 = static_cast<int64_t>(std::llround(std::min(ms, 9.0e15)));
    return nullptr;
}

// env.clock_seconds() -> f64. Elapsed room seconds (same clock as Luau's
// time()/tick()/os.clock()).
wasm_trap_t* host_clock_seconds(void* env, wasmtime_caller_t*, const wasmtime_val_t*, size_t, wasmtime_val_t* results, size_t nresults) {
    if (nresults < 1) return nullptr;
    results[0].kind = WASMTIME_F64;
    const auto* ctx = static_cast<const HostContext*>(env);
    double sec = ctx ? ctx->clock_seconds : 0.0;
    if (!std::isfinite(sec) || sec < 0.0) sec = 0.0;
    results[0].of.f64 = sec;
    return nullptr;
}

static bool json_depth_ok(const crumblt::json::Value& v, int depth, int max_depth) {
    if (depth > max_depth) return false;
    if (v.is_array()) {
        for (const auto& item : v.as_array()) {
            if (!json_depth_ok(item, depth + 1, max_depth)) return false;
        }
    } else if (v.is_object()) {
        for (const auto& kv : v.as_object()) {
            if (!json_depth_ok(kv.second, depth + 1, max_depth)) return false;
        }
    }
    return true;
}

// Shared implementation of env.json_encode / env.json_decode. WASM guests
// pass JSON text; the host validates it strictly (64 KiB, depth 32, finite
// numbers enforced by the JSON parser), then writes compact canonical JSON.
// Returns the required byte count (>=0) and copies min(required, out_cap)
// bytes to out_ptr when provided, or -1 when the input is invalid/too large.
static wasm_trap_t* json_canonicalise(wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults) {
    if (nresults < 1) return nullptr;
    results[0].kind = WASMTIME_I32;
    results[0].of.i32 = -1;
    if (nargs < 4) return nullptr;
    const uint32_t ptr = static_cast<uint32_t>(args[0].of.i32);
    const uint32_t len = static_cast<uint32_t>(args[1].of.i32);
    const uint32_t out_ptr = static_cast<uint32_t>(args[2].of.i32);
    const uint32_t out_cap = static_cast<uint32_t>(args[3].of.i32);
    if (len > 65536 || out_cap > 65536) return nullptr;
    uint8_t* in = nullptr;
    if (!guest_range(caller, ptr, len, in)) return nullptr;
    const std::string text(reinterpret_cast<const char*>(in), len);
    crumblt::json::Value value;
    std::string error;
    if (!crumblt::json::Value::parse(text, value, error)) return nullptr;
    if (!json_depth_ok(value, 0, 32)) return nullptr;
    const std::string compact = value.dump(0);
    if (compact.size() > 65536) return nullptr;
    if (out_ptr != 0 && out_cap > 0) {
        const uint32_t n = static_cast<uint32_t>(std::min<size_t>(compact.size(), out_cap));
        uint8_t* out = nullptr;
        if (!guest_range(caller, out_ptr, n, out)) return nullptr;
        if (n > 0) std::memcpy(out, compact.data(), n);
    }
    results[0].of.i32 = static_cast<int32_t>(compact.size());
    return nullptr;
}

wasm_trap_t* host_json_encode(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults) {
    (void)env;
    return json_canonicalise(caller, args, nargs, results, nresults);
}

wasm_trap_t* host_json_decode(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults) {
    (void)env;
    return json_canonicalise(caller, args, nargs, results, nresults);
}

// env.raycast(origin_ptr, direction_ptr, max_distance: f32, ignore_entity: i32, out_ptr) -> i32
// origin/direction are 3 x f32 in guest memory. out_ptr receives 32 bytes:
// pos.x, pos.y, pos.z, normal.x, normal.y, normal.z, distance (7 x f32), then
// the hit entity id as i32 at offset 28. Returns 1 on hit, 0 on miss/invalid.
wasm_trap_t* host_raycast(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults) {
    if (nresults < 1) return nullptr;
    results[0].kind = WASMTIME_I32;
    results[0].of.i32 = 0;
    auto* ctx = static_cast<HostContext*>(env);
    if (!ctx) return nullptr;
    if (!ctx->has_capability("raycast")) return capability_denied_trap(ctx, "raycast");
    if (nargs < 5) return nullptr;
    const uint32_t origin_ptr = static_cast<uint32_t>(args[0].of.i32);
    const uint32_t dir_ptr = static_cast<uint32_t>(args[1].of.i32);
    float max_distance = args[2].of.f32;
    const int32_t ignore_entity = args[3].of.i32;
    const uint32_t out_ptr = static_cast<uint32_t>(args[4].of.i32);
    float o[3], d[3];
    if (!read_guest_f32(caller, origin_ptr, o) || !read_guest_f32(caller, dir_ptr, d)) return nullptr;
    if (!std::isfinite(max_distance)) max_distance = 1000.0f;
    if (!ctx->physics_world) return nullptr;
    if (ctx->registry) ctx->physics_world->sync(*ctx->registry);
    std::vector<entt::entity> ignore;
    if (ignore_entity > 0) ignore.push_back(static_cast<entt::entity>(ignore_entity));
    const auto hit = ctx->physics_world->raycast(
        crumblt::math::Vec3(o[0], o[1], o[2]),
        crumblt::math::Vec3(d[0], d[1], d[2]),
        max_distance, ignore);
    if (!hit) return nullptr;
    uint8_t* out = nullptr;
    if (!guest_range(caller, out_ptr, 32, out)) return nullptr;
    const float packed[7] = {
        hit->position.x, hit->position.y, hit->position.z,
        hit->normal.x, hit->normal.y, hit->normal.z,
        hit->distance
    };
    std::memcpy(out, packed, 28);
    const int32_t eid = static_cast<int32_t>(static_cast<uint32_t>(hit->entity));
    std::memcpy(out + 28, &eid, 4);
    results[0].of.i32 = 1;
    return nullptr;
}


// --- M2 remotes --------------------------------------------------------------

static wasm_trap_t* remote_error_trap(const std::string& message) {
    return wasmtime_trap_new(message.data(), message.size());
}

static bool read_remote_name_arg(wasmtime_caller_t* caller, uint32_t ptr, uint32_t len,
                                 std::string& out, wasm_trap_t*& trap) {
    trap = nullptr;
    if (len == 0 || len > 128) {
        trap = remote_error_trap("ERR_INVALID_ARG remote name must be 1..128 bytes");
        return false;
    }
    if (!read_guest_bytes(caller, ptr, len, out)) {
        trap = remote_error_trap("ERR_INVALID_ARG remote name pointer out of bounds");
        return false;
    }
    for (unsigned char c : out) {
        if (c < 0x20 || c == 0x7f) {
            trap = remote_error_trap("ERR_INVALID_ARG remote name contains control characters");
            return false;
        }
    }
    return true;
}

static bool read_remote_payload_arg(wasmtime_caller_t* caller, uint32_t ptr, uint32_t len,
                                    std::string& out, wasm_trap_t*& trap) {
    trap = nullptr;
    out = "null";
    if (len == 0) return true;
    if (len > 65536) {
        trap = remote_error_trap("ERR_SERIALIZE payload exceeds hard byte cap");
        return false;
    }
    if (!read_guest_bytes(caller, ptr, len, out)) {
        trap = remote_error_trap("ERR_SERIALIZE payload pointer out of bounds");
        return false;
    }
    if (out.empty()) out = "null";
    return true;
}

static uint32_t wasm_logical_entity_id(HostContext* ctx, entt::entity e) {
    if (ctx && ctx->id_to_entity) {
        for (const auto& kv : *ctx->id_to_entity) {
            if (kv.second == e) return kv.first;
        }
    }
    return static_cast<uint32_t>(e);
}

struct WasmRemoteInfo {
    uint32_t id{0};
    std::string name;
    std::string cls;
    crumblt::remotes::RemoteKind kind{crumblt::remotes::RemoteKind::Event};
};

static bool wasm_remote_info(HostContext* ctx, uint32_t handle, WasmRemoteInfo& out) {
    if (!ctx || !ctx->registry || handle == 0) return false;
    const entt::entity e = ctx->resolve_entity(handle);
    if (e == entt::null) return false;
    const auto* tag = ctx->registry->try_get<crumblt::ecs::ClassTag>(e);
    if (!tag) return false;
    if (tag->name == "RemoteEvent") out.kind = crumblt::remotes::RemoteKind::Event;
    else if (tag->name == "RemoteFunction") out.kind = crumblt::remotes::RemoteKind::Function;
    else return false;
    const auto* nm = ctx->registry->try_get<crumblt::ecs::Name>(e);
    if (!nm || nm->value.empty()) return false;
    out.cls = tag->name;
    out.name = nm->value;
    out.id = handle;
    return true;
}

// Find an existing remote entity under ReplicatedStorage by name. Sets
// kind_conflict when the name exists with the other remote class.
static bool wasm_find_remote(HostContext* ctx, const std::string& name, const std::string& want_cls,
                             uint32_t& out_id, bool& kind_conflict) {
    out_id = 0;
    kind_conflict = false;
    if (!ctx || !ctx->registry) return false;
    std::vector<std::pair<uint32_t, std::string>> hits;
    for (auto [e, tag] : ctx->registry->view<const crumblt::ecs::ClassTag>().each()) {
        if (tag.name != "RemoteEvent" && tag.name != "RemoteFunction") continue;
        const auto* nm = ctx->registry->try_get<crumblt::ecs::Name>(e);
        if (!nm || nm->value != name) continue;
        const auto* pl = ctx->registry->try_get<crumblt::ecs::Placement>(e);
        if (!pl || crumblt::ecs::canonical_service_name(pl->service) != "ReplicatedStorage") continue;
        hits.emplace_back(wasm_logical_entity_id(ctx, e), tag.name);
    }
    std::sort(hits.begin(), hits.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& hit : hits) {
        if (hit.second == want_cls) {
            out_id = hit.first;
            return true;
        }
        kind_conflict = true;
    }
    return false;
}

static wasm_trap_t* prepare_remote_handle(HostContext* ctx, uint32_t handle, const char* want_cls,
                                          WasmRemoteInfo& info) {
    if (!ctx || ctx->connected_remotes.count(handle) == 0) {
        return remote_error_trap("ERR_OWNERSHIP remote handle is not connected");
    }
    if (!wasm_remote_info(ctx, handle, info)) {
        return remote_error_trap("ERR_INVALID_ARG remote handle no longer exists");
    }
    if (info.cls != want_cls) {
        return remote_error_trap(std::string("ERR_INVALID_ARG operation requires a ") + want_cls);
    }
    return nullptr;
}

// env.connect(name_ptr: i32, name_len: i32, kind: i32) -> handle i32
// kind 0 = RemoteEvent, 1 = RemoteFunction. Server creates the entity under
// ReplicatedStorage if absent; clients must already have it replicated.
wasm_trap_t* host_remote_connect(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                                 size_t nargs, wasmtime_val_t* results, size_t nresults) {
    if (nresults >= 1) {
        results[0].kind = WASMTIME_I32;
        results[0].of.i32 = 0;
    }
    auto* ctx = static_cast<HostContext*>(env);
    if (!ctx) return nullptr;
    if (!ctx->has_capability("remotes")) return capability_denied_trap(ctx, "remotes");
    if (!ctx->remote_runtime) return remote_error_trap("ERR_NOT_CONNECTED no remote transport");
    if (nargs < 3) return remote_error_trap("ERR_INVALID_ARG connect expects (name_ptr, name_len, kind)");
    const uint32_t nptr = static_cast<uint32_t>(args[0].of.i32);
    const uint32_t nlen = static_cast<uint32_t>(args[1].of.i32);
    const int32_t kind_arg = args[2].of.i32;
    std::string name;
    wasm_trap_t* trap = nullptr;
    if (!read_remote_name_arg(caller, nptr, nlen, name, trap)) return trap;
    if (kind_arg != 0 && kind_arg != 1) {
        return remote_error_trap("ERR_INVALID_ARG connect kind must be 0 (event) or 1 (function)");
    }
    const std::string cls = kind_arg == 1 ? "RemoteFunction" : "RemoteEvent";
    const crumblt::remotes::RemoteKind kind = kind_arg == 1
        ? crumblt::remotes::RemoteKind::Function : crumblt::remotes::RemoteKind::Event;
    const bool is_server = ctx->remote_runtime->side() == crumblt::remotes::RemoteSide::Server;

    uint32_t id = 0;
    bool conflict = false;
    const bool exists = wasm_find_remote(ctx, name, cls, id, conflict);
    if (conflict) {
        return remote_error_trap("ERR_INVALID_ARG remote name already exists with a different kind");
    }
    if (!exists) {
        if (!is_server) return remote_error_trap("ERR_OWNERSHIP client cannot create remote entities");
        if (!ctx->registry || !ctx->id_to_entity) return remote_error_trap("ERR_NOT_CONNECTED no host registry");
        const uint32_t owned_count = ctx->owned_entity_ids
            ? static_cast<uint32_t>(ctx->owned_entity_ids->size()) : 0u;
        if (ctx->spawn_limit > 0 && owned_count >= ctx->spawn_limit) {
            return remote_error_trap("ERR_LIMIT_RATE spawn limit reached");
        }
        uint32_t new_id = ctx->next_ugc_id ? *ctx->next_ugc_id : 500;
        if (new_id < 500) new_id = 500;
        while (ctx->id_to_entity->count(new_id) != 0 ||
               ctx->registry->valid(static_cast<entt::entity>(new_id))) {
            ++new_id;
        }
        if (ctx->next_ugc_id) *ctx->next_ugc_id = new_id + 1;
        const auto entity = ctx->registry->create(static_cast<entt::entity>(new_id));
        (*ctx->id_to_entity)[new_id] = entity;
        ctx->registry->emplace<crumblt::ecs::Name>(entity, name);
        ctx->registry->emplace<crumblt::ecs::Placement>(entity, crumblt::ecs::Placement{0, false, "ReplicatedStorage"});
        ctx->registry->emplace<crumblt::ecs::UgcOwner>(entity, ctx->script_id, ctx->instance_generation, ctx->owner_entity_id);
        ctx->registry->emplace<crumblt::ecs::ClassTag>(entity, cls);
        if (ctx->owned_entity_ids) ctx->owned_entity_ids->push_back(new_id);
        id = new_id;
    }
    ctx->remote_runtime->register_remote(id, name, kind);
    ctx->connected_remotes.insert(id);
    if (nresults >= 1) results[0].of.i32 = static_cast<int32_t>(id);
    return nullptr;
}

// env.disconnect(handle: i32) -> i32 (1 when a connected handle was removed)
wasm_trap_t* host_remote_disconnect(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                                    size_t nargs, wasmtime_val_t* results, size_t nresults) {
    (void)caller;
    if (nresults >= 1) {
        results[0].kind = WASMTIME_I32;
        results[0].of.i32 = 0;
    }
    auto* ctx = static_cast<HostContext*>(env);
    if (!ctx) return nullptr;
    if (!ctx->has_capability("remotes")) return capability_denied_trap(ctx, "remotes");
    if (nargs < 1) return nullptr;
    const uint32_t handle = static_cast<uint32_t>(args[0].of.i32);
    if (nresults >= 1 && ctx->connected_remotes.erase(handle) != 0) results[0].of.i32 = 1;
    return nullptr;
}

// env.fire(handle, payload_ptr, payload_len, target_kind, target_id, center_ptr, radius f32, reliable i32) -> i32
// target_kind: 0 = server (client-only), 1 = all clients, 2 = one client
// (target_id), 3 = clients in radius (center_ptr = 3 x f32, server-only).
wasm_trap_t* host_remote_fire(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                              size_t nargs, wasmtime_val_t* results, size_t nresults) {
    if (nresults >= 1) {
        results[0].kind = WASMTIME_I32;
        results[0].of.i32 = 0;
    }
    auto* ctx = static_cast<HostContext*>(env);
    if (!ctx) return nullptr;
    if (!ctx->has_capability("remotes")) return capability_denied_trap(ctx, "remotes");
    if (!ctx->remote_runtime) return remote_error_trap("ERR_NOT_CONNECTED no remote transport");
    if (nargs < 8) return remote_error_trap("ERR_INVALID_ARG fire expects 8 arguments");
    const uint32_t handle = static_cast<uint32_t>(args[0].of.i32);
    const uint32_t pptr = static_cast<uint32_t>(args[1].of.i32);
    const uint32_t plen = static_cast<uint32_t>(args[2].of.i32);
    const int32_t target_kind = args[3].of.i32;
    const int32_t target_id = args[4].of.i32;
    const uint32_t center_ptr = static_cast<uint32_t>(args[5].of.i32);
    const float radius = args[6].of.f32;
    const bool reliable = args[7].of.i32 != 0;

    WasmRemoteInfo info;
    if (auto* trap = prepare_remote_handle(ctx, handle, "RemoteEvent", info)) return trap;
    std::string payload;
    wasm_trap_t* trap = nullptr;
    if (!read_remote_payload_arg(caller, pptr, plen, payload, trap)) return trap;

    auto* rt = ctx->remote_runtime;
    const bool is_server = rt->side() == crumblt::remotes::RemoteSide::Server;
    std::string err;
    bool ok = false;
    if (target_kind == 0) {
        if (is_server) return remote_error_trap("ERR_OWNERSHIP target server is client-only");
        ok = rt->client_fire_server(info.name, crumblt::remotes::RemoteKind::Event, payload, reliable, err);
    } else if (target_kind == 1) {
        if (!is_server) return remote_error_trap("ERR_OWNERSHIP FireAllClients is server-only");
        ok = rt->server_fire_all(info.name, payload, reliable, err);
    } else if (target_kind == 2) {
        if (!is_server) return remote_error_trap("ERR_OWNERSHIP FireClient is server-only");
        if (target_id <= 0) return remote_error_trap("ERR_INVALID_ARG invalid target player");
        ok = rt->server_fire_clients(static_cast<uint32_t>(target_id), info.name, payload, reliable, err);
    } else if (target_kind == 3) {
        if (!is_server) return remote_error_trap("ERR_OWNERSHIP FireClientsInRadius is server-only");
        float c[3] = {0.0f, 0.0f, 0.0f};
        if (!read_guest_f32(caller, center_ptr, c) ||
            !std::isfinite(c[0]) || !std::isfinite(c[1]) || !std::isfinite(c[2])) {
            return remote_error_trap("ERR_INVALID_ARG invalid radius center");
        }
        if (!std::isfinite(radius) || radius <= 0.0f) {
            return remote_error_trap("ERR_INVALID_ARG radius must be a finite positive number");
        }
        ok = rt->server_fire_radius(crumblt::math::Vec3(c[0], c[1], c[2]), radius,
                                    info.name, payload, reliable, err);
    } else {
        return remote_error_trap("ERR_INVALID_ARG unknown fire target kind");
    }
    if (!ok) return remote_error_trap(err.empty() ? "ERR_SCRIPT remote fire failed" : err);
    if (nresults >= 1) results[0].of.i32 = 1;
    return nullptr;
}

static wasm_trap_t* remote_invoke_dispatch(HostContext* ctx, wasmtime_caller_t* caller,
                                           uint32_t handle, uint32_t pptr, uint32_t plen,
                                           int32_t target_id, int mode,
                                           wasmtime_val_t* results, size_t nresults) {
    if (nresults >= 1) {
        results[0].kind = WASMTIME_I32;
        results[0].of.i32 = 0;
    }
    auto* rt = ctx->remote_runtime;
    WasmRemoteInfo info;
    if (auto* trap = prepare_remote_handle(ctx, handle, "RemoteFunction", info)) return trap;
    std::string payload;
    wasm_trap_t* trap = nullptr;
    if (!read_remote_payload_arg(caller, pptr, plen, payload, trap)) return trap;
    const bool is_server = rt->side() == crumblt::remotes::RemoteSide::Server;
    bool to_server = false;
    if (mode == 1) {
        if (is_server) return remote_error_trap("ERR_OWNERSHIP invoke_server is client-only");
        to_server = true;
    } else if (mode == 2) {
        if (!is_server) return remote_error_trap("ERR_OWNERSHIP invoke_client is server-only");
        to_server = false;
    } else {
        to_server = !is_server;
    }
    std::string err;
    uint32_t cid = 0;
    if (to_server) {
        cid = rt->client_invoke_server(info.name, crumblt::remotes::RemoteKind::Function, payload, err);
    } else {
        if (target_id <= 0) return remote_error_trap("ERR_INVALID_ARG invalid target player");
        cid = rt->server_invoke_client(static_cast<uint32_t>(target_id), info.name, payload, err);
    }
    if (cid == 0) return remote_error_trap(err.empty() ? "ERR_SCRIPT remote invoke failed" : err);
    if (ctx->pending_remote_invokes) ctx->pending_remote_invokes->insert(cid);
    if (nresults >= 1) results[0].of.i32 = static_cast<int32_t>(cid);
    return nullptr;
}

// env.invoke(handle, payload_ptr, payload_len, target_id) -> cid i32
// Side-aware: clients invoke the server (target_id ignored); servers invoke
// the client identified by target_id.
wasm_trap_t* host_remote_invoke(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                                size_t nargs, wasmtime_val_t* results, size_t nresults) {
    auto* ctx = static_cast<HostContext*>(env);
    if (!ctx) return nullptr;
    if (!ctx->has_capability("remotes")) return capability_denied_trap(ctx, "remotes");
    if (!ctx->remote_runtime) return remote_error_trap("ERR_NOT_CONNECTED no remote transport");
    if (nargs < 4) return remote_error_trap("ERR_INVALID_ARG invoke expects 4 arguments");
    return remote_invoke_dispatch(ctx, caller,
        static_cast<uint32_t>(args[0].of.i32),
        static_cast<uint32_t>(args[1].of.i32),
        static_cast<uint32_t>(args[2].of.i32),
        args[3].of.i32, 0, results, nresults);
}

wasm_trap_t* host_remote_invoke_server(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                                       size_t nargs, wasmtime_val_t* results, size_t nresults) {
    auto* ctx = static_cast<HostContext*>(env);
    if (!ctx) return nullptr;
    if (!ctx->has_capability("remotes")) return capability_denied_trap(ctx, "remotes");
    if (!ctx->remote_runtime) return remote_error_trap("ERR_NOT_CONNECTED no remote transport");
    if (nargs < 3) return remote_error_trap("ERR_INVALID_ARG invoke_server expects 3 arguments");
    return remote_invoke_dispatch(ctx, caller,
        static_cast<uint32_t>(args[0].of.i32),
        static_cast<uint32_t>(args[1].of.i32),
        static_cast<uint32_t>(args[2].of.i32),
        0, 1, results, nresults);
}

wasm_trap_t* host_remote_invoke_client(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                                       size_t nargs, wasmtime_val_t* results, size_t nresults) {
    auto* ctx = static_cast<HostContext*>(env);
    if (!ctx) return nullptr;
    if (!ctx->has_capability("remotes")) return capability_denied_trap(ctx, "remotes");
    if (!ctx->remote_runtime) return remote_error_trap("ERR_NOT_CONNECTED no remote transport");
    if (nargs < 4) return remote_error_trap("ERR_INVALID_ARG invoke_client expects 4 arguments");
    return remote_invoke_dispatch(ctx, caller,
        static_cast<uint32_t>(args[0].of.i32),
        static_cast<uint32_t>(args[1].of.i32),
        static_cast<uint32_t>(args[2].of.i32),
        args[3].of.i32, 2, results, nresults);
}

} // namespace crumblt::wasm::host_abi
