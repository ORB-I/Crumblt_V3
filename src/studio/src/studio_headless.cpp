#include "studio_headless.hpp"
#include "studio_all.hpp"
#include <imgui.h>
#include <cstring>
#include "ImGuizmo.h"
#include "crumblt/core/io.hpp"
#include "crumblt/core/avatar_render.hpp"
#include "crumblt/core/sha256.hpp"
#include "crumblt/core/studio_plugins.hpp"
#include <iostream>
#include <thread>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <unordered_set>
#include <unordered_map>
#include <vector>
#include <string>
namespace crumblt::studio_headless {
namespace {
using namespace crumblt::studio_types;
using crumblt::studio_ui::render_ui;
}
int run_headless_self_tests(crumblt::Registry& registry, AssetCache& asset_cache, entt::entity& selected_entity) {
    std::cout << "[Studio] Running in headless test mode.\n";
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    // Headless verification must not overwrite the creator's saved window layout.
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2(1280.0f, 720.0f);
    io.DeltaTime = 1.0f / 60.0f;

    unsigned char* pixels = nullptr;
    int width = 0, height = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

    // Select first entity with transform
    auto view = registry.view<crumblt::ecs::Transform>();
    for (auto entity : view) {
        selected_entity = entity;
        break;
    }

    if (selected_entity != entt::null) {
        auto& tf = registry.get<crumblt::ecs::Transform>(selected_entity);
        std::cout << "[Studio] Initial Entity #" << static_cast<uint32_t>(selected_entity)
                  << " Transform: [" << tf.position.x << ", " << tf.position.y << ", " << tf.position.z << "]\n";

        // Mutate position
        tf.position.x += 5.0f;
        tf.position.y += 2.5f;
        tf.position.z -= 1.0f;

        std::cout << "[Studio] Mutated Entity #" << static_cast<uint32_t>(selected_entity)
                  << " Transform: [" << tf.position.x << ", " << tf.position.y << ", " << tf.position.z << "]\n";
    }

    ImGui::NewFrame();
    ImGuizmo::BeginFrame();
    PlaySession test_session;
    Camera test_camera;
    ViewportRect test_viewport;
    ProjectState test_project;
    GizmoState test_gizmo;
    entt::entity test_hovered = entt::null;
    DeveloperConsole test_console(registry, asset_cache, selected_entity, test_session, test_camera,
                                  test_viewport, test_project, test_gizmo, test_hovered);
    render_ui(registry, asset_cache, selected_entity, test_session, test_camera, 1.0f / 60.0f,
              test_viewport, test_project, test_gizmo, test_hovered, test_console);
    ImGui::Render();

    // Verify Play Mode lifecycle in headless mode
    start_play_mode(test_session, registry);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    stop_play_mode(test_session, &registry);

    // Verify Play Mode player input drives the local avatar transform and
    // that the local avatar entity keeps the ID used to hide it in
    // first-person rendering.
    {
        crumblt::Registry play_reg;
        crumblt::WorldSnapshot::create_default().apply_to(play_reg);
        // Service-created Luau script root (the reported Play Mode bug: this
        // entity was deleted from the hierarchy by the first filtered
        // snapshot because apply_to treated absence as deletion).
        const entt::entity play_luau_ent =
            crumblt::studio_scene::create_server_script(
                play_reg, "My Luau 1", "ServerScriptStorage", "luau");
        const uint32_t play_luau_id = static_cast<uint32_t>(play_luau_ent);
        PlaySession play_session;
        start_play_mode(play_session, play_reg);

        auto pump = [&](int iterations) {
            for (int i = 0; i < iterations; ++i) {
                if (play_session.client_host) {
                    ENetEvent ev;
                    while (enet_host_service(play_session.client_host, &ev, 0) > 0) {
                        if (ev.type == ENET_EVENT_TYPE_CONNECT) {
                            play_session.client_connected = true;
                        } else if (ev.type == ENET_EVENT_TYPE_RECEIVE) {
                            std::string payload(reinterpret_cast<char*>(ev.packet->data),
                                                ev.packet->dataLength);
                            while (!payload.empty() && payload.back() == '\0') payload.pop_back();
                            enet_packet_destroy(ev.packet);
                            crumblt::WorldSnapshot incoming;
                            if (crumblt::WorldSnapshot::from_json(payload, incoming)) {
                                if (play_session.preserved_play_entity_ids.empty())
                                    incoming.apply_to(play_reg);
                                else
                                    incoming.apply_to_preserving_server_only(
                                        play_reg, play_session.preserved_play_entity_ids);
                            }
                        } else if (ev.type == ENET_EVENT_TYPE_DISCONNECT) {
                            play_session.client_connected = false;
                            play_session.server_peer = nullptr;
                        }
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        };

        auto send_position = [&](float x, float y, float z) {
            std::ostringstream ss;
            ss << "{\"type\":\"player_input\",\"position\":[" << x << "," << y << "," << z << "]}";
            const std::string j = ss.str();
            ENetPacket* p = enet_packet_create(j.data(), j.size() + 1, ENET_PACKET_FLAG_RELIABLE);
            enet_peer_send(play_session.server_peer, 0, p);
            enet_host_flush(play_session.client_host);
        };

        pump(30); // finish the handshake and apply the initial snapshot
        send_position(5.0f, 1.5f, 6.0f);
        pump(15);
        send_position(14.0f, 1.5f, 18.0f);
        pump(15);

        bool avatar_found = false;
        bool avatar_follows = false;
        bool local_id_ok = false;
        for (auto [entity, avatar] : play_reg.view<const crumblt::ecs::Avatar>().each()) {
            (void)avatar;
            avatar_found = true;
            if (const auto* tf = play_reg.try_get<crumblt::ecs::Transform>(entity)) {
                avatar_follows = std::fabs(tf->position.x - 14.0f) < 1e-3f &&
                                 std::fabs(tf->position.z - 18.0f) < 1e-3f;
            }
            local_id_ok = static_cast<uint32_t>(entity) == play_session.my_avatar_id;
        }
        const bool server_script_survives_play = play_luau_ent != entt::null &&
            play_reg.try_get<crumblt::ecs::Script>(play_luau_ent) != nullptr &&
            play_reg.try_get<crumblt::ecs::Placement>(play_luau_ent) != nullptr &&
            crumblt::ecs::canonical_service_name(
                play_reg.get<crumblt::ecs::Placement>(play_luau_ent).service) ==
                "ServerScriptStorage" &&
            play_session.preserved_play_entity_ids.count(play_luau_id) != 0;
        // Jump rubber-band regression: predicted camera arc must survive
        // authoritative snapshots. Drive the REAL reconcile helper against
        // snapshots pumped over the wire: predict a jump locally (studio_ui
        // path), send sequenced delta inputs, then for ~1s of snapshots
        // assert camera Y never snaps back toward the server arc (the old
        // bug: apply_to wrote server Y straight into the avatar/camera).
        {
            Camera jump_camera;
            jump_camera.pos = crumblt::math::Vec3(0.0f, crumblt::physics::kPlayerGroundY, 4.0f);
            jump_camera.target = crumblt::math::Vec3(0.0f, crumblt::physics::kPlayerGroundY, 3.0f);
            PlaySession jump_session;
            jump_session.player_body.grounded = true;
            const uint32_t jid = play_session.my_avatar_id;
            jump_session.my_avatar_id = jid;
            bool jump_ok = true;
            bool saw_airborne = false;
            float max_snap = 0.0f;
            // Ground the session first so the server avatar exists at spawn.
            send_position(0.0f, crumblt::physics::kPlayerGroundY, 4.0f);
            pump(10);
            const auto j_gravity = crumblt::physics::world_gravity(play_reg);
            for (int frame = 0; frame < 80 && jump_ok; ++frame) {
                const crumblt::math::Vec3 before = jump_camera.pos;
                const bool jump_now = (frame == 0);
                jump_session.play_world.sync(play_reg);
                jump_session.play_world.step_capsule(
                    jump_session.player_body, jump_camera.pos,
                    j_gravity, 1.0f / 60.0f, jump_now,
                    crumblt::math::Vec3(0.0f, 0.0f, 0.0f));
                const crumblt::math::Vec3 predicted = jump_camera.pos;
                if (predicted.y > crumblt::physics::kPlayerGroundY + 0.05f) saw_airborne = true;
                const uint64_t seq = ++jump_session.play_input_seq;
                const crumblt::math::Vec3 actual_delta(predicted.x - before.x, 0.0f, predicted.z - before.z);
                jump_session.play_pending_inputs.push_back(
                    PlaySession::PlayPendingInput{seq, actual_delta, jump_now, 1.0f / 60.0f, jump_session.player_body});
                {
                    std::ostringstream ss;
                    ss << "{\"type\":\"player_input\",\"position\":[" << predicted.x << "," << predicted.y << "," << predicted.z << "]";
                    ss << ",\"seq\":" << seq << ",\"sent_ms\":1";
                    ss << ",\"move_delta\":[" << actual_delta.x << "," << actual_delta.z << "]";
                    if (jump_now) ss << ",\"jump\":true";
                    ss << "}";
                    const std::string j = ss.str();
                    ENetPacket* p = enet_packet_create(j.data(), j.size() + 1, ENET_PACKET_FLAG_RELIABLE);
                    enet_peer_send(play_session.server_peer, 0, p);
                    enet_host_flush(play_session.client_host);
                }
                // Pump one snapshot batch through the REAL reconcile path.
                if (play_session.client_host) {
                    ENetEvent ev;
                    while (enet_host_service(play_session.client_host, &ev, 0) > 0) {
                        if (ev.type == ENET_EVENT_TYPE_RECEIVE) {
                            std::string payload(reinterpret_cast<char*>(ev.packet->data), ev.packet->dataLength);
                            while (!payload.empty() && payload.back() == '\0') payload.pop_back();
                            enet_packet_destroy(ev.packet);
                            crumblt::WorldSnapshot incoming;
                            if (crumblt::WorldSnapshot::from_json(payload, incoming)) {
                                incoming.apply_to(play_reg);
                                max_snap = std::max(max_snap, std::fabs(jump_camera.pos.y - predicted.y));
                                crumblt::studio_play::reconcile_play_camera(jump_session, jump_camera, play_reg, incoming);
                                max_snap = std::max(max_snap, std::fabs(jump_camera.pos.y - predicted.y));
                                crumblt::studio_play::sync_local_play_avatar(play_reg, play_session, jump_camera.pos);
                            }
                        } else if (ev.type == ENET_EVENT_TYPE_DISCONNECT) {
                            play_session.client_connected = false;
                            play_session.server_peer = nullptr;
                        }
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                // Continuity: after a snapshot, camera must stay near the
                // predicted arc (rewind+replay), not snap to server Y.
                if (std::fabs(jump_camera.pos.y - predicted.y) > 0.60f) jump_ok = false;
                if (!std::isfinite(jump_camera.pos.y)) jump_ok = false;
            }
            jump_ok = jump_ok && saw_airborne && jump_session.play_reconcile_active;
            std::cout << "[Studio] Play jump reconcile: " << (jump_ok ? "ok" : "FAIL")
                      << " (airborne=" << (saw_airborne ? 1 : 0)
                      << ", reconcile=" << (jump_session.play_reconcile_active ? 1 : 0)
                      << ", max_snap=" << max_snap << ").\n";
            // Deterministic velocity-seed regression (no network): author a
            // snapshot whose acked input carried upward velocity, replay a
            // few unacked zero-delta steps, and assert the reconciled Y
            // stays on the rising arc. The old vy=0 restart re-fell from
            // rest here (the teleport), independent of wire timing.
            {
                PlaySession seed_session;
                seed_session.my_avatar_id = jid;
                seed_session.player_body.grounded = true;
                seed_session.player_body.vertical_velocity = 0.0f;
                Camera seed_camera;
                seed_camera.pos = crumblt::math::Vec3(0.0f, crumblt::physics::kPlayerGroundY, 4.0f);
                seed_camera.target = crumblt::math::Vec3(0.0f, crumblt::physics::kPlayerGroundY, 3.0f);
                crumblt::math::Vec3 seed_pos = seed_camera.pos;
                seed_session.play_world.sync(play_reg);
                for (int i = 0; i < 8; ++i) {
                    const bool sj = (i == 0);
                    seed_session.play_world.step_capsule(
                        seed_session.player_body, seed_pos,
                        j_gravity, 1.0f / 60.0f, sj,
                        crumblt::math::Vec3(0.0f, 0.0f, 0.0f));
                    seed_session.play_pending_inputs.push_back(
                        PlaySession::PlayPendingInput{static_cast<uint64_t>(i + 1),
                                                      crumblt::math::Vec3(0.0f, 0.0f, 0.0f),
                                                      sj, 1.0f / 60.0f, seed_session.player_body});
                }
                const float predicted_y = seed_pos.y;
                // Server acked the jump input (seq 1) but is still near the
                // ground: authoritative Y ~ ground truth with vy seeded.
                crumblt::WorldSnapshot seed_snap;
                crumblt::EntitySnapshot se;
                se.id = jid;
                se.has_transform = true;
                se.transform = crumblt::ecs::Transform(
                    crumblt::math::Vec3(0.0f, crumblt::physics::kPlayerGroundY + 0.10f, 4.0f));
                se.has_avatar = true;
                se.avatar = crumblt::ecs::Avatar("StudioUser", "StudioPlayer", 1u);
                se.avatar.acked_input_seq = 1;
                se.avatar.is_grounded = false;
                seed_snap.entities.push_back(se);
                seed_camera.pos = seed_pos;
                crumblt::studio_play::reconcile_play_camera(seed_session, seed_camera, play_reg, seed_snap);
                const float seed_err = std::fabs(seed_camera.pos.y - predicted_y);
                const bool seed_ok = seed_session.play_reconcile_active && seed_err < 0.25f &&
                                     seed_camera.pos.y > crumblt::physics::kPlayerGroundY + 0.30f;
                std::cout << "[Studio] Play jump velocity-seed: " << (seed_ok ? "ok" : "FAIL")
                          << " (predicted_y=" << predicted_y
                          << ", reconciled_y=" << seed_camera.pos.y
                          << ", err=" << seed_err << ").\n";
            }
        }

        // Interpolation smoothing regression (display only): remote
        // samples interpolate between ticks, and the shared damp helper
        // converges without overshoot.
        {
            PlaySession interp_session;
            const uint32_t jid = play_session.my_avatar_id;
            interp_session.my_avatar_id = jid;
            crumblt::WorldSnapshot s1;
            crumblt::EntitySnapshot e1;
            e1.id = jid + 77;
            e1.has_transform = true;
            e1.transform = crumblt::ecs::Transform(crumblt::math::Vec3(0.0f, 1.0f, 0.0f));
            s1.entities.push_back(e1);
            crumblt::WorldSnapshot s2 = s1;
            s2.entities[0].transform = crumblt::ecs::Transform(crumblt::math::Vec3(0.0f, 3.0f, 0.0f));
            const auto t0 = std::chrono::steady_clock::now();
            crumblt::studio_play::push_play_interp_transform(interp_session, s1, t0);
            crumblt::studio_play::push_play_interp_transform(interp_session, s2, t0 + std::chrono::milliseconds(50));
            crumblt::ecs::Transform out_tf;
            const bool have_mid = crumblt::studio_play::play_interp_transform(
                interp_session, jid + 77, out_tf, t0 + std::chrono::milliseconds(75));
            const bool interp_ok = have_mid && out_tf.position.y > 1.2f && out_tf.position.y < 2.8f;
            crumblt::math::Vec3 damped(0.0f, 0.0f, 0.0f);
            const crumblt::math::Vec3 damp_target(0.0f, 2.0f, 0.0f);
            for (int i = 0; i < 120; ++i) {
                damped = crumblt::physics::smooth_damp_position(damped, damp_target, 1.0f / 60.0f);
            }
            const bool damp_ok = std::fabs(damped.y - 2.0f) < 1e-3f;
            std::cout << "[Studio] Play interp smoothing: " << ((interp_ok && damp_ok) ? "ok" : "FAIL")
                      << " (mid_y=" << out_tf.position.y << ", damped_y=" << damped.y << ").\n";
        }

        stop_play_mode(play_session, &play_reg);
        std::cout << "[Studio] Play Mode local avatar: spawned="
                  << (avatar_found ? "ok" : "FAIL")
                  << ", follows_input=" << (avatar_follows ? "ok" : "FAIL")
                  << ", local_id=" << (local_id_ok ? "ok" : "FAIL") << ".\n";
        std::cout << "[Studio] Play Mode ServerModules survival: "
                  << (server_script_survives_play ? "ok" : "FAIL") << ".\n";
    }

    // Verify static colliders + player-capsule physics: Studio edit mode
    // leaves authored transforms untouched, Play Mode keeps placed props
    // static while the server-simulated player capsule falls/lands on the
    // baseplate, capsule-vs-AABB blocks walls and ceilings with grounded
    // state, and Stop restores the edit scene.
    {
        crumblt::Registry gravity_reg;
        crumblt::WorldSnapshot::create_default().apply_to(gravity_reg);
        const entt::entity probe = gravity_reg.create();
        gravity_reg.emplace<crumblt::ecs::Name>(probe, "Static Collider Probe");
        gravity_reg.emplace<crumblt::ecs::Transform>(
            probe, crumblt::math::Vec3(2.0f, 5.0f, 2.0f),
            crumblt::math::Quat::identity(), crumblt::math::Vec3(1.0f, 1.0f, 1.0f));
        gravity_reg.emplace<crumblt::ecs::Mesh>(
            probe, "models/primitive_cube.obj", "materials/default.mat");
        gravity_reg.emplace<crumblt::ecs::BoxCollider>(probe);
        // Same part but with BoxCollider Static unchecked: Play Mode must
        // simulate it as a dynamic body that falls onto the baseplate.
        const entt::entity dyn_probe = gravity_reg.create();
        gravity_reg.emplace<crumblt::ecs::Name>(dyn_probe, "Dynamic Collider Probe");
        gravity_reg.emplace<crumblt::ecs::Transform>(
            dyn_probe, crumblt::math::Vec3(-2.0f, 5.0f, 2.0f),
            crumblt::math::Quat::identity(), crumblt::math::Vec3(1.0f, 1.0f, 1.0f));
        gravity_reg.emplace<crumblt::ecs::Mesh>(
            dyn_probe, "models/primitive_cube.obj", "materials/default.mat");
        gravity_reg.emplace<crumblt::ecs::BoxCollider>(
            dyn_probe, crumblt::math::Vec3(0.0f, 0.0f, 0.0f),
            crumblt::math::Vec3(0.5f, 0.5f, 0.5f), false);

        const bool edit_unchanged =
            std::fabs(gravity_reg.get<crumblt::ecs::Transform>(probe).position.y - 5.0f) < 1e-4f &&
            std::fabs(gravity_reg.get<crumblt::ecs::Transform>(dyn_probe).position.y - 5.0f) < 1e-4f;

        PlaySession gravity_session;
        start_play_mode(gravity_session, gravity_reg);

        auto pump = [&](int iterations) {
            for (int i = 0; i < iterations; ++i) {
                if (gravity_session.client_host) {
                    ENetEvent ev;
                    while (enet_host_service(gravity_session.client_host, &ev, 0) > 0) {
                        if (ev.type == ENET_EVENT_TYPE_CONNECT) {
                            gravity_session.client_connected = true;
                        } else if (ev.type == ENET_EVENT_TYPE_RECEIVE) {
                            std::string payload(reinterpret_cast<char*>(ev.packet->data),
                                                ev.packet->dataLength);
                            while (!payload.empty() && payload.back() == '\0') payload.pop_back();
                            enet_packet_destroy(ev.packet);
                            crumblt::WorldSnapshot incoming;
                            if (crumblt::WorldSnapshot::from_json(payload, incoming)) {
                                incoming.apply_to(gravity_reg);
                            }
                        } else if (ev.type == ENET_EVENT_TYPE_DISCONNECT) {
                            gravity_session.client_connected = false;
                            gravity_session.server_peer = nullptr;
                        }
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        };
        auto send_gravity_position = [&](float x, float y, float z) {
            std::ostringstream ss;
            ss << "{\"type\":\"player_input\",\"position\":[" << x << "," << y << "," << z << "]}";
            const std::string j = ss.str();
            ENetPacket* p = enet_packet_create(j.data(), j.size() + 1, ENET_PACKET_FLAG_RELIABLE);
            enet_peer_send(gravity_session.server_peer, 0, p);
            enet_host_flush(gravity_session.client_host);
        };

        pump(30);
        send_gravity_position(0.0f, 6.0f, 0.0f);
        bool player_fell = false;
        bool player_landed = false;
        bool player_grounded = false;
        float last_y = 6.0f;
        for (int i = 0; i < 180; ++i) {
            pump(1);
            for (auto [entity, avatar] : gravity_reg.view<const crumblt::ecs::Avatar>().each()) {
            if (const auto* tf = gravity_reg.try_get<crumblt::ecs::Transform>(entity)) {
                if (tf->position.y < last_y - 1e-4f) player_fell = true;
                last_y = tf->position.y;
                if (std::fabs(tf->position.y - crumblt::physics::kPlayerGroundY) < 0.02f &&
                    avatar.is_grounded) {
                    player_landed = true;
                    player_grounded = avatar.is_grounded;
                }
            }
        }
            if (player_landed) break;
        }
        bool prop_static = false;
        if (const auto* tf = gravity_reg.try_get<crumblt::ecs::Transform>(probe)) {
            prop_static = std::fabs(tf->position.y - 5.0f) < 1e-4f;
        } else {
            prop_static = true; // removed from registry would also mean it was not simulated/moved
        }
        pump(40); // give the falling probe extra ticks to settle
        bool dynamic_prop_fell = false;
        if (const auto* tf = gravity_reg.try_get<crumblt::ecs::Transform>(dyn_probe)) {
            // Baseplate top is y=0, box half-extent 0.5 -> center rests at 0.5;
            // it must have fallen from 5 and not blown sideways.
            dynamic_prop_fell = tf->position.y < 2.0f && tf->position.y > 0.2f &&
                                std::fabs(tf->position.x + 2.0f) < 0.05f &&
                                std::fabs(tf->position.z - 2.0f) < 0.05f;
        }

        stop_play_mode(gravity_session, &gravity_reg);
        const bool restored = gravity_reg.valid(probe) &&
            std::fabs(gravity_reg.get<crumblt::ecs::Transform>(probe).position.y - 5.0f) < 1e-4f &&
            gravity_reg.valid(dyn_probe) &&
            std::fabs(gravity_reg.get<crumblt::ecs::Transform>(dyn_probe).position.y - 5.0f) < 1e-4f;

        // Shared capsule-vs-Jolt checks (same core used by server/client/Studio):
        // static box entities are synced into one native Jolt world and the
        // player capsule is stepped against them.
        using crumblt::physics::PlayerBody;
        const crumblt::math::Vec3 gravity = crumblt::physics::kDefaultGravity;
        const float radius = crumblt::physics::kCapsuleRadius;
        const float height = crumblt::physics::kCapsuleHeight;
        auto add_box = [](crumblt::Registry& reg, crumblt::math::Vec3 min,
                          crumblt::math::Vec3 max) {
            const entt::entity e = reg.create();
            const crumblt::math::Vec3 center((min.x + max.x) * 0.5f,
                                             (min.y + max.y) * 0.5f,
                                             (min.z + max.z) * 0.5f);
            const crumblt::math::Vec3 half(std::fabs(max.x - min.x) * 0.5f,
                                           std::fabs(max.y - min.y) * 0.5f,
                                           std::fabs(max.z - min.z) * 0.5f);
            reg.emplace<crumblt::ecs::Transform>(e, center);
            reg.emplace<crumblt::ecs::Mesh>(e, "models/primitive_cube.obj",
                                            "materials/default.mat");
            reg.emplace<crumblt::ecs::BoxCollider>(
                e, crumblt::math::Vec3(0.0f, 0.0f, 0.0f), half, true);
        };
        const crumblt::math::Vec3 floor_min{-10.0f, -1.0f, -10.0f};
        const crumblt::math::Vec3 floor_max{10.0f, 0.0f, 10.0f};
        const crumblt::math::Vec3 wall_min{1.0f, 0.0f, -10.0f};
        const crumblt::math::Vec3 wall_max{2.0f, 3.0f, 10.0f};
        const crumblt::math::Vec3 ceiling_min{-10.0f, 3.0f, -10.0f};
        const crumblt::math::Vec3 ceiling_max{10.0f, 4.0f, 10.0f};

        crumblt::Registry floor_reg;
        add_box(floor_reg, floor_min, floor_max);
        crumblt::physics::PhysicsWorld floor_world;
        floor_world.sync(floor_reg);

        PlayerBody core_body;
        crumblt::math::Vec3 core_pos(0.0f, 4.0f, 0.0f);
        bool core_fell = false;
        for (int i = 0; i < 100; ++i) {
            const float prev_y = core_pos.y;
            floor_world.step_capsule(core_body, core_pos, gravity, 0.05f, false);
            if (core_pos.y < prev_y - 1e-4f) core_fell = true;
        }
        const bool core_landed = core_fell && core_body.grounded &&
            std::fabs(core_pos.y - crumblt::physics::kPlayerGroundY) < 1e-3f;

        PlayerBody jump_body;
        jump_body.grounded = true;
        crumblt::math::Vec3 jump_pos(0.0f, crumblt::physics::kPlayerGroundY, 0.0f);
        floor_world.step_capsule(jump_body, jump_pos, gravity, 0.05f, true);
        const bool jump_airborne = jump_pos.y > crumblt::physics::kPlayerGroundY + 1e-4f &&
                                   !jump_body.grounded;
        for (int i = 0; i < 100; ++i) {
            floor_world.step_capsule(jump_body, jump_pos, gravity, 0.05f, false);
        }
        const bool jump_grounded = jump_airborne && jump_body.grounded &&
            std::fabs(jump_pos.y - crumblt::physics::kPlayerGroundY) < 1e-3f;

        crumblt::Registry wall_reg;
        add_box(wall_reg, floor_min, floor_max);
        add_box(wall_reg, wall_min, wall_max);
        crumblt::physics::PhysicsWorld wall_world;
        wall_world.sync(wall_reg);
        PlayerBody wall_body;
        wall_body.grounded = true;
        crumblt::math::Vec3 wall_pos(0.0f, crumblt::physics::kPlayerGroundY, 0.0f);
        for (int i = 0; i < 20; ++i) {
            wall_world.step_capsule(wall_body, wall_pos, gravity, 0.05f, false,
                                    crumblt::math::Vec3(0.4f, 0.0f, 0.0f));
        }
        const bool wall_blocked = std::fabs(wall_pos.x - (1.0f - radius)) < 1e-3f &&
                                  std::fabs(wall_pos.y - crumblt::physics::kPlayerGroundY) < 1e-3f;

        crumblt::Registry ceil_reg;
        add_box(ceil_reg, floor_min, floor_max);
        add_box(ceil_reg, ceiling_min, ceiling_max);
        crumblt::physics::PhysicsWorld ceil_world;
        ceil_world.sync(ceil_reg);
        PlayerBody ceil_body;
        ceil_body.grounded = true;
        crumblt::math::Vec3 ceil_pos(0.0f, crumblt::physics::kPlayerGroundY, 0.0f);
        float max_top = 0.0f;
        bool ceiling_hit = false;
        ceil_world.step_capsule(ceil_body, ceil_pos, gravity, 0.05f, true);
        for (int i = 0; i < 60; ++i) {
            ceil_world.step_capsule(ceil_body, ceil_pos, gravity, 0.05f, false);
            max_top = std::max(max_top, ceil_pos.y + height * 0.5f);
            if (std::fabs(ceil_pos.y - (3.0f - height * 0.5f)) < 1e-3f) ceiling_hit = true;
        }
        const bool ceiling_blocked = ceiling_hit && max_top <= 3.0f + 1e-3f;

        std::cout << "[Studio] Play Mode gravity: edit_unchanged="
                  << (edit_unchanged ? "ok" : "FAIL")
                  << ", prop_static=" << (prop_static ? "ok" : "FAIL")
                  << ", dynamic_prop=" << (dynamic_prop_fell ? "ok" : "FAIL")
                  << ", player_fell=" << (player_fell ? "ok" : "FAIL")
                  << ", player_landed=" << ((player_landed && player_grounded) ? "ok" : "FAIL")
                  << ", restored=" << (restored ? "ok" : "FAIL") << ".\n";
        std::cout << "[Studio] Capsule physics: fall=" << (core_fell ? "ok" : "FAIL")
                  << ", land=" << (core_landed ? "ok" : "FAIL")
                  << ", grounded=" << (jump_grounded ? "ok" : "FAIL")
                  << ", wall=" << (wall_blocked ? "ok" : "FAIL")
                  << ", ceiling=" << (ceiling_blocked ? "ok" : "FAIL") << ".\n";
    }

    // Loose modules in scripts/ must NOT run by themselves: only Script
    // components attached to entities that are actually in the room run.
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path scripts_dir = resolve_relative_file("scripts");
        const bool created_dir = !fs::exists(scripts_dir, ec);
        if (created_dir) fs::create_directories(scripts_dir, ec);
        const fs::path loose_path = scripts_dir / "crumblt_loose_no_entity_test.wat";
        {
            std::ofstream wat(loose_path, std::ios::binary | std::ios::trunc);
            wat << R"WAT((module (func (export "on_tick"))))WAT";
        }
        const std::string loose_str = loose_path.generic_string();
        const std::string loose_key = canonical_script_key(loose_str);

        crumblt::Registry room_reg;
        crumblt::WorldSnapshot::create_default().apply_to(room_reg);
        PlaySession loose_session;
        start_play_mode(loose_session, room_reg);
        std::this_thread::sleep_for(std::chrono::milliseconds(180));
        const bool loose_ignored = loose_session.script_specs.empty();
        const bool loose_loaded_none = loose_session.script_loaded_count.load() == 0;
        const bool loose_ticks_none = loose_session.script_ticks.load() == 0;
        stop_play_mode(loose_session, &room_reg);

        // Attaching the Script component to a room entity makes it run.
        entt::entity host = entt::null;
        for (auto [entity, n] : room_reg.view<const crumblt::ecs::Name>().each()) {
            if (n.value == "Baseplate") { host = entity; break; }
        }
        const bool host_ok = host != entt::null;
        if (host_ok) {
            crumblt::ecs::Script sc;
            sc.module_path = loose_str;
            sc.is_active = true;
            room_reg.emplace<crumblt::ecs::Script>(host, sc);
        }
        PlaySession entity_session;
        start_play_mode(entity_session, room_reg);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        bool spec_ok = false;
        for (const auto& spec : entity_session.script_specs) {
            if (!spec.inline_script && canonical_script_key(spec.resolved_path) == loose_key &&
                spec.entity_id == static_cast<uint32_t>(host)) {
                spec_ok = true;
            }
        }
        const uint32_t loaded = entity_session.script_loaded_count.load();
        const bool loaded_ok = loaded == entity_session.script_specs.size() && loaded == 1;
        const bool ticks_ok = entity_session.script_ticks.load() > 0;
        const bool errors_ok = entity_session.script_errors.load() == 0;
        queue_play_script_reload(entity_session, room_reg);
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        const bool reload_ok = entity_session.script_loaded_count.load() == loaded && loaded > 0;
        stop_play_mode(entity_session, &room_reg);
        fs::remove(loose_path, ec);
        if (created_dir) fs::remove(scripts_dir, ec);
        std::cout << "[Studio] Room-only scripts (no scripts/ autoload): loose-ignored="
                  << ((loose_ignored && loose_loaded_none && loose_ticks_none) ? "ok" : "FAIL")
                  << ", host=" << (host_ok ? "ok" : "FAIL")
                  << ", spec=" << (spec_ok ? "ok" : "FAIL")
                  << ", loaded=" << (loaded_ok ? "ok" : "FAIL")
                  << ", ticks=" << (ticks_ok ? "ok" : "FAIL")
                  << ", errors=" << (errors_ok ? "ok" : "FAIL")
                  << ", reload=" << (reload_ok ? "ok" : "FAIL") << ".\n";
    }

    // Regression: script-owned entity lifecycle. Spawned entities carry an
    // UgcOwner tag (script ID + instance generation); default reloads
    // despawn the old instance's props before init, opt-in persistence keeps
    // them tagged for tag-based re-acquisition, and cross-script
    // set_transform is rejected.
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path scripts_dir = resolve_relative_file("scripts");
        const bool created_dir = !fs::exists(scripts_dir, ec);
        if (created_dir) fs::create_directories(scripts_dir, ec);

        const fs::path lifecycle_path = scripts_dir / "crumblt_owner_lifecycle_test.wat";
        const fs::path trap_path = scripts_dir / "crumblt_owner_trap_test.wat";
        const fs::path setter_path = scripts_dir / "crumblt_owner_setter_test.wat";
        const std::string owner_rel = "scripts/" + lifecycle_path.filename().string();
        const std::string trap_rel = "scripts/" + trap_path.filename().string();

        {
            std::ofstream wat(lifecycle_path, std::ios::binary | std::ios::trunc);
            wat << R"WAT((module
  (import "env" "spawn_prop" (func $spawn_prop (param i32 f32 f32 f32) (result i32)))
  (import "env" "get_owned_count" (func $get_owned_count (result i32)))
  (import "env" "get_owned_entity" (func $get_owned_entity (param i32) (result i32)))
  (import "env" "set_transform" (func $set_transform (param i32 f32 f32 f32)))
  (func (export "init")
call $get_owned_count
i32.eqz
if
  i32.const 1
  f32.const 2.0
  f32.const 2.0
  f32.const 2.0
  call $spawn_prop
  drop
end
  )
  (func (export "on_tick")
call $get_owned_count
i32.const 0
i32.gt_s
if
  i32.const 0
  call $get_owned_entity
  f32.const 4.0
  f32.const 2.0
  f32.const 2.0
  call $set_transform
end
  )
))WAT";
        }
        {
            std::ofstream wat(setter_path, std::ios::binary | std::ios::trunc);
            wat << R"WAT((module
  (import "env" "set_transform" (func $set_transform (param i32 f32 f32 f32)))
  (func (export "on_tick")
i32.const 500
f32.const 99.0
f32.const 99.0
f32.const 99.0
call $set_transform
  )
))WAT";
        }

        const std::string owner_key = canonical_script_key(lifecycle_path.generic_string());
        const std::string trap_key = canonical_script_key(trap_path.generic_string());
        const std::string manifest_file = (scripts_dir / "script_manifest.json").generic_string();
        {
            const std::string stale_backup = manifest_file + ".headless-backup";
            std::error_code hec;
            if (fs::exists(stale_backup, hec)) {
                std::ifstream bin(stale_backup, std::ios::binary);
                if (bin.is_open()) {
                    std::string bytes((std::istreambuf_iterator<char>(bin)), std::istreambuf_iterator<char>());
                    std::string werr;
                    if (crumblt::io::atomic_write_file(manifest_file, bytes, &werr)) {
                        std::cout << "[Studio] Recovered script_manifest.json from interrupted headless run backup.\n";
                        fs::remove(stale_backup, hec);
                    } else {
                        std::cerr << "[Studio] WARNING: stale headless backup present but recovery failed: " << werr << "\n";
                    }
                }
            }
        }

        std::string original_manifest;
        bool had_manifest = false;
        {
            std::ifstream in(manifest_file, std::ios::binary);
            if (in.is_open()) {
                had_manifest = true;
                original_manifest.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            }
        }
        // Crash/interrupt safety: persist the original manifest bytes to a
        // sibling backup file (atomically) BEFORE any override is written.
        // If this process is killed mid-test, the on-disk backup lets the next
        // run (or a manual restore) recover the real manifest. The backup is
        // removed only after a successful restore below.
        const std::string manifest_backup_file = manifest_file + ".headless-backup";
        {
            bool backup_ok = false;
            if (had_manifest) {
                std::string werr;
                backup_ok = crumblt::io::atomic_write_file(manifest_backup_file, original_manifest, &werr);
                if (!backup_ok) {
                    std::cout << "[Studio] WARNING: could not back up script_manifest.json ("
                              << werr << "); headless manifest tests will still run but crash recovery is degraded.\n";
                }
            }
            static thread_local std::string tl_manifest_backup;
            static thread_local std::string tl_manifest_file;
            static thread_local bool tl_had_manifest = false;
            tl_manifest_backup = manifest_backup_file;
            tl_manifest_file = manifest_file;
            tl_had_manifest = had_manifest;
            static bool atexit_registered = false;
            if (!atexit_registered) {
                atexit_registered = true;
                std::atexit([]() {
                    std::error_code aec;
                    std::ifstream bin(tl_manifest_backup, std::ios::binary);
                    if (bin.is_open()) {
                        std::string bytes((std::istreambuf_iterator<char>(bin)), std::istreambuf_iterator<char>());
                        std::string werr;
                        (void)crumblt::io::atomic_write_file(tl_manifest_file, bytes, &werr);
                        std::filesystem::remove(tl_manifest_backup, aec);
                    } else if (!tl_had_manifest) {
                        std::filesystem::remove(tl_manifest_file, aec);
                    }
                });
            }
        }
        auto write_manifest_override = [&](const std::string& persist_path) {
            std::string content = "{\n  \"script\": \"scripts/demo_ugc.wat\",\n"
               "  \"capabilities\": [\"spawn_prop\", \"set_transform\", \"identity\", \"read_transform\", \"hierarchy_read\", \"hierarchy_write\", \"call_scripts\"],\n"
               "  \"persist_across_reload\": false";
            if (!persist_path.empty()) {
                content += ",\n  \"persist_overrides\": { \"" + persist_path + "\": true }";
            }
            content += "\n}\n";
            std::string werr;
            if (!crumblt::io::atomic_write_file(manifest_file, content, &werr)) {
                std::cout << "[Studio] WARNING: could not write manifest override: " << werr << "\n";
            }
        };

        // 1) Ownership enforcement at the sandbox boundary.
        bool own_ok = false, cross_denied = false, own_move_ok = false;
        {
            crumblt::Registry owner_reg;
            crumblt::RoomState owner_room;
            std::unordered_map<uint32_t, entt::entity> owner_ids;
            uint32_t owner_next_id = 500;
            std::vector<uint32_t> owner_users;
            std::unordered_set<std::string> owner_caps = {"spawn_prop", "set_transform", "identity", "read_transform"};
            crumblt::wasm::WasmSandbox a, b;
            bool init_a = a.init(&owner_room, 50000, 16 * 1024 * 1024, &owner_reg, &owner_ids,
                                 &owner_next_id, &owner_caps, &owner_users, "owner-a", 1, false, 0, 256) &&
                          a.load_file(lifecycle_path.generic_string(), "owner_a");
            own_ok = init_a && owner_ids.count(500) != 0 &&
                     owner_reg.try_get<crumblt::ecs::UgcOwner>(owner_ids[500]) != nullptr &&
                     owner_reg.try_get<crumblt::ecs::UgcOwner>(owner_ids[500])->script_id == "owner-a";
            bool init_b = b.init(&owner_room, 50000, 16 * 1024 * 1024, &owner_reg, &owner_ids,
                                 &owner_next_id, &owner_caps, &owner_users, "owner-b", 1, false, 0, 256) &&
                          b.load_file(setter_path.generic_string(), "owner_b");
            bool b_failed = init_b && !b.execute_on_tick(5000);
            float x_after_cross = -1.0f;
            if (owner_ids.count(500) && owner_reg.valid(owner_ids[500])) {
                if (auto* tf = owner_reg.try_get<crumblt::ecs::Transform>(owner_ids[500])) x_after_cross = tf->position.x;
            }
            cross_denied = b_failed && std::fabs(x_after_cross - 2.0f) < 1e-4f;
            bool a_tick = a.execute_on_tick(5000);
            float x_after_own = -1.0f;
            if (owner_ids.count(500) && owner_reg.valid(owner_ids[500])) {
                if (auto* tf = owner_reg.try_get<crumblt::ecs::Transform>(owner_ids[500])) x_after_own = tf->position.x;
            }
            own_move_ok = a_tick && std::fabs(x_after_own - 4.0f) < 1e-4f;
            a.despawn_owned_entities();
            b.despawn_owned_entities();
        }
        // Keep the trap/setter modules out of the scripts/ folder while the
        // reload + persistence scenarios run, so their intentional failures
        // don't pollute the per-session error counts under test.
        fs::remove(setter_path, ec);

        auto pump_play = [&](PlaySession& ps, crumblt::Registry& target, int iterations) {
            for (int i = 0; i < iterations; ++i) {
                if (ps.client_host) {
                    ENetEvent ev;
                    while (enet_host_service(ps.client_host, &ev, 0) > 0) {
                        if (ev.type == ENET_EVENT_TYPE_RECEIVE) {
                            std::string payload(reinterpret_cast<char*>(ev.packet->data), ev.packet->dataLength);
                            while (!payload.empty() && payload.back() == '\0') payload.pop_back();
                            enet_packet_destroy(ev.packet);
                            bool handled_script_event = false;
                            if (payload.find("\"script_event\"") != std::string::npos) {
                                crumblt::json::Value event_msg;
                                std::string event_parse_error;
                                if (crumblt::json::Value::parse(payload, event_msg, event_parse_error) && event_msg.is_object() &&
                                    event_msg["type"].as_string() == "script_event") {
                                    const std::string event_name = event_msg["name"].as_string();
                                    const crumblt::json::Value* event_payload = event_msg.find("payload");
                                    const std::string event_payload_json = event_payload
                                        ? event_payload->dump() : std::string("{}");
                                    if (ps.client_scripts && !event_name.empty()) {
                                        ps.client_scripts->dispatch_event(event_name, event_payload_json);
                                    }
                                    handled_script_event = true;
                                }
                            }
                            if (!handled_script_event && crumblt::studio_play::route_play_client_remote_packet(ps, payload)) {
                                handled_script_event = true;
                            }
                            crumblt::WorldSnapshot incoming;
                            if (!handled_script_event && crumblt::WorldSnapshot::from_json(payload, incoming)) {
                                std::unordered_set<uint32_t> preserved = ps.preserved_play_entity_ids;
                                if (ps.client_scripts) {
                                    auto local_ids = ps.client_scripts->local_entity_ids();
                                    preserved.insert(local_ids.begin(), local_ids.end());
                                }
                                if (preserved.empty())
                                    incoming.apply_to(target);
                                else
                                    incoming.apply_to_preserving_server_only(target, preserved);
                                crumblt::studio_play::sync_play_client_scripts(ps, target, incoming);
                            }
                        } else if (ev.type == ENET_EVENT_TYPE_DISCONNECT) {
                            ps.client_connected = false;
                            ps.server_peer = nullptr;
                        }
                    }
                }
                crumblt::studio_play::tick_play_client_scripts(ps, 0.01);
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        };

        auto attach_room_script = [](crumblt::Registry& reg, const fs::path& module) {
            entt::entity host = entt::null;
            for (auto [entity, n] : reg.view<const crumblt::ecs::Name>().each()) {
                if (n.value == "Baseplate") { host = entity; break; }
            }
            if (host == entt::null) {
                for (auto entity : reg.view<const crumblt::ecs::Transform>()) { host = entity; break; }
            }
            if (host == entt::null) return;
            crumblt::ecs::Script sc;
            sc.module_path = module.generic_string();
            sc.is_active = true;
            reg.emplace<crumblt::ecs::Script>(host, sc);
        };

        struct OwnedStats {
            size_t count{0};
            uint64_t generation{0};
            float x{0.0f};
            bool tagged{false};
        };
        auto owned_stats = [&](crumblt::Registry& reg, const std::string& key) {
            OwnedStats st;
            for (auto [entity, owner] : reg.view<const crumblt::ecs::UgcOwner>().each()) {
                if (canonical_script_key(owner.script_id) != key) continue;
                st.count++;
                st.generation = owner.instance_generation;
                st.tagged = true;
                if (const auto* tf = reg.try_get<crumblt::ecs::Transform>(entity)) st.x = tf->position.x;
            }
            return st;
        };

        // 2) Default reload (persist_across_reload=false): old props are
        //    despawned before init; count stays 1 with a new generation.
        write_manifest_override("");
        bool default_init_ok = false, default_reload_ok = false;
        {
            crumblt::Registry reload_reg;
            crumblt::WorldSnapshot::create_default().apply_to(reload_reg);
            attach_room_script(reload_reg, lifecycle_path);
            PlaySession reload_session;
            start_play_mode(reload_session, reload_reg);
            pump_play(reload_session, reload_reg, 45);
            OwnedStats before = owned_stats(reload_reg, owner_key);
            default_init_ok = before.count == 1 && before.tagged && before.generation == 1;
            queue_play_script_reload(reload_session, reload_reg);
            pump_play(reload_session, reload_reg, 60);
            OwnedStats after = owned_stats(reload_reg, owner_key);
            default_reload_ok = after.count == 1 && after.generation >= 2 &&
                                reload_session.script_errors.load() == 0;
            stop_play_mode(reload_session, &reload_reg);
            std::cout << "[Studio] Script-owned reload cleanup: initial=" << (default_init_ok ? "ok" : "FAIL")
                      << ", after_reload=" << (default_reload_ok ? "ok" : "FAIL")
                      << " (count " << before.count << " -> " << after.count
                      << ", gen " << before.generation << " -> " << after.generation << ").\n";
        }

        // 3) Opt-in persistence: old entity survives reload (generation 1),
        //    new instance re-acquires it by tag and moves it without errors.
        write_manifest_override(owner_rel);
        bool persist_init_ok = false, persist_reload_ok = false;
        {
            crumblt::Registry persist_reg;
            crumblt::WorldSnapshot::create_default().apply_to(persist_reg);
            attach_room_script(persist_reg, lifecycle_path);
            PlaySession persist_session;
            start_play_mode(persist_session, persist_reg);
            pump_play(persist_session, persist_reg, 45);
            OwnedStats before = owned_stats(persist_reg, owner_key);
            persist_init_ok = before.count == 1 && before.generation == 1;
            queue_play_script_reload(persist_session, persist_reg);
            pump_play(persist_session, persist_reg, 65);
            OwnedStats after = owned_stats(persist_reg, owner_key);
            persist_reload_ok = after.count == 1 && after.generation == 1 &&
                                std::fabs(after.x - 4.0f) < 1e-3f &&
                                persist_session.script_errors.load() == 0;
            stop_play_mode(persist_session, &persist_reg);
            std::cout << "[Studio] Script-owned persist across reload: initial=" << (persist_init_ok ? "ok" : "FAIL")
                      << ", kept_entity=" << (after.generation == 1 && after.count == 1 ? "ok" : "FAIL")
                      << ", reacquired=" << (std::fabs(after.x - 4.0f) < 1e-3f ? "ok" : "FAIL")
                      << ", errors=" << (persist_reload_ok ? "ok" : "FAIL")
                      << " (count " << before.count << " -> " << after.count
                      << ", gen " << before.generation << " -> " << after.generation << ").\n";
        }

        // 4) Crash/fuel trap hygiene: default policy despawns owned props;
        //    opt-in persistence leaves them orphaned-but-tagged.
        {
            std::ofstream wat(trap_path, std::ios::binary | std::ios::trunc);
            wat << R"WAT((module
  (import "env" "spawn_prop" (func $spawn_prop (param i32 f32 f32 f32) (result i32)))
  (func (export "init")
i32.const 3
f32.const 5.0
f32.const 1.0
f32.const 5.0
call $spawn_prop
drop
  )
  (func (export "on_tick")
(loop $forever
  br $forever
)
  )
))WAT";
        }
        write_manifest_override("");
        bool trap_despawn_ok = false, trap_persist_ok = false;
        {
            crumblt::Registry trap_reg;
            crumblt::WorldSnapshot::create_default().apply_to(trap_reg);
            attach_room_script(trap_reg, trap_path);
            PlaySession trap_session;
            start_play_mode(trap_session, trap_reg);
            pump_play(trap_session, trap_reg, 55);
            OwnedStats st = owned_stats(trap_reg, trap_key);
            trap_despawn_ok = st.count == 0 && trap_session.script_errors.load() > 0;
            stop_play_mode(trap_session, &trap_reg);
        }
        write_manifest_override(trap_rel);
        {
            crumblt::Registry trap_reg;
            crumblt::WorldSnapshot::create_default().apply_to(trap_reg);
            attach_room_script(trap_reg, trap_path);
            PlaySession trap_session;
            start_play_mode(trap_session, trap_reg);
            pump_play(trap_session, trap_reg, 55);
            OwnedStats st = owned_stats(trap_reg, trap_key);
            trap_persist_ok = st.count == 1 && st.tagged && trap_session.script_errors.load() > 0;
            stop_play_mode(trap_session, &trap_reg);
        }
        std::cout << "[Studio] Script-owned trap hygiene: default_despawn="
                  << (trap_despawn_ok ? "ok" : "FAIL")
                  << ", persist_orphan_tagged=" << (trap_persist_ok ? "ok" : "FAIL") << ".\n";

        std::cout << "[Studio] Streamlined ownership checks: owner_tag=" << (own_ok ? "ok" : "FAIL")
                  << ", cross_script_denied=" << (cross_denied ? "ok" : "FAIL")
                  << ", own_transform=" << (own_move_ok ? "ok" : "FAIL") << ".\n";

        // Restore manifest + remove temp scripts.
        if (had_manifest) {
            std::string werr;
            if (!crumblt::io::atomic_write_file(manifest_file, original_manifest, &werr)) {
                std::cerr << "[Studio] ERROR: failed to restore script_manifest.json: " << werr
                          << " (original preserved in " << manifest_backup_file << ")\n";
            } else {
                fs::remove(manifest_backup_file, ec);
            }
        } else {
            fs::remove(manifest_file, ec);
            fs::remove(manifest_backup_file, ec);
        }
        fs::remove(lifecycle_path, ec);
        fs::remove(trap_path, ec);
        fs::remove(setter_path, ec);
        if (created_dir) {
            fs::remove_all(scripts_dir, ec);
        }
    }

    // Regression: room entities with versioned IDs (including one occupying
    // avatar index 888) must round-trip without duplication and must not
    // collide with the chosen avatar entity ID.
    {
        crumblt::WorldSnapshot collision_snap = crumblt::WorldSnapshot::create_default();
        crumblt::EntitySnapshot collided;
        collided.id = (3u << 20) | 888u;
        collided.has_name = true;
        collided.name = crumblt::ecs::Name("Collision Prop");
        collided.has_transform = true;
        collided.transform = crumblt::ecs::Transform(crumblt::math::Vec3(0.0f, 0.5f, 0.0f));
        collision_snap.entities.push_back(collided);

        const uint32_t chosen = choose_avatar_entity_id(collision_snap);
        crumblt::Registry collision_reg;
        collision_snap.apply_to(collision_reg);
        collision_snap.apply_to(collision_reg);
        const bool stable =
            collision_reg.storage<crumblt::ecs::Transform>().size() == 2 &&
            collision_reg.valid(static_cast<entt::entity>(collided.id));
        const bool no_collision = chosen == 889u;
        std::cout << "[Studio] Versioned entity ID collision guard: IDs="
                  << (stable ? "ok" : "FAIL")
                  << ", avatar-id=" << (no_collision ? "ok" : "FAIL") << ".\n";
    }

    // Verify entity authoring operations: add -> rename -> duplicate -> delete.
    {
        const size_t before = registry.storage<crumblt::ecs::Transform>().size();
        entt::entity added = create_named_entity(registry, next_entity_name(registry),
                                                 crumblt::math::Vec3{3.0f, 0.5f, 3.0f});
        rename_entity(registry, added, "Smoke Test Entity");
        const bool renamed_ok =
            registry.try_get<crumblt::ecs::Name>(added) != nullptr &&
            registry.try_get<crumblt::ecs::Name>(added)->value == "Smoke Test Entity";

        entt::entity copy = duplicate_entity(registry, added);
        const bool duplicate_ok =
            copy != entt::null && registry.valid(copy) &&
            registry.try_get<crumblt::ecs::Transform>(copy) != nullptr &&
            registry.try_get<crumblt::ecs::Name>(copy) != nullptr;

        delete_entity(registry, added);
        delete_entity(registry, copy);
        const size_t after = registry.storage<crumblt::ecs::Transform>().size();
        std::cout << "[Studio] Entity ops: add/rename=" << (renamed_ok ? "ok" : "FAIL")
                  << ", duplicate=" << (duplicate_ok ? "ok" : "FAIL")
                  << ", delete=" << (after == before ? "ok" : "FAIL")
                  << " (" << before << " -> " << after << " entities).\n";
    }

    // Verify creator-facing names survive snapshot serialization.
    {
        crumblt::WorldSnapshot captured = crumblt::WorldSnapshot::capture(registry, 0, "NameRoundTrip");
        crumblt::WorldSnapshot reparsed;
        bool name_roundtrip = false;
        if (crumblt::WorldSnapshot::from_json(captured.to_json(), reparsed)) {
            for (const auto& e : reparsed.entities) {
                if (e.has_name && e.name.value == "Baseplate") {
                    name_roundtrip = true;
                    break;
                }
            }
        }
        std::cout << "[Studio] Entity name snapshot round-trip: "
                  << (name_roundtrip ? "ok" : "FAIL") << ".\n";
    }

    // Verify gizmo matrix composition/decomposition and Euler angle editing.
    {
        const crumblt::math::Vec3 position(1.5f, -2.25f, 3.75f);
        const crumblt::math::Vec3 euler(30.0f, 45.0f, -60.0f);
        const crumblt::math::Quat rotation = euler_deg_to_quat(euler);
        const crumblt::math::Vec3 scale(1.5f, 2.0f, 0.5f);

        const Mat4 matrix = mat4_from_trs(position, rotation, scale);
        crumblt::math::Vec3 out_position, out_scale;
        crumblt::math::Quat out_rotation;
        mat4_to_trs(matrix, out_position, out_rotation, out_scale);
        const Mat4 rebuilt = mat4_from_trs(out_position, out_rotation, out_scale);

        float matrix_error = 0.0f;
        for (int i = 0; i < 16; ++i) {
            matrix_error = std::max(matrix_error, std::fabs(matrix.m[i] - rebuilt.m[i]));
        }
        const crumblt::math::Vec3 euler_back = quat_to_euler_deg(rotation);
        const float euler_error = std::max({
            std::fabs(euler.x - euler_back.x),
            std::fabs(euler.y - euler_back.y),
            std::fabs(euler.z - euler_back.z)
        });
        const bool matrix_ok = matrix_error < 1e-3f &&
            (out_position - position).length() < 1e-3f &&
            (out_scale - scale).length() < 1e-3f;
        const bool euler_ok = euler_error < 1e-2f;
        std::cout << "[Studio] Gizmo matrix/Euler round-trip: matrix="
                  << (matrix_ok ? "ok" : "FAIL")
                  << ", euler=" << (euler_ok ? "ok" : "FAIL") << ".\n";
    }

    // Verify viewport mouse picking selects the entity under the cursor.
    {
        crumblt::Registry pick_reg;
        crumblt::WorldSnapshot::create_default().apply_to(pick_reg);

        Camera pick_camera;
        pick_camera.pos = crumblt::math::Vec3(0.0f, 10.0f, 5.0f);
        pick_camera.target = crumblt::math::Vec3(0.0f, 0.0f, 0.0f);
        ViewportRect pick_viewport;
        pick_viewport.x = 0.0f;
        pick_viewport.y = 0.0f;
        pick_viewport.width = 800.0f;
        pick_viewport.height = 600.0f;
        pick_viewport.valid = true;

        AssetCache pick_cache;
        const entt::entity hit = pick_entity_under_mouse(
            pick_reg, pick_cache, pick_camera, pick_viewport, ImVec2(400.0f, 300.0f));
        const auto* hit_name = (hit != entt::null)
            ? pick_reg.try_get<crumblt::ecs::Name>(hit)
            : nullptr;
        const bool hit_ok = hit_name && hit_name->value == "Baseplate";

        Camera empty_camera;
        empty_camera.pos = crumblt::math::Vec3(60.0f, 10.0f, 5.0f);
        empty_camera.target = crumblt::math::Vec3(60.0f, 0.0f, 0.0f);
        const entt::entity miss = pick_entity_under_mouse(
            pick_reg, pick_cache, empty_camera, pick_viewport, ImVec2(400.0f, 300.0f));

        // Rotated / scaled entities remain pickable through their oriented bounds.
        entt::entity rotated = create_named_entity(pick_reg, "Rotated Target",
            crumblt::math::Vec3(-8.0f, 1.0f, 0.0f));
        auto& rotated_tf = pick_reg.get<crumblt::ecs::Transform>(rotated);
        rotated_tf.rotation = euler_deg_to_quat(crumblt::math::Vec3(0.0f, 45.0f, 0.0f));
        rotated_tf.scale = crumblt::math::Vec3(2.0f, 1.0f, 1.0f);
        Camera rotated_camera;
        rotated_camera.pos = crumblt::math::Vec3(-8.0f, 1.0f, 8.0f);
        rotated_camera.target = crumblt::math::Vec3(-8.0f, 1.0f, 0.0f);
        const entt::entity rotated_hit = pick_entity_under_mouse(
            pick_reg, pick_cache, rotated_camera, pick_viewport, ImVec2(400.0f, 300.0f));
        const bool rotated_ok = rotated_hit == rotated;

        std::cout << "[Studio] Viewport mouse picking: hit=" << (hit_ok ? "ok" : "FAIL")
                  << ", miss=" << (miss == entt::null ? "ok" : "FAIL")
                  << ", oriented=" << (rotated_ok ? "ok" : "FAIL") << ".\n";
    }

    // Verify free-look rotates in place around the camera position.
    {
        Camera look_camera;
        look_camera.pos = crumblt::math::Vec3(1.0f, 2.0f, 3.0f);
        look_camera.target = look_camera.pos + crumblt::math::Vec3(0.0f, 0.0f, -10.0f);
        const crumblt::math::Vec3 pos_before = look_camera.pos;
        camera_free_look(look_camera, 100.0f, 0.0f);
        const crumblt::math::Vec3 look = (look_camera.target - look_camera.pos).normalized();
        const bool fixed_ok = (look_camera.pos - pos_before).length() < 1e-5f;
        const bool right_ok = look.x > 0.4f && look.z < -0.8f;
        const bool dist_ok = std::fabs((look_camera.target - look_camera.pos).length() - 10.0f) < 1e-3f;

        Camera pitch_camera;
        pitch_camera.pos = crumblt::math::Vec3(0.0f, 0.0f, 0.0f);
        pitch_camera.target = crumblt::math::Vec3(0.0f, 0.0f, -10.0f);
        camera_free_look(pitch_camera, 0.0f, -100.0f);
        const bool up_ok = ((pitch_camera.target - pitch_camera.pos).normalized()).y > 0.4f;
        std::cout << "[Studio] Free-look camera: fixed=" << (fixed_ok ? "ok" : "FAIL")
                  << ", right=" << (right_ok ? "ok" : "FAIL")
                  << ", distance=" << (dist_ok ? "ok" : "FAIL")
                  << ", up=" << (up_ok ? "ok" : "FAIL") << ".\n";
    }

    // Verify full five-component data survives save/load (inspector edits persist).
    {
        crumblt::WorldSnapshot snap;
        snap.room_name = "InspectorRoundTrip";
        crumblt::EntitySnapshot entity;
        entity.id = 42;
        entity.has_name = true;
        entity.name = crumblt::ecs::Name("Edited Entity");
        entity.has_transform = true;
        entity.transform = crumblt::ecs::Transform(
            crumblt::math::Vec3(1.0f, 2.0f, 3.0f),
            euler_deg_to_quat(crumblt::math::Vec3(10.0f, 20.0f, 30.0f)),
            crumblt::math::Vec3(1.0f, 1.0f, 1.0f));
        entity.has_mesh = true;
        entity.mesh = crumblt::ecs::Mesh("models/Custom \"Prop\".obj", "materials/custom.mat");
        entity.mesh.is_visible = false;
        entity.mesh.cast_shadows = false;
        entity.has_collider = true;
        entity.collider = crumblt::ecs::BoxCollider(
            crumblt::math::Vec3(0.0f, 0.25f, 0.0f), crumblt::math::Vec3(0.75f, 0.5f, 0.75f), true);
        entity.has_avatar = true;
        entity.avatar = crumblt::ecs::Avatar("user-7", "Creator", 7);
        entity.avatar.eye_height = 1.8f;
        entity.avatar.is_grounded = false;
        entity.has_script = true;
        entity.script = crumblt::ecs::Script("scripts/test.wat", 12345ULL);
        entity.script.script_source = "(module\n  (func \"hi\"))";
        entity.script.is_active = false;
        entity.script.tick_interval = 3;
        entity.has_space = true;
        entity.space = crumblt::ecs::Space("space_custom", "Custom Zone");
        entity.space.gravity = crumblt::math::Vec3(0.0f, -3.5f, 0.0f);
        entity.space.bounds_min = crumblt::math::Vec3(-5.0f, -1.0f, -5.0f);
        entity.space.bounds_max = crumblt::math::Vec3(5.0f, 9.0f, 5.0f);
        entity.space.max_occupants = 12;
        snap.entities.push_back(entity);

        crumblt::WorldSnapshot parsed;
        const bool parsed_ok = crumblt::WorldSnapshot::from_json(snap.to_json(), parsed) &&
                               parsed.entities.size() == 1;
        bool components_ok = false;
        if (parsed_ok) {
            const auto& e = parsed.entities[0];
            components_ok =
                e.has_name && e.name.value == "Edited Entity" &&
                e.has_mesh && e.mesh.mesh_asset == "models/Custom \"Prop\".obj" &&
                e.mesh.material_id == "materials/custom.mat" &&
                !e.mesh.is_visible && !e.mesh.cast_shadows &&
                e.has_collider && e.collider.is_static &&
                std::fabs(e.collider.center.y - 0.25f) < 1e-4f &&
                std::fabs(e.collider.half_extents.x - 0.75f) < 1e-4f &&
                std::fabs(e.collider.half_extents.z - 0.75f) < 1e-4f &&
                e.has_avatar && e.avatar.user_id == "user-7" && e.avatar.username == "Creator" &&
                e.avatar.peer_id == 7 && std::fabs(e.avatar.eye_height - 1.8f) < 1e-4f &&
                !e.avatar.is_grounded &&
                e.has_script && e.script.module_path == "scripts/test.wat" &&
                e.script.script_source == "(module\n  (func \"hi\"))" &&
                e.script.fuel_limit == 12345ULL && !e.script.is_active &&
                e.script.tick_interval == 3 && e.script.script_context == "Server" &&
                !e.has_space && parsed.room_settings.space_id == "space_custom" &&
                parsed.room_settings.name == "Custom Zone" &&
                std::fabs(parsed.room_settings.gravity.y + 3.5f) < 1e-4f &&
                std::fabs(parsed.room_settings.bounds_min.x + 5.0f) < 1e-4f &&
                std::fabs(parsed.room_settings.bounds_max.y - 9.0f) < 1e-4f &&
                parsed.room_settings.max_occupants == 12;
        }
        std::cout << "[Studio] Five-component snapshot round-trip: "
                  << (components_ok ? "ok" : "FAIL") << ".\n";
    }

    // Verify glTF + PNG asset import, placement, picking, and persistence.
    {
        namespace fs = std::filesystem;
        const fs::path temp_root = fs::temp_directory_path() / "crumblt_studio_assets_smoke";
        std::error_code ec;
        fs::remove_all(temp_root, ec);
        fs::create_directories(temp_root / "src", ec);
        fs::create_directories(temp_root / "dst", ec);

        // 1x1 red RGBA PNG fixture.
        static const unsigned char kPng[] = {
            0x89,0x50,0x4e,0x47,0x0d,0x0a,0x1a,0x0a,0x00,0x00,0x00,0x0d,0x49,0x48,0x44,0x52,
            0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x01,0x08,0x06,0x00,0x00,0x00,0x1f,0x15,0xc4,
            0x89,0x00,0x00,0x00,0x0d,0x49,0x44,0x41,0x54,0x78,0x9c,0x63,0xf8,0xcf,0xc0,0xf0,
            0x1f,0x00,0x05,0x00,0x01,0xff,0x89,0x99,0x3d,0x1d,0x00,0x00,0x00,0x00,0x49,0x45,
            0x4e,0x44,0xae,0x42,0x60,0x82
        };
        {
            std::ofstream f(temp_root / "src" / "fixture.png", std::ios::binary);
            f.write(reinterpret_cast<const char*>(kPng), sizeof(kPng));
        }

        // Interleaved quad: 4 vertices (pos, normal, uv) + 6 uint16 indices.
        const float vertex_data[] = {
            -1.0f, -0.5f, -1.0f,  0.0f, 1.0f, 0.0f,  0.0f, 1.0f,
             1.0f, -0.5f, -1.0f,  0.0f, 1.0f, 0.0f,  1.0f, 1.0f,
             1.0f, -0.5f,  1.0f,  0.0f, 1.0f, 0.0f,  1.0f, 0.0f,
            -1.0f, -0.5f,  1.0f,  0.0f, 1.0f, 0.0f,  0.0f, 0.0f
        };
        const uint16_t index_data[] = {0, 1, 2, 0, 2, 3};
        {
            std::ofstream f(temp_root / "src" / "fixture.bin", std::ios::binary);
            f.write(reinterpret_cast<const char*>(vertex_data), sizeof(vertex_data));
            f.write(reinterpret_cast<const char*>(index_data), sizeof(index_data));
        }
        const std::string gltf_json = R"JSON({
          "asset": {"version": "2.0"},
          "scene": 0,
          "scenes": [{"nodes": [0]}],
          "nodes": [{"mesh": 0, "name": "QuadNode"}],
          "meshes": [{"name": "Quad", "primitives": [{"attributes": {"POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2}, "indices": 3, "material": 0}]}],
          "materials": [{"name": "Mat", "pbrMetallicRoughness": {"baseColorFactor": [1, 1, 1, 1], "baseColorTexture": {"index": 0}}}],
          "textures": [{"source": 0}],
          "images": [{"uri": "fixture.png"}],
          "buffers": [{"uri": "fixture.bin", "byteLength": 140}],
          "bufferViews": [
            {"buffer": 0, "byteOffset": 0, "byteLength": 128, "byteStride": 32},
            {"buffer": 0, "byteOffset": 128, "byteLength": 12}
          ],
          "accessors": [
            {"bufferView": 0, "byteOffset": 0, "componentType": 5126, "count": 4, "type": "VEC3"},
            {"bufferView": 0, "byteOffset": 12, "componentType": 5126, "count": 4, "type": "VEC3"},
            {"bufferView": 0, "byteOffset": 24, "componentType": 5126, "count": 4, "type": "VEC2"},
            {"bufferView": 1, "byteOffset": 0, "componentType": 5123, "count": 6, "type": "SCALAR"}
          ]
        })JSON";
        {
            std::ofstream f(temp_root / "src" / "fixture.gltf");
            f << gltf_json;
        }

        // GLB single-triangle fixture (embedded BIN chunk).
        {
            const std::string glb_json =
                R"JSON({"asset":{"version":"2.0"},"buffers":[{"byteLength":36}],"bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":36}],"accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3"}],"meshes":[{"primitives":[{"attributes":{"POSITION":0}}]}],"nodes":[{"mesh":0}],"scenes":[{"nodes":[0]}],"scene":0})JSON";
            std::vector<unsigned char> json_chunk(glb_json.begin(), glb_json.end());
            while (json_chunk.size() % 4 != 0) json_chunk.push_back(' ');
            const float tri[] = {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
            std::vector<unsigned char> bin_chunk(sizeof(tri));
            std::memcpy(bin_chunk.data(), tri, sizeof(tri));
            while (bin_chunk.size() % 4 != 0) bin_chunk.push_back(0);
            const uint32_t total = static_cast<uint32_t>(12 + 8 + json_chunk.size() + 8 + bin_chunk.size());
            const uint32_t version = 2;
            const uint32_t json_len = static_cast<uint32_t>(json_chunk.size());
            const uint32_t json_type = 0x4E4F534A;
            const uint32_t bin_len = static_cast<uint32_t>(bin_chunk.size());
            const uint32_t bin_type = 0x004E4942;
            std::ofstream f(temp_root / "src" / "triangle.glb", std::ios::binary);
            f.write("glTF", 4);
            f.write(reinterpret_cast<const char*>(&version), 4);
            f.write(reinterpret_cast<const char*>(&total), 4);
            f.write(reinterpret_cast<const char*>(&json_len), 4);
            f.write(reinterpret_cast<const char*>(&json_type), 4);
            f.write(reinterpret_cast<const char*>(json_chunk.data()), static_cast<std::streamsize>(json_chunk.size()));
            f.write(reinterpret_cast<const char*>(&bin_len), 4);
            f.write(reinterpret_cast<const char*>(&bin_type), 4);
            f.write(reinterpret_cast<const char*>(bin_chunk.data()), static_cast<std::streamsize>(bin_chunk.size()));
        }

        const fs::path assets_root = temp_root / "dst";
        std::string model_asset, texture_asset, error;
        const bool model_imported = crumblt::assets::import_model_to_assets(
            (temp_root / "src" / "fixture.gltf").generic_string(), assets_root.generic_string(),
            model_asset, error);
        const bool deps_copied =
            fs::exists(assets_root / "models" / "fixture" / "fixture.gltf") &&
            fs::exists(assets_root / "models" / "fixture" / "fixture.bin") &&
            fs::exists(assets_root / "models" / "fixture" / "fixture.png");
        crumblt::assets::ModelData loaded_model;
        const bool model_loaded = model_imported &&
            crumblt::assets::load_gltf(model_asset, loaded_model, error);
        const bool model_ok = model_loaded &&
            loaded_model.triangle_count() == 2 && loaded_model.vertex_count() == 4 &&
            loaded_model.textures.size() == 1 && loaded_model.textures[0].width == 1 &&
            loaded_model.textures[0].height == 1 &&
            loaded_model.materials.size() == 1 && loaded_model.materials[0].texture_index == 0 &&
            std::fabs(loaded_model.bounds_min.y + 0.5f) < 1e-4f &&
            std::fabs(loaded_model.bounds_max.x - 1.0f) < 1e-4f &&
            std::fabs(loaded_model.meshes[0].vertices[0].u - 0.0f) < 1e-4f &&
            std::fabs(loaded_model.meshes[0].vertices[0].v - 1.0f) < 1e-4f &&
            std::fabs(loaded_model.meshes[0].vertices[2].u - 1.0f) < 1e-4f &&
            std::fabs(loaded_model.meshes[0].vertices[2].v - 0.0f) < 1e-4f &&
            std::fabs(loaded_model.meshes[0].vertices[0].normal.y - 1.0f) < 1e-4f &&
            std::fabs(loaded_model.meshes[0].vertices[0].normal.z) < 1e-4f;

        std::string glb_asset;
        const bool glb_imported = crumblt::assets::import_model_to_assets(
            (temp_root / "src" / "triangle.glb").generic_string(), assets_root.generic_string(),
            glb_asset, error);
        crumblt::assets::ModelData glb_model;
        const bool glb_ok = glb_imported &&
            crumblt::assets::load_gltf(glb_asset, glb_model, error) &&
            glb_model.triangle_count() == 1 && glb_model.vertex_count() == 3;

        // Mirrored + non-uniformly scaled node: normals must follow the
        // inverse-transpose and stay outward even with negative determinant.
        {
            const float p = 0.70710678f;
            const float geom[] = {
                0.0f, 0.0f, 0.0f,
                1.0f, 0.0f, 0.0f,
                0.0f, 1.0f, 0.0f
            };
            const float normals[] = {
                p, p, 0.0f,
                p, p, 0.0f,
                p, p, 0.0f
            };
            const uint16_t nidx[] = {0, 1, 2};
            {
                std::ofstream f(temp_root / "src" / "normals.bin", std::ios::binary);
                f.write(reinterpret_cast<const char*>(geom), sizeof(geom));
                f.write(reinterpret_cast<const char*>(normals), sizeof(normals));
                f.write(reinterpret_cast<const char*>(nidx), sizeof(nidx));
            }
            const std::string normals_json = R"JSON({
              "asset": {"version": "2.0"},
              "scene": 0,
              "scenes": [{"nodes": [0]}],
              "nodes": [{"mesh": 0, "matrix": [-2,0,0,0, 0,3,0,0, 0,0,1,0, 0,0,0,1]}],
              "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "NORMAL": 1}, "indices": 2}]}],
              "buffers": [{"uri": "normals.bin", "byteLength": 78}],
              "bufferViews": [
                {"buffer": 0, "byteOffset": 0, "byteLength": 36},
                {"buffer": 0, "byteOffset": 36, "byteLength": 36},
                {"buffer": 0, "byteOffset": 72, "byteLength": 6}
              ],
              "accessors": [
                {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3"},
                {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3"},
                {"bufferView": 2, "componentType": 5123, "count": 3, "type": "SCALAR"}
              ]
            })JSON";
            {
                std::ofstream f(temp_root / "src" / "normals.gltf");
                f << normals_json;
            }
            crumblt::assets::ModelData normals_model;
            const bool normals_loaded = crumblt::assets::load_gltf(
                (temp_root / "src" / "normals.gltf").generic_string(), normals_model, error);
            const bool normals_ok = normals_loaded &&
                normals_model.meshes.size() == 1 &&
                normals_model.meshes[0].vertices.size() == 3 &&
                std::fabs(normals_model.meshes[0].vertices[1].position.x + 2.0f) < 1e-4f &&
                std::fabs(normals_model.meshes[0].vertices[2].position.y - 3.0f) < 1e-4f &&
                std::fabs(normals_model.meshes[0].vertices[0].normal.x + 0.8320503f) < 1e-3f &&
                std::fabs(normals_model.meshes[0].vertices[0].normal.y - 0.5547002f) < 1e-3f &&
                std::fabs(normals_model.meshes[0].vertices[0].normal.z) < 1e-3f;
            std::cout << "[Studio] glTF mirrored normal transform: "
                      << (normals_ok ? "ok" : "FAIL") << ".\n";
        }

        const bool texture_imported = crumblt::assets::import_texture_to_assets(
            (temp_root / "src" / "fixture.png").generic_string(), assets_root.generic_string(),
            texture_asset, error);
        crumblt::assets::TextureData texture;
        const bool texture_loaded = texture_imported &&
            crumblt::assets::load_texture(texture_asset, texture, error);
        const bool texture_ok = texture_loaded && texture.width == 1 && texture.height == 1 &&
            texture.rgba.size() == 4 && texture.rgba[0] == 255 && texture.rgba[1] == 0;

        std::cout << "[Studio] Asset import (glTF/GLB/PNG): gltf="
                  << (model_ok ? "ok" : "FAIL")
                  << ", deps=" << (deps_copied ? "ok" : "FAIL")
                  << ", glb=" << (glb_ok ? "ok" : "FAIL")
                  << ", png=" << (texture_ok ? "ok" : "FAIL")
                  << (error.empty() ? "" : (" (" + error + ")")) << ".\n";

        // Placement rests the model on the ground and persists asset paths.
        crumblt::Registry model_reg;
        AssetCache model_cache;
        ProjectState model_project;
        entt::entity model_selected = entt::null;
        const entt::entity placed = place_model_entity(
            model_reg, model_cache, model_asset, crumblt::math::Vec3(3.0f, 0.0f, -2.0f),
            model_project, model_selected);
        bool placement_ok = placed != entt::null && model_selected == placed &&
            model_reg.valid(placed) && model_project.dirty;
        if (placement_ok) {
            const auto& tf = model_reg.get<crumblt::ecs::Transform>(placed);
            const auto* mesh = model_reg.try_get<crumblt::ecs::Mesh>(placed);
            const auto* name = model_reg.try_get<crumblt::ecs::Name>(placed);
            placement_ok = mesh && mesh->mesh_asset == model_asset && name && name->value == "fixture" &&
                std::fabs(tf.position.x - 3.0f) < 1e-4f &&
                std::fabs(tf.position.y - 0.5f) < 1e-4f &&
                std::fabs(tf.position.z + 2.0f) < 1e-4f;
            if (placement_ok) {
                model_reg.get<crumblt::ecs::Mesh>(placed).material_id = texture_asset;
            }
        }

        crumblt::WorldSnapshot model_snap = crumblt::WorldSnapshot::capture(model_reg, 0, "AssetSmoke");
        crumblt::WorldSnapshot model_reparsed;
        bool snapshot_ok = false;
        if (placed != entt::null && crumblt::WorldSnapshot::from_json(model_snap.to_json(), model_reparsed) &&
            model_reparsed.entities.size() == 1) {
            const auto& e = model_reparsed.entities[0];
            snapshot_ok = e.has_mesh && e.mesh.mesh_asset == model_asset &&
                e.mesh.material_id == texture_asset;
        }

        // Picking uses the imported model's real bounds instead of a unit cube.
        AssetCache pick_model_cache;
        const entt::entity origin_model = place_model_entity(
            model_reg, pick_model_cache, model_asset, crumblt::math::Vec3(0.0f, 0.0f, 0.0f),
            model_project, model_selected);
        ViewportRect model_viewport;
        model_viewport.width = 800.0f;
        model_viewport.height = 600.0f;
        model_viewport.valid = true;
        Camera model_camera;
        model_camera.pos = crumblt::math::Vec3(0.0f, 6.0f, 0.01f);
        model_camera.target = crumblt::math::Vec3(0.0f, 0.0f, 0.0f);
        const entt::entity model_hit = pick_entity_under_mouse(
            model_reg, pick_model_cache, model_camera, model_viewport, ImVec2(400.0f, 300.0f));
        bool pick_ok = origin_model != entt::null && model_hit == origin_model;
        Camera miss_camera;
        miss_camera.pos = crumblt::math::Vec3(8.0f, 6.0f, 0.01f);
        miss_camera.target = crumblt::math::Vec3(8.0f, 0.0f, 0.0f);
        const entt::entity model_miss = pick_entity_under_mouse(
            model_reg, pick_model_cache, miss_camera, model_viewport, ImVec2(400.0f, 300.0f));
        pick_ok = pick_ok && model_miss == entt::null;

        std::cout << "[Studio] Asset placement/picking: place=" << (placement_ok ? "ok" : "FAIL")
                  << ", snapshot=" << (snapshot_ok ? "ok" : "FAIL")
                  << ", pick=" << (pick_ok ? "ok" : "FAIL") << ".\n";

        fs::remove_all(temp_root, ec);
    }

    // Verify project save/load round-trip (including restoring deleted entities).
    {
        ProjectState save_project_state;
        std::string error;
        const std::filesystem::path tmp_path =
            std::filesystem::temp_directory_path() / "crumblt_studio_project_smoke.json";
        const bool saved = save_project_to_file(save_project_state, registry, tmp_path.string(), error);

        // Remove the Baseplate entity so the load has to restore it.
        entt::entity baseplate_entity = entt::null;
        auto name_view = registry.view<const crumblt::ecs::Name>();
        for (auto [entity, name] : name_view.each()) {
            if (name.value == "Baseplate") {
                baseplate_entity = entity;
                break;
            }
        }
        if (baseplate_entity != entt::null) delete_entity(registry, baseplate_entity);
        const bool removed = (registry.storage<crumblt::ecs::Transform>().size() == 0);

        const bool loaded = load_project_from_file(save_project_state, registry, selected_entity,
                                                   tmp_path.string(), error);
        bool restored = (registry.storage<crumblt::ecs::Transform>().size() == 1);
        if (restored) {
            restored = false;
            auto check_view = registry.view<const crumblt::ecs::Name>();
            for (auto [entity, name] : check_view.each()) {
                (void)entity;
                if (name.value == "Baseplate") {
                    restored = true;
                    break;
                }
            }
        }
        std::error_code ec;
        std::filesystem::remove(tmp_path, ec);

        std::cout << "[Studio] Project save/load: save=" << (saved ? "ok" : "FAIL")
                  << ", mutate=" << (removed ? "ok" : "FAIL")
                  << ", load/restore=" << (loaded && restored ? "ok" : "FAIL")
                  << (error.empty() ? "" : (" (" + error + ")")) << ".\n";
    }

    // Verify slice 3.5 placement round-trip: parent_id + service survive
    // save/load; flat v1 JSON loads into World; invalid service move rejected.
    {
        crumblt::Registry tree_reg;
        crumblt::WorldSnapshot::create_default().apply_to(tree_reg);
        entt::entity root_ent = entt::null;
        for (auto [entity, name] : tree_reg.view<const crumblt::ecs::Name>().each()) {
            if (name.value == "Baseplate") { root_ent = entity; break; }
        }
        bool tree_ok = root_ent != entt::null;
        entt::entity child_ent = entt::null;
        entt::entity script_ent = entt::null;
        std::string placement_err;
        if (tree_ok) {
            child_ent = crumblt::studio_scene::create_named_entity(tree_reg, "ChildProp", crumblt::math::Vec3{1.0f, 0.5f, 1.0f});
            tree_ok = crumblt::studio_scene::set_entity_parent(tree_reg, child_ent,
                static_cast<uint32_t>(root_ent), placement_err);
            script_ent = tree_reg.create();
            tree_reg.emplace<crumblt::ecs::Name>(script_ent, std::string("ServerScript_0"));
            crumblt::ecs::Script sc;
            sc.module_path = "scripts/demo_ugc.wat";
            sc.is_active = true;
            tree_reg.emplace<crumblt::ecs::Script>(script_ent, sc);
            // Twin Luau entity: Play Mode must load it through the Luau
            // sandbox beside the WASM one (next Luau slice).
            {
                const entt::entity luau_ent = tree_reg.create();
                tree_reg.emplace<crumblt::ecs::Name>(luau_ent, std::string("LuauScript_0"));
                crumblt::ecs::Script lsc;
                lsc.module_path = "scripts/demo_ugc.luau";
                lsc.runtime = "luau";
                lsc.script_source =
                    "function init() end\n"
                    "function on_tick(dt) print('play twin tick') local n = env.get_users() end\n";
                lsc.is_active = true;
                tree_reg.emplace<crumblt::ecs::Script>(luau_ent, lsc);
                crumblt::ecs::Placement lpl;
                lpl.service = "ServerScriptStorage";
                tree_reg.emplace<crumblt::ecs::Placement>(luau_ent, lpl);
            }
            crumblt::ecs::Placement spl;
            spl.service = "ServerScriptStorage";
            tree_reg.emplace<crumblt::ecs::Placement>(script_ent, spl);
        }
        // Play Mode from this registry must load the inline Luau twin
        // through the Luau sandbox and relay its print() into the
        // Developer Console queue consumed by render().
        {
            PlaySession luau_session;
            start_play_mode(luau_session, tree_reg);
            bool relay_ok = false;
            for (int attempt = 0; attempt < 30 && !relay_ok; ++attempt) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                std::vector<std::pair<std::string, crumblt::luau::LuauSandbox::OutputLine>> queued;
                {
                    std::lock_guard<std::mutex> lock(luau_session.luau_output_mutex);
                    queued = std::move(luau_session.luau_output_queue);
                    luau_session.luau_output_queue.clear();
                }
                for (const auto& [label, line] : queued) {
                    if (line.text == "play twin tick") relay_ok = true;
                }
            }
            const uint32_t luau_errors = luau_session.script_errors.load();
            stop_play_mode(luau_session, &tree_reg);
            std::cout << "[Studio] Play Mode Luau inline: errors=" << luau_errors
                      << ", console_relay=" << (relay_ok ? "ok" : "FAIL")
                      << " (want 0; load line carries runtime=luau).\n";
        }
        // Open placement: Workspace leaf may move to ServerVault and back.
        if (tree_ok) {
            std::string err;
            const bool moved = crumblt::studio_scene::set_entity_service(tree_reg, child_ent, "ServerStorage", err);
            tree_ok = moved;
            if (tree_ok) tree_ok = crumblt::studio_scene::set_entity_service(tree_reg, child_ent, "Workspace", err);
            // set_entity_service clears parent on move; re-parent under Baseplate for round-trip.
            if (tree_ok) tree_ok = crumblt::studio_scene::set_entity_parent(tree_reg, child_ent, static_cast<uint32_t>(root_ent), err);
            placement_err = err;
        }
        // Save/load round-trip through JSON file.
        ProjectState tree_project;
        const std::filesystem::path tree_tmp =
            std::filesystem::temp_directory_path() / "crumblt_studio_tree_smoke.json";
        std::string tree_error;
        const bool tree_saved = tree_ok &&
            crumblt::studio_project::save_project_to_file(tree_project, tree_reg, tree_tmp.string(), tree_error);
        crumblt::Registry tree_loaded;
        entt::entity tree_selected = entt::null;
        const bool tree_loaded_ok = tree_saved &&
            crumblt::studio_project::load_project_from_file(tree_project, tree_loaded, tree_selected, tree_tmp.string(), tree_error);
        bool roundtrip_ok = false;
        if (tree_loaded_ok) {
            bool saw_child = false, saw_script = false;
            for (auto [entity, pl] : tree_loaded.view<const crumblt::ecs::Placement>().each()) {
                const auto* nm = tree_loaded.try_get<crumblt::ecs::Name>(entity);
                const std::string enm = nm ? nm->value : std::string{};
                if (enm == "ChildProp") {
                    saw_child = pl.has_parent && pl.parent_id == static_cast<uint32_t>(root_ent) &&
                        crumblt::ecs::canonical_service_name(pl.service) == "Workspace";
                }
                if (enm == "ServerScript_0") {
                    saw_script = crumblt::ecs::canonical_service_name(pl.service) == "ServerScriptStorage" &&
                        tree_loaded.try_get<crumblt::ecs::Script>(entity) != nullptr &&
                        tree_loaded.try_get<crumblt::ecs::Transform>(entity) == nullptr;
                }
            }
            roundtrip_ok = saw_child && saw_script;
        }
        // Flat v1 JSON -> World default.
        bool flat_ok = false;
        {
            const std::string flat = "{\"type\":\"snapshot\",\"tick\":0,\"room_name\":\"Flat\",\"entities\":[{\"id\":0,\"entity_name\":\"Only\",\"transform\":{\"position\":[0,0,0],\"rotation\":[0,0,0,1],\"scale\":[1,1,1]}}]}";
            crumblt::WorldSnapshot flat_snap;
            if (crumblt::WorldSnapshot::from_json(flat, flat_snap) && flat_snap.entities.size() == 1) {
                flat_ok = flat_snap.schema_version == 1 &&
                    flat_snap.entities[0].service == "Workspace" && !flat_snap.entities[0].has_parent;
            }
        }
        std::error_code tec;
        std::filesystem::remove(tree_tmp, tec);
        std::cout << "[Studio] Service tree round-trip: parent=" << (tree_loaded_ok && roundtrip_ok ? "ok" : "FAIL")
                  << ", flat_to_world=" << (flat_ok ? "ok" : "FAIL")
                  << ", cross_service_move=" << (tree_ok ? "ok" : "FAIL")
                  << (tree_error.empty() ? "" : (" (" + tree_error + ")")) << ".\n";
    }

    // Verify Script.context (slice 5 + open placement): contexts may live in any non-Lighting service, wire round-trip
    // carries the context, legacy absent = Server, unknown rejected.
    {
        crumblt::Registry ctx_reg;
        const auto ctx_entity = crumblt::studio_scene::create_named_entity(ctx_reg, "CtxScript", crumblt::math::Vec3{0.0f, 1.0f, 0.0f});
        ctx_reg.emplace<crumblt::ecs::Script>(ctx_entity, crumblt::ecs::Script("scripts/h.wat", 10000ULL));
        ctx_reg.remove<crumblt::ecs::Transform>(ctx_entity); // start storage-style, then move freely (open placement)
        crumblt::ecs::Script* scr = ctx_reg.try_get<crumblt::ecs::Script>(ctx_entity);
        crumblt::ecs::Placement ctx_pl;
        ctx_pl.service = "Workspace";
        const bool client_to_world_ok = scr &&
            (scr->script_context = "Client",
             crumblt::studio_scene::set_entity_service(ctx_reg, ctx_entity, "Workspace", ctx_pl.service));
        const bool client_to_shared_ok = scr &&
            (scr->script_context = "Client",
             crumblt::studio_scene::set_entity_service(ctx_reg, ctx_entity, "ReplicatedStorage", ctx_pl.service));
        const bool server_to_player_ok = scr &&
            (scr->script_context = "Server",
             crumblt::studio_scene::set_entity_service(ctx_reg, ctx_entity, "PlayerStorage[alice]", ctx_pl.service));
        const bool editor_studio_ok = scr &&
            (scr->script_context = "Editor",
             crumblt::studio_scene::set_entity_service(ctx_reg, ctx_entity, "Workspace", ctx_pl.service));
        const bool ctx_ok = client_to_world_ok && client_to_shared_ok && server_to_player_ok && editor_studio_ok;
        std::cout << "[Studio] Script context matrix: " << (ctx_ok ? "ok" : "FAIL") << ".\n";
        if (!ctx_ok) {
            std::cout << "  client_to_world=" << client_to_world_ok << " client_to_shared=" << client_to_shared_ok
                      << " server_to_player=" << server_to_player_ok << " editor_studio=" << editor_studio_ok << "\n";
        }
        // Wire round-trip through snapshot JSON.
        crumblt::ecs::WorldSnapshot wire_snap;
        wire_snap.schema_version = 2; wire_snap.room_name = "CtxWire";
        crumblt::ecs::EntitySnapshot wire_ent; wire_ent.id = 3; wire_ent.has_script = true;
        wire_ent.script.module_path = "scripts/w.wat"; wire_ent.script.script_context = "Replicated";
        wire_ent.service = "ReplicatedStorage"; wire_snap.entities.push_back(wire_ent);
        crumblt::ecs::WorldSnapshot wire_back;
        const bool wire_ok = crumblt::ecs::WorldSnapshot::from_json(wire_snap.to_json(), wire_back) &&
            wire_back.entities.size() == 1 && wire_back.entities[0].script.script_context == "Replicated";
        crumblt::ecs::WorldSnapshot legacy_snap;
        const bool legacy_ok = crumblt::ecs::WorldSnapshot::from_json(
            "{\"type\":\"snapshot\",\"tick\":0,\"room_name\":\"L\",\"entities\":[{\"id\":1,\"script\":{\"module_path\":\"m.wat\"}}]}", legacy_snap) &&
            legacy_snap.entities.size() == 1 && legacy_snap.entities[0].script.script_context == "Server";
        std::cout << "[Studio] Script context wire: surfaced=" << (wire_ok ? "ok" : "FAIL")
                  << ", legacy_absent=" << (legacy_ok ? "ok" : "FAIL") << ".\n";
    }

    // Verify ModuleScripts + Client/Replicated/Editor scripts in Studio Play Mode:
    // the embedded server runs only Server/Replicated scripts; the Play client
    // runtime runs Client/Replicated scripts plus Editor-context scripts
    // (Play Mode only) and resolves require() against replicated ModuleScripts.
    {
        crumblt::Registry ps_reg;
        crumblt::WorldSnapshot::create_default().apply_to(ps_reg);
        // ModuleScript in ServerModules (no auto-run; required as "sm.PlayMath").
        const auto mod_ent = crumblt::studio_scene::create_script_entity(
            ps_reg, "PlayMath", "ServerScriptStorage", "luau", "Server", true);
        {
            auto& ms = ps_reg.get<crumblt::ecs::Script>(mod_ent);
            // Roblox-style module: no return; top-level functions are exports.
            ms.script_source = "function init()\n  print('Hello world')\nend\n"
                               "function offset() return 5.0 end\n";
        }
        // Workspace part the client script reaches through the v2 node model.
        const auto play_box = crumblt::studio_scene::create_named_entity(
            ps_reg, "PlayBox", crumblt::math::Vec3{7.0f, 0.5f, 7.0f});
        ps_reg.emplace<crumblt::ecs::Light>(play_box).intensity = 0.5f;
        // Client script placed in ServerModules too (the case that used to do
        // nothing): Play Mode merges it locally, resolves sm.PlayMath, walks
        // the scene node model (FindFirstChild/component/attribute/require
        // node handle), and spawns/moves a client-owned prop.
        const auto client_ent = crumblt::studio_scene::create_script_entity(
            ps_reg, "PlayClientMove", "ServerScriptStorage", "luau", "Client", false);
        ps_reg.get<crumblt::ecs::Script>(client_ent).script_source =
            "local world = services.World\n"
            "local sm = services.ServerModules\n"
            "local M = require('sm.PlayMath')\n"
            "local prop = 0\n"
            "local touched = false\n"
            "local lamp = nil\n"
            "function init()\n"
            "  M.init()\n"
            "  local byNode = require(sm.PlayMath)\n"
            "  if byNode.offset() ~= M.offset() then error('node require mismatch') end\n"
            "  prop = env.spawn_prop(1, 1.0, 2.0, 3.0)\n"
            "end\n"
            "function on_tick(dt)\n"
            "  if not touched then\n"
            "    local box = world:FindFirstChild('PlayBox')\n"
            "    if box ~= nil and box.Light ~= nil then\n"
            "      box:SetAttribute('PlayTouched', 1)\n"
            "      if box:GetAttribute('PlayTouched') ~= 1 then error('attribute mismatch') end\n"
            "      lamp = world:CreateChild('Light', {Name = 'PlayClientLamp', Position = {x = 2, y = 2, z = 2}, Intensity = 3, Range = 9})\n"
            "      if lamp == nil then error('CreateChild failed') end\n"
            "      lamp.Light.Intensity = 4.0\n"
            "      if math.abs(lamp.Light.Intensity - 4.0) > 1e-4 then error('light write mismatch') end\n"
            "      touched = true\n"
            "    end\n"
            "  end\n"
            "  if lamp ~= nil and lamp:GetFullName() ~= 'World.PlayClientLamp' then error('bad full name') end\n"
            "  if prop ~= 0 then env.set_transform(prop, 1.0 + M.offset(), 2.0, 3.0) end\n"
            "end\n";
        // Editor script: runs only in Studio Play Mode client runtime.
        const auto editor_ent = crumblt::studio_scene::create_script_entity(
            ps_reg, "PlayEditorOnly", "Workspace", "luau", "Editor", false);
        ps_reg.get<crumblt::ecs::Script>(editor_ent).script_source =
            "function init() env.spawn_prop(1, 9.0, 9.0, 9.0) end\n";
        // Replicated script in Shared: runs on both the embedded server and the
        // Play client; the server script calls its exported Marker() directly.
        const auto shared_ent = crumblt::studio_scene::create_script_entity(
            ps_reg, "PlayShared", "ReplicatedStorage", "luau", "Replicated", false);
        ps_reg.get<crumblt::ecs::Script>(shared_ent).script_source =
            "function Marker() return 11 end\n";
        // Client HUD: listens to the replicated PlayPing event and spawns a
        // client-owned prop once it receives the server-relayed payload.
        const auto hud_ent = crumblt::studio_scene::create_script_entity(
            ps_reg, "PlayHud", "Workspace", "luau", "Client", false);
        ps_reg.get<crumblt::ecs::Script>(hud_ent).script_source =
            "local received = 0\n"
            "services.Shared.Events.PlayPing:Connect(function(payload)\n"
            "  received = payload.n\n"
            "  if received == 11 then env.spawn_prop(1, 12.0, 0.0, 0.0) end\n"
            "end)\n"
            "function on_tick(dt) end\n";
        // Server script: runs on the embedded server only, never the Play client.
        // It calls the Replicated script directly and fires PlayPing on tick 4,
        // after the Play client has synced its Client scripts.
        const auto server_ent = crumblt::studio_scene::create_script_entity(
            ps_reg, "PlayServerOnly", "Workspace", "luau", "Server", false);
        ps_reg.get<crumblt::ecs::Script>(server_ent).script_source =
            "local ticks = 0\n"
            "function init() env.spawn_prop(1, 4.0, 4.0, 4.0) end\n"
            "function on_tick(dt)\n"
            "  ticks = ticks + 1\n"
            "  if ticks == 4 then\n"
            "    local n = services.Shared.PlayShared.Marker()\n"
            "    services.Shared.PlayShared:Fire('PlayPing', { n = n })\n"
            "  end\n"
            "end\n";
        const uint32_t client_id = static_cast<uint32_t>(client_ent);
        const uint32_t editor_id = static_cast<uint32_t>(editor_ent);
        const uint32_t server_id = static_cast<uint32_t>(server_ent);
        const uint32_t mod_id = static_cast<uint32_t>(mod_ent);
        const uint32_t hud_id = static_cast<uint32_t>(hud_ent);

        PlaySession ps_session;
        start_play_mode(ps_session, ps_reg);
        for (int i = 0; i < 50; ++i) {
            if (ps_session.client_host) {
                ENetEvent ev;
                while (enet_host_service(ps_session.client_host, &ev, 0) > 0) {
                    if (ev.type == ENET_EVENT_TYPE_RECEIVE) {
                        std::string payload(reinterpret_cast<char*>(ev.packet->data), ev.packet->dataLength);
                        while (!payload.empty() && payload.back() == '\0') payload.pop_back();
                        enet_packet_destroy(ev.packet);
                        bool handled_script_event = false;
                        if (payload.find("\"script_event\"") != std::string::npos) {
                            crumblt::json::Value event_msg;
                            std::string event_parse_error;
                            if (crumblt::json::Value::parse(payload, event_msg, event_parse_error) && event_msg.is_object() &&
                                event_msg["type"].as_string() == "script_event") {
                                const std::string event_name = event_msg["name"].as_string();
                                const crumblt::json::Value* event_payload = event_msg.find("payload");
                                const std::string event_payload_json = event_payload
                                    ? event_payload->dump() : std::string("{}");
                                if (ps_session.client_scripts && !event_name.empty()) {
                                    ps_session.client_scripts->dispatch_event(event_name, event_payload_json);
                                }
                                handled_script_event = true;
                            }
                        }
                        if (!handled_script_event && crumblt::studio_play::route_play_client_remote_packet(ps_session, payload)) {
                            handled_script_event = true;
                        }
                        crumblt::WorldSnapshot incoming;
                        if (!handled_script_event && crumblt::WorldSnapshot::from_json(payload, incoming)) {
                            std::unordered_set<uint32_t> preserved = ps_session.preserved_play_entity_ids;
                            if (ps_session.client_scripts) {
                                auto local_ids = ps_session.client_scripts->local_entity_ids();
                                preserved.insert(local_ids.begin(), local_ids.end());
                            }
                            if (preserved.empty())
                                incoming.apply_to(ps_reg);
                            else
                                incoming.apply_to_preserving_server_only(ps_reg, preserved);
                            crumblt::studio_play::sync_play_client_scripts(ps_session, ps_reg, incoming);
                        }
                    } else if (ev.type == ENET_EVENT_TYPE_DISCONNECT) {
                        ps_session.client_connected = false;
                        ps_session.server_peer = nullptr;
                    }
                }
            }
            crumblt::studio_play::tick_play_client_scripts(ps_session, 0.02);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        const std::string client_key = "client:" + std::to_string(client_id);
        const std::string editor_key = "client:" + std::to_string(editor_id);
        const std::string server_key = "client:" + std::to_string(server_id);
        const std::string module_key = "client:" + std::to_string(mod_id);
        bool client_ok = false, editor_ok = false, server_on_client = false, module_ran = false;
        int local_count = 0;
        for (auto [ent, owner] : ps_reg.view<const crumblt::ecs::UgcOwner>().each()) {
            if (owner.script_id.rfind("client:", 0) != 0) continue;
            ++local_count;
            if (owner.script_id == client_key) {
                const auto* tf = ps_reg.try_get<crumblt::ecs::Transform>(ent);
                client_ok = tf && std::fabs(tf->position.x - 6.0f) < 1e-3f &&
                            std::fabs(tf->position.y - 2.0f) < 1e-3f &&
                            std::fabs(tf->position.z - 3.0f) < 1e-3f;
            } else if (owner.script_id == editor_key) {
                const auto* tf = ps_reg.try_get<crumblt::ecs::Transform>(ent);
                editor_ok = tf && std::fabs(tf->position.x - 9.0f) < 1e-3f;
            } else if (owner.script_id == server_key) {
                server_on_client = true;
            } else if (owner.script_id == module_key) {
                module_ran = true;
            }
        }
        // v2 node model on the Play client: attribute stored on the found
        // PlayBox entity and a client-created Light whose intensity was written
        // through the component proxy and survives snapshot applies.
        bool node_model_ok = false;
        {
            bool attr_ok = false;
            for (auto [ent, n] : ps_reg.view<const crumblt::ecs::Name>().each()) {
                (void)ent;
                if (n.value != "PlayBox") continue;
                const auto* box_attrs = ps_reg.try_get<crumblt::ecs::ScriptAttributes>(ent);
                if (!box_attrs) continue;
                auto it = box_attrs->values.find("PlayTouched");
                attr_ok = it != box_attrs->values.end() &&
                          it->second.type == crumblt::ecs::AttributeValue::Type::Number &&
                          std::fabs(it->second.number - 1.0) < 1e-6;
            }
            bool lamp_ok = false;
            for (auto [ent, owner] : ps_reg.view<const crumblt::ecs::UgcOwner>().each()) {
                if (owner.script_id != client_key) continue;
                if (const auto* n = ps_reg.try_get<crumblt::ecs::Name>(ent);
                    !n || n->value != "PlayClientLamp") continue;
                const auto* lg = ps_reg.try_get<crumblt::ecs::Light>(ent);
                lamp_ok = lg && std::fabs(lg->intensity - 4.0f) < 1e-4f;
            }
            node_model_ok = attr_ok && lamp_ok;
        }
        // Server -> client event bridge: PlayServerOnly called PlayShared.Marker()
        // (=11) directly and fired PlayPing; the relayed payload made PlayHud
        // spawn its owned prop at x=12.
        bool event_ok = false;
        {
            const std::string hud_key = "client:" + std::to_string(hud_id);
            for (auto [ent, owner] : ps_reg.view<const crumblt::ecs::UgcOwner>().each()) {
                if (owner.script_id != hud_key) continue;
                const auto* tf = ps_reg.try_get<crumblt::ecs::Transform>(ent);
                if (tf && std::fabs(tf->position.x - 12.0f) < 1e-3f &&
                    std::fabs(tf->position.y) < 1e-3f) event_ok = true;
            }
        }
        const bool had_runtime = ps_session.client_scripts != nullptr;
        const bool no_errors = ps_session.script_errors.load() == 0;
        // The module's print("Hello world") must reach the Studio console
        // queue (drained by the Developer Console on the UI thread).
        bool hello_ok = false;
        {
            std::lock_guard<std::mutex> lock(ps_session.luau_output_mutex);
            for (const auto& [label, line] : ps_session.luau_output_queue) {
                if (label.find("client:PlayClientMove") != std::string::npos &&
                    line.text.find("Hello world") != std::string::npos) hello_ok = true;
            }
        }
        bool server_script_ran = false;
        for (auto [ent, owner] : ps_reg.view<const crumblt::ecs::UgcOwner>().each()) {
            (void)ent;
            if (owner.script_id.rfind("client:", 0) != 0 && owner.owner_entity_id == server_id)
                server_script_ran = true;
        }
        stop_play_mode(ps_session, &ps_reg);
        bool local_cleared = true;
        for (auto [ent, owner] : ps_reg.view<const crumblt::ecs::UgcOwner>().each()) {
            (void)ent;
            if (owner.script_id.rfind("client:", 0) == 0) local_cleared = false;
        }
        const bool stopped_ok = ps_session.client_scripts == nullptr && local_cleared;
        const bool play_client_ok = had_runtime && no_errors && client_ok && editor_ok &&
                                    hello_ok && !server_on_client && !module_ran && local_count == 4 &&
                                    server_script_ran && stopped_ok && node_model_ok && event_ok;
        std::cout << "[Studio] Play Mode ModuleScript/Client scripts: " << (play_client_ok ? "ok" : "FAIL")
                  << " (runtime=" << (had_runtime ? 1 : 0) << ", errors=" << ps_session.script_errors.load()
                  << ", module_require_tick=" << (client_ok ? 1 : 0)
                  << ", console_hello=" << (hello_ok ? 1 : 0)
                  << ", editor_in_play=" << (editor_ok ? 1 : 0)
                  << ", server_not_on_client=" << (!server_on_client ? 1 : 0)
                  << ", server_ran=" << (server_script_ran ? 1 : 0)
                  << ", module_not_autorun=" << (!module_ran ? 1 : 0)
                  << ", node_model=" << (node_model_ok ? 1 : 0)
                  << ", events=" << (event_ok ? 1 : 0)
                  << ", local=" << local_count
                  << ", stopped_clean=" << (stopped_ok ? 1 : 0) << ").\n";
    }

    // Verify basic IDE creation helpers (hierarchy context menu path):
    // a Part lands as a visible Workspace cube with collider; a WASM
    // Server Script and a Luau Server Script each land as script-only
    // entities with the right runtime, a module_path under scripts/ with
    // the matching extension, and a hello-world source already on disk.
    // (There is no "insert script into part" helper: services/entities are
    // selected and content is added under the selection.)
    {
        crumblt::Registry ide_reg;
        ide_reg.emplace<crumblt::ecs::Name>(ide_reg.create(), std::string("Baseplate"));
        const auto part = crumblt::studio_scene::create_part(ide_reg, "Part A",
            crumblt::math::Vec3{2.0f, 0.5f, 2.0f}, "Workspace");
        const bool part_ok = ide_reg.valid(part) &&
            ide_reg.try_get<crumblt::ecs::Transform>(part) != nullptr &&
            ide_reg.try_get<crumblt::ecs::Mesh>(part) != nullptr &&
            ide_reg.try_get<crumblt::ecs::BoxCollider>(part) != nullptr;
        const auto scr_ent = crumblt::studio_scene::create_server_script(ide_reg, "My Script 1", "ServerScriptStorage");
        const auto* scr = ide_reg.try_get<crumblt::ecs::Script>(scr_ent);
        const bool script_ok = ide_reg.valid(scr_ent) && scr != nullptr &&
            scr->script_context == "Server" &&
            scr->runtime == "wasm" &&
            scr->module_path.rfind("scripts/", 0) == 0 &&
            scr->module_path.find(".wat") != std::string::npos &&
            scr->script_source.find("on_tick") != std::string::npos &&
            crumblt::studio_scene::entity_is_script_only(ide_reg, scr_ent);
        const auto luau_ent = crumblt::studio_scene::create_server_script(ide_reg, "My Luau 1", "ServerScriptStorage", "luau");
        const auto* luau_scr = ide_reg.try_get<crumblt::ecs::Script>(luau_ent);
        const bool luau_ok = ide_reg.valid(luau_ent) && luau_scr != nullptr &&
            luau_scr->script_context == "Server" &&
            luau_scr->runtime == "luau" &&
            luau_scr->module_path.rfind("scripts/", 0) == 0 &&
            luau_scr->module_path.find(".luau") != std::string::npos &&
            luau_scr->script_source.find("on_tick") != std::string::npos &&
            luau_scr->script_source.find("env.") != std::string::npos &&
            crumblt::studio_scene::entity_is_script_only(ide_reg, luau_ent);
        const bool ide_ok = part_ok && script_ok && luau_ok;
        std::cout << "[Studio] Basic IDE create helpers: part=" << (part_ok ? "ok" : "FAIL")
                  << ", wasm_server_script=" << (script_ok ? "ok" : "FAIL")
                  << ", luau_server_script=" << (luau_ok ? "ok" : "FAIL") << ".\n";
        if (!ide_ok) {
            std::cout << "  part_ok=" << part_ok << " script_ok=" << script_ok
                      << " luau_ok=" << luau_ok << "\n";
        }
    }

    // Verify editor-camera Play Mode step: the GUI controller steps
    // camera.pos with session.player_body against the EDIT registry
    // colliders (studio_ui.cpp). Camera starts at the default orbit
    // (0,7,14) - above the baseplate top (y=0) - so it must fall and land
    // at capsule ground height, never through the floor. This is the user
    // reported fall-through path the embedded-server test does not cover.
    {
        crumblt::Registry cam_reg;
        crumblt::WorldSnapshot::create_default().apply_to(cam_reg);
        const auto cam_gravity = crumblt::physics::world_gravity(cam_reg);
        crumblt::physics::PhysicsWorld cam_world;
        cam_world.sync(cam_reg);
        const std::size_t cam_colliders = cam_world.static_body_count();
        bool cam_ok = cam_colliders > 0;
        crumblt::physics::PlayerBody cam_body;
        crumblt::math::Vec3 cam_pos(0.0f, 7.0f, 14.0f);
        for (int i = 0; i < 240 && cam_ok; ++i) {
            cam_world.step_capsule(cam_body, cam_pos, cam_gravity, 1.0f / 60.0f, false);
            if (!std::isfinite(cam_pos.y)) cam_ok = false;
        }
        cam_ok = cam_ok && cam_body.grounded &&
                 std::fabs(cam_pos.y - crumblt::physics::kPlayerGroundY) < 1e-3f &&
                 std::fabs(cam_pos.x) < 1e-4f && std::fabs(cam_pos.z - 14.0f) < 1e-4f;
        std::cout << "[Studio] Play camera lands: " << (cam_ok ? "ok" : "FAIL")
                  << " (colliders=" << cam_colliders
                  << ", y=" << cam_pos.y << ", grounded=" << (cam_body.grounded ? 1 : 0) << ").\n";
    }

    // Verify linked StudioPlayer avatar: start_play_mode seeds the avatar_capsule
    // entity and sync_local_play_avatar pins its transform to the predicted player
    // position every frame (it must never sit at origin / fall through the floor).
    {
        crumblt::Registry avatar_reg;
        crumblt::WorldSnapshot::create_default().apply_to(avatar_reg);
        PlaySession avatar_session;
        start_play_mode(avatar_session, avatar_reg);
        const uint32_t avatar_id = avatar_session.my_avatar_id;
        const crumblt::math::Vec3 predicted(3.0f, crumblt::physics::kPlayerGroundY, -2.0f);
        crumblt::studio_play::sync_local_play_avatar(avatar_reg, avatar_session, predicted);
        const entt::entity av_entity = avatar_reg.view<crumblt::ecs::Avatar>().size() == 1
            ? *avatar_reg.view<crumblt::ecs::Avatar>().begin() : entt::null;
        bool avatar_ok = av_entity != entt::null &&
            static_cast<uint32_t>(av_entity) == avatar_id;
        if (avatar_ok) {
            const auto* tf = avatar_reg.try_get<crumblt::ecs::Transform>(av_entity);
            const auto* mesh = avatar_reg.try_get<crumblt::ecs::Mesh>(av_entity);
            const auto* avatar = avatar_reg.try_get<crumblt::ecs::Avatar>(av_entity);
            avatar_ok = tf && mesh && avatar &&
                std::fabs(tf->position.x - predicted.x) < 1e-4f &&
                std::fabs(tf->position.y - predicted.y) < 1e-4f &&
                std::fabs(tf->position.z - predicted.z) < 1e-4f &&
                crumblt::avatar::is_legacy_avatar_capsule_asset(mesh->mesh_asset) &&
                avatar->username == "StudioPlayer";
        }
        std::cout << "[Studio] Linked player avatar: " << (avatar_ok ? "ok" : "FAIL")
                  << " (id=" << avatar_id << ").\n";
        stop_play_mode(avatar_session, &avatar_reg);
    }

    // Verify slice 4 Lighting round-trip: defaults on absent, explicit on save,
    // ctx mirror apply->capture (inspector edits survive save/load).
    {
        bool light_ok = true;
        {
            crumblt::ecs::WorldSnapshot s;
            s.room_settings.lighting_ambient = crumblt::math::Vec3{0.2f, 0.2f, 0.2f};
            s.room_settings.lighting_sky = crumblt::math::Vec3{0.01f, 0.02f, 0.03f};
            crumblt::Registry lr;
            s.apply_to(lr);
            auto cap = crumblt::WorldSnapshot::capture(lr, 0, "LightHeadless");
            light_ok = std::abs(cap.room_settings.lighting_ambient.x - 0.2f) < 1e-5f &&
                       std::abs(cap.room_settings.lighting_sky.z - 0.03f) < 1e-5f;
            // Inspector-style edit: mutate ctx, then capture must see it.
            crumblt::ecs::RoomSettings rs = crumblt::ecs::room_settings_or_default(lr);
            rs.lighting_key_ambient = crumblt::math::Vec3{0.9f, 0.9f, 0.9f};
            crumblt::ecs::set_room_settings(lr, rs);
            auto cap2 = crumblt::WorldSnapshot::capture(lr, 0, "LightHeadless");
            light_ok = light_ok && std::abs(cap2.room_settings.lighting_key_ambient.x - 0.9f) < 1e-5f;
        }
        std::cout << "[Studio] Lighting round-trip: " << (light_ok ? "ok" : "FAIL") << ".\n";
    }

    // Verify developer console commands, safety confirmation, JSON output, and WASM script workflow.
    {
        namespace fs = std::filesystem;
        crumblt::Registry con_reg;
        crumblt::WorldSnapshot::create_default().apply_to(con_reg);
        AssetCache con_assets;
        entt::entity con_selected = entt::null;
        PlaySession con_session;
        Camera con_camera;
        ViewportRect con_viewport;
        ProjectState con_project;
        GizmoState con_gizmo;
        entt::entity con_hovered = entt::null;
        DeveloperConsole con(con_reg, con_assets, con_selected, con_session, con_camera,
                             con_viewport, con_project, con_gizmo, con_hovered);

        auto console_has = [&](const std::string& needle) {
            for (const auto& line : con.lines) {
                if (line.text.find(needle) != std::string::npos) return true;
            }
            return false;
        };
        auto console_clear = [&]() { con.lines.clear(); };
        auto find_named = [&](const std::string& name) -> entt::entity {
            for (auto [entity, n] : con_reg.view<const crumblt::ecs::Name>().each()) {
                if (n.value == name) return entity;
            }
            return entt::null;
        };

        con.execute("space");
        const bool space_ok = console_has("Main Plaza World") && console_has("Gravity:");
        console_clear();
        con.execute("entities");
        const bool entities_ok = console_has("Baseplate") && console_has("Transform");
        console_clear();
        con.execute("inspect \"Baseplate\"");
        const bool inspect_ok = console_has("Mesh:") && !console_has("Script:");
        console_clear();
        con.execute("select \"Baseplate\"");
        const bool select_ok = con_selected != entt::null &&
            entity_display_name(con_reg, con_selected) == "Baseplate" && console_has("Selected #");
        con.execute("focus \"Baseplate\"");
        const bool focus_ok = (con_camera.target - crumblt::math::Vec3(0.0f, -0.5f, 0.0f)).length() < 1e-3f;
        con.execute("gizmo rotate");
        con.execute("gizmo world");
        const bool gizmo_ok = con_gizmo.operation == ImGuizmo::ROTATE && con_gizmo.mode == ImGuizmo::WORLD;

        console_clear();
        con.execute("spawn cube \"Console Box\" 1 2 3");
        entt::entity box = find_named("Console Box");
        bool spawn_ok = box != entt::null && con_selected == box &&
            con_reg.try_get<crumblt::ecs::Mesh>(box) != nullptr;
        if (spawn_ok) {
            const auto& tf = con_reg.get<crumblt::ecs::Transform>(box);
            spawn_ok = (tf.position - crumblt::math::Vec3(1.0f, 2.0f, 3.0f)).length() < 1e-4f;
        }
        con.execute("move \"Console Box\" 4 5 6");
        bool move_ok = box != entt::null &&
            (con_reg.get<crumblt::ecs::Transform>(box).position -
             crumblt::math::Vec3(4.0f, 5.0f, 6.0f)).length() < 1e-4f;
        con.execute("rotate \"Console Box\" 0 90 0");
        bool rotate_ok = box != entt::null &&
            DeveloperConsole::is_finite_quat(con_reg.get<crumblt::ecs::Transform>(box).rotation);
        con.execute("scale \"Console Box\" 2 2 2");
        bool scale_ok = box != entt::null &&
            (con_reg.get<crumblt::ecs::Transform>(box).scale -
             crumblt::math::Vec3(2.0f, 2.0f, 2.0f)).length() < 1e-4f;
        con.execute("rename \"Console Box\" Renamed Box");
        box = find_named("Renamed Box");
        const bool rename_ok = box != entt::null;
        con.execute("attach \"Renamed Box\" script");
        const bool attach_ok = box != entt::null && con_reg.try_get<crumblt::ecs::Script>(box) != nullptr;
        con.execute("detach \"Renamed Box\" script");
        const bool detach_ok = box != entt::null && con_reg.try_get<crumblt::ecs::Script>(box) == nullptr;
        con.execute("delete \"Renamed Box\"");
        const bool confirm_required = box != entt::null && con_reg.valid(box) && !con.pending_command.empty();
        con.execute("confirm");
        const bool delete_ok = box != entt::null && !con_reg.valid(box) && con.pending_command.empty();

        console_clear();
        con.execute("echo --json hello");
        const bool json_ok = !con.lines.empty() &&
            con.lines.back().text.rfind("{\"command\":\"echo\"", 0) == 0 &&
            con.lines.back().text.find("\"message\":\"hello\"") != std::string::npos;

        const fs::path wat_path = fs::temp_directory_path() / "crumblt_console_tick_test.wat";
        {
            std::ofstream wat(wat_path, std::ios::binary | std::ios::trunc);
            wat << R"WAT((module
  (import "env" "set_transform" (func $set_transform (param i32 f32 f32 f32)))
  (func (export "on_tick")
i32.const 0
f32.const 9.0
f32.const 8.0
f32.const 7.0
call $set_transform))
)WAT";
        }
        const std::string wat_str = wat_path.generic_string();
        console_clear();
        con.execute("script validate \"" + wat_str + "\"");
        const bool validate_script_ok = console_has("Validated module crumblt_console_tick_test");
        con.execute("script load \"" + wat_str + "\"");
        const bool load_script_ok = console_has("Loaded module crumblt_console_tick_test");
        console_clear();
        con.execute("script info crumblt_console_tick_test");
        const bool script_info_ok = console_has("Crumblt WASM host ABI v1") && console_has("on_tick=yes");
        con.execute("script attach \"Baseplate\" \"" + wat_str + "\"");
        entt::entity spinning = find_named("Baseplate");
        const bool attach_script_ok = spinning != entt::null &&
            con_reg.try_get<crumblt::ecs::Script>(spinning) != nullptr &&
            con_reg.try_get<crumblt::ecs::Script>(spinning)->module_path == wat_str;
        console_clear();
        con.execute("tick");
        bool tick_ok = console_has("on_tick=ok") && spinning != entt::null &&
            (con_reg.get<crumblt::ecs::Transform>(spinning).position -
             crumblt::math::Vec3(9.0f, 8.0f, 7.0f)).length() < 1e-4f;
        console_clear();
        con.execute("script reload");
        const bool reload_ok = console_has("Reloaded module crumblt_console_tick_test");
        con.execute("script detach \"Baseplate\"");
        const bool detach_script_ok = spinning != entt::null &&
            con_reg.try_get<crumblt::ecs::Script>(spinning) == nullptr;
        con.execute("script unload crumblt_console_tick_test");
        const bool unload_ok = con.script_modules.empty();
        std::error_code ec;
        fs::remove(wat_path, ec);

        // Luau output surfaces in the console: top-level print/warn run
        // during validation; error() in on_tick is trapped and shown;
        // the single-step tick command drains print/warn too.
        const fs::path luau_path = fs::temp_directory_path() / "crumblt_console_luau_test.luau";
        {
            std::ofstream luau_file(luau_path, std::ios::binary | std::ios::trunc);
            luau_file << "print('luau hello', 42, true, nil)\n"
                         "warn('luau careful')\n"
                         "function on_tick(dt)\n"
                         "  print('tick print')\n"
                         "  warn('tick warn')\n"
                         "end\n";
        }
        const std::string luau_str = luau_path.generic_string();
        console_clear();
        con.execute("script validate \"" + luau_str + "\"");
        const bool luau_validate_ok = console_has("Validated module crumblt_console_luau_test") &&
            console_has("[luau:crumblt_console_luau_test] luau hello");
        con.execute("script attach \"Baseplate\" \"" + luau_str + "\"");
        const bool luau_attach_ok = spinning != entt::null &&
            con_reg.try_get<crumblt::ecs::Script>(spinning) != nullptr &&
            con_reg.try_get<crumblt::ecs::Script>(spinning)->runtime == "luau";
        console_clear();
        con.execute("tick");
        const bool luau_tick_ok = console_has("on_tick=ok") &&
            console_has("[luau:") && console_has("tick print") && console_has("tick warn");
        con.execute("script detach \"Baseplate\"");
        con.execute("script unload crumblt_console_luau_test");
        fs::remove(luau_path, ec);
        std::cout << "[Studio] Console Luau validate: " << (luau_validate_ok ? "ok" : "FAIL")
                  << ", attach: " << (luau_attach_ok ? "ok" : "FAIL")
                  << ", tick: " << (luau_tick_ok ? "ok" : "FAIL") << ".\n";

        console_clear();
        con.execute("nancheck \"Baseplate\"");
        const bool nan_ok = console_has("nancheck clean");
        console_clear();
        con.execute("validate");
        const bool room_validate_ok = console_has("Validation passed");

        const fs::path room_path = fs::path("rooms") / "crumblt_console_room_test.json";
        fs::remove(room_path, ec);
        con.execute("save \"" + room_path.generic_string() + "\"");
        const bool save_ok = fs::exists(room_path, ec) && console_has("Saved ");
        con.execute("new --force");
        con.execute("load \"" + room_path.generic_string() + "\" --force");
        const bool load_ok = console_has("Loaded ") && find_named("Baseplate") != entt::null;
        fs::remove(room_path, ec);

        console_clear();
        con.execute("version");
        const bool version_ok = console_has("3.1.3192");
        con.execute("help delete");
        const bool help_ok = console_has("delete <name|id>");
        con.execute("alias bx echo");
        con.execute("bx alias-ok");
        const bool alias_ok = console_has("alias-ok");
        con.execute("time");
        con.execute("perf");
        const bool diagnostics_ok = console_has("Perf:") && console_has("memory_mb=");

        // --- M4 avatar console commands + room package/publish validation ---
        console_clear();
        con.execute("avatar clips assets/models/avatar/avatar_animated_v3.glb");
        const bool avatar_clips_ok = console_has("Clips (5)") && console_has("Idle") && console_has("Run");

        const std::string avatar_name = next_unique_entity_name(con_reg, "Avatar");
        entt::entity avatar_e = create_avatar_entity(con_reg, avatar_name, crumblt::math::Vec3(2.0f, 0.0f, -3.0f));
        const bool avatar_create_ok = avatar_e != entt::null && avatar_name == "Avatar" &&
            con_reg.try_get<crumblt::ecs::Avatar>(avatar_e) != nullptr &&
            con_reg.try_get<crumblt::ecs::AvatarAppearance>(avatar_e) != nullptr &&
            con_reg.try_get<crumblt::ecs::AvatarAnimator>(avatar_e) != nullptr;
        entt::entity avatar_e2 = create_avatar_entity(con_reg, next_unique_entity_name(con_reg, "Avatar"),
                                                      crumblt::math::Vec3(-2.0f, 0.0f, -3.0f));
        const bool avatar_unique_ok = avatar_e2 != entt::null &&
            entity_display_name(con_reg, avatar_e2) == "Avatar 2";

        console_clear();
        con.execute("avatar info \"" + avatar_name + "\"");
        const bool avatar_info_ok = console_has("Avatar #") &&
            console_has("model_asset: assets/models/avatar/avatar_animated_v3.glb") &&
            console_has("asset: ok") && console_has("clips (5)");

        con_project.avatar_preview = AvatarPreviewState{};
        con_project.dirty = false;
        console_clear();
        con.execute("avatar play \"" + avatar_name + "\" Run 1.5");
        const bool avatar_play_ok = console_has("Playing clip 'Run'") &&
            static_cast<uint32_t>(con_project.avatar_preview.preview_entity) == static_cast<uint32_t>(avatar_e) &&
            con_project.avatar_preview.clip == "Run" &&
            std::fabs(con_project.avatar_preview.speed - 1.5f) < 1e-4f &&
            con_reg.get<crumblt::ecs::AvatarAnimator>(avatar_e).current_clip == "Run" &&
            con_project.dirty;

        console_clear();
        con.execute("avatar play \"" + avatar_name + "\" Nope");
        const bool avatar_play_refused_ok = console_has("play refused") &&
            con_project.avatar_preview.clip == "Run" &&
            con_reg.get<crumblt::ecs::AvatarAnimator>(avatar_e).current_clip == "Run";

        console_clear();
        con.execute("avatar bones \"" + avatar_name + "\"");
        const bool avatar_bones_on = console_has("Bones overlay on") &&
            con_project.avatar_preview.show_bones &&
            static_cast<uint32_t>(con_project.avatar_preview.bones_entity) == static_cast<uint32_t>(avatar_e);
        console_clear();
        con.execute("avatar bones \"" + avatar_name + "\"");
        const bool avatar_bones_off = console_has("Bones overlay off") && !con_project.avatar_preview.show_bones &&
            con_project.avatar_preview.bones_entity == entt::null;

        console_clear();
        con.execute("avatar stop \"" + avatar_name + "\"");
        const bool avatar_stop_ok = console_has("Stopped preview/override") &&
            con_reg.get<crumblt::ecs::AvatarAnimator>(avatar_e).current_clip.empty() &&
            con_project.avatar_preview.clip == "Idle";

        const std::string pkg_room = "Headless Package Test";
        const fs::path pkg_dir = fs::path("rooms") / "packages" / pkg_room;
        fs::remove_all(pkg_dir, ec);
        console_clear();
        con.execute("room package \"" + pkg_room + "\"");
        const fs::path pkg_json = pkg_dir / (pkg_room + ".json");
        const fs::path pkg_manifest = pkg_dir / "package_manifest.json";
        const fs::path pkg_glb = pkg_dir / "assets" / "models" / "avatar" / "avatar_animated_v3.glb";
        bool pkg_sha_ok = false;
        std::string manifest_text;
        if (fs::exists(pkg_json, ec) && fs::exists(pkg_glb, ec)) {
            std::ifstream gf(pkg_glb, std::ios::binary);
            const std::string gbytes((std::istreambuf_iterator<char>(gf)), std::istreambuf_iterator<char>());
            pkg_sha_ok = crumblt::crypto::sha256_hex(gbytes) ==
                "5ef075108be3e425aba0ebe6dcbad3239ca37912c5343605d701ddbdc3e68e9f";
            std::ifstream mf(pkg_manifest);
            manifest_text.assign((std::istreambuf_iterator<char>(mf)), std::istreambuf_iterator<char>());
        }
        const bool pkg_ok = console_has("Packaged room") && console_has("sha256=") &&
            fs::exists(pkg_json, ec) && fs::exists(pkg_manifest, ec) && pkg_sha_ok &&
            manifest_text.find("avatar_animated_v3.glb") != std::string::npos &&
            manifest_text.find("5ef075108be3e425aba0ebe6dcbad3239ca37912c5343605d701ddbdc3e68e9f") != std::string::npos;

        auto& ap_ref = con_reg.get<crumblt::ecs::AvatarAppearance>(avatar_e);
        const std::string saved_hash = ap_ref.model_hash;
        ap_ref.model_hash = "deadbeef";
        console_clear();
        con.execute("room package \"" + pkg_room + "\"");
        const bool pkg_mismatch_ok = console_has("Room package failed") && console_has("avatar asset validation failed");
        const std::string bad_json = crumblt::studio_publish::serialize_room_json(con_reg, "Headless Upload Test");
        std::string up_room_id, up_uploader, up_error;
        const bool upload_rejected = !crumblt::studio_publish::upload_room_json(
            "http://127.0.0.1:1", "Headless Upload Test", bad_json, "test-bearer", false, "", "",
            up_room_id, up_uploader, up_error) &&
            up_error.find("avatar asset validation failed") != std::string::npos;
        ap_ref.model_hash = saved_hash;
        fs::remove_all(pkg_dir, ec);

        const bool avatar_command_ok = avatar_clips_ok && avatar_create_ok && avatar_unique_ok &&
            avatar_info_ok && avatar_play_ok && avatar_play_refused_ok &&
            avatar_bones_on && avatar_bones_off && avatar_stop_ok;
        const bool avatar_package_ok = pkg_ok && pkg_mismatch_ok && upload_rejected;
        std::cout << "[Studio] Avatar console/packaging: commands=" << (avatar_command_ok ? "ok" : "FAIL")
                  << ", package/upload=" << (avatar_package_ok ? "ok" : "FAIL")
                  << " (pkg=" << pkg_ok << " mismatch=" << pkg_mismatch_ok << " upload=" << upload_rejected << ").\n";

        // --- M5 GUI console commands + Play Mode GUI wiring ----------------
        {
            namespace gui = crumblt::gui;
            bool gui_apply_ok = false, gui_apply_bad_rejected = false;
            bool gui_validate_ok = false, gui_tree_ok = false, gui_inspect_ok = false;
            bool gui_dump_ok = false, gui_tree_json_ok = false, gui_type_edit_ok = false;
            bool gui_type_edit_persist_ok = false, gui_click_edit_ok = false, gui_image_reject_ok = false;
            bool gui_script_validate_ok = false;
            bool gui_play_tree_ok = false, gui_play_click_ok = false, gui_play_type_ok = false;
            bool gui_play_script_ok = false, gui_play_hot_reload_ok = false, gui_play_stop_ok = false;

            gui::GuiDocument ui_doc;
            ui_doc.reset(gui::GuiClass::StarterGui);
            std::string gerr;
            const uint32_t screen = ui_doc.create(gui::GuiClass::ScreenGui, ui_doc.root(), 0, &gerr);
            ui_doc.set_string(screen, "Name", "Hud");
            ui_doc.set_bool(screen, "ResetOnSpawn", false);
            const uint32_t panel = ui_doc.create(gui::GuiClass::Frame, screen, 0, &gerr);
            ui_doc.set_string(panel, "Name", "Panel");
            ui_doc.set_udim2(panel, "Position", gui::GuiUDim2{{0.0f, 100.0f}, {0.0f, 100.0f}});
            ui_doc.set_udim2(panel, "Size", gui::GuiUDim2{{0.0f, 300.0f}, {0.0f, 200.0f}});
            ui_doc.set_color(panel, "BackgroundColor3", gui::GuiColor3{0.2f, 0.3f, 0.4f});
            const uint32_t btn = ui_doc.create(gui::GuiClass::TextButton, screen, 0, &gerr);
            ui_doc.set_string(btn, "Name", "Go");
            ui_doc.set_udim2(btn, "Position", gui::GuiUDim2{{0.0f, 500.0f}, {0.0f, 100.0f}});
            ui_doc.set_udim2(btn, "Size", gui::GuiUDim2{{0.0f, 200.0f}, {0.0f, 80.0f}});
            ui_doc.set_string(btn, "Text", "Go");
            const uint32_t box = ui_doc.create(gui::GuiClass::TextBox, screen, 0, &gerr);
            ui_doc.set_string(box, "Name", "Input");
            ui_doc.set_udim2(box, "Position", gui::GuiUDim2{{0.0f, 100.0f}, {0.0f, 400.0f}});
            ui_doc.set_udim2(box, "Size", gui::GuiUDim2{{0.0f, 400.0f}, {0.0f, 50.0f}});
            const uint32_t img = ui_doc.create(gui::GuiClass::ImageLabel, screen, 0, &gerr);
            ui_doc.set_string(img, "Name", "Badge");
            ui_doc.set_string(img, "Image", "assets/textures/does_not_exist.png");
            ui_doc.set_udim2(img, "Position", gui::GuiUDim2{{0.0f, 1000.0f}, {0.0f, 100.0f}});
            ui_doc.set_udim2(img, "Size", gui::GuiUDim2{{0.0f, 64.0f}, {0.0f, 64.0f}});
            const std::string ui_json = ui_doc.to_json();
            std::string ui_err;
            gui_apply_ok = crumblt::studio_play::apply_starter_gui_json(con_project, ui_json, ui_err) &&
                con_project.starter_gui.node_count() == ui_doc.node_count();
            gui_apply_bad_rejected =
                !crumblt::studio_play::apply_starter_gui_json(con_project, "{not json", ui_err) &&
                con_project.starter_gui.node_count() == ui_doc.node_count();
            gui_image_reject_ok =
                !gui::gui_validate_image_path("../secret.png") &&
                !gui::gui_validate_image_path("https://evil.example/x.png") &&
                gui::gui_validate_image_path("assets/textures/ok.png");

            console_clear();
            con.execute("gui validate");
            gui_validate_ok = console_has("StarterGui OK") && !console_has("validation failed");
            console_clear();
            con.execute("gui tree");
            gui_tree_ok = console_has("Hud [ScreenGui") && console_has("Panel [Frame") &&
                console_has("Go [TextButton") && console_has("Input [TextBox") &&
                console_has("Badge [ImageLabel");
            console_clear();
            con.execute("gui inspect StarterGui.Hud.Panel");
            // The edit preview renders a PlayerGui built from StarterGui, so
            // inspect reports the runtime path under PlayerGui.
            gui_inspect_ok = console_has("Node: PlayerGui.Hud.Panel") &&
                console_has("Class: Frame") && console_has("Size = {{0, 300}, {0, 200}}");
            console_clear();
            con.execute("gui dump");
            gui_dump_ok = console_has("primitives") && console_has("Display list: primitives=");
            console_clear();
            con.execute("gui tree --json");
            gui_tree_json_ok = console_has("command") && console_has("ScreenGui") && console_has("Hud");
            console_clear();
            con.execute("gui type StarterGui.Hud.Input hello");
            const uint32_t sbox = crumblt::studio_play::gui_resolve_path(
                con_project.starter_gui, "StarterGui.Hud.Input");
            gui_type_edit_ok = console_has("Typed into") && console_has("hello") && sbox != 0 &&
                con_project.starter_gui.get_string(sbox, "Text") == "hello";
            console_clear();
            con.execute("gui type StarterGui.Hud.Input again");
            gui_type_edit_persist_ok = sbox != 0 &&
                con_project.starter_gui.get_string(sbox, "Text") == "again" && console_has("again");
            console_clear();
            con.execute("gui click StarterGui.Hud.Input");
            gui_click_edit_ok = console_has("Clicked") && console_has("Hud.Input") &&
                console_has("hit=PlayerGui.Hud.Input");

            // Luau GUI scripts compile/validate through script validate.
            {
                const fs::path gui_luau_path = fs::temp_directory_path() / "crumblt_console_gui_test.luau";
                {
                    std::ofstream gf(gui_luau_path, std::ios::binary | std::ios::trunc);
                    gf << "local pg = gui.get_player_gui()\n"
                          "local screen = Instance.new('ScreenGui', pg)\n"
                          "screen.Name = 'Scripted'\n"
                          "local btn = Instance.new('TextButton', screen)\n"
                          "btn.Size = UDim2.new(0, 100, 0, 40)\n"
                          "btn.Activated:Connect(function() print('ok') end)\n"
                          "local input = Instance.new('TextBox', screen)\n"
                          "input.TextChanged:Connect(function(t) print(t) end)\n"
                          "function on_tick(dt) end\n";
                }
                console_clear();
                con.execute("script validate \"" + gui_luau_path.generic_string() + "\"");
                gui_script_validate_ok = console_has("Validated module crumblt_console_gui_test");
                con.execute("script unload crumblt_console_gui_test");
                fs::remove(gui_luau_path, ec);
            }

            // --- Play Mode: room StarterGui -> PlayerGui + client script ---
            const auto gui_script_ent = crumblt::studio_scene::create_script_entity(
                con_reg, "GuiConsoleHud", "Workspace", "luau", "Client", false);
            con_reg.get<crumblt::ecs::Script>(gui_script_ent).script_source =
                "local pg = gui.get_player_gui()\n"
                "local hud = pg:WaitForChild('Hud')\n"
                "local go = hud:WaitForChild('Go')\n"
                "go.Activated:Connect(function() print('gui:clicked') end)\n"
                "local input = hud:WaitForChild('Input')\n"
                "input.TextChanged:Connect(function(text) print('gui:text:' .. tostring(text)) end)\n"
                "function on_tick(dt) end\n";
            if (sbox != 0) con_project.starter_gui.set_string(sbox, "Text", "");
            con_project.dirty = false;
            console_clear();
            con.execute("play");
            const bool play_started = con_session.is_playing.load() &&
                !con_session.starter_gui_json.empty() &&
                con_session.starter_gui_revision == con_project.gui_revision;
            // Feed the initial snapshot (normally received over loopback) so
            // the Play client runtime exists and loads the client script.
            if (play_started) {
                crumblt::WorldSnapshot incoming = crumblt::WorldSnapshot::capture(
                    con_reg, 0, con_project.room_name);
                crumblt::studio_play::sync_play_client_scripts(con_session, con_reg, incoming);
            }
            auto queue_has = [&](const std::string& needle) {
                std::lock_guard<std::mutex> lock(con_session.luau_output_mutex);
                for (const auto& item : con_session.luau_output_queue) {
                    if (item.second.text.find(needle) != std::string::npos) return true;
                }
                return false;
            };
            console_clear();
            con.execute("gui tree me");
            gui_play_tree_ok = console_has("PlayerGui:") && console_has("Hud [ScreenGui") &&
                console_has("Go [TextButton") && console_has("Input [TextBox");
            console_clear();
            con.execute("gui click me PlayerGui.Hud.Go");
            gui_play_click_ok = console_has("Clicked") && console_has("hit=PlayerGui.Hud.Go") &&
                queue_has("gui:clicked");
            console_clear();
            con.execute("gui type me PlayerGui.Hud.Input abc");
            gui_play_type_ok = console_has("Typed into") && console_has("abc") &&
                queue_has("gui:text:abc");
            gui_play_script_ok = gui_play_click_ok && gui_play_type_ok;

            // Live edit while playing: a new room ScreenGui hot-syncs into
            // PlayerGui while the existing room screens persist.
            {
                const uint32_t toast = con_project.starter_gui.create(
                    gui::GuiClass::ScreenGui, con_project.starter_gui.root(), 0, &gerr);
                con_project.starter_gui.set_string(toast, "Name", "Toast");
                const uint32_t msg = con_project.starter_gui.create(
                    gui::GuiClass::TextLabel, toast, 0, &gerr);
                con_project.starter_gui.set_string(msg, "Name", "Msg");
                con_project.starter_gui.set_string(msg, "Text", "Hot");
                con_project.starter_gui.set_udim2(msg, "Position", gui::GuiUDim2{{0.0f, 700.0f}, {0.0f, 600.0f}});
                con_project.starter_gui.set_udim2(msg, "Size", gui::GuiUDim2{{0.0f, 200.0f}, {0.0f, 40.0f}});
                crumblt::studio_play::invalidate_gui_preview(con_project);
                if (con_session.starter_gui_revision != con_project.gui_revision) {
                    con_session.starter_gui_json = crumblt::studio_play::serialize_starter_gui(con_project);
                    con_session.starter_gui_revision = con_project.gui_revision;
                }
                crumblt::studio_play::tick_play_client_scripts(con_session, 0.0);
                console_clear();
                con.execute("gui tree me");
                gui_play_hot_reload_ok = console_has("Toast [ScreenGui") &&
                    console_has("Msg [TextLabel") && console_has("Hud [ScreenGui") &&
                    console_has("Go [TextButton");
                console_clear();
                con.execute("gui validate");
                gui_validate_ok = gui_validate_ok && console_has("PlayerGui OK") &&
                    console_has("StarterGui OK");
            }

            console_clear();
            con.execute("stop");
            gui_play_stop_ok = !con_session.is_playing.load() && !con_session.client_scripts &&
                console_has("Play Mode stopped");

            const bool gui_commands_ok = gui_apply_ok && gui_apply_bad_rejected &&
                gui_validate_ok && gui_tree_ok && gui_inspect_ok && gui_dump_ok &&
                gui_tree_json_ok && gui_type_edit_ok && gui_type_edit_persist_ok &&
                gui_click_edit_ok && gui_image_reject_ok && gui_script_validate_ok;
            const bool gui_play_ok = play_started && gui_play_tree_ok && gui_play_script_ok &&
                gui_play_hot_reload_ok && gui_play_stop_ok;
            std::cout << "[Studio] GUI console/Play: commands=" << (gui_commands_ok ? "ok" : "FAIL")
                      << ", play=" << (gui_play_ok ? "ok" : "FAIL")
                      << " (apply=" << gui_apply_ok << " bad=" << gui_apply_bad_rejected
                      << " validate=" << gui_validate_ok << " tree=" << gui_tree_ok
                      << " inspect=" << gui_inspect_ok << " dump=" << gui_dump_ok
                      << " tree_json=" << gui_tree_json_ok << " type=" << gui_type_edit_ok
                      << " type_persist=" << gui_type_edit_persist_ok
                      << " click=" << gui_click_edit_ok << " image=" << gui_image_reject_ok
                      << " script_validate=" << gui_script_validate_ok
                      << " | play_started=" << play_started << " play_tree=" << gui_play_tree_ok
                      << " click=" << gui_play_click_ok << " type=" << gui_play_type_ok
                      << " hot=" << gui_play_hot_reload_ok << " stop=" << gui_play_stop_ok << ").\n";
        }

        // ------------------------------------------------------------------
        // M8: Studio plugins (manager, consent, sandbox, panels, events,
        // Play write-blocking, dev hot reload, packaging, removal).
        // ------------------------------------------------------------------
        bool plugin_ok = false;
        {
            const fs::path plugin_tmp = fs::temp_directory_path() /
                ("crumblt_plugin_headless_" + std::to_string(
                    std::chrono::steady_clock::now().time_since_epoch().count()));
            const fs::path src_hello = plugin_tmp / "src_hello";
            const fs::path src_reader = plugin_tmp / "src_reader";
            const fs::path src_hot = plugin_tmp / "src_hot";
            const fs::path cfg_dir = plugin_tmp / "config";
            auto write_plugin_file = [](const fs::path& p, const std::string& text) {
                std::error_code wec;
                fs::create_directories(p.parent_path(), wec);
                std::ofstream f(p, std::ios::binary | std::ios::trunc);
                f.write(text.data(), static_cast<std::streamsize>(text.size()));
            };
            write_plugin_file(src_hello / "plugin.json", R"JSON({
  "id": "headless-hello",
  "name": "Headless Hello",
  "version": "1.0.0",
  "studio_api": "1",
  "entry": "main.luau",
  "capabilities": ["studio_ui", "studio_scene_read", "studio_scene_write", "studio_clipboard", "studio_network"]
})JSON");
            write_plugin_file(src_hello / "main.luau", R"LUAU(plugin.SetSetting("loaded", true)
plugin.SetSetting("has_ui", studio.HasCapability("studio_ui"))
plugin.SetSetting("has_network", studio.HasCapability("studio_network"))
plugin.SetSetting("clip_in", studio.GetClipboard() or "nil")
studio.CopyToClipboard("hello-clip")
plugin.SetSetting("clip_out", studio.GetClipboard() or "nil")
plugin.SetSetting("prompt", studio.Prompt({title = "T", message = "M", default = "d"}) or "nil")
plugin.SetSetting("confirm", studio.Confirm({title = "T", message = "M"}))
local theme = studio.GetTheme()
plugin.SetSetting("theme_bg", theme.background or "")
local http_ok, http_body = pcall(function() return studio.HttpGet("http://example.invalid/hello") end)
plugin.SetSetting("http_ok", http_ok)
plugin.SetSetting("http_body", tostring(http_body))

local sel = studio.Selection:Get()
if sel ~= nil then
    plugin.SetSetting("read_name", sel.Name)
    local name_comp = sel:GetComponent("Name")
    local ok, err = pcall(function() name_comp.Value = "HelloRenamed" end)
    plugin.SetSetting("rename_ok", ok)
    plugin.SetSetting("rename_err", tostring(err))
end

local clicks = 0
studio.Toolbar:AddButton({text = "Hello", tooltip = "Say hi", on_click = function()
    clicks = clicks + 1
    plugin.SetSetting("toolbar_clicks", clicks)
end})
studio.Menus:AddItem({menu = "Plugins", label = "Hello Menu", on_click = function()
    plugin.SetSetting("menu_clicked", true)
end})
studio.Menus:AddItem({menu = "Plugins", label = "Try Write", on_click = function()
    local s = studio.Selection:Get()
    local ok, err = pcall(function() s:GetComponent("Name").Value = "PlayHacked" end)
    plugin.SetSetting("play_write_ok", ok)
    plugin.SetSetting("play_write_err", tostring(err))
end})
local panel = studio.CreatePanel({
    title = "Hello Panel",
    dock = "right",
    content = {
        type = "Column",
        id = "rootcol",
        children = {
            {type = "Label", id = "lbl", text = "Hi"},
            {type = "Button", id = "btn", text = "Click", on_click = function(ev)
                plugin.SetSetting("widget_click", tostring(ev.value))
                plugin.SetSetting("widget_event", tostring(ev.event))
                plugin.SetSetting("widget_widget", tostring(ev.widget))
            end},
            {type = "TextInput", id = "inp", text = "", on_change = function(ev)
                plugin.SetSetting("input_value", tostring(ev.value))
            end}
        }
    },
    on_event = function(ev)
        plugin.SetSetting("panel_event", tostring(ev.event))
        plugin.SetSetting("panel_value", tostring(ev.value))
    end
})
plugin.SetSetting("panel_handle", panel.Handle)

studio.SelectionChanged:Connect(function(id)
    plugin.SetSetting("sig_sel", tostring(id or "nil"))
end)
studio.PlayModeStarted:Once(function(mode)
    plugin.SetSetting("sig_play_start", tostring(mode))
end)
studio.RoomOpened:Connect(function(room)
    plugin.SetSetting("sig_room", type(room))
end)
studio.Notify("hello ready", "info")
studio.Log("hello log line")

function on_play_start(mode)
    plugin.SetSetting("hook_play_start", tostring(mode))
end
function on_play_stop()
    plugin.SetSetting("hook_play_stop", true)
end
function on_room_open(room)
    plugin.SetSetting("hook_room", type(room))
end
function on_room_close()
    plugin.SetSetting("hook_room_close", true)
end

task.spawn(function()
    task.wait(0.05)
    plugin.SetSetting("wait_finished", true)
end)
)LUAU");
            write_plugin_file(src_reader / "plugin.json", R"JSON({
  "id": "headless-reader",
  "name": "Headless Reader",
  "version": "1.0.0",
  "studio_api": "1",
  "entry": "main.luau",
  "capabilities": ["studio_scene_read"]
})JSON");
            write_plugin_file(src_reader / "main.luau", R"LUAU(plugin.SetSetting("reader_loaded", true)
local sel = studio.Selection:Get()
if sel ~= nil then
    plugin.SetSetting("reader_sel_name", sel.Name)
    local ok, err = pcall(function() sel:GetComponent("Name").Value = "Hacked" end)
    plugin.SetSetting("reader_write_ok", ok)
    plugin.SetSetting("reader_write_err", tostring(err))
    local ok2, err2 = pcall(function() studio.Selection:Set(sel) end)
    plugin.SetSetting("reader_sel_ok", ok2)
    plugin.SetSetting("reader_sel_err", tostring(err2))
else
    plugin.SetSetting("reader_no_sel", true)
end
)LUAU");
            write_plugin_file(src_hot / "plugin.json", R"JSON({
  "id": "headless-hot",
  "name": "Headless Hot",
  "version": "1.0.0",
  "studio_api": "1",
  "entry": "main.luau",
  "capabilities": []
})JSON");
            write_plugin_file(src_hot / "main.luau", "plugin.SetSetting(\"hot_tag\", \"v1\")\n");

            auto get_str = [](const crumblt::studio_plugins::PluginInstance* inst, const char* key) -> std::string {
                if (!inst) return {};
                auto it = inst->settings.find(key);
                if (it == inst->settings.end()) return {};
                return it->second.is_string() ? it->second.as_string() : it->second.dump();
            };
            auto get_bool = [](const crumblt::studio_plugins::PluginInstance* inst, const char* key) -> bool {
                if (!inst) return false;
                auto it = inst->settings.find(key);
                return it != inst->settings.end() && it->second.is_bool() && it->second.as_bool();
            };
            auto has_text = [](const std::string& hay, const char* needle) {
                return hay.find(needle) != std::string::npos;
            };

            crumblt::studio_plugins::PluginManager pm;
            std::string perr;
            bool cfg_ok = pm.configure(cfg_dir.string(), "", perr);
            // Invalid package placed directly in the user scope: scan must
            // report it as an error and refuse to enable it.
            write_plugin_file(cfg_dir / "plugins" / "broken" / "plugin.json", R"JSON({"id": "Broken"})JSON");

            // Host hooks (headless stand-ins for Qt dialogs/clipboard/net).
            std::string clip_text = "seed-clip";
            pm.clipboard_set_hook = [&](const std::string& text) { clip_text = text; };
            pm.clipboard_get_hook = [&](std::string& out) { out = clip_text; return true; };
            pm.prompt_hook = [](const std::string&, const std::string&, std::string& out) {
                out = "prompt-answer";
                return true;
            };
            pm.confirm_hook = [](const std::string&, const std::string&) { return 1; };
            pm.network_hook = [](const std::string& url, std::string& body, std::string& err) {
                if (url.find("example.invalid") != std::string::npos) {
                    body = "net-ok";
                    return true;
                }
                err = "network stub refused";
                return false;
            };

            con_selected = entt::null;
            for (auto [entity, n] : con_reg.view<crumblt::ecs::Name>().each()) {
                if (n.value == "Baseplate") { con_selected = entity; break; }
            }
            if (con_selected == entt::null) {
                for (auto [entity, n] : con_reg.view<crumblt::ecs::Name>().each()) {
                    (void)n;
                    con_selected = entity;
                    break;
                }
            }
            std::string expected_sel_name;
            if (con_selected != entt::null) {
                if (auto* sel_nm = con_reg.try_get<crumblt::ecs::Name>(con_selected)) {
                    expected_sel_name = sel_nm->value;
                }
            }
            pm.set_scene(&con_reg, nullptr, nullptr, &con_selected, nullptr);
            con.plugins = &pm;

            std::string ierr;
            bool install_hello = pm.install_plugin(src_hello, false, ierr);
            bool install_reader = pm.install_plugin(src_reader, false, ierr);
            auto* broken = pm.find("broken");
            auto* hello = pm.find("headless-hello");
            auto* reader = pm.find("headless-reader");
            bool scan_ok = cfg_ok && install_hello && install_reader && broken && !broken->package_ok &&
                broken->status == "error" && hello && hello->status == "consent_required" &&
                hello->needs_consent && !hello->enabled && hello->declared.size() == 5 &&
                reader && reader->status == "consent_required" && reader->needs_consent;

            console_clear();
            con.execute("plugins list");
            bool console_list_ok = console_has("headless-hello") && console_has("consent_required") &&
                console_has("broken");
            console_clear();
            con.execute("plugins enable headless-hello");
            bool enable_blocked = console_has("consent required");
            console_clear();
            con.execute("plugins consent headless-hello");
            bool consent_ok = console_has("consent granted for headless-hello");
            console_clear();
            con.execute("plugins enable headless-hello");
            bool enable_ok = console_has("enabled headless-hello");
            hello = pm.find("headless-hello");
            bool hello_running = hello && hello->enabled && hello->status == "enabled" &&
                hello->sandbox != nullptr && hello->panels.size() == 1 && hello->toolbar.size() == 1 &&
                hello->menus.size() == 2 && hello->panels[0].content_json.find("\"btn\"") != std::string::npos;

            bool entry_ok = hello_running && get_bool(hello, "loaded") && get_bool(hello, "has_ui") &&
                get_bool(hello, "has_network") && get_str(hello, "clip_in") == "seed-clip" &&
                clip_text == "hello-clip" && get_str(hello, "clip_out") == "hello-clip" &&
                get_str(hello, "prompt") == "prompt-answer" && get_bool(hello, "confirm") &&
                get_str(hello, "theme_bg") == "#1e1f22" && get_bool(hello, "http_ok") &&
                get_str(hello, "http_body") == "net-ok" && !expected_sel_name.empty() &&
                get_str(hello, "read_name") == expected_sel_name && get_bool(hello, "rename_ok");
            bool rename_ok = false;
            if (con_selected != entt::null) {
                if (auto* nm = con_reg.try_get<crumblt::ecs::Name>(con_selected)) {
                    rename_ok = nm->value == "HelloRenamed";
                }
            }
            const std::string notifications = pm.handle_command("plugins notifications");
            const std::string logs_out = pm.handle_command("plugins logs headless-hello");
            bool notify_log_ok = has_text(notifications, "headless-hello: hello ready") &&
                has_text(logs_out, "hello log line");

            bool ui_events_ok = false;
            {
                bool tb_ok = pm.trigger_ui_click("headless-hello", hello->toolbar[0].handle);
                bool menu_ok = pm.trigger_ui_click("headless-hello", hello->menus[0].handle);
                bool btn_ok = pm.trigger_widget_event("headless-hello", hello->panels[0].handle, "btn",
                                                      "click", "\"clicked!\"");
                bool inp_ok = pm.trigger_widget_event("headless-hello", hello->panels[0].handle, "inp",
                                                      "change", "\"typed\"");
                bool panel_ok = pm.trigger_panel_event("headless-hello", hello->panels[0].handle,
                                                       "custom", "42");
                hello = pm.find("headless-hello");
                ui_events_ok = tb_ok && menu_ok && btn_ok && inp_ok && panel_ok &&
                    get_str(hello, "toolbar_clicks") == "1" && get_bool(hello, "menu_clicked") &&
                    get_str(hello, "widget_click") == "clicked!" &&
                    get_str(hello, "widget_event") == "click" &&
                    get_str(hello, "widget_widget") == "btn" &&
                    get_str(hello, "input_value") == "typed" &&
                    get_str(hello, "panel_event") == "custom" &&
                    get_str(hello, "panel_value") == "42";
            }

            // Read-only plugin: scene reads work, writes/selection are denied
            // with ERR_CAPABILITY and never mutate the scene.
            console_clear();
            con.execute("plugins consent headless-reader");
            console_clear();
            con.execute("plugins enable headless-reader");
            reader = pm.find("headless-reader");
            std::string sel_name_after;
            if (con_selected != entt::null) {
                if (auto* nm = con_reg.try_get<crumblt::ecs::Name>(con_selected)) sel_name_after = nm->value;
            }
            bool reader_ok = reader && reader->enabled && get_bool(reader, "reader_loaded") &&
                get_str(reader, "reader_sel_name") == "HelloRenamed" &&
                !get_bool(reader, "reader_write_ok") &&
                has_text(get_str(reader, "reader_write_err"), "ERR_CAPABILITY") &&
                !get_bool(reader, "reader_sel_ok") &&
                has_text(get_str(reader, "reader_sel_err"), "ERR_CAPABILITY") &&
                sel_name_after == "HelloRenamed";

            // Play Mode: hooks/signals fire and scene writes are blocked.
            pm.notify_play_started("play");
            hello = pm.find("headless-hello");
            bool play_start_ok = get_str(hello, "hook_play_start") == "play" &&
                get_str(hello, "sig_play_start") == "play";
            bool try_write_cb = pm.trigger_ui_click("headless-hello", hello->menus[1].handle);
            hello = pm.find("headless-hello");
            bool play_block_ok = try_write_cb && !get_bool(hello, "play_write_ok") &&
                has_text(get_str(hello, "play_write_err"), "ERR_CAPABILITY");
            pm.notify_play_stopped();
            hello = pm.find("headless-hello");
            bool play_stop_ok = get_bool(hello, "hook_play_stop");

            con_selected = entt::null;
            pm.notify_selection_changed();
            hello = pm.find("headless-hello");
            bool sig_sel_ok = get_str(hello, "sig_sel") == "nil";
            pm.notify_room_opened("{\"name\":\"HeadlessRoom\"}");
            hello = pm.find("headless-hello");
            bool room_open_ok = get_str(hello, "hook_room") == "table" &&
                get_str(hello, "sig_room") == "table";
            pm.notify_room_closed();
            hello = pm.find("headless-hello");
            bool room_close_ok = get_bool(hello, "hook_room_close");

            // Disabling unloads the sandbox and cancels pending task.wait.
            std::string derr;
            bool disable_ok = pm.disable_plugin("headless-hello", derr);
            pm.tick(0.25);
            pm.tick(0.25);
            hello = pm.find("headless-hello");
            bool unload_ok = disable_ok && hello && !hello->enabled && hello->sandbox == nullptr &&
                hello->status == "disabled" && !get_bool(hello, "wait_finished");

            // Dev hot reload: directory installs are dev packages; editing the
            // installed entry triggers one debounced reload keeping the last
            // good instance on failure (success path checked here).
            bool dev_install_ok = pm.install_plugin(src_hot, false, ierr);
            auto* hot = pm.find("headless-hot");
            bool hot_enabled = hot && hot->enabled && hot->status == "enabled" && hot->dev &&
                get_str(hot, "hot_tag") == "v1";
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            pm.tick(0.016);
            write_plugin_file(cfg_dir / "plugins" / "headless-hot" / "main.luau",
                              "plugin.SetSetting(\"hot_tag\", \"v2\")\n");
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            pm.tick(0.016);
            std::this_thread::sleep_for(std::chrono::milliseconds(350));
            pm.tick(0.016);
            hot = pm.find("headless-hot");
            bool hot_reload_ok = hot && hot->enabled && hot->status == "enabled" &&
                get_str(hot, "hot_tag") == "v2";

            // Deterministic packaging + zip install (non-dev, hash verified).
            const fs::path zip_path = plugin_tmp / "reader.crumblt-plugin";
            const std::string pkg_out = pm.handle_command(
                "plugins package \"" + src_reader.string() + "\" \"" + zip_path.string() + "\"");
            bool package_ok = pkg_out.rfind("packaged ", 0) == 0 && fs::exists(zip_path);
            bool zip_install_ok = pm.install_plugin(zip_path, false, ierr);
            auto* reader2 = pm.find("headless-reader");
            bool zip_record_ok = reader2 && !reader2->dev && reader2->package_ok &&
                reader2->enabled && reader2->status == "enabled";

            // Modified non-dev package must be refused on rescan.
            write_plugin_file(cfg_dir / "plugins" / "headless-reader" / "main.luau",
                              "plugin.SetSetting(\"tamper\", true)\n");
            pm.scan();
            auto* reader3 = pm.find("headless-reader");
            bool tamper_ok = reader3 && !reader3->package_ok && reader3->status == "error" &&
                has_text(reader3->last_error, "hash mismatch");

            std::string rerr;
            bool remove_ok = pm.remove_plugin("headless-hot", rerr) &&
                pm.find("headless-hot") == nullptr &&
                !fs::exists(cfg_dir / "plugins" / "headless-hot");

            pm.shutdown();
            con.plugins = nullptr;
            std::error_code cleanup_ec;
            fs::remove_all(plugin_tmp, cleanup_ec);

            plugin_ok = scan_ok && console_list_ok && enable_blocked && consent_ok && enable_ok &&
                hello_running && entry_ok && rename_ok && notify_log_ok && ui_events_ok &&
                reader_ok && play_start_ok && play_block_ok && play_stop_ok && sig_sel_ok &&
                room_open_ok && room_close_ok && unload_ok && dev_install_ok && hot_enabled &&
                hot_reload_ok && package_ok && zip_install_ok && zip_record_ok && tamper_ok &&
                remove_ok;
            std::cout << "[Studio] Plugins: " << (plugin_ok ? "ok" : "FAIL")
                      << " (scan=" << scan_ok << " list=" << console_list_ok
                      << " enable_blocked=" << enable_blocked << " consent=" << consent_ok
                      << " enable=" << enable_ok << " running=" << hello_running
                      << " entry=" << entry_ok << " rename=" << rename_ok
                      << " notify_log=" << notify_log_ok << " ui=" << ui_events_ok
                      << " reader=" << reader_ok << " play_start=" << play_start_ok
                      << " play_block=" << play_block_ok << " play_stop=" << play_stop_ok
                      << " sig_sel=" << sig_sel_ok << " room_open=" << room_open_ok
                      << " room_close=" << room_close_ok << " unload=" << unload_ok
                      << " dev_install=" << dev_install_ok << " hot=" << hot_enabled
                      << " hot_reload=" << hot_reload_ok << " package=" << package_ok
                      << " zip_install=" << zip_install_ok << " zip_record=" << zip_record_ok
                      << " tamper=" << tamper_ok << " remove=" << remove_ok << ").\n";
        }

        const bool inspection_ok = space_ok && entities_ok && inspect_ok && select_ok && focus_ok && gizmo_ok;
        const bool editing_ok = spawn_ok && move_ok && rotate_ok && scale_ok && rename_ok &&
            attach_ok && detach_ok && confirm_required && delete_ok;
        const bool script_ok = validate_script_ok && load_script_ok && script_info_ok &&
            attach_script_ok && tick_ok && reload_ok && detach_script_ok && unload_ok &&
            luau_validate_ok && luau_attach_ok && luau_tick_ok;
        console_clear();
        // Save accepts any folder (choosable save folder); the hard guard is
        // the .json extension.
        con.execute("save \"../crumblt_console_escape_test.txt\"");
        const bool save_traversal_blocked =
            !fs::exists("../crumblt_console_escape_test.txt", ec) && console_has("Save blocked");
        const bool path_guard_ok =
            !is_safe_subpath("rooms", "rooms/../evil.json", { ".json" }) &&
            !is_safe_subpath("scripts", "../evil.wat", { ".wat" }) &&
            is_safe_subpath("rooms", "rooms/ok.json", { ".json" });
        const bool safety_ok = json_ok && nan_ok && room_validate_ok && save_ok && load_ok &&
            version_ok && help_ok && alias_ok && diagnostics_ok &&
            save_traversal_blocked && path_guard_ok;
        std::cout << "[Studio] Developer console: inspection=" << (inspection_ok ? "ok" : "FAIL")
                  << ", editing=" << (editing_ok ? "ok" : "FAIL")
                  << ", script=" << (script_ok ? "ok" : "FAIL")
                  << ", safety/tools=" << (safety_ok ? "ok" : "FAIL") << ".\n";
    }

    std::cout << "[Studio] Viewport, Hierarchy & Inspector UI rendered successfully in headless mode.\n";
    ImGui::DestroyContext();
    std::cout << "[Studio] Headless verification complete.\n";
    return 0;

    return 0;
}
} // namespace crumblt::studio_headless
