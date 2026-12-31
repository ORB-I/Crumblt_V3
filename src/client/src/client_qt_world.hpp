#pragma once

#include <QOpenGLWidget>
#include <QPoint>
#include <QSet>
#include <QTimer>
#include <QWidget>
#include <cstddef>
#include <memory>
#include <string>

#include "client_session.hpp"
#include "client_world.hpp"

class QComboBox;
class QFrame;
class QKeyEvent;
class QLabel;
class QLineEdit;
class QTextEdit;
class QWheelEvent;

namespace crumblt::client_qt {

struct WorldLaunch {
    std::string client_name;
    std::string face_name;
    std::string initial_chat;
    bool simulate_wasd{false};
    int duration_seconds{-1};
    int max_packets{-1};
    float simulated_loss_rate{0.0f};
    bool verbose_network{false};
    bool latency_probe{false};
};

class WorldPage;

// 3D world viewport: forwards keys/mouse to WorldPage and draws through the
// shared WorldRuntime in paintGL (the current GL context is the widget FBO).
class WorldView : public QOpenGLWidget {
    Q_OBJECT
public:
    explicit WorldView(WorldPage* owner, QWidget* parent = nullptr);

    bool isHeld(int key) const { return held_.contains(key); }
    void clearHeldKeys() { held_.clear(); right_drag_ = false; }

protected:
    void initializeGL() override;
    void resizeGL(int w, int h) override;
    void paintGL() override;
    void keyPressEvent(QKeyEvent* event) override;
    void keyReleaseEvent(QKeyEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void leaveEvent(QEvent* event) override;
    void focusOutEvent(QFocusEvent* event) override;

private:
    WorldPage* owner_{nullptr};
    QSet<int> held_;
    bool right_drag_{false};
    QPoint last_mouse_;
};

// In-world page: the OpenGL viewport plus the Qt overlay (chat log, chat
// input, session menu, join banner), driven by a 60 Hz step timer that calls
// the same stepwise WorldRuntime as the headless loop.
class WorldPage : public QWidget {
    Q_OBJECT
public:
    explicit WorldPage(QWidget* parent = nullptr);
    ~WorldPage() override;

    void start(crumblt::client_session::SessionState& session, const WorldLaunch& launch);
    void stop();

    // WorldView callbacks.
    void renderWorld(int width, int height);
    void toggleSessionMenu();
    void openChat();
    bool menuOpen() const { return session_menu_open_; }
    bool chatOpen() const { return chat_open_; }
    void addOrbitDelta(float dx, float dy);
    // M5 PlayerGui input (device-pixel coordinates, same space as render).
    void guiPointerMove(float x, float y);
    void guiPointerDown(int button, float x, float y);
    void guiPointerUp(int button, float x, float y);
    void guiPointerWheel(float x, float y, float delta);
    void guiPointerLeave();
    // Returns true when the key was consumed by PlayerGui (a focused TextBox
    // or Tab focus navigation into the first TextBox).
    bool guiHandleKey(QKeyEvent* event);

signals:
    void finished(bool quit);

protected:
    void resizeEvent(QResizeEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void tick();
    void finish(bool quit);
    void setSessionMenuOpen(bool open);
    void closeChat(bool send);
    void layoutOverlays();
    void refreshOverlayLabels();
    void refreshChatLog();

    WorldView* view_{nullptr};
    QWidget* menu_backdrop_{nullptr};
    QFrame* menu_panel_{nullptr};
    QLabel* menu_room_{nullptr};
    QLabel* menu_user_{nullptr};
    QLabel* menu_entity_{nullptr};
    QLabel* menu_joined_{nullptr};
    QComboBox* quality_combo_{nullptr};
    QComboBox* aa_combo_{nullptr};
    QLabel* join_banner_{nullptr};
    QTextEdit* chat_log_{nullptr};
    QLineEdit* chat_input_{nullptr};

    QTimer* timer_{nullptr};
    std::unique_ptr<crumblt::client_world::WorldRuntime> runtime_;
    crumblt::client_session::SessionState* session_{nullptr};
    bool session_menu_open_{false};
    bool chat_open_{false};
    bool finishing_{false};
    float orbit_dx_{0.0f};
    float orbit_dy_{0.0f};
    std::size_t last_chat_count_{0};
};

} // namespace crumblt::client_qt
