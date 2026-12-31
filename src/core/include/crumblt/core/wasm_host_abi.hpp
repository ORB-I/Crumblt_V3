#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <wasmtime.h>
#include "crumblt/core/wasm_sandbox.hpp"
namespace crumblt::wasm::host_abi {
wasm_trap_t* host_set_transform(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_spawn_prop(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_get_local_user(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_get_users(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_get_owned_count(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_get_owned_entity(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_get_entity_x(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_get_entity_y(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_get_entity_z(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
// Scripting API v2 WASM parity (section 7).
wasm_trap_t* host_call_script(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_require(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
// ABI v2: structured logging and host ABI version handshake.
wasm_trap_t* host_log(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_api_version(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
// M1 runtime parity: deterministic clock, bounded JSON text canonicalisation,
// and shared-world raycast (struct-passing via guest memory).
wasm_trap_t* host_clock_ms(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_clock_seconds(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_json_encode(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_json_decode(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_raycast(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
// M2 remotes: subject to the "remotes" capability. Handles are remote entity
// ids returned by connect(); payloads are JSON text in guest memory.
wasm_trap_t* host_remote_connect(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_remote_disconnect(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_remote_fire(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_remote_invoke(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_remote_invoke_server(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_remote_invoke_client(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
// M4 avatar scripting parity (B7). Reads require avatar_read; appearance
// mutation requires avatar_write; animation requires avatar_animate. Handles
// are entity ids resolved through the host registry with generation checks.
// Strings are UTF-8 in guest memory; getters write into a caller-provided
// buffer and return bytes written, or -1 on error. Mutations return 1 on
// success, 0 on missing clip / rate limit; capability, ownership and invalid
// argument errors trap with ERR_* messages. Client contexts may only affect
// their local or owned avatar.
wasm_trap_t* host_avatar_exists(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_get_model(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_get_model_hash(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_get_scale(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_get_height(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_get_color(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_get_clip(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_get_clip_time(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_get_speed(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_get_loop(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_get_paused(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_get_state(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_get_authority(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_get_queued_clip(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_get_clip_count(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_get_clip_name(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_has_clip(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_get_joint_count(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_get_joint_name(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_get_joint_pos(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_set_model(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_set_model_hash(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_set_scale(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_set_height(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_set_color(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_play_clip(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_stop_clip(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_queue_clip(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_set_locomotion_clip(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_set_clip_time(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_set_paused(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_set_loop(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_set_speed(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_set_crossfade(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
wasm_trap_t* host_avatar_set_authority(void* env, wasmtime_caller_t* caller, const wasmtime_val_t* args, size_t nargs, wasmtime_val_t* results, size_t nresults);
} // namespace crumblt::wasm::host_abi
