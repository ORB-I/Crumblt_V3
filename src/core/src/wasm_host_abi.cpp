#include "crumblt/core/wasm_host_abi.hpp"
#include "crumblt/core/avatar_animation.hpp"
#include "crumblt/core/capabilities.hpp"
#include "crumblt/core/json.hpp"
#include "crumblt/core/physics.hpp"
#include "crumblt/core/remotes.hpp"
#include "crumblt/core/gui_script.hpp"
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


// --- M4 avatar scripting (Luau parity) --------------------------------------

namespace {

bool avatar_is_client_context(const HostContext* ctx) {
    if (!ctx) return false;
    std::string c = ctx->script_context;
    for (char& ch : c) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    return c == "Client" || c == "client";
}

entt::entity avatar_resolve_entity(const HostContext* ctx, uint32_t handle) {
    if (!ctx || !ctx->registry) return entt::null;
    return ctx->resolve_entity(handle);
}

wasm_trap_t* avatar_control_trap(HostContext* ctx, uint32_t handle, entt::entity e) {
    if (!avatar_is_client_context(ctx)) return nullptr;
    if (handle == ctx->local_user_entity_id) return nullptr;
    // M4 client authority: only the local avatar or entities owned by this
    // script instance; plain/remote avatars (no UgcOwner) are server-authoritative.
    const auto* owner = ctx->registry ? ctx->registry->try_get<crumblt::ecs::UgcOwner>(e) : nullptr;
    if (!owner || owner->script_id != ctx->script_id ||
        (owner->instance_generation != ctx->instance_generation && !ctx->persist_across_reload)) {
        return remote_error_trap("ERR_OWNERSHIP client scripts may only modify the local avatar or owned entities");
    }
    return nullptr;
}

int32_t avatar_write_string(wasmtime_caller_t* caller, uint32_t ptr, uint32_t cap, const std::string& s) {
    if (s.size() > cap) return -1;
    if (s.empty()) return 0;
    uint8_t* p = nullptr;
    if (!guest_range(caller, ptr, static_cast<uint32_t>(s.size()), p)) return -1;
    std::memcpy(p, s.data(), s.size());
    return static_cast<int32_t>(s.size());
}

bool avatar_read_string(wasmtime_caller_t* caller, uint32_t ptr, uint32_t len, std::string& out) {
    if (len > 1024) return false;
    return read_guest_bytes(caller, ptr, len, out);
}

struct AvatarReadState {
    HostContext* ctx{nullptr};
    entt::registry* reg{nullptr};
    uint32_t handle{0};
    entt::entity e{entt::null};
    const crumblt::ecs::AvatarAppearance* ap{nullptr};
    const crumblt::ecs::AvatarAnimator* an{nullptr};
};

wasm_trap_t* avatar_read_begin(void* env, const wasmtime_val_t* args, size_t nargs, size_t min_args,
                               const char* fn_name, AvatarReadState& st) {
    st.ctx = static_cast<HostContext*>(env);
    if (!st.ctx) return nullptr;
    if (!st.ctx->has_capability("avatar_read")) return capability_denied_trap(st.ctx, "avatar_read");
    if (nargs < min_args) {
        return remote_error_trap(std::string("ERR_INVALID_ARG ") + fn_name + " expects more arguments");
    }
    st.handle = static_cast<uint32_t>(args[0].of.i32);
    st.reg = st.ctx->registry;
    st.e = avatar_resolve_entity(st.ctx, st.handle);
    if (!st.reg || st.e == entt::null) return nullptr;
    st.ap = st.reg->try_get<crumblt::ecs::AvatarAppearance>(st.e);
    st.an = st.reg->try_get<crumblt::ecs::AvatarAnimator>(st.e);
    return nullptr;
}

struct AvatarMutState {
    HostContext* ctx{nullptr};
    entt::registry* reg{nullptr};
    uint32_t handle{0};
    entt::entity e{entt::null};
    crumblt::ecs::AvatarAppearance* ap{nullptr};
    crumblt::ecs::AvatarAnimator* an{nullptr};
    wasm_trap_t* trap{nullptr};
    bool rate_limited{false};
};

AvatarMutState avatar_mut_begin(void* env, const wasmtime_val_t* args, size_t nargs, size_t min_args,
                                const char* cap, const char* fn_name, bool need_animator) {
    AvatarMutState m;
    m.ctx = static_cast<HostContext*>(env);
    if (!m.ctx) return m;
    if (!m.ctx->has_capability(cap)) { m.trap = capability_denied_trap(m.ctx, cap); return m; }
    if (nargs < min_args) {
        m.trap = remote_error_trap(std::string("ERR_INVALID_ARG ") + fn_name + " expects more arguments");
        return m;
    }
    m.handle = static_cast<uint32_t>(args[0].of.i32);
    m.reg = m.ctx->registry;
    m.e = avatar_resolve_entity(m.ctx, m.handle);
    if (!m.reg || m.e == entt::null) {
        m.trap = remote_error_trap("ERR_INVALID_ARG avatar handle does not exist");
        return m;
    }
    m.ap = m.reg->try_get<crumblt::ecs::AvatarAppearance>(m.e);
    if (!m.ap) {
        m.trap = remote_error_trap("ERR_INVALID_ARG entity has no AvatarAppearance");
        return m;
    }
    m.trap = avatar_control_trap(m.ctx, m.handle, m.e);
    if (m.trap) return m;
    if (!m.ctx->avatar_rate_allow(m.handle)) {
        m.rate_limited = true;
        m.ctx->emit_log(1, "avatar update rate limited (10/s)");
        return m;
    }
    if (need_animator) {
        m.an = m.reg->try_get<crumblt::ecs::AvatarAnimator>(m.e);
        if (!m.an) {
            m.an = &m.reg->emplace<crumblt::ecs::AvatarAnimator>(
                m.e, crumblt::avatar::default_avatar_animator());
        }
    }
    return m;
}

int avatar_resolve_clip_logged(HostContext* ctx, const crumblt::ecs::AvatarAppearance& ap,
                               const std::string& clip, std::string& canonical) {
    const auto* model = crumblt::avatar::script_avatar_model(ap.model_asset, ap.model_hash, nullptr);
    if (!model) {
        ctx->emit_log(2, "avatar animation: model unavailable for clip '" + clip + "'");
        return -1;
    }
    const int idx = crumblt::avatar::script_avatar_resolve_clip(*model, clip);
    if (idx < 0) {
        ctx->emit_log(2, "avatar animation: missing clip '" + clip + "' (keeping current animation)");
        return -1;
    }
    if (static_cast<size_t>(idx) < model->clips.size()) {
        canonical = model->clips[static_cast<size_t>(idx)].name;
    } else {
        canonical = clip;
    }
    return idx;
}

void avatar_set_i32(wasmtime_val_t* results, size_t nresults, int32_t value) {
    if (nresults >= 1) {
        results[0].kind = WASMTIME_I32;
        results[0].of.i32 = value;
    }
}

void avatar_set_f32(wasmtime_val_t* results, size_t nresults, float value) {
    if (nresults >= 1) {
        results[0].kind = WASMTIME_F32;
        results[0].of.f32 = value;
    }
}

} // namespace

wasm_trap_t* host_avatar_exists(void* env, wasmtime_caller_t*, const wasmtime_val_t* args,
                                size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    auto* ctx = static_cast<HostContext*>(env);
    if (!ctx) return nullptr;
    if (!ctx->has_capability("avatar_read")) return capability_denied_trap(ctx, "avatar_read");
    if (nargs < 1) return remote_error_trap("ERR_INVALID_ARG avatar_exists expects 1 argument");
    const uint32_t handle = static_cast<uint32_t>(args[0].of.i32);
    const entt::entity e = avatar_resolve_entity(ctx, handle);
    if (e == entt::null || !ctx->registry) return nullptr;
    if (ctx->registry->try_get<crumblt::ecs::AvatarAppearance>(e)) avatar_set_i32(results, nresults, 1);
    return nullptr;
}

wasm_trap_t* host_avatar_get_model(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                                   size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, -1);
    AvatarReadState st;
    if (auto* trap = avatar_read_begin(env, args, nargs, 3, "avatar_get_model", st)) return trap;
    if (!st.ctx || !st.ap) return nullptr;
    avatar_set_i32(results, nresults, avatar_write_string(caller,
        static_cast<uint32_t>(args[1].of.i32), static_cast<uint32_t>(args[2].of.i32), st.ap->model_asset));
    return nullptr;
}

wasm_trap_t* host_avatar_get_model_hash(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                                        size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, -1);
    AvatarReadState st;
    if (auto* trap = avatar_read_begin(env, args, nargs, 3, "avatar_get_model_hash", st)) return trap;
    if (!st.ctx || !st.ap) return nullptr;
    avatar_set_i32(results, nresults, avatar_write_string(caller,
        static_cast<uint32_t>(args[1].of.i32), static_cast<uint32_t>(args[2].of.i32), st.ap->model_hash));
    return nullptr;
}

wasm_trap_t* host_avatar_get_scale(void* env, wasmtime_caller_t*, const wasmtime_val_t* args,
                                   size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_f32(results, nresults, 1.0f);
    AvatarReadState st;
    if (auto* trap = avatar_read_begin(env, args, nargs, 1, "avatar_get_scale", st)) return trap;
    if (!st.ctx || !st.ap) return nullptr;
    avatar_set_f32(results, nresults, st.ap->scale);
    return nullptr;
}

wasm_trap_t* host_avatar_get_height(void* env, wasmtime_caller_t*, const wasmtime_val_t* args,
                                    size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_f32(results, nresults, 0.0f);
    AvatarReadState st;
    if (auto* trap = avatar_read_begin(env, args, nargs, 1, "avatar_get_height", st)) return trap;
    if (!st.ctx || !st.ap) return nullptr;
    avatar_set_f32(results, nresults, st.ap->height);
    return nullptr;
}

wasm_trap_t* host_avatar_get_color(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                                   size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    AvatarReadState st;
    if (auto* trap = avatar_read_begin(env, args, nargs, 3, "avatar_get_color", st)) return trap;
    if (!st.ctx || !st.ap) return nullptr;
    const int32_t which = args[1].of.i32;
    crumblt::math::Vec3 c;
    if (which == 0) c = st.ap->tint;
    else if (which == 1) c = st.ap->body_color;
    else if (which == 2) c = st.ap->shirt_color;
    else if (which == 3) c = st.ap->pants_color;
    else return remote_error_trap("ERR_INVALID_ARG avatar_get_color which must be 0..3");
    uint8_t* p = nullptr;
    const uint32_t ptr = static_cast<uint32_t>(args[2].of.i32);
    if (!guest_range(caller, ptr, 12, p)) return remote_error_trap("ERR_INVALID_ARG color output pointer out of bounds");
    const float rgb[3] = { c.x, c.y, c.z };
    std::memcpy(p, rgb, 12);
    avatar_set_i32(results, nresults, 1);
    return nullptr;
}

wasm_trap_t* host_avatar_get_clip(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                                  size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, -1);
    AvatarReadState st;
    if (auto* trap = avatar_read_begin(env, args, nargs, 3, "avatar_get_clip", st)) return trap;
    if (!st.ctx || !st.ap) return nullptr;
    const std::string cur = st.an ? st.an->current_clip : std::string();
    avatar_set_i32(results, nresults, avatar_write_string(caller,
        static_cast<uint32_t>(args[1].of.i32), static_cast<uint32_t>(args[2].of.i32), cur));
    return nullptr;
}

wasm_trap_t* host_avatar_get_clip_time(void* env, wasmtime_caller_t*, const wasmtime_val_t* args,
                                       size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_f32(results, nresults, 0.0f);
    AvatarReadState st;
    if (auto* trap = avatar_read_begin(env, args, nargs, 1, "avatar_get_clip_time", st)) return trap;
    if (!st.ctx || !st.ap || !st.an) return nullptr;
    avatar_set_f32(results, nresults, st.an->clip_time);
    return nullptr;
}

wasm_trap_t* host_avatar_get_speed(void* env, wasmtime_caller_t*, const wasmtime_val_t* args,
                                   size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_f32(results, nresults, 1.0f);
    AvatarReadState st;
    if (auto* trap = avatar_read_begin(env, args, nargs, 1, "avatar_get_speed", st)) return trap;
    if (!st.ctx || !st.ap || !st.an) return nullptr;
    avatar_set_f32(results, nresults, st.an->speed);
    return nullptr;
}

wasm_trap_t* host_avatar_get_loop(void* env, wasmtime_caller_t*, const wasmtime_val_t* args,
                                  size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    AvatarReadState st;
    if (auto* trap = avatar_read_begin(env, args, nargs, 1, "avatar_get_loop", st)) return trap;
    if (!st.ctx || !st.ap || !st.an) return nullptr;
    avatar_set_i32(results, nresults, st.an->loop ? 1 : 0);
    return nullptr;
}

wasm_trap_t* host_avatar_get_paused(void* env, wasmtime_caller_t*, const wasmtime_val_t* args,
                                    size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    AvatarReadState st;
    if (auto* trap = avatar_read_begin(env, args, nargs, 1, "avatar_get_paused", st)) return trap;
    if (!st.ctx || !st.ap || !st.an) return nullptr;
    avatar_set_i32(results, nresults, st.an->paused ? 1 : 0);
    return nullptr;
}

wasm_trap_t* host_avatar_get_state(void* env, wasmtime_caller_t*, const wasmtime_val_t* args,
                                   size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    AvatarReadState st;
    if (auto* trap = avatar_read_begin(env, args, nargs, 1, "avatar_get_state", st)) return trap;
    if (!st.ctx || !st.ap || !st.an) return nullptr;
    avatar_set_i32(results, nresults, static_cast<int32_t>(st.an->locomotion_state));
    return nullptr;
}

wasm_trap_t* host_avatar_get_authority(void* env, wasmtime_caller_t*, const wasmtime_val_t* args,
                                       size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    AvatarReadState st;
    if (auto* trap = avatar_read_begin(env, args, nargs, 1, "avatar_get_authority", st)) return trap;
    if (!st.ctx || !st.ap || !st.an) return nullptr;
    avatar_set_i32(results, nresults, static_cast<int32_t>(st.an->playback_authority));
    return nullptr;
}

wasm_trap_t* host_avatar_get_queued_clip(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                                         size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, -1);
    AvatarReadState st;
    if (auto* trap = avatar_read_begin(env, args, nargs, 3, "avatar_get_queued_clip", st)) return trap;
    if (!st.ctx || !st.ap) return nullptr;
    const std::string queued = st.an ? st.an->queued_one_shot : std::string();
    avatar_set_i32(results, nresults, avatar_write_string(caller,
        static_cast<uint32_t>(args[1].of.i32), static_cast<uint32_t>(args[2].of.i32), queued));
    return nullptr;
}

wasm_trap_t* host_avatar_get_clip_count(void* env, wasmtime_caller_t*, const wasmtime_val_t* args,
                                        size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    AvatarReadState st;
    if (auto* trap = avatar_read_begin(env, args, nargs, 1, "avatar_get_clip_count", st)) return trap;
    if (!st.ctx || !st.ap) return nullptr;
    const auto clips = crumblt::avatar::script_avatar_clips(st.ap->model_asset, st.ap->model_hash);
    avatar_set_i32(results, nresults, static_cast<int32_t>(clips.size()));
    return nullptr;
}

wasm_trap_t* host_avatar_get_clip_name(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                                       size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, -1);
    AvatarReadState st;
    if (auto* trap = avatar_read_begin(env, args, nargs, 4, "avatar_get_clip_name", st)) return trap;
    if (!st.ctx || !st.ap) return nullptr;
    const auto clips = crumblt::avatar::script_avatar_clips(st.ap->model_asset, st.ap->model_hash);
    const int32_t index = args[1].of.i32;
    if (index < 0 || static_cast<size_t>(index) >= clips.size()) return nullptr;
    avatar_set_i32(results, nresults, avatar_write_string(caller,
        static_cast<uint32_t>(args[2].of.i32), static_cast<uint32_t>(args[3].of.i32),
        clips[static_cast<size_t>(index)]));
    return nullptr;
}

wasm_trap_t* host_avatar_has_clip(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                                  size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    AvatarReadState st;
    if (auto* trap = avatar_read_begin(env, args, nargs, 3, "avatar_has_clip", st)) return trap;
    if (!st.ctx || !st.ap) return nullptr;
    std::string clip;
    if (!avatar_read_string(caller, static_cast<uint32_t>(args[1].of.i32),
                            static_cast<uint32_t>(args[2].of.i32), clip)) {
        return remote_error_trap("ERR_INVALID_ARG invalid clip name pointer/length");
    }
    const auto* model = crumblt::avatar::script_avatar_model(st.ap->model_asset, st.ap->model_hash, nullptr);
    if (model && crumblt::avatar::script_avatar_resolve_clip(*model, clip) >= 0) {
        avatar_set_i32(results, nresults, 1);
    }
    return nullptr;
}

wasm_trap_t* host_avatar_get_joint_count(void* env, wasmtime_caller_t*, const wasmtime_val_t* args,
                                         size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    AvatarReadState st;
    if (auto* trap = avatar_read_begin(env, args, nargs, 1, "avatar_get_joint_count", st)) return trap;
    if (!st.ctx || !st.ap) return nullptr;
    const auto joints = crumblt::avatar::script_avatar_joint_names(st.ap->model_asset, st.ap->model_hash);
    avatar_set_i32(results, nresults, static_cast<int32_t>(joints.size()));
    return nullptr;
}

wasm_trap_t* host_avatar_get_joint_name(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                                        size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, -1);
    AvatarReadState st;
    if (auto* trap = avatar_read_begin(env, args, nargs, 4, "avatar_get_joint_name", st)) return trap;
    if (!st.ctx || !st.ap) return nullptr;
    const auto joints = crumblt::avatar::script_avatar_joint_names(st.ap->model_asset, st.ap->model_hash);
    const int32_t index = args[1].of.i32;
    if (index < 0 || static_cast<size_t>(index) >= joints.size()) return nullptr;
    avatar_set_i32(results, nresults, avatar_write_string(caller,
        static_cast<uint32_t>(args[2].of.i32), static_cast<uint32_t>(args[3].of.i32),
        joints[static_cast<size_t>(index)]));
    return nullptr;
}

wasm_trap_t* host_avatar_get_joint_pos(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                                       size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    AvatarReadState st;
    if (auto* trap = avatar_read_begin(env, args, nargs, 4, "avatar_get_joint_pos", st)) return trap;
    if (!st.ctx || !st.ap) return nullptr;
    std::string joint;
    if (!avatar_read_string(caller, static_cast<uint32_t>(args[1].of.i32),
                            static_cast<uint32_t>(args[2].of.i32), joint)) {
        return remote_error_trap("ERR_INVALID_ARG invalid joint name pointer/length");
    }
    crumblt::math::Vec3 world;
    if (!crumblt::avatar::script_avatar_joint_position(*st.reg, st.e, joint, world)) return nullptr;
    uint8_t* p = nullptr;
    const uint32_t ptr = static_cast<uint32_t>(args[3].of.i32);
    if (!guest_range(caller, ptr, 12, p)) return remote_error_trap("ERR_INVALID_ARG joint output pointer out of bounds");
    const float xyz[3] = { world.x, world.y, world.z };
    std::memcpy(p, xyz, 12);
    avatar_set_i32(results, nresults, 1);
    return nullptr;
}

wasm_trap_t* host_avatar_set_model(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                                   size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    AvatarMutState m = avatar_mut_begin(env, args, nargs, 3, "avatar_write", "avatar_set_model", false);
    if (m.trap) return m.trap;
    if (m.rate_limited) return nullptr;
    std::string path;
    if (!avatar_read_string(caller, static_cast<uint32_t>(args[1].of.i32),
                            static_cast<uint32_t>(args[2].of.i32), path)) {
        return remote_error_trap("ERR_INVALID_ARG invalid model path pointer/length");
    }
    if (path.empty()) {
        m.ap->model_asset.clear();
        m.ap->model_hash.clear();
        avatar_set_i32(results, nresults, 1);
        return nullptr;
    }
    std::string err;
    const auto* model = crumblt::avatar::script_avatar_model(path, std::string(), &err);
    if (!model) {
        m.ctx->emit_log(2, "avatar appearance: " + err);
        return remote_error_trap("ERR_INVALID_ARG invalid avatar model asset: " + err);
    }
    m.ap->model_asset = path;
    m.ap->model_hash = model->source_hash;
    avatar_set_i32(results, nresults, 1);
    return nullptr;
}

wasm_trap_t* host_avatar_set_model_hash(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                                        size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    AvatarMutState m = avatar_mut_begin(env, args, nargs, 3, "avatar_write", "avatar_set_model_hash", false);
    if (m.trap) return m.trap;
    if (m.rate_limited) return nullptr;
    std::string hash;
    if (!avatar_read_string(caller, static_cast<uint32_t>(args[1].of.i32),
                            static_cast<uint32_t>(args[2].of.i32), hash)) {
        return remote_error_trap("ERR_INVALID_ARG invalid hash pointer/length");
    }
    if (!hash.empty()) {
        std::string err;
        if (!crumblt::avatar::script_avatar_model(m.ap->model_asset, hash, &err)) {
            m.ctx->emit_log(2, "avatar appearance: " + err);
            return remote_error_trap("ERR_INVALID_ARG AvatarAppearance.ModelHash does not match the model asset");
        }
    }
    m.ap->model_hash = hash;
    avatar_set_i32(results, nresults, 1);
    return nullptr;
}

wasm_trap_t* host_avatar_set_scale(void* env, wasmtime_caller_t*, const wasmtime_val_t* args,
                                   size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    AvatarMutState m = avatar_mut_begin(env, args, nargs, 2, "avatar_write", "avatar_set_scale", false);
    if (m.trap) return m.trap;
    if (m.rate_limited) return nullptr;
    const float v = args[1].of.f32;
    if (!std::isfinite(v) || v < 0.01f || v > 100.0f) {
        return remote_error_trap("ERR_INVALID_ARG AvatarAppearance.Scale out of range (0.01..100)");
    }
    m.ap->scale = v;
    avatar_set_i32(results, nresults, 1);
    return nullptr;
}

wasm_trap_t* host_avatar_set_height(void* env, wasmtime_caller_t*, const wasmtime_val_t* args,
                                    size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    AvatarMutState m = avatar_mut_begin(env, args, nargs, 2, "avatar_write", "avatar_set_height", false);
    if (m.trap) return m.trap;
    if (m.rate_limited) return nullptr;
    const float v = args[1].of.f32;
    if (!std::isfinite(v) || v < 0.05f || v > 100.0f) {
        return remote_error_trap("ERR_INVALID_ARG AvatarAppearance.Height out of range (0.05..100)");
    }
    m.ap->height = v;
    avatar_set_i32(results, nresults, 1);
    return nullptr;
}

wasm_trap_t* host_avatar_set_color(void* env, wasmtime_caller_t*, const wasmtime_val_t* args,
                                   size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    AvatarMutState m = avatar_mut_begin(env, args, nargs, 5, "avatar_write", "avatar_set_color", false);
    if (m.trap) return m.trap;
    if (m.rate_limited) return nullptr;
    const int32_t which = args[1].of.i32;
    float r = args[2].of.f32, g = args[3].of.f32, b = args[4].of.f32;
    if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) {
        return remote_error_trap("ERR_INVALID_ARG AvatarAppearance color must be finite");
    }
    auto clampc = [](float c) { return std::max(-8.0f, std::min(8.0f, c)); };
    const crumblt::math::Vec3 color(clampc(r), clampc(g), clampc(b));
    if (which == 0) m.ap->tint = color;
    else if (which == 1) m.ap->body_color = color;
    else if (which == 2) m.ap->shirt_color = color;
    else if (which == 3) m.ap->pants_color = color;
    else return remote_error_trap("ERR_INVALID_ARG avatar_set_color which must be 0..3");
    avatar_set_i32(results, nresults, 1);
    return nullptr;
}

wasm_trap_t* host_avatar_play_clip(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                                   size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    AvatarMutState m = avatar_mut_begin(env, args, nargs, 6, "avatar_animate", "avatar_play_clip", true);
    if (m.trap) return m.trap;
    if (m.rate_limited) return nullptr;
    std::string clip;
    if (!avatar_read_string(caller, static_cast<uint32_t>(args[1].of.i32),
                            static_cast<uint32_t>(args[2].of.i32), clip)) {
        return remote_error_trap("ERR_INVALID_ARG invalid clip name pointer/length");
    }
    if (clip.empty() || clip.size() > 128) {
        return remote_error_trap("ERR_INVALID_ARG clip name must be 1..128 bytes");
    }
    const float speed = args[3].of.f32;
    const bool loop = args[4].of.i32 != 0;
    const float fade = args[5].of.f32;
    if (!std::isfinite(speed) || speed < 0.0f || speed > 100.0f) {
        return remote_error_trap("ERR_INVALID_ARG speed out of range (0..100)");
    }
    if (!std::isfinite(fade) || fade < 0.0f || fade > 10.0f) {
        return remote_error_trap("ERR_INVALID_ARG fade out of range (0..10)");
    }
    std::string canonical;
    if (avatar_resolve_clip_logged(m.ctx, *m.ap, clip, canonical) < 0) return nullptr;
    m.an->current_clip = canonical;
    m.an->loop = loop;
    m.an->speed = speed;
    m.an->paused = false;
    m.an->crossfade_time = fade;
    m.an->clip_start_tick = m.ctx->current_tick;
    m.an->playback_authority = avatar_is_client_context(m.ctx) ? 1 : 0;
    avatar_set_i32(results, nresults, 1);
    return nullptr;
}

wasm_trap_t* host_avatar_stop_clip(void* env, wasmtime_caller_t*, const wasmtime_val_t* args,
                                   size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    AvatarMutState m = avatar_mut_begin(env, args, nargs, 2, "avatar_animate", "avatar_stop_clip", false);
    if (m.trap) return m.trap;
    if (m.rate_limited) return nullptr;
    const float fade = args[1].of.f32;
    if (!std::isfinite(fade) || fade < 0.0f || fade > 10.0f) {
        return remote_error_trap("ERR_INVALID_ARG fade out of range (0..10)");
    }
    auto* an = m.reg->try_get<crumblt::ecs::AvatarAnimator>(m.e);
    if (an) {
        an->current_clip.clear();
        an->clip_start_tick = m.ctx->current_tick;
        an->crossfade_time = fade;
        an->paused = false;
        an->playback_authority = avatar_is_client_context(m.ctx) ? 1 : 0;
    }
    avatar_set_i32(results, nresults, 1);
    return nullptr;
}

wasm_trap_t* host_avatar_queue_clip(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                                    size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    AvatarMutState m = avatar_mut_begin(env, args, nargs, 6, "avatar_animate", "avatar_queue_clip", true);
    if (m.trap) return m.trap;
    if (m.rate_limited) return nullptr;
    std::string clip;
    if (!avatar_read_string(caller, static_cast<uint32_t>(args[1].of.i32),
                            static_cast<uint32_t>(args[2].of.i32), clip)) {
        return remote_error_trap("ERR_INVALID_ARG invalid clip name pointer/length");
    }
    if (clip.empty() || clip.size() > 128) {
        return remote_error_trap("ERR_INVALID_ARG clip name must be 1..128 bytes");
    }
    const float speed = args[3].of.f32;
    const float fade = args[5].of.f32;
    if (!std::isfinite(speed) || speed < 0.0f || speed > 100.0f) {
        return remote_error_trap("ERR_INVALID_ARG speed out of range (0..100)");
    }
    if (!std::isfinite(fade) || fade < 0.0f || fade > 10.0f) {
        return remote_error_trap("ERR_INVALID_ARG fade out of range (0..10)");
    }
    std::string canonical;
    if (avatar_resolve_clip_logged(m.ctx, *m.ap, clip, canonical) < 0) return nullptr;
    m.an->one_shot_clip = canonical;
    m.an->one_shot_speed = speed;
    m.an->one_shot_start_tick = m.ctx->current_tick;
    m.an->one_shot_seq = m.an->one_shot_seq + 1u;
    if (m.an->one_shot_seq == 0) m.an->one_shot_seq = 1;
    m.an->queued_one_shot = canonical;
    avatar_set_i32(results, nresults, 1);
    return nullptr;
}

wasm_trap_t* host_avatar_set_locomotion_clip(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                                             size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    AvatarMutState m = avatar_mut_begin(env, args, nargs, 4, "avatar_animate", "avatar_set_locomotion_clip", true);
    if (m.trap) return m.trap;
    if (m.rate_limited) return nullptr;
    const int32_t state = args[1].of.i32;
    if (state < 0 || state >= 5) {
        return remote_error_trap("ERR_INVALID_ARG locomotion state must be 0..4 (Idle/Walk/Run/Jump/Fall)");
    }
    std::string clip;
    if (!avatar_read_string(caller, static_cast<uint32_t>(args[2].of.i32),
                            static_cast<uint32_t>(args[3].of.i32), clip)) {
        return remote_error_trap("ERR_INVALID_ARG invalid clip name pointer/length");
    }
    std::string canonical;
    if (!clip.empty()) {
        if (avatar_resolve_clip_logged(m.ctx, *m.ap, clip, canonical) < 0) return nullptr;
    }
    m.an->locomotion_clips[static_cast<size_t>(state)] = canonical;
    m.an->playback_authority = avatar_is_client_context(m.ctx) ? 1 : 0;
    avatar_set_i32(results, nresults, 1);
    return nullptr;
}

wasm_trap_t* host_avatar_set_clip_time(void* env, wasmtime_caller_t*, const wasmtime_val_t* args,
                                       size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    AvatarMutState m = avatar_mut_begin(env, args, nargs, 2, "avatar_animate", "avatar_set_clip_time", true);
    if (m.trap) return m.trap;
    if (m.rate_limited) return nullptr;
    const float v = args[1].of.f32;
    if (!std::isfinite(v) || v < 0.0f || v > 1.0e9f) {
        return remote_error_trap("ERR_INVALID_ARG AvatarAnimator.ClipTime out of range");
    }
    m.an->clip_time = v;
    avatar_set_i32(results, nresults, 1);
    return nullptr;
}

wasm_trap_t* host_avatar_set_paused(void* env, wasmtime_caller_t*, const wasmtime_val_t* args,
                                    size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    AvatarMutState m = avatar_mut_begin(env, args, nargs, 2, "avatar_animate", "avatar_set_paused", true);
    if (m.trap) return m.trap;
    if (m.rate_limited) return nullptr;
    m.an->paused = args[1].of.i32 != 0;
    m.an->playback_authority = avatar_is_client_context(m.ctx) ? 1 : 0;
    avatar_set_i32(results, nresults, 1);
    return nullptr;
}

wasm_trap_t* host_avatar_set_loop(void* env, wasmtime_caller_t*, const wasmtime_val_t* args,
                                  size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    AvatarMutState m = avatar_mut_begin(env, args, nargs, 2, "avatar_animate", "avatar_set_loop", true);
    if (m.trap) return m.trap;
    if (m.rate_limited) return nullptr;
    m.an->loop = args[1].of.i32 != 0;
    m.an->playback_authority = avatar_is_client_context(m.ctx) ? 1 : 0;
    avatar_set_i32(results, nresults, 1);
    return nullptr;
}

wasm_trap_t* host_avatar_set_speed(void* env, wasmtime_caller_t*, const wasmtime_val_t* args,
                                   size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    AvatarMutState m = avatar_mut_begin(env, args, nargs, 2, "avatar_animate", "avatar_set_speed", true);
    if (m.trap) return m.trap;
    if (m.rate_limited) return nullptr;
    const float v = args[1].of.f32;
    if (!std::isfinite(v) || v < 0.0f || v > 100.0f) {
        return remote_error_trap("ERR_INVALID_ARG AvatarAnimator.Speed out of range (0..100)");
    }
    m.an->speed = v;
    avatar_set_i32(results, nresults, 1);
    return nullptr;
}

wasm_trap_t* host_avatar_set_crossfade(void* env, wasmtime_caller_t*, const wasmtime_val_t* args,
                                       size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    AvatarMutState m = avatar_mut_begin(env, args, nargs, 2, "avatar_animate", "avatar_set_crossfade", true);
    if (m.trap) return m.trap;
    if (m.rate_limited) return nullptr;
    const float v = args[1].of.f32;
    if (!std::isfinite(v) || v < 0.0f || v > 10.0f) {
        return remote_error_trap("ERR_INVALID_ARG AvatarAnimator.CrossfadeTime out of range (0..10)");
    }
    m.an->crossfade_time = v;
    avatar_set_i32(results, nresults, 1);
    return nullptr;
}

wasm_trap_t* host_avatar_set_authority(void* env, wasmtime_caller_t*, const wasmtime_val_t* args,
                                       size_t nargs, wasmtime_val_t* results, size_t nresults) {
    avatar_set_i32(results, nresults, 0);
    AvatarMutState m = avatar_mut_begin(env, args, nargs, 2, "avatar_animate", "avatar_set_authority", true);
    if (m.trap) return m.trap;
    if (m.rate_limited) return nullptr;
    const int32_t v = args[1].of.i32;
    if (v != 0 && v != 1) {
        return remote_error_trap("ERR_INVALID_ARG AvatarAnimator.PlaybackAuthority must be 0 or 1");
    }
    m.an->playback_authority = static_cast<uint8_t>(v);
    avatar_set_i32(results, nresults, 1);
    return nullptr;
}


// --- M5 GUI scripting ABI (A6) ----------------------------------------------
// All imports are bound with an i32 (or f32 for gui_get_f32) result. Errors
// are returned as negative -GuiScriptError values rather than traps so a
// guest can branch on them; malformed pointers/lengths return
// -ERR_INVALID_ARG instead of trapping.

namespace gui = crumblt::gui;

namespace {

struct GuiCall {
    HostContext* ctx{nullptr};
    gui::GuiScriptHost* host{nullptr};
};

void gui_i32(wasmtime_val_t* results, size_t nresults, int32_t v) {
    if (nresults >= 1) {
        results[0].kind = WASMTIME_I32;
        results[0].of.i32 = v;
    }
}

void gui_f32_result(wasmtime_val_t* results, size_t nresults, float v) {
    if (nresults >= 1) {
        results[0].kind = WASMTIME_F32;
        results[0].of.f32 = v;
    }
}

int32_t gui_code(gui::GuiScriptError e) { return -static_cast<int32_t>(e); }

GuiCall gui_begin(void* env) {
    GuiCall c;
    c.ctx = static_cast<HostContext*>(env);
    if (c.ctx && c.ctx->gui_host && c.ctx->gui_runtime) c.host = c.ctx->gui_host;
    return c;
}

bool gui_read_arg(wasmtime_caller_t* caller, uint32_t ptr, uint32_t len, uint32_t max_len, std::string& out) {
    if (len > max_len) return false;
    return read_guest_bytes(caller, ptr, len, out);
}

int32_t gui_write_string(wasmtime_caller_t* caller, uint32_t ptr, uint32_t cap, const std::string& s) {
    if (s.size() > cap) return gui_code(gui::GuiScriptError::Limit);
    if (s.empty()) return 0;
    uint8_t* p = nullptr;
    if (!guest_range(caller, ptr, static_cast<uint32_t>(s.size()), p)) {
        return gui_code(gui::GuiScriptError::InvalidArg);
    }
    std::memcpy(p, s.data(), s.size());
    return static_cast<int32_t>(s.size());
}

int32_t gui_write_floats(wasmtime_caller_t* caller, uint32_t ptr, const float* vals, size_t count) {
    uint8_t* p = nullptr;
    if (!guest_range(caller, ptr, static_cast<uint32_t>(count * sizeof(float)), p)) {
        return gui_code(gui::GuiScriptError::InvalidArg);
    }
    std::memcpy(p, vals, count * sizeof(float));
    return 0;
}

gui::GuiScriptError gui_resolve_prop(gui::GuiScriptHost* host, int32_t handle, int32_t prop_id,
                                     std::string& out) {
    if (prop_id <= 0) return gui::GuiScriptError::UnknownProperty;
    if (!host->handle_alive(handle)) return gui::GuiScriptError::InvalidHandle;
    const uint32_t node = host->node_of(handle);
    const gui::GuiNode* n = host->runtime() ? host->runtime()->document().find(node) : nullptr;
    if (!n) return gui::GuiScriptError::InvalidHandle;
    const char* name = gui::gui_property_name_by_id(n->cls, prop_id);
    if (!name) return gui::GuiScriptError::UnknownProperty;
    out = name;
    return gui::GuiScriptError::Ok;
}

} // namespace

wasm_trap_t* host_gui_abi_version(void*, wasmtime_caller_t*, const wasmtime_val_t*, size_t,
                                  wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui::kGuiAbiVersion);
    return nullptr;
}

// env.gui_class_id(ptr, len) -> stable GuiClass id (0 = unknown)
wasm_trap_t* host_gui_class_id(void*, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                               size_t nargs, wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, 0);
    if (nargs < 2) return nullptr;
    std::string name;
    if (!gui_read_arg(caller, static_cast<uint32_t>(args[0].of.i32), static_cast<uint32_t>(args[1].of.i32), 64, name)) {
        return nullptr;
    }
    gui_i32(results, nresults, static_cast<int32_t>(gui::gui_class_from_name(name)));
    return nullptr;
}

// env.gui_prop_id(ptr, len) -> global property id (0 = unknown)
wasm_trap_t* host_gui_prop_id(void*, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                              size_t nargs, wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, 0);
    if (nargs < 2) return nullptr;
    std::string name;
    if (!gui_read_arg(caller, static_cast<uint32_t>(args[0].of.i32), static_cast<uint32_t>(args[1].of.i32), 64, name)) {
        return nullptr;
    }
    gui_i32(results, nresults, gui::gui_property_id_any(name));
    return nullptr;
}

wasm_trap_t* host_gui_root(void* env, wasmtime_caller_t*, const wasmtime_val_t*, size_t,
                           wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host) return nullptr;
    gui_i32(results, nresults, c.host->root_handle());
    return nullptr;
}

wasm_trap_t* host_gui_create(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs,
                             wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host) return nullptr;
    if (nargs < 2) {
        gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidArg));
        return nullptr;
    }
    const int32_t cls_id = args[0].of.i32;
    if (cls_id <= 0 || cls_id >= static_cast<int32_t>(gui::GuiClass::Count)) {
        gui_i32(results, nresults, gui_code(gui::GuiScriptError::UnknownClass));
        return nullptr;
    }
    const char* cname = gui::gui_class_name(static_cast<gui::GuiClass>(cls_id));
    if (!cname) {
        gui_i32(results, nresults, gui_code(gui::GuiScriptError::UnknownClass));
        return nullptr;
    }
    gui_i32(results, nresults, c.host->create(cname, args[1].of.i32));
    return nullptr;
}

wasm_trap_t* host_gui_destroy(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs,
                              wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host || nargs < 1) return nullptr;
    gui_i32(results, nresults, c.host->destroy(args[0].of.i32));
    return nullptr;
}

wasm_trap_t* host_gui_clone(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs,
                            wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host || nargs < 1) return nullptr;
    gui_i32(results, nresults, c.host->clone(args[0].of.i32));
    return nullptr;
}

wasm_trap_t* host_gui_set_parent(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs,
                                 wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host || nargs < 2) return nullptr;
    gui_i32(results, nresults, c.host->set_parent(args[0].of.i32, args[1].of.i32));
    return nullptr;
}

wasm_trap_t* host_gui_set_f32(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs,
                              wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host) return nullptr;
    if (nargs < 3) { gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidArg)); return nullptr; }
    std::string prop;
    const gui::GuiScriptError pe = gui_resolve_prop(c.host, args[0].of.i32, args[1].of.i32, prop);
    if (pe != gui::GuiScriptError::Ok) { gui_i32(results, nresults, gui_code(pe)); return nullptr; }
    gui_i32(results, nresults, c.host->set_number(args[0].of.i32, prop, static_cast<double>(args[2].of.f32)));
    return nullptr;
}

wasm_trap_t* host_gui_set_i32(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs,
                              wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host) return nullptr;
    if (nargs < 3) { gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidArg)); return nullptr; }
    std::string prop;
    const gui::GuiScriptError pe = gui_resolve_prop(c.host, args[0].of.i32, args[1].of.i32, prop);
    if (pe != gui::GuiScriptError::Ok) { gui_i32(results, nresults, gui_code(pe)); return nullptr; }
    gui_i32(results, nresults, c.host->set_int(args[0].of.i32, prop, args[2].of.i32));
    return nullptr;
}

wasm_trap_t* host_gui_set_bool(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs,
                               wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host) return nullptr;
    if (nargs < 3) { gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidArg)); return nullptr; }
    std::string prop;
    const gui::GuiScriptError pe = gui_resolve_prop(c.host, args[0].of.i32, args[1].of.i32, prop);
    if (pe != gui::GuiScriptError::Ok) { gui_i32(results, nresults, gui_code(pe)); return nullptr; }
    gui_i32(results, nresults, c.host->set_bool(args[0].of.i32, prop, args[2].of.i32 != 0));
    return nullptr;
}

wasm_trap_t* host_gui_set_color(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs,
                                wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host) return nullptr;
    if (nargs < 5) { gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidArg)); return nullptr; }
    std::string prop;
    const gui::GuiScriptError pe = gui_resolve_prop(c.host, args[0].of.i32, args[1].of.i32, prop);
    if (pe != gui::GuiScriptError::Ok) { gui_i32(results, nresults, gui_code(pe)); return nullptr; }
    gui::GuiColor3 col{args[2].of.f32, args[3].of.f32, args[4].of.f32};
    gui_i32(results, nresults, c.host->set_color(args[0].of.i32, prop, col));
    return nullptr;
}

wasm_trap_t* host_gui_set_vec2(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs,
                               wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host) return nullptr;
    if (nargs < 4) { gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidArg)); return nullptr; }
    std::string prop;
    const gui::GuiScriptError pe = gui_resolve_prop(c.host, args[0].of.i32, args[1].of.i32, prop);
    if (pe != gui::GuiScriptError::Ok) { gui_i32(results, nresults, gui_code(pe)); return nullptr; }
    gui::GuiVec2 v{args[2].of.f32, args[3].of.f32};
    gui_i32(results, nresults, c.host->set_vec2(args[0].of.i32, prop, v));
    return nullptr;
}

wasm_trap_t* host_gui_set_udim2(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs,
                                wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host) return nullptr;
    if (nargs < 6) { gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidArg)); return nullptr; }
    std::string prop;
    const gui::GuiScriptError pe = gui_resolve_prop(c.host, args[0].of.i32, args[1].of.i32, prop);
    if (pe != gui::GuiScriptError::Ok) { gui_i32(results, nresults, gui_code(pe)); return nullptr; }
    gui::GuiUDim2 v;
    v.x = {args[2].of.f32, args[3].of.f32};
    v.y = {args[4].of.f32, args[5].of.f32};
    gui_i32(results, nresults, c.host->set_udim2(args[0].of.i32, prop, v));
    return nullptr;
}

wasm_trap_t* host_gui_set_string(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                                 size_t nargs, wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host) return nullptr;
    if (nargs < 4) { gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidArg)); return nullptr; }
    std::string prop, value;
    const gui::GuiScriptError pe = gui_resolve_prop(c.host, args[0].of.i32, args[1].of.i32, prop);
    if (pe != gui::GuiScriptError::Ok) { gui_i32(results, nresults, gui_code(pe)); return nullptr; }
    if (!gui_read_arg(caller, static_cast<uint32_t>(args[2].of.i32), static_cast<uint32_t>(args[3].of.i32), 65536, value)) {
        gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidArg));
        return nullptr;
    }
    gui_i32(results, nresults, c.host->set_string(args[0].of.i32, prop, value));
    return nullptr;
}

wasm_trap_t* host_gui_get_f32(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs,
                              wasmtime_val_t* results, size_t nresults) {
    gui_f32_result(results, nresults, 0.0f);
    GuiCall c = gui_begin(env);
    if (!c.host || nargs < 2) return nullptr;
    std::string prop;
    if (gui_resolve_prop(c.host, args[0].of.i32, args[1].of.i32, prop) != gui::GuiScriptError::Ok) return nullptr;
    double v = 0.0;
    if (c.host->get_number(args[0].of.i32, prop, &v) != 0) return nullptr;
    gui_f32_result(results, nresults, static_cast<float>(v));
    return nullptr;
}

wasm_trap_t* host_gui_get_i32(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs,
                              wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host) return nullptr;
    if (nargs < 2) { gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidArg)); return nullptr; }
    std::string prop;
    const gui::GuiScriptError pe = gui_resolve_prop(c.host, args[0].of.i32, args[1].of.i32, prop);
    if (pe != gui::GuiScriptError::Ok) { gui_i32(results, nresults, gui_code(pe)); return nullptr; }
    double v = 0.0;
    const int32_t rc = c.host->get_number(args[0].of.i32, prop, &v);
    gui_i32(results, nresults, rc != 0 ? rc : static_cast<int32_t>(std::llround(v)));
    return nullptr;
}

wasm_trap_t* host_gui_get_bool(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs,
                               wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host) return nullptr;
    if (nargs < 2) { gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidArg)); return nullptr; }
    std::string prop;
    const gui::GuiScriptError pe = gui_resolve_prop(c.host, args[0].of.i32, args[1].of.i32, prop);
    if (pe != gui::GuiScriptError::Ok) { gui_i32(results, nresults, gui_code(pe)); return nullptr; }
    bool b = false;
    const int32_t rc = c.host->get_bool(args[0].of.i32, prop, &b);
    gui_i32(results, nresults, rc != 0 ? rc : (b ? 1 : 0));
    return nullptr;
}

wasm_trap_t* host_gui_get_color(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs,
                                wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host) return nullptr;
    if (nargs < 3) { gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidArg)); return nullptr; }
    std::string prop;
    const gui::GuiScriptError pe = gui_resolve_prop(c.host, args[0].of.i32, args[1].of.i32, prop);
    if (pe != gui::GuiScriptError::Ok) { gui_i32(results, nresults, gui_code(pe)); return nullptr; }
    gui::GuiColor3 col;
    const int32_t rc = c.host->get_color(args[0].of.i32, prop, &col);
    if (rc != 0) { gui_i32(results, nresults, rc); return nullptr; }
    const float vals[3] = {col.r, col.g, col.b};
    gui_i32(results, nresults, gui_write_floats(caller, static_cast<uint32_t>(args[2].of.i32), vals, 3));
    return nullptr;
}

wasm_trap_t* host_gui_get_vec2(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs,
                               wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host) return nullptr;
    if (nargs < 3) { gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidArg)); return nullptr; }
    std::string prop;
    const gui::GuiScriptError pe = gui_resolve_prop(c.host, args[0].of.i32, args[1].of.i32, prop);
    if (pe != gui::GuiScriptError::Ok) { gui_i32(results, nresults, gui_code(pe)); return nullptr; }
    gui::GuiVec2 v;
    const int32_t rc = c.host->get_vec2(args[0].of.i32, prop, &v);
    if (rc != 0) { gui_i32(results, nresults, rc); return nullptr; }
    const float vals[2] = {v.x, v.y};
    gui_i32(results, nresults, gui_write_floats(caller, static_cast<uint32_t>(args[2].of.i32), vals, 2));
    return nullptr;
}

wasm_trap_t* host_gui_get_udim2(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs,
                                wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host) return nullptr;
    if (nargs < 3) { gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidArg)); return nullptr; }
    std::string prop;
    const gui::GuiScriptError pe = gui_resolve_prop(c.host, args[0].of.i32, args[1].of.i32, prop);
    if (pe != gui::GuiScriptError::Ok) { gui_i32(results, nresults, gui_code(pe)); return nullptr; }
    gui::GuiUDim2 v;
    const int32_t rc = c.host->get_udim2(args[0].of.i32, prop, &v);
    if (rc != 0) { gui_i32(results, nresults, rc); return nullptr; }
    const float vals[4] = {v.x.scale, v.x.offset, v.y.scale, v.y.offset};
    gui_i32(results, nresults, gui_write_floats(caller, static_cast<uint32_t>(args[2].of.i32), vals, 4));
    return nullptr;
}

wasm_trap_t* host_gui_get_string(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs,
                                 wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host) return nullptr;
    if (nargs < 4) { gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidArg)); return nullptr; }
    std::string prop;
    const gui::GuiScriptError pe = gui_resolve_prop(c.host, args[0].of.i32, args[1].of.i32, prop);
    if (pe != gui::GuiScriptError::Ok) { gui_i32(results, nresults, gui_code(pe)); return nullptr; }
    std::string value;
    const int32_t rc = c.host->get_string(args[0].of.i32, prop, &value);
    if (rc != 0) { gui_i32(results, nresults, rc); return nullptr; }
    gui_i32(results, nresults, gui_write_string(caller, static_cast<uint32_t>(args[2].of.i32),
                                                static_cast<uint32_t>(args[3].of.i32), value));
    return nullptr;
}

wasm_trap_t* host_gui_get_class_name(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                                     size_t nargs, wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host) return nullptr;
    if (nargs < 3) { gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidArg)); return nullptr; }
    const std::string name = c.host->class_name(args[0].of.i32);
    if (name.empty()) {
        if (!c.host->handle_alive(args[0].of.i32)) {
            gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidHandle));
        } else {
            auto err = c.host->last_error_code();
            gui_i32(results, nresults, gui_code(err == gui::GuiScriptError::Ok ? gui::GuiScriptError::InvalidArg : err));
        }
        return nullptr;
    }
    gui_i32(results, nresults, gui_write_string(caller, static_cast<uint32_t>(args[1].of.i32),
                                                static_cast<uint32_t>(args[2].of.i32), name));
    return nullptr;
}

wasm_trap_t* host_gui_get_child_count(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs,
                                      wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host || nargs < 1) return nullptr;
    gui_i32(results, nresults, c.host->child_count(args[0].of.i32));
    return nullptr;
}

wasm_trap_t* host_gui_get_child(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs,
                                wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host || nargs < 2) return nullptr;
    gui_i32(results, nresults, c.host->child(args[0].of.i32, args[1].of.i32));
    return nullptr;
}

wasm_trap_t* host_gui_find_child(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs,
                                 wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host) return nullptr;
    if (nargs < 3) { gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidArg)); return nullptr; }
    std::string name;
    if (!gui_read_arg(caller, static_cast<uint32_t>(args[1].of.i32), static_cast<uint32_t>(args[2].of.i32), 256, name)) {
        gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidArg));
        return nullptr;
    }
    gui_i32(results, nresults, c.host->find_child(args[0].of.i32, name));
    return nullptr;
}

wasm_trap_t* host_gui_get_parent(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs,
                                 wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host || nargs < 1) return nullptr;
    gui_i32(results, nresults, c.host->parent_handle(args[0].of.i32));
    return nullptr;
}

wasm_trap_t* host_gui_connect_event(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                                    size_t nargs, wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host) return nullptr;
    if (nargs < 3) { gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidArg)); return nullptr; }
    std::string name;
    if (!gui_read_arg(caller, static_cast<uint32_t>(args[1].of.i32), static_cast<uint32_t>(args[2].of.i32), 64, name)) {
        gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidArg));
        return nullptr;
    }
    gui_i32(results, nresults, c.host->connect(args[0].of.i32, name));
    return nullptr;
}

wasm_trap_t* host_gui_disconnect_event(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs,
                                       wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host || nargs < 1) return nullptr;
    gui_i32(results, nresults, c.host->disconnect(args[0].of.i32));
    return nullptr;
}

wasm_trap_t* host_gui_capture_focus(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs,
                                    wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host || nargs < 1) return nullptr;
    gui_i32(results, nresults, c.host->capture_focus(args[0].of.i32));
    return nullptr;
}

wasm_trap_t* host_gui_release_focus(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs,
                                    wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host || nargs < 1) return nullptr;
    gui_i32(results, nresults, c.host->release_focus(args[0].of.i32));
    return nullptr;
}

wasm_trap_t* host_gui_is_focused(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs,
                                 wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host || nargs < 1) return nullptr;
    bool focused = false;
    const int32_t rc = c.host->is_focused(args[0].of.i32, &focused);
    gui_i32(results, nresults, rc != 0 ? rc : (focused ? 1 : 0));
    return nullptr;
}

wasm_trap_t* host_gui_tween_f32(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs,
                                wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host) return nullptr;
    if (nargs < 4) { gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidArg)); return nullptr; }
    std::string prop;
    const gui::GuiScriptError pe = gui_resolve_prop(c.host, args[0].of.i32, args[1].of.i32, prop);
    if (pe != gui::GuiScriptError::Ok) { gui_i32(results, nresults, gui_code(pe)); return nullptr; }
    gui_i32(results, nresults, c.host->tween_number(args[0].of.i32, prop,
                                                    static_cast<double>(args[2].of.f32),
                                                    static_cast<double>(args[3].of.f32)));
    return nullptr;
}

wasm_trap_t* host_gui_tween_color(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs,
                                  wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host) return nullptr;
    if (nargs < 6) { gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidArg)); return nullptr; }
    std::string prop;
    const gui::GuiScriptError pe = gui_resolve_prop(c.host, args[0].of.i32, args[1].of.i32, prop);
    if (pe != gui::GuiScriptError::Ok) { gui_i32(results, nresults, gui_code(pe)); return nullptr; }
    gui::GuiColor3 col{args[2].of.f32, args[3].of.f32, args[4].of.f32};
    gui_i32(results, nresults, c.host->tween_color(args[0].of.i32, prop, col,
                                                   static_cast<double>(args[5].of.f32)));
    return nullptr;
}

wasm_trap_t* host_gui_tween_udim2(void* env, wasmtime_caller_t*, const wasmtime_val_t* args, size_t nargs,
                                  wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host) return nullptr;
    if (nargs < 7) { gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidArg)); return nullptr; }
    std::string prop;
    const gui::GuiScriptError pe = gui_resolve_prop(c.host, args[0].of.i32, args[1].of.i32, prop);
    if (pe != gui::GuiScriptError::Ok) { gui_i32(results, nresults, gui_code(pe)); return nullptr; }
    gui::GuiUDim2 v;
    v.x = {args[2].of.f32, args[3].of.f32};
    v.y = {args[4].of.f32, args[5].of.f32};
    gui_i32(results, nresults, c.host->tween_value(args[0].of.i32, prop,
                                                   gui::GuiValue::make_udim2(v),
                                                   static_cast<double>(args[6].of.f32)));
    return nullptr;
}

// env.gui_poll_event(ptr, cap) -> bytes written (0 = empty queue) or -code.
// Writes a JSON object: {handle,name,button,x,y,scroll_delta,text,property,tick}.
wasm_trap_t* host_gui_poll_event(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args,
                                 size_t nargs, wasmtime_val_t* results, size_t nresults) {
    gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidState));
    GuiCall c = gui_begin(env);
    if (!c.host) return nullptr;
    if (nargs < 2) { gui_i32(results, nresults, gui_code(gui::GuiScriptError::InvalidArg)); return nullptr; }
    gui::GuiScriptEvent se;
    if (!c.host->pop_event(se)) { gui_i32(results, nresults, 0); return nullptr; }
    crumblt::json::Value obj = crumblt::json::Value::make_object();
    obj["handle"] = crumblt::json::Value::make_integer(se.handle);
    obj["name"] = crumblt::json::Value::make_string(se.name);
    obj["button"] = crumblt::json::Value::make_integer(se.button);
    obj["x"] = crumblt::json::Value::make_number(se.x);
    obj["y"] = crumblt::json::Value::make_number(se.y);
    obj["scroll_delta"] = crumblt::json::Value::make_number(se.scroll_delta);
    obj["text"] = crumblt::json::Value::make_string(se.text);
    obj["property"] = crumblt::json::Value::make_string(se.property);
    obj["tick"] = crumblt::json::Value::make_integer(se.tick);
    const std::string js = obj.dump();
    const uint32_t cap = static_cast<uint32_t>(args[1].of.i32);
    if (js.size() > cap) {
        gui_i32(results, nresults, gui_code(gui::GuiScriptError::Limit));
        return nullptr;
    }
    gui_i32(results, nresults, gui_write_string(caller, static_cast<uint32_t>(args[0].of.i32), cap, js));
    return nullptr;
}

} // namespace crumblt::wasm::host_abi

