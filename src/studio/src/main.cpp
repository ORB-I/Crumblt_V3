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
#include "crumblt/core/studio_plugins.hpp"
#include "crumblt/core/imgui_style.hpp"
#include "crumblt/core/aa_gl.hpp"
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
    static const char* kConsoleFlags[] = { "--headless", "--duration", "--frames", "--help", "-h", "--capture-quality", "--capture-rt", "--aa" };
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
std::string capture_quality_path;
std::string capture_rt_path;
std::string aa_arg;

for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--duration" && i + 1 < argc) {
        duration_seconds = std::stoi(argv[++i]);
    } else if (arg == "--frames" && i + 1 < argc) {
        max_frames = std::stoi(argv[++i]);
    } else if (arg == "--headless") {
        headless = true;
    } else if (arg == "--capture-quality" && i + 1 < argc) {
        capture_quality_path = argv[++i];
    } else if (arg == "--capture-rt" && i + 1 < argc) {
        capture_rt_path = argv[++i];
    } else if (arg == "--aa" && i + 1 < argc) {
        aa_arg = argv[++i];
    }
}
if (!aa_arg.empty()) {
    crumblt::render::AntiAliasingMode aa;
    if (!crumblt::render::parse_aa_mode(aa_arg, aa)) {
        std::cerr << "[Studio] Invalid --aa value (want off|fxaa|dynamic)\n";
        return 2;
    }
    crumblt::render::set_aa_mode(aa);
    std::cout << "[Studio] Anti-aliasing: " << crumblt::render::aa_mode_name(aa) << "\n";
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
// M8 Studio plugins: the legacy ImGui editor manages plugin lifecycle through
// the Plugins window and the console; plugin panels, menus and toolbar items
// render in Qt Studio only.
crumblt::studio_plugins::PluginManager legacy_plugins;
bool legacy_plugins_ready = false;
{
    const char* cfg_env = std::getenv("CRUMBLT_STUDIO_CONFIG_DIR");
    std::filesystem::path config_dir;
    if (cfg_env && *cfg_env) {
        config_dir = cfg_env;
    } else {
        const char* appdata = std::getenv("APPDATA");
        config_dir = (appdata && *appdata) ? (std::filesystem::path(appdata) / "Crumblt" / "Studio")
                                           : std::filesystem::path("crumblt-studio-config");
    }
    std::string plugin_config_error;
    if (legacy_plugins.configure(config_dir.string(), "", plugin_config_error)) {
        legacy_plugins.set_ui_available(false);
        legacy_plugins.set_scene(&registry, nullptr, nullptr, &selected_entity, nullptr);
        console.plugins = &legacy_plugins;
        legacy_plugins.scan();
        legacy_plugins.startup();
        legacy_plugins_ready = true;
    } else {
        std::cerr << "[Studio] Plugin manager unavailable: " << plugin_config_error << "\n";
    }
}
// --capture-quality: Studio edit-viewport shadow proof (mirrors the client
// harness). Renders the real render_scene_3d scene (default snapshot + one
// floating cube) in Primitive and Standard, stitches side by side, and
// checks the Standard panel carries a real cast shadow on the ground
// (pixels darkened vs the caster-hidden render, outside the cube's own
// screen footprint). Exits before the editor loop so no project/login
// state is touched; local_avatar_id is 888 to match the real UI default
// (any other value risks misclassifying scene entities as the avatar).
if (!capture_quality_path.empty()) {
    const int W = 640, H = 480;
    SDL_SetWindowSize(window, W, H);
    SDL_HideWindow(window);
    { entt::entity cube = registry.create();
      registry.emplace<crumblt::ecs::Name>(cube, std::string("CaptureCube"));
      registry.emplace<crumblt::ecs::Transform>(cube, crumblt::math::Vec3{0.0f, 1.2f, 0.0f}, crumblt::math::Quat::identity(), crumblt::math::Vec3{1.0f, 1.0f, 1.0f});
      crumblt::ecs::Mesh cm;
      cm.cast_shadows = true;
      cm.is_visible = true;
      registry.emplace<crumblt::ecs::Mesh>(cube, cm); }
    // Sky-sun + vignette proof: a SunField toward the default camera
    // direction (so the sky disc is in frame) and a strong vignette.
    { entt::entity sun_ent = registry.create();
      registry.emplace<crumblt::ecs::Name>(sun_ent, std::string("CaptureSun"));
      crumblt::ecs::SunField sf;
      sf.intensity = 1.0f;
      sf.color = crumblt::math::Vec3{1.0f, 0.93f, 0.75f};
      sf.cast_shadows = true;
      sf.direction = crumblt::math::Vec3{-4.0f, 3.0f, -6.0f}; // toward the capture camera view so the sky disc is in frame
      registry.emplace<crumblt::ecs::SunField>(sun_ent, sf);
      registry.emplace<crumblt::ecs::Placement>(sun_ent, crumblt::ecs::Placement{0, false, "Lighting"}); }
    { entt::entity vig_ent = registry.create();
      registry.emplace<crumblt::ecs::Name>(vig_ent, std::string("CaptureVignette"));
      crumblt::ecs::PostEffect pe;
      pe.kind = "vignette";
      pe.enabled = true;
      pe.strength = 1.2f;
      registry.emplace<crumblt::ecs::PostEffect>(vig_ent, pe);
      registry.emplace<crumblt::ecs::Placement>(vig_ent, crumblt::ecs::Placement{0, false, "Lighting"}); }
    Camera cap_cam;
    cap_cam.pos = crumblt::math::Vec3{5.0f, 4.5f, 7.0f};
    cap_cam.target = crumblt::math::Vec3{0.3f, 0.5f, -0.6f}; // proven framing: cube + ground shadow in frame (sky disc visible when sun is in view)
    auto render_one = [&](crumblt::render::QualityTier tier) {
        crumblt::studio_render::set_quality_tier(tier);
        glGetError();
        crumblt::studio_play::render_scene_3d(registry, asset_cache, cap_cam, W, H, 0, 0, W, H, false, 888u, entt::null, entt::null, nullptr);
        glFinish();
        std::vector<unsigned char> pixels(static_cast<size_t>(W) * H * 3);
        glReadPixels(0, 0, W, H, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());
        return pixels;
    };
    (void)render_one(crumblt::render::QualityTier::Standard); // warmup: first-frame GL state can swallow draws
    auto right = render_one(crumblt::render::QualityTier::Standard);
    std::vector<unsigned char> right_nocast;
    { auto view = registry.view<crumblt::ecs::Name>();
      for (auto e : view) { auto* nm = registry.try_get<crumblt::ecs::Name>(e); auto* cm = registry.try_get<crumblt::ecs::Mesh>(e); if (nm && nm->value == "CaptureCube" && cm) cm->is_visible = false; }
      right_nocast = render_one(crumblt::render::QualityTier::Standard);
      for (auto e : view) { auto* nm = registry.try_get<crumblt::ecs::Name>(e); auto* cm = registry.try_get<crumblt::ecs::Mesh>(e); if (nm && nm->value == "CaptureCube" && cm) cm->is_visible = true; } }
    auto left = render_one(crumblt::render::QualityTier::Primitive);
    std::vector<unsigned char> out(static_cast<size_t>(W * 2) * H * 3);
    for (int y = 0; y < H; ++y) {
        const int src_y = H - 1 - y;
        const unsigned char* lrow = &left[static_cast<size_t>(src_y) * W * 3];
        const unsigned char* rrow = &right[static_cast<size_t>(src_y) * W * 3];
        unsigned char* orow = &out[static_cast<size_t>(y) * W * 2 * 3];
        std::memcpy(orow, lrow, static_cast<size_t>(W) * 3);
        std::memcpy(orow + static_cast<size_t>(W) * 3, rrow, static_cast<size_t>(W) * 3);
    }
    auto lum = [](const unsigned char* p) { return (static_cast<int>(p[0]) + p[1] + p[2]) / 3; };
    long left_nonsky = 0, right_nonsky = 0;
    for (int i = 0; i < W * H; ++i) {
        if (std::abs(lum(&left[static_cast<size_t>(i) * 3]) - 40) > 12) ++left_nonsky;
        if (std::abs(lum(&right[static_cast<size_t>(i) * 3]) - 40) > 12) ++right_nonsky;
    }
    // Cube footprint: pixels where hiding the caster changed the image a lot.
    long occ_x0 = 99999, occ_x1 = 0, occ_y0 = 99999, occ_y1 = 0;
    for (int i = 0; i < W * H; ++i) {
        const unsigned char* cp = &right_nocast[static_cast<size_t>(i) * 3];
        const unsigned char* rp = &right[static_cast<size_t>(i) * 3];
        if (std::abs((int)cp[0] - (int)rp[0]) > 40 || std::abs((int)cp[1] - (int)rp[1]) > 40 || std::abs((int)cp[2] - (int)rp[2]) > 40) {
            long px = i % W, py = i / W;
            occ_x0 = std::min(occ_x0, px); occ_x1 = std::max(occ_x1, px);
            occ_y0 = std::min(occ_y0, py); occ_y1 = std::max(occ_y1, py);
        }
    }
    // Cast shadow: ground pixels outside the cube footprint that darkened
    // when the caster was shown (soft PCF edges drop luminance by ~8-35).
    long outside_darkened = 0;
    const bool have_occupier = occ_x1 >= occ_x0 && occ_y1 >= occ_y0;
    if (have_occupier) {
        for (int i = 0; i < W * H; ++i) {
            long px = i % W, py = i / W;
            if (px >= occ_x0 - 3 && px <= occ_x1 + 3 && py >= occ_y0 - 3 && py <= occ_y1 + 3) continue;
            long drop = lum(&right_nocast[static_cast<size_t>(i) * 3]) - lum(&right[static_cast<size_t>(i) * 3]);
            if (drop > 8) ++outside_darkened;
        }
    }
    constexpr long kMinShadowPixels = 200;
    const bool shadow_ok = have_occupier && outside_darkened >= kMinShadowPixels && left_nonsky > W * H / 8 && right_nonsky > W * H / 8;
    bool wrote = crumblt::studio_render::write_rgb_png(capture_quality_path, out, W * 2, H);
    std::cout << "[Studio] Quality capture: " << (wrote ? "wrote " : "FAILED to write ") << capture_quality_path << " (left=Primitive, right=Standard)\n";
    std::cout << "[Studio] Shadow check: cast-shadow pixels outside cube=" << outside_darkened << " (min " << kMinShadowPixels << "), non-sky L/R=" << left_nonsky << "/" << right_nonsky << " -> " << (shadow_ok ? "PASS" : "FAIL") << "\n";
    std::cout.flush(); std::cerr.flush();
    std::_Exit((wrote && shadow_ok) ? 0 : 1);
}

// --capture-rt: software ray-traced proof. Renders the editor scene through
// the Ray Traced tier (cube, orb, pyramid, capsule, grid, sun, vignette) and
// writes a standalone PNG. The check re-renders with the cube hidden and
// counts pixels that brighten: traced soft-shadow pixels outside the cube.
if (!capture_rt_path.empty()) {
    const int W = 640, H = 480;
    SDL_SetWindowSize(window, W, H);
    SDL_HideWindow(window);
    auto add_mesh = [&](const char* name, const char* asset, crumblt::math::Vec3 pos,
                        float rot_y_deg, crumblt::math::Vec3 tint, bool avatar) {
        entt::entity e = registry.create();
        registry.emplace<crumblt::ecs::Name>(e, std::string(name));
        const float a = rot_y_deg * 3.14159265f / 180.0f;
        const crumblt::math::Quat q{0.0f, std::sin(a * 0.5f), 0.0f, std::cos(a * 0.5f)};
        registry.emplace<crumblt::ecs::Transform>(e, pos, q, crumblt::math::Vec3{1.0f, 1.0f, 1.0f});
        if (avatar) {
            registry.emplace<crumblt::ecs::Avatar>(e);
        } else {
            crumblt::ecs::Mesh m;
            m.mesh_asset = asset;
            m.tint_color = tint;
            m.is_visible = true;
            m.cast_shadows = true;
            registry.emplace<crumblt::ecs::Mesh>(e, m);
        }
        return e;
    };
    entt::entity rt_cube = add_mesh("RTCube", "models/primitive_cube.obj", {0.0f, 0.5f, 0.0f}, 15.0f, {0.85f, 0.55f, 0.25f}, false);
    add_mesh("RTOrb", "ugc_orb", {-2.0f, 0.55f, 0.7f}, 0.0f, {0.2f, 0.75f, 0.95f}, false);
    add_mesh("RTPyramid", "ugc_pyramid", {2.0f, 0.5f, -0.4f}, 30.0f, {0.85f, 0.25f, 0.85f}, false);
    entt::entity rt_capsule = add_mesh("RTCapsule", "avatar_capsule", {1.0f, 1.0f, 1.3f}, 0.0f, {0.2f, 0.85f, 0.4f}, true);
    { entt::entity sun_ent = registry.create();
      registry.emplace<crumblt::ecs::Name>(sun_ent, std::string("RTSun"));
      crumblt::ecs::SunField sf;
      sf.intensity = 1.0f;
      sf.color = crumblt::math::Vec3{1.0f, 0.93f, 0.75f};
      sf.cast_shadows = true;
      sf.direction = crumblt::math::Vec3{-4.0f, 3.0f, -6.0f};
      registry.emplace<crumblt::ecs::SunField>(sun_ent, sf);
      registry.emplace<crumblt::ecs::Placement>(sun_ent, crumblt::ecs::Placement{0, false, "Lighting"}); }
    { entt::entity vig_ent = registry.create();
      registry.emplace<crumblt::ecs::Name>(vig_ent, std::string("RTVignette"));
      crumblt::ecs::PostEffect pe;
      pe.kind = "vignette"; pe.enabled = true; pe.strength = 0.9f;
      registry.emplace<crumblt::ecs::PostEffect>(vig_ent, pe);
      registry.emplace<crumblt::ecs::Placement>(vig_ent, crumblt::ecs::Placement{0, false, "Lighting"}); }
    Camera cap_cam;
    cap_cam.pos = crumblt::math::Vec3{5.6f, 4.2f, 7.4f};
    cap_cam.target = crumblt::math::Vec3{0.0f, 0.7f, 0.0f};
    auto render_rt = [&]() {
        crumblt::studio_render::set_quality_tier(crumblt::render::QualityTier::RayTraced);
        glGetError();
        crumblt::studio_play::render_scene_3d(registry, asset_cache, cap_cam, W, H, 0, 0, W, H, false, 888u, entt::null, entt::null, nullptr);
        glFinish();
        std::vector<unsigned char> pixels(static_cast<size_t>(W) * H * 3);
        glReadPixels(0, 0, W, H, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());
        return pixels;
    };
    auto lum = [](const unsigned char* p) { return (static_cast<int>(p[0]) + p[1] + p[2]) / 3; };
    auto with_cube = render_rt();
    // Move the capsule far below the baseplate: its traced shadow on the
    // ground is the proof target, so removing it must brighten those pixels.
    registry.get<crumblt::ecs::Transform>(rt_capsule).position = crumblt::math::Vec3{-1000.0f, -1000.0f, -1000.0f};
    auto no_cube = render_rt();
    long lit_pixels = 0, shadow_pixels = 0;
    for (int i = 0; i < W * H; ++i) {
        const unsigned char* wp = &with_cube[static_cast<size_t>(i) * 3];
        const unsigned char* np = &no_cube[static_cast<size_t>(i) * 3];
        if (lum(wp) > 50) ++lit_pixels;
        if (lum(np) > lum(wp) + 5) ++shadow_pixels;
    }
    std::vector<unsigned char> out(static_cast<size_t>(W) * H * 3);
    for (int y = 0; y < H; ++y) {
        const int src_y = H - 1 - y;
        std::memcpy(&out[static_cast<size_t>(y) * W * 3], &with_cube[static_cast<size_t>(src_y) * W * 3], static_cast<size_t>(W) * 3);
    }
    const bool rt_ok = lit_pixels > W * H / 25 && shadow_pixels >= 200;
    bool wrote = crumblt::studio_render::write_rgb_png(capture_rt_path, out, W, H);
    std::cout << "[Studio] Ray-traced capture: " << (wrote ? "wrote " : "FAILED to write ") << capture_rt_path << "\n";
    std::cout << "[Studio] RayTrace check: lit pixels=" << lit_pixels << ", traced shadow pixels=" << shadow_pixels << " -> " << (rt_ok ? "PASS" : "FAIL") << "\n";
    std::cout.flush(); std::cerr.flush();
    std::_Exit((wrote && rt_ok) ? 0 : 1);
}

auto start_time = std::chrono::steady_clock::now();
auto last_frame_time = std::chrono::steady_clock::now();
int frame_count = 0;

while (g_running) {
    auto now = std::chrono::steady_clock::now();
    float dt = std::chrono::duration<float>(now - last_frame_time).count();
    last_frame_time = now;
    if (dt > 0.1f) dt = 0.1f;

    if (legacy_plugins_ready) {
        static bool legacy_play_active = false;
        const bool playing_now = session.is_playing.load();
        if (playing_now != legacy_play_active) {
            legacy_play_active = playing_now;
            if (playing_now) legacy_plugins.notify_play_started("play");
            else legacy_plugins.notify_play_stopped();
        }
        legacy_plugins.tick(dt);
    }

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
                        if (session.client_scripts && !event_name.empty()) {
                            session.client_scripts->dispatch_event(event_name, event_payload_json);
                        }
                        handled_script_event = true;
                    }
                }
                if (!handled_script_event && crumblt::studio_play::route_play_client_remote_packet(session, payload)) {
                    handled_script_event = true;
                }
                crumblt::WorldSnapshot incoming_snap;
                if (!handled_script_event && crumblt::WorldSnapshot::from_json(payload, incoming_snap)) {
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
                    {
                        std::unordered_set<uint32_t> preserved = session.preserved_play_entity_ids;
                        if (session.client_scripts) {
                            auto local_ids = session.client_scripts->local_entity_ids();
                            preserved.insert(local_ids.begin(), local_ids.end());
                        }
                        if (preserved.empty())
                            incoming_snap.apply_to(registry);
                        else
                            incoming_snap.apply_to_preserving_server_only(registry, preserved);
                    }
                    crumblt::studio_play::sync_play_client_scripts(session, registry, incoming_snap);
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

    // Advance Play Mode host-side client scripts once per frame.
    if (session.is_playing) {
        crumblt::studio_play::tick_play_client_scripts(session, static_cast<double>(dt));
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
                        selected_entity, hovered_entity, &session, &project);
    }

    // 5. Draw ImGui windows/controls on top of the 3D scene
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

    SDL_GL_SwapWindow(window);
    frame_count++;
}

std::cout << "[Studio] Rendered " << frame_count << " frames. Shutting down...\n";

if (legacy_plugins_ready) {
    legacy_plugins.shutdown();
    console.plugins = nullptr;
}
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
