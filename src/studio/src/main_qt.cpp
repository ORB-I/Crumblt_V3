// Crumblt Studio - Qt 6 Widgets entry point.
//
// The Qt build is the only Studio build. The interactive editor is the Qt
// Widgets shell (QOpenGLWidget viewport + docks/panels); headless self-tests
// and the quality/ray-traced capture proofs run natively in this binary too.
#include <QApplication>
#include <QSurfaceFormat>
#include <QTimer>
#include <QStyleFactory>
#include <QPixmap>

#include <csignal>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <cmath>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include <SDL3/SDL.h>
#include <SDL3/SDL_opengl.h>
#include <GL/gl.h>
#include <enet/enet.h>

#include "crumblt/core/aa_gl.hpp"
#include "studio_all.hpp"
#include "studio_headless.hpp"
#include "studio_qt_window.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace {

using crumblt::studio_types::g_running;
using crumblt::studio_types::g_enet_ready;
using crumblt::studio_types::AssetCache;

struct EnetScope {
    bool initialized{false};
    EnetScope() { initialized = (enet_initialize() == 0); }
    ~EnetScope() { if (initialized) enet_deinitialize(); }
    EnetScope(const EnetScope&) = delete;
    EnetScope& operator=(const EnetScope&) = delete;
};

void signal_handler(int signal) {
    if (signal == SIGINT || signal == SIGTERM) {
        g_running = false;
    }
}

void print_usage() {
    std::cout
        << "Crumblt Studio (Qt)\n"
        << "Usage: crumblt-studio [options]\n"
        << "  --duration <seconds>     Exit after N seconds\n"
        << "  --frames <count>         Exit after N frames\n"
        << "  --aa <off|fxaa|dynamic>  Anti-aliasing mode\n"
        << "  --headless               Run headless self-tests and exit\n"
        << "  --capture-quality <path> Render a Primitive/Standard capture PNG and exit\n"
        << "  --capture-rt <path>      Render a ray-traced capture PNG and exit\n"
        << "  -h, --help               Show this help\n";
}

bool parse_strict_int(const char* text, int& out) {
    if (!text || !*text) return false;
    char* end = nullptr;
    errno = 0;
    long value = std::strtol(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0') return false;
    if (value < -2147483647L || value > 2147483647L) return false;
    out = static_cast<int>(value);
    return true;
}

// Minimal hidden SDL/OpenGL 2.1 context for the GL capture proofs. These
// modes render offscreen into the window's back buffer and read it back with
// glReadPixels; they never present.
struct HiddenGlContext {
    SDL_Window* window{nullptr};
    SDL_GLContext context{nullptr};
    bool sdl_initialized{false};

    bool init() {
        if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
            std::cerr << "[Studio] SDL_Init failed: " << SDL_GetError() << "\n";
            return false;
        }
        sdl_initialized = true;
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
        SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
        SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
        window = SDL_CreateWindow("Crumblt Studio Capture", 1280, 720,
                                  SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE);
        if (!window) {
            std::cerr << "[Studio] SDL_CreateWindow failed: " << SDL_GetError() << "\n";
            return false;
        }
        context = SDL_GL_CreateContext(window);
        if (!context) {
            std::cerr << "[Studio] SDL_GL_CreateContext failed: " << SDL_GetError() << "\n";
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

#ifdef _WIN32
// Windowed subsystem (WIN32_EXECUTABLE): no console window when launched by
// the launcher or Explorer. CLI modes still need stdout, so re-attach to the
// parent console only when a console flag is present and no usable stdout
// handle was inherited (e.g. pipe capture).
void attach_parent_console_for_cli(int argc, char* argv[]) {
    static const char* kConsoleFlags[] = {
        "--headless", "--duration", "--frames", "--help", "-h",
        "--capture-quality", "--capture-rt", "--aa"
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

} // namespace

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
        const char* arg = argv[i];
        if (std::strcmp(arg, "--help") == 0 || std::strcmp(arg, "-h") == 0) {
            print_usage();
            return 0;
        }
        if (std::strcmp(arg, "--duration") == 0) {
            if (i + 1 >= argc || !parse_strict_int(argv[i + 1], duration_seconds)) {
                std::cerr << "[Studio] Invalid --duration value (want an integer number of seconds)\n";
                return 2;
            }
            ++i;
        } else if (std::strcmp(arg, "--frames") == 0) {
            if (i + 1 >= argc || !parse_strict_int(argv[i + 1], max_frames)) {
                std::cerr << "[Studio] Invalid --frames value (want an integer frame count)\n";
                return 2;
            }
            ++i;
        } else if (std::strcmp(arg, "--headless") == 0) {
            headless = true;
        } else if (std::strcmp(arg, "--capture-quality") == 0) {
            if (i + 1 >= argc) {
                std::cerr << "[Studio] Missing value for --capture-quality\n";
                return 2;
            }
            capture_quality_path = argv[++i];
        } else if (std::strcmp(arg, "--capture-rt") == 0) {
            if (i + 1 >= argc) {
                std::cerr << "[Studio] Missing value for --capture-rt\n";
                return 2;
            }
            capture_rt_path = argv[++i];
        } else if (std::strcmp(arg, "--aa") == 0) {
            if (i + 1 >= argc) {
                std::cerr << "[Studio] Invalid --aa value (want off|fxaa|dynamic)\n";
                return 2;
            }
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

    crumblt::Registry registry;
    AssetCache asset_cache;
    crumblt::WorldSnapshot default_snapshot = crumblt::WorldSnapshot::create_default();
    default_snapshot.apply_to(registry);
    std::cout << "[Studio] Loaded default world snapshot into local ECS registry ("
              << default_snapshot.entities.size() << " entities initialized).\n";

    entt::entity selected_entity = entt::null;

    if (headless) {
        return crumblt::studio_headless::run_headless_self_tests(registry, asset_cache, selected_entity);
    }

    // --capture-quality: Studio edit-viewport shadow proof. Renders the real
    // render_scene_3d scene (default snapshot + one floating cube) in
    // Primitive and Standard, stitches side by side, and checks the Standard
    // panel carries a real cast shadow on the ground. local_avatar_id is 888
    // to match the real UI default (any other value risks misclassifying
    // scene entities as the avatar).
    if (!capture_quality_path.empty()) {
        HiddenGlContext gl;
        if (!gl.init()) return 1;
        const int W = 640, H = 480;
        SDL_SetWindowSize(gl.window, W, H);
        SDL_HideWindow(gl.window);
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
          sf.direction = crumblt::math::Vec3{-4.0f, 3.0f, -6.0f};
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
        cap_cam.target = crumblt::math::Vec3{0.3f, 0.5f, -0.6f};
        auto render_one = [&](crumblt::render::QualityTier tier) {
            crumblt::studio_render::set_quality_tier(tier);
            glGetError();
            crumblt::studio_play::render_scene_3d(registry, asset_cache, cap_cam, W, H, 0, 0, W, H, false, 888u, entt::null, entt::null, nullptr);
            glFinish();
            std::vector<unsigned char> pixels(static_cast<size_t>(W) * H * 3);
            glReadPixels(0, 0, W, H, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());
            return pixels;
        };
        (void)render_one(crumblt::render::QualityTier::Standard); // warmup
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

    // --capture-rt: software ray-traced proof. Renders the editor scene
    // through the Ray Traced tier and writes a standalone PNG. The check
    // re-renders with the capsule hidden and counts pixels that brighten.
    if (!capture_rt_path.empty()) {
        HiddenGlContext gl;
        if (!gl.init()) return 1;
        const int W = 640, H = 480;
        SDL_SetWindowSize(gl.window, W, H);
        SDL_HideWindow(gl.window);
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
        add_mesh("RTCube", "models/primitive_cube.obj", {0.0f, 0.5f, 0.0f}, 15.0f, {0.85f, 0.55f, 0.25f}, false);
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
    app.setApplicationName(QStringLiteral("Crumblt Studio"));
    app.setApplicationDisplayName(QStringLiteral("Crumblt Studio"));
    app.setOrganizationName(QStringLiteral("Crumblt"));

    // Quit promptly on Ctrl+C / SIGTERM (g_running is set by the handler).
    QTimer shutdown_watch;
    QObject::connect(&shutdown_watch, &QTimer::timeout, [&app]() {
        if (!g_running) app.quit();
    });
    shutdown_watch.start(200);

    StudioWindow window(duration_seconds, max_frames);
    window.show();
    const QByteArray grab_path = qgetenv("CRUMBLT_QT_GRAB");
    if (!grab_path.isEmpty()) {
        int grab_ms = 1500;
        bool ok_ms = false;
        const int parsed_ms = qEnvironmentVariableIntValue("CRUMBLT_QT_GRAB_MS", &ok_ms);
        if (ok_ms && parsed_ms > 0) grab_ms = parsed_ms;
        QTimer::singleShot(grab_ms, &app, [&window, grab_path]() {
            const QPixmap pm = window.grab();
            pm.save(QString::fromLocal8Bit(grab_path));
            std::cerr << "[Studio] Grabbed " << pm.width() << "x" << pm.height()
                      << " visible=" << window.isVisible()
                      << " central=" << (window.centralWidget() ? window.centralWidget()->width() : 0)
                      << "x" << (window.centralWidget() ? window.centralWidget()->height() : 0) << "\n";
            // exit() instead of quit(): quit() would try to close the window
            // and an unsaved project would block on the save prompt.
            if (QWidget* modal = QApplication::activeModalWidget()) {
                const QString modal_path = QString::fromLocal8Bit(grab_path) + QStringLiteral(".modal.png");
                const QPixmap mp = modal->grab();
                mp.save(modal_path);
                std::cerr << "[Studio] Grabbed modal " << mp.width() << "x" << mp.height() << "\n";
                // Leave the dialog's nested exec() loop so exit(0) takes effect.
                modal->close();
            }
            QCoreApplication::exit(0);
        });
    }
    const int rc = app.exec();
    g_running = false;
    return rc;
}
