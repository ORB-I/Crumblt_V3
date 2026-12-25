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
#include <unordered_map>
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
#include "crumblt/core/physics.hpp"
#include "crumblt/core/identity.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/auth.hpp"
#include "crumblt/core/json.hpp"
#include "crumblt/core/http_client.hpp"

#include "join_menu.hpp"

namespace {
    std::atomic<bool> g_running{true};

    void signal_handler(int signal) {
        if (signal == SIGINT || signal == SIGTERM) {
            std::cout << "\n[Client] Disconnecting...\n";
            g_running = false;
        }
    }

    // Windows' default 15.625 ms timer quantum turns a 16 ms sleep into a
    // 16/31 ms sawtooth and a 50 ms tick into ~47/78 ms. Request 1 ms timer
    // resolution for the lifetime of the process so absolute sleep_until
    // deadlines are honored.
    struct TimerResolutionGuard {
#ifdef _WIN32
        bool active{false};
        TimerResolutionGuard() { active = (timeBeginPeriod(1) == TIMERR_NOERROR); }
        ~TimerResolutionGuard() { if (active) timeEndPeriod(1); }
#endif
    };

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

    crumblt::math::Quat nlerp_rotation(const crumblt::math::Quat& a,
                                       const crumblt::math::Quat& b, float t) {
        crumblt::math::Quat bb = b;
        const float dot = a.x * bb.x + a.y * bb.y + a.z * bb.z + a.w * bb.w;
        if (dot < 0.0f) {
            bb.x = -bb.x;
            bb.y = -bb.y;
            bb.z = -bb.z;
            bb.w = -bb.w;
        }
        crumblt::math::Quat out(
            a.x + (bb.x - a.x) * t,
            a.y + (bb.y - a.y) * t,
            a.z + (bb.z - a.z) * t,
            a.w + (bb.w - a.w) * t);
        const float len = std::sqrt(out.x * out.x + out.y * out.y +
                                    out.z * out.z + out.w * out.w);
        if (len > 1e-8f) {
            out.x /= len;
            out.y /= len;
            out.z /= len;
            out.w /= len;
        } else {
            out = crumblt::math::Quat::identity();
        }
        return out;
    }
}

// OpenGL 3D Render Helpers
static void setup_perspective(float fov_deg, float aspect, float near_z, float far_z) {
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    float fov_rad = fov_deg * (3.1415926535f / 180.0f);
    float top = near_z * std::tan(fov_rad * 0.5f);
    float bottom = -top;
    float right = top * aspect;
    float left = -right;
    glFrustum(left, right, bottom, top, near_z, far_z);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
}

// Imported glTF/GLB models referenced by room entities (mesh_asset paths).
struct ClientModelAsset {
    bool loaded{false};
    crumblt::assets::ModelData data;
    std::vector<unsigned int> gl_textures;
    std::string error;
};

static std::unordered_map<std::string, ClientModelAsset> g_client_models;

static unsigned int client_upload_texture(const crumblt::assets::TextureData& texture) {
    if (texture.width <= 0 || texture.height <= 0 || texture.rgba.empty()) return 0;
    GLuint id = 0;
    glGenTextures(1, &id);
    glBindTexture(GL_TEXTURE_2D, id);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, texture.width, texture.height, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, texture.rgba.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    return static_cast<unsigned int>(id);
}

// Fixed-function lights for imported glTF/GLB meshes, defined in eye space so
// the shading rig follows the camera. Call while modelview is identity.
static void setup_client_lighting() {
    const GLfloat model_ambient[4] = {0.14f, 0.15f, 0.17f, 1.0f};
    glLightModelfv(GL_LIGHT_MODEL_AMBIENT, model_ambient);

    const GLfloat zero[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    const GLfloat key_pos[4] = {-0.45f, 0.65f, 1.0f, 0.0f};
    const GLfloat key_ambient[4] = {0.16f, 0.17f, 0.19f, 1.0f};
    const GLfloat key_diffuse[4] = {0.82f, 0.82f, 0.80f, 1.0f};
    glLightfv(GL_LIGHT0, GL_POSITION, key_pos);
    glLightfv(GL_LIGHT0, GL_AMBIENT, key_ambient);
    glLightfv(GL_LIGHT0, GL_DIFFUSE, key_diffuse);
    glLightfv(GL_LIGHT0, GL_SPECULAR, zero);

    const GLfloat fill_pos[4] = {0.75f, -0.10f, 0.45f, 0.0f};
    const GLfloat fill_diffuse[4] = {0.22f, 0.24f, 0.28f, 1.0f};
    glLightfv(GL_LIGHT1, GL_POSITION, fill_pos);
    glLightfv(GL_LIGHT1, GL_AMBIENT, zero);
    glLightfv(GL_LIGHT1, GL_DIFFUSE, fill_diffuse);
    glLightfv(GL_LIGHT1, GL_SPECULAR, zero);

    glEnable(GL_LIGHT0);
    glEnable(GL_LIGHT1);
    glEnable(GL_NORMALIZE);
    glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE);
    glShadeModel(GL_SMOOTH);
}

static ClientModelAsset* get_client_model(const std::string& path) {
    auto it = g_client_models.find(path);
    if (it != g_client_models.end()) return &it->second;
    ClientModelAsset asset;
    asset.loaded = crumblt::assets::load_gltf(path, asset.data, asset.error);
    if (!asset.loaded) {
        std::cerr << "[Client] Could not load model asset '" << path << "': " << asset.error << "\n";
    } else {
        asset.gl_textures.assign(asset.data.textures.size(), 0);
    }
    auto inserted = g_client_models.emplace(path, std::move(asset));
    return &inserted.first->second;
}

static void draw_loaded_client_model(ClientModelAsset& asset, const crumblt::ecs::Mesh& mesh) {
    // Light imported meshes with their glTF vertex normals; built-in
    // primitives keep their hand-painted per-face colors without lighting.
    glEnable(GL_LIGHTING);
    glEnable(GL_COLOR_MATERIAL);
    // A standalone texture assigned in Studio (material_id = assets/textures/...) overrides the glTF material.
    static std::unordered_map<std::string, unsigned int> override_textures;
    unsigned int override_texture_id = 0;
    if (!mesh.material_id.empty() && crumblt::assets::is_texture_path(mesh.material_id)) {
        auto it = override_textures.find(mesh.material_id);
        if (it == override_textures.end()) {
            crumblt::assets::TextureData texture;
            std::string error;
            unsigned int id = 0;
            if (crumblt::assets::load_texture(mesh.material_id, texture, error)) {
                id = client_upload_texture(texture);
            } else {
                std::cerr << "[Client] Could not load texture '" << mesh.material_id << "': " << error << "\n";
            }
            it = override_textures.emplace(mesh.material_id, id).first;
        }
        override_texture_id = it->second;
    }
    for (const auto& part : asset.data.meshes) {
        crumblt::math::Vec3 base_color(1.0f, 1.0f, 1.0f);
        int texture_index = -1;
        if (part.material_index >= 0 &&
            static_cast<size_t>(part.material_index) < asset.data.materials.size()) {
            base_color = asset.data.materials[static_cast<size_t>(part.material_index)].base_color;
            texture_index = asset.data.materials[static_cast<size_t>(part.material_index)].texture_index;
        }
        unsigned int texture_id = override_texture_id;
        if (texture_id == 0 && texture_index >= 0 &&
            static_cast<size_t>(texture_index) < asset.data.textures.size() &&
            static_cast<size_t>(texture_index) < asset.gl_textures.size()) {
            if (asset.gl_textures[static_cast<size_t>(texture_index)] == 0) {
                asset.gl_textures[static_cast<size_t>(texture_index)] =
                    client_upload_texture(asset.data.textures[static_cast<size_t>(texture_index)]);
            }
            texture_id = asset.gl_textures[static_cast<size_t>(texture_index)];
        }
        if (texture_id != 0) {
            glEnable(GL_TEXTURE_2D);
            glBindTexture(GL_TEXTURE_2D, texture_id);
        } else {
            glDisable(GL_TEXTURE_2D);
        }
        glColor3f(base_color.x * mesh.tint_color.x,
                  base_color.y * mesh.tint_color.y,
                  base_color.z * mesh.tint_color.z);
        glBegin(GL_TRIANGLES);
        for (uint32_t index : part.indices) {
            if (index >= part.vertices.size()) continue;
            const auto& vertex = part.vertices[index];
            glNormal3f(vertex.normal.x, vertex.normal.y, vertex.normal.z);
            if (texture_id != 0) glTexCoord2f(vertex.u, vertex.v);
            glVertex3f(vertex.position.x, vertex.position.y, vertex.position.z);
        }
        glEnd();
        if (texture_id != 0) {
            glBindTexture(GL_TEXTURE_2D, 0);
            glDisable(GL_TEXTURE_2D);
        }
    }
    glDisable(GL_COLOR_MATERIAL);
    glDisable(GL_LIGHTING);
}

static void draw_grid(float size = 15.0f, float step = 1.0f) {
    glBegin(GL_LINES);
    glColor3f(0.22f, 0.25f, 0.32f);
    for (float i = -size; i <= size; i += step) {
        glVertex3f(i, 0.0f, -size);
        glVertex3f(i, 0.0f, size);
        glVertex3f(-size, 0.0f, i);
        glVertex3f(size, 0.0f, i);
    }
    glEnd();
}

static void draw_cube(float s = 1.0f, float r = 0.85f, float g = 0.55f, float b = 0.25f) {
    float h = s * 0.5f;
    glBegin(GL_QUADS);
    // Front face
    glColor3f(r, g, b);
    glVertex3f(-h, -h,  h);
    glVertex3f( h, -h,  h);
    glVertex3f( h,  h,  h);
    glVertex3f(-h,  h,  h);

    // Back face
    glColor3f(r * 0.7f, g * 0.7f, b * 0.7f);
    glVertex3f(-h, -h, -h);
    glVertex3f(-h,  h, -h);
    glVertex3f( h,  h, -h);
    glVertex3f( h, -h, -h);

    // Top face
    glColor3f(r * 1.15f, g * 1.15f, b * 1.15f);
    glVertex3f(-h,  h, -h);
    glVertex3f(-h,  h,  h);
    glVertex3f( h,  h,  h);
    glVertex3f( h,  h, -h);

    // Bottom face
    glColor3f(r * 0.5f, g * 0.5f, b * 0.5f);
    glVertex3f(-h, -h, -h);
    glVertex3f( h, -h, -h);
    glVertex3f( h, -h,  h);
    glVertex3f(-h, -h,  h);

    // Right face
    glColor3f(r * 0.9f, g * 0.9f, b * 0.9f);
    glVertex3f( h, -h, -h);
    glVertex3f( h,  h, -h);
    glVertex3f( h,  h,  h);
    glVertex3f( h, -h,  h);

    // Left face
    glColor3f(r * 0.8f, g * 0.8f, b * 0.8f);
    glVertex3f(-h, -h, -h);
    glVertex3f(-h, -h,  h);
    glVertex3f(-h,  h,  h);
    glVertex3f(-h,  h, -h);
    glEnd();
}

// Draws a vertical capsule centered on the entity transform. The height is
// tip-to-tip (capsule total height), matching crumblt::physics::kCapsuleHeight.
static void draw_capsule(float radius = crumblt::physics::kCapsuleRadius,
                         float height = crumblt::physics::kCapsuleHeight,
                         float r = 0.2f, float g = 0.85f, float b = 0.45f) {
    int segments = 16;
    const float half_h = std::max(0.0f, height * 0.5f - radius);

    // Body cylinder
    glBegin(GL_QUAD_STRIP);
    for (int i = 0; i <= segments; ++i) {
        float theta = static_cast<float>(i) * 2.0f * 3.14159265f / static_cast<float>(segments);
        float cx = std::cos(theta) * radius;
        float cz = std::sin(theta) * radius;
        float shade = 0.7f + 0.3f * std::cos(theta);
        glColor3f(r * shade, g * shade, b * shade);
        glVertex3f(cx, half_h, cz);
        glVertex3f(cx, -half_h, cz);
    }
    glEnd();

    // Top cap
    glBegin(GL_TRIANGLE_FAN);
    glColor3f(r * 1.15f, g * 1.15f, b * 1.15f);
    glVertex3f(0.0f, half_h + radius, 0.0f);
    for (int i = 0; i <= segments; ++i) {
        float theta = static_cast<float>(i) * 2.0f * 3.14159265f / static_cast<float>(segments);
        glVertex3f(std::cos(theta) * radius, half_h, std::sin(theta) * radius);
    }
    glEnd();

    // Bottom cap
    glBegin(GL_TRIANGLE_FAN);
    glColor3f(r * 0.5f, g * 0.5f, b * 0.5f);
    glVertex3f(0.0f, -half_h - radius, 0.0f);
    for (int i = segments; i >= 0; --i) {
        float theta = static_cast<float>(i) * 2.0f * 3.14159265f / static_cast<float>(segments);
        glVertex3f(std::cos(theta) * radius, -half_h, std::sin(theta) * radius);
    }
    glEnd();
}

static void apply_rotation(const crumblt::math::Quat& q) {
    float w = std::max(-1.0f, std::min(1.0f, q.w));
    float angle_rad = 2.0f * std::acos(w);
    float s = std::sqrt(std::max(0.0f, 1.0f - w * w));
    if (s > 0.0001f && angle_rad > 0.0001f) {
        float angle_deg = angle_rad * (180.0f / 3.1415926535f);
        glRotatef(angle_deg, q.x / s, q.y / s, q.z / s);
    }
}

static void draw_pyramid(float size = 1.0f, float r = 0.85f, float g = 0.25f, float b = 0.85f) {
    float h = size * 0.5f;
    float top_y = size * 0.7f;
    glBegin(GL_TRIANGLES);
    // Front
    glColor3f(r, g, b);
    glVertex3f(0.0f, top_y, 0.0f);
    glVertex3f(-h, -h, h);
    glVertex3f(h, -h, h);
    // Right
    glColor3f(r * 0.85f, g * 0.85f, b * 0.85f);
    glVertex3f(0.0f, top_y, 0.0f);
    glVertex3f(h, -h, h);
    glVertex3f(h, -h, -h);
    // Back
    glColor3f(r * 0.7f, g * 0.7f, b * 0.7f);
    glVertex3f(0.0f, top_y, 0.0f);
    glVertex3f(h, -h, -h);
    glVertex3f(-h, -h, -h);
    // Left
    glColor3f(r * 0.9f, g * 0.9f, b * 0.9f);
    glVertex3f(0.0f, top_y, 0.0f);
    glVertex3f(-h, -h, -h);
    glVertex3f(-h, -h, h);
    glEnd();
}

static void draw_orb(float radius = 0.45f, float r = 0.2f, float g = 0.75f, float b = 0.95f) {
    int slices = 12;
    int stacks = 8;
    for (int i = 0; i < stacks; ++i) {
        float lat0 = 3.14159265f * (-0.5f + static_cast<float>(i) / stacks);
        float z0 = std::sin(lat0);
        float zr0 = std::cos(lat0);

        float lat1 = 3.14159265f * (-0.5f + static_cast<float>(i + 1) / stacks);
        float z1 = std::sin(lat1);
        float zr1 = std::cos(lat1);

        glBegin(GL_QUAD_STRIP);
        for (int j = 0; j <= slices; ++j) {
            float lng = 2.0f * 3.14159265f * static_cast<float>(j) / slices;
            float x = std::cos(lng);
            float y = std::sin(lng);
            float shade = 0.7f + 0.3f * x;
            glColor3f(r * shade, g * shade, b * shade);
            glVertex3f(radius * x * zr0, radius * y * zr0, radius * z0);
            glVertex3f(radius * x * zr1, radius * y * zr1, radius * z1);
        }
        glEnd();
    }
}

static void send_chat_message(ENetPeer* peer, ENetHost* client, const std::string& sender, const std::string& text) {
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
                              bool jump = false, int64_t sent_ms = 0, uint64_t seq = 0) {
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
    std::string json_str = msg.dump();
    ENetPacket* p = enet_packet_create(json_str.data(), json_str.size() + 1, ENET_PACKET_FLAG_RELIABLE);
    enet_peer_send(peer, 0, p);
    enet_host_flush(client);
}

static void send_resync_request(ENetPeer* peer, ENetHost* client, uint32_t entity_id, uint64_t have_tick) {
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
// Join protocol / session lifecycle helpers
// ============================================================================

struct SessionState {
    ENetHost* host = nullptr;
    ENetPeer* peer = nullptr;
    std::string ip;
    uint16_t port = 0;
    std::string ws_url;
    std::string room_id;
    std::string resolved_room_id;
    std::string username;
    std::string token;
    std::string user_id;
    uint32_t entity_id = 0;
    int players = 0;
    int max_occupants = 0;
    enum class Phase { Connecting, AwaitingAccept, AwaitingSnapshot, Joined, Failed };
    Phase phase = Phase::Connecting;
    std::string error;
    std::chrono::steady_clock::time_point phase_start{std::chrono::steady_clock::now()};
    bool connected = false;
    bool accepted = false;
    bool rejected = false;
    bool disconnected = false;
    bool has_snapshot = false;
    crumblt::Registry registry;
    crumblt::WorldSnapshot snapshot;
    int received_count = 0;
    int dropped_count = 0;
    int processed_count = 0;
};

static void fail_session(SessionState& session, const std::string& error) {
    if (session.phase == SessionState::Phase::Joined ||
        session.phase == SessionState::Phase::Failed) {
        return;
    }
    session.phase = SessionState::Phase::Failed;
    session.error = error;
}

static void teardown_connection(SessionState& session, bool graceful) {
    if (session.host) {
        ENetPeer* peer = session.peer;
        if (peer && graceful &&
            (peer->state == ENET_PEER_STATE_CONNECTED ||
             peer->state == ENET_PEER_STATE_DISCONNECTING)) {
            enet_peer_disconnect(peer, 0);
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(250);
            while (peer->state != ENET_PEER_STATE_DISCONNECTED &&
                   peer->state != ENET_PEER_STATE_ZOMBIE &&
                   std::chrono::steady_clock::now() < deadline) {
                ENetEvent event;
                const int rc = enet_host_service(session.host, &event, 10);
                if (rc > 0) {
                    if (event.type == ENET_EVENT_TYPE_RECEIVE) {
                        enet_packet_destroy(event.packet);
                    } else if (event.type == ENET_EVENT_TYPE_DISCONNECT) {
                        break;
                    }
                }
            }
        }
        if (peer) enet_peer_disconnect_now(peer, 0);
        enet_host_flush(session.host);
        enet_host_destroy(session.host);
    }
    session.host = nullptr;
    session.peer = nullptr;
    session.connected = false;
}

static std::string g_join_bearer;

static bool begin_connection(SessionState& session,
                             const std::string& ip,
                             uint16_t port,
                             const std::string& token,
                             const std::string& username,
                             const std::string& requested_room,
                             const std::string& ws_url,
                             std::string& error) {
    teardown_connection(session, false);
    session = SessionState{};
    std::string target_url = ws_url;
    if (target_url.empty()) {
        target_url = "ws://" + (ip.empty() ? std::string(crumblt::io::kLoopbackHost) : ip) + ":" +
                     std::to_string(port) + "/";
    }
    const bool ws_scheme = target_url.rfind("ws://", 0) == 0;
    const bool wss_scheme = target_url.rfind("wss://", 0) == 0;
    {
        std::string url_error;
        crumblt::http::SecureUrlPolicy policy;
#ifdef CRUMBLT_ALLOW_PLAINTEXT_REMOTE
        policy.allow_plaintext_remote = true;
#endif
        if (ws_scheme && !crumblt::http::validate_secure_url(target_url, false, policy, url_error)) {
            error = url_error;
            return false;
        }
    }
    if (!ws_scheme && !wss_scheme) {
        error = "invalid WebSocket join URL: " + target_url;
        return false;
    }
    ENetHost* host = enet_host_create(nullptr, 1, 2, 0, 0);
    if (!host) {
        error = "failed to create network client host";
        return false;
    }
    ENetAddress address{};
    // net_ws dials the hostname/SNI and TLS mode from the configured URL, so
    // the legacy numeric address only needs to be a non-zero placeholder.
    address.host = 0x7f000001u;
    address.port = port;
    enet_ws_set_url(target_url);
    enet_ws_set_bearer_token(g_join_bearer.empty() ? token : g_join_bearer);
    ENetPeer* peer = enet_host_connect(host, &address, 2, 0);
    if (!peer) {
        enet_host_destroy(host);
        error = std::string(wss_scheme ? "could not open secure WebSocket (wss) connection to "
                                       : "could not open WebSocket connection to ") + target_url;
        return false;
    }
    session.host = host;
    session.peer = peer;
    session.ip = ip;
    session.port = port;
    session.ws_url = target_url;
    session.room_id = requested_room;
    session.token = token;
    session.username = username;
    session.phase = SessionState::Phase::Connecting;
    session.phase_start = std::chrono::steady_clock::now();
    return true;
}

static void send_join_request(ENetPeer* peer, ENetHost* host,
                              const std::string& token, const std::string& username) {
    using crumblt::json::Value;
    Value req = Value::make_object();
    req["type"] = Value::make_string("join_request");
    req["token"] = Value::make_string(token);
    if (!g_join_bearer.empty()) req["bearer_token"] = Value::make_string(g_join_bearer);
    req["username"] = Value::make_string(username);
    const std::string out = req.dump();
    ENetPacket* packet = enet_packet_create(out.data(), out.size() + 1, ENET_PACKET_FLAG_RELIABLE);
    enet_peer_send(peer, 0, packet);
    enet_host_flush(host);
}

static void handle_handshake_event(SessionState& session, const ENetEvent& event,
                                   const std::string& log_name) {
    using crumblt::json::Value;
    if (event.type == ENET_EVENT_TYPE_CONNECT) {
        session.connected = true;
        session.phase = SessionState::Phase::AwaitingAccept;
        session.phase_start = std::chrono::steady_clock::now();
        std::cout << "[" << log_name << "] Join state: connected to "
                  << (session.ws_url.empty() ? (session.ip + ":" + std::to_string(session.port))
                                             : session.ws_url)
                  << "; waiting for join acceptance\n";
        send_join_request(session.peer, session.host, session.token, session.username);
    } else if (event.type == ENET_EVENT_TYPE_RECEIVE) {
        std::string payload(reinterpret_cast<char*>(event.packet->data), event.packet->dataLength);
        while (!payload.empty() && payload.back() == '\0') payload.pop_back();
        enet_packet_destroy(event.packet);
        Value root;
        std::string parse_error;
        if (!Value::parse(payload, root, parse_error) || !root.is_object()) return;
        const std::string type = root["type"].as_string();
        if (type == "join_accepted") {
            if (session.phase == SessionState::Phase::AwaitingAccept) {
                session.accepted = true;
                session.user_id = root["user_id"].as_string();
                const int64_t eid = root["entity_id"].as_int64(0);
                session.entity_id = (eid > 0 && eid <= 0xffffffffLL)
                    ? static_cast<uint32_t>(eid) : 0;
                session.players = static_cast<int>(root["players"].as_int64(0));
                session.max_occupants = static_cast<int>(root["max_occupants"].as_int64(0));
                session.resolved_room_id = root["room_id"].as_string();
                const std::string accepted_name = root["username"].as_string();
                if (!accepted_name.empty()) session.username = accepted_name;
                session.phase = SessionState::Phase::AwaitingSnapshot;
                session.phase_start = std::chrono::steady_clock::now();
                std::cout << "[" << log_name << "] Join state: accepted as "
                          << session.user_id << " (entity " << session.entity_id
                          << ", room " << session.resolved_room_id
                          << ", players " << session.players << "/" << session.max_occupants
                          << "); waiting for snapshot\n";
            }
        } else if (type == "join_rejected") {
            session.rejected = true;
            const std::string reason = root["reason"].as_string();
            fail_session(session, "join rejected: " + reason);
            std::cerr << "[" << log_name << "] Join rejected: " << reason << "\n";
        } else if (type == "snapshot") {
            if (session.accepted && session.phase == SessionState::Phase::AwaitingSnapshot) {
                crumblt::WorldSnapshot incoming;
                if (crumblt::WorldSnapshot::from_json(payload, incoming)) {
                    session.snapshot = incoming;
                    session.snapshot.apply_to(session.registry);
                    session.has_snapshot = true;
                    session.processed_count = 1;
                    if (session.resolved_room_id.empty()) {
                        session.resolved_room_id = session.snapshot.room_name;
                    }
                    session.phase = SessionState::Phase::Joined;
                    session.phase_start = std::chrono::steady_clock::now();
                    std::cout << "[" << log_name << "] Join state: joined space room="
                              << session.resolved_room_id << " user_id=" << session.user_id
                              << " entity_id=" << session.entity_id
                              << " entities=" << session.snapshot.entities.size() << "\n";
                }
            }
        }
    } else if (event.type == ENET_EVENT_TYPE_DISCONNECT) {
        session.disconnected = true;
        fail_session(session, "connection closed before join completed");
        std::cerr << "[" << log_name << "] Disconnected before join completed.\n";
    }
}

static void update_handshake_timeout(SessionState& session) {
    if (session.phase == SessionState::Phase::Joined ||
        session.phase == SessionState::Phase::Failed) {
        return;
    }
    const double elapsed = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - session.phase_start).count();
    if (session.phase == SessionState::Phase::Connecting && elapsed > 5.0) {
        fail_session(session, "connection timed out (" + (session.ws_url.empty()
            ? (session.ip + ":" + std::to_string(session.port)) : session.ws_url) + ")");
    } else if (session.phase == SessionState::Phase::AwaitingAccept && elapsed > 5.0) {
        fail_session(session, "timed out waiting for join acceptance");
    } else if (session.phase == SessionState::Phase::AwaitingSnapshot && elapsed > 6.0) {
        fail_session(session, "timed out waiting for initial snapshot");
    }
}

static bool blocking_connect_and_join(SessionState& session,
                                      const std::string& ip,
                                      uint16_t port,
                                      const std::string& token,
                                      const std::string& username,
                                      const std::string& requested_room,
                                      const std::string& ws_url,
                                      const std::string& log_name,
                                      std::string& error) {
    if (!begin_connection(session, ip, port, token, username, requested_room, ws_url, error)) {
        return false;
    }
    std::cout << "[" << log_name << "] Join state: connecting to "
              << (session.ws_url.empty() ? (ip + ":" + std::to_string(port)) : session.ws_url)
              << "\n";
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (session.phase != SessionState::Phase::Joined &&
           session.phase != SessionState::Phase::Failed &&
           std::chrono::steady_clock::now() < deadline) {
        ENetEvent event;
        const int rc = enet_host_service(session.host, &event, 15);
        if (rc > 0) {
            handle_handshake_event(session, event, log_name);
        } else if (rc < 0) {
            fail_session(session, "network error during join");
        }
        update_handshake_timeout(session);
    }
    if (session.phase != SessionState::Phase::Joined) {
        error = session.error.empty() ? "join failed" : session.error;
        teardown_connection(session, false);
        return false;
    }
    return true;
}

// ============================================================================
// Authoritative world loop (shared by GUI and headless modes)
// ============================================================================

struct WorldParams {
    bool headless{true};
    SDL_Window* window{nullptr};
    SDL_GLContext gl_context{nullptr};
    int win_width{1024};
    int win_height{768};
    std::string client_name;
    std::string initial_chat;
    bool simulate_wasd{false};
    int duration_seconds{-1};
    int max_packets{-1};
    float simulated_loss_rate{0.10f};
    bool latency_probe{false};
};

enum class WorldExit {
    Quit,
    LeaveToMenu
};

static WorldExit run_world_loop(SessionState& session, WorldParams& params) {
    using crumblt::json::Value;
    ENetHost* client = session.host;
    ENetPeer* peer = session.peer;
    const uint32_t my_entity_id = session.entity_id;
    const std::string my_user_id = session.user_id;
    const std::string client_name = session.username.empty() ? params.client_name : session.username;
    const std::string room_label = session.resolved_room_id.empty() ? session.room_id : session.resolved_room_id;
    auto& client_registry = session.registry;
    auto& current_snapshot = session.snapshot;
    int& received_count = session.received_count;
    int& dropped_count = session.dropped_count;
    int& processed_count = session.processed_count;
    const bool gui = !params.headless && params.window && params.gl_context;

    std::mt19937 rng(1337 + std::hash<std::string>{}(client_name));
    std::uniform_real_distribution<float> dist(0.0f, 1.0f);

    // Input-to-remote-render latency (Phase 1 metric). Each local input
    // carries its wall-clock send time and sequence number; the server copies
    // them onto the avatar and the remote client measures arrival delta.
    uint64_t input_seq = 0;
    auto last_probe_time = std::chrono::steady_clock::now();
    float probe_sign = 1.0f;
    int probe_steps = 0;
    std::unordered_map<uint32_t, uint64_t> last_seen_input_seq;
    std::vector<double> latency_samples_ms;
    auto observe_latency = [&](const crumblt::ecs::EntitySnapshot& entity) {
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
    };

    // Start the local capsule from the authoritative avatar position carried in
    // the post-join snapshot so client prediction and server physics agree.
    crumblt::math::Vec3 player_pos(0.0f, crumblt::physics::kPlayerGroundY, 4.0f);
    for (const auto& entity : current_snapshot.entities) {
        if (entity.id == my_entity_id && entity.has_transform) {
            player_pos = entity.transform.position;
            if (player_pos.y < crumblt::physics::kCapsuleHalfHeight) {
                player_pos.y = crumblt::physics::kPlayerGroundY;
            }
            break;
        }
    }
    const float move_speed = 5.0f;
    ClientCamera camera;
    // The local player is the camera's pivot and follow anchor. Start from
    // the previous eye offset (0,6,10) relative to the spawn position.
    camera.target = player_pos;
    camera.pos = player_pos + crumblt::math::Vec3(0.0f, 6.0f, 10.0f);
    crumblt::math::Vec3 camera_follow_anchor = player_pos;
    crumblt::physics::PlayerBody player_body;
    player_body.grounded = true;
    bool space_was_down = false;
    bool in_chat_mode = false;
    bool show_session_menu = false;
    std::string chat_input_buffer;
    int wasd_step = 0;
    auto last_input_time = std::chrono::steady_clock::now();
    auto last_input_log_time = std::chrono::steady_clock::time_point{};
    auto last_frame_time = std::chrono::steady_clock::now();
    auto joined_at = std::chrono::steady_clock::now();
    auto client_start_time = std::chrono::steady_clock::now();
    const auto frame_interval = std::chrono::microseconds(16667); // 60 Hz cap
    auto next_frame_deadline = std::chrono::steady_clock::now();

    // TEMP per-frame diagnostics (requested investigation only).
    bool diag_started = false;
    bool diag_finished = false;
    int diag_snapshot_apply_count = 0;
    int diag_frame_count = 0;
    auto diag_start_time = std::chrono::steady_clock::now();
    auto diag_last_snapshot_time = std::chrono::steady_clock::now();

    // Rendering interpolation (Defect 3):
    //  - Remote entities render between the previous and current received
    //    transforms, buffered one server tick (~50 ms) behind receive time.
    //  - The local avatar renders from the existing local physics/collision
    //    prediction (player_pos), with a gentle 10% correction toward each
    //    authoritative server position (temporary 2b preview).
    constexpr auto kInterpDelay = std::chrono::milliseconds(50);
    constexpr float kLocalServerCorrection = 0.10f;
    std::unordered_map<uint32_t, EntityInterpState> entity_interp;
    auto push_interp_transform = [&](uint32_t id, const crumblt::ecs::Transform& tf,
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
    };
    {
        const auto seed_time = std::chrono::steady_clock::now();
        for (const auto& entity : current_snapshot.entities) {
            if (entity.has_transform) {
                push_interp_transform(entity.id, entity.transform, seed_time);
            }
        }
    }
    auto correct_local_toward_server = [&]() {
        for (const auto& entity : current_snapshot.entities) {
            if (entity.id != my_entity_id || !entity.has_transform) continue;
            const crumblt::math::Vec3 error = entity.transform.position - player_pos;
            const float error_len = error.length();
            if (error_len < 1e-5f) break;
            crumblt::math::Vec3 correction = error * kLocalServerCorrection;
            const float max_correction = 0.5f;
            const float correction_len = correction.length();
            if (correction_len > max_correction && correction_len > 1e-5f) {
                correction = correction * (max_correction / correction_len);
            }
            player_pos = player_pos + correction;
            break;
        }
    };

    std::cout << "[" << client_name << "] Spawned Local Player Avatar Entity ID "
              << my_entity_id << " at initial position [" << player_pos.x << ", "
              << player_pos.y << ", " << player_pos.z << "]\n";
    crumblt::log::info(current_snapshot.tick, static_cast<int32_t>(my_entity_id),
        static_cast<int32_t>(my_entity_id), "ClientPresence",
        "Joined room " + room_label + " as " + my_user_id + " at [" +
        std::to_string(player_pos.x) + ", " + std::to_string(player_pos.y) + ", " +
        std::to_string(player_pos.z) + "]");

    if (!params.initial_chat.empty()) {
        send_chat_message(peer, client, client_name, params.initial_chat);
        std::cout << "[" << client_name << "] Dispatched initial chat message: \""
                  << params.initial_chat << "\"\n";
        crumblt::log::info(current_snapshot.tick, static_cast<int32_t>(my_entity_id), -1,
            "ClientChat", "Sent chat: " + params.initial_chat);
    }

    if (gui) {
        std::cout << "\n=======================================================\n";
        std::cout << " CONTROLS:\n";
        std::cout << "  - WASD / Arrow Keys : Move avatar\n";
        std::cout << "  - Space             : Jump (gravity pulls the avatar to the ground)\n";
        std::cout << "  - Esc               : Open/close the in-game menu\n";
        std::cout << "  - '/' or Enter      : Open text chat\n";
        std::cout << "  - Leave Room button : Disconnect and return to the join menu\n";
        std::cout << "=======================================================\n\n";
    }

    bool leave_to_menu = false;
    bool quit_app = false;

    while (g_running && !leave_to_menu && !quit_app) {
        auto frame_now = std::chrono::steady_clock::now();
        const double raw_frame_dt_ms =
            std::chrono::duration<double, std::milli>(frame_now - last_frame_time).count();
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
                break;
            }
        }
        float dt = std::chrono::duration<float>(frame_now - last_frame_time).count();
        last_frame_time = frame_now;
        if (dt > 0.1f) dt = 0.1f;

        // 1. Process SDL events, chat and WASD input (feeding ImGui first).
        crumblt::math::Vec3 move_delta(0.0f, 0.0f, 0.0f);
        bool jump_requested = false;
        if (gui) {
            SDL_Event sdl_event;
            while (SDL_PollEvent(&sdl_event)) {
                ImGui_ImplSDL3_ProcessEvent(&sdl_event);
                if (sdl_event.type == SDL_EVENT_QUIT) {
                    quit_app = true;
                } else if (sdl_event.type == SDL_EVENT_WINDOW_RESIZED) {
                    params.win_width = sdl_event.window.data1;
                    params.win_height = sdl_event.window.data2;
                } else if (sdl_event.type == SDL_EVENT_KEY_DOWN) {
                    if (!in_chat_mode) {
                        if (!sdl_event.key.repeat && sdl_event.key.key == SDLK_ESCAPE) {
                            show_session_menu = !show_session_menu;
                        } else if (sdl_event.key.key == SDLK_SLASH || sdl_event.key.key == SDLK_RETURN) {
                            in_chat_mode = true;
                            chat_input_buffer.clear();
                            SDL_StartTextInput(params.window);
                            std::cout << "[Chat] Type your message (press ENTER to send, ESC to cancel):\n> ";
                            std::cout.flush();
                        }
                    } else {
                        if (sdl_event.key.key == SDLK_RETURN || sdl_event.key.key == SDLK_KP_ENTER) {
                            if (!chat_input_buffer.empty()) {
                                send_chat_message(peer, client, client_name, chat_input_buffer);
                            }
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
                } else if (sdl_event.type == SDL_EVENT_TEXT_INPUT && in_chat_mode) {
                    chat_input_buffer += sdl_event.text.text;
                    std::cout << sdl_event.text.text;
                    std::cout.flush();
                }
            }
            ImGui_ImplOpenGL3_NewFrame();
            ImGui_ImplSDL3_NewFrame();
            ImGui::NewFrame();

            if (!in_chat_mode && !show_session_menu) {
                ImGuiIO& io = ImGui::GetIO();
                if (io.MouseDown[ImGuiMouseButton_Right] &&
                    (io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f)) {
                    client_camera_orbit(camera, player_pos, io.MouseDelta.x, io.MouseDelta.y);
                }
            }

            if (!in_chat_mode && !show_session_menu && !ImGui::GetIO().WantCaptureKeyboard) {
                const bool* key_state = SDL_GetKeyboardState(nullptr);
                if (key_state) {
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
                    if (key_state[SDL_SCANCODE_W] || key_state[SDL_SCANCODE_UP]) {
                        move_delta = move_delta + flat_forward * (move_speed * dt);
                    }
                    if (key_state[SDL_SCANCODE_S] || key_state[SDL_SCANCODE_DOWN]) {
                        move_delta = move_delta - flat_forward * (move_speed * dt);
                    }
                    if (key_state[SDL_SCANCODE_A] || key_state[SDL_SCANCODE_LEFT]) {
                        move_delta = move_delta - flat_right * (move_speed * dt);
                    }
                    if (key_state[SDL_SCANCODE_D] || key_state[SDL_SCANCODE_RIGHT]) {
                        move_delta = move_delta + flat_right * (move_speed * dt);
                    }
                    const bool space_down = key_state[SDL_SCANCODE_SPACE];
                    if (space_down && !space_was_down) {
                        jump_requested = true;
                    }
                    space_was_down = space_down;
                }
            }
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

        // Local capsule physics against the shared static colliders.
        if (processed_count > 0) {
            const crumblt::math::Vec3 gravity = crumblt::physics::world_gravity(client_registry);
            const auto colliders = crumblt::physics::collect_static_colliders(client_registry);
            const crumblt::math::Vec3 before = player_pos;
            crumblt::physics::step_player(player_body, player_pos, gravity, dt, jump_requested,
                                          colliders, move_delta);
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
                auto now = std::chrono::steady_clock::now();
                // Keep fresh targets flowing at least once per 60 Hz frame
                // while moving. A 30 ms throttle could leave a 50 ms server
                // tick with no newer target, producing a stationary tick and
                // an empty delta (a 50 ms hole in replication cadence).
                if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_input_time).count() >= 15) {
                    last_input_time = now;
                    const int64_t sent_ms = wall_clock_ms();
                    const uint64_t seq = ++input_seq;
                    send_player_input(peer, client, my_entity_id, my_user_id, player_pos,
                                      jump_requested, sent_ms, seq);
                    // Sends run at frame cadence; keep the flushed input log
                    // at the previous 30 ms cadence so logging cannot stall
                    // the render frame every tick.
                    if (now - last_input_log_time >= std::chrono::milliseconds(30)) {
                        last_input_log_time = now;
                        crumblt::log::info(current_snapshot.tick, static_cast<int32_t>(my_entity_id),
                            static_cast<int32_t>(my_entity_id), "ClientInput",
                            "Sent player_input seq=" + std::to_string(seq) +
                            " sent_ms=" + std::to_string(sent_ms) +
                            " position=[" + std::to_string(player_pos.x) + ", " +
                            std::to_string(player_pos.y) + ", " + std::to_string(player_pos.z) + "]");
                    }
                }
            }
        }

        // 2. Process ENet network events.
        ENetEvent event;
        while (enet_host_service(client, &event, 0) > 0) {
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
                    while (!payload.empty() && payload.back() == '\0') payload.pop_back();
                    enet_packet_destroy(event.packet);

                    Value root;
                    std::string parse_error;
                    const bool parsed = Value::parse(payload, root, parse_error) && root.is_object();
                    const std::string ptype = parsed ? root["type"].as_string() : "";
                    const bool is_delta = parsed && root["is_delta"].as_bool(false);

                    if (ptype == "chat_message") {
                        const std::string sender = root["sender"].as_string();
                        const std::string text = root["text"].as_string();
                        std::cout << "\n=======================================================\n";
                        std::cout << " [CHAT] [" << sender << "]: " << text << "\n";
                        std::cout << "=======================================================\n\n";
                        crumblt::log::info(current_snapshot.tick, static_cast<int32_t>(my_entity_id), -1,
                            "ClientChat", "Received chat from " + sender + ": " + text);
                    } else if (ptype == "join_accepted" || ptype == "join_rejected") {
                        // Handshake control message; already handled before the world loop.
                    } else if (is_delta) {
                        crumblt::ecs::WorldDelta delta;
                        if (crumblt::ecs::WorldDelta::from_json(payload, delta)) {
                            if (delta.base_tick != current_snapshot.tick) {
                                crumblt::log::warn(current_snapshot.tick, static_cast<int32_t>(my_entity_id), -1,
                                    "Replication", "Delta baseline mismatch (have tick " +
                                    std::to_string(current_snapshot.tick) + ", delta base " +
                                    std::to_string(delta.base_tick) + "); requesting resync");
                                send_resync_request(peer, client, my_entity_id, current_snapshot.tick);
                            } else {
                                delta.apply_to_snapshot(current_snapshot);
                                current_snapshot.apply_to(client_registry);
                                processed_count++;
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
                    } else {
                        crumblt::WorldSnapshot incoming_snapshot;
                        if (crumblt::WorldSnapshot::from_json(payload, incoming_snapshot)) {
                            current_snapshot = incoming_snapshot;
                            current_snapshot.apply_to(client_registry);
                            processed_count++;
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
                                    ? "Applied late-join full snapshot" : "Applied keyframe full snapshot") +
                                ": entities=" + std::to_string(current_snapshot.entities.size()));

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
            if (gui) {
                // Finish the ImGui frame started above so backends stay balanced.
                ImGui::Render();
            }
            break;
        }

        // TEMP diagnostics: capture authoritative snapshot position and the
        // transform actually passed to the renderer for the local avatar.
        crumblt::math::Vec3 diag_server_pos = player_pos;
        crumblt::math::Vec3 diag_render_pos = player_pos;
        bool diag_have_server_pos = false;
        bool diag_have_render_pos = false;
        (void)diag_have_server_pos; (void)diag_have_render_pos;
        for (const auto& entity : current_snapshot.entities) {
            if (entity.id == my_entity_id && entity.has_transform) {
                diag_server_pos = entity.transform.position;
                diag_have_server_pos = true;
                break;
            }
        }

        // 3. Render 3D OpenGL scene + ImGui overlay.
        if (gui) {
            const crumblt::math::Vec3 follow_delta = player_pos - camera_follow_anchor;
            if (follow_delta.length() > 1e-6f) {
                camera.pos = camera.pos + follow_delta;
                camera.target = camera.target + follow_delta;
                camera_follow_anchor = player_pos;
            }
            glViewport(0, 0, params.win_width, params.win_height);
            glClearColor(0.12f, 0.15f, 0.22f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

            float aspect = static_cast<float>(params.win_width) /
                           static_cast<float>(params.win_height > 0 ? params.win_height : 1);
            setup_perspective(60.0f, aspect, 0.1f, 1000.0f);

            glMatrixMode(GL_MODELVIEW);
            glLoadIdentity();
            setup_client_lighting();
            gluLookAt(camera.pos.x, camera.pos.y, camera.pos.z,
                      camera.target.x, camera.target.y, camera.target.z,
                      0.0, 1.0, 0.0);

            draw_grid(20.0f, 1.0f);

            const auto render_sample_time =
                std::chrono::steady_clock::now() - kInterpDelay;
            for (const auto& entity : current_snapshot.entities) {
                if (entity.has_transform) {
                    crumblt::ecs::Transform render_transform = entity.transform;
                    if (entity.id == my_entity_id) {
                        // Local avatar: smooth local prediction + gentle server correction.
                        render_transform.position = player_pos;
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
                                nlerp_rotation(state.prev.rotation, state.curr.rotation, alpha);
                            render_transform.scale =
                                state.prev.scale + (state.curr.scale - state.prev.scale) * alpha;
                        }
                    }
                    glPushMatrix();
                    glTranslatef(render_transform.position.x, render_transform.position.y, render_transform.position.z);
                    apply_rotation(render_transform.rotation);
                    glScalef(render_transform.scale.x, render_transform.scale.y, render_transform.scale.z);

                    const bool is_avatar = entity.has_avatar || entity.id == my_entity_id ||
                        (entity.has_mesh && entity.mesh.mesh_asset.find("avatar") != std::string::npos);
                    if (is_avatar) {
                        if (entity.id == my_entity_id) {
                            draw_capsule(crumblt::physics::kCapsuleRadius, crumblt::physics::kCapsuleHeight,
                                         0.1f, 0.9f, 0.8f);
                        } else {
                            draw_capsule(crumblt::physics::kCapsuleRadius, crumblt::physics::kCapsuleHeight,
                                         0.2f, 0.85f, 0.4f);
                        }
                    } else if (entity.has_mesh && crumblt::assets::is_model_path(entity.mesh.mesh_asset) &&
                               entity.mesh.is_visible) {
                        ClientModelAsset* model = get_client_model(entity.mesh.mesh_asset);
                        if (model && model->loaded) {
                            draw_loaded_client_model(*model, entity.mesh);
                        } else {
                            draw_cube(1.0f, entity.mesh.tint_color.x,
                                      entity.mesh.tint_color.y, entity.mesh.tint_color.z);
                        }
                    } else if (entity.has_mesh && entity.mesh.mesh_asset.find("ugc_orb") != std::string::npos) {
                        draw_orb(0.5f, entity.mesh.tint_color.x, entity.mesh.tint_color.y, entity.mesh.tint_color.z);
                    } else if (entity.has_mesh && entity.mesh.mesh_asset.find("ugc_pyramid") != std::string::npos) {
                        draw_pyramid(1.0f, entity.mesh.tint_color.x, entity.mesh.tint_color.y, entity.mesh.tint_color.z);
                    } else if (entity.has_mesh) {
                        draw_cube(1.0f, entity.mesh.tint_color.x,
                                  entity.mesh.tint_color.y, entity.mesh.tint_color.z);
                    }
                    glPopMatrix();
                }
            }

            int avatar_count = 0;
            for (const auto& entity : current_snapshot.entities) {
                if (entity.has_avatar) ++avatar_count;
            }
            if (show_session_menu) {
                ImGui::SetNextWindowPos(ImVec2(12, 12), ImGuiCond_FirstUseEver);
                ImGui::SetNextWindowSize(ImVec2(330, 0), ImGuiCond_FirstUseEver);
                ImGui::Begin("Session");
                ImGui::Text("Room: %s", room_label.c_str());
                ImGui::Text("User: %s", my_user_id.c_str());
                ImGui::Text("Entity: %u", my_entity_id);
                ImGui::Text("Joined space: %zu entities (%d avatars)",
                            current_snapshot.entities.size(), avatar_count);
                ImGui::Separator();
                if (ImGui::Button("Resume")) {
                    show_session_menu = false;
                }
                ImGui::SameLine();
                if (ImGui::Button("Leave Room")) {
                    leave_to_menu = true;
                }
                ImGui::SameLine();
                if (ImGui::Button("Quit")) {
                    quit_app = true;
                }
                ImGui::TextDisabled("Press Esc to close this menu.");
                ImGui::End();
            }

            const double joined_elapsed = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - joined_at).count();
            if (joined_elapsed < 4.0 && !leave_to_menu && !quit_app) {
                ImGui::SetNextWindowPos(
                    ImVec2(params.win_width * 0.5f, 70.0f), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
                ImGui::Begin("JoinBanner", nullptr,
                    ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                    ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs);
                ImGui::Text("Joined space: %s (%zu entities)",
                            room_label.c_str(), current_snapshot.entities.size());
                ImGui::End();
            }

            ImGui::Render();
            ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
            SDL_GL_SwapWindow(params.window);
        }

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

    std::cout << "========================================\n";
    std::cout << "[" << client_name << "] Summary: Total Packets: " << received_count
              << ", Processed: " << processed_count
              << ", Dropped: " << dropped_count << "\n";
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

    return (quit_app || !g_running) ? WorldExit::Quit : WorldExit::LeaveToMenu;
}

struct ClientOptions {
    std::string server_ip{crumblt::io::kLoopbackHost};
    enet_uint16 server_port{crumblt::io::kDefaultRoomPort};
    bool ip_explicit{false};
    bool port_explicit{false};
    int max_packets{-1};
    float simulated_loss_rate{0.10f};
    std::string client_name{"AvatarClient"};
    std::string initial_chat;
    bool simulate_wasd{false};
    bool headless{false};
    bool self_test_gravity{false};
    int duration_seconds{-1};
    std::string supervisor{crumblt::io::kDefaultSupervisorUrl};
    bool supervisor_explicit{false};
    std::string room_id;
    bool room_explicit{false};
    std::string token;
    std::string token_file;
    std::string admin_token;
    std::string bearer_token; // join bearer (device/admin) sent on WS + join
    std::string upload_path;
    bool play_local{false};
    bool latency_probe{false};
};

int main(int argc, char* argv[]) {
    TimerResolutionGuard timer_resolution;
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    auto parse_ll_arg = [](const char* text, long long min_value, long long max_value,
                           long long& out) -> bool {
        if (!text || !*text) return false;
        errno = 0;
        char* end = nullptr;
        const long long value = std::strtoll(text, &end, 10);
        if (errno != 0 || end == text || *end != '\0') return false;
        if (value < min_value || value > max_value) return false;
        out = value;
        return true;
    };
    auto parse_float_arg = [](const char* text, float min_value, float max_value,
                              float& out) -> bool {
        if (!text || !*text) return false;
        errno = 0;
        char* end = nullptr;
        const float value = std::strtof(text, &end);
        if (errno != 0 || end == text || *end != '\0' || !std::isfinite(value)) return false;
        if (value < min_value || value > max_value) return false;
        out = value;
        return true;
    };

    ClientOptions opts;
    auto print_client_usage = []() { std::cout << "Usage: crumblt-client [options]\n  --ip <addr>  --port <n>  --name <s>  --chat <s>  --supervisor <url>\n  --room <id>  --token <s>  --token-file <p>  --admin-token <s>  --bearer <s>\n  --upload <path>  --max-packets <n>  --drop-rate <0..1>  --duration <sec>\n  --simulate-wasd  --headless  --self-test-gravity  --play-local  --latency-probe  --help\n"; };
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto need_value = [&](const char* flag) -> std::string { if (i + 1 >= argc) { std::cerr << "[Client] Missing value for " << flag << "\n"; print_client_usage(); std::exit(2); } return argv[++i]; };
        if (arg == "--help" || arg == "-h") { print_client_usage(); return 0;
        } else if (arg == "--ip") {
            opts.server_ip = need_value(arg.c_str());
            opts.ip_explicit = true;
        } else if (arg == "--port") {
            long long parsed = 0;
            if (!parse_ll_arg(need_value(arg.c_str()).c_str(), 1, 65535, parsed)) {
                std::cerr << "[Client] Invalid --port value\n";
                return 2;
            }
            opts.server_port = static_cast<enet_uint16>(parsed);
            opts.port_explicit = true;
        } else if (arg == "--max-packets") {
            long long parsed = 0;
            if (!parse_ll_arg(need_value(arg.c_str()).c_str(), -1, 1000000000LL, parsed)) {
                std::cerr << "[Client] Invalid --max-packets value\n";
                return 2;
            }
            opts.max_packets = static_cast<int>(parsed);
        } else if (arg == "--drop-rate") {
            float parsed = 0.0f;
            if (!parse_float_arg(need_value(arg.c_str()).c_str(), 0.0f, 1.0f, parsed)) {
                std::cerr << "[Client] Invalid --drop-rate value\n";
                return 2;
            }
            opts.simulated_loss_rate = parsed;
        } else if (arg == "--name") {
            opts.client_name = need_value(arg.c_str());
        } else if (arg == "--chat") {
            opts.initial_chat = need_value(arg.c_str());
        } else if (arg == "--duration") {
            long long parsed = 0;
            if (!parse_ll_arg(need_value(arg.c_str()).c_str(), 0, 86400, parsed)) {
                std::cerr << "[Client] Invalid --duration value\n";
                return 2;
            }
            opts.duration_seconds = static_cast<int>(parsed);
        } else if (arg == "--simulate-wasd") {
            opts.simulate_wasd = true;
        } else if (arg == "--headless") {
            opts.headless = true;
        } else if (arg == "--self-test-gravity") {
            opts.self_test_gravity = true;
        } else if (arg == "--supervisor") {
            opts.supervisor = need_value(arg.c_str());
            opts.supervisor_explicit = true;
        } else if (arg == "--room") {
            opts.room_id = need_value(arg.c_str());
            opts.room_explicit = true;
        } else if (arg == "--token") {
            opts.token = need_value(arg.c_str());
        } else if (arg == "--admin-token") {
            opts.admin_token = need_value(arg.c_str());
        } else if (arg == "--bearer") {
            opts.bearer_token = need_value(arg.c_str());
        } else if (arg == "--token-file") {
            opts.token_file = need_value(arg.c_str());
        } else if (arg == "--upload") {
            opts.upload_path = need_value(arg.c_str());
        } else if (arg == "--play-local" || arg == "--studio") {
            opts.play_local = true;
        } else if (arg == "--latency-probe") {
            opts.latency_probe = true;
        } else {
            std::cerr << "[Client] Unknown argument: " << arg << "\n"; print_client_usage(); return 2;
        }
    }

    ;
    if (opts.client_name.empty()) opts.client_name = "Player";
    opts.client_name = crumblt::io::bounded_ui_text(opts.client_name, 64);
    if (opts.client_name.empty()) opts.client_name = "Player";
    opts.initial_chat = crumblt::io::bounded_ui_text(opts.initial_chat, 512);
    if (opts.supervisor.size() > 4096 || opts.upload_path.size() > 4096 ||
        opts.token.size() > 256 || opts.admin_token.size() > 512 || opts.bearer_token.size() > 512 || opts.token_file.size() > 4096 ||
        opts.server_ip.size() > 255 || opts.room_id.size() > 64) {
        std::cerr << "[Client] Argument is too long\n";
        return 2;
    }

    if (opts.self_test_gravity) {
        using crumblt::physics::PlayerBody;
        using crumblt::physics::AABB;
        const auto gravity = crumblt::physics::kDefaultGravity;
        const float ground = crumblt::physics::kPlayerGroundY;
        const float radius = crumblt::physics::kCapsuleRadius;
        const float height = crumblt::physics::kCapsuleHeight;

        const AABB floor{{-20.0f, -1.0f, -20.0f}, {20.0f, 0.0f, 20.0f}};
        const AABB wall{{1.0f, 0.0f, -20.0f}, {2.0f, 4.0f, 20.0f}};
        const AABB ceiling{{-20.0f, 3.0f, -20.0f}, {20.0f, 4.0f, 20.0f}};
        const std::vector<AABB> floor_only{floor};

        PlayerBody body;
        body.grounded = true;
        crumblt::math::Vec3 pos(0.0f, 10.0f, 0.0f);
        bool fell = false;
        for (int i = 0; i < 80; ++i) {
            const float prev_y = pos.y;
            crumblt::physics::step_player(body, pos, gravity, 0.05f, false, floor_only,
                                          crumblt::math::Vec3(0.0f, 0.0f, 0.0f), radius, height);
            if (pos.y < prev_y - 1e-4f) fell = true;
        }
        const bool landed = fell && body.grounded && std::fabs(pos.y - ground) < 1e-4f;

        PlayerBody jump_body;
        jump_body.grounded = true;
        crumblt::math::Vec3 jump_pos(0.0f, ground, 0.0f);
        crumblt::physics::step_player(jump_body, jump_pos, gravity, 0.05f, true, floor_only,
                                      crumblt::math::Vec3(0.0f, 0.0f, 0.0f), radius, height);
        const bool jumped_up = jump_pos.y > ground + 1e-4f && !jump_body.grounded;
        for (int i = 0; i < 80; ++i) {
            crumblt::physics::step_player(jump_body, jump_pos, gravity, 0.05f, false, floor_only,
                                          crumblt::math::Vec3(0.0f, 0.0f, 0.0f), radius, height);
        }
        const bool jump_ok = jumped_up && jump_body.grounded && std::fabs(jump_pos.y - ground) < 1e-4f;

        const std::vector<AABB> wall_colliders{floor, wall};
        PlayerBody wall_body;
        wall_body.grounded = true;
        crumblt::math::Vec3 wall_pos(0.0f, ground, 0.0f);
        for (int i = 0; i < 20; ++i) {
            crumblt::physics::step_player(wall_body, wall_pos, gravity, 0.05f, false, wall_colliders,
                                          crumblt::math::Vec3(0.4f, 0.0f, 0.0f), radius, height);
        }
        const bool wall_block = std::fabs(wall_pos.x - (1.0f - radius)) < 1e-3f &&
                                std::fabs(wall_pos.y - ground) < 1e-3f;

        const std::vector<AABB> room_colliders{floor, ceiling};
        PlayerBody ceil_body;
        ceil_body.grounded = true;
        crumblt::math::Vec3 ceil_pos(0.0f, ground, 0.0f);
        float max_top = 0.0f;
        bool ceiling_hit = false;
        crumblt::physics::step_player(ceil_body, ceil_pos, gravity, 0.05f, true, room_colliders,
                                      crumblt::math::Vec3(0.0f, 0.0f, 0.0f), radius, height);
        for (int i = 0; i < 60; ++i) {
            crumblt::physics::step_player(ceil_body, ceil_pos, gravity, 0.05f, false, room_colliders,
                                          crumblt::math::Vec3(0.0f, 0.0f, 0.0f), radius, height);
            max_top = std::max(max_top, ceil_pos.y + height * 0.5f);
            if (std::fabs(ceil_pos.y - (3.0f - height * 0.5f)) < 1e-3f) ceiling_hit = true;
        }
        const bool ceiling_ok = ceiling_hit && max_top <= 3.0f + 1e-3f;

        const AABB crate{{-2.0f, 0.0f, -2.0f}, {0.0f, 2.0f, 0.0f}};
        const std::vector<AABB> crate_colliders{floor, crate};
        PlayerBody crate_body;
        crumblt::math::Vec3 crate_pos(-1.0f, 5.0f, -1.0f);
        for (int i = 0; i < 80; ++i) {
            crumblt::physics::step_player(crate_body, crate_pos, gravity, 0.05f, false,
                                          crate_colliders, crumblt::math::Vec3(0.0f, 0.0f, 0.0f),
                                          radius, height);
        }
        const bool crate_land = crate_body.grounded &&
            std::fabs(crate_pos.y - (2.0f + ground)) < 1e-3f;

        crumblt::Registry gravity_registry;
        const bool default_gravity_ok =
            (crumblt::physics::world_gravity(gravity_registry) - gravity).length() < 1e-5f;
        const auto space_entity = gravity_registry.create();
        crumblt::ecs::Space space;
        space.gravity = crumblt::math::Vec3(0.0f, -3.5f, 0.0f);
        gravity_registry.emplace<crumblt::ecs::Space>(space_entity, space);
        const bool space_gravity_ok =
            (crumblt::physics::world_gravity(gravity_registry) -
             crumblt::math::Vec3(0.0f, -3.5f, 0.0f)).length() < 1e-5f;

        std::cout << "[Client] Gravity self-test: fall=" << (fell ? "ok" : "FAIL")
                  << ", land=" << (landed ? "ok" : "FAIL")
                  << ", jump=" << (jump_ok ? "ok" : "FAIL")
                  << ", wall=" << (wall_block ? "ok" : "FAIL")
                  << ", ceiling=" << (ceiling_ok ? "ok" : "FAIL")
                  << ", crate=" << (crate_land ? "ok" : "FAIL")
                  << ", space_gravity=" << ((default_gravity_ok && space_gravity_ok) ? "ok" : "FAIL")
                  << ".\n";
        return (fell && landed && jump_ok && wall_block && ceiling_ok && crate_land &&
                default_gravity_ok && space_gravity_ok) ? 0 : 1;
    }

    std::string token_path;
    const std::string token = load_or_create_token(opts.token, opts.token_file, token_path);
    g_join_bearer = !opts.bearer_token.empty() ? opts.bearer_token : (!opts.admin_token.empty() ? opts.admin_token : token);
    if (token.empty()) {
        std::cerr << "[Client] Invalid client token or could not create token file\n";
        return 1;
    }
    std::string client_exe_dir;
    if (const char* base = SDL_GetBasePath()) {
        client_exe_dir = base;
        SDL_free(const_cast<char*>(base));
    }
    if (client_exe_dir.empty()) {
        std::error_code ec;
        client_exe_dir = std::filesystem::absolute(
            std::filesystem::path(argc > 0 ? argv[0] : "."), ec).parent_path().generic_string();
    }

    if (opts.play_local) {
        std::string launch_error;
        if (!launch_studio_process(client_exe_dir, launch_error)) {
            std::cerr << "[Client] Could not launch Studio: " << launch_error << "\n";
            return 1;
        }
        std::cout << "[Client] Launched Crumblt Studio (Play Local).\n";
        return 0;
    }

    bool headless = opts.headless;
    SDL_Window* window = nullptr;
    SDL_GLContext gl_context = nullptr;
    int win_width = 1024;
    int win_height = 768;
    bool sdl_initialized = false;
    bool imgui_ready = false;

    if (!headless) {
        if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
            std::cerr << "[" << opts.client_name << "] SDL_Init failed: " << SDL_GetError()
                      << ". Falling back to headless mode.\n";
            headless = true;
        } else {
            sdl_initialized = true;
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
            SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
            SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
            window = SDL_CreateWindow(
                ("Crumblt Spatial Client - " + opts.client_name).c_str(),
                win_width, win_height,
                SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE);
            if (!window) {
                std::cerr << "[" << opts.client_name << "] SDL_CreateWindow failed: "
                          << SDL_GetError() << ". Falling back to headless mode.\n";
                headless = true;
            } else {
                gl_context = SDL_GL_CreateContext(window);
                if (!gl_context) {
                    std::cerr << "[" << opts.client_name << "] SDL_GL_CreateContext failed: "
                              << SDL_GetError() << ". Falling back to headless mode.\n";
                    SDL_DestroyWindow(window);
                    window = nullptr;
                    headless = true;
                } else {
                    SDL_GL_MakeCurrent(window, gl_context);
                    SDL_GL_SetSwapInterval(1);
                    glEnable(GL_DEPTH_TEST);
                    glDepthFunc(GL_LEQUAL);
                    IMGUI_CHECKVERSION();
                    ImGui::CreateContext();
                    ImGuiIO& io = ImGui::GetIO();
                    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
                    ImGui::StyleColorsDark();
                    if (!ImGui_ImplSDL3_InitForOpenGL(window, gl_context)) {
                        std::cerr << "[" << opts.client_name << "] ImGui SDL3 backend init failed: "
                                  << SDL_GetError() << ". Falling back to headless mode.\n";
                        ImGui::DestroyContext();
                        SDL_GL_DestroyContext(gl_context);
                        gl_context = nullptr;
                        SDL_DestroyWindow(window);
                        window = nullptr;
                        headless = true;
                    } else if (!ImGui_ImplOpenGL3_Init("#version 130")) {
                        std::cerr << "[" << opts.client_name << "] ImGui OpenGL3 backend init failed. Falling back to headless mode.\n";
                        ImGui_ImplSDL3_Shutdown();
                        ImGui::DestroyContext();
                        SDL_GL_DestroyContext(gl_context);
                        gl_context = nullptr;
                        SDL_DestroyWindow(window);
                        window = nullptr;
                        headless = true;
                    } else {
                        imgui_ready = true;
                        std::cout << "[Client] SDL3 Window, OpenGL Context, and ImGui initialized successfully.\n";
                    }
                }
            }
        }
    }

    bool enet_ready = enet_initialize() == 0;
    if (!enet_ready) {
        std::cerr << "[" << opts.client_name << "] Failed to initialize network transport!\n";
    }

    auto shutdown_platform = [&]() {
        if (imgui_ready) {
            ImGui_ImplOpenGL3_Shutdown();
            ImGui_ImplSDL3_Shutdown();
            ImGui::DestroyContext();
            imgui_ready = false;
        }
        if (gl_context) {
            SDL_GL_DestroyContext(gl_context);
            gl_context = nullptr;
        }
        if (window) {
            SDL_DestroyWindow(window);
            window = nullptr;
        }
        if (sdl_initialized) {
            SDL_Quit();
            sdl_initialized = false;
        }
        if (enet_ready) {
            enet_deinitialize();
            enet_ready = false;
        }
    };

    if (!enet_ready) {
        shutdown_platform();
        return 1;
    }

    std::cout << "[" << opts.client_name << "] Token identity tag: "
              << crumblt::identity::token_tag(token).substr(0, 8) << "\n";

    // --- Headless CLI path (tests / automation; also GUI fallback) ---
    if (headless) {
        std::string ip = opts.server_ip;
        uint16_t port = opts.server_port;
        std::string room = opts.room_id;
        std::string ws_url;
        std::string ws_path = "/";
        const bool supervisor_mode = opts.supervisor_explicit || opts.room_explicit ||
                                     !opts.upload_path.empty();
        if (supervisor_mode) {
            const std::string base = opts.supervisor;
            if (!opts.upload_path.empty()) {
                std::string uploaded_id;
                std::string upload_error;
                if (!upload_room_file(base, opts.upload_path, opts.client_name,
                                      uploaded_id, upload_error, {},
                                      !opts.admin_token.empty() ? opts.admin_token : opts.bearer_token)) {
                    std::cerr << "[Client] Upload failed: " << upload_error << "\n";
                    shutdown_platform();
                    return 1;
                }
                std::cout << "[Client] Uploaded room " << uploaded_id << " via supervisor\n";
                if (room.empty()) room = uploaded_id;
            }
            if (room.empty()) {
                std::cerr << "[Client] --supervisor requires --room <id> or --upload <file>\n";
                shutdown_platform();
                return 1;
            }
            std::string resolve_error;
            std::string resolved_host;
            uint16_t resolved_port = 0;
            if (!supervisor_prepare_room(base, room, true, resolved_host, resolved_port, resolve_error,
                                         !opts.admin_token.empty() ? opts.admin_token : opts.bearer_token)) {
                std::cerr << "[Client] Supervisor error: " << resolve_error << "\n";
                shutdown_platform();
                return 1;
            }
            std::string sup_host;
            uint16_t sup_port = 0;
            bool sup_tls = false;
            std::string parse_error;
            if (!crumblt::http::parse_base_url(base, sup_host, sup_port, parse_error, &sup_tls)) {
                std::cerr << "[Client] Invalid supervisor URL: " << parse_error << "\n";
                shutdown_platform();
                return 1;
            }
            // Derive the join URL strictly from the supervisor scheme:
            // https:// -> wss://, http:// -> ws://. Never downgrade.
            ws_path = "/room/" + room;
            std::string ws_error;
            crumblt::http::SecureUrlPolicy sup_policy;
#ifdef CRUMBLT_ALLOW_PLAINTEXT_REMOTE
            sup_policy.allow_plaintext_remote = true;
#endif
            if (!crumblt::http::derive_ws_url(base, ws_path, ws_url, ws_error, sup_policy)) {
                std::cerr << "[Client] Invalid supervisor URL: " << ws_error << "\n";
                shutdown_platform();
                return 1;
            }
            ip = sup_host;
            port = sup_port;
            std::cout << "[Client] Supervisor resolved room " << room
                      << " -> " << resolved_host << ":" << resolved_port
                      << " (tunnel " << ws_url << ")\n";
        } else {
            ws_url = "ws://" + ip + ":" + std::to_string(port) + ws_path;
            { std::string e; crumblt::http::SecureUrlPolicy pol;
#ifdef CRUMBLT_ALLOW_PLAINTEXT_REMOTE
              pol.allow_plaintext_remote = true;
#endif
              if (!crumblt::http::validate_secure_url(ws_url, false, pol, e)) { std::cerr << "[Client] " << e << "\n"; shutdown_platform(); return 1; } }
        }

        std::cout << "========================================\n";
        std::cout << " Starting " << opts.client_name << "\n";
        std::cout << " Connecting to " << ws_url
                  << " (Simulated Loss: " << (opts.simulated_loss_rate * 100.0f) << "%)\n";
        std::cout << "========================================\n";

        SessionState session;
        std::string join_error;
        if (!blocking_connect_and_join(session, ip, port, token, opts.client_name,
                                       room, ws_url, opts.client_name, join_error)) {
            std::cerr << "[" << opts.client_name << "] Join failed: " << join_error << "\n";
            shutdown_platform();
            return 1;
        }

        WorldParams wp;
        wp.headless = true;
        wp.client_name = opts.client_name;
        wp.initial_chat = opts.initial_chat;
        wp.simulate_wasd = opts.simulate_wasd;
        wp.duration_seconds = opts.duration_seconds;
        wp.max_packets = opts.max_packets;
        wp.simulated_loss_rate = opts.simulated_loss_rate;
        wp.latency_probe = opts.latency_probe;
        run_world_loop(session, wp);
        teardown_connection(session, true);
        shutdown_platform();
        return 0;
    }

    // --- GUI path: join menu -> handshake screens -> world loop ---
    JoinMenuConfig menu_cfg;
    menu_cfg.supervisor_url = opts.supervisor;
    menu_cfg.display_name = opts.client_name;
    menu_cfg.token = token;
    menu_cfg.bearer_token = g_join_bearer;
    menu_cfg.upload_path = opts.upload_path;
    menu_cfg.selected_room = opts.room_id;
    JoinMenu menu(menu_cfg);

    bool app_running = true;
    while (app_running && g_running) {
        JoinMenuResult join_request;
        bool have_join = false;
        auto last_menu_frame = std::chrono::steady_clock::now();
        while (!have_join && app_running && g_running) {
            SDL_Event sdl_event;
            while (SDL_PollEvent(&sdl_event)) {
                ImGui_ImplSDL3_ProcessEvent(&sdl_event);
                if (sdl_event.type == SDL_EVENT_QUIT) {
                    app_running = false;
                } else if (sdl_event.type == SDL_EVENT_WINDOW_RESIZED) {
                    win_width = sdl_event.window.data1;
                    win_height = sdl_event.window.data2;
                }
            }
            if (!app_running || !g_running) break;

            ImGui_ImplOpenGL3_NewFrame();
            ImGui_ImplSDL3_NewFrame();
            ImGui::NewFrame();
            const auto now = std::chrono::steady_clock::now();
            float dt = std::chrono::duration<float>(now - last_menu_frame).count();
            last_menu_frame = now;
            if (dt > 0.1f) dt = 0.1f;

            JoinMenuResult result = menu.draw(dt);

            glViewport(0, 0, win_width, win_height);
            glClearColor(0.08f, 0.10f, 0.14f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            ImGui::Render();
            ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
            SDL_GL_SwapWindow(window);

            if (result.action == JoinMenuResult::Action::Quit) {
                app_running = false;
                break;
            }
            if (result.action == JoinMenuResult::Action::PlayLocal) {
                std::string launch_error;
                if (launch_studio_process(client_exe_dir, launch_error)) {
                    std::cout << "[Client] Launched Crumblt Studio (Play Local).\n";
                } else {
                    std::cerr << "[Client] Could not launch Studio: " << launch_error << "\n";
                }
                app_running = false;
                break;
            }
            if (result.action == JoinMenuResult::Action::JoinRoom) {
                join_request = std::move(result);
                have_join = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }
        if (!have_join) break;

        // --- Connecting -> waiting for accept -> waiting for snapshot screens ---
        SessionState session;
        std::string connect_error;
        bool phase_ok = false;
        if (!join_request.error.empty()) {
            session.phase = SessionState::Phase::Failed;
            session.error = join_request.error;
        } else if (join_request.ws_url.empty()) {
            session.phase = SessionState::Phase::Failed;
            session.error = "missing WebSocket join URL";
        } else {
            phase_ok = begin_connection(session, join_request.host, join_request.port,
                                        token, join_request.username, join_request.room_id,
                                        join_request.ws_url, connect_error);
            if (!phase_ok) {
                session.phase = SessionState::Phase::Failed;
                session.error = connect_error;
            } else {
                std::cout << "[" << opts.client_name << "] Join state: connecting to "
                          << session.ws_url << "\n";
            }
        }

        bool joined = false;
        bool back_to_menu = false;
        auto last_handshake_frame = std::chrono::steady_clock::now();
        while (app_running && g_running && !joined && !back_to_menu) {
            SDL_Event sdl_event;
            while (SDL_PollEvent(&sdl_event)) {
                ImGui_ImplSDL3_ProcessEvent(&sdl_event);
                if (sdl_event.type == SDL_EVENT_QUIT) {
                    app_running = false;
                } else if (sdl_event.type == SDL_EVENT_WINDOW_RESIZED) {
                    win_width = sdl_event.window.data1;
                    win_height = sdl_event.window.data2;
                }
            }
            if (!app_running || !g_running) break;

            if (session.host && session.phase != SessionState::Phase::Failed) {
                ENetEvent event;
                int serviced = 0;
                while (session.host && session.phase != SessionState::Phase::Failed &&
                       session.phase != SessionState::Phase::Joined &&
                       serviced < 64 &&
                       enet_host_service(session.host, &event, 0) > 0) {
                    ++serviced;
                    handle_handshake_event(session, event, opts.client_name);
                }
                update_handshake_timeout(session);
                if (session.phase == SessionState::Phase::Failed) {
                    teardown_connection(session, true);
                }
            }
            if (session.phase == SessionState::Phase::Joined) {
                joined = true;
                break;
            }

            const auto now = std::chrono::steady_clock::now();
            float dt = std::chrono::duration<float>(now - last_handshake_frame).count();
            last_handshake_frame = now;
            if (dt > 0.1f) dt = 0.1f;
            (void)dt;

            ImGui_ImplOpenGL3_NewFrame();
            ImGui_ImplSDL3_NewFrame();
            ImGui::NewFrame();

            const ImGuiViewport* viewport = ImGui::GetMainViewport();
            ImGui::SetNextWindowPos(viewport->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
            ImGui::SetNextWindowSize(ImVec2(460, 0), ImGuiCond_FirstUseEver);
            ImGui::Begin("Joining Room", nullptr, ImGuiWindowFlags_NoCollapse);
            ImGui::Text("Room: %s", join_request.room_id.c_str());
            ImGui::TextWrapped("Join URL: %s",
                join_request.ws_url.empty() ? session.ws_url.c_str() : join_request.ws_url.c_str());
            ImGui::Text("Display name: %s", session.username.empty()
                ? join_request.username.c_str() : session.username.c_str());
            ImGui::Separator();
            if (session.phase == SessionState::Phase::Connecting) {
                ImGui::TextUnformatted("Status: connecting...");
            } else if (session.phase == SessionState::Phase::AwaitingAccept) {
                ImGui::TextUnformatted("Status: connected - waiting for join acceptance...");
            } else if (session.phase == SessionState::Phase::AwaitingSnapshot) {
                ImGui::Text("Status: accepted as %s - waiting for snapshot...",
                            session.user_id.c_str());
            } else if (session.phase == SessionState::Phase::Failed) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.45f, 0.40f, 1.0f));
                ImGui::TextWrapped("Error: %s", session.error.c_str());
                ImGui::PopStyleColor();
            }
            ImGui::Spacing();
            if (session.phase == SessionState::Phase::Failed) {
                if (ImGui::Button("Retry", ImVec2(120, 0))) {
                    teardown_connection(session, true);
                    std::string retry_error;
                    if (join_request.ws_url.empty()) {
                        session.phase = SessionState::Phase::Failed;
                        session.error = join_request.error.empty()
                            ? "missing WebSocket join URL" : join_request.error;
                    } else if (!begin_connection(session, join_request.host, join_request.port,
                                          token, join_request.username, join_request.room_id,
                                          join_request.ws_url, retry_error)) {
                        session.phase = SessionState::Phase::Failed;
                        session.error = retry_error;
                    } else {
                        std::cout << "[" << opts.client_name << "] Join state: connecting to "
                                  << session.ws_url << "\n";
                    }
                }
                ImGui::SameLine();
                if (ImGui::Button("Back to Menu", ImVec2(140, 0))) {
                    back_to_menu = true;
                    teardown_connection(session, true);
                }
            } else {
                if (ImGui::Button("Cancel", ImVec2(120, 0))) {
                    back_to_menu = true;
                    teardown_connection(session, true);
                }
                ImGui::SameLine();
                if (ImGui::Button("Quit", ImVec2(100, 0))) {
                    app_running = false;
                    teardown_connection(session, true);
                }
            }
            ImGui::End();

            glViewport(0, 0, win_width, win_height);
            glClearColor(0.08f, 0.10f, 0.14f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            ImGui::Render();
            ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
            SDL_GL_SwapWindow(window);
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }

        if (!joined) {
            if (session.host) teardown_connection(session, true);
            if (app_running && g_running) continue;
            break;
        }

        WorldParams wp;
        wp.headless = false;
        wp.window = window;
        wp.gl_context = gl_context;
        wp.win_width = win_width;
        wp.win_height = win_height;
        wp.client_name = opts.client_name;
        wp.initial_chat = opts.initial_chat;
        wp.simulate_wasd = opts.simulate_wasd;
        wp.duration_seconds = opts.duration_seconds;
        wp.max_packets = opts.max_packets;
        wp.simulated_loss_rate = opts.simulated_loss_rate;
        wp.latency_probe = opts.latency_probe;
        WorldExit exit = run_world_loop(session, wp);
        teardown_connection(session, true);
        win_width = wp.win_width;
        win_height = wp.win_height;
        if (exit == WorldExit::Quit) {
            app_running = false;
            break;
        }
    }

    menu.shutdown();
    shutdown_platform();
    return 0;
}
