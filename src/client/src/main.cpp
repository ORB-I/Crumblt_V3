#include <iostream>
#include <iomanip>
#include <string>
#include <sstream>
#include <chrono>
#include <thread>
#include <random>
#include <csignal>
#include <atomic>
#include <cmath>
#include <vector>

#include <enet/enet.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_opengl.h>
#include <GL/gl.h>
#include <GL/glu.h>

#include "crumblt/core/room_state.hpp"
#include "crumblt/core/ecs.hpp"

namespace {
    std::atomic<bool> g_running{true};

    void signal_handler(int signal) {
        if (signal == SIGINT || signal == SIGTERM) {
            std::cout << "\n[Client] Disconnecting...\n";
            g_running = false;
        }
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

static void draw_capsule(float radius = 0.4f, float height = 1.2f, float r = 0.2f, float g = 0.85f, float b = 0.45f) {
    int segments = 16;
    float half_h = height * 0.5f;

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
    std::ostringstream ss;
    ss << "{\n"
       << "  \"type\": \"chat_message\",\n"
       << "  \"sender\": \"" << sender << "\",\n"
       << "  \"text\": \"" << text << "\"\n"
       << "}\n";
    std::string json_str = ss.str();
    ENetPacket* p = enet_packet_create(json_str.data(), json_str.size() + 1, ENET_PACKET_FLAG_RELIABLE);
    enet_peer_send(peer, 0, p);
    enet_host_flush(client);
}

static void send_player_input(ENetPeer* peer, ENetHost* client, uint32_t entity_id, const std::string& user_id, const crumblt::math::Vec3& pos) {
    std::ostringstream ss;
    ss << "{\n"
       << "  \"type\": \"player_input\",\n"
       << "  \"entity_id\": " << entity_id << ",\n"
       << "  \"user_id\": \"" << user_id << "\",\n"
       << "  \"position\": [" << pos.x << ", " << pos.y << ", " << pos.z << "]\n"
       << "}\n";
    std::string json_str = ss.str();
    ENetPacket* p = enet_packet_create(json_str.data(), json_str.size() + 1, ENET_PACKET_FLAG_RELIABLE);
    enet_peer_send(peer, 0, p);
    enet_host_flush(client);
}

int main(int argc, char* argv[]) {
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    std::string server_ip = "127.0.0.1";
    enet_uint16 server_port = 7777;
    int max_packets = -1;
    float simulated_loss_rate = 0.10f; // 10% simulated packet loss
    std::string client_name = "AvatarClient";
    std::string initial_chat = "";
    bool simulate_wasd = false;
    bool headless = false;
    int duration_seconds = -1;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--ip" && i + 1 < argc) {
            server_ip = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            server_port = static_cast<enet_uint16>(std::stoi(argv[++i]));
        } else if (arg == "--max-packets" && i + 1 < argc) {
            max_packets = std::stoi(argv[++i]);
        } else if (arg == "--drop-rate" && i + 1 < argc) {
            simulated_loss_rate = std::stof(argv[++i]);
        } else if (arg == "--name" && i + 1 < argc) {
            client_name = argv[++i];
        } else if (arg == "--chat" && i + 1 < argc) {
            initial_chat = argv[++i];
        } else if (arg == "--duration" && i + 1 < argc) {
            duration_seconds = std::stoi(argv[++i]);
        } else if (arg == "--simulate-wasd") {
            simulate_wasd = true;
        } else if (arg == "--headless") {
            headless = true;
        }
    }

    if (enet_initialize() != 0) {
        std::cerr << "[" << client_name << "] Failed to initialize ENet!\n";
        return 1;
    }

    ENetHost* client = enet_host_create(nullptr, 1, 2, 0, 0);
    if (!client) {
        std::cerr << "[" << client_name << "] Failed to create ENet client host!\n";
        enet_deinitialize();
        return 1;
    }

    ENetAddress address;
    enet_address_set_host(&address, server_ip.c_str());
    address.port = server_port;

    std::cout << "========================================\n";
    std::cout << " Starting " << client_name << "\n";
    std::cout << " Connecting to " << server_ip << ":" << server_port << " (Simulated Loss: " << (simulated_loss_rate * 100.0f) << "%)\n";
    std::cout << "========================================\n";

    ENetPeer* peer = enet_host_connect(client, &address, 2, 0);
    if (!peer) {
        std::cerr << "[" << client_name << "] No available peers for initiating an ENet connection!\n";
        enet_host_destroy(client);
        enet_deinitialize();
        return 1;
    }

    // Wait up to 5 seconds for connection to succeed
    ENetEvent event;
    if (enet_host_service(client, &event, 5000) > 0 && event.type == ENET_EVENT_TYPE_CONNECT) {
        std::cout << "[" << client_name << "] Connection to " << server_ip << ":" << server_port << " succeeded.\n";
    } else {
        enet_peer_reset(peer);
        std::cerr << "[" << client_name << "] Connection to " << server_ip << ":" << server_port << " failed!\n";
        enet_host_destroy(client);
        enet_deinitialize();
        return 1;
    }

    // Initialize SDL3 and OpenGL
    SDL_Window* window = nullptr;
    SDL_GLContext gl_context = nullptr;
    int win_width = 1024;
    int win_height = 768;

    if (!headless) {
        if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
            std::cerr << "[" << client_name << "] SDL_Init failed: " << SDL_GetError() << ". Continuing in headless mode.\n";
            headless = true;
        } else {
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
            SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
            SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);

            window = SDL_CreateWindow(
                ("Crumblt Spatial Client - " + client_name).c_str(),
                win_width, win_height,
                SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE
            );

            if (!window) {
                std::cerr << "[" << client_name << "] SDL_CreateWindow failed: " << SDL_GetError() << ". Continuing in headless mode.\n";
                headless = true;
            } else {
                gl_context = SDL_GL_CreateContext(window);
                if (!gl_context) {
                    std::cerr << "[" << client_name << "] SDL_GL_CreateContext failed: " << SDL_GetError() << ". Continuing in headless mode.\n";
                    headless = true;
                } else {
                    SDL_GL_SetSwapInterval(1);
                    glEnable(GL_DEPTH_TEST);
                    glDepthFunc(GL_LEQUAL);
                    std::cout << "[Client] SDL3 Window and OpenGL Context initialized successfully.\n";
                }
            }
        }
    }

    std::mt19937 rng(1337 + std::hash<std::string>{}(client_name));
    std::uniform_real_distribution<float> dist(0.0f, 1.0f);

    int received_count = 0;
    int dropped_count = 0;
    int processed_count = 0;

    crumblt::Registry client_registry;
    crumblt::WorldSnapshot current_snapshot;

    // Local player avatar state
    uint32_t my_entity_id = 100 + (std::abs(static_cast<int>(std::hash<std::string>{}(client_name))) % 900);
    crumblt::math::Vec3 player_pos(0.0f, 1.0f, 4.0f);
    float move_speed = 5.0f; // units per second
    auto last_input_time = std::chrono::steady_clock::now();
    auto last_frame_time = std::chrono::steady_clock::now();

    // Send initial avatar presence to server
    send_player_input(peer, client, my_entity_id, client_name, player_pos);
    std::cout << "[" << client_name << "] Spawned Local Player Avatar Entity ID " << my_entity_id
              << " at initial position [" << player_pos.x << ", " << player_pos.y << ", " << player_pos.z << "]\n";

    if (!initial_chat.empty()) {
        send_chat_message(peer, client, client_name, initial_chat);
        std::cout << "[" << client_name << "] Dispatched initial chat message: \"" << initial_chat << "\"\n";
    }

    bool in_chat_mode = false;
    std::string chat_input_buffer = "";

    std::cout << "\n=======================================================\n";
    std::cout << " CONTROLS:\n";
    std::cout << "  - WASD / Arrow Keys : Move avatar\n";
    std::cout << "  - Space / LShift    : Ascend / Descend\n";
    std::cout << "  - '/' or Enter      : Open text chat\n";
    std::cout << "=======================================================\n\n";

    auto client_start_time = std::chrono::steady_clock::now();

    while (g_running) {
        auto frame_now = std::chrono::steady_clock::now();
        if (duration_seconds > 0) {
            auto total_elapsed = std::chrono::duration_cast<std::chrono::seconds>(frame_now - client_start_time).count();
            if (total_elapsed >= duration_seconds) {
                std::cout << "[" << client_name << "] Duration limit reached (" << duration_seconds << "s). Disconnecting...\n";
                g_running = false;
            }
        }
        float dt = std::chrono::duration<float>(frame_now - last_frame_time).count();
        last_frame_time = frame_now;
        if (dt > 0.1f) dt = 0.1f;

        // 1. Process SDL window events, interactive Chat and WASD input
        bool moved = false;
        if (!headless && window) {
            SDL_Event sdl_event;
            while (SDL_PollEvent(&sdl_event)) {
                if (sdl_event.type == SDL_EVENT_QUIT) {
                    g_running = false;
                } else if (sdl_event.type == SDL_EVENT_WINDOW_RESIZED) {
                    win_width = sdl_event.window.data1;
                    win_height = sdl_event.window.data2;
                } else if (sdl_event.type == SDL_EVENT_KEY_DOWN) {
                    if (!in_chat_mode) {
                        if (sdl_event.key.key == SDLK_SLASH || sdl_event.key.key == SDLK_RETURN) {
                            in_chat_mode = true;
                            chat_input_buffer.clear();
                            SDL_StartTextInput(window);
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
                            SDL_StopTextInput(window);
                        } else if (sdl_event.key.key == SDLK_ESCAPE) {
                            chat_input_buffer.clear();
                            in_chat_mode = false;
                            SDL_StopTextInput(window);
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

            if (!in_chat_mode) {
                const bool* key_state = SDL_GetKeyboardState(nullptr);
                if (key_state) {
                    if (key_state[SDL_SCANCODE_W] || key_state[SDL_SCANCODE_UP]) {
                        player_pos.z -= move_speed * dt;
                        moved = true;
                    }
                    if (key_state[SDL_SCANCODE_S] || key_state[SDL_SCANCODE_DOWN]) {
                        player_pos.z += move_speed * dt;
                        moved = true;
                    }
                    if (key_state[SDL_SCANCODE_A] || key_state[SDL_SCANCODE_LEFT]) {
                        player_pos.x -= move_speed * dt;
                        moved = true;
                    }
                    if (key_state[SDL_SCANCODE_D] || key_state[SDL_SCANCODE_RIGHT]) {
                        player_pos.x += move_speed * dt;
                        moved = true;
                    }
                    if (key_state[SDL_SCANCODE_SPACE]) {
                        player_pos.y += move_speed * dt;
                        moved = true;
                    }
                    if (key_state[SDL_SCANCODE_LSHIFT]) {
                        player_pos.y = std::max(0.5f, player_pos.y - move_speed * dt);
                        moved = true;
                    }
                }
            }
        }

        // Simulated WASD step for test/automated execution
        if (simulate_wasd && processed_count > 0) {
            static int wasd_step = 0;
            if (wasd_step < 5) {
                wasd_step++;
                player_pos.x += 0.5f;
                player_pos.z -= 0.75f;
                moved = true;
                std::cout << "[" << client_name << "] [WASD Input Triggered] Step " << wasd_step
                          << " -> Local Player Pos: [" << player_pos.x << ", " << player_pos.y << ", " << player_pos.z << "]\n";
            }
        }

        // Send position update to server if moved
        if (moved) {
            auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_input_time).count() >= 30) {
                last_input_time = now;
                send_player_input(peer, client, my_entity_id, client_name, player_pos);
            }
        }

        // 2. Process ENet network events
        while (enet_host_service(client, &event, 0) > 0) {
            switch (event.type) {
                case ENET_EVENT_TYPE_RECEIVE: {
                    received_count++;
                    bool is_late_join_sync = (event.channelID == 0);

                    // Simulate packet loss on unsequenced snapshots (channel 1)
                    if (!is_late_join_sync && dist(rng) < simulated_loss_rate) {
                        dropped_count++;
                        std::cout << "[" << client_name << "] [SIMULATED PACKET DROP] Dropped snapshot #" << received_count
                                  << " (Total Dropped: " << dropped_count << "/" << received_count << ")\n";
                        enet_packet_destroy(event.packet);
                        break;
                    }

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
                            if (q1 != std::string::npos && q2 != std::string::npos) sender = payload.substr(q1 + 1, q2 - q1 - 1);
                        }
                        size_t t_pos = payload.find("\"text\"");
                        if (t_pos != std::string::npos) {
                            size_t c = payload.find(':', t_pos);
                            size_t q1 = payload.find('\"', c);
                            size_t q2 = payload.find('\"', q1 + 1);
                            if (q1 != std::string::npos && q2 != std::string::npos) text = payload.substr(q1 + 1, q2 - q1 - 1);
                        }
                        std::cout << "\n=======================================================\n";
                        std::cout << " [CHAT] [" << sender << "]: " << text << "\n";
                        std::cout << "=======================================================\n\n";
                    } else {
                        crumblt::WorldSnapshot incoming_snapshot;
                        if (crumblt::WorldSnapshot::from_json(payload, incoming_snapshot)) {
                            current_snapshot = incoming_snapshot;
                            current_snapshot.apply_to(client_registry);
                            processed_count++;

                            std::cout << "[" << client_name << "] " << (is_late_join_sync ? "[LATE-JOIN ECS SYNC]" : "[ECS Snapshot]")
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

                    if (max_packets > 0 && processed_count >= max_packets) {
                        std::cout << "[" << client_name << "] Target processed packet count (" << max_packets << ") reached. Exiting...\n";
                        g_running = false;
                    }
                    break;
                }
                case ENET_EVENT_TYPE_DISCONNECT: {
                    std::cout << "[" << client_name << "] Disconnected from server.\n";
                    g_running = false;
                    break;
                }
                case ENET_EVENT_TYPE_NONE:
                case ENET_EVENT_TYPE_CONNECT:
                    break;
            }
        }

        // 3. Render 3D OpenGL Scene
        if (!headless && window && gl_context) {
            glViewport(0, 0, win_width, win_height);
            // Clear to nice spatial blue-gray color
            glClearColor(0.12f, 0.15f, 0.22f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

            float aspect = static_cast<float>(win_width) / static_cast<float>(win_height > 0 ? win_height : 1);
            setup_perspective(60.0f, aspect, 0.1f, 1000.0f);

            // Setup camera view
            glMatrixMode(GL_MODELVIEW);
            glLoadIdentity();
            // Position camera looking slightly down at origin / entities
            gluLookAt(
                0.0, 7.0, 14.0,  // Eye position
                0.0, 1.5, 0.0,   // Look-at center
                0.0, 1.0, 0.0    // Up vector
            );

            // Draw spatial grid floor
            draw_grid(20.0f, 1.0f);

            // Render all entities with Transform and Mesh from current snapshot
            for (const auto& entity : current_snapshot.entities) {
                if (entity.has_transform) {
                    glPushMatrix();
                    glTranslatef(entity.transform.position.x, entity.transform.position.y, entity.transform.position.z);
                    apply_rotation(entity.transform.rotation);
                    glScalef(entity.transform.scale.x, entity.transform.scale.y, entity.transform.scale.z);

                    // Render capsule for avatars / player entities, orb/pyramid/cube for props
                    if (entity.has_avatar || entity.id == my_entity_id || entity.mesh.mesh_asset.find("avatar") != std::string::npos) {
                        bool is_local = (entity.id == my_entity_id);
                        if (is_local) {
                            // Bright cyan/green for local avatar
                            draw_capsule(0.45f, 1.3f, 0.1f, 0.9f, 0.8f);
                        } else {
                            // Green for other remote avatars
                            draw_capsule(0.4f, 1.2f, 0.2f, 0.85f, 0.4f);
                        }
                    } else if (entity.mesh.mesh_asset.find("ugc_orb") != std::string::npos) {
                        // Render glowing WASM UGC Orb
                        draw_orb(0.5f, entity.mesh.tint_color.x, entity.mesh.tint_color.y, entity.mesh.tint_color.z);
                    } else if (entity.mesh.mesh_asset.find("ugc_pyramid") != std::string::npos) {
                        // Render WASM UGC Pyramid
                        draw_pyramid(1.0f, entity.mesh.tint_color.x, entity.mesh.tint_color.y, entity.mesh.tint_color.z);
                    } else {
                        // Standard mesh / cube primitive
                        float r = entity.mesh.tint_color.x * 0.85f;
                        float g = entity.mesh.tint_color.y * 0.65f;
                        float b = entity.mesh.tint_color.z * 0.35f;
                        draw_cube(1.0f, r, g, b);
                    }

                    glPopMatrix();
                }
            }

            SDL_GL_SwapWindow(window);
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(16)); // ~60 FPS
    }

    std::cout << "========================================\n";
    std::cout << "[" << client_name << "] Summary: Total Packets: " << received_count
              << ", Processed: " << processed_count
              << ", Dropped: " << dropped_count << "\n";
    std::cout << "[" << client_name << "] Client execution finished.\n";
    std::cout << "========================================\n";

    if (gl_context) {
        SDL_GL_DestroyContext(gl_context);
    }
    if (window) {
        SDL_DestroyWindow(window);
    }
    if (!headless) {
        SDL_Quit();
    }

    enet_peer_disconnect_now(peer, 0);
    enet_host_flush(client);
    enet_host_destroy(client);
    enet_deinitialize();

    return 0;
}
