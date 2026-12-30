// Crumblt Studio — Qt 6 Widgets entry point.
//
// The Qt build owns the interactive editor (QOpenGLWidget viewport + Qt
// Widgets chrome). Heavy CLI-only paths (--headless, --capture-quality,
// --capture-rt) are forwarded verbatim to crumblt-studio-legacy.exe so the
// legacy Dear ImGui editor remains the single implementation of those tools.
#include <QApplication>
#include <QSurfaceFormat>
#include <QTimer>
#include <QStyleFactory>
#include <QPixmap>

#include <csignal>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <iostream>
#include <string>
#include <vector>

#include <enet/enet.h>

#include "crumblt/core/aa_gl.hpp"
#include "studio_all.hpp"
#include "studio_qt_window.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include <process.h>
#include <filesystem>
#endif

namespace {

using crumblt::studio_types::g_running;
using crumblt::studio_types::g_enet_ready;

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
        << "  --headless               Run legacy headless self-tests (forwarded)\n"
        << "  --capture-quality <path> Render a quality capture (forwarded)\n"
        << "  --capture-rt <path>      Render a ray-traced capture (forwarded)\n"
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

// Run crumblt-studio-legacy.exe beside this executable with the original
// command line and return its exit code.
int forward_to_legacy(int argc, char* argv[]) {
    (void)argc;
    (void)argv;
    wchar_t self_path[MAX_PATH];
    const DWORD self_len = GetModuleFileNameW(nullptr, self_path, MAX_PATH);
    if (self_len == 0 || self_len >= MAX_PATH) {
        std::cerr << "[Studio] Unable to resolve the executable path.\n";
        return 1;
    }
    const std::filesystem::path legacy =
        std::filesystem::path(self_path).parent_path() / L"crumblt-studio-legacy.exe";
    std::error_code ec;
    if (!std::filesystem::exists(legacy, ec)) {
        std::cerr << "[Studio] Legacy CLI helper not found next to the editor: "
                  << legacy.string() << "\n";
        return 1;
    }

    int wargc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (!wargv || wargc <= 0) {
        if (wargv) LocalFree(wargv);
        std::cerr << "[Studio] Unable to read the command line.\n";
        return 1;
    }
    const std::wstring legacy_ws = legacy.wstring();
    std::vector<const wchar_t*> child_args;
    child_args.reserve(static_cast<size_t>(wargc) + 1);
    child_args.push_back(legacy_ws.c_str());
    for (int i = 1; i < wargc; ++i) child_args.push_back(wargv[i]);
    child_args.push_back(nullptr);

    const intptr_t rc = _wspawnv(_P_WAIT, legacy_ws.c_str(), child_args.data());
    LocalFree(wargv);
    if (rc == -1) {
        std::cerr << "[Studio] Failed to launch legacy CLI helper: " << std::strerror(errno) << "\n";
        return 1;
    }
    return static_cast<int>(rc);
}
#endif

} // namespace

int main(int argc, char* argv[]) {
#ifdef _WIN32
    attach_parent_console_for_cli(argc, argv);
#endif
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    // Forward legacy CLI-only modes verbatim.
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--headless") == 0 ||
            std::strcmp(argv[i], "--capture-quality") == 0 ||
            std::strcmp(argv[i], "--capture-rt") == 0) {
#ifdef _WIN32
            return forward_to_legacy(argc, argv);
#else
            std::cerr << "[Studio] Legacy CLI forwarding is only implemented on Windows.\n";
            return 1;
#endif
        }
    }

    int duration_seconds = -1;
    int max_frames = -1;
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

    EnetScope enet_scope;
    g_enet_ready = enet_scope.initialized;
    if (!g_enet_ready) {
        std::cerr << "[Studio] Warning: ENet failed to initialize; Play Mode will be unavailable.\n";
    }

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
