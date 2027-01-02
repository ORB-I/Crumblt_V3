#pragma once
// Qt 6 Widgets shell for Crumblt Studio. It owns the edit/play loop while the
// scene, renderer, project, console, publish and play logic stay in the shared
// studio_* modules.
#include <QMainWindow>
#include <QOpenGLWidget>
#include <QPoint>
#include <QPointF>
#include <QSet>
#include <QString>
#include <QElapsedTimer>
#include <QListWidget>
#include <functional>
#include <memory>
#include <vector>

#include "studio_all.hpp"
#include "crumblt/core/ecs/component_schema.hpp"
#include "crumblt/core/ecs/entity_class.hpp"
#include "crumblt/core/studio_plugins.hpp"

class QAction;
class QDragEnterEvent;
class QFrame;
class QSplitter;
class StudioHelpWindow;
class ScriptCodeEditor;
class GuiPreviewWidget;
class QStackedWidget;
class QDropEvent;
class QCheckBox;
class QComboBox;
class QDockWidget;
class QDoubleSpinBox;
class QFormLayout;
class QLabel;
class QLineEdit;
class QMenu;
class QPlainTextEdit;
class QPushButton;
class QScrollArea;
class QTabWidget;
class QTextEdit;
class QTimer;
class QToolBar;
class QToolButton;
class QTreeWidget;
class QTreeWidgetItem;
class QVBoxLayout;
class QWidget;

struct StudioWindow;

// QListWidget that exports the "application/x-crumblt-asset" mime type the
// viewport accepts for drag-and-drop placement / texture assignment.
class AssetListWidget : public QListWidget {
    Q_OBJECT
public:
    explicit AssetListWidget(const QString& kind, QWidget* parent = nullptr)
        : QListWidget(parent), asset_kind_(kind) {}

protected:
    QMimeData* mimeData(const QList<QListWidgetItem*>& items) const override;

private:
    QString asset_kind_;
};

// Immediate-mode OpenGL viewport inside a QOpenGLWidget. Camera input,
// picking, drag/drop placement and a small OpenGL transform gizmo live here.
class ViewportWidget : public QOpenGLWidget {
    Q_OBJECT
public:
    explicit ViewportWidget(StudioWindow* owner, QWidget* parent = nullptr);

    bool isKeyDown(int key) const { return keys_.contains(key); }
    void clearKeys() { keys_.clear(); }
    void focusSelection();
    float gizmoHandleSizePx() const;

protected:
    void initializeGL() override;
    void resizeGL(int w, int h) override;
    void paintGL() override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void keyReleaseEvent(QKeyEvent* event) override;
    void focusOutEvent(QFocusEvent* event) override;
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dragMoveEvent(QDragMoveEvent* event) override;
    void dropEvent(QDropEvent* event) override;

private:
    enum class DragMode { None, FreeLook, Pan, GizmoTranslate, GizmoRotate, GizmoScale };

    void drawGizmo();
    void gizmoWorldAxes(crumblt::math::Vec3 axes[3], crumblt::math::Vec3& origin, float& pixelLen) const;
    bool projectPoint(const crumblt::math::Vec3& world, QPointF& out) const;
    int hitTestGizmo(const QPointF& pos) const;
    float ringDistance(const QPointF& pos, const crumblt::math::Vec3& origin,
                       const crumblt::math::Vec3& axis, float worldLen) const;
    entt::entity pickAt(const QPointF& pos);
    void beginGizmoDrag(int axis, DragMode mode, const QPointF& pos);
    void updateGizmoDrag(const QPointF& pos);
    void endCameraDrag();
    void updateHover(const QPointF& pos);

    StudioWindow* owner_ = nullptr;
    QSet<int> keys_;
    DragMode drag_ = DragMode::None;
    int drag_axis_ = -1;
    int hover_axis_ = -1;
    QPointF drag_start_mouse_;
    QPointF last_mouse_;
    bool mouse_tracking_valid_ = false;
    // Gizmo drag snapshot.
    crumblt::math::Vec3 drag_start_pos_;
    crumblt::math::Quat drag_start_rot_;
    crumblt::math::Vec3 drag_start_scale_;
    crumblt::math::Vec3 drag_start_bounds_min_;
    crumblt::math::Vec3 drag_start_bounds_max_;
    crumblt::math::Vec3 drag_axis_world_;
    float drag_axis_len_ = 1.0f;
    QPointF drag_axis_screen_origin_;
    QPointF drag_axis_screen_tip_;
    // Scale drags solve for the scale that keeps the grabbed face bead
    // pinned under the cursor, so resizing is linear with mouse movement.
    QPointF drag_scale_origin_screen_;
    QPointF drag_scale_dir_;
    QPointF drag_scale_grab_offset_;
    float drag_scale_handle_world_ = 0.0f;
    float drag_scale_anchor_world_ = 0.0f;
    bool drag_scale_tracks_handle_ = false;
    int gizmo_axis_index_ = 0;
    int gizmo_axis_sign_ = 1;
    crumblt::math::Vec3 hover_axis_cache_[3];
    float hover_len_cache_ = 1.0f;
    bool gl_ready_ = false;
};

struct StudioWindow : public QMainWindow {
    Q_OBJECT
public:
    StudioWindow(int durationSeconds = -1, int maxFrames = -1);
    ~StudioWindow() override;

    // Shared Studio state (constructed once; console keeps pointers to them).
    crumblt::Registry registry;
    AssetCache assets;
    entt::entity selected_entity = entt::null;
    entt::entity hovered_entity = entt::null;
    PlaySession session;
    Camera camera;
    ViewportRect viewport_rect;
    ProjectState project;
    GizmoState gizmo;
    DeveloperConsole console;
    AssetListing asset_listing;

    // Callbacks used by ViewportWidget and panels.
    void selectEntity(entt::entity entity, bool revealInTree = true);
    void selectService(const std::string& service, bool revealInTree = true);
    void clearSelection();
    void markDirty(const std::string& status = {});
    void afterSceneChanged(bool structureChanged, bool refreshInspectorNow = true);
    void setStatus(const std::string& message);
    void openScriptEditor(entt::entity entity);
    void refreshAssets();
    void placeModel(const std::string& path);
    void assignTexture(const std::string& path);
    void applyScriptAction(const QString& action);
    void openScriptingIde();
    void actionNewScript();
    void runActiveScript();
    void openHelp(const QString& topic = QString());
    void dispatchHelpAction(const QString& action);
    void actionCreateGuiWizard();
    void refreshGuiIssue();
    void actionCreatePlugin();
    void actionValidatePlugin();
    void actionExportPlugin();
    void actionInstallPlugin();
    QString friendlyError(const QString& raw, const QString& helpTopic = QString()) const;

    // Panel rebuilds.
    void refreshHierarchy();
    void refreshInspector();
    void refreshScriptEditor();
    void syncActionStates();
    void syncConsole();

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void closeEvent(QCloseEvent* event) override;
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dropEvent(QDropEvent* event) override;

private slots:
    void tick();

private:
    // One open script editor tab inside the central tab widget. Each tab owns
    // its editor widgets and feedback so several scripts can stay open.
    struct ScriptTab {
        entt::entity entity = entt::null;
        QWidget* page = nullptr;
        QLabel* header = nullptr;
        QLabel* warning = nullptr;
        QPlainTextEdit* edit = nullptr;
        QLabel* feedback_label = nullptr;
        QPushButton* feedback_help_btn = nullptr;
        QPushButton* save_btn = nullptr;
        QPushButton* validate_btn = nullptr;
        QPushButton* reload_btn = nullptr;
        QPushButton* run_btn = nullptr;
        QPushButton* stop_btn = nullptr;
        QPushButton* header_help_btn = nullptr;
        QString feedback;
        QString feedback_topic;
        bool feedback_error{false};
        bool started_play{false};
    };

    // Construction helpers (studio_qt_window.cpp).
    void buildStyle();
    void buildActions();
    void buildMenus();
    void buildToolbar();
    void buildDocks();
    void buildStatusBar();
    QWidget* buildViewportPanel();
    // Central editor tabs (studio_qt_panels.cpp).
    int findScriptTab(entt::entity entity) const;
    void closeScriptTab(int tabIndex);
    void closeAllScriptTabs();
    void onCurrentTabChanged(int tabIndex);
    void restoreRememberedAccount();
    void updateWindowTitle();

    // Project/dialog actions (studio_qt_window.cpp).
    void actionNewProject();
    void actionOpenProject();
    bool saveProjectTo(const std::string& path);
    void actionSaveProject();
    void actionSaveProjectAs();
    void actionImportAsset();
    void actionLogin();
    void actionLogout();
    void actionPublish();
    void actionControls();
    void actionAbout();
    void actionQuit();
    void actionNewScriptDialog();
    void showScriptHome();
    bool confirmDiscardChanges();

    // Scene commands (studio_qt_window.cpp).
    entt::entity addPart(const std::string& service, uint32_t parentId, const std::string& parentLabel, bool startRename);
    entt::entity addLight(const std::string& service, uint32_t parentId, const std::string& parentLabel);
    entt::entity addSun(const std::string& service, uint32_t parentId, const std::string& parentLabel);
    entt::entity addPostEffect(const std::string& service, const std::string& kind, uint32_t parentId, const std::string& parentLabel);
    entt::entity addScript(const std::string& service, const std::string& runtime, const std::string& context, bool isModule, uint32_t parentId, const std::string& parentLabel);
    void duplicateSelected();
    void deleteSelected();
    void startRenameSelected();

    // Inspector builders (studio_qt_panels.cpp).
    void buildEntityInspector(entt::entity entity, QVBoxLayout* layout);
    void buildAvatarInspectorCard(entt::entity entity, QVBoxLayout* layout, bool playing);
    void buildServiceInspector(const std::string& service, QVBoxLayout* layout);
    void addSchemaComponent(entt::entity entity, const crumblt::ecs::ComponentSchema& schema, void* comp, QVBoxLayout* layout);
    void addFieldRow(QFormLayout* form, const crumblt::ecs::FieldSchema& field, void* comp, entt::entity entity);
    void addWorkspaceServicePanel(QVBoxLayout* layout, const std::string& service);
    void addLightingServicePanel(QVBoxLayout* layout);
    void populateHierarchy();
    void populateAssets();

    // M5 GUI Editor dock (studio_qt_panels.cpp).
    void buildGuiDock();
    void refreshGuiTree();
    void refreshGuiInspector();
    void guiCommitChange(const std::string& status, bool rebuild_tree = false);
    void guiPushUndo();
    void guiRestoreDoc(const std::string& json);
    void guiUndo();
    void guiRedo();
    void guiAddElement(const std::string& cls_name);
    void guiDeleteSelected();
    void guiDuplicateSelected();
    void guiCopySelected();
    void guiPasteIntoSelected();
    void guiMoveSelected(int delta);
    void guiReparentNode(uint32_t node, uint32_t new_parent);
    QMenu* buildHierarchyContextMenu(QTreeWidgetItem* item);
    bool handleScriptAction(const QString& action, entt::entity entity, QString& feedback);
    QString readScriptFile(const std::string& modulePath, bool& ok);
    bool writeScriptFile(const std::string& modulePath, const std::string& source, QString& error);

    // M8 Studio plugins (studio_qt_plugins.cpp).
    struct PluginUiState;
    void initPlugins();
    void shutdownPlugins();
    void tickPlugins(float dt);
    void refreshPluginUi();
    void reconfigurePluginsForProject(bool notify_room);
    void installPluginFromDialog(bool project_scope);
    void showPluginConsent(const std::string& id);
    void refreshPluginChecklist();
    void showPluginsPanel();
    std::unique_ptr<crumblt::studio_plugins::PluginManager> plugins_;
    PluginUiState* plugin_ui_{nullptr};
    uint64_t plugin_ui_revision_{0};
    entt::entity plugin_last_selected_{entt::null};
    bool plugin_selection_synced_{false};
    bool plugin_play_active_{false};
    std::string plugin_project_root_;

    // Play/runtime.
    void servicePlayNetwork(float dt);
    void stepPlayMovement(float dt);
    void startPlay();
    void stopPlay();

    // Widgets.
    ViewportWidget* viewport_ = nullptr;
    QTreeWidget* hierarchy_ = nullptr;
    QLineEdit* hierarchy_filter_ = nullptr;
    AssetListWidget* asset_models_ = nullptr;
    AssetListWidget* asset_textures_ = nullptr;
    QLabel* asset_hint_ = nullptr;
    QScrollArea* inspector_scroll_ = nullptr;
    QWidget* inspector_body_ = nullptr;
    QVBoxLayout* inspector_layout_ = nullptr;
    QTextEdit* console_view_ = nullptr;
    QLineEdit* console_input_ = nullptr;
    QLabel* console_pending_ = nullptr;
    QDockWidget* hierarchy_dock_ = nullptr;
    QDockWidget* assets_dock_ = nullptr;
    QDockWidget* inspector_dock_ = nullptr;
    QDockWidget* console_dock_ = nullptr;
    QDockWidget* gui_dock_ = nullptr;
    QComboBox* gui_palette_combo_ = nullptr;
    QComboBox* gui_device_combo_ = nullptr;
    QCheckBox* gui_guides_check_ = nullptr;
    QTreeWidget* gui_tree_ = nullptr;
    QScrollArea* gui_inspector_scroll_ = nullptr;
    QWidget* gui_inspector_body_ = nullptr;
    QVBoxLayout* gui_inspector_layout_ = nullptr;
    QLabel* gui_status_ = nullptr;
    QLabel* gui_parent_label_ = nullptr;
    QLabel* gui_empty_label_ = nullptr;
    GuiPreviewWidget* gui_preview_ = nullptr;
    QFrame* gui_issue_card_ = nullptr;
    QLabel* gui_issue_label_ = nullptr;
    QPushButton* gui_issue_fix_btn_ = nullptr;
    QPushButton* gui_issue_help_btn_ = nullptr;
    QString gui_issue_kind_;
    uint32_t gui_issue_node_{0};
    QPushButton* gui_test_btn_ = nullptr;
    QWidget* script_home_page_ = nullptr;
    QWidget* script_empty_page_ = nullptr;
    QLabel* script_empty_label_ = nullptr;
    StudioHelpWindow* help_window_{nullptr};
    bool show_developer_details_{false};
    QString last_open_help_topic_;
    QAction* act_dev_details_ = nullptr;
    QAction* act_help_topics_ = nullptr;
    QAction* act_help_scripting_ = nullptr;
    QAction* act_new_script_ = nullptr;
    bool gui_tree_updating_ = false;
    bool gui_inspector_updating_ = false;
    std::vector<std::string> gui_undo_stack_;
    std::vector<std::string> gui_redo_stack_;
    std::string gui_clipboard_doc_;
    uint32_t gui_clipboard_node_ = 0;
    QTabWidget* tabs_ = nullptr;
    QWidget* viewport_page_ = nullptr;
    std::vector<ScriptTab> script_tabs_;
    QLabel* viewport_play_badge_ = nullptr;
    QLabel* viewport_camera_label_ = nullptr;
    QLabel* status_project_ = nullptr;
    QLabel* status_play_ = nullptr;
    QLabel* status_camera_ = nullptr;
    QLabel* status_fps_ = nullptr;
    QLabel* status_hint_ = nullptr;
    QToolBar* toolbar_ = nullptr;

    QAction* act_play_ = nullptr;
    QAction* act_reload_scripts_ = nullptr;
    QAction* act_console_ = nullptr;
    QAction* act_gizmo_move_ = nullptr;
    QAction* act_gizmo_rotate_ = nullptr;
    QAction* act_gizmo_scale_ = nullptr;
    QAction* act_gizmo_local_ = nullptr;
    QAction* act_gizmo_snap_ = nullptr;
    QAction* act_gizmo_show_ = nullptr;
    QAction* act_login_ = nullptr;
    QAction* act_logout_ = nullptr;
    QAction* act_account_label_ = nullptr;
    QAction* act_tier_primitive_ = nullptr;
    QAction* act_tier_standard_ = nullptr;
    QAction* act_tier_rt_ = nullptr;
    QAction* act_aa_off_ = nullptr;
    QAction* act_aa_fxaa_ = nullptr;
    QAction* act_aa_dynamic_ = nullptr;
    QAction* act_script_save_ = nullptr;
    QAction* act_script_validate_ = nullptr;
    QAction* act_script_reload_ = nullptr;
    QAction* act_script_run_ = nullptr;
    QAction* act_script_stop_ = nullptr;
    QAction* act_auto_save_ = nullptr;

    QTimer* timer_ = nullptr;
    QElapsedTimer clock_;
    qint64 last_tick_ns_ = 0;
    int frame_count_ = 0;
    int duration_seconds_ = -1;
    int max_frames_ = -1;
    bool prev_jump_down_ = false;
    bool hierarchy_updating_ = false;
    bool inspector_updating_ = false;
    bool script_updating_ = false;
    bool closing_ = false;
    size_t console_lines_rendered_ = 0;
    size_t play_scene_sig_ = 0;
    entt::entity inspector_entity_ = entt::null;
    std::string inspector_service_;
    entt::entity edit_script_entity_ = entt::null;
};
