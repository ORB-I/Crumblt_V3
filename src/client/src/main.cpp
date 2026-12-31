#include <iostream>
#include <iomanip>
#include <algorithm>
#include <cerrno>
#include <cstring>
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
#include "crumblt/core/imgui_style.hpp"
#include "crumblt/core/aa_gl.hpp"

#include "join_menu.hpp"
#include "client_render.hpp"
#include "client_session.hpp"
#include "client_world.hpp"
using crumblt::client_world::g_running;
using crumblt::client_world::WorldParams;
using crumblt::client_world::WorldExit;

namespace {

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

}

struct ClientOptions {
    std::string server_ip{crumblt::io::kLoopbackHost};
    enet_uint16 server_port{crumblt::io::kDefaultRoomPort};
    bool ip_explicit{false};
    bool port_explicit{false};
    int max_packets{-1};
    float simulated_loss_rate{0.0f};
    bool verbose_network{false};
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
    std::string bearer_file;  // launcher token handoff (owner-only file)
    std::string upload_path;
    bool play_local{false};
    bool latency_probe{false};
    std::string quality_arg;
    std::string aa_arg;
    std::string capture_quality_path;
    std::string capture_rt_path;
};


#ifdef _WIN32
// Windowed subsystem (WIN32_EXECUTABLE): no console window when launched
// by the launcher or Explorer. Headless/CLI modes still need stdout, so
// re-attach to the parent console only when a console flag is present
// and no usable stdout handle was inherited (e.g. pipe capture).
static void attach_parent_console_for_cli(int argc, char* argv[]) {
    static const char* kConsoleFlags[] = {
        "--headless", "--help", "-h", "--self-test-gravity", "--capture-quality", "--capture-rt",
        "--latency-probe", "--simulate-wasd", "--duration", "--max-packets",
        "--chat", "--upload", "--play-local", "--drop-rate", "--aa", "--verbose-network",
    };
    bool cli = false;
    for (int i = 1; i < argc && !cli; ++i) {
        for (const char* f : kConsoleFlags) {
            if (std::string(argv[i]) == f) { cli = true; break; }
        }
    }
    if (!cli) return;
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out && out != INVALID_HANDLE_VALUE) return; // inherited pipe/console works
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
    auto print_client_usage = []() { std::cout << "Usage: crumblt-client [options]\n  --ip <addr>  --port <n>  --name <s>  --chat <s>  --supervisor <url>\n  --room <id>  --token <s>  --token-file <p>  --admin-token <s>  --bearer <s>  --bearer-file <p>\n  --upload <path>  --max-packets <n>  --drop-rate <0..1>  --duration <sec>  --verbose-network\n  --simulate-wasd  --headless  --self-test-gravity  --play-local  --latency-probe  --help\n  --quality <primitive|standard|raytraced>  --aa <off|fxaa|dynamic>  --capture-quality <png-path> (side-by-side tier proof, no server)\n  --capture-rt <png-path> (software ray-traced proof, no server)\n"; };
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
        } else if (arg == "--verbose-network") {
            opts.verbose_network = true;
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
        } else if (arg == "--bearer-file") {
            opts.bearer_file = need_value(arg.c_str());
        } else if (arg == "--token-file") {
            opts.token_file = need_value(arg.c_str());
        } else if (arg == "--upload") {
            opts.upload_path = need_value(arg.c_str());
        } else if (arg == "--play-local" || arg == "--studio") {
            opts.play_local = true;
        } else if (arg == "--latency-probe") {
            opts.latency_probe = true;
        } else if (arg == "--quality") {
            opts.quality_arg = need_value(arg.c_str());
        } else if (arg == "--aa") {
            opts.aa_arg = need_value(arg.c_str());
        } else if (arg == "--capture-quality") {
            opts.capture_quality_path = need_value(arg.c_str());
        } else if (arg == "--capture-rt") {
            opts.capture_rt_path = need_value(arg.c_str());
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
        opts.token.size() > 256 || opts.admin_token.size() > 512 || opts.bearer_token.size() > 512 || opts.token_file.size() > 4096 || opts.bearer_file.size() > 4096 ||
        opts.server_ip.size() > 255 || opts.room_id.size() > 64) {
        std::cerr << "[Client] Argument is too long\n";
        return 2;
    }

    if (opts.self_test_gravity) {
        using crumblt::physics::PlayerBody;
        const auto gravity = crumblt::physics::kDefaultGravity;
        const float ground = crumblt::physics::kPlayerGroundY;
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

        const crumblt::math::Vec3 floor_min{-20.0f, -1.0f, -20.0f};
        const crumblt::math::Vec3 floor_max{20.0f, 0.0f, 20.0f};
        const crumblt::math::Vec3 wall_min{1.0f, 0.0f, -20.0f};
        const crumblt::math::Vec3 wall_max{2.0f, 4.0f, 20.0f};
        const crumblt::math::Vec3 ceiling_min{-20.0f, 3.0f, -20.0f};
        const crumblt::math::Vec3 ceiling_max{20.0f, 4.0f, 20.0f};
        const crumblt::math::Vec3 crate_min{-2.0f, 0.0f, -2.0f};
        const crumblt::math::Vec3 crate_max{0.0f, 2.0f, 0.0f};

        crumblt::Registry floor_reg;
        add_box(floor_reg, floor_min, floor_max);
        crumblt::physics::PhysicsWorld floor_world;
        floor_world.sync(floor_reg);

        PlayerBody body;
        body.grounded = true;
        crumblt::math::Vec3 pos(0.0f, 10.0f, 0.0f);
        bool fell = false;
        for (int i = 0; i < 80; ++i) {
            const float prev_y = pos.y;
            floor_world.step_capsule(body, pos, gravity, 0.05f, false,
                                     crumblt::math::Vec3(0.0f, 0.0f, 0.0f), radius, height);
            if (pos.y < prev_y - 1e-4f) fell = true;
        }
        const bool landed = fell && body.grounded && std::fabs(pos.y - ground) < 1e-4f;

        PlayerBody jump_body;
        jump_body.grounded = true;
        crumblt::math::Vec3 jump_pos(0.0f, ground, 0.0f);
        floor_world.step_capsule(jump_body, jump_pos, gravity, 0.05f, true,
                                 crumblt::math::Vec3(0.0f, 0.0f, 0.0f), radius, height);
        const bool jumped_up = jump_pos.y > ground + 1e-4f && !jump_body.grounded;
        for (int i = 0; i < 80; ++i) {
            floor_world.step_capsule(jump_body, jump_pos, gravity, 0.05f, false,
                                     crumblt::math::Vec3(0.0f, 0.0f, 0.0f), radius, height);
        }
        const bool jump_ok = jumped_up && jump_body.grounded && std::fabs(jump_pos.y - ground) < 1e-4f;

        crumblt::Registry wall_reg;
        add_box(wall_reg, floor_min, floor_max);
        add_box(wall_reg, wall_min, wall_max);
        crumblt::physics::PhysicsWorld wall_world;
        wall_world.sync(wall_reg);
        PlayerBody wall_body;
        wall_body.grounded = true;
        crumblt::math::Vec3 wall_pos(0.0f, ground, 0.0f);
        for (int i = 0; i < 20; ++i) {
            wall_world.step_capsule(wall_body, wall_pos, gravity, 0.05f, false,
                                    crumblt::math::Vec3(0.4f, 0.0f, 0.0f), radius, height);
        }
        const bool wall_block = std::fabs(wall_pos.x - (1.0f - radius)) < 1e-3f &&
                                std::fabs(wall_pos.y - ground) < 1e-3f;

        crumblt::Registry ceil_reg;
        add_box(ceil_reg, floor_min, floor_max);
        add_box(ceil_reg, ceiling_min, ceiling_max);
        crumblt::physics::PhysicsWorld ceil_world;
        ceil_world.sync(ceil_reg);
        PlayerBody ceil_body;
        ceil_body.grounded = true;
        crumblt::math::Vec3 ceil_pos(0.0f, ground, 0.0f);
        float max_top = 0.0f;
        bool ceiling_hit = false;
        ceil_world.step_capsule(ceil_body, ceil_pos, gravity, 0.05f, true,
                                crumblt::math::Vec3(0.0f, 0.0f, 0.0f), radius, height);
        for (int i = 0; i < 60; ++i) {
            ceil_world.step_capsule(ceil_body, ceil_pos, gravity, 0.05f, false,
                                    crumblt::math::Vec3(0.0f, 0.0f, 0.0f), radius, height);
            max_top = std::max(max_top, ceil_pos.y + height * 0.5f);
            if (std::fabs(ceil_pos.y - (3.0f - height * 0.5f)) < 1e-3f) ceiling_hit = true;
        }
        const bool ceiling_ok = ceiling_hit && max_top <= 3.0f + 1e-3f;

        crumblt::Registry crate_reg;
        add_box(crate_reg, floor_min, floor_max);
        add_box(crate_reg, crate_min, crate_max);
        crumblt::physics::PhysicsWorld crate_world;
        crate_world.sync(crate_reg);
        PlayerBody crate_body;
        crumblt::math::Vec3 crate_pos(-1.0f, 5.0f, -1.0f);
        for (int i = 0; i < 80; ++i) {
            crate_world.step_capsule(crate_body, crate_pos, gravity, 0.05f, false,
                                     crumblt::math::Vec3(0.0f, 0.0f, 0.0f), radius, height);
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
    crumblt::client_session::g_join_bearer = !opts.bearer_token.empty() ? opts.bearer_token : (!opts.admin_token.empty() ? opts.admin_token : token);
    // GUI replaces this with the login-screen bearer on JoinRoom; headless keeps the CLI bearer above.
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
                    crumblt::ui_theme::apply_v1_dark_style();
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

    // Quality tiers: --quality sets the starting tier (runtime toggle stays
    // available in the Session menu). --capture-quality renders a fixed
    // built-in scene once per tier into one side-by-side PNG and exits;
    // no server, no login, no token needed.
    if (!opts.quality_arg.empty()) {
        crumblt::render::QualityTier qt;
        if (!crumblt::render::parse_quality_tier(opts.quality_arg, qt)) {
            std::cerr << "[Client] Invalid --quality value (want primitive|standard|raytraced)\n";
            // Exit directly: SDL_Quit teardown after full init trips a heap
            // check in SDL_QuitEnvironment (c0000374) on this path.
            std::cout.flush(); std::cerr.flush();
            std::_Exit(2);
        }
        crumblt::client_render::set_quality_tier(qt);
        std::cout << "[Client] Quality tier: " << crumblt::render::quality_tier_name(qt) << "\n";
    }
    if (!opts.aa_arg.empty()) {
        crumblt::render::AntiAliasingMode aa;
        if (!crumblt::render::parse_aa_mode(opts.aa_arg, aa)) {
            std::cerr << "[Client] Invalid --aa value (want off|fxaa|dynamic)\n";
            std::cout.flush(); std::cerr.flush();
            std::_Exit(2);
        }
        crumblt::render::set_aa_mode(aa);
        std::cout << "[Client] Anti-aliasing: " << crumblt::render::aa_mode_name(aa) << "\n";
    }
    if (!opts.capture_quality_path.empty()) {
        if (!gl_context) {
            std::cerr << "[Client] --capture-quality needs a GL context (window creation failed)\n";
            if (imgui_ready) { ImGui_ImplOpenGL3_Shutdown(); ImGui_ImplSDL3_Shutdown(); ImGui::DestroyContext(); }
            if (sdl_initialized) SDL_Quit();
            return 1;
        }
        // Hidden window: the frame is never presented; read back with glReadPixels.
        const int W = 640, H = 480;
        SDL_SetWindowSize(window, W, H);
        SDL_HideWindow(window);
        auto render_one = [&](crumblt::render::QualityTier tier) {
            crumblt::client_render::set_quality_tier(tier);
            glViewport(0, 0, W, H);
            glClearColor(0.12f, 0.15f, 0.22f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LEQUAL);
            crumblt::client_render::setup_perspective(60.0f, static_cast<float>(W) / H, 0.1f, 1000.0f);
            glMatrixMode(GL_MODELVIEW); glLoadIdentity();
            gluLookAt(6.0, 5.0, 8.0, 0.0, 0.8, 0.0, 0.0, 1.0, 0.0);
            crumblt::client_render::setup_client_lighting(crumblt::ecs::RoomSettings{});
            const bool std_t = tier == crumblt::render::QualityTier::Standard;
            const crumblt::math::Vec3 cam_eye{6.0f, 5.0f, 8.0f};
            const crumblt::math::Vec3 cam_tgt{0.0f, 0.8f, 0.0f};
            auto draw_casters = [&]() {
                glPushMatrix(); glTranslatef(-2.4f, 0.51f, -0.6f); glRotatef(20.0f, 0.0f, 1.0f, 0.0f);
                crumblt::client_render::draw_cube(1.0f, 0.85f, 0.55f, 0.25f); glPopMatrix();
                glPushMatrix(); glTranslatef(0.0f, 0.55f, 0.9f);
                crumblt::client_render::draw_orb(0.5f, 0.2f, 0.75f, 0.95f); glPopMatrix();
                glPushMatrix(); glTranslatef(2.2f, 0.71f, -0.8f); glRotatef(35.0f, 0.0f, 1.0f, 0.0f);
                crumblt::client_render::draw_pyramid(1.0f, 0.85f, 0.25f, 0.85f); glPopMatrix();
                glPushMatrix(); glTranslatef(1.2f, 0.9f, 1.6f);
                crumblt::client_render::draw_capsule(crumblt::physics::kCapsuleRadius, crumblt::physics::kCapsuleHeight, 0.2f, 0.85f, 0.4f); glPopMatrix();
            };
            // Standard: depth shadow-map caster pass, then receivers with
            // the compare stage bound. Primitive: plain pass (unchanged).
            glDisable(GL_SCISSOR_TEST);
            const bool shadow_pass = std_t && crumblt::client_render::shadow_begin_depth_pass(cam_tgt, cam_eye);
            if (shadow_pass) {
                draw_casters();
                crumblt::client_render::shadow_end_depth_pass();
                glViewport(0, 0, W, H);
                // Camera matrices were pushed/popped by the depth pass; re-assert.
                crumblt::client_render::setup_perspective(60.0f, static_cast<float>(W) / H, 0.1f, 1000.0f);
                glMatrixMode(GL_MODELVIEW); glLoadIdentity();
                gluLookAt(6.0, 5.0, 8.0, 0.0, 0.8, 0.0, 0.0, 1.0, 0.0);
                crumblt::client_render::shadow_apply_receiver(cam_eye, cam_tgt, cam_tgt);
            }
            bool lit_ok = false;
            if (std_t) {
                lit_ok = crumblt::client_render::lit_begin_frame_with(
                    crumblt::client_render::shadow_depth_texture(), cam_eye, cam_tgt,
                    static_cast<float>(W) / H, crumblt::ecs::RoomSettings{}, shadow_pass);
                if (!lit_ok) { glEnable(GL_LIGHTING); glEnable(GL_COLOR_MATERIAL); }
            } else { glDisable(GL_LIGHTING); }
            crumblt::client_render::draw_ground_slab(14.0f);
            if (std_t && !lit_ok) { glDisable(GL_LIGHTING); }
            glDisable(GL_LIGHTING); crumblt::client_render::draw_grid(7.0f, 1.0f);
            // Ground slab (receiver) + casters: cube, orb, pyramid, capsule.
            draw_casters();
            if (lit_ok) crumblt::client_render::lit_end_frame();
            if (shadow_pass) crumblt::client_render::shadow_remove_receiver();
            glFinish();
            std::vector<unsigned char> pixels(static_cast<size_t>(W) * H * 3);
            glReadPixels(0, 0, W, H, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());
            return pixels;
        };
        auto left = render_one(crumblt::render::QualityTier::Primitive);
        auto right = render_one(crumblt::render::QualityTier::Standard);
        // Stitch side by side (left=Primitive, right=Standard), flip rows for PNG (bottom-up GL -> top-down).
        std::vector<unsigned char> out(static_cast<size_t>(W * 2) * H * 3);
        for (int y = 0; y < H; ++y) {
            const int src_y = H - 1 - y;
            const unsigned char* lrow = &left[static_cast<size_t>(src_y) * W * 3];
            const unsigned char* rrow = &right[static_cast<size_t>(src_y) * W * 3];
            unsigned char* orow = &out[static_cast<size_t>(y) * W * 2 * 3];
            std::memcpy(orow, lrow, static_cast<size_t>(W) * 3);
            std::memcpy(orow + static_cast<size_t>(W) * 3, rrow, static_cast<size_t>(W) * 3);
        }
        // Programmatic shadow acceptance check: Standard must contain real
        // cast-shadow pixels (the constant shadow floor colour) where the
        // Primitive panel shows a lit receiver at the same spot.
        auto lum = [](const unsigned char* p) { return (static_cast<int>(p[0]) + p[1] + p[2]) / 3; };
        auto approx = [](int v, float f) { return std::abs(v - static_cast<int>(std::lround(f * 255.0f))) <= 6; };
        long dark_delta = 0, tier_diff = 0;
        for (int i = 0; i < W * H; ++i) {
            const unsigned char* lp = &left[static_cast<size_t>(i) * 3];
            const unsigned char* rp = &right[static_cast<size_t>(i) * 3];
            const int ll = lum(lp), rl = lum(rp);
            if (std::abs(ll - rl) > 10) ++tier_diff;
            const bool on_shadow_floor = approx(rp[0], 0.32f) && approx(rp[1], 0.33f) && approx(rp[2], 0.36f);
            // Accept either the fixed-floor colour (shader unavailable,
            // fixed receiver) or a clearly-darker PCF shadow (lit path:
            // ground darkens by the key-light share, not to a flat grey).
            if ((on_shadow_floor && ll > rl + 30) || (ll > rl + 40 && rl < ll)) ++dark_delta;
        }
        constexpr long kMinShadowPixels = 200;
        const bool shadow_ok = dark_delta >= kMinShadowPixels;
        bool wrote = crumblt::client_render::write_rgb_png(opts.capture_quality_path, out, W * 2, H);
        std::cout << "[Client] Quality capture: " << (wrote ? "wrote " : "FAILED to write ") << opts.capture_quality_path << " (left=Primitive, right=Standard)\n";
        std::cout << "[Client] Shadow check: projected shadow pixels=" << dark_delta << " (min " << kMinShadowPixels << "), tier-diff pixels=" << tier_diff << " -> " << (shadow_ok ? "PASS" : "FAIL") << "\n";
        // Exit directly (see invalid-quality path above): skip SDL teardown
        // after the hidden-window capture readback.
        std::cout.flush(); std::cerr.flush();
        std::_Exit((wrote && shadow_ok) ? 0 : 1);
    }

    if (!opts.capture_rt_path.empty()) {
        if (!gl_context) {
            std::cerr << "[Client] --capture-rt needs a GL context (window creation failed)\n";
            if (imgui_ready) { ImGui_ImplOpenGL3_Shutdown(); ImGui_ImplSDL3_Shutdown(); ImGui::DestroyContext(); }
            if (sdl_initialized) SDL_Quit();
            return 1;
        }
        const int W = 640, H = 480;
        SDL_SetWindowSize(window, W, H);
        SDL_HideWindow(window);
        auto mk_prim = [](uint32_t id, crumblt::math::Vec3 pos, float rot_y_deg, const char* asset,
                          crumblt::math::Vec3 tint, bool avatar, bool baseplate) {
            crumblt::ecs::EntitySnapshot e;
            e.id = id;
            e.has_transform = true;
            const float a = rot_y_deg * 3.14159265f / 180.0f;
            const crumblt::math::Quat q{0.0f, std::sin(a * 0.5f), 0.0f, std::cos(a * 0.5f)};
            e.transform = crumblt::ecs::Transform(pos, q,
                baseplate ? crumblt::math::Vec3{100.0f, 1.0f, 100.0f} : crumblt::math::Vec3{1.0f, 1.0f, 1.0f});
            if (baseplate) { e.has_name = true; e.name = crumblt::ecs::Name("Baseplate"); }
            if (avatar) {
                e.has_avatar = true;
            } else {
                e.has_mesh = true;
                e.mesh.mesh_asset = asset;
                e.mesh.tint_color = tint;
                e.mesh.is_visible = true;
                e.mesh.cast_shadows = true;
            }
            return e;
        };
        crumblt::ecs::WorldSnapshot snap;
        snap.entities.push_back(mk_prim(0, {0.0f, -0.5f, 0.0f}, 0.0f, "models/primitive_cube.obj", {80.0f / 255.0f, 80.0f / 255.0f, 80.0f / 255.0f}, false, true));
        snap.entities.push_back(mk_prim(1, {-2.4f, 0.51f, -0.6f}, 20.0f, "models/primitive_cube.obj", {0.85f, 0.55f, 0.25f}, false, false));
        snap.entities.push_back(mk_prim(2, {0.0f, 0.55f, 0.9f}, 0.0f, "ugc_orb", {0.2f, 0.75f, 0.95f}, false, false));
        snap.entities.push_back(mk_prim(3, {2.2f, 0.5f, -0.8f}, 35.0f, "ugc_pyramid", {0.85f, 0.25f, 0.85f}, false, false));
        snap.entities.push_back(mk_prim(4, {1.2f, 1.0f, 1.6f}, 0.0f, "avatar_capsule", {0.2f, 0.85f, 0.4f}, true, false));
        const crumblt::math::Vec3 cam_eye{6.0f, 5.0f, 8.0f};
        const crumblt::math::Vec3 cam_tgt{0.0f, 0.8f, 0.0f};
        const float aspect = static_cast<float>(W) / H;
        auto render_rt = [&](const crumblt::ecs::WorldSnapshot& s) {
            glViewport(0, 0, W, H);
            glDisable(GL_SCISSOR_TEST);
            glClearColor(0.12f, 0.15f, 0.22f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LEQUAL);
            crumblt::client_render::set_quality_tier(crumblt::render::QualityTier::RayTraced);
            crumblt::client_render::apply_sun_state(&s);
            crumblt::client_render::apply_post_state(crumblt::client_render::resolve_post_state(&s));
            const bool ok = crumblt::client_render::draw_raytraced_scene(s, cam_eye, cam_tgt, 0, 0, W, H, aspect, 0, false);
            if (ok) crumblt::client_render::draw_post_process(0, 0, W, H, aspect);
            glFinish();
            std::vector<unsigned char> pixels(static_cast<size_t>(W) * H * 3);
            glReadPixels(0, 0, W, H, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());
            return pixels;
        };
        auto lum = [](const unsigned char* p) { return (static_cast<int>(p[0]) + p[1] + p[2]) / 3; };
        (void)render_rt(snap); // warmup: first-frame GL state can swallow draws
        auto with_cube = render_rt(snap);
        crumblt::ecs::WorldSnapshot no_cube = snap;
        if (no_cube.entities.size() > 1) no_cube.entities[1].mesh.is_visible = false;
        auto shadowed = render_rt(no_cube);
        long lit_pixels = 0, shadow_pixels = 0;
        for (int i = 0; i < W * H; ++i) {
            const unsigned char* wp = &with_cube[static_cast<size_t>(i) * 3];
            const unsigned char* np = &shadowed[static_cast<size_t>(i) * 3];
            if (lum(wp) > 50) ++lit_pixels;
            if (lum(np) > lum(wp) + 5) ++shadow_pixels;
        }
        std::vector<unsigned char> out(static_cast<size_t>(W) * H * 3);
        for (int y = 0; y < H; ++y) {
            const int src_y = H - 1 - y;
            std::memcpy(&out[static_cast<size_t>(y) * W * 3], &with_cube[static_cast<size_t>(src_y) * W * 3], static_cast<size_t>(W) * 3);
        }
        const bool rt_ok = lit_pixels > W * H / 25 && shadow_pixels >= 200;
        bool wrote = crumblt::client_render::write_rgb_png(opts.capture_rt_path, out, W, H);
        std::cout << "[Client] Ray-traced capture: " << (wrote ? "wrote " : "FAILED to write ") << opts.capture_rt_path << "\n";
        std::cout << "[Client] RayTrace check: lit pixels=" << lit_pixels << ", traced shadow pixels=" << shadow_pixels << " -> " << (rt_ok ? "PASS" : "FAIL") << "\n";
        std::cout.flush(); std::cerr.flush();
        std::_Exit((wrote && rt_ok) ? 0 : 1);
    }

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

        crumblt::client_session::SessionState session;
        std::string join_error;
        if (!crumblt::client_session::blocking_connect_and_join(session, ip, port, token, opts.client_name,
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
        wp.verbose_network = opts.verbose_network;
        wp.latency_probe = opts.latency_probe;
        crumblt::client_world::run_world_loop(session, wp);
        crumblt::client_session::teardown_connection(session, true);
        shutdown_platform();
        return 0;
    }

    // --- GUI path: join menu -> handshake screens -> world loop ---
    JoinMenuConfig menu_cfg;
    menu_cfg.supervisor_url = opts.supervisor;
    menu_cfg.display_name = opts.client_name;
    menu_cfg.token = token;
    menu_cfg.bearer_token = !opts.admin_token.empty() ? opts.admin_token : opts.bearer_token;
    // Launcher handoff: owner-only file with a verified-account bearer.
    // Loaded into the login form and auto-validated on first draw, so
    // the launcher lands you signed in at your real tier (owner etc.)
    // instead of the silent user-tier fallback.
    if (!opts.bearer_file.empty() && menu_cfg.bearer_token.empty()) {
        std::string tok, ferr;
        if (crumblt::io::read_file(opts.bearer_file, tok, &ferr, 4096)) {
            tok = crumblt::io::trim_copy(tok);
            if (!tok.empty() && tok.size() <= 512) menu_cfg.bearer_token = tok;
        }
    }
    menu_cfg.skip_login = false;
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
        crumblt::client_session::SessionState session;
        std::string connect_error;
        bool phase_ok = false;
        if (!join_request.error.empty()) {
            session.phase = crumblt::client_session::SessionState::Phase::Failed;
            session.error = join_request.error;
        } else if (join_request.ws_url.empty()) {
            session.phase = crumblt::client_session::SessionState::Phase::Failed;
            session.error = "missing WebSocket join URL";
        } else {
            // Adopt the login-screen bearer BEFORE dialing: begin_connection
            // snapshots g_join_bearer onto the WS handshake, so setting it
            // afterwards sends the stale local token and the tunnel 401s.
            if (!menu.config().bearer_token.empty()) crumblt::client_session::g_join_bearer = menu.config().bearer_token;
            phase_ok = crumblt::client_session::begin_connection(session, join_request.host, join_request.port,
                                        token, join_request.username, join_request.room_id,
                                        join_request.ws_url, connect_error);
            if (!phase_ok) {
                session.phase = crumblt::client_session::SessionState::Phase::Failed;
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

            if (session.host && session.phase != crumblt::client_session::SessionState::Phase::Failed) {
                ENetEvent event;
                int serviced = 0;
                while (session.host && session.phase != crumblt::client_session::SessionState::Phase::Failed &&
                       session.phase != crumblt::client_session::SessionState::Phase::Joined &&
                       serviced < 64 &&
                       enet_host_service(session.host, &event, 0) > 0) {
                    ++serviced;
                    crumblt::client_session::handle_handshake_event(session, event, opts.client_name);
                }
                crumblt::client_session::update_handshake_timeout(session);
                if (session.phase == crumblt::client_session::SessionState::Phase::Failed) {
                    crumblt::client_session::teardown_connection(session, true);
                }
            }
            if (session.phase == crumblt::client_session::SessionState::Phase::Joined) {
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
            ImGui::Text("Display name: %s", !join_request.face_name.empty() ? join_request.face_name.c_str()
                : (session.username.empty() ? join_request.username.c_str() : session.username.c_str()));
            ImGui::Separator();
            if (session.phase == crumblt::client_session::SessionState::Phase::Connecting) {
                ImGui::TextUnformatted("Status: connecting...");
            } else if (session.phase == crumblt::client_session::SessionState::Phase::AwaitingAccept) {
                ImGui::TextUnformatted("Status: connected - waiting for join acceptance...");
            } else if (session.phase == crumblt::client_session::SessionState::Phase::AwaitingSnapshot) {
                ImGui::Text("Status: accepted as %s - waiting for snapshot...",
                            !join_request.face_name.empty() ? join_request.face_name.c_str() : session.user_id.c_str());
            } else if (session.phase == crumblt::client_session::SessionState::Phase::Failed) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.45f, 0.40f, 1.0f));
                ImGui::TextWrapped("Error: %s", session.error.c_str());
                ImGui::PopStyleColor();
            }
            ImGui::Spacing();
            if (session.phase == crumblt::client_session::SessionState::Phase::Failed) {
                if (ImGui::Button("Retry", ImVec2(120, 0))) {
                    crumblt::client_session::teardown_connection(session, true);
                    std::string retry_error;
                    if (join_request.ws_url.empty()) {
                        session.phase = crumblt::client_session::SessionState::Phase::Failed;
                        session.error = join_request.error.empty()
                            ? "missing WebSocket join URL" : join_request.error;
                    } else if (!crumblt::client_session::begin_connection(session, join_request.host, join_request.port,
                                          token, join_request.username, join_request.room_id,
                                          join_request.ws_url, retry_error)) {
                        session.phase = crumblt::client_session::SessionState::Phase::Failed;
                        session.error = retry_error;
                    } else {
                        std::cout << "[" << opts.client_name << "] Join state: connecting to "
                                  << session.ws_url << "\n";
                    }
                }
                ImGui::SameLine();
                if (ImGui::Button("Back to Menu", ImVec2(140, 0))) {
                    back_to_menu = true;
                    crumblt::client_session::teardown_connection(session, true);
                }
            } else {
                if (ImGui::Button("Cancel", ImVec2(120, 0))) {
                    back_to_menu = true;
                    crumblt::client_session::teardown_connection(session, true);
                }
                ImGui::SameLine();
                if (ImGui::Button("Quit", ImVec2(100, 0))) {
                    app_running = false;
                    crumblt::client_session::teardown_connection(session, true);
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
            if (session.host) crumblt::client_session::teardown_connection(session, true);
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
        wp.face_name = join_request.face_name;
        wp.initial_chat = opts.initial_chat;
        wp.simulate_wasd = opts.simulate_wasd;
        wp.duration_seconds = opts.duration_seconds;
        wp.max_packets = opts.max_packets;
        wp.simulated_loss_rate = opts.simulated_loss_rate;
        wp.verbose_network = opts.verbose_network;
        wp.latency_probe = opts.latency_probe;
        WorldExit exit = crumblt::client_world::run_world_loop(session, wp);
        crumblt::client_session::teardown_connection(session, true);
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
