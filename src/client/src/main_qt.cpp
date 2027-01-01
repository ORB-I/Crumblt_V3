// Crumblt Client - Qt 6 Widgets entry point.
//
// The Qt build is the only client build. The interactive shell owns login,
// room browser, handshake screens and the QOpenGLWidget world viewport.
// Headless automation, gravity self-test, Play Local and the capture proofs
// run natively in this binary too.
#include <QApplication>
#include <QSurfaceFormat>
#include <QTimer>
#include <QStyleFactory>
#include <QPixmap>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <timeapi.h>
#include <aclapi.h>
#endif

#include <SDL3/SDL.h>
#include <SDL3/SDL_opengl.h>
#include <GL/gl.h>
#include <GL/glu.h>

#include "crumblt/core/aa_gl.hpp"
#include "crumblt/core/ecs.hpp"
#include "crumblt/core/http_client.hpp"
#include "crumblt/core/identity.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/physics.hpp"
#include "crumblt/core/room_state.hpp"
#include "client_qt_window.hpp"
#include "client_render.hpp"
#include "client_session.hpp"
#include "client_world.hpp"
#include "join_types.hpp"
#include "crumblt_qt_theme.hpp"

namespace {

// Reads a bearer token file only when it is a regular, non-reparse file owned
// by the current user and within a tight size cap. Used for --bearer-file.
bool read_bearer_file_secure(const std::string& path, std::string& out, std::string& error) {
    out.clear();
#ifdef _WIN32
    const std::wstring wpath = std::filesystem::path(path).wstring();
    HANDLE handle = CreateFileW(wpath.c_str(), GENERIC_READ,
                                FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        error = "could not open bearer file";
        return false;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle, &info)) {
        CloseHandle(handle);
        error = "could not inspect bearer file";
        return false;
    }
    if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        CloseHandle(handle);
        error = "bearer file must not be a symlink or reparse point";
        return false;
    }
    if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        CloseHandle(handle);
        error = "bearer file is a directory";
        return false;
    }
    const unsigned long long size =
        (static_cast<unsigned long long>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    if (size > 4096) {
        CloseHandle(handle);
        error = "bearer file exceeds 4096 bytes";
        return false;
    }
    HANDLE token = nullptr;
    std::vector<unsigned char> tbuf;
    PSID user_sid = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        CloseHandle(handle);
        error = "could not inspect current user";
        return false;
    }
    DWORD need = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &need);
    tbuf.resize(need);
    if (need == 0 || !GetTokenInformation(token, TokenUser, tbuf.data(), need, &need)) {
        CloseHandle(token);
        CloseHandle(handle);
        error = "could not read current user";
        return false;
    }
    user_sid = reinterpret_cast<TOKEN_USER*>(tbuf.data())->User.Sid;
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    const DWORD sec_res = GetSecurityInfo(handle, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION,
                                          &owner, nullptr, nullptr, nullptr, &sd);
    const bool owned = sec_res == ERROR_SUCCESS && owner && EqualSid(owner, user_sid);
    if (sd) LocalFree(sd);
    CloseHandle(token);
    if (!owned) {
        CloseHandle(handle);
        error = "bearer file is not owned by the current user";
        return false;
    }
    out.resize(static_cast<size_t>(size));
    size_t total = 0;
    while (total < out.size()) {
        DWORD got = 0;
        const DWORD want = static_cast<DWORD>(std::min<size_t>(out.size() - total, 4096));
        if (!ReadFile(handle, out.data() + total, want, &got, nullptr) || got == 0) break;
        total += got;
    }
    CloseHandle(handle);
    out.resize(total);
    out = crumblt::io::trim_copy(out);
    if (out.empty() || out.size() > 512) {
        out.clear();
        error = "bearer file is empty or too large";
        return false;
    }
    return true;
#else
    std::string raw, ferr;
    if (!crumblt::io::read_file(path, raw, &ferr, 4096)) {
        error = "could not read bearer file";
        return false;
    }
    out = crumblt::io::trim_copy(raw);
    if (out.empty() || out.size() > 512) {
        error = "bearer file is empty or too large";
        return false;
    }
    return true;
#endif
}

bool valid_room_id_arg(const std::string& id) {
    if (id.empty() || id.size() > 64) return false;
    for (unsigned char c : id) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
    }
    return true;
}

struct EnetScope {
    bool initialized{false};
    EnetScope() { initialized = (enet_initialize() == 0); }
    ~EnetScope() { if (initialized) enet_deinitialize(); }
    EnetScope(const EnetScope&) = delete;
    EnetScope& operator=(const EnetScope&) = delete;
};

void signal_handler(int signal) {
    if (signal == SIGINT || signal == SIGTERM) {
        std::cout << "\n[Client] Disconnecting...\n";
        crumblt::client_world::g_running = false;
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

void print_usage() {
    std::cout
        << "Crumblt Spatial Client (Qt)\n"
        << "Usage: crumblt-client [options]\n"
        << "  --ip <addr>  --port <n>  --name <s>  --chat <s>  --supervisor <url>\n"
        << "  --room <id>  --token <s>  --token-file <p>  --admin-token <s>  --bearer <s>  --bearer-file <p>\n"
        << "  --upload <path>  --max-packets <n>  --drop-rate <0..1>  --duration <sec>  --verbose-network\n"
        << "  --simulate-wasd  --headless  --self-test-gravity  --play-local  --latency-probe  --help\n"
        << "  --quality <primitive|standard|raytraced>  --aa <off|fxaa|dynamic>\n"
        << "  --capture-quality <png-path> (side-by-side tier proof, no server)\n"
        << "  --capture-rt <png-path> (software ray-traced proof, no server)\n"
        << "  -h, --help           Show this help\n";
}

bool parse_ll_arg(const char* text, long long min_value, long long max_value, long long& out) {
    if (!text || !*text) return false;
    errno = 0;
    char* end = nullptr;
    const long long value = std::strtoll(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0') return false;
    if (value < min_value || value > max_value) return false;
    out = value;
    return true;
}

bool parse_float_arg(const char* text, float min_value, float max_value, float& out) {
    if (!text || !*text) return false;
    errno = 0;
    char* end = nullptr;
    const float value = std::strtof(text, &end);
    if (errno != 0 || end == text || *end != '\0' || !std::isfinite(value)) return false;
    if (value < min_value || value > max_value) return false;
    out = value;
    return true;
}

#ifdef _WIN32
// Windowed subsystem (WIN32_EXECUTABLE): no console window when launched by
// the launcher or Explorer. CLI modes still need stdout, so re-attach to the
// parent console only when a console flag is present and no usable stdout
// handle was inherited (e.g. pipe capture).
void attach_parent_console_for_cli(int argc, char* argv[]) {
    static const char* kConsoleFlags[] = {
        "--headless", "--help", "-h", "--self-test-gravity", "--capture-quality", "--capture-rt",
        "--latency-probe", "--simulate-wasd", "--duration", "--max-packets",
        "--chat", "--upload", "--play-local", "--studio", "--drop-rate", "--aa", "--verbose-network",
    };
    bool cli = false;
    for (int i = 1; i < argc && !cli; ++i) {
        for (const char* f : kConsoleFlags) {
            if (std::strcmp(argv[i], f) == 0) { cli = true; break; }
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

// Minimal hidden SDL/OpenGL 2.1 context for the GL capture proofs. These
// modes render offscreen into the window's back buffer and read it back with
// glReadPixels; they never present.
struct HiddenGlContext {
    SDL_Window* window{nullptr};
    SDL_GLContext context{nullptr};
    bool sdl_initialized{false};

    bool init() {
        if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
            std::cerr << "[Client] SDL_Init failed: " << SDL_GetError() << "\n";
            return false;
        }
        sdl_initialized = true;
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
        SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
        SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
        window = SDL_CreateWindow("Crumblt Client Capture", 1024, 768,
                                  SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE);
        if (!window) {
            std::cerr << "[Client] SDL_CreateWindow failed: " << SDL_GetError() << "\n";
            return false;
        }
        context = SDL_GL_CreateContext(window);
        if (!context) {
            std::cerr << "[Client] SDL_GL_CreateContext failed: " << SDL_GetError() << "\n";
            return false;
        }
        SDL_GL_MakeCurrent(window, context);
        return true;
    }

    ~HiddenGlContext() {
        if (context) SDL_GL_DestroyContext(context);
        if (window) SDL_DestroyWindow(window);
        if (sdl_initialized) SDL_Quit();
    }
};

std::string resolve_exe_dir(const char* argv0) {
#ifdef _WIN32
    wchar_t module_path[MAX_PATH];
    const DWORD len = GetModuleFileNameW(nullptr, module_path, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        return std::filesystem::path(module_path).parent_path().generic_string();
    }
#endif
    std::error_code ec;
    return std::filesystem::absolute(
        std::filesystem::path(argv0 ? argv0 : "."), ec).parent_path().generic_string();
}

} // namespace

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

int main(int argc, char* argv[]) {
#ifdef _WIN32
    attach_parent_console_for_cli(argc, argv);
#endif
    TimerResolutionGuard timer_resolution;
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    ClientOptions opts;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto need_value = [&](const char* flag) -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "[Client] Missing value for " << flag << "\n";
                print_usage();
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--help" || arg == "-h") {
            print_usage();
            return 0;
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
            std::cerr << "[Client] Unknown argument: " << arg << "\n";
            print_usage();
            return 2;
        }
    }

    if (opts.client_name.empty()) opts.client_name = "Player";
    opts.client_name = crumblt::io::bounded_ui_text(opts.client_name, 64);
    if (opts.client_name.empty()) opts.client_name = "Player";
    opts.initial_chat = crumblt::io::bounded_ui_text(opts.initial_chat, 512);
    if (opts.supervisor.size() > 4096 || opts.upload_path.size() > 4096 ||
        opts.token.size() > 256 || opts.admin_token.size() > 512 || opts.bearer_token.size() > 512 ||
        opts.token_file.size() > 4096 || opts.bearer_file.size() > 4096 ||
        opts.server_ip.size() > 255 || opts.room_id.size() > 64) {
        std::cerr << "[Client] Argument is too long\n";
        return 2;
    }

    if (!opts.room_id.empty() && !valid_room_id_arg(opts.room_id)) {
        std::cerr << "[Client] Invalid room id (allowed: letters, digits, '_' and '-')\n";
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
    if (token.empty()) {
        std::cerr << "[Client] Invalid client token or could not create token file\n";
        return 1;
    }
    crumblt::client_session::g_join_bearer = !opts.bearer_token.empty()
        ? opts.bearer_token
        : (!opts.admin_token.empty() ? opts.admin_token : token);

    const std::string client_exe_dir = resolve_exe_dir(argc > 0 ? argv[0] : ".");

    if (opts.play_local) {
        std::string launch_error;
        if (!launch_studio_process(client_exe_dir, launch_error)) {
            std::cerr << "[Client] Could not launch Studio: " << launch_error << "\n";
            return 1;
        }
        std::cout << "[Client] Launched Crumblt Studio (Play Local).\n";
        return 0;
    }

    if (!opts.quality_arg.empty()) {
        crumblt::render::QualityTier tier;
        if (!crumblt::render::parse_quality_tier(opts.quality_arg, tier)) {
            std::cerr << "[Client] Invalid --quality value (want primitive|standard|raytraced)\n";
            return 2;
        }
        crumblt::client_render::set_quality_tier(tier);
        std::cout << "[Client] Quality tier: " << crumblt::render::quality_tier_name(tier) << "\n";
    }
    if (!opts.aa_arg.empty()) {
        crumblt::render::AntiAliasingMode aa;
        if (!crumblt::render::parse_aa_mode(opts.aa_arg, aa)) {
            std::cerr << "[Client] Invalid --aa value (want off|fxaa|dynamic)\n";
            return 2;
        }
        crumblt::render::set_aa_mode(aa);
        std::cout << "[Client] Anti-aliasing: " << crumblt::render::aa_mode_name(aa) << "\n";
    }

    // --capture-quality: side-by-side Primitive/Standard shadow proof. No
    // server, no login, no token needed beyond the resolved local identity.
    if (!opts.capture_quality_path.empty()) {
        HiddenGlContext gl;
        if (!gl.init()) {
            std::cerr << "[Client] --capture-quality needs a GL context (window creation failed)\n";
            return 1;
        }
        const int W = 640, H = 480;
        SDL_SetWindowSize(gl.window, W, H);
        SDL_HideWindow(gl.window);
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
        // Stitch side by side (left=Primitive, right=Standard), flip rows for PNG.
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
        // cast-shadow pixels where the Primitive panel shows a lit receiver.
        auto lum = [](const unsigned char* p) { return (static_cast<int>(p[0]) + p[1] + p[2]) / 3; };
        auto approx = [](int v, float f) { return std::abs(v - static_cast<int>(std::lround(f * 255.0f))) <= 6; };
        long dark_delta = 0, tier_diff = 0;
        for (int i = 0; i < W * H; ++i) {
            const unsigned char* lp = &left[static_cast<size_t>(i) * 3];
            const unsigned char* rp = &right[static_cast<size_t>(i) * 3];
            const int ll = lum(lp), rl = lum(rp);
            if (std::abs(ll - rl) > 10) ++tier_diff;
            const bool on_shadow_floor = approx(rp[0], 0.32f) && approx(rp[1], 0.33f) && approx(rp[2], 0.36f);
            if ((on_shadow_floor && ll > rl + 30) || (ll > rl + 40 && rl < ll)) ++dark_delta;
        }
        constexpr long kMinShadowPixels = 200;
        const bool shadow_ok = dark_delta >= kMinShadowPixels;
        bool wrote = crumblt::client_render::write_rgb_png(opts.capture_quality_path, out, W * 2, H);
        std::cout << "[Client] Quality capture: " << (wrote ? "wrote " : "FAILED to write ")
                  << opts.capture_quality_path << " (left=Primitive, right=Standard)\n";
        std::cout << "[Client] Shadow check: projected shadow pixels=" << dark_delta
                  << " (min " << kMinShadowPixels << "), tier-diff pixels=" << tier_diff
                  << " -> " << (shadow_ok ? "PASS" : "FAIL") << "\n";
        std::cout.flush(); std::cerr.flush();
        std::_Exit((wrote && shadow_ok) ? 0 : 1);
    }

    // --capture-rt: software ray-traced proof, rendered through the Ray
    // Traced tier into a standalone PNG.
    if (!opts.capture_rt_path.empty()) {
        HiddenGlContext gl;
        if (!gl.init()) {
            std::cerr << "[Client] --capture-rt needs a GL context (window creation failed)\n";
            return 1;
        }
        const int W = 640, H = 480;
        SDL_SetWindowSize(gl.window, W, H);
        SDL_HideWindow(gl.window);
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
        std::cout << "[Client] Ray-traced capture: " << (wrote ? "wrote " : "FAILED to write ")
                  << opts.capture_rt_path << "\n";
        std::cout << "[Client] RayTrace check: lit pixels=" << lit_pixels
                  << ", traced shadow pixels=" << shadow_pixels
                  << " -> " << (rt_ok ? "PASS" : "FAIL") << "\n";
        std::cout.flush(); std::cerr.flush();
        std::_Exit((wrote && rt_ok) ? 0 : 1);
    }

    // --- Headless CLI path (tests / automation) ---
    if (opts.headless) {
        EnetScope enet_scope;
        if (!enet_scope.initialized) {
            std::cerr << "[" << opts.client_name << "] Failed to initialize network transport!\n";
            return 1;
        }
        std::cout << "[" << opts.client_name << "] Token identity tag: "
                  << crumblt::identity::token_tag(token).substr(0, 8) << "\n";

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
                    return 1;
                }
                std::cout << "[Client] Uploaded room " << uploaded_id << " via supervisor\n";
                if (room.empty()) room = uploaded_id;
            }
            if (room.empty()) {
                std::cerr << "[Client] --supervisor requires --room <id> or --upload <file>\n";
                return 1;
            }
            std::string resolve_error;
            std::string resolved_host;
            uint16_t resolved_port = 0;
            if (!supervisor_prepare_room(base, room, true, resolved_host, resolved_port, resolve_error,
                                         !opts.admin_token.empty() ? opts.admin_token : opts.bearer_token)) {
                std::cerr << "[Client] Supervisor error: " << resolve_error << "\n";
                return 1;
            }
            std::string sup_host;
            uint16_t sup_port = 0;
            bool sup_tls = false;
            std::string parse_error;
            if (!crumblt::http::parse_base_url(base, sup_host, sup_port, parse_error, &sup_tls)) {
                std::cerr << "[Client] Invalid supervisor URL: " << parse_error << "\n";
                return 1;
            }
            // Derive the join URL strictly from the supervisor scheme:
            // https:// -> wss://, http:// -> ws://. Never downgrade.
            ws_path = "/room/" + crumblt::http::url_encode_component(room);
            std::string ws_error;
            crumblt::http::SecureUrlPolicy sup_policy;
#ifdef CRUMBLT_ALLOW_PLAINTEXT_REMOTE
            sup_policy.allow_plaintext_remote = true;
#endif
            if (!crumblt::http::derive_ws_url(base, ws_path, ws_url, ws_error, sup_policy)) {
                std::cerr << "[Client] Invalid supervisor URL: " << ws_error << "\n";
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
              if (!crumblt::http::validate_secure_url(ws_url, false, pol, e)) {
                  std::cerr << "[Client] " << e << "\n";
                  return 1;
              } }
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
            return 1;
        }

        crumblt::client_world::WorldParams wp;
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
        return 0;
    }

    // --- Interactive Qt path: join menu -> handshake screens -> world view ---
    // Compatibility GL 2.1 context shared with the renderer modules.
    QSurfaceFormat format;
    format.setVersion(2, 1);
    format.setProfile(QSurfaceFormat::CompatibilityProfile);
    format.setDepthBufferSize(24);
    format.setStencilBufferSize(8);
    format.setSwapBehavior(QSurfaceFormat::DoubleBuffer);
    QSurfaceFormat::setDefaultFormat(format);
    QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts, true);

    QApplication app(argc, argv);
    app.setStyle(QStyleFactory::create(QStringLiteral("Fusion")));
    app.setApplicationName(QStringLiteral("Crumblt Client"));
    app.setApplicationDisplayName(QStringLiteral("Crumblt Client"));
    app.setOrganizationName(QStringLiteral("Crumblt"));
    crumblt::qt_theme::apply(&app);

    EnetScope enet_scope;
    if (!enet_scope.initialized) {
        std::cerr << "[" << opts.client_name << "] Failed to initialize network transport!\n";
        return 1;
    }
    std::cout << "[" << opts.client_name << "] Token identity tag: "
              << crumblt::identity::token_tag(token).substr(0, 8) << "\n";

    crumblt::client_qt::ClientQtOptions qt_opts;
    qt_opts.supervisor_url = opts.supervisor;
    qt_opts.display_name = opts.client_name;
    qt_opts.token = token;
    qt_opts.bearer_token = !opts.admin_token.empty() ? opts.admin_token : opts.bearer_token;
    if (qt_opts.bearer_token.empty() && !opts.bearer_file.empty()) {
        std::string tok, ferr;
        if (!read_bearer_file_secure(opts.bearer_file, tok, ferr)) {
            std::cerr << "[Client] Refusing bearer file: " << ferr << "\n";
            return 1;
        }
        qt_opts.bearer_token = tok;
    }
    qt_opts.upload_path = opts.upload_path;
    qt_opts.selected_room = opts.room_id;
    qt_opts.initial_chat = opts.initial_chat;
    qt_opts.simulate_wasd = opts.simulate_wasd;
    qt_opts.duration_seconds = opts.duration_seconds;
    qt_opts.max_packets = opts.max_packets;
    qt_opts.simulated_loss_rate = opts.simulated_loss_rate;
    qt_opts.verbose_network = opts.verbose_network;
    qt_opts.latency_probe = opts.latency_probe;

    // Test/dev hook: open a specific UI state or demo world on launch
    // (CRUMBLT_QT_ACTION=guest|rooms|handshake|world|login-error).
    const QByteArray dbg_action = qgetenv("CRUMBLT_QT_ACTION");

    crumblt::client_qt::ClientQtWindow window(std::move(qt_opts));
    window.show();

    if (!dbg_action.isEmpty()) {
        const QString act = QString::fromLocal8Bit(dbg_action);
        QTimer::singleShot(300, &window, [&window, act]() { window.runDevAction(act); });
    }

    const QByteArray grab_path = qgetenv("CRUMBLT_QT_GRAB");
    if (!grab_path.isEmpty()) {
        int grab_ms = 1500;
        bool ok_ms = false;
        const int parsed_ms = qEnvironmentVariableIntValue("CRUMBLT_QT_GRAB_MS", &ok_ms);
        if (ok_ms && parsed_ms > 0) grab_ms = parsed_ms;
        QTimer::singleShot(grab_ms, &app, [&window, grab_path]() {
            const QPixmap pm = window.grab();
            pm.save(QString::fromLocal8Bit(grab_path));
            std::cerr << "[Client] Grabbed " << pm.width() << "x" << pm.height()
                      << " visible=" << window.isVisible()
                      << " central=" << (window.centralWidget() ? window.centralWidget()->width() : 0)
                      << "x" << (window.centralWidget() ? window.centralWidget()->height() : 0) << "\n";
            if (QWidget* modal = QApplication::activeModalWidget()) {
                const QString modal_path = QString::fromLocal8Bit(grab_path) + QStringLiteral(".modal.png");
                const QPixmap mp = modal->grab();
                mp.save(modal_path);
                std::cerr << "[Client] Grabbed modal " << mp.width() << "x" << mp.height() << "\n";
                modal->close();
            }
            QCoreApplication::exit(0);
        });
    }

    const int rc = app.exec();
    crumblt::client_world::g_running = false;
    return rc;
}
