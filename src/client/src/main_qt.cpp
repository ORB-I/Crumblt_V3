// Crumblt Client — Qt 6 Widgets entry point.
//
// The Qt build owns the interactive client shell (login, room browser,
// handshake screens, QOpenGLWidget world viewport + Qt overlays). Automation
// and headless paths (--headless, --capture-quality, --capture-rt,
// --self-test-gravity, --play-local, --latency-probe, --simulate-wasd,
// --duration, --max-packets, --drop-rate, --verbose-network) are forwarded
// verbatim to crumblt-client-legacy.exe so the legacy SDL/ImGui binary
// remains the single implementation of those tools.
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
#include <string>
#include <vector>

#include "crumblt/core/aa_gl.hpp"
#include "crumblt/core/io.hpp"
#include "client_qt_window.hpp"
#include "client_render.hpp"
#include "client_session.hpp"
#include "client_world.hpp"
#include "join_menu.hpp"
#include "crumblt_qt_theme.hpp"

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

struct EnetScope {
    bool initialized{false};
    EnetScope() { initialized = (enet_initialize() == 0); }
    ~EnetScope() { if (initialized) enet_deinitialize(); }
    EnetScope(const EnetScope&) = delete;
    EnetScope& operator=(const EnetScope&) = delete;
};

void signal_handler(int signal) {
    if (signal == SIGINT || signal == SIGTERM) {
        crumblt::client_world::g_running = false;
    }
}

void print_usage() {
    std::cout
        << "Crumblt Spatial Client (Qt)\n"
        << "Usage: crumblt-client [options]\n"
        << "  --supervisor <url>   Supervisor base URL\n"
        << "  --room <id>          Pre-select a room\n"
        << "  --name <s>           Display name\n"
        << "  --chat <s>           Initial chat message\n"
        << "  --token <s>          Client identity token\n"
        << "  --token-file <p>     Read client identity token from file\n"
        << "  --admin-token <s>    Admin/device bearer for supervisor calls\n"
        << "  --bearer <s>         Join bearer sent on WS + join\n"
        << "  --bearer-file <p>    Launcher token handoff file\n"
        << "  --upload <path>      Pre-fill the room upload path\n"
        << "  --quality <primitive|standard|raytraced>  Starting quality tier\n"
        << "  --aa <off|fxaa|dynamic>                   Anti-aliasing mode\n"
        << "  --headless  --capture-quality <png>  --capture-rt <png>\n"
        << "  --self-test-gravity  --play-local  --latency-probe  --simulate-wasd\n"
        << "  --duration <sec>  --max-packets <n>  --drop-rate <0..1>  --verbose-network\n"
        << "  (automation flags are forwarded to crumblt-client-legacy)\n"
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

// Run crumblt-client-legacy.exe beside this executable with the original
// command line and return its exit code.
int forward_to_legacy() {
    wchar_t self_path[MAX_PATH];
    const DWORD self_len = GetModuleFileNameW(nullptr, self_path, MAX_PATH);
    if (self_len == 0 || self_len >= MAX_PATH) {
        std::cerr << "[Client] Unable to resolve the executable path.\n";
        return 1;
    }
    const std::filesystem::path legacy =
        std::filesystem::path(self_path).parent_path() / L"crumblt-client-legacy.exe";
    std::error_code ec;
    if (!std::filesystem::exists(legacy, ec)) {
        std::cerr << "[Client] Legacy CLI helper not found next to the client: "
                  << legacy.string() << "\n";
        return 1;
    }

    int wargc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (!wargv || wargc <= 0) {
        if (wargv) LocalFree(wargv);
        std::cerr << "[Client] Unable to read the command line.\n";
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
        std::cerr << "[Client] Failed to launch legacy CLI helper: " << std::strerror(errno) << "\n";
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

    // Help before forwarding: the Qt client owns its own usage text.
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            print_usage();
            return 0;
        }
    }

    // Forward automation/headless flags verbatim to the legacy binary.
    static const char* kLegacyFlags[] = {
        "--headless", "--capture-quality", "--capture-rt", "--self-test-gravity",
        "--play-local", "--studio", "--latency-probe", "--simulate-wasd",
        "--duration", "--max-packets", "--drop-rate", "--verbose-network",
    };
    for (int i = 1; i < argc; ++i) {
        for (const char* f : kLegacyFlags) {
            if (std::strcmp(argv[i], f) == 0) {
#ifdef _WIN32
                return forward_to_legacy();
#else
                std::cerr << "[Client] Legacy CLI forwarding is only implemented on Windows.\n";
                return 1;
#endif
            }
        }
    }

    crumblt::client_qt::ClientQtOptions opts;
    std::string token_file;
    std::string admin_token;
    std::string bearer_file;
    std::string quality_arg;
    std::string aa_arg;
    auto need_value = [&](int& i, const char* flag) -> std::string {
        if (i + 1 >= argc) {
            std::cerr << "[Client] Missing value for " << flag << "\n";
            print_usage();
            std::exit(2);
        }
        return argv[++i];
    };
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--supervisor") {
            opts.supervisor_url = need_value(i, arg.c_str());
        } else if (arg == "--room") {
            opts.selected_room = need_value(i, arg.c_str());
        } else if (arg == "--name") {
            opts.display_name = need_value(i, arg.c_str());
        } else if (arg == "--chat") {
            opts.initial_chat = need_value(i, arg.c_str());
        } else if (arg == "--token") {
            opts.token = need_value(i, arg.c_str());
        } else if (arg == "--token-file") {
            token_file = need_value(i, arg.c_str());
        } else if (arg == "--admin-token") {
            admin_token = need_value(i, arg.c_str());
        } else if (arg == "--bearer") {
            opts.bearer_token = need_value(i, arg.c_str());
        } else if (arg == "--bearer-file") {
            bearer_file = need_value(i, arg.c_str());
        } else if (arg == "--upload") {
            opts.upload_path = need_value(i, arg.c_str());
        } else if (arg == "--quality") {
            quality_arg = need_value(i, arg.c_str());
        } else if (arg == "--aa") {
            aa_arg = need_value(i, arg.c_str());
        } else if (arg == "--ip") {
            need_value(i, arg.c_str()); // legacy-only; accepted and ignored here
        } else if (arg == "--port") {
            long long parsed = 0;
            if (!parse_ll_arg(need_value(i, arg.c_str()).c_str(), 1, 65535, parsed)) {
                std::cerr << "[Client] Invalid --port value\n";
                return 2;
            }
        } else {
            std::cerr << "[Client] Unknown argument: " << arg << "\n";
            print_usage();
            return 2;
        }
    }

    if (opts.display_name.empty()) opts.display_name = "Player";
    opts.display_name = crumblt::io::bounded_ui_text(opts.display_name, 64);
    if (opts.display_name.empty()) opts.display_name = "Player";
    opts.initial_chat = crumblt::io::bounded_ui_text(opts.initial_chat, 512);
    if (opts.supervisor_url.size() > 4096 || opts.upload_path.size() > 4096 ||
        opts.token.size() > 256 || admin_token.size() > 512 || opts.bearer_token.size() > 512 ||
        token_file.size() > 4096 || bearer_file.size() > 4096 ||
        opts.selected_room.size() > 64) {
        std::cerr << "[Client] Argument is too long\n";
        return 2;
    }

    if (!quality_arg.empty()) {
        crumblt::render::QualityTier tier;
        if (!crumblt::render::parse_quality_tier(quality_arg, tier)) {
            std::cerr << "[Client] Invalid --quality value (want primitive|standard|raytraced)\n";
            return 2;
        }
        crumblt::client_render::set_quality_tier(tier);
        std::cout << "[Client] Quality tier: " << crumblt::render::quality_tier_name(tier) << "\n";
    }
    if (!aa_arg.empty()) {
        crumblt::render::AntiAliasingMode aa;
        if (!crumblt::render::parse_aa_mode(aa_arg, aa)) {
            std::cerr << "[Client] Invalid --aa value (want off|fxaa|dynamic)\n";
            return 2;
        }
        crumblt::render::set_aa_mode(aa);
        std::cout << "[Client] Anti-aliasing: " << crumblt::render::aa_mode_name(aa) << "\n";
    }

    std::string token_path;
    const std::string token = load_or_create_token(opts.token, token_file, token_path);
    if (token.empty()) {
        std::cerr << "[Client] Invalid client token or could not create token file\n";
        return 1;
    }
    opts.token = token;

    if (opts.bearer_token.empty() && !admin_token.empty()) opts.bearer_token = admin_token;
    if (opts.bearer_token.empty() && !bearer_file.empty()) {
        std::string tok, ferr;
        if (crumblt::io::read_file(bearer_file, tok, &ferr, 4096)) {
            tok = crumblt::io::trim_copy(tok);
            if (!tok.empty() && tok.size() <= 512) opts.bearer_token = tok;
        }
    }
    crumblt::client_session::g_join_bearer = !opts.bearer_token.empty() ? opts.bearer_token : token;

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
        std::cerr << "[" << opts.display_name << "] Failed to initialize network transport!\n";
        return 1;
    }

    // Test/dev hook: open a specific UI state or demo world on launch
    // (CRUMBLT_QT_ACTION=guest|rooms|handshake|world|login-error).
    const QByteArray dbg_action = qgetenv("CRUMBLT_QT_ACTION");

    crumblt::client_qt::ClientQtWindow window(std::move(opts));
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
