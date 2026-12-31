#include <iostream>
#include <iomanip>
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <string>
#include <sstream>
#include <chrono>
#include <thread>
#include <random>
#include <csignal>
#include <atomic>
#include <cmath>
#include <vector>
#include <deque>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <filesystem>
#include <system_error>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <timeapi.h>
#endif

#include "crumblt/core/net_ws.hpp"
#include <SDL3/SDL.h>
#include <SDL3/SDL_opengl.h>
#include <GL/gl.h>
#include <GL/glu.h>

#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_opengl3.h"

#include "crumblt/core/room_state.hpp"
#include "crumblt/core/ecs.hpp"
#include "crumblt/core/logger.hpp"
#include "crumblt/core/assets.hpp"
#include "crumblt/core/aa_gl.hpp"
#include "crumblt/core/physics.hpp"
#include "crumblt/core/avatar_animation.hpp"
#include "crumblt/core/avatar_render.hpp"
#include "crumblt/core/identity.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/auth.hpp"
#include "crumblt/core/json.hpp"
#include "crumblt/core/http_client.hpp"
#include "crumblt/core/client_script_runtime.hpp"
#include "crumblt/core/gui_render.hpp"

#include "join_menu.hpp"
#include "client_world.hpp"
#include "client_render.hpp"
#include "client_session.hpp"

namespace crumblt::client_world {
std::atomic<bool> g_running{true};
namespace {
    struct InterpTransformSample {
        std::chrono::steady_clock::time_point time;
        crumblt::math::Vec3 position;
        crumblt::math::Quat rotation;
        crumblt::math::Vec3 scale;
    };

    struct EntityInterpState {
        InterpTransformSample prev;
        InterpTransformSample curr;
        bool has_prev{false};
    };

    struct ClientCamera {
        crumblt::math::Vec3 pos{0.0f, 7.0f, 14.0f};
        crumblt::math::Vec3 target{0.0f, 1.0f, 4.0f};
    };

    crumblt::math::Vec3 client_cross3(const crumblt::math::Vec3& a,
                                      const crumblt::math::Vec3& b) {
        return crumblt::math::Vec3(
            a.y * b.z - a.z * b.y,
            a.z * b.x - a.x * b.z,
            a.x * b.y - a.y * b.x);
    }

    // Right-drag orbit using Studio's yaw/pitch look math, but pivoting around
    // the supplied point (the local player): the look direction rotates and
    // the eye stays on a sphere around the pivot at a fixed distance.
    void client_camera_orbit(ClientCamera& camera, const crumblt::math::Vec3& pivot,
                             float delta_x, float delta_y) {
        const crumblt::math::Vec3 offset = pivot - camera.pos;
        const float distance = std::max(0.5f, offset.length());
        const crumblt::math::Vec3 forward = offset.length() > 1e-5f
            ? offset.normalized() : crumblt::math::Vec3(0.0f, 0.0f, -1.0f);
        float yaw = std::atan2(-forward.x, -forward.z);
        float pitch = std::asin(std::max(-1.0f, std::min(1.0f, forward.y)));
        constexpr float kLookSensitivity = 0.0045f;
        yaw -= delta_x * kLookSensitivity;
        pitch = std::max(-1.5f, std::min(1.5f, pitch - delta_y * kLookSensitivity));
        const float cos_pitch = std::cos(pitch);
        const crumblt::math::Vec3 look_dir(
            -cos_pitch * std::sin(yaw),
            std::sin(pitch),
            -cos_pitch * std::cos(yaw));
        camera.target = pivot;
        camera.pos = pivot - look_dir * distance;
    }

    // Shared helpers live in crumblt::physics (nlerp_rotation,
    // smooth_damp_position) so client and Studio interpolate identically.
} // namespace

static void send_chat_message(ENetPeer* peer, ENetHost* client, const std::string& sender, const std::string& text) {
    if (!peer || !client) return;
    using crumblt::json::Value;
    Value msg = Value::make_object();
    msg["type"] = Value::make_string("chat_message");
    msg["sender"] = Value::make_string(sender);
    msg["text"] = Value::make_string(text);
    std::string json_str = msg.dump();
    ENetPacket* p = enet_packet_create(json_str.data(), json_str.size() + 1, ENET_PACKET_FLAG_RELIABLE);
    enet_peer_send(peer, 0, p);
    enet_host_flush(client);
}

static int64_t wall_clock_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

static void send_player_input(ENetPeer* peer, ENetHost* client, uint32_t entity_id,
                              const std::string& user_id, const crumblt::math::Vec3& pos,
                              bool jump = false, int64_t sent_ms = 0, uint64_t seq = 0,
                              const crumblt::math::Vec3* move_delta_in = nullptr) {
    if (!peer || !client) return;
    using crumblt::json::Value;
    Value msg = Value::make_object();
    msg["type"] = Value::make_string("player_input");
    msg["entity_id"] = Value::make_integer(entity_id);
    msg["user_id"] = Value::make_string(user_id);
    Value arr = Value::make_array();
    arr.push_back(Value::make_number(pos.x));
    arr.push_back(Value::make_number(pos.y));
    arr.push_back(Value::make_number(pos.z));
    msg["position"] = std::move(arr);
    if (jump) msg["jump"] = Value::make_bool(true);
    if (sent_ms > 0) msg["sent_ms"] = Value::make_integer(sent_ms);
    if (seq > 0) msg["seq"] = Value::make_unsigned(seq);
    // Phase 2b: relative horizontal displacement for this input (dx,dz).
    // New servers apply it authoritatively and ack it; old servers ignore
    // the field and use the absolute position chase path.
    // Always include move_delta when provided, even when zero: a standing
    // jump has no horizontal displacement, and omitting the field left the
    // server in chase mode where the jump ack/arc diverged (rubber-band).
    if (move_delta_in) {
        Value md = Value::make_array();
        md.push_back(Value::make_number(move_delta_in->x));
        md.push_back(Value::make_number(move_delta_in->z));
        msg["move_delta"] = std::move(md);
    }
    std::string json_str = msg.dump();
    ENetPacket* p = enet_packet_create(json_str.data(), json_str.size() + 1, ENET_PACKET_FLAG_RELIABLE);
    enet_peer_send(peer, 0, p);
    enet_host_flush(client);
}

static void send_resync_request(ENetPeer* peer, ENetHost* client, uint32_t entity_id, uint64_t have_tick) {
    if (!peer || !client) return;
    std::ostringstream ss;
    ss << "{\n"
       << "  \"type\": \"resync_request\",\n"
       << "  \"entity_id\": " << entity_id << ",\n"
       << "  \"have_tick\": " << have_tick << "\n"
       << "}\n";
    std::string json_str = ss.str();
    ENetPacket* p = enet_packet_create(json_str.data(), json_str.size() + 1, ENET_PACKET_FLAG_RELIABLE);
    enet_peer_send(peer, 0, p);
    enet_host_flush(client);
}

// ============================================================================
// Stepwise runtime (shared by Qt client and the legacy SDL/ImGui + headless loop)
// ============================================================================
struct WorldRuntime::Impl {
    struct PendingInput {
        uint64_t seq{0};
        crumblt::math::Vec3 delta;      // intended horizontal delta for this input
        bool jump{false};
        float dt{0.016f};
        crumblt::physics::PlayerBody body_after;
    };

    client_session::SessionState& session;
    WorldParams params;
    ENetHost* client{nullptr};
    ENetPeer* peer{nullptr};
    uint32_t my_entity_id{0};
    std::string my_user_id;
    std::string client_name;
    std::string face_label;
    std::string room_label;
    Registry& client_registry;
    WorldSnapshot& current_snapshot;
    int& received_count;
    int& dropped_count;
    int& processed_count;

    std::unique_ptr<client_script::ClientScriptRuntime> client_scripts;
    std::mt19937 rng;
    std::uniform_real_distribution<float> dist{0.0f, 1.0f};

    uint64_t input_seq{0};
    std::deque<PendingInput> pending_inputs;
    crumblt::math::Vec3 send_accum_delta{0.0f, 0.0f, 0.0f};
    bool send_accum_jump{false};
    uint64_t send_accum_seq{0};
    uint64_t last_acked_seq{0};
    bool reconcile_active{false};
    uint64_t reconcile_count{0};
    double reconcile_err_sum{0.0};
    double reconcile_err_max{0.0};
    double reconcile_snap_sum{0.0};
    double reconcile_snap_max{0.0};
    uint64_t reconcile_big_count{0};
    std::chrono::steady_clock::time_point last_probe_time{std::chrono::steady_clock::now()};
    float probe_sign{1.0f};
    int probe_steps{0};
    std::unordered_map<uint32_t, uint64_t> last_seen_input_seq;
    std::vector<double> latency_samples_ms;

    crumblt::math::Vec3 player_pos{0.0f, crumblt::physics::kPlayerGroundY, 4.0f};
    ClientCamera camera;
    crumblt::physics::PlayerBody player_body;
    // Native Jolt world for local prediction/reconciliation: static + dynamic
    // colliders synced from the client registry, capsule stepped against them.
    crumblt::physics::PhysicsWorld client_physics;
    crumblt::math::Vec3 player_render_pos{0.0f, crumblt::physics::kPlayerGroundY, 4.0f};
    bool player_render_pos_init{false};
    crumblt::math::Vec3 camera_follow_anchor{player_render_pos};
    bool space_was_down{false};
    int wasd_step{0};
    std::chrono::steady_clock::time_point last_input_time{std::chrono::steady_clock::now()};
    std::chrono::steady_clock::time_point last_input_log_time{};
    std::chrono::steady_clock::time_point last_frame_time{std::chrono::steady_clock::now()};
    std::chrono::steady_clock::time_point joined_at{std::chrono::steady_clock::now()};
    std::chrono::steady_clock::time_point client_start_time{std::chrono::steady_clock::now()};
    const std::chrono::microseconds frame_interval{16667}; // 60 Hz cap
    std::chrono::steady_clock::time_point next_frame_deadline{std::chrono::steady_clock::now()};

    // TEMP per-frame diagnostics (requested investigation only).
    bool diag_started{false};
    bool diag_finished{false};
    int diag_snapshot_apply_count{0};
    int diag_frame_count{0};
    std::chrono::steady_clock::time_point diag_start_time{std::chrono::steady_clock::now()};
    std::chrono::steady_clock::time_point diag_last_snapshot_time{std::chrono::steady_clock::now()};
    double raw_frame_dt_ms{0.0};
    crumblt::math::Vec3 diag_server_pos{0.0f, 0.0f, 0.0f};
    crumblt::math::Vec3 diag_render_pos{0.0f, 0.0f, 0.0f};
    bool diag_have_server_pos{false};
    bool diag_have_render_pos{false};

    bool resync_pending{false};
    std::chrono::steady_clock::time_point resync_pending_since{std::chrono::steady_clock::now()};
    uint64_t resync_requested_count{0};
    uint64_t delta_applied_count{0};
    uint64_t keyframe_applied_count{0};
    uint64_t delta_bytes_applied{0};
    uint64_t delta_stale_count{0};
    uint64_t keyframe_stale_count{0};

    static constexpr std::chrono::milliseconds kInterpDelay{50};
    static constexpr float kLocalServerCorrection = 0.10f;
    std::unordered_map<uint32_t, EntityInterpState> entity_interp;

    bool leave_to_menu{false};
    bool quit_app{false};
    bool stopped{false};

    WorldSnapshot render_snapshot;
    // M4 avatar rendering state.
    uint32_t avatar_frame_id{0};
    crumblt::math::Vec3 local_avatar_vel{0.0f, 0.0f, 0.0f};
    crumblt::math::Vec3 local_avatar_prev_pos{0.0f, 0.0f, 0.0f};
    bool local_avatar_prev_pos_valid{false};
    std::chrono::steady_clock::time_point local_avatar_prev_time{};
    WorldOverlayState overlay;
    std::vector<WorldChatMessage> chat_log;
    // M5 GUI: GL painter for PlayerGui + last render size (device pixels)
    // used to map host pointer coordinates into the virtual canvas.
    crumblt::gui::GuiRenderer gui_renderer;
    int gui_view_w{1600};
    int gui_view_h{900};

    Impl(client_session::SessionState& s, const WorldParams& p)
        : session(s), params(p),
          client_registry(s.registry), current_snapshot(s.snapshot),
          received_count(s.received_count), dropped_count(s.dropped_count),
          processed_count(s.processed_count) {}

    bool init();
    bool step(const WorldInput& input, bool allow_gameplay_input);
    void render(int width, int height);
    void finish_frame(bool pace);
    WorldExit stop_and_exit();
    void send_chat(const std::string& text);
    void gui_set_view_size(int width, int height);
    crumblt::gui::GuiVec2 gui_virtual_from_screen(float x, float y) const;

    void apply_authoritative_snapshot();
    void observe_latency(const crumblt::ecs::EntitySnapshot& entity);
    void push_interp_transform(uint32_t id, const crumblt::ecs::Transform& tf,
                               std::chrono::steady_clock::time_point when);
    void correct_local_toward_server();
};

void WorldRuntime::Impl::apply_authoritative_snapshot() {
    auto local_ids = client_scripts->local_entity_ids();
    if (!local_ids.empty()) {
        current_snapshot.apply_to_preserving_server_only(client_registry, local_ids);
    } else {
        current_snapshot.apply_to(client_registry);
    }
    client_scripts->sync(current_snapshot);
}

void WorldRuntime::Impl::observe_latency(const crumblt::ecs::EntitySnapshot& entity) {
    if (!entity.has_avatar || entity.avatar.last_input_sent_ms <= 0 ||
        entity.avatar.last_input_seq == 0) {
        return;
    }
    if (entity.id == my_entity_id) return; // remote avatar only
    auto& seen_seq = last_seen_input_seq[entity.id];
    if (entity.avatar.last_input_seq <= seen_seq) return;
    seen_seq = entity.avatar.last_input_seq;
    const int64_t recv_ms = wall_clock_ms();
    int64_t latency_ms = recv_ms - entity.avatar.last_input_sent_ms;
    if (latency_ms < 0) latency_ms = 0;
    latency_samples_ms.push_back(static_cast<double>(latency_ms));
    std::ostringstream ls;
    ls << "[Latency] remote_avatar=" << entity.avatar.username
       << " entity=" << entity.id
       << " seq=" << entity.avatar.last_input_seq
       << " sent_ms=" << entity.avatar.last_input_sent_ms
       << " recv_ms=" << recv_ms
       << " latency_ms=" << latency_ms;
    std::cout << ls.str() << "\n";
    crumblt::log::info(current_snapshot.tick, static_cast<int32_t>(entity.id),
        static_cast<int32_t>(my_entity_id), "LatencyProbe", ls.str());
}

void WorldRuntime::Impl::push_interp_transform(uint32_t id, const crumblt::ecs::Transform& tf,
                                               std::chrono::steady_clock::time_point when) {
    if (id == my_entity_id) return; // local avatar renders from prediction
    auto& state = entity_interp[id];
    InterpTransformSample sample{when, tf.position, tf.rotation, tf.scale};
    if (!state.has_prev) {
        state.prev = sample;
        state.curr = sample;
        state.has_prev = true;
    } else {
        state.prev = state.curr;
        state.curr = sample;
    }
}

void WorldRuntime::Impl::correct_local_toward_server() {
    const crumblt::ecs::EntitySnapshot* mine = nullptr;
    for (const auto& entity : current_snapshot.entities) {
        if (entity.id == my_entity_id && entity.has_transform) { mine = &entity; break; }
    }
    if (!mine) return;
    const uint64_t acked = mine->has_avatar ? mine->avatar.acked_input_seq : 0;
    if (acked > 0 && acked >= last_acked_seq && !pending_inputs.empty()) {
        // Phase 2b reconciliation: authoritative rewind + replay.
        const crumblt::math::Vec3 auth_pos = mine->transform.position;
        const double pre_err = (auth_pos - player_pos).length();
        // Replay position starts at the authoritative transform. Body
        // state restarts from grounded-at-auth estimate: vertical
        // velocity is not replicated; replays are short (RTT-scale) so
        // the grounded snap dominates in grounded play, and jump
        // replays re-derive velocity from the jump flag.
        crumblt::math::Vec3 replay_pos = auth_pos;
        crumblt::physics::PlayerBody replay_body;
        const bool auth_grounded = mine->has_avatar ? mine->avatar.is_grounded : true;
        replay_body.grounded = auth_grounded;
        // Seed vertical velocity from the last acked input's predicted
        // body. Restarting vy=0 mid-arc made every snapshot re-fall
        // from rest (visible snap/teleport while airborne).
        for (const auto& pend : pending_inputs) {
            if (pend.seq > acked) break;
            replay_body.vertical_velocity = pend.body_after.vertical_velocity;
            replay_body.grounded = pend.body_after.grounded;
        }
        if (auth_grounded) {
            replay_body.grounded = true;
            replay_body.vertical_velocity = 0.0f;
        } else {
            replay_body.grounded = false;
        }
        const crumblt::math::Vec3 gravity = crumblt::physics::world_gravity(client_registry);
        client_physics.sync(client_registry);
        for (const auto& pend : pending_inputs) {
            if (pend.seq <= acked) continue;
            client_physics.step_capsule(replay_body, replay_pos, gravity, pend.dt,
                                        pend.jump, pend.delta);
        }
        const double post_err = (replay_pos - player_pos).length();
        player_pos = replay_pos;
        player_body = replay_body;
        last_acked_seq = acked;
        reconcile_active = true;
        ++reconcile_count;
        reconcile_err_sum += post_err;
        reconcile_err_max = std::max(reconcile_err_max, post_err);
        reconcile_snap_sum += pre_err;
        reconcile_snap_max = std::max(reconcile_snap_max, pre_err);
        if (pre_err > 0.25) ++reconcile_big_count;
        while (!pending_inputs.empty() && pending_inputs.front().seq <= acked) pending_inputs.pop_front();
        return;
    }
    if (reconcile_active) {
        // Acks stopped arriving (old server / dropped): keep last
        // reconciled state, clear stale buffer to bound replay cost.
        reconcile_active = false;
    }
    // Legacy fallback (no ack yet): gentle 10% blend toward server.
    const crumblt::math::Vec3 error = mine->transform.position - player_pos;
    const float error_len = error.length();
    if (error_len < 1e-5f) return;
    crumblt::math::Vec3 correction = error * kLocalServerCorrection;
    const float max_correction = 0.5f;
    const float correction_len = correction.length();
    if (correction_len > max_correction && correction_len > 1e-5f) {
        correction = correction * (max_correction / correction_len);
    }
    player_pos = player_pos + correction;
}

bool WorldRuntime::Impl::init() {
    client = session.host;
    peer = session.peer;
    my_entity_id = session.entity_id;
    my_user_id = session.user_id;
    client_name = session.username.empty() ? params.client_name : session.username;
    face_label = !params.face_name.empty() ? params.face_name
        : (!session.face_name.empty() ? session.face_name : session.user_id);
    room_label = session.resolved_room_id.empty() ? session.room_id : session.resolved_room_id;
    rng.seed(1337 + static_cast<uint32_t>(std::hash<std::string>{}(client_name)));

    client_scripts = std::make_unique<client_script::ClientScriptRuntime>(client_registry, my_entity_id);
    client_scripts->set_physics_world(&client_physics);
    gui_view_w = params.win_width > 0 ? params.win_width : 1600;
    gui_view_h = params.win_height > 0 ? params.win_height : 900;
    client_scripts->gui_runtime().set_viewport(static_cast<float>(gui_view_w),
                                               static_cast<float>(gui_view_h), 1.0f);
    if (std::filesystem::exists("assets")) gui_renderer.set_asset_root("assets");
    // M5: apply the room StarterGui document received during the handshake
    // (ui_sync) into the local PlayerGui before client scripts start.
    if (session.has_starter_gui && !session.starter_gui_json.empty()) {
        std::string gerr;
        if (!client_scripts->apply_room_ui(session.starter_gui_json, &gerr)) {
            crumblt::log::warn(current_snapshot.tick, static_cast<int32_t>(my_entity_id), -1,
                "ClientGUI", "Room StarterGui rejected: " + gerr);
        }
    }
    // M2 remotes transport: reliable hint -> control channel 0, unreliable ->
    // channel 1 (same split as snapshot deltas).
    client_scripts->set_remote_transport([this](const std::string& json, bool reliable) {
        if (!peer || !client) return;
        ENetPacket* pkt = enet_packet_create(json.data(), json.size() + 1,
            reliable ? ENET_PACKET_FLAG_RELIABLE : ENET_PACKET_FLAG_UNSEQUENCED);
        enet_peer_send(peer, reliable ? 0 : 1, pkt);
        enet_host_flush(client);
    });

    // Start the local capsule from the authoritative avatar position carried in
    // the post-join snapshot so client prediction and server physics agree.
    for (const auto& entity : current_snapshot.entities) {
        if (entity.id == my_entity_id && entity.has_transform) {
            player_pos = entity.transform.position;
            if (player_pos.y < crumblt::physics::kCapsuleHalfHeight) {
                player_pos.y = crumblt::physics::kPlayerGroundY;
            }
            break;
        }
    }
    // The local player is the camera's pivot and follow anchor. Start from
    // the previous eye offset (0,6,10) relative to the spawn position.
    camera.target = player_pos;
    camera.pos = player_pos + crumblt::math::Vec3(0.0f, 6.0f, 10.0f);
    player_body.grounded = true;
    player_render_pos = player_pos;
    camera_follow_anchor = player_render_pos;

    {
        const auto seed_time = std::chrono::steady_clock::now();
        for (const auto& entity : current_snapshot.entities) {
            if (entity.has_transform) {
                push_interp_transform(entity.id, entity.transform, seed_time);
            }
        }
    }
    joined_at = std::chrono::steady_clock::now();
    client_start_time = joined_at;
    last_frame_time = joined_at;
    last_input_time = joined_at;
    next_frame_deadline = joined_at;
    diag_start_time = joined_at;
    diag_last_snapshot_time = joined_at;

    std::cout << "[" << client_name << "] Spawned Local Player Avatar Entity ID "
              << my_entity_id << " at initial position [" << player_pos.x << ", "
              << player_pos.y << ", " << player_pos.z << "]\n";
    crumblt::log::info(current_snapshot.tick, static_cast<int32_t>(my_entity_id),
        static_cast<int32_t>(my_entity_id), "ClientPresence",
        "Joined room " + room_label + " as " + face_label + " at [" +
        std::to_string(player_pos.x) + ", " + std::to_string(player_pos.y) + ", " +
        std::to_string(player_pos.z) + "]");

    if (!params.initial_chat.empty()) {
        if (peer && client) send_chat_message(peer, client, client_name, params.initial_chat);
        chat_log.push_back({client_name, params.initial_chat});
        std::cout << "[" << client_name << "] Dispatched initial chat message: \""
                  << params.initial_chat << "\"\n";
        crumblt::log::info(current_snapshot.tick, static_cast<int32_t>(my_entity_id), -1,
            "ClientChat", "Sent chat: " + params.initial_chat);
    }

    const bool gui = !params.headless && params.window && params.gl_context;
    const bool qt_gui = !params.window && !params.headless; // Qt shell: GL context is the widget's
    if (gui || qt_gui) {
        std::cout << "\n=======================================================\n";
        std::cout << " CONTROLS:\n";
        std::cout << "  - WASD / Arrow Keys : Move avatar\n";
        std::cout << "  - Space             : Jump (gravity pulls the avatar to the ground)\n";
        std::cout << "  - Esc               : Open/close the in-game menu\n";
        std::cout << "  - '/' or Enter      : Open text chat\n";
        std::cout << "  - Leave Room button : Disconnect and return to the join menu\n";
        std::cout << "=======================================================\n\n";
    }
    overlay.room_label = room_label;
    overlay.face_label = face_label;
    overlay.entity_id = my_entity_id;
    return true;
}

void WorldRuntime::Impl::send_chat(const std::string& text) {
    if (text.empty()) return;
    if (peer && client) send_chat_message(peer, client, client_name, text);
    chat_log.push_back({client_name, text});
    crumblt::log::info(current_snapshot.tick, static_cast<int32_t>(my_entity_id), -1,
        "ClientChat", "Sent chat: " + text);
}

bool WorldRuntime::Impl::step(const WorldInput& input, bool allow_gameplay_input) {
    using crumblt::json::Value;
    auto frame_now = std::chrono::steady_clock::now();
    raw_frame_dt_ms = std::chrono::duration<double, std::milli>(frame_now - last_frame_time).count();
    if (!diag_started && !diag_finished && processed_count > 0) {
        diag_started = true;
        diag_start_time = frame_now;
        diag_last_snapshot_time = frame_now;
        diag_snapshot_apply_count = 0;
        diag_frame_count = 0;
    }
    if (params.duration_seconds > 0) {
        auto total_elapsed = std::chrono::duration_cast<std::chrono::seconds>(
            frame_now - client_start_time).count();
        if (total_elapsed >= params.duration_seconds) {
            std::cout << "[" << client_name << "] Duration limit reached ("
                      << params.duration_seconds << "s). Disconnecting...\n";
            quit_app = true;
            return false;
        }
    }
    float dt = std::chrono::duration<float>(frame_now - last_frame_time).count();
    last_frame_time = frame_now;
    if (dt > 0.1f) dt = 0.1f;

    // 1. Gameplay input supplied by the host (keys are gated by the host so
    //    an open menu or chat box never moves the avatar).
    crumblt::math::Vec3 move_delta(0.0f, 0.0f, 0.0f);
    bool jump_requested = false;
    const float move_speed = 5.0f;
    if (allow_gameplay_input) {
        if (input.orbit_dx != 0.0f || input.orbit_dy != 0.0f) {
            client_camera_orbit(camera, player_pos, input.orbit_dx, input.orbit_dy);
        }
        const crumblt::math::Vec3 look = (camera.target - camera.pos).normalized();
        crumblt::math::Vec3 flat_forward(look.x, 0.0f, look.z);
        if (flat_forward.length() < 1e-4f) {
            flat_forward = crumblt::math::Vec3(0.0f, 0.0f, -1.0f);
        }
        flat_forward = flat_forward.normalized();
        crumblt::math::Vec3 flat_right = client_cross3(
            flat_forward, crumblt::math::Vec3(0.0f, 1.0f, 0.0f));
        if (flat_right.length() < 1e-4f) {
            flat_right = crumblt::math::Vec3(1.0f, 0.0f, 0.0f);
        }
        flat_right = flat_right.normalized();
        if (input.forward) {
            move_delta = move_delta + flat_forward * (move_speed * dt);
        }
        if (input.backward) {
            move_delta = move_delta - flat_forward * (move_speed * dt);
        }
        if (input.left) {
            move_delta = move_delta - flat_right * (move_speed * dt);
        }
        if (input.right) {
            move_delta = move_delta + flat_right * (move_speed * dt);
        }
        if (input.jump_held && !space_was_down) {
            jump_requested = true;
        }
        space_was_down = input.jump_held;
    }

    // Simulated WASD step for test/automated execution.
    if (params.simulate_wasd && processed_count > 0) {
        if (wasd_step < 5) {
            wasd_step++;
            move_delta.x += 0.5f;
            move_delta.z -= 0.75f;
            std::cout << "[" << client_name << "] [WASD Input Triggered] Step " << wasd_step
                      << " -> Local Player Pos: [" << (player_pos.x + move_delta.x) << ", "
                      << player_pos.y << ", " << (player_pos.z + move_delta.z) << "]\n";
        }
    }

    // Continuous movement probe for headless latency measurement under
    // simulated packet loss. Oscillates near spawn so it stays in-bounds.
    if (params.latency_probe && processed_count > 0) {
        const auto probe_now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::milliseconds>(
                probe_now - last_probe_time).count() >= 100) {
            last_probe_time = probe_now;
            ++probe_steps;
            if (probe_steps % 4 == 0) probe_sign = -probe_sign;
            move_delta.x += 0.30f * probe_sign;
        }
    }

    // Local capsule physics in the native Jolt world against static and
    // unanchored (dynamic) colliders.
    if (processed_count > 0) {
        const crumblt::math::Vec3 gravity = crumblt::physics::world_gravity(client_registry);
        client_physics.sync(client_registry);
        const crumblt::math::Vec3 before = player_pos;
        client_physics.step_capsule(player_body, player_pos, gravity, dt, jump_requested,
                                    move_delta);
        const bool moved = (player_pos - before).length() > 1e-4f ||
                           jump_requested || move_delta.length() > 1e-4f;
        if (params.simulate_wasd && wasd_step > 0 && move_delta.length() > 1e-4f) {
            std::ostringstream ss;
            ss << std::fixed << std::setprecision(3)
               << "[" << client_name << "] [WASD Physics] Step " << wasd_step
               << " -> Local Player Pos: [" << player_pos.x << ", " << player_pos.y
               << ", " << player_pos.z << "]\n";
            std::cout << ss.str();
        }
        if (moved) {
            // Record EVERY predicted step (seq per step) so replay after
            // an ack reproduces prediction exactly; wire sends are
            // throttled below and carry the accumulated delta.
            const uint64_t seq = ++input_seq;
            // Actual displacement this frame (post-collision) is
            // what the server can authoritatively reproduce.
            const crumblt::math::Vec3 actual_delta(player_pos.x - before.x, 0.0f,
                                                    player_pos.z - before.z);
            pending_inputs.push_back(PendingInput{seq, actual_delta, jump_requested, dt, player_body});
            if (pending_inputs.size() > 512) pending_inputs.pop_front();
            send_accum_delta.x += actual_delta.x;
            send_accum_delta.z += actual_delta.z;
            if (jump_requested) send_accum_jump = true;
            send_accum_seq = seq;
            auto now = std::chrono::steady_clock::now();
            // Keep fresh targets flowing at least once per 60 Hz frame
            // while moving. Jump packets bypass the throttle: a throttled-away
            // jump edge was lost forever and reconcile teleported the player
            // back to the ground (rubber-band).
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_input_time).count() >= 15 ||
                send_accum_jump) {
                last_input_time = now;
                const int64_t sent_ms = wall_clock_ms();
                const uint64_t ack_seq = send_accum_seq;
                send_player_input(peer, client, my_entity_id, my_user_id, player_pos,
                                  send_accum_jump, sent_ms, ack_seq, &send_accum_delta);
                send_accum_delta = crumblt::math::Vec3(0.0f, 0.0f, 0.0f);
                send_accum_jump = false;
                const uint64_t seq_log = ack_seq;
                // Sends run at frame cadence; keep the flushed input log
                // at the previous 30 ms cadence so logging cannot stall
                // the render frame every tick.
                if (now - last_input_log_time >= std::chrono::milliseconds(30)) {
                    last_input_log_time = now;
                    crumblt::log::info(current_snapshot.tick, static_cast<int32_t>(my_entity_id),
                        static_cast<int32_t>(my_entity_id), "ClientInput",
                        "Sent player_input seq=" + std::to_string(seq_log) +
                        " sent_ms=" + std::to_string(sent_ms) +
                        " position=[" + std::to_string(player_pos.x) + ", " +
                        std::to_string(player_pos.y) + ", " + std::to_string(player_pos.z) + "]");
                }
            }
        }
    }

    // 2. Process ENet network events. Demo/offline sessions have no peer.
    ENetEvent event;
    while (peer && client && enet_host_service(client, &event, 0) > 0) {
        switch (event.type) {
            case ENET_EVENT_TYPE_RECEIVE: {
                received_count++;
                const bool is_late_join_sync = (event.channelID == 0);
                if (!is_late_join_sync && dist(rng) < params.simulated_loss_rate) {
                    dropped_count++;
                    std::cout << "[" << client_name << "] [SIMULATED PACKET DROP] Dropped snapshot #"
                              << received_count << " (Total Dropped: " << dropped_count
                              << "/" << received_count << ")\n";
                    crumblt::log::warn(current_snapshot.tick, static_cast<int32_t>(my_entity_id), -1,
                        "ClientReplication", "Dropped delta packet #" + std::to_string(received_count) +
                        " (total dropped " + std::to_string(dropped_count) + "/" +
                        std::to_string(received_count) + ")");
                    enet_packet_destroy(event.packet);
                    break;
                }

                std::string payload(reinterpret_cast<char*>(event.packet->data), event.packet->dataLength);
                if (!crumblt::ecs::is_binary_snapshot_payload(payload)) {
                    while (!payload.empty() && payload.back() == '\0') payload.pop_back();
                }
                enet_packet_destroy(event.packet);

                Value root;
                std::string parse_error;
                const bool parsed = Value::parse(payload, root, parse_error) && root.is_object();
                const std::string ptype = parsed ? root["type"].as_string() : "";
                const bool is_delta = parsed && root["is_delta"].as_bool(false);

                if (ptype == "chat_message") {
                    const std::string sender = root["sender"].as_string();
                    const std::string text = root["text"].as_string();
                    if (!text.empty()) chat_log.push_back({sender, text});
                    std::cout << "\n=======================================================\n";
                    std::cout << " [CHAT] [" << sender << "]: " << text << "\n";
                    std::cout << "=======================================================\n\n";
                    crumblt::log::info(current_snapshot.tick, static_cast<int32_t>(my_entity_id), -1,
                        "ClientChat", "Received chat from " + sender + ": " + text);
                } else if (ptype == "script_event") {
                    // Scripting API v2 events bridge: services.Shared.Events
                    // fired by server scripts and relayed over reliable channel 0.
                    const std::string event_name = root["name"].as_string();
                    const crumblt::json::Value* event_payload = root.find("payload");
                    const std::string event_payload_json = event_payload
                        ? event_payload->dump() : std::string("{}");
                    if (!event_name.empty()) {
                        client_scripts->dispatch_event(event_name, event_payload_json);
                    }
                } else if (ptype.rfind("remote_", 0) == 0) {
                    // M2 remotes: remote_fire / remote_invoke / remote_result /
                    // remote_error packets are validated and routed by the
                    // client RemoteRuntime (correlation ids, payload caps).
                    if (client_scripts) client_scripts->on_remote_packet(payload);
                } else if (ptype == "ui_sync") {
                    // M5: room StarterGui document update (gui_v1 servers only).
                    if (parsed && root["version"].as_int64(0) == 1) {
                        const std::string doc_text = root["document"].as_string();
                        const bool present = root["present"].as_bool(!doc_text.empty());
                        std::string gerr;
                        if (present && !doc_text.empty()) {
                            if (client_scripts && client_scripts->apply_room_ui(doc_text, &gerr)) {
                                session.starter_gui_json = doc_text;
                                session.has_starter_gui = true;
                            } else {
                                crumblt::log::warn(current_snapshot.tick,
                                    static_cast<int32_t>(my_entity_id), -1, "ClientGUI",
                                    "Ignored invalid ui_sync document: " + gerr);
                            }
                        } else if (client_scripts) {
                            client_scripts->apply_room_ui(std::string(), &gerr);
                            session.starter_gui_json.clear();
                            session.has_starter_gui = false;
                        }
                    }
                } else if (ptype == "join_accepted" || ptype == "join_rejected") {
                    // Handshake control message; already handled before the world loop.
                } else if (is_delta || (crumblt::ecs::is_binary_snapshot_payload(payload) && payload.size() > 4 && (payload[4] == 2 || payload[4] == 3))) {
                    crumblt::ecs::WorldDelta delta;
                    const bool delta_ok = crumblt::ecs::is_binary_snapshot_payload(payload)
                        ? crumblt::ecs::WorldDelta::from_binary(payload, delta)
                        : crumblt::ecs::WorldDelta::from_json(payload, delta);
                    if (delta_ok) {
                        if (delta.base_tick < current_snapshot.tick) {
                            // Stale delta overtaken by a newer snapshot:
                            // drop it; the chain continues from current tick.
                            ++delta_stale_count;
                        } else if (delta.base_tick != current_snapshot.tick) {
                            const auto now = std::chrono::steady_clock::now();
                            if (resync_pending && now - resync_pending_since < std::chrono::seconds(2)) {
                                // Already waiting on a full snapshot; drop quietly.
                            } else {
                                crumblt::log::warn(current_snapshot.tick, static_cast<int32_t>(my_entity_id), -1,
                                    "Replication", "Delta baseline mismatch (have tick " +
                                    std::to_string(current_snapshot.tick) + ", delta base " +
                                    std::to_string(delta.base_tick) + "); requesting resync");
                                send_resync_request(peer, client, my_entity_id, current_snapshot.tick);
                                ++resync_requested_count;
                                resync_pending = true;
                                resync_pending_since = now;
                            }
                        } else {
                            delta.apply_to_snapshot(current_snapshot);
                            apply_authoritative_snapshot();
                            processed_count++;
                            ++delta_applied_count;
                            delta_bytes_applied += payload.size();
                            const auto recv_time = std::chrono::steady_clock::now();
                            diag_last_snapshot_time = recv_time;
                            ++diag_snapshot_apply_count;
                            for (const auto& changed : delta.entities) {
                                if (changed.has_transform) {
                                    push_interp_transform(changed.id, changed.transform, recv_time);
                                }
                                observe_latency(changed);
                            }
                            for (uint32_t removed_id : delta.removed_ids) {
                                entity_interp.erase(removed_id);
                            }
                            correct_local_toward_server();

                            crumblt::log::info(current_snapshot.tick, static_cast<int32_t>(my_entity_id), -1,
                                "ClientReplication", "Applied delta: changed=" +
                                std::to_string(delta.entities.size()) + ", removed=" +
                                std::to_string(delta.removed_ids.size()) + ", total_entities=" +
                                std::to_string(current_snapshot.entities.size()));

                            // Per-entity dump is debug-only: 256 moving props
                            // produce ~5k stdout lines/s and stall the frame.
                            if (params.verbose_network) {
                                std::cout << "[" << client_name << "] [ECS Delta] Tick "
                                          << std::setw(4) << current_snapshot.tick
                                          << " | Changed (" << delta.entities.size() << "), Removed ("
                                          << delta.removed_ids.size() << "), Total Entities ("
                                          << current_snapshot.entities.size() << "):\n";
                                for (const auto& entity : delta.entities) {
                                    if (entity.has_transform) {
                                        std::cout << "  -> [Entity ID " << entity.id << "] Transform Pos: ["
                                                  << std::fixed << std::setprecision(3)
                                                  << entity.transform.position.x << ", "
                                                  << entity.transform.position.y << ", "
                                                  << entity.transform.position.z << "]";
                                        if (entity.has_mesh) {
                                            std::cout << " | Mesh: " << entity.mesh.mesh_asset;
                                        }
                                        if (entity.has_avatar) {
                                            std::cout << " | Avatar: " << entity.avatar.username;
                                        }
                                        std::cout << "\n";
                                    }
                                }
                            }
                        }
                    }
                } else {
                    crumblt::WorldSnapshot incoming_snapshot;
                    const bool snap_ok = crumblt::ecs::is_binary_snapshot_payload(payload)
                        ? crumblt::WorldSnapshot::from_binary(payload, incoming_snapshot)
                        : crumblt::WorldSnapshot::from_json(payload, incoming_snapshot);
                    if (snap_ok && incoming_snapshot.tick < current_snapshot.tick) {
                        // Reliable keyframe/resync is on channel 0 while
                        // deltas ride channel 1; a delayed keyframe must
                        // never rewind an already-newer client state.
                        ++keyframe_stale_count;
                    } else if (snap_ok) {
                        resync_pending = false;
                        current_snapshot = incoming_snapshot;
                        apply_authoritative_snapshot();
                        processed_count++;
                        ++keyframe_applied_count;
                        delta_bytes_applied += payload.size();
                        const auto recv_time = std::chrono::steady_clock::now();
                        diag_last_snapshot_time = recv_time;
                        ++diag_snapshot_apply_count;
                        for (const auto& observed : current_snapshot.entities) {
                            if (observed.has_transform) {
                                push_interp_transform(observed.id, observed.transform, recv_time);
                            }
                            observe_latency(observed);
                        }
                        for (auto it = entity_interp.begin(); it != entity_interp.end(); ) {
                            bool present = false;
                            for (const auto& observed : current_snapshot.entities) {
                                if (observed.id == it->first) {
                                    present = true;
                                    break;
                                }
                            }
                            if (present) {
                                ++it;
                            } else {
                                it = entity_interp.erase(it);
                            }
                        }
                        correct_local_toward_server();

                        crumblt::log::info(current_snapshot.tick, static_cast<int32_t>(my_entity_id), -1,
                            "ClientReplication", std::string(is_late_join_sync
                                ? "Applied full snapshot (initial keyframe or resync)" : "Applied keyframe full snapshot") +
                            ": entities=" + std::to_string(current_snapshot.entities.size()));

                        if (params.verbose_network) {
                            std::cout << "[" << client_name << "] "
                                      << (is_late_join_sync ? "[LATE-JOIN ECS SYNC]" : "[ECS Snapshot]")
                                      << " Tick " << std::setw(4) << current_snapshot.tick
                                      << " | Entities (" << current_snapshot.entities.size() << "):\n";
                            for (const auto& entity : current_snapshot.entities) {
                                if (entity.has_transform) {
                                    std::cout << "  -> [Entity ID " << entity.id << "] Transform Pos: ["
                                              << std::fixed << std::setprecision(3)
                                              << entity.transform.position.x << ", "
                                              << entity.transform.position.y << ", "
                                              << entity.transform.position.z << "] Rot: ["
                                              << entity.transform.rotation.x << ", "
                                              << entity.transform.rotation.y << ", "
                                              << entity.transform.rotation.z << ", "
                                              << entity.transform.rotation.w << "]";
                                    if (entity.has_mesh) {
                                        std::cout << " | Mesh: " << entity.mesh.mesh_asset;
                                    }
                                    if (entity.has_avatar) {
                                        std::cout << " | Avatar: " << entity.avatar.username;
                                    }
                                    std::cout << "\n";
                                }
                            }
                        }
                    }
                }

                if (params.max_packets > 0 && processed_count >= params.max_packets) {
                    std::cout << "[" << client_name << "] Target processed packet count ("
                              << params.max_packets << ") reached. Exiting...\n";
                    quit_app = true;
                }
                break;
            }
            case ENET_EVENT_TYPE_DISCONNECT: {
                std::cout << "[" << client_name << "] Disconnected from server.\n";
                crumblt::log::warn(current_snapshot.tick, static_cast<int32_t>(my_entity_id), -1,
                    "ClientNetwork", "Disconnected from server");
                if (client_scripts) client_scripts->on_disconnect("server disconnected");
                crumblt::avatar::shared_renderer().clear();
                session.disconnected = true;
                leave_to_menu = true;
                break;
            }
            case ENET_EVENT_TYPE_NONE:
            case ENET_EVENT_TYPE_CONNECT:
                break;
        }
    }
    if (quit_app || leave_to_menu) {
        return false;
    }

    // Advance client-side scripts once per frame after network events.
    client_scripts->tick(static_cast<double>(dt));

    // Smooth the local render position toward the predicted/reconciled
    // position (display only). Snap on first frame / large teleports.
    if (!player_render_pos_init ||
        (player_pos - player_render_pos).length() > 4.0f) {
        player_render_pos = player_pos;
        player_render_pos_init = true;
    } else {
        player_render_pos = crumblt::physics::smooth_damp_position(
            player_render_pos, player_pos, dt);
        if ((player_pos - player_render_pos).length() < 1e-4f) {
            player_render_pos = player_pos;
        }
    }
    // TEMP diagnostics: capture authoritative snapshot position and the
    // transform actually passed to the renderer for the local avatar.
    diag_server_pos = player_pos;
    diag_render_pos = player_render_pos;
    diag_have_server_pos = false;
    diag_have_render_pos = false;
    for (const auto& entity : current_snapshot.entities) {
        if (entity.id == my_entity_id && entity.has_transform) {
            diag_server_pos = entity.transform.position;
            diag_have_server_pos = true;
            break;
        }
    }

    // Script set_transform effects live in the registry; merge them over
    // the authoritative snapshot and append locally owned client entities
    // so rendering reflects client-side script output.
    render_snapshot = current_snapshot;
    for (auto& entity : render_snapshot.entities) {
        if (!entity.has_transform) continue;
        entt::entity reg_entity = static_cast<entt::entity>(entity.id);
        if (!client_registry.valid(reg_entity)) continue;
        if (const auto* tr = client_registry.try_get<crumblt::ecs::Transform>(reg_entity)) {
            entity.transform = *tr;
        }
    }
    {
        const auto local_ids = client_scripts->local_entity_ids();
        if (!local_ids.empty()) {
            auto local_snap = crumblt::ecs::WorldSnapshot::capture(
                client_registry, render_snapshot.tick, render_snapshot.room_name);
            for (auto& le : local_snap.entities) {
                if (local_ids.count(le.id) != 0) {
                    render_snapshot.entities.push_back(std::move(le));
                }
            }
        }
    }

    overlay.room_label = room_label;
    overlay.face_label = face_label;
    overlay.entity_id = my_entity_id;
    overlay.entity_count = render_snapshot.entities.size();
    overlay.avatar_count = 0;
    for (const auto& entity : render_snapshot.entities) {
        if (entity.has_avatar) ++overlay.avatar_count;
    }
    overlay.since_join_seconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - joined_at).count();
    return true;
}

void WorldRuntime::Impl::render(int width, int height) {
    if (width <= 0 || height <= 0) return;
    const auto& render_snapshot_local = render_snapshot;

    const crumblt::math::Vec3 follow_delta = player_render_pos - camera_follow_anchor;
    if (follow_delta.length() > 1e-6f) {
        camera.pos = camera.pos + follow_delta;
        camera.target = camera.target + follow_delta;
        camera_follow_anchor = player_render_pos;
    }
    // M4 avatar frame timing: animation dt + local player velocity estimate
    // (used by the locomotion state machine's 0.5-1.5x playback rate).
    ++avatar_frame_id;
    const auto avatar_now = std::chrono::steady_clock::now();
    float avatar_dt = 0.016f;
    if (local_avatar_prev_time.time_since_epoch().count() != 0) {
        const double sec = std::chrono::duration<double>(avatar_now - local_avatar_prev_time).count();
        if (sec > 0.0) avatar_dt = static_cast<float>(std::min(0.1, sec));
    }
    if (local_avatar_prev_pos_valid && avatar_dt > 1e-5f) {
        const float inv_dt = 1.0f / avatar_dt;
        local_avatar_vel = crumblt::math::Vec3(
            (player_render_pos.x - local_avatar_prev_pos.x) * inv_dt,
            player_body.vertical_velocity,
            (player_render_pos.z - local_avatar_prev_pos.z) * inv_dt);
    }
    local_avatar_prev_pos = player_render_pos;
    local_avatar_prev_pos_valid = true;
    local_avatar_prev_time = avatar_now;

    glViewport(0, 0, width, height);
    { const auto& rs = render_snapshot_local.room_settings; glClearColor(rs.lighting_sky.x, rs.lighting_sky.y, rs.lighting_sky.z, 1.0f); }
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    float aspect = static_cast<float>(width) /
                   static_cast<float>(height > 0 ? height : 1);
    {
        const auto tier = crumblt::client_render::quality_tier();
        const float tier_f = tier == crumblt::render::QualityTier::RayTraced ? 2.0f
                           : (tier == crumblt::render::QualityTier::Standard ? 1.0f : 0.0f);
        const float view_key[7] = {camera.pos.x, camera.pos.y, camera.pos.z,
                                   camera.target.x, camera.target.y, camera.target.z, tier_f};
        crumblt::render::aa_begin_frame(view_key, 7, width, height);
    }
    crumblt::client_render::setup_perspective(60.0f, aspect, 0.1f, 1000.0f);

    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    gluLookAt(camera.pos.x, camera.pos.y, camera.pos.z,
              camera.target.x, camera.target.y, camera.target.z,
              0.0, 1.0, 0.0);
    crumblt::client_render::apply_sun_state(&render_snapshot_local);
    crumblt::client_render::apply_post_state(crumblt::client_render::resolve_post_state(&render_snapshot_local));
    crumblt::client_render::apply_light_state(&render_snapshot_local);
    crumblt::client_render::setup_client_lighting(render_snapshot_local.room_settings, &camera.pos, &camera.target);

    const auto render_sample_time =
        std::chrono::steady_clock::now() - kInterpDelay;
    // Ray Traced tier: trace the snapshot (local render position +
    // interpolated remote entities) in one fragment-shader pass.
    // Falls back to the raster path below if the shader is missing.
    bool rt_drawn = false;
    if (crumblt::client_render::quality_tier() == crumblt::render::QualityTier::RayTraced) {
        crumblt::ecs::WorldSnapshot rt_snap = render_snapshot_local;
        for (auto& entity : rt_snap.entities) {
            if (!entity.has_transform) continue;
            if (entity.id == my_entity_id) {
                entity.transform.position = player_render_pos;
            } else {
                const auto interp_it = entity_interp.find(entity.id);
                if (interp_it != entity_interp.end() && interp_it->second.has_prev) {
                    const auto& state = interp_it->second;
                    float alpha = 0.0f;
                    const auto span = state.curr.time - state.prev.time;
                    if (span > std::chrono::steady_clock::duration::zero()) {
                        const double elapsed = std::chrono::duration<double, std::milli>(
                            render_sample_time - state.prev.time).count();
                        const double total = std::chrono::duration<double, std::milli>(span).count();
                        alpha = static_cast<float>(std::max(0.0, std::min(1.0, elapsed / total)));
                    }
                    entity.transform.position =
                        state.prev.position + (state.curr.position - state.prev.position) * alpha;
                    entity.transform.rotation =
                        crumblt::physics::nlerp_rotation(state.prev.rotation, state.curr.rotation, alpha);
                    entity.transform.scale =
                        state.prev.scale + (state.curr.scale - state.prev.scale) * alpha;
                }
            }
        }
        rt_drawn = crumblt::client_render::draw_raytraced_scene(
            rt_snap, camera.pos, camera.target, 0, 0, width, height, aspect,
            my_entity_id, false);
    }
    if (!rt_drawn) {
        crumblt::client_render::draw_sun_disc(camera.pos);
        crumblt::client_render::draw_grid(20.0f, 1.0f);
    }
    // Standard tier: depth shadow-map caster pass first (casters
    // replayed into the light FBO), then the normal scene with the
    // receiver compare stage bound. Primitive: single plain pass.
    auto is_shadow_caster = [&](const crumblt::ecs::EntitySnapshot& e) {
        if (!e.has_mesh || !e.mesh.is_visible || !e.mesh.cast_shadows) return false;
        if (e.id == 0) return false; // default Baseplate slab: receiver only
        if (e.has_name && e.name.value == "Baseplate") return false;
        return true;
    };
    // Animated avatar entities cast skinned shadows even if their legacy
    // capsule Mesh was omitted; mesh.cast_shadows=false still disables it.
    auto is_avatar_shadow_caster = [&](const crumblt::ecs::EntitySnapshot& e) {
        if (!e.has_appearance || e.appearance.model_asset.empty()) return false;
        if (e.has_mesh && !e.mesh.cast_shadows) return false;
        if (e.id == 0) return false;
        if (e.has_name && e.name.value == "Baseplate") return false;
        return true;
    };
    const bool shadow_pass =
        crumblt::client_render::quality_is_standard() &&
        crumblt::client_render::shadow_begin_depth_pass(camera.target, camera.pos);
    auto draw_entities = [&](bool depth_only, bool avatars_only = false) {
        for (const auto& entity : render_snapshot_local.entities) {
            // Light entities have no physical geometry and no client-side
            // icon (the bulb/cone gizmo is Studio edit-mode only).
            if (entity.has_light) continue;
            if (depth_only && !is_shadow_caster(entity) && !is_avatar_shadow_caster(entity)) continue;
            if (avatars_only &&
                !(entity.has_avatar || entity.id == my_entity_id || entity.has_appearance)) continue;
            if (entity.has_transform) {
                crumblt::ecs::Transform render_transform = entity.transform;
                crumblt::math::Vec3 render_velocity(0.0f, 0.0f, 0.0f);
                bool render_grounded = true;
                if (entity.id == my_entity_id) {
                    render_velocity = local_avatar_vel;
                    render_grounded = player_body.grounded;
                    // Local avatar: smooth local prediction + gentle server correction.
                    render_transform.position = player_render_pos;
                    diag_render_pos = render_transform.position;
                    diag_have_render_pos = true;
                } else {
                    const auto interp_it = entity_interp.find(entity.id);
                    if (interp_it != entity_interp.end() && interp_it->second.has_prev) {
                        const auto& state = interp_it->second;
                        float alpha = 0.0f;
                        const auto span = state.curr.time - state.prev.time;
                        if (span > std::chrono::steady_clock::duration::zero()) {
                            const double elapsed =
                                std::chrono::duration<double, std::milli>(
                                    render_sample_time - state.prev.time).count();
                            const double total =
                                std::chrono::duration<double, std::milli>(span).count();
                            alpha = static_cast<float>(
                                std::max(0.0, std::min(1.0, elapsed / total)));
                        }
                        render_transform.position =
                            state.prev.position + (state.curr.position - state.prev.position) * alpha;
                        render_transform.rotation =
                            crumblt::physics::nlerp_rotation(state.prev.rotation, state.curr.rotation, alpha);
                        render_transform.scale =
                            state.prev.scale + (state.curr.scale - state.prev.scale) * alpha;
                        const double span_sec = std::chrono::duration<double>(span).count();
                        if (span > std::chrono::steady_clock::duration::zero() && span_sec > 1e-6) {
                            const float inv_span = static_cast<float>(1.0 / span_sec);
                            render_velocity = crumblt::math::Vec3(
                                (state.curr.position.x - state.prev.position.x) * inv_span,
                                (state.curr.position.y - state.prev.position.y) * inv_span,
                                (state.curr.position.z - state.prev.position.z) * inv_span);
                        }
                    }
                    render_grounded = entity.has_avatar ? entity.avatar.is_grounded : true;
                }
                glPushMatrix();
                glTranslatef(render_transform.position.x, render_transform.position.y, render_transform.position.z);
                crumblt::client_render::apply_rotation(render_transform.rotation);
                glScalef(render_transform.scale.x, render_transform.scale.y, render_transform.scale.z);

                // Resolve material_id into PBR parameters for primitive entities:
                // built-in/named overrides replace the tint color and drive
                // metallic/roughness/emissive; otherwise the shape default applies.
                auto prim_pbr = [&](float& metal, float& rough, float& er, float& eg, float& eb,
                                    float& pr, float& pg, float& pb) {
                    metal = -1.0f; rough = -1.0f; er = eg = eb = 0.0f;
                    pr = entity.mesh.tint_color.x; pg = entity.mesh.tint_color.y; pb = entity.mesh.tint_color.z;
                    if (!entity.has_mesh) return;
                    const auto pres = crumblt::assets::resolve_material(entity.mesh.material_id, nullptr, -1);
                    if (pres.is_builtin_override || pres.has_named_override) {
                        const auto eff = crumblt::assets::effective_material(pres);
                        metal = eff.metallic; rough = eff.roughness;
                        er = eff.emissive.x; eg = eff.emissive.y; eb = eff.emissive.z;
                        pr = eff.base_color.x * entity.mesh.tint_color.x;
                        pg = eff.base_color.y * entity.mesh.tint_color.y;
                        pb = eff.base_color.z * entity.mesh.tint_color.z;
                    }
                };
                const bool is_avatar = entity.has_avatar || entity.id == my_entity_id ||
                    entity.has_appearance ||
                    (entity.has_mesh &&
                     crumblt::avatar::is_legacy_avatar_capsule_asset(entity.mesh.mesh_asset));
                if (entity.has_sun) {
                    // Atmosphere sun only: the sky disc (draw_sun_disc)
                    // is the in-client visual; no scene object.
                } else if (is_avatar) {
                    // M4: skinned animated avatar via the shared renderer; the
                    // capsule remains the fallback for legacy rooms, missing or
                    // mismatched assets, and capped frame budget.
                    bool drew_avatar_model = false;
                    if (entity.has_appearance && !entity.appearance.model_asset.empty()) {
                        const auto& ap = entity.appearance;
                        float app_scale = ap.scale;
                        if (!std::isfinite(app_scale) || app_scale <= 0.0f) app_scale = 1.0f;
                        app_scale = std::max(0.01f, std::min(100.0f, app_scale));
                        crumblt::avatar::AvatarDrawInput in;
                        in.entity_id = entity.id;
                        in.frame_id = avatar_frame_id;
                        in.asset_path = ap.model_asset;
                        in.expected_hash = ap.model_hash;
                        in.position = render_transform.position;
                        in.rotation = render_transform.rotation;
                        in.entity_scale = render_transform.scale;
                        in.appearance_scale = app_scale;
                        in.has_appearance = true;
                        in.has_animator = entity.has_animator;
                        if (entity.has_animator) in.animator = entity.animator;
                        in.tint = ap.tint;
                        in.body_color = ap.body_color;
                        in.shirt_color = ap.shirt_color;
                        in.pants_color = ap.pants_color;
                        in.grounded = render_grounded;
                        in.velocity = render_velocity;
                        in.server_tick = render_snapshot_local.tick;
                        in.dt = avatar_dt;
                        in.visible = true;
                        in.cast_shadows = entity.has_mesh ? entity.mesh.cast_shadows : true;
                        glScalef(app_scale, app_scale, app_scale);
                        drew_avatar_model = crumblt::avatar::shared_renderer().draw(
                            in, depth_only ? crumblt::avatar::AvatarDrawPass::Shadow
                                           : crumblt::avatar::AvatarDrawPass::Color);
                    }
                    if (!drew_avatar_model) {
                        if (entity.id == my_entity_id) {
                            crumblt::client_render::draw_capsule(crumblt::physics::kCapsuleRadius, crumblt::physics::kCapsuleHeight,
                                         0.1f, 0.9f, 0.8f);
                        } else {
                            crumblt::client_render::draw_capsule(crumblt::physics::kCapsuleRadius, crumblt::physics::kCapsuleHeight,
                                         0.2f, 0.85f, 0.4f);
                        }
                    }
                } else if (entity.has_mesh && crumblt::assets::is_model_path(entity.mesh.mesh_asset) &&
                           entity.mesh.is_visible) {
                    crumblt::client_render::ClientModelAsset* model = crumblt::client_render::get_client_model(entity.mesh.mesh_asset);
                    if (model && model->loaded) {
                        crumblt::client_render::draw_loaded_client_model(*model, entity.mesh);
                    } else {
                        float metal, rough, er, eg, eb, pr, pg, pb;
                        prim_pbr(metal, rough, er, eg, eb, pr, pg, pb);
                        crumblt::client_render::draw_cube(1.0f, pr, pg, pb, metal, rough, er, eg, eb);
                    }
                } else if (entity.has_mesh && entity.mesh.mesh_asset.find("ugc_orb") != std::string::npos) {
                    float metal, rough, er, eg, eb, pr, pg, pb;
                    prim_pbr(metal, rough, er, eg, eb, pr, pg, pb);
                    crumblt::client_render::draw_orb(0.5f, pr, pg, pb, metal, rough, er, eg, eb);
                } else if (entity.has_mesh && entity.mesh.mesh_asset.find("ugc_pyramid") != std::string::npos) {
                    float metal, rough, er, eg, eb, pr, pg, pb;
                    prim_pbr(metal, rough, er, eg, eb, pr, pg, pb);
                    crumblt::client_render::draw_pyramid(1.0f, pr, pg, pb, metal, rough, er, eg, eb);
                } else if (entity.has_mesh) {
                    float metal, rough, er, eg, eb, pr, pg, pb;
                    prim_pbr(metal, rough, er, eg, eb, pr, pg, pb);
                    crumblt::client_render::draw_cube(1.0f, pr, pg, pb, metal, rough, er, eg, eb);
                }
                glPopMatrix();
            }
        }
    };
    if (!rt_drawn) {
        if (shadow_pass) {
            draw_entities(true);
            crumblt::client_render::shadow_end_depth_pass();
            crumblt::client_render::shadow_apply_receiver(camera.pos, camera.target, camera.target);
        }
        const bool lit_ok = crumblt::client_render::quality_is_standard() &&
            crumblt::client_render::lit_begin_frame_with(crumblt::client_render::shadow_depth_texture(), camera.pos, camera.target, aspect, render_snapshot_local.room_settings, shadow_pass);
        draw_entities(false);
        if (lit_ok) crumblt::client_render::lit_end_frame();
        if (shadow_pass) crumblt::client_render::shadow_remove_receiver();
    } else {
        // Ray-traced tier: CPU-skinned avatars render through the standard
        // raster pass on top of the traced scene (documented M4 limitation:
        // traced geometry does not occlude raster avatars).
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();
        gluLookAt(camera.pos.x, camera.pos.y, camera.pos.z,
                  camera.target.x, camera.target.y, camera.target.z,
                  0.0, 1.0, 0.0);
        crumblt::client_render::setup_client_lighting(render_snapshot_local.room_settings, &camera.pos, &camera.target);
        draw_entities(false, true);
    }
    // M4: dispatch animation events (animation_started/finished/looped) to
    // client scripts and drop renderer state for avatars no longer in view.
    if (client_scripts) {
        for (const auto& entity : render_snapshot_local.entities) {
            if (!entity.has_appearance || entity.appearance.model_asset.empty()) continue;
            auto* rt = crumblt::avatar::shared_renderer().runtime_for(entity.id);
            if (!rt) continue;
            for (const auto& ev : rt->frame_events()) {
                const std::string ev_name = crumblt::avatar::animation_event_name(ev.kind);
                if (ev_name.empty()) continue;
                client_scripts->dispatch_event(
                    ev_name, crumblt::avatar::animation_event_payload_json(entity.id, ev));
            }
        }
    }
    {
        std::unordered_set<uint32_t> live_avatars;
        for (const auto& entity : render_snapshot_local.entities) {
            if (entity.has_appearance && !entity.appearance.model_asset.empty()) {
                live_avatars.insert(entity.id);
            }
        }
        crumblt::avatar::shared_renderer().prune(live_avatars);
    }
    // M6: world-space GUIs (BillboardGui/SurfaceGui) are drawn into offscreen
    // canvases and mapped onto adornee billboards/faces in the 3D scene before
    // post-processing. ScreenGui/PlayerGui 2D drawing stays after post-process.
    if (client_scripts) {
        const auto& gui_doc = client_scripts->gui_runtime().document();
        bool has_world = false;
        for (uint32_t cid : gui_doc.children_of(gui_doc.root())) {
            const auto* wn = gui_doc.find(cid);
            if (wn && crumblt::gui::gui_class_is_world(wn->cls)) {
                has_world = true;
                break;
            }
        }
        if (has_world) {
            std::vector<crumblt::gui::GuiWorldEntity> wentities;
            wentities.reserve(render_snapshot_local.entities.size());
            for (const auto& e : render_snapshot_local.entities) {
                if (!e.has_transform && !e.has_collider && !e.has_avatar) continue;
                crumblt::gui::GuiWorldEntity we;
                we.id = e.id;
                if (e.has_name) we.name = e.name.value;
                const crumblt::ecs::Transform& tf = e.transform;
                we.pos[0] = tf.position.x;
                we.pos[1] = tf.position.y;
                we.pos[2] = tf.position.z;
                we.rot[0] = tf.rotation.w;
                we.rot[1] = tf.rotation.x;
                we.rot[2] = tf.rotation.y;
                we.rot[3] = tf.rotation.z;
                const float sx = std::fabs(tf.scale.x), sy = std::fabs(tf.scale.y), sz = std::fabs(tf.scale.z);
                if (e.has_avatar) {
                    we.is_avatar = true;
                    we.avatar_height = 2.0f * sy;
                    we.size[0] = 0.8f * sx;
                    we.size[1] = we.avatar_height;
                    we.size[2] = 0.8f * sz;
                } else if (e.has_collider) {
                    we.size[0] = e.collider.half_extents.x * 2.0f * sx;
                    we.size[1] = e.collider.half_extents.y * 2.0f * sy;
                    we.size[2] = e.collider.half_extents.z * 2.0f * sz;
                } else {
                    we.size[0] = sx;
                    we.size[1] = sy;
                    we.size[2] = sz;
                }
                wentities.push_back(std::move(we));
            }
            const crumblt::math::Vec3 f = (camera.target - camera.pos);
            const float fl = f.length();
            const crumblt::math::Vec3 fwd = fl > 1e-6f ? f * (1.0f / fl)
                                                       : crumblt::math::Vec3{0.0f, 0.0f, -1.0f};
            crumblt::math::Vec3 rgt{-fwd.z, 0.0f, fwd.x};
            const float rl = rgt.length();
            rgt = rl > 1e-6f ? rgt * (1.0f / rl) : crumblt::math::Vec3{1.0f, 0.0f, 0.0f};
            const crumblt::math::Vec3 upv{rgt.y * fwd.z - rgt.z * fwd.y, rgt.z * fwd.x - rgt.x * fwd.z,
                                          rgt.x * fwd.y - rgt.y * fwd.x};
            crumblt::gui::GuiWorldCamera gc;
            gc.pos[0] = camera.pos.x; gc.pos[1] = camera.pos.y; gc.pos[2] = camera.pos.z;
            gc.forward[0] = fwd.x; gc.forward[1] = fwd.y; gc.forward[2] = fwd.z;
            gc.up[0] = upv.x; gc.up[1] = upv.y; gc.up[2] = upv.z;
            gc.right[0] = rgt.x; gc.right[1] = rgt.y; gc.right[2] = rgt.z;
            gc.fov_y_deg = 60.0f;
            gc.near_z = 0.1f;
            gc.far_z = 1000.0f;
            gui_renderer.draw_world(gui_doc, wentities, gc, width, height);
        }
    }
    crumblt::client_render::draw_post_process(0, 0, width, height, aspect);

    // M5: per-client PlayerGui drawn above the world and its post-process.
    // Host overlays (ImGui / Qt widgets) are drawn after render() returns.
    if (client_scripts) {
        gui_set_view_size(width, height);
        gui_renderer.draw_runtime(client_scripts->gui_runtime(), width, height);
    }
}

void WorldRuntime::Impl::gui_set_view_size(int width, int height) {
    if (width <= 0 || height <= 0) return;
    gui_view_w = width;
    gui_view_h = height;
    if (client_scripts) {
        client_scripts->gui_runtime().set_viewport(static_cast<float>(width),
                                                   static_cast<float>(height), 1.0f);
    }
}

crumblt::gui::GuiVec2 WorldRuntime::Impl::gui_virtual_from_screen(float x, float y) const {
    const crumblt::gui::GuiVirtualViewport vp = crumblt::gui::compute_virtual_viewport(
        static_cast<float>(gui_view_w), static_cast<float>(gui_view_h), 1.0f);
    return crumblt::gui::screen_to_virtual(vp, x, y);
}

void WorldRuntime::Impl::finish_frame(bool pace) {
    if (diag_started && !diag_finished) {
        const auto diag_now = std::chrono::steady_clock::now();
        const double diag_elapsed_ms = std::chrono::duration<double, std::milli>(
            diag_now - diag_start_time).count();
        if (diag_elapsed_ms < 2000.0) {
            if (!diag_have_render_pos) diag_render_pos = player_pos;
            const double ms_since_last_snapshot = std::max(0.0,
                std::chrono::duration<double, std::milli>(
                    diag_now - diag_last_snapshot_time).count());
            const float dx = diag_server_pos.x - diag_render_pos.x;
            const float dy = diag_server_pos.y - diag_render_pos.y;
            const float dz = diag_server_pos.z - diag_render_pos.z;
            const float delta_len = std::sqrt(dx * dx + dy * dy + dz * dz);
            std::ostringstream dl;
            dl << std::fixed << std::setprecision(3)
               << "[FrameDiag] frame=" << diag_frame_count++
               << " frame_dt_ms=" << raw_frame_dt_ms
               << " ms_since_last_snapshot=" << ms_since_last_snapshot
               << " snapshot_apply_count=" << diag_snapshot_apply_count
               << " server_pos=(" << diag_server_pos.x << "," << diag_server_pos.y << "," << diag_server_pos.z << ")"
               << " render_pos=(" << diag_render_pos.x << "," << diag_render_pos.y << "," << diag_render_pos.z << ")"
               << " server_minus_render=(" << dx << "," << dy << "," << dz << ")"
               << " delta_len=" << delta_len
               << "\n";
            std::cout << dl.str();
        } else {
            diag_finished = true;
        }
    }

    if (!pace) return;
    // Absolute frame deadline (Defect 2): pace from the schedule rather
    // than sleeping 16 ms after however long rendering took. If the
    // renderer/VSync already consumed the budget, don't sleep.
    next_frame_deadline += frame_interval;
    const auto after_frame = std::chrono::steady_clock::now();
    if (after_frame < next_frame_deadline) {
        std::this_thread::sleep_until(next_frame_deadline);
    } else if (after_frame - next_frame_deadline > frame_interval * 4) {
        // Recover from a long stall (window drag, debugger break) by
        // re-anchoring the deadline instead of bursting frames.
        next_frame_deadline = after_frame;
    }
}

WorldExit WorldRuntime::Impl::stop_and_exit() {
    if (!stopped) {
        stopped = true;
        if (client_scripts) {
            client_scripts->on_disconnect("client stopped");
            client_scripts->stop();
        }
        crumblt::avatar::shared_renderer().clear();
        std::cout << "========================================\n";
        std::cout << "[" << client_name << "] Summary: Total Packets: " << received_count
                  << ", Processed: " << processed_count
                  << ", Dropped: " << dropped_count << "\n";
        {
            const double snap_avg = reconcile_count > 0
                ? reconcile_snap_sum / static_cast<double>(reconcile_count) : 0.0;
            const double replay_avg = reconcile_count > 0
                ? reconcile_err_sum / static_cast<double>(reconcile_count) : 0.0;
            std::ostringstream rs;
            rs << std::fixed << std::setprecision(3)
               << "[" << client_name << "] [Reconcile] acks=" << reconcile_count
               << " snap_avg=" << snap_avg << " snap_max=" << reconcile_snap_max
               << " big(>0.25)=" << reconcile_big_count
               << " replay_avg=" << replay_avg
               << " | deltas=" << delta_applied_count
               << " keyframes=" << keyframe_applied_count
               << " stale_delta=" << delta_stale_count
               << " stale_keyframe=" << keyframe_stale_count
               << " resyncs=" << resync_requested_count
               << " wire_mb=" << (static_cast<double>(delta_bytes_applied) / (1024.0 * 1024.0));
            std::cout << rs.str() << "\n";
        }
        if (!latency_samples_ms.empty()) {
            std::vector<double> sorted = latency_samples_ms;
            std::sort(sorted.begin(), sorted.end());
            double sum = 0.0;
            for (double v : sorted) sum += v;
            const size_t p95_idx = std::min(sorted.size() - 1,
                static_cast<size_t>(0.95 * static_cast<double>(sorted.size() - 1)));
            std::ostringstream ss;
            ss << std::fixed << std::setprecision(1)
               << "[" << client_name << "] [Latency] summary samples=" << sorted.size()
               << " min_ms=" << sorted.front()
               << " avg_ms=" << (sum / static_cast<double>(sorted.size()))
               << " p95_ms=" << sorted[p95_idx]
               << " max_ms=" << sorted.back();
            std::cout << ss.str() << "\n";
        } else if (params.latency_probe) {
            std::cout << "[" << client_name << "] [Latency] summary samples=0 (no remote inputs observed)\n";
        }
        std::cout << "[" << client_name << "] Client execution finished.\n";
        std::cout << "========================================\n";
    }
    return (quit_app || !g_running) ? WorldExit::Quit : WorldExit::LeaveToMenu;
}

// ---------------------------------------------------------------------------
// WorldRuntime facade
// ---------------------------------------------------------------------------
WorldRuntime::WorldRuntime(crumblt::client_session::SessionState& session, const WorldParams& params)
    : impl_(std::make_unique<Impl>(session, params)) {
    impl_->init();
}
WorldRuntime::~WorldRuntime() {
    if (impl_ && !impl_->stopped) impl_->stop_and_exit();
}
bool WorldRuntime::step(const WorldInput& input, bool allow_gameplay_input) {
    return impl_->step(input, allow_gameplay_input);
}
void WorldRuntime::finish_frame(bool pace) { impl_->finish_frame(pace); }
void WorldRuntime::render(int width, int height) { impl_->render(width, height); }
void WorldRuntime::send_chat(const std::string& text) { impl_->send_chat(text); }
void WorldRuntime::gui_set_view_size(int width, int height) { impl_->gui_set_view_size(width, height); }
void WorldRuntime::gui_pointer_move(float x, float y) {
    if (!impl_->client_scripts) return;
    const auto v = impl_->gui_virtual_from_screen(x, y);
    impl_->client_scripts->gui_runtime().set_pointer(v.x, v.y);
}
void WorldRuntime::gui_pointer_down(int button, float x, float y) {
    if (!impl_->client_scripts) return;
    const auto v = impl_->gui_virtual_from_screen(x, y);
    impl_->client_scripts->gui_runtime().pointer_down(button, v.x, v.y);
}
void WorldRuntime::gui_pointer_up(int button, float x, float y) {
    if (!impl_->client_scripts) return;
    const auto v = impl_->gui_virtual_from_screen(x, y);
    impl_->client_scripts->gui_runtime().pointer_up(button, v.x, v.y);
}
void WorldRuntime::gui_pointer_wheel(float x, float y, float delta) {
    if (!impl_->client_scripts) return;
    const auto v = impl_->gui_virtual_from_screen(x, y);
    impl_->client_scripts->gui_runtime().pointer_wheel(v.x, v.y, delta);
}
void WorldRuntime::gui_char(const std::string& utf8) {
    if (impl_->client_scripts) impl_->client_scripts->gui_runtime().key_char(utf8);
}
void WorldRuntime::gui_backspace() {
    if (impl_->client_scripts) impl_->client_scripts->gui_runtime().key_backspace();
}
void WorldRuntime::gui_submit() {
    if (impl_->client_scripts) impl_->client_scripts->gui_runtime().key_submit();
}
void WorldRuntime::gui_escape() {
    if (impl_->client_scripts) impl_->client_scripts->gui_runtime().key_escape();
}
bool WorldRuntime::gui_tab_focus(bool reverse) {
    return impl_->client_scripts && impl_->client_scripts->gui_runtime().focus_next_text_box(reverse);
}
bool WorldRuntime::gui_keyboard_captured() const {
    return impl_->client_scripts && impl_->client_scripts->gui_runtime().focused() != 0;
}
bool WorldRuntime::gui_pointer_over() const {
    return impl_->client_scripts && impl_->client_scripts->gui_runtime().hovered() != 0;
}
uint32_t WorldRuntime::gui_focused_node() const {
    return impl_->client_scripts ? impl_->client_scripts->gui_runtime().focused() : 0;
}
const crumblt::gui::GuiRuntime* WorldRuntime::gui_runtime() const {
    return impl_->client_scripts ? &impl_->client_scripts->gui_runtime() : nullptr;
}
WorldExit WorldRuntime::stop_and_exit() { return impl_->stop_and_exit(); }
const WorldOverlayState& WorldRuntime::overlay() const { return impl_->overlay; }
const std::vector<WorldChatMessage>& WorldRuntime::chat_log() const { return impl_->chat_log; }
bool WorldRuntime::running() const { return g_running && !impl_->leave_to_menu && !impl_->quit_app; }
void WorldRuntime::request_quit() { impl_->quit_app = true; }
void WorldRuntime::request_leave() { impl_->leave_to_menu = true; }
bool WorldRuntime::quit_requested() const { return impl_->quit_app; }
bool WorldRuntime::leave_requested() const { return impl_->leave_to_menu; }
WorldExit WorldRuntime::exit_reason() const { return impl_->stop_and_exit(); }

// ============================================================================
// Legacy SDL + Dear ImGui / headless loop (drives the same WorldRuntime)
// ============================================================================
WorldExit run_world_loop(crumblt::client_session::SessionState& session, WorldParams& params) {
    WorldRuntime rt(session, params);
    const bool gui = !params.headless && params.window && params.gl_context;
    bool in_chat_mode = false;
    bool show_session_menu = false;
    std::string chat_input_buffer;
    bool gui_text_active = false;

    while (g_running && rt.running()) {
        WorldInput in;
        if (gui) {
            SDL_Event sdl_event;
            while (SDL_PollEvent(&sdl_event)) {
                ImGui_ImplSDL3_ProcessEvent(&sdl_event);
                if (sdl_event.type == SDL_EVENT_QUIT) {
                    rt.request_quit();
                } else if (sdl_event.type == SDL_EVENT_WINDOW_RESIZED) {
                    params.win_width = sdl_event.window.data1;
                    params.win_height = sdl_event.window.data2;
                } else if (sdl_event.type == SDL_EVENT_MOUSE_MOTION) {
                    if (!in_chat_mode && !show_session_menu)
                        rt.gui_pointer_move(sdl_event.motion.x, sdl_event.motion.y);
                } else if (sdl_event.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
                    if (sdl_event.button.button == SDL_BUTTON_LEFT && !in_chat_mode && !show_session_menu)
                        rt.gui_pointer_down(1, sdl_event.button.x, sdl_event.button.y);
                } else if (sdl_event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
                    if (sdl_event.button.button == SDL_BUTTON_LEFT && !in_chat_mode && !show_session_menu)
                        rt.gui_pointer_up(1, sdl_event.button.x, sdl_event.button.y);
                } else if (sdl_event.type == SDL_EVENT_MOUSE_WHEEL) {
                    if (!in_chat_mode && !show_session_menu)
                        rt.gui_pointer_wheel(sdl_event.wheel.mouse_x, sdl_event.wheel.mouse_y,
                                             sdl_event.wheel.y);
                } else if (sdl_event.type == SDL_EVENT_KEY_DOWN) {
                    if (!in_chat_mode && !show_session_menu && rt.gui_keyboard_captured()) {
                        // A focused TextBox owns the keyboard: host shortcuts
                        // (Esc menu, Slash/Enter chat) and WASD wait.
                        if (!sdl_event.key.repeat) {
                            switch (sdl_event.key.key) {
                                case SDLK_ESCAPE: rt.gui_escape(); break;
                                case SDLK_RETURN:
                                case SDLK_KP_ENTER: rt.gui_submit(); break;
                                case SDLK_BACKSPACE: rt.gui_backspace(); break;
                                case SDLK_TAB:
                                    rt.gui_tab_focus((sdl_event.key.mod & SDL_KMOD_SHIFT) != 0);
                                    break;
                                default: break;
                            }
                        }
                    } else if (!in_chat_mode) {
                        if (!sdl_event.key.repeat && sdl_event.key.key == SDLK_ESCAPE) {
                            show_session_menu = !show_session_menu;
                        } else if (sdl_event.key.key == SDLK_SLASH || sdl_event.key.key == SDLK_RETURN) {
                            in_chat_mode = true;
                            chat_input_buffer.clear();
                            SDL_StartTextInput(params.window);
                            std::cout << "[Chat] Type your message (press ENTER to send, ESC to cancel):\n> ";
                            std::cout.flush();
                        } else if (!sdl_event.key.repeat && sdl_event.key.key == SDLK_TAB) {
                            // Tab moves focus into the first PlayerGui TextBox,
                            // if the room has one (Shift+Tab: last one).
                            rt.gui_tab_focus((sdl_event.key.mod & SDL_KMOD_SHIFT) != 0);
                        }
                    } else {
                        if (sdl_event.key.key == SDLK_RETURN || sdl_event.key.key == SDLK_KP_ENTER) {
                            if (!chat_input_buffer.empty()) rt.send_chat(chat_input_buffer);
                            chat_input_buffer.clear();
                            in_chat_mode = false;
                            SDL_StopTextInput(params.window);
                        } else if (sdl_event.key.key == SDLK_ESCAPE) {
                            chat_input_buffer.clear();
                            in_chat_mode = false;
                            SDL_StopTextInput(params.window);
                            std::cout << "[Chat] Cancelled.\n";
                        } else if (sdl_event.key.key == SDLK_BACKSPACE) {
                            if (!chat_input_buffer.empty()) {
                                chat_input_buffer.pop_back();
                                std::cout << "\b \b";
                                std::cout.flush();
                            }
                        }
                    }
                } else if (sdl_event.type == SDL_EVENT_TEXT_INPUT) {
                    if (in_chat_mode) {
                        chat_input_buffer += sdl_event.text.text;
                        std::cout << sdl_event.text.text;
                        std::cout.flush();
                    } else if (!show_session_menu && rt.gui_keyboard_captured()) {
                        rt.gui_char(sdl_event.text.text);
                    }
                }
            }
            // Text input is enabled only while a GUI TextBox owns focus (chat
            // mode manages its own start/stop).
            const bool want_gui_text = !in_chat_mode && rt.gui_keyboard_captured();
            if (want_gui_text && !gui_text_active) {
                SDL_StartTextInput(params.window);
                gui_text_active = true;
            } else if (!want_gui_text && gui_text_active) {
                if (!in_chat_mode) SDL_StopTextInput(params.window);
                gui_text_active = false;
            }
            ImGui_ImplOpenGL3_NewFrame();
            ImGui_ImplSDL3_NewFrame();
            ImGui::NewFrame();

            if (!in_chat_mode && !show_session_menu && !rt.gui_keyboard_captured()) {
                ImGuiIO& io = ImGui::GetIO();
                if (io.MouseDown[ImGuiMouseButton_Right]) {
                    in.orbit_dx = io.MouseDelta.x;
                    in.orbit_dy = io.MouseDelta.y;
                }
            }

            if (!in_chat_mode && !show_session_menu && !rt.gui_keyboard_captured() &&
                !ImGui::GetIO().WantCaptureKeyboard) {
                const bool* key_state = SDL_GetKeyboardState(nullptr);
                if (key_state) {
                    in.forward = key_state[SDL_SCANCODE_W] || key_state[SDL_SCANCODE_UP];
                    in.backward = key_state[SDL_SCANCODE_S] || key_state[SDL_SCANCODE_DOWN];
                    in.left = key_state[SDL_SCANCODE_A] || key_state[SDL_SCANCODE_LEFT];
                    in.right = key_state[SDL_SCANCODE_D] || key_state[SDL_SCANCODE_RIGHT];
                    in.jump_held = key_state[SDL_SCANCODE_SPACE];
                }
            }
        }

        const bool allow_gameplay = !in_chat_mode && !show_session_menu && !rt.gui_keyboard_captured();
        if (!rt.step(in, allow_gameplay)) {
            if (gui) ImGui::Render();
            break;
        }

        if (gui) {
            const auto& ov = rt.overlay();
            rt.render(params.win_width, params.win_height);

            if (show_session_menu) {
                ImGui::SetNextWindowPos(ImVec2(12, 12), ImGuiCond_FirstUseEver);
                ImGui::SetNextWindowSize(ImVec2(330, 0), ImGuiCond_FirstUseEver);
                ImGui::Begin("Session");
                ImGui::Text("Room: %s", ov.room_label.c_str());
                ImGui::Text("User: %s", ov.face_label.c_str());
                ImGui::Text("Entity: %u", ov.entity_id);
                ImGui::Text("Joined space: %zu entities (%d avatars)", ov.entity_count, ov.avatar_count);
                { const auto cur_tier = crumblt::client_render::quality_tier();
                  int qt = cur_tier == crumblt::render::QualityTier::RayTraced ? 2 : (cur_tier == crumblt::render::QualityTier::Standard ? 1 : 0);
                  if (ImGui::Combo("Quality", &qt, "Primitive\0Standard\0Ray Traced\0"))
                      crumblt::client_render::set_quality_tier(qt == 2 ? crumblt::render::QualityTier::RayTraced : (qt == 1 ? crumblt::render::QualityTier::Standard : crumblt::render::QualityTier::Primitive)); }
                { const auto cur_aa = crumblt::render::aa_mode();
                  int am = cur_aa == crumblt::render::AntiAliasingMode::Dynamic ? 2 : (cur_aa == crumblt::render::AntiAliasingMode::FXAA ? 1 : 0);
                  if (ImGui::Combo("Anti-Aliasing", &am, "Off\0FXAA\0Dynamic\0"))
                      crumblt::render::set_aa_mode(am == 2 ? crumblt::render::AntiAliasingMode::Dynamic : (am == 1 ? crumblt::render::AntiAliasingMode::FXAA : crumblt::render::AntiAliasingMode::Off)); }
                ImGui::Separator();
                if (ImGui::Button("Resume")) {
                    show_session_menu = false;
                }
                ImGui::SameLine();
                if (ImGui::Button("Leave Room")) {
                    rt.request_leave();
                }
                ImGui::SameLine();
                if (ImGui::Button("Quit")) {
                    rt.request_quit();
                }
                ImGui::TextDisabled("Press Esc to close this menu.");
                ImGui::End();
            }

            if (ov.since_join_seconds < 4.0 && !rt.leave_requested() && !rt.quit_requested()) {
                ImGui::SetNextWindowPos(
                    ImVec2(params.win_width * 0.5f, 70.0f), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
                ImGui::Begin("JoinBanner", nullptr,
                    ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                    ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs);
                ImGui::Text("Joined space: %s (%zu entities)",
                            ov.room_label.c_str(), ov.entity_count);
                ImGui::End();
            }

            ImGui::Render();
            ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
            SDL_GL_SwapWindow(params.window);
        }
        rt.finish_frame(true);
    }
    return rt.stop_and_exit();
}
} // namespace crumblt::client_world
