#include "studio_qt_window.hpp"

#include <QAction>
#include <QActionGroup>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QCloseEvent>
#include <QColorDialog>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QDockWidget>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontDatabase>
#include <QFontMetricsF>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QKeyEvent>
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
#include <QScrollBar>
#include <QSettings>
#include <QShortcut>
#include <QSignalBlocker>
#include <QSizePolicy>
#include <QSpinBox>
#include <QStatusBar>
#include <QStyle>
#include <QTabBar>
#include <QTextEdit>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QVariant>
#include <QWidget>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

#include "crumblt/core/aa_gl.hpp"
#include "crumblt/core/assets.hpp"
#include "crumblt/core/ecs/snapshot.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/render_quality.hpp"

namespace {

const char* const kServices[5] = {
    "Workspace", "Lighting", "ServerScriptStorage", "ServerStorage", "ReplicatedStorage"
};

QString qs(const std::string& s) { return QString::fromStdString(s); }
std::string ss(const QString& s) { return s.toStdString(); }

QString postFxDisplayName(const std::string& kind) {
    if (kind == "colorgrade") return QStringLiteral("Color Grade");
    if (kind == "vignette") return QStringLiteral("Vignette");
    if (kind == "grayscale") return QStringLiteral("Grayscale");
    if (kind == "invert") return QStringLiteral("Invert");
    if (kind == "fog") return QStringLiteral("Fog");
    return qs(kind);
}

QString accentColorForLevel(int level) {
    switch (level) {
        case 1: return QStringLiteral("#F2F2F4"); // output
        case 2: return QStringLiteral("#F0B54A"); // warn
        case 3: return QStringLiteral("#FF6B72"); // error
        default: return QStringLiteral("#9A9AA5"); // info
    }
}

// Cheap topology fingerprint for Play snapshots: rebuild the Hierarchy and
// Inspector only when entities are added/removed, renamed, re-parented,
// moved between services or change component shape. Transform-only updates
// (every tick) must not rebuild widgets.
size_t playTopologySignature(const crumblt::Registry& reg) {
    size_t h = 1469598103934665603ull;
    auto mix = [&h](size_t v) {
        h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    };
    for (auto e : reg.view<const crumblt::ecs::Name>()) {
        const auto& n = reg.get<const crumblt::ecs::Name>(e);
        mix(static_cast<size_t>(static_cast<uint32_t>(e)));
        for (unsigned char c : n.value) mix(c);
        const auto* pl = reg.try_get<const crumblt::ecs::Placement>(e);
        mix(pl ? static_cast<size_t>(pl->parent_id) * 2u + (pl->has_parent ? 1u : 0u) : 0u);
        for (unsigned char c : (pl ? pl->service : std::string())) mix(c);
        mix(reg.try_get<const crumblt::ecs::Script>(e) ? 11u : 0u);
        mix(reg.try_get<const crumblt::ecs::Transform>(e) ? 13u : 0u);
    }
    for (auto e : reg.view<const crumblt::ecs::Transform>()) {
        if (reg.try_get<const crumblt::ecs::Name>(e)) continue;
        mix(static_cast<size_t>(static_cast<uint32_t>(e)) ^ 0x5bd1e995u);
        const auto* pl = reg.try_get<const crumblt::ecs::Placement>(e);
        for (unsigned char c : (pl ? pl->service : std::string("Workspace"))) mix(c);
    }
    return h;
}

// Primary dialog buttons are created by QDialogButtonBox (which polishes them
// before we can rename them), so re-polish after tagging them for the accent style.
static void applyAccentButton(QPushButton* button) {
    if (!button) return;
    button->setObjectName(QStringLiteral("accentButton"));
    if (QStyle* st = button->style()) {
        st->unpolish(button);
        st->polish(button);
    }
    button->update();
}

} // namespace

// ---------------------------------------------------------------------------
// AssetListWidget
// ---------------------------------------------------------------------------
QMimeData* AssetListWidget::mimeData(const QList<QListWidgetItem*>& items) const {
    auto* md = new QMimeData();
    if (!items.isEmpty()) {
        const QString path = items.first()->data(Qt::UserRole).toString();
        md->setData(QStringLiteral("application/x-crumblt-asset"),
                    (asset_kind_ + QLatin1Char('\n') + path).toUtf8());
        md->setText(path);
    }
    return md;
}

// ---------------------------------------------------------------------------
// StudioWindow construction
// ---------------------------------------------------------------------------
StudioWindow::StudioWindow(int durationSeconds, int maxFrames)
    : console(registry, assets, selected_entity, session, camera, viewport_rect,
              project, gizmo, hovered_entity) {
    duration_seconds_ = durationSeconds;
    max_frames_ = maxFrames;

    // Default world snapshot (same starting scene as the legacy editor).
    {
        crumblt::WorldSnapshot default_snapshot = crumblt::WorldSnapshot::create_default();
        default_snapshot.apply_to(registry);
    }

    setObjectName(QStringLiteral("studioWindow"));
    setWindowTitle(QStringLiteral("Crumblt Studio"));
    setMinimumSize(1024, 640);
    resize(1480, 920);
    setDockOptions(QMainWindow::AnimatedDocks | QMainWindow::AllowNestedDocks | QMainWindow::AllowTabbedDocks);

    buildStyle();
    buildActions();
    setCentralWidget(buildViewportPanel());
    buildDocks();
    buildMenus();
    buildToolbar();
    buildStatusBar();

    restoreRememberedAccount();
    refreshAssets();
    refreshHierarchy();
    refreshInspector();
    refreshScriptEditor();
    syncActionStates();
    syncConsole();
    updateWindowTitle();

    QSettings settings(QStringLiteral("Crumblt"), QStringLiteral("StudioQt"));
    const QByteArray geo = settings.value(QStringLiteral("geometry")).toByteArray();
    if (!geo.isEmpty()) restoreGeometry(geo);
    const QByteArray state = settings.value(QStringLiteral("windowState")).toByteArray();
    if (!state.isEmpty()) restoreState(state);

    // 60 Hz edit/play controller.
    clock_.start();
    last_tick_ns_ = clock_.nsecsElapsed();
    timer_ = new QTimer(this);
    timer_->setTimerType(Qt::PreciseTimer);
    connect(timer_, &QTimer::timeout, this, &StudioWindow::tick);
    timer_->start(16);

    QTimer::singleShot(0, this, [this]() {
        if (viewport_) viewport_->setFocus();
    });

    // Automation hook: open a specific dialog on launch for UI testing
    // (CRUMBLT_QT_ACTION=publish|login|open|saveas|import|about|controls).
    const QByteArray dbg_action = qgetenv("CRUMBLT_QT_ACTION");
    if (!dbg_action.isEmpty()) {
        const QString act = QString::fromLocal8Bit(dbg_action);
        QTimer::singleShot(600, this, [this, act]() {
            if (act == QLatin1String("publish")) actionPublish();
            else if (act == QLatin1String("login")) actionLogin();
            else if (act == QLatin1String("open")) actionOpenProject();
            else if (act == QLatin1String("saveas")) actionSaveProjectAs();
            else if (act == QLatin1String("import")) actionImportAsset();
            else if (act == QLatin1String("about")) actionAbout();
            else if (act == QLatin1String("controls")) actionControls();
        });
    }
}

StudioWindow::~StudioWindow() {
    if (session.is_playing.load() || session.client_host || session.server_thread.joinable()) {
        crumblt::studio_play::stop_play_mode(session, &registry);
    }
}

// ---------------------------------------------------------------------------
// Theme (mirrors the website V1 tokens: near-black, thin seams, red accent)
// ---------------------------------------------------------------------------
void StudioWindow::buildStyle() {
    QPalette pal;
    pal.setColor(QPalette::Window, QColor(12, 12, 14));
    pal.setColor(QPalette::WindowText, QColor(242, 242, 244));
    pal.setColor(QPalette::Base, QColor(12, 12, 14));
    pal.setColor(QPalette::AlternateBase, QColor(20, 20, 22));
    pal.setColor(QPalette::Text, QColor(242, 242, 244));
    pal.setColor(QPalette::Button, QColor(38, 38, 43));
    pal.setColor(QPalette::ButtonText, QColor(242, 242, 244));
    pal.setColor(QPalette::BrightText, QColor(255, 255, 255));
    pal.setColor(QPalette::Highlight, QColor(230, 57, 70));
    pal.setColor(QPalette::HighlightedText, QColor(242, 242, 244));
    pal.setColor(QPalette::ToolTipBase, QColor(30, 30, 34));
    pal.setColor(QPalette::ToolTipText, QColor(242, 242, 244));
    pal.setColor(QPalette::PlaceholderText, QColor(138, 138, 148));
    pal.setColor(QPalette::Mid, QColor(51, 51, 58));
    pal.setColor(QPalette::Dark, QColor(12, 12, 14));
    pal.setColor(QPalette::Light, QColor(46, 46, 52));
    pal.setColor(QPalette::Disabled, QPalette::Text, QColor(138, 138, 148));
    pal.setColor(QPalette::Disabled, QPalette::ButtonText, QColor(138, 138, 148));
    pal.setColor(QPalette::Disabled, QPalette::WindowText, QColor(138, 138, 148));
    qApp->setPalette(pal);

    const char* qss = R"QSS(
* { outline: none; }
QMainWindow, QDialog { background: #0C0C0E; }
QWidget#panel, QWidget#inspectorBody { background: #141416; }
QWidget#viewportBar { background: #0C0C0E; border-bottom: 1px solid #33333A; }
QLabel { color: #B9B9C2; background: transparent; }
QLabel#viewportTitle { color: #8A8A94; font-weight: 600; font-size: 10px; letter-spacing: 1px; }
QLabel#playBadge { color: #0C0C0E; background: #3DDC84; font-weight: 700; font-size: 10px; padding: 3px 8px; border-radius: 2px; }
QLabel#cameraReadout { color: #8A8A94; font-family: "Cascadia Mono", "Consolas", monospace; font-size: 11px; border-left: 1px solid #33333A; padding-left: 10px; margin-left: 2px; }
QWidget#viewportBar QLabel#cardHint { padding-right: 10px; }
QLabel#cardTitle { color: #F2F2F4; font-weight: 600; font-size: 12px; }
QLabel#cardHint { color: #8A8A94; font-size: 11px; }
QLabel#sectionTitle { color: #8A8A94; font-weight: 700; font-size: 10px; letter-spacing: 1px; padding-top: 4px; }
QLabel#entityMeta { color: #8A8A94; font-size: 11px; }
QLabel#entityTitle { color: #F2F2F4; font-weight: 700; font-size: 15px; }
QLabel#warningText { color: #F0B54A; }
QLabel#feedbackOk { color: #64E08A; }
QLabel#feedbackBad { color: #FF6B72; }
QLabel#placeholderTitle { color: #B9B9C2; font-weight: 600; font-size: 13px; }

QMenuBar { background: #0C0C0E; color: #B9B9C2; border-bottom: 1px solid #33333A; padding: 1px 4px; }
QMenuBar::item { background: transparent; padding: 5px 10px; border-radius: 2px; }
QMenuBar::item:selected { background: #1E1E22; color: #F2F2F4; }
QMenu { background: #141416; color: #F2F2F4; border: 1px solid #33333A; padding: 4px; }
QMenu::item { padding: 5px 28px 5px 12px; border-radius: 2px; }
QMenu::item:selected { background: #2E2E34; }
QMenu::item:disabled { color: #8A8A94; }
QMenu::separator { height: 1px; background: #33333A; margin: 4px 6px; }
QMenu::indicator { width: 14px; height: 14px; }

QToolBar { background: #0C0C0E; border: none; border-bottom: 1px solid #33333A; padding: 5px 8px; spacing: 3px; }
QToolBar::separator { background: #33333A; width: 1px; margin: 4px 8px; }
QToolBar QToolButton { background: transparent; color: #B9B9C2; border: 1px solid transparent; border-radius: 2px; padding: 5px 9px; font-weight: 500; }
QToolBar QToolButton:hover { background: #1E1E22; color: #F2F2F4; }
QToolBar QToolButton:pressed { background: #26262B; }
QToolBar QToolButton:checked { background: #2C1619; color: #F2F2F4; border: 1px solid #E63946; }
QToolBar QToolButton:disabled { color: #5C5C66; }
QToolBar QToolButton#playButton { background: #E63946; color: #FFFFFF; border: 1px solid #E63946; font-weight: 700; padding: 5px 16px; }
QToolBar QToolButton#playButton:hover { background: #C1121F; border-color: #C1121F; }
QToolBar QToolButton#playButton:pressed { background: #9E0D18; }
QLabel#toolbarAccount { color: #8A8A94; padding: 0 8px; }

QDockWidget { color: #B9B9C2; font-weight: 600; font-size: 11px; titlebar-close-icon: none; titlebar-normal-icon: none; }
QDockWidget::title { background: #0C0C0E; color: #B9B9C2; text-align: left; padding: 7px 10px; border-bottom: 1px solid #33333A; }
QDockWidget::close-button, QDockWidget::float-button { background: transparent; border: none; icon-size: 12px; }
QMainWindow::separator { background: #0C0C0E; width: 4px; height: 4px; }
QMainWindow::separator:hover { background: #E63946; }
QMainWindow::tabifiedDockWidgets QTabBar { background: #0C0C0E; }

QTabBar::tab { background: #0C0C0E; color: #8A8A94; padding: 6px 16px; border: 1px solid #33333A; border-bottom: none; border-top-left-radius: 2px; border-top-right-radius: 2px; margin-right: 2px; font-weight: 600; font-size: 11px; }
QTabBar::tab:selected { background: #141416; color: #F2F2F4; }

QLineEdit, QPlainTextEdit, QTextEdit, QSpinBox, QDoubleSpinBox, QComboBox {
    background: #0C0C0E; color: #F2F2F4; border: 1px solid #33333A; border-radius: 2px;
    padding: 4px 6px; selection-background-color: #C1121F; selection-color: #F2F2F4;
}
QLineEdit:focus, QPlainTextEdit:focus, QTextEdit:focus, QSpinBox:focus, QDoubleSpinBox:focus, QComboBox:focus { border: 1px solid #E63946; }
QLineEdit:disabled, QPlainTextEdit:disabled, QTextEdit:disabled, QSpinBox:disabled, QDoubleSpinBox:disabled, QComboBox:disabled { color: #8A8A94; background: #141416; }
QComboBox::drop-down { border: none; width: 20px; }
QComboBox QAbstractItemView { background: #141416; color: #F2F2F4; border: 1px solid #33333A; selection-background-color: #2E2E34; selection-color: #F2F2F4; outline: none; }
QSpinBox::up-button, QSpinBox::down-button, QDoubleSpinBox::up-button, QDoubleSpinBox::down-button { background: #1E1E22; border: none; width: 16px; }
QSpinBox::up-button:hover, QSpinBox::down-button:hover, QDoubleSpinBox::up-button:hover, QDoubleSpinBox::down-button:hover { background: #2E2E34; }

QPushButton { background: #26262B; color: #F2F2F4; border: 1px solid #33333A; border-radius: 2px; padding: 5px 12px; font-weight: 500; }
QPushButton:hover { background: #2E2E34; }
QPushButton:pressed { background: #33333A; }
QPushButton:disabled { color: #5C5C66; background: #1E1E22; }
QPushButton#accentButton { background: #E63946; border: 1px solid #E63946; color: #FFFFFF; font-weight: 700; }
QPushButton#accentButton:hover { background: #C1121F; border-color: #C1121F; }
QPushButton#accentButton:pressed { background: #9E0D18; }
QPushButton#panelButton { background: #1E1E22; padding: 4px 9px; }
QPushButton#panelButton:hover { background: #2E2E34; }
QPushButton#panelButton:checked { background: #2C1619; border-color: #E63946; color: #F2F2F4; }

QCheckBox { color: #B9B9C2; spacing: 6px; }
QCheckBox::indicator { width: 14px; height: 14px; background: #0C0C0E; border: 1px solid #3A3A42; border-radius: 2px; }
QCheckBox::indicator:hover { border-color: #5C5C66; }
QCheckBox::indicator:checked { background: #E63946; border-color: #E63946; }
QCheckBox::indicator:disabled { background: #141416; border-color: #2A2A30; }

QTreeWidget, QListWidget { background: #141416; color: #B9B9C2; border: none; alternate-background-color: #17171A; }
QTreeWidget::item, QListWidget::item { padding: 4px 4px; border-radius: 2px; }
QTreeWidget::item:hover, QListWidget::item:hover { background: #1E1E22; color: #F2F2F4; }
QTreeWidget::item:selected, QListWidget::item:selected { background: #2E1A1D; color: #F2F2F4; }
QTreeWidget::item:selected:active, QListWidget::item:selected:active { background: #3A1C20; }
QTreeWidget::item:selected:!active, QListWidget::item:selected:!active { background: #2E1A1D; }
QListWidget::item:disabled { color: #5C5C66; }

QFrame#card { background: #1E1E22; border: 1px solid #33333A; border-radius: 2px; }
QFrame#divider { background: #33333A; border: none; max-height: 1px; min-height: 1px; }
QScrollArea { border: none; background: #141416; }

QScrollBar:vertical { background: transparent; width: 10px; margin: 0; }
QScrollBar::handle:vertical { background: #2E2E34; min-height: 28px; border-radius: 2px; margin: 2px; }
QScrollBar::handle:vertical:hover { background: #3E3E46; }
QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0; }
QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical { background: transparent; }
QScrollBar:horizontal { background: transparent; height: 10px; margin: 0; }
QScrollBar::handle:horizontal { background: #2E2E34; min-width: 28px; border-radius: 2px; margin: 2px; }
QScrollBar::handle:horizontal:hover { background: #3E3E46; }
QScrollBar::add-line:horizontal, QScrollBar::sub-line:horizontal { width: 0; }
QScrollBar::add-page:horizontal, QScrollBar::sub-page:horizontal { background: transparent; }

QStatusBar { background: #0C0C0E; border-top: 1px solid #33333A; color: #8A8A94; min-height: 24px; }
QStatusBar::item { border: none; }
QStatusBar QLabel { color: #8A8A94; font-size: 11px; padding: 0 10px; border-left: 1px solid #26262B; }
QStatusBar QLabel#statusPlay { font-weight: 700; letter-spacing: 1px; color: #8A8A94; }
QStatusBar QLabel#statusPlay[playing="true"] { color: #3DDC84; }
QStatusBar QLabel#statusProject { color: #F2F2F4; font-weight: 600; border-left: none; padding-left: 8px; }

QToolTip { background: #1E1E22; color: #F2F2F4; border: 1px solid #33333A; padding: 4px 6px; }
QMessageBox, QInputDialog { background: #141416; }
)QSS";
    qApp->setStyleSheet(QString::fromLatin1(qss));

    QFont uiFont(QStringLiteral("Segoe UI"), 9);
    qApp->setFont(uiFont);
}

// ---------------------------------------------------------------------------
// Actions
// ---------------------------------------------------------------------------
void StudioWindow::buildActions() {
    auto make = [this](const QString& text, const QKeySequence& shortcut = QKeySequence()) {
        auto* a = new QAction(text, this);
        if (!shortcut.isEmpty()) a->setShortcut(shortcut);
        return a;
    };

    // File
    // Store the non-header actions as dynamic properties on this window so the
    // menus/toolbar can share them without adding dozens of members.
    auto* aNew = make(QStringLiteral("New Project"), QKeySequence(QStringLiteral("Ctrl+N")));
    auto* aOpen = make(QStringLiteral("Open Project..."), QKeySequence(QStringLiteral("Ctrl+O")));
    auto* aSave = make(QStringLiteral("Save Project"), QKeySequence(QStringLiteral("Ctrl+S")));
    auto* aSaveAs = make(QStringLiteral("Save Project As..."), QKeySequence(QStringLiteral("Ctrl+Shift+S")));
    auto* aImport = make(QStringLiteral("Import Asset..."), QKeySequence(QStringLiteral("Ctrl+I")));
    auto* aPublish = make(QStringLiteral("Publish Room..."));
    auto* aQuit = make(QStringLiteral("Exit"), QKeySequence(QStringLiteral("Ctrl+Q")));
    aQuit->setMenuRole(QAction::QuitRole);

    connect(aNew, &QAction::triggered, this, &StudioWindow::actionNewProject);
    connect(aOpen, &QAction::triggered, this, &StudioWindow::actionOpenProject);
    connect(aSave, &QAction::triggered, this, &StudioWindow::actionSaveProject);
    connect(aSaveAs, &QAction::triggered, this, &StudioWindow::actionSaveProjectAs);
    connect(aImport, &QAction::triggered, this, &StudioWindow::actionImportAsset);
    connect(aPublish, &QAction::triggered, this, &StudioWindow::actionPublish);
    connect(aQuit, &QAction::triggered, this, &StudioWindow::actionQuit);

    act_login_ = make(QStringLiteral("Log In..."));
    act_logout_ = make(QStringLiteral("Log Out"));
    act_account_label_ = make(QStringLiteral("Not signed in"));
    act_account_label_->setEnabled(false);
    connect(act_login_, &QAction::triggered, this, &StudioWindow::actionLogin);
    connect(act_logout_, &QAction::triggered, this, &StudioWindow::actionLogout);

    // Edit / view / gizmo
    act_console_ = make(QStringLiteral("Developer Console"), QKeySequence(Qt::Key_F12));
    act_console_->setCheckable(true);
    connect(act_console_, &QAction::triggered, this, [this](bool on) {
        console.open = on;
        if (console_dock_) {
            console_dock_->setVisible(on);
            if (on) {
                console_dock_->raise();
                if (console_input_) console_input_->setFocus();
            }
        }
    });

    act_gizmo_move_ = make(QStringLiteral("Move  [1]"));
    act_gizmo_rotate_ = make(QStringLiteral("Rotate  [2]"));
    act_gizmo_scale_ = make(QStringLiteral("Scale  [3]"));
    act_gizmo_move_->setCheckable(true);
    act_gizmo_rotate_->setCheckable(true);
    act_gizmo_scale_->setCheckable(true);
    connect(act_gizmo_move_, &QAction::triggered, this, [this]() { gizmo.operation = ImGuizmo::TRANSLATE; syncActionStates(); if (viewport_) viewport_->update(); });
    connect(act_gizmo_rotate_, &QAction::triggered, this, [this]() { gizmo.operation = ImGuizmo::ROTATE; syncActionStates(); if (viewport_) viewport_->update(); });
    connect(act_gizmo_scale_, &QAction::triggered, this, [this]() { gizmo.operation = ImGuizmo::SCALE; syncActionStates(); if (viewport_) viewport_->update(); });

    act_gizmo_local_ = make(QStringLiteral("Local"));
    act_gizmo_local_->setToolTip(QStringLiteral("Toggle gizmo orientation: Local / World"));
    connect(act_gizmo_local_, &QAction::triggered, this, [this]() {
        gizmo.mode = (gizmo.mode == ImGuizmo::LOCAL) ? ImGuizmo::WORLD : ImGuizmo::LOCAL;
        syncActionStates();
        if (viewport_) viewport_->update();
    });
    act_gizmo_snap_ = make(QStringLiteral("Snap"));
    act_gizmo_snap_->setCheckable(true);
    connect(act_gizmo_snap_, &QAction::triggered, this, [this](bool on) { gizmo.snap = on; });
    act_gizmo_show_ = make(QStringLiteral("Show Gizmo"));
    act_gizmo_show_->setCheckable(true);
    connect(act_gizmo_show_, &QAction::triggered, this, [this](bool on) { gizmo.enabled = on; if (viewport_) viewport_->update(); });

    auto* aFocus = make(QStringLiteral("Focus Selection"), QKeySequence(Qt::Key_F));
    connect(aFocus, &QAction::triggered, this, [this]() { if (viewport_) viewport_->focusSelection(); });

    // Play
    act_play_ = make(QStringLiteral("Play"), QKeySequence(Qt::Key_F5));
    act_play_->setToolTip(QStringLiteral("Start / stop Play Mode (F5)"));
    connect(act_play_, &QAction::triggered, this, [this]() {
        if (session.is_playing.load()) stopPlay(); else startPlay();
    });
    act_reload_scripts_ = make(QStringLiteral("Reload Scripts"));
    connect(act_reload_scripts_, &QAction::triggered, this, [this]() {
        if (session.is_playing.load()) {
            crumblt::studio_play::queue_play_script_reload(session, registry);
            console.info("Queued Play Mode script reload.");
        }
    });

    // Quality tiers + AA
    auto* tierGroup = new QActionGroup(this);
    tierGroup->setExclusive(true);
    act_tier_primitive_ = make(QStringLiteral("Primitive"));
    act_tier_standard_ = make(QStringLiteral("Standard"));
    act_tier_rt_ = make(QStringLiteral("Ray Traced"));
    for (QAction* a : {act_tier_primitive_, act_tier_standard_, act_tier_rt_}) { a->setCheckable(true); tierGroup->addAction(a); }
    connect(act_tier_primitive_, &QAction::triggered, this, [this]() { crumblt::studio_render::set_quality_tier(crumblt::render::QualityTier::Primitive); syncActionStates(); if (viewport_) viewport_->update(); });
    connect(act_tier_standard_, &QAction::triggered, this, [this]() { crumblt::studio_render::set_quality_tier(crumblt::render::QualityTier::Standard); syncActionStates(); if (viewport_) viewport_->update(); });
    connect(act_tier_rt_, &QAction::triggered, this, [this]() { crumblt::studio_render::set_quality_tier(crumblt::render::QualityTier::RayTraced); syncActionStates(); if (viewport_) viewport_->update(); });

    auto* aaGroup = new QActionGroup(this);
    aaGroup->setExclusive(true);
    act_aa_off_ = make(QStringLiteral("Off"));
    act_aa_fxaa_ = make(QStringLiteral("FXAA"));
    act_aa_dynamic_ = make(QStringLiteral("Dynamic"));
    for (QAction* a : {act_aa_off_, act_aa_fxaa_, act_aa_dynamic_}) { a->setCheckable(true); aaGroup->addAction(a); }
    connect(act_aa_off_, &QAction::triggered, this, [this]() { crumblt::render::set_aa_mode(crumblt::render::AntiAliasingMode::Off); syncActionStates(); });
    connect(act_aa_fxaa_, &QAction::triggered, this, [this]() { crumblt::render::set_aa_mode(crumblt::render::AntiAliasingMode::FXAA); syncActionStates(); });
    connect(act_aa_dynamic_, &QAction::triggered, this, [this]() { crumblt::render::set_aa_mode(crumblt::render::AntiAliasingMode::Dynamic); syncActionStates(); });

    // Script actions
    act_script_save_ = make(QStringLiteral("Save to Module"));
    act_script_validate_ = make(QStringLiteral("Validate"));
    act_script_reload_ = make(QStringLiteral("Reload from Module"));
    connect(act_script_save_, &QAction::triggered, this, [this]() { applyScriptAction(QStringLiteral("save")); });
    connect(act_script_validate_, &QAction::triggered, this, [this]() { applyScriptAction(QStringLiteral("validate")); });
    connect(act_script_reload_, &QAction::triggered, this, [this]() { applyScriptAction(QStringLiteral("reload")); });

    act_auto_save_ = make(QStringLiteral("Autosave every minute"));
    act_auto_save_->setCheckable(true);
    connect(act_auto_save_, &QAction::triggered, this, [this](bool on) { console.autosave_enabled = on; });

    // Help
    auto* aControls = make(QStringLiteral("Controls"));
    auto* aAbout = make(QStringLiteral("About Crumblt Studio"));
    connect(aControls, &QAction::triggered, this, &StudioWindow::actionControls);
    connect(aAbout, &QAction::triggered, this, &StudioWindow::actionAbout);

    // Keep named actions reachable from the menus/toolbar via objectName and
    // dynamic properties (avoids bloating the header with every file action).
    setProperty("actNew", QVariant::fromValue<QObject*>(aNew));
    setProperty("actOpen", QVariant::fromValue<QObject*>(aOpen));
    setProperty("actSave", QVariant::fromValue<QObject*>(aSave));
    setProperty("actSaveAs", QVariant::fromValue<QObject*>(aSaveAs));
    setProperty("actImport", QVariant::fromValue<QObject*>(aImport));
    setProperty("actPublish", QVariant::fromValue<QObject*>(aPublish));
    setProperty("actQuit", QVariant::fromValue<QObject*>(aQuit));
    setProperty("actFocus", QVariant::fromValue<QObject*>(aFocus));
    setProperty("actControls", QVariant::fromValue<QObject*>(aControls));
    setProperty("actAbout", QVariant::fromValue<QObject*>(aAbout));
    tierGroup->setObjectName(QStringLiteral("tierGroup"));
    aaGroup->setObjectName(QStringLiteral("aaGroup"));

    // Backtick toggles the developer console (like the legacy editor).
    auto* backtick = new QShortcut(QKeySequence(Qt::Key_QuoteLeft), this);
    backtick->setContext(Qt::WindowShortcut);
    connect(backtick, &QShortcut::activated, this, [this]() {
        console.open = !console.open;
        if (console_dock_) {
            console_dock_->setVisible(console.open);
            if (console.open) { console_dock_->raise(); if (console_input_) console_input_->setFocus(); }
        }
        if (act_console_) act_console_->setChecked(console.open);
    });
}

// ---------------------------------------------------------------------------
// Menus / toolbar / status bar
// ---------------------------------------------------------------------------
void StudioWindow::buildMenus() {
    auto actionProp = [this](const char* name) -> QAction* {
        return qobject_cast<QAction*>(property(name).value<QObject*>());
    };
    QMenuBar* mb = menuBar();

    QMenu* file = mb->addMenu(QStringLiteral("&File"));
    file->addAction(actionProp("actNew"));
    file->addAction(actionProp("actOpen"));
    file->addSeparator();
    file->addAction(actionProp("actSave"));
    file->addAction(actionProp("actSaveAs"));
    file->addSeparator();
    file->addAction(actionProp("actImport"));
    file->addAction(actionProp("actPublish"));
    file->addSeparator();
    file->addAction(act_account_label_);
    file->addAction(act_login_);
    file->addAction(act_logout_);
    file->addSeparator();
    file->addAction(act_auto_save_);
    file->addSeparator();
    file->addAction(actionProp("actQuit"));

    QMenu* edit = mb->addMenu(QStringLiteral("&Edit"));
    edit->addAction(act_console_);

    QMenu* view = mb->addMenu(QStringLiteral("&View"));
    view->addAction(hierarchy_dock_->toggleViewAction());
    view->addAction(assets_dock_->toggleViewAction());
    view->addAction(inspector_dock_->toggleViewAction());
    view->addAction(console_dock_->toggleViewAction());
    view->addAction(script_dock_->toggleViewAction());
    view->addSeparator();
    view->addAction(act_gizmo_move_);
    view->addAction(act_gizmo_rotate_);
    view->addAction(act_gizmo_scale_);
    view->addAction(act_gizmo_local_);
    view->addAction(act_gizmo_snap_);
    view->addAction(act_gizmo_show_);
    view->addAction(actionProp("actFocus"));
    view->addSeparator();
    QMenu* tierMenu = view->addMenu(QStringLiteral("Render Quality"));
    tierMenu->addAction(act_tier_primitive_);
    tierMenu->addAction(act_tier_standard_);
    tierMenu->addAction(act_tier_rt_);
    QMenu* aaMenu = view->addMenu(QStringLiteral("Anti-Aliasing"));
    aaMenu->addAction(act_aa_off_);
    aaMenu->addAction(act_aa_fxaa_);
    aaMenu->addAction(act_aa_dynamic_);

    QMenu* play = mb->addMenu(QStringLiteral("&Play"));
    play->addAction(act_play_);
    play->addAction(act_reload_scripts_);

    QMenu* help = mb->addMenu(QStringLiteral("&Help"));
    help->addAction(actionProp("actControls"));
    help->addSeparator();
    help->addAction(actionProp("actAbout"));
}

void StudioWindow::buildToolbar() {
    toolbar_ = addToolBar(QStringLiteral("Main"));
    toolbar_->setObjectName(QStringLiteral("mainToolbar"));
    toolbar_->setMovable(false);
    toolbar_->setFloatable(false);
    toolbar_->setIconSize(QSize(16, 16));
    toolbar_->setToolButtonStyle(Qt::ToolButtonTextOnly);

    auto actionProp = [this](const char* name) -> QAction* {
        return qobject_cast<QAction*>(property(name).value<QObject*>());
    };

    toolbar_->addAction(act_play_);
    if (auto* playBtn = qobject_cast<QToolButton*>(toolbar_->widgetForAction(act_play_))) {
        playBtn->setObjectName(QStringLiteral("playButton"));
    }
    toolbar_->addSeparator();
    toolbar_->addAction(actionProp("actNew"));
    toolbar_->addAction(actionProp("actOpen"));
    toolbar_->addAction(actionProp("actSave"));
    toolbar_->addAction(actionProp("actImport"));
    toolbar_->addSeparator();
    toolbar_->addAction(act_gizmo_move_);
    toolbar_->addAction(act_gizmo_rotate_);
    toolbar_->addAction(act_gizmo_scale_);
    toolbar_->addAction(act_gizmo_local_);
    toolbar_->addAction(act_gizmo_snap_);
    toolbar_->addSeparator();
    toolbar_->addAction(act_console_);

    auto* spacer = new QWidget(toolbar_);
    spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    toolbar_->addWidget(spacer);

    toolbar_->addAction(act_account_label_);
    toolbar_->addAction(act_login_);
    toolbar_->addAction(act_logout_);
}

void StudioWindow::buildStatusBar() {
    QStatusBar* sb = statusBar();
    sb->setSizeGripEnabled(true);
    status_project_ = new QLabel(QStringLiteral("Untitled Project"), sb);
    status_project_->setObjectName(QStringLiteral("statusProject"));
    status_play_ = new QLabel(QStringLiteral("EDIT"), sb);
    status_play_->setObjectName(QStringLiteral("statusPlay"));
    status_play_->setProperty("playing", false);
    status_camera_ = new QLabel(QStringLiteral("Camera 0.0, 7.0, 14.0"), sb);
    status_fps_ = new QLabel(QStringLiteral("-- FPS"), sb);
    status_hint_ = new QLabel(QStringLiteral("RMB look  ·  MMB pan  ·  Wheel zoom  ·  WASD move  ·  F focus"), sb);

    sb->addWidget(status_project_);
    sb->addWidget(status_play_);
    sb->addPermanentWidget(status_hint_);
    sb->addPermanentWidget(status_camera_);
    sb->addPermanentWidget(status_fps_);
}

void StudioWindow::updateWindowTitle() {
    QString title = QStringLiteral("Crumblt Studio — %1").arg(qs(project.project_name));
    if (project.dirty) title += QStringLiteral(" *");
    if (session.is_playing.load()) title += QStringLiteral("  [Play Mode]");
    setWindowTitle(title);
    if (status_project_) {
        QString p = qs(project.project_name) + (project.dirty ? QStringLiteral(" *") : QString());
        if (!project.current_path.empty()) p += QStringLiteral("  ·  ") + qs(project.current_path);
        status_project_->setText(p);
    }
}

void StudioWindow::restoreRememberedAccount() {
    crumblt::studio_publish::AccountInfo info;
    if (crumblt::studio_publish::restore_account(info)) {
        project.account_signed_in = true;
        project.account_email = info.email;
        project.account_username = info.username;
        project.account_display_name = info.display_name;
        project.account_user_id = info.user_id;
    }
}

bool StudioWindow::eventFilter(QObject* watched, QEvent* event) {
    if (watched == console_input_ && event->type() == QEvent::KeyPress) {
        auto* ke = static_cast<QKeyEvent*>(event);
        if (ke->key() == Qt::Key_Up || ke->key() == Qt::Key_Down) {
            if (!console.history.empty()) {
                if (ke->key() == Qt::Key_Up) {
                    if (console.history_pos < 0) console.history_pos = static_cast<int>(console.history.size()) - 1;
                    else if (console.history_pos > 0) --console.history_pos;
                } else {
                    if (console.history_pos >= 0) {
                        ++console.history_pos;
                        if (console.history_pos >= static_cast<int>(console.history.size())) console.history_pos = -1;
                    }
                }
                const QString text = console.history_pos >= 0 ? qs(console.history[console.history_pos]) : QString();
                console_input_->setText(text);
            }
            return true;
        }
        if (ke->key() == Qt::Key_Escape) {
            console.open = false;
            if (console_dock_) console_dock_->setVisible(false);
            if (act_console_) act_console_->setChecked(false);
            if (viewport_) viewport_->setFocus();
            return true;
        }
        if (ke->key() == Qt::Key_Tab) {
            const std::string completion = console.complete(ss(console_input_->text()));
            if (!completion.empty()) console_input_->setText(qs(completion));
            return true;
        }
    }
    return QMainWindow::eventFilter(watched, event);
}

void StudioWindow::closeEvent(QCloseEvent* event) {
    if (!closing_) {
        if (!confirmDiscardChanges()) { event->ignore(); return; }
        closing_ = true;
    }
    if (timer_) timer_->stop();
    if (session.is_playing.load() || session.client_host || session.server_thread.joinable()) {
        crumblt::studio_play::stop_play_mode(session, &registry);
    }
    QSettings settings(QStringLiteral("Crumblt"), QStringLiteral("StudioQt"));
    settings.setValue(QStringLiteral("geometry"), saveGeometry());
    settings.setValue(QStringLiteral("windowState"), saveState());
    event->accept();
}

QWidget* StudioWindow::buildViewportPanel() {
    auto* central = new QWidget(this);
    central->setObjectName(QStringLiteral("viewportPanel"));
    auto* lay = new QVBoxLayout(central);
    lay->setContentsMargins(0, 0, 0, 0);
    lay->setSpacing(0);

    auto* bar = new QWidget(central);
    bar->setObjectName(QStringLiteral("viewportBar"));
    auto* barLay = new QHBoxLayout(bar);
    barLay->setContentsMargins(10, 5, 10, 5);
    barLay->setSpacing(8);

    auto* title = new QLabel(QStringLiteral("VIEWPORT"), bar);
    title->setObjectName(QStringLiteral("viewportTitle"));
    barLay->addWidget(title);

    viewport_play_badge_ = new QLabel(QStringLiteral("PLAY MODE"), bar);
    viewport_play_badge_->setObjectName(QStringLiteral("playBadge"));
    viewport_play_badge_->hide();
    barLay->addWidget(viewport_play_badge_);

    barLay->addStretch(1);

    auto* hint = new QLabel(QStringLiteral("Edit Mode  ·  selected entity gizmo"), bar);
    hint->setObjectName(QStringLiteral("cardHint"));
    barLay->addWidget(hint);

    viewport_camera_label_ = new QLabel(QStringLiteral("Pos 0.0, 7.0, 14.0"), bar);
    viewport_camera_label_->setObjectName(QStringLiteral("cameraReadout"));
    barLay->addWidget(viewport_camera_label_);

    viewport_ = new ViewportWidget(this, central);
    lay->addWidget(bar);
    lay->addWidget(viewport_, 1);
    return central;
}

// ---------------------------------------------------------------------------
// Docks: Hierarchy, Assets, Inspector, Console + Script Editor
// ---------------------------------------------------------------------------
void StudioWindow::buildDocks() {
    const QString monoFamily = QStringLiteral("Cascadia Mono, Consolas, monospace");

    // ---- Hierarchy -------------------------------------------------------
    hierarchy_dock_ = new QDockWidget(QStringLiteral("Hierarchy"), this);
    hierarchy_dock_->setObjectName(QStringLiteral("hierarchyDock"));
    auto* hw = new QWidget(hierarchy_dock_);
    hw->setObjectName(QStringLiteral("panel"));
    auto* hlay = new QVBoxLayout(hw);
    hlay->setContentsMargins(8, 8, 8, 8);
    hlay->setSpacing(6);

    hierarchy_filter_ = new QLineEdit(hw);
    hierarchy_filter_->setPlaceholderText(QStringLiteral("Filter entities..."));
    hierarchy_filter_->setClearButtonEnabled(true);
    hlay->addWidget(hierarchy_filter_);

    auto* hbtns = new QHBoxLayout();
    hbtns->setSpacing(4);
    auto mkBtn = [&](const QString& text, const QString& tip, const QString& objName, const char* slotName) {
        auto* b = new QPushButton(text, hw);
        b->setObjectName(objName);
        b->setToolTip(tip);
        b->setProperty("cssClass", QStringLiteral("panelButton"));
        b->setStyleSheet(QStringLiteral("QPushButton { background: #1E1E22; border: 1px solid #33333A; border-radius: 2px; padding: 4px 8px; color: #B9B9C2; font-weight: 500; } QPushButton:hover { background: #2E2E34; color: #F2F2F4; } QPushButton:disabled { color: #5C5C66; background: #141416; }"));
        (void)slotName;
        hbtns->addWidget(b);
        return b;
    };
    auto* addPartBtn = mkBtn(QStringLiteral("+ Part"), QStringLiteral("Add a Part to Workspace"), QStringLiteral("hierarchyAddPart"), "");
    auto* addLightBtn = mkBtn(QStringLiteral("+ Light"), QStringLiteral("Add a Light to Workspace"), QStringLiteral("hierarchyAddLight"), "");
    auto* addSunBtn = mkBtn(QStringLiteral("+ Sun"), QStringLiteral("Add a Sun to Atmosphere"), QStringLiteral("hierarchyAddSun"), "");
    auto* dupBtn = mkBtn(QStringLiteral("Dup"), QStringLiteral("Duplicate selection (Ctrl+D)"), QStringLiteral("hierarchyDup"), "");
    auto* delBtn = mkBtn(QStringLiteral("Del"), QStringLiteral("Delete selection"), QStringLiteral("hierarchyDel"), "");
    hbtns->addStretch(1);
    hlay->addLayout(hbtns);

    connect(addPartBtn, &QPushButton::clicked, this, [this]() {
        addPart(QStringLiteral("Workspace").toStdString(), 0, std::string(), false);
    });
    connect(addLightBtn, &QPushButton::clicked, this, [this]() {
        addLight(QStringLiteral("Workspace").toStdString(), 0, std::string());
    });
    connect(addSunBtn, &QPushButton::clicked, this, [this]() {
        addSun(QStringLiteral("Lighting").toStdString(), 0, std::string());
    });
    connect(dupBtn, &QPushButton::clicked, this, &StudioWindow::duplicateSelected);
    connect(delBtn, &QPushButton::clicked, this, &StudioWindow::deleteSelected);

    hierarchy_ = new QTreeWidget(hw);
    hierarchy_->setObjectName(QStringLiteral("hierarchyTree"));
    hierarchy_->setHeaderHidden(true);
    hierarchy_->setColumnCount(1);
    hierarchy_->setIndentation(14);
    hierarchy_->setUniformRowHeights(true);
    hierarchy_->setSelectionMode(QAbstractItemView::SingleSelection);
    hierarchy_->setContextMenuPolicy(Qt::CustomContextMenu);
    hierarchy_->setExpandsOnDoubleClick(false);
    hierarchy_->setFocusPolicy(Qt::ClickFocus);
    {
        // Native branch arrows + indentation use the palette highlight; keep
        // it in line with the subtle maroon row selection from the QSS.
        QPalette treePal = hierarchy_->palette();
        treePal.setColor(QPalette::Highlight, QColor(58, 28, 32));
        treePal.setColor(QPalette::HighlightedText, QColor(242, 242, 244));
        treePal.setColor(QPalette::Text, QColor(185, 185, 194));
        treePal.setColor(QPalette::WindowText, QColor(185, 185, 194));
        hierarchy_->setPalette(treePal);
    }
    hlay->addWidget(hierarchy_, 1);
    hierarchy_dock_->setWidget(hw);

    connect(hierarchy_filter_, &QLineEdit::textChanged, this, [this](const QString&) { populateHierarchy(); });
    connect(hierarchy_, &QTreeWidget::itemSelectionChanged, this, [this]() {
        if (hierarchy_updating_) return;
        QTreeWidgetItem* item = hierarchy_->currentItem();
        if (!item) return;
        const QString kind = item->data(0, Qt::UserRole + 1).toString();
        if (kind == QLatin1String("entity")) {
            const uint32_t id = static_cast<uint32_t>(item->data(0, Qt::UserRole).toULongLong());
            selectEntity(static_cast<entt::entity>(id), false);
        } else if (kind == QLatin1String("service")) {
            selectService(ss(item->data(0, Qt::UserRole).toString()), false);
        }
    });
    connect(hierarchy_, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem* item, int) {
        if (!item) return;
        const QString kind = item->data(0, Qt::UserRole + 1).toString();
        if (kind == QLatin1String("entity")) {
            const uint32_t id = static_cast<uint32_t>(item->data(0, Qt::UserRole).toULongLong());
            const entt::entity e = static_cast<entt::entity>(id);
            if (registry.valid(e) && entity_is_script_only(registry, e)) openScriptEditor(e);
            else startRenameSelected();
        }
    });
    connect(hierarchy_, &QTreeWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
        QTreeWidgetItem* item = hierarchy_->itemAt(pos);
        QMenu* menu = buildHierarchyContextMenu(item);
        if (!menu) return;
        menu->exec(hierarchy_->viewport()->mapToGlobal(pos));
        menu->deleteLater();
    });

    // Ctrl+D duplicate selection.
    auto* dupShortcut = new QShortcut(QKeySequence(QStringLiteral("Ctrl+D")), this);
    connect(dupShortcut, &QShortcut::activated, this, &StudioWindow::duplicateSelected);

    // ---- Assets ----------------------------------------------------------
    assets_dock_ = new QDockWidget(QStringLiteral("Assets"), this);
    assets_dock_->setObjectName(QStringLiteral("assetsDock"));
    auto* aw = new QWidget(assets_dock_);
    aw->setObjectName(QStringLiteral("panel"));
    auto* alay = new QVBoxLayout(aw);
    alay->setContentsMargins(8, 8, 8, 8);
    alay->setSpacing(6);

    auto* arow = new QHBoxLayout();
    arow->setSpacing(4);
    auto* importBtn = mkBtn(QStringLiteral("Import..."), QStringLiteral("Import a glTF model or PNG texture"), QStringLiteral("assetImportButton"), "");
    auto* refreshBtn = mkBtn(QStringLiteral("Refresh"), QStringLiteral("Rescan assets/"), QStringLiteral("assetRefreshButton"), "");
    arow->addWidget(importBtn);
    arow->addWidget(refreshBtn);
    arow->addStretch(1);
    alay->addLayout(arow);
    connect(importBtn, &QPushButton::clicked, this, &StudioWindow::actionImportAsset);
    connect(refreshBtn, &QPushButton::clicked, this, &StudioWindow::refreshAssets);

    asset_hint_ = new QLabel(QStringLiteral("Drag a model into the viewport to place it. Drop a texture on an entity (or select it and press Assign)."), aw);
    asset_hint_->setObjectName(QStringLiteral("cardHint"));
    asset_hint_->setWordWrap(true);
    alay->addWidget(asset_hint_);

    auto* modelsTitle = new QLabel(QStringLiteral("MODELS  (.gltf / .glb)"), aw);
    modelsTitle->setObjectName(QStringLiteral("sectionTitle"));
    alay->addWidget(modelsTitle);
    asset_models_ = new AssetListWidget(QStringLiteral("model"), aw);
    asset_models_->setObjectName(QStringLiteral("assetModels"));
    asset_models_->setDragEnabled(true);
    asset_models_->setDragDropMode(QAbstractItemView::DragOnly);
    asset_models_->setDefaultDropAction(Qt::CopyAction);
    asset_models_->setSelectionMode(QAbstractItemView::SingleSelection);
    asset_models_->setContextMenuPolicy(Qt::CustomContextMenu);
    asset_models_->setMinimumHeight(70);
    alay->addWidget(asset_models_, 1);

    auto* texTitle = new QLabel(QStringLiteral("TEXTURES  (.png)"), aw);
    texTitle->setObjectName(QStringLiteral("sectionTitle"));
    alay->addWidget(texTitle);
    asset_textures_ = new AssetListWidget(QStringLiteral("texture"), aw);
    asset_textures_->setObjectName(QStringLiteral("assetTextures"));
    asset_textures_->setDragEnabled(true);
    asset_textures_->setDragDropMode(QAbstractItemView::DragOnly);
    asset_textures_->setDefaultDropAction(Qt::CopyAction);
    asset_textures_->setSelectionMode(QAbstractItemView::SingleSelection);
    asset_textures_->setContextMenuPolicy(Qt::CustomContextMenu);
    asset_textures_->setMinimumHeight(60);
    alay->addWidget(asset_textures_, 1);
    assets_dock_->setWidget(aw);

    connect(asset_models_, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem* item) {
        if (item) placeModel(ss(item->data(Qt::UserRole).toString()));
    });
    connect(asset_textures_, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem* item) {
        if (item) assignTexture(ss(item->data(Qt::UserRole).toString()));
    });
    connect(asset_models_, &QListWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
        QListWidgetItem* item = asset_models_->itemAt(pos);
        if (!item) return;
        const std::string path = ss(item->data(Qt::UserRole).toString());
        QMenu menu(this);
        QAction* place = menu.addAction(QStringLiteral("Place at Viewport Center"));
        QAction* assign = menu.addAction(QStringLiteral("Assign Model to Selected"));
        place->setEnabled(!session.is_playing.load());
        assign->setEnabled(!session.is_playing.load());
        QAction* chosen = menu.exec(asset_models_->viewport()->mapToGlobal(pos));
        if (chosen == place) placeModel(path);
        else if (chosen == assign) {
            if (selected_entity != entt::null && registry.valid(selected_entity)) {
                crumblt::studio_project::assign_model_to_entity(registry, assets, selected_entity, path, project);
                afterSceneChanged(false);
                setStatus("Assigned model to " + crumblt::studio_scene::entity_display_name(registry, selected_entity));
            } else {
                setStatus("Select an entity first, then assign a model.");
            }
        }
    });
    connect(asset_textures_, &QListWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
        QListWidgetItem* item = asset_textures_->itemAt(pos);
        if (!item) return;
        const std::string path = ss(item->data(Qt::UserRole).toString());
        QMenu menu(this);
        QAction* assign = menu.addAction(QStringLiteral("Assign Texture to Selected"));
        assign->setEnabled(!session.is_playing.load());
        if (menu.exec(asset_textures_->viewport()->mapToGlobal(pos)) == assign) assignTexture(path);
    });

    // ---- Inspector -------------------------------------------------------
    inspector_dock_ = new QDockWidget(QStringLiteral("Inspector"), this);
    inspector_dock_->setObjectName(QStringLiteral("inspectorDock"));
    inspector_scroll_ = new QScrollArea(inspector_dock_);
    inspector_scroll_->setWidgetResizable(true);
    inspector_scroll_->setFrameShape(QFrame::NoFrame);
    inspector_scroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    inspector_body_ = new QWidget(inspector_scroll_);
    inspector_body_->setObjectName(QStringLiteral("inspectorBody"));
    inspector_layout_ = new QVBoxLayout(inspector_body_);
    inspector_layout_->setContentsMargins(10, 10, 10, 10);
    inspector_layout_->setSpacing(10);
    inspector_scroll_->setWidget(inspector_body_);
    inspector_dock_->setWidget(inspector_scroll_);

    // ---- Developer Console ----------------------------------------------
    console_dock_ = new QDockWidget(QStringLiteral("Developer Console"), this);
    console_dock_->setObjectName(QStringLiteral("consoleDock"));
    auto* cw = new QWidget(console_dock_);
    cw->setObjectName(QStringLiteral("panel"));
    auto* clay = new QVBoxLayout(cw);
    clay->setContentsMargins(0, 0, 0, 0);
    clay->setSpacing(0);

    console_view_ = new QTextEdit(cw);
    console_view_->setObjectName(QStringLiteral("consoleView"));
    console_view_->setReadOnly(true);
    console_view_->setFrameShape(QFrame::NoFrame);
    console_view_->setLineWrapMode(QTextEdit::NoWrap);
    console_view_->document()->setDocumentMargin(8);
    QFont consoleFont(monoFamily);
    consoleFont.setStyleHint(QFont::Monospace);
    consoleFont.setPointSize(9);
    console_view_->setFont(consoleFont);
    console_view_->setStyleSheet(QStringLiteral("QTextEdit#consoleView { background: #0C0C0E; color: #B9B9C2; border: none; }"));
    clay->addWidget(console_view_, 1);

    console_pending_ = new QLabel(cw);
    console_pending_->setObjectName(QStringLiteral("cardHint"));
    console_pending_->setContentsMargins(10, 2, 10, 2);
    console_pending_->hide();
    clay->addWidget(console_pending_);

    auto* inputRow = new QWidget(cw);
    inputRow->setStyleSheet(QStringLiteral("background: #141416; border-top: 1px solid #33333A;"));
    auto* inputLay = new QHBoxLayout(inputRow);
    inputLay->setContentsMargins(8, 5, 8, 5);
    inputLay->setSpacing(6);
    auto* prompt = new QLabel(QStringLiteral(">"), inputRow);
    prompt->setStyleSheet(QStringLiteral("color: #E63946; font-weight: 700; font-family: %1;").arg(monoFamily));
    inputLay->addWidget(prompt);
    console_input_ = new QLineEdit(inputRow);
    console_input_->setObjectName(QStringLiteral("consoleInput"));
    console_input_->setPlaceholderText(QStringLiteral("Type a command (help, entities, spawn, ...). Tab completes, Up/Down history, ` hides."));
    console_input_->setFont(consoleFont);
    console_input_->setStyleSheet(QStringLiteral("QLineEdit#consoleInput { background: transparent; border: none; padding: 2px; color: #F2F2F4; }"));
    console_input_->installEventFilter(this);
    inputLay->addWidget(console_input_, 1);
    clay->addWidget(inputRow);
    console_dock_->setWidget(cw);

    connect(console_input_, &QLineEdit::returnPressed, this, [this]() {
        const QString text = console_input_->text();
        console_input_->clear();
        if (text.trimmed().isEmpty()) return;
        crumblt::studio_console::DeveloperConsole& c = console;
        c.submit(ss(text));
        // Console commands may add/remove entities, change selection or edit scripts.
        if (selected_entity != entt::null && !registry.valid(selected_entity)) selected_entity = entt::null;
        if (edit_script_entity_ != entt::null && (!registry.valid(edit_script_entity_) || !registry.try_get<crumblt::ecs::Script>(edit_script_entity_))) edit_script_entity_ = entt::null;
        if (selected_entity == entt::null && !project.selected_service.empty() && !crumblt::ecs::service_allows_children(project.selected_service)) {
            // keep service selection; nothing to fix
        }
        afterSceneChanged(true, true);
        refreshScriptEditor();
        syncConsole();
    });

    // ---- Script Editor ---------------------------------------------------
    script_dock_ = new QDockWidget(QStringLiteral("Script Editor"), this);
    script_dock_->setObjectName(QStringLiteral("scriptDock"));
    auto* sw = new QWidget(script_dock_);
    sw->setObjectName(QStringLiteral("panel"));
    auto* slay = new QVBoxLayout(sw);
    slay->setContentsMargins(8, 8, 8, 8);
    slay->setSpacing(6);

    script_header_ = new QLabel(QStringLiteral("No script open. Double-click a Script in the Hierarchy to edit its source."), sw);
    script_header_->setObjectName(QStringLiteral("entityMeta"));
    script_header_->setWordWrap(true);
    script_header_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    slay->addWidget(script_header_);

    script_warning_ = new QLabel(sw);
    script_warning_->setObjectName(QStringLiteral("warningText"));
    script_warning_->setWordWrap(true);
    script_warning_->hide();
    slay->addWidget(script_warning_);

    script_edit_ = new QPlainTextEdit(sw);
    script_edit_->setObjectName(QStringLiteral("scriptEdit"));
    script_edit_->setFont(consoleFont);
    script_edit_->setLineWrapMode(QPlainTextEdit::NoWrap);
    script_edit_->setPlaceholderText(QStringLiteral("Double-click a Script or ModuleScript in the Hierarchy to edit its source here."));
    script_edit_->setReadOnly(true);
    script_edit_->setTabStopDistance(QFontMetricsF(consoleFont).horizontalAdvance(QLatin1Char(' ')) * 4.0);
    slay->addWidget(script_edit_, 1);

    auto* sbtns = new QHBoxLayout();
    sbtns->setSpacing(6);
    auto* saveBtn = new QPushButton(QStringLiteral("Save to Module"), sw);
    saveBtn->setObjectName(QStringLiteral("scriptSaveButton"));
    auto* validateBtn = new QPushButton(QStringLiteral("Validate"), sw);
    validateBtn->setObjectName(QStringLiteral("scriptValidateButton"));
    auto* reloadBtn = new QPushButton(QStringLiteral("Reload from Module"), sw);
    reloadBtn->setObjectName(QStringLiteral("scriptReloadButton"));
    sbtns->addWidget(saveBtn);
    sbtns->addWidget(validateBtn);
    sbtns->addWidget(reloadBtn);
    sbtns->addStretch(1);
    slay->addLayout(sbtns);
    script_feedback_label_ = new QLabel(sw);
    script_feedback_label_->setWordWrap(true);
    script_feedback_label_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    slay->addWidget(script_feedback_label_);
    script_dock_->setWidget(sw);

    connect(saveBtn, &QPushButton::clicked, this, [this]() { applyScriptAction(QStringLiteral("save")); });
    connect(validateBtn, &QPushButton::clicked, this, [this]() { applyScriptAction(QStringLiteral("validate")); });
    connect(reloadBtn, &QPushButton::clicked, this, [this]() { applyScriptAction(QStringLiteral("reload")); });
    connect(script_edit_, &QPlainTextEdit::textChanged, this, [this]() {
        if (script_updating_ || session.is_playing.load()) return;
        if (edit_script_entity_ == entt::null || !registry.valid(edit_script_entity_)) return;
        auto* script = registry.try_get<crumblt::ecs::Script>(edit_script_entity_);
        if (!script) return;
        const std::string text = ss(script_edit_->toPlainText());
        if (script->script_source == text) return;
        script->script_source = text;
        markDirty();
        updateWindowTitle();
    });
    connect(script_edit_, &QPlainTextEdit::cursorPositionChanged, this, [this]() {
        // keep current line visible in the status hint area? (no-op)
    });

    // ---- Dock layout -----------------------------------------------------
    addDockWidget(Qt::LeftDockWidgetArea, hierarchy_dock_);
    addDockWidget(Qt::LeftDockWidgetArea, assets_dock_);
    splitDockWidget(hierarchy_dock_, assets_dock_, Qt::Vertical);
    addDockWidget(Qt::RightDockWidgetArea, inspector_dock_);
    addDockWidget(Qt::BottomDockWidgetArea, console_dock_);
    tabifyDockWidget(console_dock_, script_dock_);
    console_dock_->raise();
    console_dock_->show();
    script_dock_->hide();
    console.open = true;

    resizeDocks({ hierarchy_dock_, inspector_dock_ }, { 300, 340 }, Qt::Horizontal);
    resizeDocks({ hierarchy_dock_, assets_dock_ }, { 420, 300 }, Qt::Vertical);
    resizeDocks({ console_dock_ }, { 190 }, Qt::Vertical);
}

// ---------------------------------------------------------------------------
// Project / account / help dialogs
// ---------------------------------------------------------------------------
bool StudioWindow::confirmDiscardChanges() {
    if (!project.dirty) return true;
    QMessageBox box(this);
    box.setIcon(QMessageBox::Warning);
    box.setWindowTitle(QStringLiteral("Unsaved Changes"));
    box.setText(QStringLiteral("'%1' has unsaved changes.").arg(qs(project.project_name)));
    box.setInformativeText(QStringLiteral("Continuing will discard them."));
    QPushButton* discard = box.addButton(QStringLiteral("Discard Changes"), QMessageBox::DestructiveRole);
    box.addButton(QStringLiteral("Cancel"), QMessageBox::RejectRole);
    box.setDefaultButton(qobject_cast<QPushButton*>(box.button(QMessageBox::Cancel)));
    box.exec();
    return box.clickedButton() == discard;
}

void StudioWindow::actionNewProject() {
    if (session.is_playing.load()) { setStatus("Stop Play Mode before starting a new project."); return; }
    if (!confirmDiscardChanges()) return;
    create_new_project(project, registry, selected_entity);
    selected_entity = entt::null;
    hovered_entity = entt::null;
    project.selected_service.clear();
    project.atmosphere_selected = false;
    edit_script_entity_ = entt::null;
    script_feedback_.clear();
    afterSceneChanged(true, true);
    refreshScriptEditor();
    refreshAssets();
    updateWindowTitle();
    setStatus(project.status_message);
    console.info(project.status_message);
}

void StudioWindow::actionOpenProject() {
    if (session.is_playing.load()) { setStatus("Stop Play Mode before opening another project."); return; }
    if (!confirmDiscardChanges()) return;

    QDialog dlg(this);
    dlg.setWindowTitle(QStringLiteral("Open Project"));
    dlg.setMinimumWidth(520);
    auto* lay = new QVBoxLayout(&dlg);
    lay->setContentsMargins(16, 16, 16, 16);
    lay->setSpacing(8);

    auto* info = new QLabel(QStringLiteral("Open a saved project from the rooms/ folder for editing."), &dlg);
    info->setObjectName(QStringLiteral("cardHint"));
    info->setWordWrap(true);
    lay->addWidget(info);

    const std::vector<std::string> files = crumblt::studio_project::list_project_files();
    auto* list = new QListWidget(&dlg);
    list->setMinimumHeight(150);
    list->setMaximumHeight(190);
    for (const auto& file : files) list->addItem(qs(file));
    lay->addWidget(list);
    if (files.empty()) {
        auto* none = new QLabel(QStringLiteral("No saved projects yet in rooms/. You can also type a path below."), &dlg);
        none->setObjectName(QStringLiteral("cardHint"));
        none->setWordWrap(true);
        lay->addWidget(none);
    } else {
        list->setCurrentRow(0);
    }

    auto* pathLabel = new QLabel(QStringLiteral("Project file path:"), &dlg);
    lay->addWidget(pathLabel);
    auto* pathEdit = new QLineEdit(&dlg);
    pathEdit->setPlaceholderText(QStringLiteral("rooms/my_room.json"));
    if (!files.empty()) pathEdit->setText(qs(files.front()));
    lay->addWidget(pathEdit);
    connect(list, &QListWidget::currentTextChanged, pathEdit, &QLineEdit::setText);

    auto* errorLabel = new QLabel(&dlg);
    errorLabel->setObjectName(QStringLiteral("warningText"));
    errorLabel->setWordWrap(true);
    errorLabel->hide();
    lay->addWidget(errorLabel);

    auto* box = new QDialogButtonBox(QDialogButtonBox::Open | QDialogButtonBox::Cancel, &dlg);
    lay->addWidget(box);
    auto* openBtn = box->button(QDialogButtonBox::Open);
    openBtn->setText(QStringLiteral("Open"));
    applyAccentButton(openBtn);
    connect(box, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    connect(openBtn, &QPushButton::clicked, &dlg, [&]() {
        const std::string path = ss(pathEdit->text().trimmed());
        if (path.empty()) {
            errorLabel->setText(QStringLiteral("Enter a project file path."));
            errorLabel->show();
            return;
        }
        std::string error;
        if (crumblt::studio_project::load_project_from_file(project, registry, selected_entity, path, error)) {
            dlg.accept();
        } else {
            errorLabel->setText(qs(error));
            errorLabel->show();
        }
    });

    if (dlg.exec() != QDialog::Accepted) return;
    selected_entity = entt::null;
    hovered_entity = entt::null;
    project.selected_service.clear();
    project.atmosphere_selected = false;
    edit_script_entity_ = entt::null;
    script_feedback_.clear();
    afterSceneChanged(true, true);
    refreshScriptEditor();
    refreshAssets();
    updateWindowTitle();
    setStatus(project.status_message);
    console.info(project.status_message);
}

bool StudioWindow::saveProjectTo(const std::string& path) {
    std::string error;
    if (crumblt::studio_project::save_project_to_file(project, registry, path, error)) {
        updateWindowTitle();
        setStatus(project.status_message);
        console.info(project.status_message);
        return true;
    }
    console.error(error);
    setStatus(error);
    QMessageBox::warning(this, QStringLiteral("Save Failed"), qs(error));
    return false;
}

void StudioWindow::actionSaveProject() {
    if (session.is_playing.load()) { setStatus("Stop Play Mode before saving."); return; }
    if (project.current_path.empty()) { actionSaveProjectAs(); return; }
    saveProjectTo(project.current_path);
}

void StudioWindow::actionSaveProjectAs() {
    if (session.is_playing.load()) { setStatus("Stop Play Mode before saving."); return; }

    QDialog dlg(this);
    dlg.setWindowTitle(QStringLiteral("Save Project"));
    dlg.setMinimumWidth(480);
    auto* lay = new QVBoxLayout(&dlg);
    lay->setContentsMargins(16, 16, 16, 16);
    lay->setSpacing(8);

    auto* info = new QLabel(QStringLiteral("Save the current room as a project file."), &dlg);
    info->setObjectName(QStringLiteral("cardHint"));
    lay->addWidget(info);

    auto* form = new QFormLayout();
    form->setSpacing(8);
    const std::string suggested = (project.project_name.empty() || project.project_name == "Untitled Project")
        ? std::string("my_room") : crumblt::studio_project::sanitize_file_stem(project.project_name);
    auto* nameEdit = new QLineEdit(qs(suggested), &dlg);
    form->addRow(QStringLiteral("Project name:"), nameEdit);
    const std::string startDir = project.save_dir_buffer[0] ? std::string(project.save_dir_buffer)
                                                           : std::string(crumblt::studio_project::kRoomsDirectory);
    auto* dirEdit = new QLineEdit(qs(startDir), &dlg);
    form->addRow(QStringLiteral("Save folder:"), dirEdit);
    lay->addLayout(form);

    auto* hint = new QLabel(QStringLiteral("Absolute or relative folder; created if missing. Default: rooms/."), &dlg);
    hint->setObjectName(QStringLiteral("cardHint"));
    hint->setWordWrap(true);
    lay->addWidget(hint);

    auto* preview = new QLabel(&dlg);
    preview->setObjectName(QStringLiteral("cameraReadout"));
    lay->addWidget(preview);
    auto updatePreview = [&]() {
        const std::string stem = crumblt::studio_project::sanitize_file_stem(ss(nameEdit->text()));
        std::string dir = ss(dirEdit->text());
        while (!dir.empty() && (dir.back() == '/' || dir.back() == '\\')) dir.pop_back();
        if (dir.empty()) dir = crumblt::studio_project::kRoomsDirectory;
        preview->setText(QStringLiteral("Target: %1/%2.json").arg(qs(dir),
            stem.empty() ? QStringLiteral("<name>") : qs(stem)));
    };
    updatePreview();
    connect(nameEdit, &QLineEdit::textChanged, &dlg, [&](const QString&) { updatePreview(); });
    connect(dirEdit, &QLineEdit::textChanged, &dlg, [&](const QString&) { updatePreview(); });

    auto* errorLabel = new QLabel(&dlg);
    errorLabel->setObjectName(QStringLiteral("warningText"));
    errorLabel->setWordWrap(true);
    errorLabel->hide();
    lay->addWidget(errorLabel);

    auto* box = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel, &dlg);
    lay->addWidget(box);
    auto* saveBtn = box->button(QDialogButtonBox::Save);
    applyAccentButton(saveBtn);
    connect(box, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    connect(saveBtn, &QPushButton::clicked, &dlg, [&]() {
        const std::string stem = crumblt::studio_project::sanitize_file_stem(ss(nameEdit->text()));
        if (stem.empty()) {
            errorLabel->setText(QStringLiteral("Enter a project name."));
            errorLabel->show();
            return;
        }
        std::string dir = ss(dirEdit->text());
        while (!dir.empty() && (dir.back() == '/' || dir.back() == '\\')) dir.pop_back();
        if (dir.empty()) dir = crumblt::studio_project::kRoomsDirectory;
        const std::string path = dir + "/" + stem + ".json";
        std::string error;
        if (crumblt::studio_project::save_project_to_file(project, registry, path, error)) {
            std::snprintf(project.save_name_buffer, sizeof(project.save_name_buffer), "%s", stem.c_str());
            std::snprintf(project.save_dir_buffer, sizeof(project.save_dir_buffer), "%s", dir.c_str());
            dlg.accept();
        } else {
            errorLabel->setText(qs(error));
            errorLabel->show();
        }
    });

    if (dlg.exec() == QDialog::Accepted) {
        updateWindowTitle();
        setStatus(project.status_message);
        console.info(project.status_message);
    }
}

void StudioWindow::actionImportAsset() {
    if (session.is_playing.load()) { setStatus("Stop Play Mode before importing assets."); return; }

    QDialog dlg(this);
    dlg.setWindowTitle(QStringLiteral("Import Asset"));
    dlg.setMinimumWidth(560);
    auto* lay = new QVBoxLayout(&dlg);
    lay->setContentsMargins(16, 16, 16, 16);
    lay->setSpacing(8);

    auto* info = new QLabel(QStringLiteral("Import a glTF 2.0 model (.gltf / .glb) or a texture (.png). Files are copied into the project's assets/ folder."), &dlg);
    info->setObjectName(QStringLiteral("cardHint"));
    info->setWordWrap(true);
    lay->addWidget(info);

    auto* row = new QHBoxLayout();
    auto* pathEdit = new QLineEdit(&dlg);
    pathEdit->setPlaceholderText(QStringLiteral("C:/path/to/model.glb or texture.png"));
    auto* browse = new QPushButton(QStringLiteral("Browse..."), &dlg);
    row->addWidget(pathEdit, 1);
    row->addWidget(browse);
    lay->addLayout(row);
    connect(browse, &QPushButton::clicked, &dlg, [&]() {
        const QString chosen = QFileDialog::getOpenFileName(&dlg, QStringLiteral("Choose Asset"), QString(),
            QStringLiteral("3D Models (*.gltf *.glb);;Textures (*.png);;All Files (*)"));
        if (!chosen.isEmpty()) pathEdit->setText(QDir::toNativeSeparators(chosen));
    });

    auto* errorLabel = new QLabel(&dlg);
    errorLabel->setObjectName(QStringLiteral("warningText"));
    errorLabel->setWordWrap(true);
    errorLabel->hide();
    lay->addWidget(errorLabel);

    auto* box = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    lay->addWidget(box);
    auto* okBtn = box->button(QDialogButtonBox::Ok);
    okBtn->setText(QStringLiteral("Import"));
    applyAccentButton(okBtn);
    connect(box, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    connect(okBtn, &QPushButton::clicked, &dlg, [&]() {
        std::string raw = ss(pathEdit->text());
        const size_t begin = raw.find_first_not_of(" \t\r\n\"");
        const size_t end = raw.find_last_not_of(" \t\r\n\"");
        const std::string path = (begin == std::string::npos) ? std::string{} : raw.substr(begin, end - begin + 1);
        if (path.empty()) {
            errorLabel->setText(QStringLiteral("Enter a file path."));
            errorLabel->show();
            return;
        }
        std::string asset_path, error;
        bool ok = false;
        if (crumblt::assets::is_model_path(path)) {
            ok = crumblt::assets::import_model_to_assets(path, crumblt::studio_project::kAssetsDirectory, asset_path, error);
            if (ok) assets.forget_model(asset_path);
        } else if (crumblt::assets::is_texture_path(path)) {
            ok = crumblt::assets::import_texture_to_assets(path, crumblt::studio_project::kAssetsDirectory, asset_path, error);
            if (ok) assets.forget_texture(asset_path);
        } else {
            errorLabel->setText(QStringLiteral("Unsupported format. Use .gltf, .glb, or .png."));
            errorLabel->show();
            return;
        }
        if (!ok) {
            errorLabel->setText(qs(error.empty() ? std::string("Import failed.") : error));
            errorLabel->show();
            return;
        }
        project.status_message = "Imported " + asset_path;
        refreshAssets();
        setStatus(project.status_message);
        console.info(project.status_message);
        dlg.accept();
    });

    dlg.exec();
}

void StudioWindow::actionLogin() {
    QDialog dlg(this);
    dlg.setWindowTitle(QStringLiteral("Log In"));
    dlg.setMinimumWidth(400);
    auto* lay = new QVBoxLayout(&dlg);
    lay->setContentsMargins(16, 16, 16, 16);
    lay->setSpacing(8);

    auto* info = new QLabel(QStringLiteral("Log in with your Crumblt account."), &dlg);
    lay->addWidget(info);
    auto* hint = new QLabel(QStringLiteral("Same account as the website and client. Your login is remembered on this PC."), &dlg);
    hint->setObjectName(QStringLiteral("cardHint"));
    hint->setWordWrap(true);
    lay->addWidget(hint);

    auto* form = new QFormLayout();
    form->setSpacing(8);
    auto* emailEdit = new QLineEdit(&dlg);
    emailEdit->setPlaceholderText(QStringLiteral("Email or username"));
    auto* pwEdit = new QLineEdit(&dlg);
    pwEdit->setEchoMode(QLineEdit::Password);
    pwEdit->setPlaceholderText(QStringLiteral("Password"));
    form->addRow(QStringLiteral("Email or username:"), emailEdit);
    form->addRow(QStringLiteral("Password:"), pwEdit);
    lay->addLayout(form);

    auto* msgLabel = new QLabel(&dlg);
    msgLabel->setObjectName(QStringLiteral("warningText"));
    msgLabel->setWordWrap(true);
    msgLabel->hide();
    lay->addWidget(msgLabel);

    auto* box = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    lay->addWidget(box);
    auto* okBtn = box->button(QDialogButtonBox::Ok);
    okBtn->setText(QStringLiteral("Log In"));
    applyAccentButton(okBtn);
    connect(box, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    connect(okBtn, &QPushButton::clicked, &dlg, [&]() {
        crumblt::studio_publish::AccountInfo info2;
        std::string error;
        if (crumblt::studio_publish::sign_in_account(ss(emailEdit->text().trimmed()), ss(pwEdit->text()), info2, error)) {
            project.account_signed_in = true;
            project.account_email = info2.email;
            project.account_username = info2.username;
            project.account_display_name = info2.display_name;
            project.account_user_id = info2.user_id;
            pwEdit->clear();
            project.status_message = "Signed in as " + crumblt::studio_publish::account_face_name(info2);
            dlg.accept();
        } else {
            msgLabel->setText(QStringLiteral("Login failed: %1").arg(qs(error)));
            msgLabel->show();
        }
    });
    connect(emailEdit, &QLineEdit::returnPressed, okBtn, &QPushButton::click);
    connect(pwEdit, &QLineEdit::returnPressed, okBtn, &QPushButton::click);

    if (dlg.exec() == QDialog::Accepted) {
        syncActionStates();
        setStatus(project.status_message);
        console.info(project.status_message);
    }
}

void StudioWindow::actionLogout() {
    crumblt::studio_publish::sign_out_account();
    project.account_signed_in = false;
    project.account_email.clear();
    project.account_username.clear();
    project.account_display_name.clear();
    project.account_user_id.clear();
    project.status_message = "Signed out. Publishing will use a guest identity.";
    syncActionStates();
    setStatus(project.status_message);
    console.info(project.status_message);
}

void StudioWindow::actionPublish() {
    if (session.is_playing.load()) { setStatus("Stop Play Mode before publishing."); return; }

    QDialog dlg(this);
    dlg.setWindowTitle(QStringLiteral("Publish Room"));
    dlg.setMinimumWidth(540);
    auto* lay = new QVBoxLayout(&dlg);
    lay->setContentsMargins(16, 16, 16, 16);
    lay->setSpacing(8);

    auto* info = new QLabel(QStringLiteral("Upload the current room to the supervisor."), &dlg);
    lay->addWidget(info);
    auto* hint = new QLabel(QStringLiteral("Sends the same room JSON as a local save. Your name on the room comes from your signed-in account when available, otherwise a guest identity."), &dlg);
    hint->setObjectName(QStringLiteral("cardHint"));
    hint->setWordWrap(true);
    lay->addWidget(hint);

    auto* form = new QFormLayout();
    form->setSpacing(8);
    const std::string supDefault = project.supervisor_url_buffer[0] ? std::string(project.supervisor_url_buffer)
                                                                    : std::string(crumblt::io::kDefaultSupervisorUrl);
    auto* urlEdit = new QLineEdit(qs(supDefault), &dlg);
    auto* nameEdit = new QLineEdit(qs(project.room_name), &dlg);
    auto* bearerEdit = new QLineEdit(qs(project.bearer_buffer), &dlg);
    bearerEdit->setEchoMode(QLineEdit::Password);
    bearerEdit->setPlaceholderText(QStringLiteral("Optional"));
    form->addRow(QStringLiteral("Supervisor URL:"), urlEdit);
    form->addRow(QStringLiteral("Room name:"), nameEdit);
    form->addRow(QStringLiteral("Bearer token (optional):"), bearerEdit);
    lay->addLayout(form);

    const QString who = project.account_signed_in
        ? (project.account_display_name.empty()
            ? (project.account_username.empty() ? qs(project.account_email) : QStringLiteral("@") + qs(project.account_username))
            : qs(project.account_display_name))
        : QString();
    auto* accountNote = new QLabel(project.account_signed_in
        ? QStringLiteral("Signed in as %1 - rooms you publish will be yours.").arg(who)
        : QStringLiteral("Not signed in - publishing as a guest. Log in from File > Log In... to own your rooms."), &dlg);
    accountNote->setObjectName(QStringLiteral("cardHint"));
    accountNote->setWordWrap(true);
    lay->addWidget(accountNote);

    auto* useAccount = new QCheckBox(QStringLiteral("Use my signed-in account when available"), &dlg);
    useAccount->setChecked(project.publish_use_account);
    lay->addWidget(useAccount);

    auto* msgLabel = new QLabel(&dlg);
    msgLabel->setObjectName(QStringLiteral("entityMeta"));
    msgLabel->setWordWrap(true);
    msgLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    msgLabel->hide();
    lay->addWidget(msgLabel);

    auto* box = new QDialogButtonBox(&dlg);
    auto* uploadBtn = box->addButton(QStringLiteral("Upload Room"), QDialogButtonBox::AcceptRole);
    applyAccentButton(uploadBtn);
    box->addButton(QStringLiteral("Close"), QDialogButtonBox::RejectRole);
    lay->addWidget(box);
    connect(box, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    connect(uploadBtn, &QPushButton::clicked, &dlg, [&]() {
        const std::string room_name = ss(nameEdit->text());
        const std::string supervisor_url = ss(urlEdit->text().trimmed());
        const std::string bearer = ss(bearerEdit->text());
        const bool use_acc = useAccount->isChecked();
        project.publish_use_account = use_acc;
        std::snprintf(project.supervisor_url_buffer, sizeof(project.supervisor_url_buffer), "%s", supervisor_url.c_str());
        std::snprintf(project.publish_room_name_buffer, sizeof(project.publish_room_name_buffer), "%s", room_name.c_str());
        if (room_name.empty()) {
            msgLabel->setText(QStringLiteral("Enter a room name."));
            msgLabel->show();
            return;
        }
        if (supervisor_url.empty()) {
            msgLabel->setText(QStringLiteral("Enter the supervisor URL."));
            msgLabel->show();
            return;
        }
        msgLabel->setText(QStringLiteral("Uploading..."));
        msgLabel->show();
        uploadBtn->setEnabled(false);
        QApplication::setOverrideCursor(Qt::WaitCursor);
        const std::string room_json = crumblt::studio_publish::serialize_room_json(registry, room_name);
        std::string room_id, uploader, error, listing_note;
        const bool ok = crumblt::studio_publish::upload_room_json(supervisor_url, room_name, room_json, bearer, use_acc,
                                                                  "", "", room_id, uploader, error, &listing_note);
        QApplication::restoreOverrideCursor();
        uploadBtn->setEnabled(true);
        if (ok) {
            const QString msg = QStringLiteral("Uploaded! Room ID: %1%2%3")
                .arg(qs(room_id))
                .arg(uploader.empty() ? QString() : QStringLiteral(" (by %1)").arg(qs(uploader)))
                .arg(listing_note.empty() ? QString() : QStringLiteral("\n") + qs(listing_note));
            msgLabel->setText(msg);
            project.publish_message = ss(msg);
            project.status_message = project.publish_message;
            setStatus(project.status_message);
            console.info(project.status_message);
        } else {
            msgLabel->setText(QStringLiteral("Upload failed: %1").arg(qs(error)));
            console.error("Publish failed: " + error);
        }
    });
    dlg.exec();
}

void StudioWindow::actionControls() {
    QDialog dlg(this);
    dlg.setWindowTitle(QStringLiteral("Controls"));
    dlg.setMinimumWidth(520);
    auto* lay = new QVBoxLayout(&dlg);
    lay->setContentsMargins(18, 16, 18, 14);
    lay->setSpacing(10);

    auto* title = new QLabel(QStringLiteral("Controls"), &dlg);
    title->setObjectName(QStringLiteral("entityTitle"));
    lay->addWidget(title);
    auto* sub = new QLabel(QStringLiteral("Reference only. Controls are currently fixed."), &dlg);
    sub->setObjectName(QStringLiteral("cardHint"));
    lay->addWidget(sub);

    auto* card = new QFrame(&dlg);
    card->setObjectName(QStringLiteral("card"));
    auto* cardLay = new QVBoxLayout(card);
    cardLay->setContentsMargins(14, 12, 14, 12);
    auto* grid = new QFormLayout();
    grid->setSpacing(7);
    auto addRow = [&](const QString& k, const QString& v) {
        auto* kl = new QLabel(k, card);
        kl->setObjectName(QStringLiteral("cardTitle"));
        auto* vl = new QLabel(v, card);
        vl->setWordWrap(true);
        grid->addRow(kl, vl);
    };
    addRow(QStringLiteral("Viewport"), QStringLiteral("RMB drag look  ·  MMB drag pan  ·  Wheel zoom"));
    addRow(QStringLiteral("Edit move"), QStringLiteral("W A S D move  ·  Space / Shift up / down"));
    addRow(QStringLiteral("Play Mode"), QStringLiteral("W A S D move  ·  Space jump  ·  F5 to stop"));
    addRow(QStringLiteral("Focus"), QStringLiteral("F centers the camera on the selection"));
    addRow(QStringLiteral("Gizmo"), QStringLiteral("1 Move  ·  2 Rotate  ·  3 Scale  ·  Ctrl snaps while dragging"));
    addRow(QStringLiteral("Select"), QStringLiteral("Left click entity or gizmo handle  ·  double-click a Script to edit"));
    addRow(QStringLiteral("Console"), QStringLiteral("` or F12 toggles  ·  Tab completes  ·  Up/Down history"));
    addRow(QStringLiteral("Project"), QStringLiteral("Ctrl+N new  ·  Ctrl+O open  ·  Ctrl+S save  ·  Ctrl+Shift+S save as  ·  Ctrl+I import  ·  Ctrl+D duplicate"));
    cardLay->addLayout(grid);
    lay->addWidget(card);

    auto* box = new QDialogButtonBox(QDialogButtonBox::Close, &dlg);
    connect(box, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    lay->addWidget(box);
    dlg.exec();
}

void StudioWindow::actionAbout() {
    QMessageBox::about(this, QStringLiteral("About Crumblt Studio"),
        QStringLiteral("<h3>Crumblt Studio</h3>"
                       "<p>Version %1</p>"
                       "<p>Room editor for the Crumblt platform: ECS scene editing, PBR/software ray-traced "
                       "viewport, WASM + Luau scripting and embedded Play Mode server.</p>"
                       "<p>This build uses the Qt %2 Widgets shell.</p>"
                       "<p>Licensed under PolyForm Noncommercial 1.0.0.</p>")
            .arg(QString::fromLatin1(crumblt::studio_project::kStudioVersion), QString::fromLatin1(qVersion())));
}

void StudioWindow::actionQuit() {
    close();
}

// ---------------------------------------------------------------------------
// Scene commands
// ---------------------------------------------------------------------------
entt::entity StudioWindow::addPart(const std::string& service, uint32_t parentId, const std::string& parentLabel, bool startRename) {
    if (session.is_playing.load()) return entt::null;
    const std::string svc = crumblt::ecs::canonical_service_name(service.empty() ? std::string("Workspace") : service);
    const float sx = std::round(camera.target.x);
    const float sz = std::round(camera.target.z);
    entt::entity created = create_part(registry, next_entity_name(registry), crumblt::math::Vec3{sx, 0.5f, sz}, svc);
    if (!parentLabel.empty()) {
        std::string err;
        if (!set_entity_parent(registry, created, parentId, err)) {
            delete_entity(registry, created);
            setStatus("Add Part rejected: " + err);
            return entt::null;
        }
    }
    const std::string disp = crumblt::ecs::service_display_name(svc);
    project.selected_service.clear();
    project.atmosphere_selected = false;
    markDirty(parentLabel.empty() ? ("Added Part to " + disp + " (" + svc + ")")
                                  : ("Added Part under " + parentLabel));
    selectEntity(created, true);
    afterSceneChanged(true, false);
    setStatus(project.status_message);
    if (startRename) startRenameSelected();
    return created;
}

entt::entity StudioWindow::addLight(const std::string& service, uint32_t parentId, const std::string& parentLabel) {
    if (session.is_playing.load()) return entt::null;
    const std::string svc = crumblt::ecs::canonical_service_name(service.empty() ? std::string("Workspace") : service);
    const float sx = std::round(camera.target.x);
    const float sz = std::round(camera.target.z);
    const crumblt::math::Vec3 pos{sx, 2.5f, sz};
    crumblt::math::Vec3 d{camera.target.x - pos.x, camera.target.y - pos.y, camera.target.z - pos.z};
    const float len = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
    crumblt::math::Quat rot{};
    if (len > 1e-4f) {
        d.x /= len; d.y /= len; d.z /= len;
        const float pitch = std::asin(std::max(-1.0f, std::min(1.0f, d.y))) * 57.2957795f;
        const float yaw = std::atan2(-d.x, -d.z) * 57.2957795f;
        rot = euler_deg_to_quat(crumblt::math::Vec3{pitch, yaw, 0.0f});
    }
    entt::entity created = create_light(registry, "Light", pos, svc, rot);
    if (!parentLabel.empty()) {
        std::string err;
        if (!set_entity_parent(registry, created, parentId, err)) {
            delete_entity(registry, created);
            setStatus("Add Light rejected: " + err);
            return entt::null;
        }
    }
    const std::string disp = crumblt::ecs::service_display_name(svc);
    project.selected_service.clear();
    project.atmosphere_selected = false;
    markDirty(parentLabel.empty() ? ("Added Light to " + disp + " (no physical body; position + aim are on its Transform)")
                                  : ("Added Light under " + parentLabel));
    selectEntity(created, true);
    afterSceneChanged(true, false);
    setStatus(project.status_message);
    return created;
}

entt::entity StudioWindow::addSun(const std::string& service, uint32_t parentId, const std::string& parentLabel) {
    if (session.is_playing.load()) return entt::null;
    const std::string svc = crumblt::ecs::canonical_service_name(service.empty() ? std::string("Lighting") : service);
    entt::entity created = create_sun(registry, "Sun", svc);
    if (!parentLabel.empty()) {
        std::string err;
        if (!set_entity_parent(registry, created, parentId, err)) {
            delete_entity(registry, created);
            setStatus("Add Sun rejected: " + err);
            return entt::null;
        }
    }
    const std::string disp = crumblt::ecs::service_display_name(svc);
    project.selected_service.clear();
    project.atmosphere_selected = false;
    markDirty(parentLabel.empty() ? ("Added Sun to " + disp + " (" + svc + ") (edit Direction in Inspector)")
                                  : ("Added Sun under " + parentLabel));
    selectEntity(created, true);
    afterSceneChanged(true, false);
    setStatus(project.status_message);
    return created;
}

entt::entity StudioWindow::addPostEffect(const std::string& service, const std::string& kind, uint32_t parentId, const std::string& parentLabel) {
    if (session.is_playing.load()) return entt::null;
    const std::string svc = crumblt::ecs::canonical_service_name(service.empty() ? std::string("Lighting") : service);
    const std::string display = kind == "colorgrade" ? "Color Grade" : (kind == "vignette" ? "Vignette" : (kind == "grayscale" ? "Grayscale" : (kind == "invert" ? "Invert" : "Fog")));
    entt::entity created = create_post_effect(registry, display, kind, svc);
    if (!parentLabel.empty()) {
        std::string err;
        if (!set_entity_parent(registry, created, parentId, err)) {
            delete_entity(registry, created);
            setStatus("Add Post FX rejected: " + err);
            return entt::null;
        }
    }
    const std::string svcDisp = crumblt::ecs::service_display_name(svc);
    project.selected_service.clear();
    project.atmosphere_selected = false;
    markDirty(parentLabel.empty() ? ("Added " + kind + " post effect to " + svcDisp + " (" + svc + ")")
                                  : ("Added " + kind + " post effect under " + parentLabel));
    selectEntity(created, true);
    afterSceneChanged(true, false);
    setStatus(project.status_message);
    return created;
}

entt::entity StudioWindow::addScript(const std::string& service, const std::string& runtime, const std::string& context, bool isModule, uint32_t parentId, const std::string& parentLabel) {
    if (session.is_playing.load()) return entt::null;
    const std::string svc = crumblt::ecs::canonical_service_name(service.empty() ? std::string("Workspace") : service);
    entt::entity created = create_script_entity(registry, next_entity_name(registry), svc, runtime, context, isModule);
    if (!parentLabel.empty()) {
        std::string err;
        if (!set_entity_parent(registry, created, parentId, err)) {
            delete_entity(registry, created);
            setStatus(std::string("Add ") + runtime + " script rejected: " + err);
            return entt::null;
        }
    }
    const std::string kind = isModule ? "ModuleScript" : "Script";
    const std::string disp = crumblt::ecs::service_display_name(svc);
    project.selected_service.clear();
    project.atmosphere_selected = false;
    markDirty(parentLabel.empty() ? ("Added " + runtime + " " + context + " " + kind + " to " + disp + " (" + svc + ")")
                                  : ("Added " + runtime + " " + context + " " + kind + " under " + parentLabel));
    selectEntity(created, true);
    afterSceneChanged(true, false);
    setStatus(project.status_message);
    openScriptEditor(created);
    return created;
}

void StudioWindow::duplicateSelected() {
    if (session.is_playing.load()) return;
    if (selected_entity == entt::null || !registry.valid(selected_entity)) {
        setStatus("Select an entity to duplicate.");
        return;
    }
    entt::entity copy = duplicate_entity(registry, selected_entity);
    if (copy == entt::null) { setStatus("Duplicate failed."); return; }
    project.selected_service.clear();
    project.atmosphere_selected = false;
    markDirty("Duplicated " + crumblt::studio_scene::entity_display_name(registry, copy));
    selectEntity(copy, true);
    afterSceneChanged(true, false);
    setStatus(project.status_message);
}

void StudioWindow::deleteSelected() {
    if (session.is_playing.load()) return;
    if (selected_entity == entt::null || !registry.valid(selected_entity)) {
        if (!project.selected_service.empty()) {
            const std::string disp = crumblt::ecs::service_display_name(project.selected_service);
            setStatus(disp + " (" + project.selected_service + ") is a built-in service and cannot be deleted.");
        } else {
            setStatus("Nothing selected to delete.");
        }
        return;
    }
    const std::string name = crumblt::studio_scene::entity_display_name(registry, selected_entity);
    if (edit_script_entity_ == selected_entity) {
        edit_script_entity_ = entt::null;
        script_feedback_.clear();
    }
    delete_entity(registry, selected_entity);
    selected_entity = entt::null;
    hovered_entity = entt::null;
    markDirty("Deleted " + name);
    afterSceneChanged(true, true);
    refreshScriptEditor();
    setStatus(project.status_message);
}

void StudioWindow::startRenameSelected() {
    if (session.is_playing.load()) return;
    if (selected_entity == entt::null || !registry.valid(selected_entity)) {
        if (!project.selected_service.empty()) {
            const std::string disp = crumblt::ecs::service_display_name(project.selected_service);
            setStatus(disp + " (" + project.selected_service + ") is a built-in service; its name is fixed.");
        }
        return;
    }
    const std::string before = crumblt::studio_scene::entity_display_name(registry, selected_entity);
    bool ok = false;
    const QString text = QInputDialog::getText(this, QStringLiteral("Rename Entity"), QStringLiteral("Entity name:"),
                                               QLineEdit::Normal, qs(before), &ok);
    if (!ok) return;
    const std::string clean = crumblt::studio_scene::sanitize_entity_name(ss(text));
    if (clean.empty() || clean == before) return;
    rename_entity(registry, selected_entity, clean);
    markDirty("Renamed " + before + " to " + clean);
    afterSceneChanged(true, false);
    refreshScriptEditor();
    setStatus(project.status_message);
}

// ---------------------------------------------------------------------------
// Play Mode
// ---------------------------------------------------------------------------
void StudioWindow::startPlay() {
    if (session.is_playing.load()) return;
    if (!g_enet_ready) {
        setStatus("Play Mode unavailable: ENet failed to initialize.");
        console.error("Play Mode unavailable: ENet failed to initialize.");
        return;
    }

    // Shared spawn: the embedded server seeds the Play avatar at
    // (0, kPlayerGroundY, 4). Put the camera/player there too, keeping the
    // current look direction so Play starts facing where the editor looked.
    const crumblt::math::Vec3 spawn(0.0f, crumblt::physics::kPlayerGroundY, 4.0f);
    const crumblt::math::Vec3 look = camera.target - camera.pos;
    const crumblt::math::Vec3 dir = look.length() > 1e-4f ? look.normalized() : crumblt::math::Vec3(0.0f, 0.0f, -1.0f);
    camera.pos = spawn;
    camera.target = spawn + dir * 4.0f;
    prev_jump_down_ = false;

    crumblt::studio_play::start_play_mode(session, registry);
    if (!session.is_playing.load()) {
        setStatus("Play Mode failed to start (see console).");
        console.error("Play Mode failed to start.");
        return;
    }
    session.play_render_pos = camera.pos;
    session.play_render_pos_init = true;
    play_scene_sig_ = 0;

    if (viewport_) {
        viewport_->clearKeys();
        viewport_->setFocus();
        viewport_->update();
    }
    act_play_->setText(QStringLiteral("Stop"));
    act_reload_scripts_->setEnabled(true);
    status_play_->setText(QStringLiteral("PLAY MODE"));
    status_play_->setProperty("playing", true);
    if (status_play_->style()) { status_play_->style()->unpolish(status_play_); status_play_->style()->polish(status_play_); }
    if (viewport_play_badge_) viewport_play_badge_->show();
    if (status_hint_) status_hint_->setText(QStringLiteral("WASD move  ·  Space jump  ·  RMB look  ·  F5 stop"));
    updateWindowTitle();
    refreshHierarchy();
    refreshInspector();
    syncActionStates();
    console.info("Play Mode started (embedded server on port " + std::to_string(session.port) + ").");
    setStatus("Play Mode active - F5 or Stop returns to editing.");
}

void StudioWindow::stopPlay() {
    if (!session.is_playing.load() && !session.client_host && !session.server_thread.joinable()) return;
    crumblt::studio_play::stop_play_mode(session, &registry);
    if (selected_entity != entt::null && !registry.valid(selected_entity)) selected_entity = entt::null;
    if (edit_script_entity_ != entt::null && (!registry.valid(edit_script_entity_) || !registry.try_get<crumblt::ecs::Script>(edit_script_entity_))) {
        edit_script_entity_ = entt::null;
    }
    hovered_entity = entt::null;
    play_scene_sig_ = 0;
    if (viewport_) {
        viewport_->clearKeys();
        viewport_->setFocus();
    }
    act_play_->setText(QStringLiteral("Play"));
    act_reload_scripts_->setEnabled(false);
    status_play_->setText(QStringLiteral("EDIT"));
    status_play_->setProperty("playing", false);
    if (status_play_->style()) { status_play_->style()->unpolish(status_play_); status_play_->style()->polish(status_play_); }
    if (viewport_play_badge_) viewport_play_badge_->hide();
    if (status_hint_) status_hint_->setText(QStringLiteral("RMB look  ·  MMB pan  ·  Wheel zoom  ·  WASD move  ·  F focus"));
    updateWindowTitle();
    afterSceneChanged(true, true);
    refreshScriptEditor();
    setStatus("Play Mode stopped. Scene restored to the edit state.");
    console.info("Play Mode stopped. Scene restored to the edit state.");
}

void StudioWindow::stepPlayMovement(float dt) {
    if (!viewport_) return;
    const bool ctrl = (QApplication::keyboardModifiers() & Qt::ControlModifier);
    const auto down = [this](int key) { return viewport_->isKeyDown(key); };
    crumblt::math::Vec3 play_move(0.0f, 0.0f, 0.0f);
    bool play_jump_pressed = false;
    if (!ctrl) {
        const crumblt::math::Vec3 look = (camera.target - camera.pos).normalized();
        crumblt::math::Vec3 flat_forward(look.x, 0.0f, look.z);
        if (flat_forward.length() < 1e-4f) flat_forward = crumblt::math::Vec3(0.0f, 0.0f, -1.0f);
        flat_forward = flat_forward.normalized();
        crumblt::math::Vec3 flat_right = crumblt::studio_scene::cross3(flat_forward, crumblt::math::Vec3(0.0f, 1.0f, 0.0f));
        if (flat_right.length() < 1e-4f) flat_right = crumblt::math::Vec3(1.0f, 0.0f, 0.0f);
        flat_right = flat_right.normalized();

        crumblt::math::Vec3 move(0.0f, 0.0f, 0.0f);
        if (down(Qt::Key_W) || down(Qt::Key_Up)) move = move + flat_forward;
        if (down(Qt::Key_S) || down(Qt::Key_Down)) move = move - flat_forward;
        if (down(Qt::Key_D) || down(Qt::Key_Right)) move = move + flat_right;
        if (down(Qt::Key_A) || down(Qt::Key_Left)) move = move - flat_right;
        play_move = move;
        play_jump_pressed = down(Qt::Key_Space) && !prev_jump_down_;
    }
    prev_jump_down_ = down(Qt::Key_Space);

    const crumblt::math::Vec3 horizontal_delta = play_move.length() > 0.0001f
        ? play_move * (camera.speed * dt)
        : crumblt::math::Vec3(0.0f, 0.0f, 0.0f);
    const crumblt::math::Vec3 old_pos = camera.pos;
    const crumblt::math::Vec3 gravity = crumblt::physics::world_gravity(registry);
    const auto colliders = crumblt::physics::collect_static_colliders(registry);
    crumblt::physics::step_player(session.player_body, camera.pos, gravity, dt,
                                  play_jump_pressed, colliders, horizontal_delta);
    if (!session.play_render_pos_init || (camera.pos - session.play_render_pos).length() > 4.0f) {
        session.play_render_pos = camera.pos;
        session.play_render_pos_init = true;
    } else {
        session.play_render_pos = crumblt::physics::smooth_damp_position(session.play_render_pos, camera.pos, dt);
    }
    crumblt::studio_play::sync_local_play_avatar(registry, session, session.play_render_pos);
    const crumblt::math::Vec3 gravity_delta = camera.pos - old_pos;
    const bool camera_moved = gravity_delta.length() > 0.0001f || play_jump_pressed || horizontal_delta.length() > 0.0001f;
    if (gravity_delta.length() > 0.0001f) camera.target = camera.target + gravity_delta;
    if (camera_moved && session.client_host && session.server_peer) {
        const uint64_t input_seq = ++session.play_input_seq;
        const int64_t sent_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const crumblt::math::Vec3 actual_delta(old_pos.x == camera.pos.x ? 0.0f : (camera.pos.x - old_pos.x), 0.0f, camera.pos.z - old_pos.z);
        session.play_pending_inputs.push_back(
            PlaySession::PlayPendingInput{input_seq, actual_delta, play_jump_pressed, dt, session.player_body});
        if (session.play_pending_inputs.size() > 512) session.play_pending_inputs.pop_front();
        std::ostringstream msg;
        msg << "{\"type\":\"player_input\",\"position\":[" << camera.pos.x << "," << camera.pos.y << "," << camera.pos.z << "]";
        msg << ",\"seq\":" << input_seq << ",\"sent_ms\":" << sent_ms;
        msg << ",\"move_delta\":[" << actual_delta.x << "," << actual_delta.z << "]";
        if (play_jump_pressed) msg << ",\"jump\":true";
        msg << "}";
        std::string payload = msg.str();
        ENetPacket* packet = enet_packet_create(payload.data(), payload.size() + 1, ENET_PACKET_FLAG_RELIABLE);
        enet_peer_send(session.server_peer, 0, packet);
        enet_host_flush(session.client_host);
    }
}

void StudioWindow::servicePlayNetwork(float /*dt*/) {
    if (!session.is_playing.load() || !session.client_host) return;
    ENetEvent net_ev;
    bool scene_changed = false;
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
                    const std::string event_payload_json = event_payload ? event_payload->dump() : std::string("{}");
                    if (session.client_scripts && !event_name.empty()) {
                        session.client_scripts->dispatch_event(event_name, event_payload_json);
                    }
                    handled_script_event = true;
                }
            }
            crumblt::WorldSnapshot incoming_snap;
            if (!handled_script_event && crumblt::WorldSnapshot::from_json(payload, incoming_snap)) {
                bool have_auth = false;
                crumblt::math::Vec3 auth_pos{};
                for (const auto& e : incoming_snap.entities) {
                    if (e.id == session.my_avatar_id && e.has_transform) {
                        have_auth = true;
                        auth_pos = e.transform.position;
                    }
                }
                crumblt::studio_play::push_play_interp_transform(session, incoming_snap, std::chrono::steady_clock::now());
                {
                    std::unordered_set<uint32_t> preserved = session.preserved_play_entity_ids;
                    if (session.client_scripts) {
                        auto local_ids = session.client_scripts->local_entity_ids();
                        preserved.insert(local_ids.begin(), local_ids.end());
                    }
                    if (preserved.empty()) incoming_snap.apply_to(registry);
                    else incoming_snap.apply_to_preserving_server_only(registry, preserved);
                }
                crumblt::studio_play::sync_play_client_scripts(session, registry, incoming_snap);
                if (have_auth) {
                    crumblt::WorldSnapshot auth_snap = incoming_snap;
                    for (auto& e : auth_snap.entities) {
                        if (e.id == session.my_avatar_id) e.transform.position = auth_pos;
                    }
                    crumblt::studio_play::reconcile_play_camera(session, camera, registry, auth_snap);
                    crumblt::studio_play::sync_local_play_avatar(registry, session, camera.pos);
                }
                scene_changed = true;
            }
        }
    }
    if (scene_changed) {
        if (selected_entity != entt::null && !registry.valid(selected_entity)) selected_entity = entt::null;
        if (edit_script_entity_ != entt::null && (!registry.valid(edit_script_entity_) || !registry.try_get<crumblt::ecs::Script>(edit_script_entity_))) {
            edit_script_entity_ = entt::null;
        }
        const size_t sig = playTopologySignature(registry);
        if (sig != play_scene_sig_) {
            play_scene_sig_ = sig;
            refreshHierarchy();
            refreshInspector();
        }
    }
}

void StudioWindow::tick() {
    const qint64 now_ns = clock_.nsecsElapsed();
    float dt = static_cast<float>((now_ns - last_tick_ns_) / 1e9);
    last_tick_ns_ = now_ns;
    if (dt <= 0.0f) dt = 0.001f;
    if (dt > 0.1f) dt = 0.1f;
    ++frame_count_;

    if (session.is_playing.load()) {
        stepPlayMovement(dt);
        servicePlayNetwork(dt);
        console.drain_play_luau_output();
        crumblt::studio_play::tick_play_client_scripts(session, static_cast<double>(dt));
    } else if (viewport_ && viewport_->hasFocus()) {
        const bool ctrl = (QApplication::keyboardModifiers() & Qt::ControlModifier);
        if (!ctrl) {
            const auto down = [this](int key) { return viewport_->isKeyDown(key); };
            const crumblt::math::Vec3 look = (camera.target - camera.pos).normalized();
            crumblt::math::Vec3 flat_forward(look.x, 0.0f, look.z);
            if (flat_forward.length() < 1e-4f) flat_forward = crumblt::math::Vec3(0.0f, 0.0f, -1.0f);
            flat_forward = flat_forward.normalized();
            crumblt::math::Vec3 flat_right = crumblt::studio_scene::cross3(flat_forward, crumblt::math::Vec3(0.0f, 1.0f, 0.0f));
            if (flat_right.length() < 1e-4f) flat_right = crumblt::math::Vec3(1.0f, 0.0f, 0.0f);
            flat_right = flat_right.normalized();
            crumblt::math::Vec3 move(0.0f, 0.0f, 0.0f);
            if (down(Qt::Key_W) || down(Qt::Key_Up)) move = move + flat_forward;
            if (down(Qt::Key_S) || down(Qt::Key_Down)) move = move - flat_forward;
            if (down(Qt::Key_D) || down(Qt::Key_Right)) move = move + flat_right;
            if (down(Qt::Key_A) || down(Qt::Key_Left)) move = move - flat_right;
            if (down(Qt::Key_Space)) move.y += 1.0f;
            if (down(Qt::Key_Shift)) move.y -= 1.0f;
            if (move.length() > 0.0001f) {
                const crumblt::math::Vec3 delta = move * (camera.speed * dt);
                camera.pos = camera.pos + delta;
                camera.target = camera.target + delta;
                if (down(Qt::Key_Shift)) {
                    camera.pos.y = std::max(0.5f, camera.pos.y);
                    camera.target.y = std::max(0.0f, camera.target.y);
                }
            }
        }
    }

    console.update_frame(dt, frame_count_, g_last_draw_calls);
    syncConsole();

    if (status_fps_) {
        status_fps_->setText(QStringLiteral("%1 FPS  ·  %2 ms").arg(console.fps, 0, 'f', 0).arg(console.frame_ms, 0, 'f', 1));
    }
    if (status_camera_) {
        status_camera_->setText(QStringLiteral("Camera %1, %2, %3").arg(camera.pos.x, 0, 'f', 1).arg(camera.pos.y, 0, 'f', 1).arg(camera.pos.z, 0, 'f', 1));
    }
    if (viewport_camera_label_) {
        viewport_camera_label_->setText(QStringLiteral("Pos %1, %2, %3").arg(camera.pos.x, 0, 'f', 1).arg(camera.pos.y, 0, 'f', 1).arg(camera.pos.z, 0, 'f', 1));
    }
    if (viewport_) viewport_->update();

    if (duration_seconds_ > 0 && clock_.elapsed() >= static_cast<qint64>(duration_seconds_) * 1000) {
        std::cout << "[Studio] Duration limit reached (" << duration_seconds_ << "s). Exiting loop...\n";
        closing_ = true;
        close();
        return;
    }
    if (max_frames_ > 0 && frame_count_ >= max_frames_) {
        std::cout << "[Studio] Frame limit reached (" << max_frames_ << " frames). Exiting loop...\n";
        closing_ = true;
        close();
        return;
    }
}
