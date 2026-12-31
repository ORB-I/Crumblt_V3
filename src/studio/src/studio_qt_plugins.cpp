// M8 Studio plugins: Qt shell integration.
//
// Owns the PluginManager lifecycle in the Qt editor, renders declarative plugin
// panels as dock widgets, contributes toolbar buttons and menu items, wires the
// consent/install/package/remove dialogs and the host hooks (clipboard, file
// dialogs, prompts, confirmations and a self-contained WinHTTP GET transport).
#include "studio_qt_window.hpp"

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QDirIterator>
#include <QDockWidget>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QDesktopServices>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QRegularExpression>
#include <QSignalBlocker>
#include <QSlider>
#include <QStyle>
#include <QToolBar>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidget>

#include "crumblt/core/studio_plugins.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#endif

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <set>
#include <unordered_map>

namespace {

using crumblt::json::Value;
namespace fs = std::filesystem;

QString qs(const std::string& s) { return QString::fromStdString(s); }
std::string ss(const QString& s) { return s.toStdString(); }

QString pluginCapabilityLabel(const std::string& cap) {
    if (cap == "studio_ui") return QStringLiteral("Show its own panel and messages in Studio");
    if (cap == "studio_scene_read") return QStringLiteral("Read the scene tree, objects and current selection");
    if (cap == "studio_scene_write") return QStringLiteral("Change the scene (add, move or delete objects)");
    if (cap == "studio_project_write") return QStringLiteral("Import assets into the project folder");
    if (cap == "studio_files_read") return QStringLiteral("Read files you pick in a file dialog");
    if (cap == "studio_files_write") return QStringLiteral("Write files you pick in a file dialog");
    if (cap == "studio_network") return QStringLiteral("Make web requests to addresses the plugin uses");
    if (cap == "studio_clipboard") return QStringLiteral("Read and write the clipboard");
    return qs(cap);
}

QString friendlyPluginError(const QString& raw) {
    QString text = raw.trimmed();
    static const QRegularExpression code(QStringLiteral("^ERR_[A-Z0-9_]+\\s*[:|-]?\\s*"));
    text.remove(code);
    if (text.isEmpty()) text = QStringLiteral("Something went wrong. Check the folder and try again.");
    return text;
}

std::string json_string(const std::string& v) {
    return Value::make_string(v).dump();
}

std::string value_to_text(const Value& v) {
    if (v.is_string()) return v.as_string();
    if (v.is_number()) {
        double d = v.as_number();
        if (d == static_cast<double>(static_cast<long long>(d))) {
            return std::to_string(static_cast<long long>(d));
        }
        return v.dump();
    }
    if (v.is_bool()) return v.as_bool() ? "true" : "false";
    return {};
}

std::string prop_string(const Value& props, const char* key, const std::string& fallback = {}) {
    const Value* v = props.find(key);
    if (!v) return fallback;
    return value_to_text(*v);
}

double prop_number(const Value& props, const char* key, double fallback = 0.0) {
    const Value* v = props.find(key);
    if (!v || !v->is_number()) return fallback;
    return v->as_number();
}

bool prop_bool(const Value& props, const char* key, bool fallback = false) {
    const Value* v = props.find(key);
    if (!v || !v->is_bool()) return fallback;
    return v->as_bool();
}

const Value& node_props(const Value& node, Value& storage) {
    const Value* p = node.find("props");
    if (p && p->is_object()) return *p;
    storage = Value::make_object();
    return storage;
}

// ---------------------------------------------------------------------------
// Host HTTP transport (WinHTTP loaded dynamically so no extra link library is
// required for the Qt Studio target).
// ---------------------------------------------------------------------------
#ifdef _WIN32
struct WinHttpFns {
    HMODULE mod{nullptr};
    decltype(&WinHttpOpen) open{nullptr};
    decltype(&WinHttpConnect) connect{nullptr};
    decltype(&WinHttpOpenRequest) open_request{nullptr};
    decltype(&WinHttpSendRequest) send_request{nullptr};
    decltype(&WinHttpReceiveResponse) receive_response{nullptr};
    decltype(&WinHttpQueryHeaders) query_headers{nullptr};
    decltype(&WinHttpQueryDataAvailable) query_data{nullptr};
    decltype(&WinHttpReadData) read_data{nullptr};
    decltype(&WinHttpCloseHandle) close{nullptr};
    decltype(&WinHttpSetTimeouts) set_timeouts{nullptr};
    bool load() {
        if (mod) return true;
        mod = LoadLibraryW(L"winhttp.dll");
        if (!mod) return false;
        open = reinterpret_cast<decltype(open)>(GetProcAddress(mod, "WinHttpOpen"));
        connect = reinterpret_cast<decltype(connect)>(GetProcAddress(mod, "WinHttpConnect"));
        open_request = reinterpret_cast<decltype(open_request)>(GetProcAddress(mod, "WinHttpOpenRequest"));
        send_request = reinterpret_cast<decltype(send_request)>(GetProcAddress(mod, "WinHttpSendRequest"));
        receive_response = reinterpret_cast<decltype(receive_response)>(GetProcAddress(mod, "WinHttpReceiveResponse"));
        query_headers = reinterpret_cast<decltype(query_headers)>(GetProcAddress(mod, "WinHttpQueryHeaders"));
        query_data = reinterpret_cast<decltype(query_data)>(GetProcAddress(mod, "WinHttpQueryDataAvailable"));
        read_data = reinterpret_cast<decltype(read_data)>(GetProcAddress(mod, "WinHttpReadData"));
        close = reinterpret_cast<decltype(close)>(GetProcAddress(mod, "WinHttpCloseHandle"));
        set_timeouts = reinterpret_cast<decltype(set_timeouts)>(GetProcAddress(mod, "WinHttpSetTimeouts"));
        if (!open || !connect || !open_request || !send_request || !receive_response ||
            !query_headers || !query_data || !read_data || !close) {
            FreeLibrary(mod);
            mod = nullptr;
            return false;
        }
        return true;
    }
};

WinHttpFns& winhttp_fns() {
    static WinHttpFns fns;
    return fns;
}

bool host_http_get(const std::string& url, std::string& body, std::string& error) {
    body.clear();
    error.clear();
    const size_t scheme_end = url.find("://");
    if (scheme_end == std::string::npos) { error = "ERR_INVALID_ARG invalid URL"; return false; }
    std::string scheme = url.substr(0, scheme_end);
    for (char& c : scheme) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    bool secure = false;
    if (scheme == "https") secure = true;
    else if (scheme != "http") { error = "ERR_INVALID_ARG unsupported URL scheme"; return false; }
    std::string rest = url.substr(scheme_end + 3);
    if (rest.empty()) { error = "ERR_INVALID_ARG URL has no host"; return false; }
    std::string hostport = rest;
    std::string path = "/";
    const size_t slash = rest.find('/');
    if (slash != std::string::npos) {
        hostport = rest.substr(0, slash);
        path = rest.substr(slash);
    }
    std::string host = hostport;
    unsigned port = secure ? 443u : 80u;
    const size_t colon = hostport.rfind(':');
    if (colon != std::string::npos && hostport.find(']') == std::string::npos) {
        host = hostport.substr(0, colon);
        const std::string p = hostport.substr(colon + 1);
        if (p.empty() || p.size() > 5) { error = "ERR_INVALID_ARG invalid URL port"; return false; }
        for (char c : p) if (!std::isdigit(static_cast<unsigned char>(c))) { error = "ERR_INVALID_ARG invalid URL port"; return false; }
        const unsigned long parsed = std::strtoul(p.c_str(), nullptr, 10);
        if (parsed == 0 || parsed > 65535) { error = "ERR_INVALID_ARG invalid URL port"; return false; }
        port = static_cast<unsigned>(parsed);
    }
    if (host.empty()) { error = "ERR_INVALID_ARG URL has no host"; return false; }
    for (char c : host) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc <= 0x20 || uc >= 0x7f) { error = "ERR_INVALID_ARG URL host must be ASCII"; return false; }
    }
    for (char c : path) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc <= 0x20 || uc >= 0x7f) { error = "ERR_INVALID_ARG URL path must be ASCII"; return false; }
    }
    WinHttpFns& fns = winhttp_fns();
    if (!fns.load()) { error = "network transport is not available"; return false; }
    const std::wstring whost(host.begin(), host.end());
    const std::wstring wpath(path.begin(), path.end());
    HINTERNET session = fns.open(L"CrumbltStudio/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                 WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) { error = "network request failed to start"; return false; }
    if (fns.set_timeouts) fns.set_timeouts(session, 10000, 10000, 10000, 10000);
    HINTERNET conn = fns.connect(session, whost.c_str(), static_cast<INTERNET_PORT>(port), 0);
    if (!conn) {
        fns.close(session);
        error = "network connection failed";
        return false;
    }
    HINTERNET req = fns.open_request(conn, L"GET", wpath.c_str(), nullptr, WINHTTP_NO_REFERER,
                                     WINHTTP_DEFAULT_ACCEPT_TYPES,
                                     secure ? WINHTTP_FLAG_SECURE : 0);
    if (!req) {
        fns.close(conn);
        fns.close(session);
        error = "network request failed";
        return false;
    }
    bool ok = false;
    // No Authorization/Cookie headers are ever attached: only GET with defaults.
    if (fns.send_request(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        fns.receive_response(req, nullptr)) {
        DWORD status = 0;
        DWORD status_size = sizeof(status);
        if (fns.query_headers(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                              WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                              WINHTTP_NO_HEADER_INDEX)) {
            if (status >= 200 && status < 300) {
                ok = true;
                constexpr size_t kMaxBody = 1024u * 1024u;
                for (;;) {
                    DWORD avail = 0;
                    if (!fns.query_data(req, &avail) || avail == 0) break;
                    std::string chunk;
                    chunk.resize(avail);
                    DWORD read = 0;
                    if (!fns.read_data(req, chunk.data(), avail, &read) || read == 0) break;
                    chunk.resize(read);
                    if (body.size() + chunk.size() > kMaxBody) {
                        error = "ERR_LIMIT response exceeds 1 MiB";
                        ok = false;
                        break;
                    }
                    body += chunk;
                }
            } else {
                error = "ERR_NETWORK HTTP status " + std::to_string(status);
            }
        } else {
            error = "network request failed";
        }
    } else {
        error = "network request failed";
    }
    fns.close(req);
    fns.close(conn);
    fns.close(session);
    if (ok) body.shrink_to_fit();
    return ok;
}
#else
bool host_http_get(const std::string&, std::string&, std::string& error) {
    error = "network transport is not available";
    return false;
}
#endif

} // namespace

// ---------------------------------------------------------------------------
// Per-window plugin UI state
// ---------------------------------------------------------------------------
struct StudioWindow::PluginUiState {
    struct PanelBinding {
        QDockWidget* dock{nullptr};
        std::string title;
        std::string area;
        std::string content;
        uint64_t revision{0};
    };
    std::string config_dir;
    std::map<std::string, PanelBinding> panels; // "id|handle" -> binding
    QDockWidget* dock{nullptr};
    QTreeWidget* tree{nullptr};
    QLabel* hint{nullptr};
    QLabel* empty{nullptr};
    QLabel* checklist{nullptr};
    QLabel* draft_label{nullptr};
    QString draft_dir;
    std::string checklist_sig;
    QMenu* menu{nullptr};
    QToolBar* toolbar{nullptr};
    std::vector<QAction*> contributed;
    std::string actions_sig;
    std::string list_sig;
    bool built{false};
};

namespace {

// Renders one declarative widget-tree node into Qt widgets.
struct PluginRenderCtx {
    std::string plugin_id;
    std::string panel_handle;
    std::function<void(const std::string&, const std::string&, const std::string&)> fire;
};

QWidget* build_plugin_node(const Value& node, const PluginRenderCtx& ctx, QWidget* parent, int depth);

void add_plugin_children(const Value& node, const PluginRenderCtx& ctx, QWidget* parent,
                         QBoxLayout* layout, int depth) {
    const Value* children = node.find("children");
    if (!children || !children->is_array()) return;
    for (const auto& child : children->as_array()) {
        QWidget* w = build_plugin_node(child, ctx, parent, depth + 1);
        if (w) layout->addWidget(w);
    }
}

QWidget* build_plugin_node(const Value& node, const PluginRenderCtx& ctx, QWidget* parent, int depth) {
    if (!node.is_object() || depth > 24) return nullptr;
    Value prop_storage;
    const Value& props = node_props(node, prop_storage);
    std::string type = "Column";
    if (const Value* tv = node.find("type"); tv && tv->is_string()) type = tv->as_string();
    std::string id;
    if (const Value* iv = node.find("id"); iv && iv->is_string()) id = iv->as_string();

    auto fire = [&ctx, id](const char* event, const std::string& value_json) {
        if (!id.empty() && ctx.fire) ctx.fire(id, event, value_json);
    };
    auto set_accessible = [&](QWidget* w, const char* fallback) {
        std::string name = prop_string(props, "label");
        if (name.empty()) name = prop_string(props, "text");
        if (name.empty()) name = prop_string(props, "tooltip");
        if (name.empty()) name = fallback;
        if (w && !name.empty()) w->setAccessibleName(qs(name));
    };

    if (type == "Row" || type == "Column" || type == "Panel") {
        auto* w = new QWidget(parent);
        auto* lay = (type == "Row") ? static_cast<QBoxLayout*>(new QHBoxLayout(w))
                                    : static_cast<QBoxLayout*>(new QVBoxLayout(w));
        lay->setContentsMargins(type == "Panel" ? 8 : 0, type == "Panel" ? 8 : 0,
                                type == "Panel" ? 8 : 0, type == "Panel" ? 8 : 0);
        lay->setSpacing(6);
        const int gap = static_cast<int>(prop_number(props, "gap", 6.0));
        lay->setSpacing(std::max(0, gap));
        add_plugin_children(node, ctx, w, lay, depth);
        return w;
    }
    if (type == "Label") {
        auto* w = new QLabel(qs(prop_string(props, "text")), parent);
        w->setWordWrap(prop_bool(props, "wrap", true));
        w->setTextInteractionFlags(Qt::TextSelectableByMouse);
        if (const Value* v = props.find("color"); v && v->is_string()) {
            w->setStyleSheet(QStringLiteral("color: %1;").arg(qs(v->as_string())));
        }
        set_accessible(w, "Label");
        return w;
    }
    if (type == "Button") {
        auto* w = new QPushButton(qs(prop_string(props, "text", "Button")), parent);
        w->setEnabled(!prop_bool(props, "disabled", false));
        if (const Value* tip = props.find("tooltip"); tip && tip->is_string()) w->setToolTip(qs(tip->as_string()));
        set_accessible(w, "Button");
        QObject::connect(w, &QPushButton::clicked, w, [fire]() { fire("click", "null"); });
        return w;
    }
    if (type == "TextInput") {
        auto* w = new QLineEdit(parent);
        {
            QSignalBlocker block(w);
            w->setText(qs(prop_string(props, "value")));
        }
        if (const Value* ph = props.find("placeholder"); ph && ph->is_string()) w->setPlaceholderText(qs(ph->as_string()));
        set_accessible(w, "Text Input");
        QObject::connect(w, &QLineEdit::textEdited, w, [fire](const QString& text) {
            fire("change", json_string(ss(text)));
        });
        QObject::connect(w, &QLineEdit::returnPressed, w, [w, fire]() {
            fire("submit", json_string(ss(w->text())));
        });
        return w;
    }
    if (type == "TextArea") {
        auto* w = new QPlainTextEdit(parent);
        {
            QSignalBlocker block(w);
            w->setPlainText(qs(prop_string(props, "value")));
        }
        w->setMaximumHeight(static_cast<int>(prop_number(props, "maxHeight", 160.0)));
        if (const Value* ph = props.find("placeholder"); ph && ph->is_string()) w->setPlaceholderText(qs(ph->as_string()));
        set_accessible(w, "Text Area");
        QObject::connect(w, &QPlainTextEdit::textChanged, w, [w, fire]() {
            fire("change", json_string(ss(w->toPlainText())));
        });
        return w;
    }
    if (type == "Checkbox") {
        auto* w = new QCheckBox(qs(prop_string(props, "text")), parent);
        {
            QSignalBlocker block(w);
            bool checked = prop_bool(props, "checked", false);
            if (const Value* v = props.find("value"); v && v->is_bool()) checked = v->as_bool();
            w->setChecked(checked);
        }
        set_accessible(w, "Checkbox");
        QObject::connect(w, &QCheckBox::toggled, w, [fire](bool on) {
            fire("change", on ? "true" : "false");
        });
        return w;
    }
    if (type == "Slider") {
        auto* w = new QSlider(Qt::Horizontal, parent);
        const double min_v = prop_number(props, "min", 0.0);
        const double max_v = prop_number(props, "max", 100.0);
        const double step = std::max(0.001, prop_number(props, "step", 1.0));
        const int steps = std::max(1, static_cast<int>((max_v - min_v) / step));
        w->setRange(0, steps);
        {
            QSignalBlocker block(w);
            const double value = prop_number(props, "value", min_v);
            int pos = static_cast<int>((value - min_v) / step + 0.5);
            w->setValue(std::clamp(pos, 0, steps));
        }
        set_accessible(w, "Slider");
        QObject::connect(w, &QSlider::valueChanged, w, [fire, min_v, step](int pos) {
            double value = min_v + step * static_cast<double>(pos);
            if (value == static_cast<double>(static_cast<long long>(value))) {
                fire("change", std::to_string(static_cast<long long>(value)));
            } else {
                fire("change", Value::make_number(value).dump());
            }
        });
        return w;
    }
    if (type == "Dropdown") {
        auto* w = new QComboBox(parent);
        const Value* options = props.find("options");
        if (const Value* items = props.find("items"); items && items->is_array() && (!options || !options->is_array())) {
            options = items;
        }
        std::string current = prop_string(props, "value");
        int current_index = 0;
        if (options && options->is_array()) {
            int idx = 0;
            for (const auto& opt : options->as_array()) {
                std::string label, val;
                if (opt.is_object()) {
                    const Value* lv = opt.find("label");
                    label = lv && lv->is_string() ? lv->as_string() : value_to_text(opt);
                    const Value* vv = opt.find("value");
                    val = vv ? value_to_text(*vv) : label;
                    if (label.empty()) label = val;
                } else {
                    label = value_to_text(opt);
                    val = label;
                }
                w->addItem(qs(label), qs(val));
                if (!current.empty() && val == current) current_index = idx;
                ++idx;
            }
        }
        {
            QSignalBlocker block(w);
            if (w->count() > 0) w->setCurrentIndex(current_index);
        }
        set_accessible(w, "Dropdown");
        QObject::connect(w, QOverload<int>::of(&QComboBox::currentIndexChanged), w, [w, fire](int) {
            const std::string val = ss(w->currentData().toString());
            fire("change", json_string(val));
        });
        return w;
    }
    if (type == "List") {
        auto* w = new QListWidget(parent);
        const Value* items = props.find("items");
        if (const Value* options = props.find("options"); options && options->is_array() && (!items || !items->is_array())) {
            items = options;
        }
        w->setMaximumHeight(static_cast<int>(prop_number(props, "maxHeight", 180.0)));
        if (items && items->is_array()) {
            for (const auto& item : items->as_array()) {
                std::string label, val;
                if (item.is_object()) {
                    const Value* lv = item.find("label");
                    label = lv && lv->is_string() ? lv->as_string() : value_to_text(item);
                    const Value* vv = item.find("value");
                    val = vv ? value_to_text(*vv) : label;
                    if (label.empty()) label = val;
                } else {
                    label = value_to_text(item);
                    val = label;
                }
                auto* li = new QListWidgetItem(qs(label), w);
                li->setData(Qt::UserRole, qs(val));
            }
        }
        set_accessible(w, "List");
        QObject::connect(w, &QListWidget::currentItemChanged, w, [fire](QListWidgetItem* current, QListWidgetItem*) {
            if (!current) return;
            fire("change", json_string(ss(current->data(Qt::UserRole).toString())));
        });
        QObject::connect(w, &QListWidget::itemDoubleClicked, w, [fire](QListWidgetItem* item) {
            if (!item) return;
            fire("submit", json_string(ss(item->data(Qt::UserRole).toString())));
        });
        return w;
    }
    if (type == "Separator") {
        auto* w = new QFrame(parent);
        w->setFrameShape(QFrame::HLine);
        w->setFrameShadow(QFrame::Sunken);
        return w;
    }
    if (type == "Spacer") {
        auto* w = new QWidget(parent);
        if (prop_bool(props, "horizontal", true)) w->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        else w->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Expanding);
        const double fixed = prop_number(props, "size", 0.0);
        if (fixed > 0.0) {
            if (prop_bool(props, "horizontal", true)) w->setMinimumWidth(static_cast<int>(fixed));
            else w->setMinimumHeight(static_cast<int>(fixed));
        }
        return w;
    }
    // Unknown node type: show a small placeholder rather than failing the whole panel.
    auto* w = new QLabel(QStringLiteral("[%1]").arg(qs(type)), parent);
    w->setStyleSheet(QStringLiteral("color: #8A8A94; font-style: italic;"));
    return w;
}

QString dock_area_name(const std::string& area) {
    if (area == "left") return QStringLiteral("left");
    if (area == "bottom") return QStringLiteral("bottom");
    if (area == "tabbed") return QStringLiteral("tabbed");
    if (area == "floating") return QStringLiteral("floating");
    return QStringLiteral("right");
}

} // namespace

// ---------------------------------------------------------------------------
// StudioWindow plugin integration
// ---------------------------------------------------------------------------
void StudioWindow::initPlugins() {
    if (plugins_) return;
    plugins_ = std::make_unique<crumblt::studio_plugins::PluginManager>();
    plugin_ui_ = new PluginUiState();

    // Config dir: CRUMBLT_STUDIO_CONFIG_DIR override, else %APPDATA%/Crumblt/Studio.
    QString cfg;
    const QByteArray env_cfg = qgetenv("CRUMBLT_STUDIO_CONFIG_DIR");
    if (!env_cfg.isEmpty()) {
        cfg = QString::fromLocal8Bit(env_cfg);
    } else {
        const QString appdata = qEnvironmentVariable("APPDATA");
        cfg = appdata.isEmpty() ? (QDir::homePath() + QStringLiteral("/.crumblt/studio"))
                                : (appdata + QStringLiteral("/Crumblt/Studio"));
    }
    plugin_ui_->config_dir = ss(cfg);

    plugins_->set_scene(&registry, nullptr, nullptr, &selected_entity, nullptr);
    std::string err;
    if (!plugins_->configure(plugin_ui_->config_dir, std::string(), err)) {
        console.error("Plugins unavailable: " + err);
    }

    // Host hooks: editor dialogs, clipboard, file pickers and HTTP GET.
    plugins_->clipboard_set_hook = [](const std::string& text) {
        if (QClipboard* cb = QGuiApplication::clipboard()) cb->setText(qs(text));
    };
    plugins_->clipboard_get_hook = [](std::string& out) {
        QClipboard* cb = QGuiApplication::clipboard();
        if (!cb) return false;
        out = ss(cb->text());
        return true;
    };
    plugins_->prompt_hook = [this](const std::string& title, const std::string& message,
                                   std::string& out) {
        bool ok = false;
        const QString text = QInputDialog::getText(this, qs(title), qs(message), QLineEdit::Normal,
                                                   qs(out), &ok);
        if (!ok) return false;
        out = ss(text);
        return true;
    };
    plugins_->confirm_hook = [this](const std::string& title, const std::string& message) {
        const auto answer = QMessageBox::question(this, qs(title), qs(message),
                                                  QMessageBox::Yes | QMessageBox::No,
                                                  QMessageBox::No);
        return answer == QMessageBox::Yes ? 1 : 0;
    };
    plugins_->file_pick_hook = [this](const std::string& mode, const std::string& title,
                                      const std::string& filter, std::string& out_path) {
        QString selected;
        const QString qtitle = qs(title.empty() ? (mode == "write" ? "Save File" : "Open File") : title);
        const QString qfilter = qs(filter);
        if (mode == "write") {
            selected = QFileDialog::getSaveFileName(this, qtitle, QString(), qfilter);
        } else {
            selected = QFileDialog::getOpenFileName(this, qtitle, QString(), qfilter);
        }
        if (selected.isEmpty()) return false;
        out_path = ss(selected);
        return true;
    };
    plugins_->network_hook = [](const std::string& url, std::string& body, std::string& error) {
        return host_http_get(url, body, error);
    };
    plugins_->set_ui_available(true);

    // ---- Plugins management dock ----------------------------------------
    plugin_ui_->dock = new QDockWidget(QStringLiteral("Plugins"), this);
    plugin_ui_->dock->setObjectName(QStringLiteral("pluginsDock"));
    auto* dw = new QWidget(plugin_ui_->dock);
    dw->setObjectName(QStringLiteral("panel"));
    auto* dlay = new QVBoxLayout(dw);
    dlay->setContentsMargins(8, 8, 8, 8);
    dlay->setSpacing(6);

    // Primary creation entry + Help.
    auto* topRow = new QHBoxLayout();
    topRow->setSpacing(6);
    auto* createBtn = new QPushButton(QStringLiteral("Create Plugin..."), dw);
    createBtn->setObjectName(QStringLiteral("pluginCreateButton"));
    createBtn->setToolTip(QStringLiteral("Scaffold a new plugin folder with plugin.json and a starter script"));
    createBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background: #B82630; border: 1px solid #E63946; border-radius: 2px; "
        "padding: 5px 10px; color: #FFFFFF; font-weight: 600; } QPushButton:hover { background: #D32F2F; }"));
    auto* helpBtn = new QPushButton(QStringLiteral("?"), dw);
    helpBtn->setObjectName(QStringLiteral("pluginHelpButton"));
    helpBtn->setFixedWidth(26);
    helpBtn->setToolTip(QStringLiteral("Open Help: Plugins: creating, exporting, installing"));
    topRow->addWidget(createBtn, 1);
    topRow->addWidget(helpBtn);
    dlay->addLayout(topRow);
    connect(createBtn, &QPushButton::clicked, this, &StudioWindow::actionCreatePlugin);
    connect(helpBtn, &QPushButton::clicked, this, [this]() {
        openHelp(QStringLiteral("creating-plugin"));
    });

    plugin_ui_->tree = new QTreeWidget(dw);
    plugin_ui_->tree->setObjectName(QStringLiteral("pluginsTree"));
    plugin_ui_->tree->setColumnCount(5);
    plugin_ui_->tree->setHeaderLabels({QStringLiteral("Name"), QStringLiteral("Version"),
                                       QStringLiteral("Scope"), QStringLiteral("Status"),
                                       QStringLiteral("Capabilities")});
    plugin_ui_->tree->setRootIsDecorated(false);
    plugin_ui_->tree->setAlternatingRowColors(false);
    plugin_ui_->tree->setSelectionMode(QAbstractItemView::SingleSelection);
    plugin_ui_->tree->setMinimumHeight(120);
    dlay->addWidget(plugin_ui_->tree, 1);

    plugin_ui_->empty = new QLabel(
        QStringLiteral("No plugins installed yet. Press Create Plugin to build one, or Install to add a .crumblt-plugin file."),
        dw);
    plugin_ui_->empty->setObjectName(QStringLiteral("pluginsEmptyLabel"));
    plugin_ui_->empty->setWordWrap(true);
    plugin_ui_->empty->setStyleSheet(QStringLiteral("color: #9A9AA5; font-size: 12px;"));
    dlay->addWidget(plugin_ui_->empty);

    plugin_ui_->draft_label = new QLabel(dw);
    plugin_ui_->draft_label->setObjectName(QStringLiteral("pluginDraftLabel"));
    plugin_ui_->draft_label->setWordWrap(true);
    plugin_ui_->draft_label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    plugin_ui_->draft_label->setStyleSheet(QStringLiteral("color: #9A9AA5; font-size: 11px;"));
    plugin_ui_->draft_label->hide();
    dlay->addWidget(plugin_ui_->draft_label);

    plugin_ui_->checklist = new QLabel(dw);
    plugin_ui_->checklist->setObjectName(QStringLiteral("pluginChecklistLabel"));
    plugin_ui_->checklist->setWordWrap(true);
    plugin_ui_->checklist->setTextFormat(Qt::RichText);
    plugin_ui_->checklist->setTextInteractionFlags(Qt::TextBrowserInteraction);
    connect(plugin_ui_->checklist, &QLabel::linkActivated, this, [this](const QString& link) {
        if (link.startsWith(QStringLiteral("help:"))) openHelp(link.mid(5));
        else if (link.startsWith(QStringLiteral("topic:"))) openHelp(link.mid(6));
    });
    plugin_ui_->checklist->hide();
    dlay->addWidget(plugin_ui_->checklist);

    plugin_ui_->hint = new QLabel(QStringLiteral("Plugins are editor tooling only; they never ship in rooms. "
                                                 "Use the console (plugins ...) for logs and undo."), dw);
    plugin_ui_->hint->setObjectName(QStringLiteral("cardHint"));
    plugin_ui_->hint->setWordWrap(true);
    dlay->addWidget(plugin_ui_->hint);

    auto* grid = new QGridLayout();
    grid->setSpacing(4);
    auto mkBtn = [&](const QString& text, const QString& tip) {
        auto* b = new QPushButton(text, dw);
        b->setToolTip(tip);
        b->setProperty("cssClass", QStringLiteral("panelButton"));
        return b;
    };
    auto* enableBtn = mkBtn(QStringLiteral("Enable"), QStringLiteral("Enable the selected plugin (asks for consent when needed)"));
    auto* disableBtn = mkBtn(QStringLiteral("Disable"), QStringLiteral("Disable the selected plugin"));
    auto* reloadBtn = mkBtn(QStringLiteral("Reload"), QStringLiteral("Reload the selected plugin"));
    auto* removeBtn = mkBtn(QStringLiteral("Remove"), QStringLiteral("Uninstall the selected plugin"));
    auto* installBtn = mkBtn(QStringLiteral("Install..."), QStringLiteral("Install a .crumblt-plugin package or folder"));
    auto* validateBtn = mkBtn(QStringLiteral("Validate"), QStringLiteral("Check the draft plugin before exporting"));
    auto* exportBtn = mkBtn(QStringLiteral("Export Plugin"), QStringLiteral("Validate and write a .crumblt-plugin package"));
    exportBtn->setObjectName(QStringLiteral("pluginExportButton"));
    exportBtn->setStyleSheet(QStringLiteral(
        "QPushButton { background: #1F3A2A; border: 1px solid #2F6B4A; border-radius: 2px; "
        "padding: 5px 10px; color: #DDF5E5; font-weight: 600; } QPushButton:hover { background: #28523A; }"));
    grid->addWidget(enableBtn, 0, 0);
    grid->addWidget(disableBtn, 0, 1);
    grid->addWidget(reloadBtn, 0, 2);
    grid->addWidget(removeBtn, 0, 3);
    grid->addWidget(installBtn, 1, 0, 1, 2);
    grid->addWidget(validateBtn, 1, 2, 1, 2);
    grid->addWidget(exportBtn, 2, 0, 1, 4);
    dlay->addLayout(grid);
    connect(validateBtn, &QPushButton::clicked, this, &StudioWindow::actionValidatePlugin);
    connect(exportBtn, &QPushButton::clicked, this, &StudioWindow::actionExportPlugin);
    plugin_ui_->dock->setWidget(dw);

    connect(enableBtn, &QPushButton::clicked, this, [this]() {
        if (!plugins_ || !plugin_ui_ || !plugin_ui_->tree) return;
        QTreeWidgetItem* item = plugin_ui_->tree->currentItem();
        if (!item) return;
        const std::string id = ss(item->data(0, Qt::UserRole).toString());
        if (id.empty()) return;
        auto* inst = plugins_->find(id);
        if (inst && (inst->needs_consent || plugins_->consent_required(id))) {
            showPluginConsent(id);
        } else {
            std::string err;
            if (!plugins_->enable_plugin(id, err)) console.error("Plugin enable failed: " + err);
        }
        refreshPluginUi();
    });
    connect(disableBtn, &QPushButton::clicked, this, [this]() {
        if (!plugins_ || !plugin_ui_ || !plugin_ui_->tree) return;
        QTreeWidgetItem* item = plugin_ui_->tree->currentItem();
        if (!item) return;
        const std::string id = ss(item->data(0, Qt::UserRole).toString());
        std::string err;
        if (!plugins_->disable_plugin(id, err)) console.error("Plugin disable failed: " + err);
        refreshPluginUi();
    });
    connect(reloadBtn, &QPushButton::clicked, this, [this]() {
        if (!plugins_ || !plugin_ui_ || !plugin_ui_->tree) return;
        QTreeWidgetItem* item = plugin_ui_->tree->currentItem();
        if (!item) return;
        const std::string id = ss(item->data(0, Qt::UserRole).toString());
        std::string err;
        if (!plugins_->reload_plugin(id, err)) console.error("Plugin reload failed: " + err);
        refreshPluginUi();
    });
    connect(removeBtn, &QPushButton::clicked, this, [this]() {
        if (!plugins_ || !plugin_ui_ || !plugin_ui_->tree) return;
        QTreeWidgetItem* item = plugin_ui_->tree->currentItem();
        if (!item) return;
        const std::string id = ss(item->data(0, Qt::UserRole).toString());
        if (id.empty()) return;
        QMessageBox box(this);
        box.setIcon(QMessageBox::Warning);
        box.setWindowTitle(QStringLiteral("Remove Plugin"));
        box.setText(QStringLiteral("Remove plugin '%1'?").arg(qs(id)));
        box.setInformativeText(QStringLiteral("The package is deleted. Room and project files are not touched."));
        QPushButton* removeAll = box.addButton(QStringLiteral("Remove + Delete Settings"), QMessageBox::DestructiveRole);
        QPushButton* removeKeep = box.addButton(QStringLiteral("Remove, Keep Settings"), QMessageBox::AcceptRole);
        box.addButton(QMessageBox::Cancel);
        box.exec();
        if (box.clickedButton() != removeAll && box.clickedButton() != removeKeep) return;
        std::string err;
        if (!plugins_->remove_plugin(id, err, box.clickedButton() == removeAll)) {
            console.error("Plugin remove failed: " + err);
        }
        refreshPluginUi();
    });
    connect(installBtn, &QPushButton::clicked, this, &StudioWindow::actionInstallPlugin);
    connect(plugin_ui_->tree, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem* item) {
        if (!item || !plugins_) return;
        const std::string id = ss(item->data(0, Qt::UserRole).toString());
        const std::string out = plugins_->handle_command("plugins logs " + id);
        if (!out.empty()) {
            QMessageBox::information(this, QStringLiteral("Plugin Logs - %1").arg(qs(id)), qs(out));
        }
    });

    QMenuBar* mb = menuBar();
    plugin_ui_->menu = mb->addMenu(QStringLiteral("&Plugins"));
    plugin_ui_->toolbar = toolbar_;
    if (plugin_ui_->dock) {
        addDockWidget(Qt::RightDockWidgetArea, plugin_ui_->dock);
        tabifyDockWidget(inspector_dock_, plugin_ui_->dock);
    }
    console.plugins = plugins_.get();
    plugin_ui_->built = true;

    setAcceptDrops(true);

    // Initial discovery + startup (sorted by id; broken plugins stay isolated).
    plugins_->scan();
    plugins_->startup();
    // Force the first menu rebuild so the management actions are present even
    // when no plugin contributes items.
    plugin_ui_->actions_sig = std::string("<initial>");
    refreshPluginUi();
    refreshPluginChecklist();
}

void StudioWindow::shutdownPlugins() {
    if (!plugins_) {
        delete plugin_ui_;
        plugin_ui_ = nullptr;
        return;
    }
    if (plugin_ui_) {
        // Close plugin panel docks first so unload hooks do not touch deleted widgets.
        for (auto& kv : plugin_ui_->panels) {
            if (kv.second.dock) {
                removeDockWidget(kv.second.dock);
                kv.second.dock->deleteLater();
            }
        }
        plugin_ui_->panels.clear();
        for (QAction* a : plugin_ui_->contributed) {
            if (a) {
                if (toolbar_) toolbar_->removeAction(a);
                a->deleteLater();
            }
        }
        plugin_ui_->contributed.clear();
    }
    plugins_->shutdown();
    console.plugins = nullptr;
    delete plugin_ui_;
    plugin_ui_ = nullptr;
}

void StudioWindow::reconfigurePluginsForProject(bool notify_room) {
    if (!plugins_ || !plugin_ui_) return;
    std::string root;
    if (!project.current_path.empty()) {
        std::error_code ec;
        fs::path p = fs::path(project.current_path);
        if (p.is_relative()) p = fs::absolute(p, ec);
        root = p.parent_path().lexically_normal().string();
    }
    if (root == plugin_project_root_ && plugins_->project_root() == root) {
        if (notify_room && !root.empty()) {
            const std::string room_json = crumblt::studio_publish::serialize_room_json(registry, project.room_name);
            plugins_->notify_room_opened(room_json);
        }
        return;
    }
    if (!plugin_project_root_.empty()) plugins_->notify_room_closed();
    plugins_->shutdown();
    std::string err;
    if (plugins_->configure(plugin_ui_->config_dir, root, err)) {
        plugins_->set_scene(&registry, nullptr, nullptr, &selected_entity, nullptr);
        if (!root.empty()) plugins_->set_asset_dir("assets");
        plugins_->scan();
        plugins_->startup();
    } else {
        console.error("Plugins reconfigure failed: " + err);
    }
    plugin_project_root_ = root;
    if (notify_room && !root.empty()) {
        const std::string room_json = crumblt::studio_publish::serialize_room_json(registry, project.room_name);
        plugins_->notify_room_opened(room_json);
    }
    refreshPluginUi();
}

void StudioWindow::showPluginConsent(const std::string& id) {
    if (!plugins_) return;
    auto* inst = plugins_->find(id);
    if (!inst) return;
    QStringList caps;
    for (const auto& cap : inst->declared) {
        caps << QStringLiteral("  - %1: %2").arg(pluginCapabilityLabel(cap), qs(cap));
    }
    const QString capText = caps.isEmpty()
        ? QStringLiteral("  (no capabilities requested)")
        : caps.join(QStringLiteral("\n"));
    const QString message =
        QStringLiteral("Plugin '%1' (%2 v%3) is asking for permission to:\n%4\n\n"
                       "Only allow this if you trust where the plugin came from. A plugin with these permissions "
                       "can change your project files or scene. You can disable it at any time from the Plugins panel.\n\n"
                       "Allow these permissions?")
            .arg(qs(id), qs(inst->manifest.name), qs(inst->manifest.version), capText);
    QMessageBox consentBox(this);
    consentBox.setIcon(QMessageBox::Question);
    consentBox.setWindowTitle(QStringLiteral("Plugin Permissions"));
    consentBox.setText(message);
    QPushButton* allowBtn = consentBox.addButton(QStringLiteral("Allow"), QMessageBox::YesRole);
    consentBox.addButton(QMessageBox::No);
    consentBox.setDefaultButton(QMessageBox::No);
    consentBox.exec();
    const auto answer = consentBox.clickedButton() == allowBtn ? QMessageBox::Yes : QMessageBox::No;
    if (answer != QMessageBox::Yes) return;
    std::string err;
    if (!plugins_->grant_consent(id, err)) {
        console.error("Plugin consent failed: " + err);
        return;
    }
    if (!plugins_->enable_plugin(id, err)) console.error("Plugin enable failed: " + err);
    refreshPluginUi();
}

void StudioWindow::installPluginFromDialog(bool project_scope) {
    if (!plugins_) return;
    const QString selected = QFileDialog::getOpenFileName(
        this, QStringLiteral("Install Plugin Package"), QString(),
        QStringLiteral("Crumblt Plugin (*.crumblt-plugin);;All Files (*.*)"));
    if (selected.isEmpty()) return;
    const std::string path = ss(QDir::toNativeSeparators(selected));
    std::string err;
    if (!plugins_->install_plugin(path, project_scope, err)) {
        QMessageBox box(this);
        box.setIcon(QMessageBox::Warning);
        box.setWindowTitle(QStringLiteral("Install Plugin"));
        box.setText(QStringLiteral("This plugin could not be installed."));
        box.setInformativeText(friendlyPluginError(qs(err)) + QStringLiteral("\n\nThe file should be a .crumblt-plugin zip made by Export Plugin."));
        QPushButton* helpBtn = box.addButton(QStringLiteral("Where do I install this?"), QMessageBox::HelpRole);
        box.addButton(QMessageBox::Ok);
        box.exec();
        if (box.clickedButton() == helpBtn) openHelp(QStringLiteral("installing-plugins"));
        console.error("Plugin install failed: " + err);
        return;
    }
    refreshPluginUi();
    // Offer consent for newly installed plugins that need it.
    const std::string list = plugins_->handle_command("plugins list");
    (void)list;
}

void StudioWindow::dragEnterEvent(QDragEnterEvent* event) {
    if (event && event->mimeData() && event->mimeData()->hasUrls()) {
        for (const QUrl& url : event->mimeData()->urls()) {
            if (!url.isLocalFile()) continue;
            const QString path = url.toLocalFile();
            if (QFileInfo(path).isDir() || path.endsWith(QStringLiteral(".crumblt-plugin"), Qt::CaseInsensitive)) {
                event->acceptProposedAction();
                return;
            }
        }
    }
    QMainWindow::dragEnterEvent(event);
}

void StudioWindow::dropEvent(QDropEvent* event) {
    if (!event || !event->mimeData() || !event->mimeData()->hasUrls() || !plugins_) {
        QMainWindow::dropEvent(event);
        return;
    }
    bool accepted = false;
    for (const QUrl& url : event->mimeData()->urls()) {
        if (!url.isLocalFile()) continue;
        const QString local = url.toLocalFile();
        const QFileInfo info(local);
        if (!info.isDir() && !local.endsWith(QStringLiteral(".crumblt-plugin"), Qt::CaseInsensitive)) continue;
        bool project_scope = false;
        if (!plugin_project_root_.empty()) {
            QMessageBox ask(this);
            ask.setWindowTitle(QStringLiteral("Install Plugin"));
            ask.setText(QStringLiteral("Install '%1'?").arg(info.fileName()));
            QPushButton* userBtn = ask.addButton(QStringLiteral("User"), QMessageBox::AcceptRole);
            QPushButton* projBtn = ask.addButton(QStringLiteral("This Project"), QMessageBox::AcceptRole);
            ask.addButton(QMessageBox::Cancel);
            ask.exec();
            if (ask.clickedButton() == userBtn) project_scope = false;
            else if (ask.clickedButton() == projBtn) project_scope = true;
            else continue;
        }
        std::string err;
        if (plugins_->install_plugin(ss(QDir::toNativeSeparators(local)), project_scope, err)) {
            accepted = true;
            setStatus("Plugin installed: " + info.fileName().toStdString());
        } else {
            console.error("Plugin install failed: " + err);
        }
    }
    if (accepted) {
        refreshPluginUi();
        event->acceptProposedAction();
    } else {
        event->ignore();
    }
}

void StudioWindow::tickPlugins(float dt) {
    if (!plugins_ || !plugin_ui_) return;
    const bool playing = session.is_playing.load();
    if (playing != plugin_play_active_) {
        plugin_play_active_ = playing;
        if (playing) plugins_->notify_play_started("play");
        else plugins_->notify_play_stopped();
    }
    plugins_->tick(static_cast<double>(dt));

    if (!plugin_selection_synced_ || plugin_last_selected_ != selected_entity) {
        plugin_selection_synced_ = true;
        plugin_last_selected_ = selected_entity;
        plugins_->notify_selection_changed();
        if (hierarchy_) refreshHierarchy();
        refreshInspector();
    }
    refreshPluginUi();
}

void StudioWindow::refreshPluginUi() {
    if (!plugins_ || !plugin_ui_ || !plugin_ui_->built) return;

    const auto& instances = plugins_->instances();

    // ---- Plugins list (only rebuild when the summary signature changes) ----
    std::string list_sig;
    for (const auto& inst : instances) {
        list_sig += inst->scope + ":" + inst->manifest.id + ":" + inst->manifest.version + ":" +
                    inst->status + ":" + (inst->needs_consent ? "1" : "0") + ":" +
                    (inst->package_ok ? "1" : "0") + ":" + inst->last_error + "\n";
    }
    if (list_sig != plugin_ui_->list_sig && plugin_ui_->tree) {
        plugin_ui_->list_sig = list_sig;
        QString selected_id;
        if (QTreeWidgetItem* cur = plugin_ui_->tree->currentItem()) {
            selected_id = cur->data(0, Qt::UserRole).toString();
        }
        QSignalBlocker block(plugin_ui_->tree);
        plugin_ui_->tree->clear();
        // Group duplicate ids: both entries are shown and marked.
        for (const auto& inst : instances) {
            std::string status = inst->status;
            if (!inst->last_error.empty() && status == "error") status += " (see logs)";
            std::string caps;
            QStringList capTips;
            for (const auto& cap : inst->declared) {
                if (!caps.empty()) caps += ", ";
                caps += cap;
                if (inst->granted.count(cap)) caps += "*";
                capTips << QStringLiteral("%1: %2").arg(qs(cap), pluginCapabilityLabel(cap));
            }
            auto* item = new QTreeWidgetItem(plugin_ui_->tree);
            item->setText(0, qs(inst->manifest.name.empty() ? inst->manifest.id : inst->manifest.name));
            item->setText(1, qs(inst->manifest.version));
            item->setText(2, qs(inst->scope));
            item->setText(3, qs(status));
            item->setText(4, qs(caps));
            item->setData(0, Qt::UserRole, qs(inst->manifest.id));
            item->setToolTip(4, capTips.isEmpty() ? QStringLiteral("No capabilities requested")
                                                  : capTips.join(QStringLiteral("\n")) + QStringLiteral("\n(* = granted)"));
            if (!inst->last_error.empty()) item->setToolTip(3, qs(inst->last_error));
            if (!selected_id.isEmpty() && selected_id == qs(inst->manifest.id)) {
                plugin_ui_->tree->setCurrentItem(item);
            }
        }
    }
    if (plugin_ui_->empty) {
        plugin_ui_->empty->setVisible(plugin_ui_->tree && plugin_ui_->tree->topLevelItemCount() == 0);
    }

    // ---- Declarative plugin panels as dock widgets -------------------------
    std::set<std::string> live_panels;
    for (const auto& inst : instances) {
        if (!inst->enabled || !inst->sandbox) continue;
        const std::string& pid = inst->manifest.id;
        for (const auto& panel : inst->panels) {
            const std::string key = pid + "|" + panel.handle;
            live_panels.insert(key);
            auto it = plugin_ui_->panels.find(key);
            const std::string area = dock_area_name(panel.dock).toStdString();
            const bool exists = it != plugin_ui_->panels.end();
            const bool needs_rebuild = !exists || it->second.content != panel.content_json ||
                                       it->second.title != panel.title || it->second.area != area;
            if (!needs_rebuild) continue;

            QDockWidget* dock = nullptr;
            if (exists) {
                dock = it->second.dock;
                if (it->second.area != area) {
                    removeDockWidget(dock);
                    const Qt::DockWidgetArea qarea =
                        area == "left" ? Qt::LeftDockWidgetArea :
                        area == "bottom" ? Qt::BottomDockWidgetArea : Qt::RightDockWidgetArea;
                    addDockWidget(qarea, dock);
                    if (area == "tabbed" && inspector_dock_) {
                        tabifyDockWidget(inspector_dock_, dock);
                        dock->show();
                        dock->raise();
                    }
                }
            } else {
                dock = new QDockWidget(qs(panel.title), this);
                dock->setObjectName(qs("pluginPanel_" + pid + "_" + panel.handle));
                dock->setAttribute(Qt::WA_DeleteOnClose, false);
                const Qt::DockWidgetArea qarea =
                    area == "left" ? Qt::LeftDockWidgetArea :
                    area == "bottom" ? Qt::BottomDockWidgetArea : Qt::RightDockWidgetArea;
                addDockWidget(qarea, dock);
                if (area == "tabbed" && inspector_dock_) {
                    tabifyDockWidget(inspector_dock_, dock);
                    dock->show();
                    dock->raise();
                } else if (area == "floating") {
                    dock->setFloating(true);
                }
                PluginUiState::PanelBinding binding;
                binding.dock = dock;
                plugin_ui_->panels[key] = binding;
                it = plugin_ui_->panels.find(key);
            }
            dock->setWindowTitle(qs(panel.title.empty() ? (inst->manifest.name + " - " + panel.handle)
                                                        : panel.title));

            // Build the panel body from the declarative widget tree.
            PluginRenderCtx ctx;
            ctx.plugin_id = pid;
            ctx.panel_handle = panel.handle;
            StudioWindow* win = this;
            const std::string panel_id = pid;
            const std::string panel_handle = panel.handle;
            ctx.fire = [win, panel_id, panel_handle](const std::string& widget_id, const std::string& event,
                                                     const std::string& value_json) {
                if (!win->plugins_) return;
                if (win->plugins_->trigger_widget_event(panel_id, panel_handle, widget_id, event, value_json)) {
                    win->afterSceneChanged(true, true);
                    win->refreshPluginUi();
                }
            };

            auto* scroll = new QScrollArea(dock);
            scroll->setWidgetResizable(true);
            scroll->setFrameShape(QFrame::NoFrame);
            auto* body = new QWidget(scroll);
            body->setObjectName(QStringLiteral("panel"));
            auto* root_layout = new QVBoxLayout(body);
            root_layout->setContentsMargins(0, 0, 0, 0);
            root_layout->setSpacing(0);

            Value content;
            std::string parse_error;
            if (!crumblt::json::Value::parse(panel.content_json.empty() ? "{}" : panel.content_json,
                                             content, parse_error) || !content.is_object()) {
                auto* err_label = new QLabel(QStringLiteral("Plugin panel content is not valid JSON."), body);
                err_label->setStyleSheet(QStringLiteral("color: #FF6B72;"));
                root_layout->addWidget(err_label);
            } else {
                const Value* root_node = nullptr;
                if (content.contains("type")) {
                    root_node = &content;
                } else if (const Value* tree = content.find("tree"); tree && tree->is_object()) {
                    root_node = tree;
                } else if (const Value* root = content.find("root"); root && root->is_object()) {
                    root_node = root;
                } else {
                    root_node = &content;
                }
                QWidget* w = build_plugin_node(*root_node, ctx, body, 0);
                if (w) root_layout->addWidget(w);
                else {
                    auto* empty_label = new QLabel(QStringLiteral("(empty panel)"), body);
                    empty_label->setStyleSheet(QStringLiteral("color: #8A8A94; font-style: italic;"));
                    root_layout->addWidget(empty_label);
                }
            }
            root_layout->addStretch(1);
            scroll->setWidget(body);
            QWidget* old = dock->widget();
            dock->setWidget(scroll);
            if (old) old->deleteLater();

            it->second.title = panel.title;
            it->second.area = area;
            it->second.content = panel.content_json;
            it->second.revision = inst->ui_revision;
        }
    }
    // Remove panels whose plugin/panel no longer exists.
    for (auto it = plugin_ui_->panels.begin(); it != plugin_ui_->panels.end();) {
        if (!live_panels.count(it->first)) {
            if (it->second.dock) {
                removeDockWidget(it->second.dock);
                it->second.dock->deleteLater();
            }
            it = plugin_ui_->panels.erase(it);
        } else {
            ++it;
        }
    }

    // ---- Toolbar buttons and menu items -----------------------------------
    std::string actions_sig;
    for (const auto& inst : instances) {
        if (!inst->enabled || !inst->sandbox) continue;
        for (const auto& tb : inst->toolbar) actions_sig += "T:" + inst->manifest.id + ":" + tb.handle + ":" + tb.text + ":" + tb.tooltip + "\n";
        for (const auto& mi : inst->menus) actions_sig += "M:" + inst->manifest.id + ":" + mi.handle + ":" + mi.menu + ":" + mi.label + "\n";
    }
    if (actions_sig != plugin_ui_->actions_sig) {
        plugin_ui_->actions_sig = actions_sig;
        for (QAction* a : plugin_ui_->contributed) {
            if (!a) continue;
            if (toolbar_) toolbar_->removeAction(a);
            a->deleteLater();
        }
        plugin_ui_->contributed.clear();
        if (plugin_ui_->menu) {
            menuBar()->removeAction(plugin_ui_->menu->menuAction());
            plugin_ui_->menu->deleteLater();
            plugin_ui_->menu = nullptr;
        }
        plugin_ui_->menu = menuBar()->addMenu(QStringLiteral("&Plugins"));
        // Group contributed menu items by their requested menu name. The top
        // level Plugins menu always shows the management actions.
        std::map<std::string, QMenu*> submenus;
        auto submenu_for = [&](const std::string& name) -> QMenu* {
            std::string key = name.empty() ? "Plugins" : name;
            auto it = submenus.find(key);
            if (it != submenus.end()) return it->second;
            QMenu* sub = plugin_ui_->menu ? plugin_ui_->menu->addMenu(qs(key)) : nullptr;
            submenus[key] = sub;
            return sub;
        };
        if (plugin_ui_->menu) {
            plugin_ui_->menu->addSeparator();
            QAction* manage = plugin_ui_->menu->addAction(QStringLiteral("Manage Plugins..."));
            connect(manage, &QAction::triggered, this, [this]() {
                if (plugin_ui_ && plugin_ui_->dock) {
                    plugin_ui_->dock->show();
                    plugin_ui_->dock->raise();
                }
            });
            QAction* openFolder = plugin_ui_->menu->addAction(QStringLiteral("Open Plugins Folder"));
            connect(openFolder, &QAction::triggered, this, [this]() {
                if (plugin_ui_) {
                    QDesktopServices::openUrl(QUrl::fromLocalFile(qs(plugin_ui_->config_dir + "/plugins")));
                }
            });
            QAction* createAct = plugin_ui_->menu->addAction(QStringLiteral("Create Plugin..."));
            connect(createAct, &QAction::triggered, this, &StudioWindow::actionCreatePlugin);
            QAction* validateAct = plugin_ui_->menu->addAction(QStringLiteral("Validate Plugin"));
            connect(validateAct, &QAction::triggered, this, &StudioWindow::actionValidatePlugin);
            QAction* exportAct = plugin_ui_->menu->addAction(QStringLiteral("Export Plugin..."));
            connect(exportAct, &QAction::triggered, this, &StudioWindow::actionExportPlugin);
            QAction* installAct = plugin_ui_->menu->addAction(QStringLiteral("Install Plugin..."));
            connect(installAct, &QAction::triggered, this, &StudioWindow::actionInstallPlugin);
            QAction* helpAct = plugin_ui_->menu->addAction(QStringLiteral("Plugin Help"));
            connect(helpAct, &QAction::triggered, this, [this]() {
                openHelp(QStringLiteral("creating-plugin"));
            });
            plugin_ui_->menu->addSeparator();
        }
        for (const auto& inst : instances) {
            if (!inst->enabled || !inst->sandbox) continue;
            const std::string pid = inst->manifest.id;
            for (const auto& tb : inst->toolbar) {
                auto* act = new QAction(qs(tb.text), this);
                if (!tb.tooltip.empty()) act->setToolTip(qs(tb.tooltip));
                act->setToolTip(qs(tb.tooltip.empty() ? ("Plugin: " + pid) : tb.tooltip));
                const std::string handle = tb.handle;
                connect(act, &QAction::triggered, this, [this, pid, handle]() {
                    if (plugins_ && plugins_->trigger_ui_click(pid, handle)) {
                        afterSceneChanged(true, true);
                        refreshPluginUi();
                    }
                });
                if (toolbar_) toolbar_->addAction(act);
                plugin_ui_->contributed.push_back(act);
            }
            for (const auto& mi : inst->menus) {
                QMenu* sub = submenu_for(mi.menu);
                if (!sub) continue;
                auto* act = sub->addAction(qs(mi.label));
                const std::string handle = mi.handle;
                connect(act, &QAction::triggered, this, [this, pid, handle]() {
                    if (plugins_ && plugins_->trigger_ui_click(pid, handle)) {
                        afterSceneChanged(true, true);
                        refreshPluginUi();
                    }
                });
                plugin_ui_->contributed.push_back(act);
            }
        }
    }

    refreshPluginChecklist();
}


namespace {

QString pluginJsonString(const QString& text) {
    QString out;
    out.reserve(text.size() + 8);
    for (const QChar c : text) {
        switch (c.unicode()) {
            case '"': out += QStringLiteral("\\\""); break;
            case '\\': out += QStringLiteral("\\\\"); break;
            case '\n': out += QStringLiteral("\\n"); break;
            case '\r': out += QStringLiteral("\\r"); break;
            case '\t': out += QStringLiteral("\\t"); break;
            default:
                if (c.unicode() < 0x20) out += QStringLiteral("\\u%1").arg(static_cast<uint>(c.unicode()), 4, 16, QLatin1Char('0'));
                else out += c;
        }
    }
    return out;
}

QString pluginIdFromName(const QString& name) {
    QString id;
    bool lastDash = false;
    for (const QChar c : name.trimmed().toLower()) {
        const bool ok = (c >= QLatin1Char('a') && c <= QLatin1Char('z')) ||
                        (c >= QLatin1Char('0') && c <= QLatin1Char('9')) ||
                        c == QLatin1Char('_') || c == QLatin1Char('-');
        if (ok) { id += c; lastDash = (c == QLatin1Char('-')); }
        else if (!lastDash && !id.isEmpty()) { id += QLatin1Char('-'); lastDash = true; }
    }
    while (id.endsWith(QLatin1Char('-')) || id.endsWith(QLatin1Char('_'))) id.chop(1);
    if (id.size() > 64) id.truncate(64);
    return id;
}

bool readTextFile(const QString& path, std::string& out) {
    std::ifstream in(ss(QDir::toNativeSeparators(path)), std::ios::binary);
    if (!in) return false;
    std::ostringstream buf;
    buf << in.rdbuf();
    out = buf.str();
    return true;
}

bool writeTextFile(const QString& path, const std::string& data) {
    std::ofstream out(ss(QDir::toNativeSeparators(path)), std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(out);
}

} // namespace

void StudioWindow::refreshPluginChecklist() {
    if (!plugin_ui_ || !plugin_ui_->checklist) return;
    const QString dir = plugin_ui_->draft_dir;
    if (dir.isEmpty() || !QFileInfo(dir).isDir()) {
        if (!plugin_ui_->checklist_sig.empty()) {
            plugin_ui_->checklist_sig.clear();
            plugin_ui_->checklist->hide();
            if (plugin_ui_->draft_label) plugin_ui_->draft_label->hide();
        }
        return;
    }

    // Cheap signature so per-frame UI refreshes do not re-read the draft.
    QStringList entries;
    QDirIterator it(dir, QDir::Files | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    const QDir base(dir);
    while (it.hasNext()) {
        it.next();
        const QFileInfo fi = it.fileInfo();
        entries << QStringLiteral("%1|%2|%3").arg(base.relativeFilePath(fi.absoluteFilePath()))
                       .arg(fi.size()).arg(fi.lastModified().toMSecsSinceEpoch());
    }
    entries.sort();
    const QString sig = dir + QStringLiteral("::") + entries.join(QStringLiteral(";"));
    if (sig == qs(plugin_ui_->checklist_sig)) return;
    plugin_ui_->checklist_sig = ss(sig);

    if (plugin_ui_->draft_label) {
        plugin_ui_->draft_label->setText(QStringLiteral("Draft plugin: %1").arg(QDir::toNativeSeparators(dir)));
        plugin_ui_->draft_label->show();
    }

    using crumblt::studio_plugins::PluginManifest;
    using crumblt::studio_plugins::parse_plugin_manifest;
    using crumblt::studio_plugins::validate_plugin_directory;

    QStringList lines;
    lines << QStringLiteral("<b>Ready to export?</b>");

    std::string manifest_text;
    PluginManifest manifest;
    std::string manifest_err;
    bool manifest_ok = false;
    if (!readTextFile(dir + QStringLiteral("/plugin.json"), manifest_text)) {
        lines << QStringLiteral("<span style='color:#FF6B72;'>\u2717 plugin.json is missing.</span> "
                                "<a href='help:creating-plugin' style='color:#7FB3FF;'>Show me</a>");
    } else if (!parse_plugin_manifest(manifest_text, manifest, manifest_err)) {
        manifest_ok = false;
        lines << QStringLiteral("<span style='color:#FF6B72;'>\u2717 plugin.json has a problem: %1</span> "
                                "<a href='help:creating-plugin' style='color:#7FB3FF;'>Show me</a>")
                     .arg(friendlyPluginError(qs(manifest_err)).toHtmlEscaped());
    } else {
        manifest_ok = true;
        lines << QStringLiteral("<span style='color:#64E08A;'>\u2713 plugin.json is valid.</span>");
    }

    if (manifest_ok) {
        const QString entry_path = dir + QStringLiteral("/") + qs(manifest.entry);
        if (QFileInfo::exists(entry_path) && QFileInfo(entry_path).isFile()) {
            lines << QStringLiteral("<span style='color:#64E08A;'>\u2713 Entry script %1 is present.</span>")
                         .arg(qs(manifest.entry).toHtmlEscaped());
        } else {
            lines << QStringLiteral("<span style='color:#FF6B72;'>\u2717 Entry script %1 is missing from the folder.</span> "
                                    "<a href='help:creating-plugin' style='color:#7FB3FF;'>Show me</a>")
                         .arg(qs(manifest.entry).toHtmlEscaped());
        }

        if (manifest.capabilities.empty()) {
            lines << QStringLiteral("<span style='color:#64E08A;'>\u2713 No capabilities requested (safest choice).</span>");
        } else {
            QStringList caps;
            for (const auto& cap : manifest.capabilities) {
                caps << QStringLiteral("%1 (%2)").arg(pluginCapabilityLabel(cap), qs(cap).toHtmlEscaped());
            }
            lines << QStringLiteral("<span style='color:#E0C36B;'>\u26A0 Requests: %1</span> "
                                    "<a href='help:capabilities-limits' style='color:#7FB3FF;'>Show me</a>")
                         .arg(caps.join(QStringLiteral("; ")));
        }

        if (manifest.version.empty()) {
            lines << QStringLiteral("<span style='color:#FF6B72;'>\u2717 Version is not set. Use a number like 1.0.0.</span>");
        } else {
            lines << QStringLiteral("<span style='color:#64E08A;'>\u2713 Version %1 is set.</span>")
                         .arg(qs(manifest.version).toHtmlEscaped());
        }
    } else {
        lines << QStringLiteral("<span style='color:#9A9AA5;'>Entry script, capabilities and version are checked once plugin.json is valid.</span>");
    }

    // Full directory check (also covers package limits and forbidden files).
    std::string hash;
    std::string dir_err;
    PluginManifest validated;
    if (!validate_plugin_directory(fs::path(ss(QDir::toNativeSeparators(dir))), validated, hash, dir_err)) {
        lines << QStringLiteral("<span style='color:#FF6B72;'>\u2717 The folder cannot be exported yet: %1</span> "
                                "<a href='help:exporting-plugin' style='color:#7FB3FF;'>Show me</a>")
                     .arg(friendlyPluginError(qs(dir_err)).toHtmlEscaped());
    } else {
        lines << QStringLiteral("<span style='color:#64E08A;'>\u2713 All checks passed. Press Export Plugin to create the .crumblt-plugin file.</span>");
    }

    plugin_ui_->checklist->setText(QStringLiteral("<div style='font-size:11px; line-height:150%;'>") +
                                   lines.join(QStringLiteral("<br>")) + QStringLiteral("</div>"));
    plugin_ui_->checklist->show();
}

void StudioWindow::actionCreatePlugin() {
    QDialog dlg(this);
    dlg.setWindowTitle(QStringLiteral("Create Plugin"));
    dlg.setMinimumWidth(460);
    auto* layout = new QVBoxLayout(&dlg);

    auto* intro = new QLabel(
        QStringLiteral("This makes a plugin folder with plugin.json and a small starter script. You can edit both in any editor, then press Validate and Export Plugin."),
        &dlg);
    intro->setWordWrap(true);
    layout->addWidget(intro);

    auto* form = new QFormLayout();
    auto* nameEdit = new QLineEdit(&dlg);
    nameEdit->setPlaceholderText(QStringLiteral("My First Plugin"));
    auto* idEdit = new QLineEdit(&dlg);
    idEdit->setPlaceholderText(QStringLiteral("my-first-plugin"));
    idEdit->setToolTip(QStringLiteral("Lowercase letters, numbers, '-' and '_' only"));
    auto* versionEdit = new QLineEdit(QStringLiteral("1.0.0"), &dlg);
    auto* descEdit = new QLineEdit(&dlg);
    descEdit->setPlaceholderText(QStringLiteral("What does this plugin do? (optional)"));
    auto* folderRow = new QHBoxLayout();
    const QString defaultBase = plugin_project_root_.empty()
        ? (QDir::currentPath() + QStringLiteral("/plugins"))
        : (qs(plugin_project_root_) + QStringLiteral("/plugins"));
    auto* folderEdit = new QLineEdit(QDir::toNativeSeparators(defaultBase), &dlg);
    auto* browseBtn = new QPushButton(QStringLiteral("Browse..."), &dlg);
    folderRow->addWidget(folderEdit, 1);
    folderRow->addWidget(browseBtn);
    connect(browseBtn, &QPushButton::clicked, &dlg, [&]() {
        const QString picked = QFileDialog::getExistingDirectory(&dlg, QStringLiteral("Choose Parent Folder"), folderEdit->text());
        if (!picked.isEmpty()) folderEdit->setText(QDir::toNativeSeparators(picked));
    });

    form->addRow(QStringLiteral("Display name"), nameEdit);
    form->addRow(QStringLiteral("Plugin id"), idEdit);
    form->addRow(QStringLiteral("Version"), versionEdit);
    form->addRow(QStringLiteral("Description"), descEdit);
    form->addRow(QStringLiteral("Parent folder"), folderRow);
    layout->addLayout(form);

    auto idManual = std::make_shared<bool>(false);
    connect(idEdit, &QLineEdit::textEdited, &dlg, [idManual]() { *idManual = true; });
    connect(nameEdit, &QLineEdit::textEdited, &dlg, [idEdit, idManual](const QString& text) {
        if (!*idManual) idEdit->setText(pluginIdFromName(text));
    });

    auto* capsTitle = new QLabel(QStringLiteral("What should this plugin be allowed to do? (You can change this later in plugin.json.)"), &dlg);
    capsTitle->setWordWrap(true);
    capsTitle->setStyleSheet(QStringLiteral("font-weight: 600; margin-top: 6px;"));
    layout->addWidget(capsTitle);

    std::vector<std::pair<std::string, QCheckBox*>> capBoxes;
    for (const auto& cap : crumblt::studio_plugins::plugin_capability_names()) {
        auto* cb = new QCheckBox(QStringLiteral("%1  (%2)").arg(pluginCapabilityLabel(cap), qs(cap)), &dlg);
        cb->setChecked(cap == "studio_ui");
        layout->addWidget(cb);
        capBoxes.emplace_back(cap, cb);
    }

    auto* warning = new QLabel(
        QStringLiteral("Only tick what your plugin really needs. A plugin can only do what these permissions allow, and it never ships inside your rooms or games."),
        &dlg);
    warning->setWordWrap(true);
    warning->setStyleSheet(QStringLiteral("color: #E0C36B; font-size: 11px;"));
    layout->addWidget(warning);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, &dlg);
    buttons->addButton(QStringLiteral("Create Plugin"), QDialogButtonBox::AcceptRole);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);

    QString createdDir;
    connect(buttons, &QDialogButtonBox::accepted, &dlg, [&]() {
        const QString name = nameEdit->text().trimmed();
        QString id = idEdit->text().trimmed().toLower();
        if (name.isEmpty()) {
            QMessageBox::warning(&dlg, QStringLiteral("Create Plugin"), QStringLiteral("Give the plugin a display name."));
            return;
        }
        if (id.isEmpty()) id = pluginIdFromName(name);
        static const QRegularExpression idRe(QStringLiteral("^[a-z0-9][a-z0-9_-]{0,63}$"));
        if (!idRe.match(id).hasMatch()) {
            QMessageBox::warning(&dlg, QStringLiteral("Create Plugin"),
                                 QStringLiteral("The plugin id must start with a letter or number and use only lowercase letters, numbers, '-' or '_' (max 64 characters)."));
            return;
        }
        const QString version = versionEdit->text().trimmed();
        static const QRegularExpression verRe(QStringLiteral("^[0-9]+\\.[0-9]+\\.[0-9]+(-[0-9A-Za-z.-]+)?(\\+[0-9A-Za-z.-]+)?$"));
        if (!verRe.match(version).hasMatch()) {
            QMessageBox::warning(&dlg, QStringLiteral("Create Plugin"),
                                 QStringLiteral("Version must look like 1.0.0 (three numbers separated by dots)."));
            return;
        }
        const QString parent = QDir::fromNativeSeparators(folderEdit->text().trimmed());
        if (parent.isEmpty()) {
            QMessageBox::warning(&dlg, QStringLiteral("Create Plugin"), QStringLiteral("Choose a parent folder for the plugin."));
            return;
        }
        const QString target = QDir(parent).filePath(id);
        if (QFileInfo::exists(target)) {
            QMessageBox::warning(&dlg, QStringLiteral("Create Plugin"),
                                 QStringLiteral("A folder named '%1' already exists here. Pick another name or parent folder so nothing is overwritten.").arg(id));
            return;
        }
        if (!QDir().mkpath(target)) {
            QMessageBox::warning(&dlg, QStringLiteral("Create Plugin"),
                                 QStringLiteral("Could not create the folder %1. Check that you can write there.").arg(QDir::toNativeSeparators(target)));
            return;
        }
        QStringList caps;
        bool wants_ui = false;
        for (const auto& [cap, cb] : capBoxes) {
            if (cb->isChecked()) {
                caps << qs(cap);
                if (cap == "studio_ui") wants_ui = true;
            }
        }
        QStringList capJson;
        for (const QString& c : caps) capJson << QStringLiteral("\"%1\"").arg(c);
        const QString manifest =
            QStringLiteral("{\n  \"id\": \"%1\",\n  \"name\": \"%2\",\n  \"version\": \"%3\",\n"
                           "  \"studio_api\": \"1\",\n  \"entry\": \"main.luau\",\n"
                           "  \"capabilities\": [%4],\n  \"description\": \"%5\",\n  \"author\": \"\"\n}\n")
                .arg(id, pluginJsonString(name), version, capJson.join(QStringLiteral(", ")),
                     pluginJsonString(descEdit->text().trimmed()));
        QString script = QStringLiteral("-- %1: a minimal Crumblt Studio plugin.\n")
                             .arg(name)
                         + QStringLiteral("-- Every studio.* call needs the matching permission in plugin.json.\n\n");
        if (wants_ui) {
            script += QStringLiteral(
                "local panel\n"
                "panel = studio.CreatePanel({\n"
                "    title = \"%1\",\n"
                "    dock = \"right\",\n"
                "    content = {\n"
                "        type = \"Column\",\n"
                "        id = \"root\",\n"
                "        children = {\n"
                "            { type = \"Label\", id = \"message\", text = \"Hello from %1!\" },\n"
                "            {\n"
                "                type = \"Button\",\n"
                "                id = \"hello_btn\",\n"
                "                text = \"Say hello\",\n"
                "                on_click = function(ev)\n"
                "                    panel:Update(\"message\", { text = \"Hello again!\" })\n"
                "                    studio.Log(\"%2: button pressed\")\n"
                "                end,\n"
                "            },\n"
                "        },\n"
                "    },\n"
                "})\n\n"
                "studio.Log(\"%1 ready\")\n")
                      .arg(name, id);
        } else {
            script += QStringLiteral(
                "studio.Log(\"%1 loaded\")\n"
                "-- Add studio.CreatePanel(...) after ticking studio_ui in plugin.json.\n")
                      .arg(name);
        }
        if (!writeTextFile(target + QStringLiteral("/plugin.json"), ss(manifest)) ||
            !writeTextFile(target + QStringLiteral("/main.luau"), ss(script))) {
            QMessageBox::warning(&dlg, QStringLiteral("Create Plugin"),
                                 QStringLiteral("The folder was created, but writing the starter files failed. Check that the folder is writable."));
            return;
        }
        createdDir = target;
        dlg.accept();
    });

    if (dlg.exec() != QDialog::Accepted || createdDir.isEmpty()) return;
    plugin_ui_->draft_dir = createdDir;
    plugin_ui_->checklist_sig.clear();
    refreshPluginUi();
    refreshPluginChecklist();
    setStatus("Plugin scaffold created: " + createdDir.toStdString());
    console.info("Plugin scaffold created: " + ss(QDir::toNativeSeparators(createdDir)));
}

void StudioWindow::actionValidatePlugin() {
    if (!plugin_ui_) return;
    QString dir = plugin_ui_->draft_dir;
    if (dir.isEmpty() || !QFileInfo(dir).isDir()) {
        dir = QFileDialog::getExistingDirectory(this, QStringLiteral("Choose Plugin Folder to Validate"));
        if (dir.isEmpty()) return;
        plugin_ui_->draft_dir = dir;
        plugin_ui_->checklist_sig.clear();
        refreshPluginChecklist();
    }
    using crumblt::studio_plugins::PluginManifest;
    PluginManifest manifest;
    std::string hash;
    std::string err;
    if (!crumblt::studio_plugins::validate_plugin_directory(fs::path(ss(QDir::toNativeSeparators(dir))), manifest, hash, err)) {
        QMessageBox box(this);
        box.setIcon(QMessageBox::Warning);
        box.setWindowTitle(QStringLiteral("Validate Plugin"));
        box.setText(QStringLiteral("This plugin is not ready yet."));
        QString detail = friendlyPluginError(qs(err));
        if (show_developer_details_) detail += QStringLiteral("\nDetails: ") + qs(err);
        box.setInformativeText(detail + QStringLiteral("\n\nFix the checklist in the Plugins panel, or open the Help page for a walkthrough."));
        QPushButton* helpBtn = box.addButton(QStringLiteral("Show me"), QMessageBox::HelpRole);
        box.addButton(QMessageBox::Ok);
        box.exec();
        if (box.clickedButton() == helpBtn) openHelp(QStringLiteral("creating-plugin"));
        refreshPluginChecklist();
        return;
    }
    QStringList caps;
    for (const auto& cap : manifest.capabilities) caps << pluginCapabilityLabel(cap);
    const QString capText = caps.isEmpty() ? QStringLiteral("none") : caps.join(QStringLiteral(", "));
    QMessageBox::information(
        this, QStringLiteral("Validate Plugin"),
        QStringLiteral("Looks good! '%1' v%2 is ready to export.\n\nPermissions: %3\nFolder: %4")
            .arg(qs(manifest.name), qs(manifest.version), capText, QDir::toNativeSeparators(dir)));
    refreshPluginChecklist();
    setStatus("Plugin validated: " + manifest.id);
}

void StudioWindow::actionExportPlugin() {
    if (!plugin_ui_ || !plugins_) return;
    QString dir = plugin_ui_->draft_dir;
    if (dir.isEmpty() || !QFileInfo(dir).isDir()) {
        dir = QFileDialog::getExistingDirectory(this, QStringLiteral("Choose Plugin Folder to Export"));
        if (dir.isEmpty()) return;
        plugin_ui_->draft_dir = dir;
        plugin_ui_->checklist_sig.clear();
        refreshPluginChecklist();
    }
    using crumblt::studio_plugins::PluginManifest;
    PluginManifest manifest;
    std::string hash;
    std::string err;
    if (!crumblt::studio_plugins::validate_plugin_directory(fs::path(ss(QDir::toNativeSeparators(dir))), manifest, hash, err)) {
        QMessageBox box(this);
        box.setIcon(QMessageBox::Warning);
        box.setWindowTitle(QStringLiteral("Export Plugin"));
        box.setText(QStringLiteral("This plugin cannot be exported yet."));
        QString detail = friendlyPluginError(qs(err));
        if (show_developer_details_) detail += QStringLiteral("\nDetails: ") + qs(err);
        box.setInformativeText(detail + QStringLiteral("\n\nFix the checklist in the Plugins panel, then try again."));
        QPushButton* helpBtn = box.addButton(QStringLiteral("Show me"), QMessageBox::HelpRole);
        box.addButton(QMessageBox::Ok);
        box.exec();
        if (box.clickedButton() == helpBtn) openHelp(QStringLiteral("exporting-plugin"));
        refreshPluginChecklist();
        return;
    }
    const QString cleanDir = QDir::cleanPath(QDir::fromNativeSeparators(dir));
    QString suggested = cleanDir + QStringLiteral(".crumblt-plugin");
    const QString out = QFileDialog::getSaveFileName(
        this, QStringLiteral("Export Plugin"), suggested,
        QStringLiteral("Crumblt Plugin (*.crumblt-plugin)"));
    if (out.isEmpty()) return;
    QString outPath = out;
    if (!outPath.endsWith(QStringLiteral(".crumblt-plugin"), Qt::CaseInsensitive))
        outPath += QStringLiteral(".crumblt-plugin");
    if (!plugins_->package_plugin(fs::path(ss(QDir::toNativeSeparators(cleanDir))),
                                  fs::path(ss(QDir::toNativeSeparators(outPath))), err)) {
        QMessageBox box(this);
        box.setIcon(QMessageBox::Warning);
        box.setWindowTitle(QStringLiteral("Export Plugin"));
        box.setText(QStringLiteral("The plugin file could not be written."));
        QString detail = friendlyPluginError(qs(err));
        if (show_developer_details_) detail += QStringLiteral("\nDetails: ") + qs(err);
        box.setInformativeText(detail);
        QPushButton* helpBtn = box.addButton(QStringLiteral("Show me"), QMessageBox::HelpRole);
        box.addButton(QMessageBox::Ok);
        box.exec();
        if (box.clickedButton() == helpBtn) openHelp(QStringLiteral("exporting-plugin"));
        return;
    }

    console.info("Plugin package written: " + ss(outPath));
    setStatus("Plugin exported: " + outPath.toStdString());

    // Non-modal success screen: the editor stays usable.
    auto* done = new QDialog(this);
    done->setAttribute(Qt::WA_DeleteOnClose, true);
    done->setWindowTitle(QStringLiteral("Plugin exported"));
    done->setMinimumWidth(440);
    auto* lay = new QVBoxLayout(done);
    auto* title = new QLabel(QStringLiteral("<b>Your plugin is ready!</b>"), done);
    lay->addWidget(title);
    auto* pathLabel = new QLabel(
        QStringLiteral("Exported package:\n%1\n\nYou can share this .crumblt-plugin file, or install it in another copy of Crumblt Studio.")
            .arg(QDir::toNativeSeparators(outPath)), done);
    pathLabel->setWordWrap(true);
    pathLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    lay->addWidget(pathLabel);
    QStringList capLabels;
    for (const auto& cap : manifest.capabilities) capLabels << pluginCapabilityLabel(cap);
    auto* capsLbl = new QLabel(
        QStringLiteral("Permissions requested: %1").arg(
            capLabels.isEmpty() ? QStringLiteral("none") : capLabels.join(QStringLiteral(", "))), done);
    capsLbl->setWordWrap(true);
    capsLbl->setStyleSheet(QStringLiteral("color: #9A9AA5; font-size: 11px;"));
    lay->addWidget(capsLbl);
    auto* row = new QHBoxLayout();
    auto* installHelpBtn = new QPushButton(QStringLiteral("Where do I install this?"), done);
    auto* openFolderBtn = new QPushButton(QStringLiteral("Open Folder"), done);
    auto* closeBtn = new QPushButton(QStringLiteral("Close"), done);
    closeBtn->setDefault(true);
    row->addWidget(installHelpBtn);
    row->addWidget(openFolderBtn);
    row->addStretch(1);
    row->addWidget(closeBtn);
    lay->addLayout(row);
    connect(installHelpBtn, &QPushButton::clicked, this, [this]() { openHelp(QStringLiteral("installing-plugins")); });
    connect(openFolderBtn, &QPushButton::clicked, this, [outPath]() {
        QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(outPath).absolutePath()));
    });
    connect(closeBtn, &QPushButton::clicked, done, &QDialog::accept);
    done->show();
    done->raise();
}

void StudioWindow::showPluginsPanel() {
    if (plugin_ui_ && plugin_ui_->dock) {
        plugin_ui_->dock->show();
        plugin_ui_->dock->raise();
    }
}

void StudioWindow::actionInstallPlugin() {
    bool project_scope = false;
    if (!plugin_project_root_.empty()) {
        QMessageBox ask(this);
        ask.setWindowTitle(QStringLiteral("Install Plugin"));
        ask.setText(QStringLiteral("Where should this plugin be installed?"));
        QPushButton* userBtn = ask.addButton(QStringLiteral("User"), QMessageBox::AcceptRole);
        QPushButton* projBtn = ask.addButton(QStringLiteral("This Project"), QMessageBox::AcceptRole);
        ask.addButton(QMessageBox::Cancel);
        ask.exec();
        if (ask.clickedButton() == userBtn) project_scope = false;
        else if (ask.clickedButton() == projBtn) project_scope = true;
        else return;
    }
    installPluginFromDialog(project_scope);
}
