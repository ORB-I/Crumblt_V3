#include <iostream>
#include <string>
#include <chrono>
#include <thread>
#include <csignal>
#include <atomic>
#include <optional>
#include <sstream>
#include <vector>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <functional>
#include <cctype>
#include <cstdlib>
#include <mutex>

#include <SDL3/SDL.h>
#include <SDL3/SDL_opengl.h>
#include <GL/gl.h>
#include <GL/glu.h>
#include <enet/enet.h>

#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_opengl3.h"
#include "misc/cpp/imgui_stdlib.h"
#include "ImGuizmo.h"

#include "crumblt/core/ecs.hpp"
#include "crumblt/core/room_state.hpp"
#include "crumblt/core/assets.hpp"
#include "crumblt/core/wasm_sandbox.hpp"
#include "crumblt/core/imgui_style.hpp"
#include "crumblt/core/physics.hpp"
#include "studio_types.hpp"
#include "studio_all.hpp"
#include "studio_headless.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#endif

namespace {
using crumblt::studio_types::g_running;
using crumblt::studio_types::g_enet_ready;
using crumblt::studio_types::g_last_draw_calls;

struct EnetScope {
    bool initialized{false};
    EnetScope() { initialized = (enet_initialize() == 0); }
    ~EnetScope() { if (initialized) enet_deinitialize(); }
    EnetScope(const EnetScope&) = delete;
    EnetScope& operator=(const EnetScope&) = delete;
};

void signal_handler(int signal) {
    if (signal == SIGINT || signal == SIGTERM) {
        std::cout << "\n[Studio] Shutting down...\n";
        g_running = false;
    }
}

} // namespace

#ifdef _WIN32
// Windowed subsystem (WIN32_EXECUTABLE): no console window when launched
// by the launcher or Explorer. Headless modes still need stdout, so
// re-attach to the parent console only when a console flag is present
// and no usable stdout handle was inherited (e.g. pipe capture).
static void attach_parent_console_for_cli(int argc, char* argv[]) {
    static const char* kConsoleFlags[] = { "--headless", "--duration", "--frames", "--help", "-h" };
    bool cli = false;
    for (int i = 1; i < argc && !cli; ++i) {
        for (const char* f : kConsoleFlags) {
            if (std::string(argv[i]) == f) { cli = true; break; }
        }
    }
    if (!cli) return;
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out && out != INVALID_HANDLE_VALUE) return;
    if (!AttachConsole(ATTACH_PARENT_PROCESS)) return;
    FILE* dummy = nullptr;
    freopen_s(&dummy, "CONOUT$", "w", stdout);
    freopen_s(&dummy, "CONOUT$", "w", stderr);
    freopen_s(&dummy, "CONIN$", "r", stdin);
}
#endif

int main(int argc, char* argv[]) {
#ifdef _WIN32
attach_parent_console_for_cli(argc, argv);
#endif
std::signal(SIGINT, signal_handler);
std::signal(SIGTERM, signal_handler);

int duration_seconds = -1;
int max_frames = -1;
bool headless = false;

for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--duration" && i + 1 < argc) {
        duration_seconds = std::stoi(argv[++i]);
    } else if (arg == "--frames" && i + 1 < argc) {
        max_frames = std::stoi(argv[++i]);
    } else if (arg == "--headless") {
        headless = true;
    }
}

EnetScope enet_scope;
g_enet_ready = enet_scope.initialized;
if (!g_enet_ready) {
    std::cerr << "[Studio] Warning: ENet failed to initialize; Play Mode will be unavailable.\n";
}

std::cout << "========================================\n";
std::cout << " Starting Crumblt Studio\n";
std::cout << " Scene Hierarchy & Inspector\n";
std::cout << "========================================\n";

// 1. Create local ECS Registry instance
crumblt::Registry registry;
AssetCache asset_cache;

// 2. Load default ECS snapshot into Studio registry
crumblt::WorldSnapshot default_snapshot = crumblt::WorldSnapshot::create_default();
default_snapshot.apply_to(registry);
std::cout << "[Studio] Loaded default world snapshot into local ECS registry ("
          << default_snapshot.entities.size() << " entities initialized).\n";

entt::entity selected_entity = entt::null;

if (headless) { const int rc = crumblt::studio_headless::run_headless_self_tests(registry, asset_cache, selected_entity); return rc; }

// Initialize SDL3
if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
    std::cerr << "[Studio] SDL_Init failed: " << SDL_GetError() << "\n";
    return 1;
}

// Configure OpenGL attributes
SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);

int win_width = 1280;
int win_height = 720;
SDL_Window* window = SDL_CreateWindow(
    "Crumblt Studio - Scene Hierarchy & Inspector",
    win_width,
    win_height,
    SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE
);

if (!window) {
    std::cerr << "[Studio] SDL_CreateWindow failed: " << SDL_GetError() << "\n";
    SDL_Quit();
    return 1;
}

SDL_GLContext gl_context = SDL_GL_CreateContext(window);
if (!gl_context) {
    std::cerr << "[Studio] SDL_GL_CreateContext failed: " << SDL_GetError() << "\n";
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 1;
}

SDL_GL_MakeCurrent(window, gl_context);
SDL_GL_SetSwapInterval(1); // Enable VSync

std::cout << "[Studio] SDL3 Window and OpenGL Context initialized.\n";

// Setup Dear ImGui context
IMGUI_CHECKVERSION();
ImGui::CreateContext();
ImGuiIO& io = ImGui::GetIO();
io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;

// Setup Dear ImGui style
ImGui::StyleColorsDark();
crumblt::ui_theme::apply_v1_dark_style();

// Setup Platform/Renderer backends
if (!ImGui_ImplSDL3_InitForOpenGL(window, gl_context)) {
    std::cerr << "[Studio] ImGui_ImplSDL3_InitForOpenGL failed!\n";
    ImGui::DestroyContext();
    SDL_GL_DestroyContext(gl_context);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 1;
}

const char* glsl_version = "#version 130";
if (!ImGui_ImplOpenGL3_Init(glsl_version)) {
    std::cerr << "[Studio] ImGui_ImplOpenGL3_Init failed!\n";
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_GL_DestroyContext(gl_context);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 1;
}

std::cout << "[Studio] Dear ImGui initialized successfully (Docking branch).\n";

PlaySession session;
Camera camera;
ProjectState project;
GizmoState gizmo;
entt::entity hovered_entity = entt::null;
ViewportRect viewport_rect;
DeveloperConsole console(registry, asset_cache, selected_entity, session, camera, viewport_rect,
                         project, gizmo, hovered_entity);

auto start_time = std::chrono::steady_clock::now();
auto last_frame_time = std::chrono::steady_clock::now();
int frame_count = 0;

while (g_running) {
    auto now = std::chrono::steady_clock::now();
    float dt = std::chrono::duration<float>(now - last_frame_time).count();
    last_frame_time = now;
    if (dt > 0.1f) dt = 0.1f;

    if (duration_seconds > 0) {
        auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - start_time).count();
        if (elapsed >= duration_seconds) {
            std::cout << "[Studio] Duration limit reached (" << duration_seconds << "s). Exiting loop...\n";
            g_running = false;
        }
    }

    if (max_frames > 0 && frame_count >= max_frames) {
        std::cout << "[Studio] Frame limit reached (" << max_frames << " frames). Exiting loop...\n";
        g_running = false;
    }

    // Service Studio ENet client events when in Play Mode
    if (session.is_playing && session.client_host) {
        ENetEvent net_ev;
        while (enet_host_service(session.client_host, &net_ev, 0) > 0) {
            if (net_ev.type == ENET_EVENT_TYPE_CONNECT) {
                session.client_connected = true;
            } else if (net_ev.type == ENET_EVENT_TYPE_DISCONNECT) {
                session.client_connected = false;
                session.server_peer = nullptr;
            } else if (net_ev.type == ENET_EVENT_TYPE_RECEIVE) {
                std::string payload(reinterpret_cast<char*>(net_ev.packet->data), net_ev.packet->dataLength);
                while (!payload.empty() && payload.back() == '\0') payload.pop_back();
                enet_packet_destroy(net_ev.packet);
                crumblt::WorldSnapshot incoming_snap;
                if (crumblt::WorldSnapshot::from_json(payload, incoming_snap)) {
                    // Capture authoritative + grounded BEFORE apply writes
                    // server Y into the avatar transform (that write is the
                    // old snap; reconcile rewinds from the snapshot values).
                    bool have_auth = false;
                    crumblt::math::Vec3 auth_pos{};
                    bool auth_grounded = true;
                    uint64_t auth_acked = 0;
                    for (const auto& e : incoming_snap.entities) {
                        if (e.id == session.my_avatar_id && e.has_transform) {
                            have_auth = true;
                            auth_pos = e.transform.position;
                            auth_grounded = e.has_avatar ? e.avatar.is_grounded : true;
                            auth_acked = e.has_avatar ? e.avatar.acked_input_seq : 0;
                        }
                    }
                    crumblt::studio_play::push_play_interp_transform(
                        session, incoming_snap, std::chrono::steady_clock::now());
                    if (session.preserved_play_entity_ids.empty())
                        incoming_snap.apply_to(registry);
                    else
                        incoming_snap.apply_to_preserving_server_only(
                            registry, session.preserved_play_entity_ids);
                    if (have_auth) {
                        // Rebuild a one-entity view carrying the authoritative
                        // transform so reconcile compares against the server
                        // position, not the just-applied registry value.
                        crumblt::WorldSnapshot auth_snap = incoming_snap;
                        for (auto& e : auth_snap.entities) {
                            if (e.id == session.my_avatar_id) { e.transform.position = auth_pos; }
                        }
                        (void)auth_grounded;
                        (void)auth_acked;
                        crumblt::studio_play::reconcile_play_camera(session, camera, registry, auth_snap);
                        // Restore predicted camera into the local avatar entity
                        // so rendering/hierarchy do not snap to server Y.
                        crumblt::studio_play::sync_local_play_avatar(registry, session, camera.pos);
                    }
                    if (play_debug_enabled()) {
                        static std::atomic<uint32_t> debug_apply{0};
                        if ((debug_apply.fetch_add(1) % 30u) == 0u) {
                            for (auto [dbg_entity, dbg_avatar] :
                                 registry.view<const crumblt::ecs::Avatar>().each()) {
                                const auto* dbg_tf =
                                    registry.try_get<crumblt::ecs::Transform>(dbg_entity);
                                std::cout << "[Studio][debug] client avatar="
                                          << static_cast<uint32_t>(dbg_entity)
                                          << " my_avatar=" << session.my_avatar_id
                                          << " pos=["
                                          << (dbg_tf ? dbg_tf->position.x : 0.0f) << ", "
                                          << (dbg_tf ? dbg_tf->position.y : 0.0f) << ", "
                                          << (dbg_tf ? dbg_tf->position.z : 0.0f)
                                          << "] camera=["
                                          << camera.pos.x << ", " << camera.pos.y << ", "
                                          << camera.pos.z << "]\n";
                            }
                        }
                    }
                }
            }
        }
    }

    // Poll SDL events
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        ImGui_ImplSDL3_ProcessEvent(&event);
        if (event.type == SDL_EVENT_QUIT) {
            g_running = false;
        }
        if (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && event.window.windowID == SDL_GetWindowID(window)) {
            g_running = false;
        }
    }

    // 1. Clear the backbuffer behind the editor UI panels
    int display_w = 0, display_h = 0;
    SDL_GetWindowSizeInPixels(window, &display_w, &display_h);
    glViewport(0, 0, display_w, display_h);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0.07f, 0.08f, 0.11f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    // 2. Start Dear ImGui frame and build the Studio UI (captures Viewport rect)
    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();
    ImGuizmo::BeginFrame();

    // 3. Render Studio UI: Toolbar, Viewport controls, Hierarchy, and Inspector
    console.update_frame(dt, frame_count, g_last_draw_calls);
    render_ui(registry, asset_cache, selected_entity, session, camera, dt, viewport_rect, project, gizmo, hovered_entity, console);
    ImGui::Render();

    // 4. Render the 3D scene clipped to the Viewport window content area
    if (viewport_rect.valid) {
        const ImVec2 fb_scale = io.DisplayFramebufferScale;
        const int vx = static_cast<int>(std::lround(viewport_rect.x * fb_scale.x));
        const int vy_top = static_cast<int>(std::lround(viewport_rect.y * fb_scale.y));
        const int vw = static_cast<int>(std::lround(viewport_rect.width * fb_scale.x));
        const int vh = static_cast<int>(std::lround(viewport_rect.height * fb_scale.y));
        const int vy_gl = display_h - (vy_top + vh);
        render_scene_3d(registry, asset_cache, camera, display_w, display_h,
                        vx, vy_gl, vw, vh,
                        session.is_playing.load(), session.my_avatar_id,
                        selected_entity, hovered_entity, &session);
    }

    // 5. Draw ImGui windows/controls on top of the 3D scene
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

    SDL_GL_SwapWindow(window);
    frame_count++;
}

std::cout << "[Studio] Rendered " << frame_count << " frames. Shutting down...\n";

stop_play_mode(session, &registry);

// Cleanup
ImGui_ImplOpenGL3_Shutdown();
ImGui_ImplSDL3_Shutdown();
ImGui::DestroyContext();

SDL_GL_DestroyContext(gl_context);
SDL_DestroyWindow(window);
SDL_Quit();

std::cout << "[Studio] Shutdown complete.\n";
return 0;
}
