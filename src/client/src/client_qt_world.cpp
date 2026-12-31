#include "client_qt_world.hpp"

#include <QByteArray>
#include <QComboBox>
#include <QEvent>
#include <QFrame>
#include <QFocusEvent>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPushButton>
#include <QResizeEvent>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextEdit>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <algorithm>
#include <cmath>

#include <GL/gl.h>

#include "crumblt/core/aa_gl.hpp"
#include "client_render.hpp"

namespace crumblt::client_qt {
namespace {

QFrame* makeDivider(QWidget* parent) {
    auto* divider = new QFrame(parent);
    divider->setObjectName(QStringLiteral("divider"));
    divider->setFixedHeight(1);
    return divider;
}

} // namespace

// ---------------------------------------------------------------------------
// WorldView
// ---------------------------------------------------------------------------
WorldView::WorldView(WorldPage* owner, QWidget* parent)
    : QOpenGLWidget(parent), owner_(owner) {
    setObjectName(QStringLiteral("worldView"));
    setFocusPolicy(Qt::StrongFocus);
    setMinimumSize(320, 240);
}

void WorldView::initializeGL() {
    // Same GL state the legacy loop set once after creating its context.
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0.047f, 0.047f, 0.055f, 1.0f);
}

void WorldView::resizeGL(int w, int h) {
    (void)w;
    (void)h;
}

void WorldView::paintGL() {
    if (!owner_ || width() <= 0 || height() <= 0) return;
    const qreal dpr = devicePixelRatioF();
    const int fw = std::max(1, static_cast<int>(std::lround(width() * dpr)));
    const int fh = std::max(1, static_cast<int>(std::lround(height() * dpr)));
    glDisable(GL_SCISSOR_TEST);
    owner_->renderWorld(fw, fh);
}

void WorldView::keyPressEvent(QKeyEvent* event) {
    if (!owner_) {
        QOpenGLWidget::keyPressEvent(event);
        return;
    }
    // A focused PlayerGui TextBox (or Tab focus navigation into one) takes
    // priority over host shortcuts like Esc (session menu) and Slash/Enter
    // (chat), and over WASD gameplay keys.
    if (owner_->guiHandleKey(event)) {
        event->accept();
        return;
    }
    const int key = event->key();
    if (key == Qt::Key_Escape) {
        if (!event->isAutoRepeat()) owner_->toggleSessionMenu();
        event->accept();
        return;
    }
    if (!owner_->menuOpen() &&
        (key == Qt::Key_Slash || key == Qt::Key_Return || key == Qt::Key_Enter)) {
        if (!event->isAutoRepeat()) owner_->openChat();
        event->accept();
        return;
    }
    // Keep the key held across auto-repeat. Qt synthesizes a release/press
    // pair for repeats on some platforms, so inserting on every press lets a
    // repeat recover the key if a synthetic release slipped through.
    held_.insert(key);
    event->accept();
}

void WorldView::keyReleaseEvent(QKeyEvent* event) {
    // Ignore the synthetic release Qt emits with auto-repeat; only a real
    // key-up should clear the held state.
    if (event->isAutoRepeat()) {
        event->accept();
        return;
    }
    held_.remove(event->key());
    event->accept();
}

void WorldView::mousePressEvent(QMouseEvent* event) {
    setFocus(Qt::MouseFocusReason);
    if (owner_ && !owner_->menuOpen() && !owner_->chatOpen() &&
        event->button() == Qt::LeftButton) {
        const QPointF p = event->position() * devicePixelRatioF();
        owner_->guiPointerDown(1, static_cast<float>(p.x()), static_cast<float>(p.y()));
        event->accept();
        return;
    }
    if (event->button() == Qt::RightButton) {
        right_drag_ = true;
        last_mouse_ = event->position().toPoint();
        grabMouse();
        event->accept();
        return;
    }
    QOpenGLWidget::mousePressEvent(event);
}

void WorldView::mouseReleaseEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton && owner_ && !owner_->menuOpen() && !owner_->chatOpen()) {
        const QPointF p = event->position() * devicePixelRatioF();
        owner_->guiPointerUp(1, static_cast<float>(p.x()), static_cast<float>(p.y()));
        event->accept();
        return;
    }
    if (event->button() == Qt::RightButton && right_drag_) {
        right_drag_ = false;
        releaseMouse();
        event->accept();
        return;
    }
    QOpenGLWidget::mouseReleaseEvent(event);
}

void WorldView::mouseMoveEvent(QMouseEvent* event) {
    if (owner_ && !owner_->menuOpen() && !owner_->chatOpen() && !right_drag_) {
        const QPointF p = event->position() * devicePixelRatioF();
        owner_->guiPointerMove(static_cast<float>(p.x()), static_cast<float>(p.y()));
    }
    if (right_drag_ && owner_) {
        const QPoint p = event->position().toPoint();
        const QPoint delta = p - last_mouse_;
        last_mouse_ = p;
        if (delta.x() != 0 || delta.y() != 0) {
            owner_->addOrbitDelta(static_cast<float>(delta.x()), static_cast<float>(delta.y()));
        }
        event->accept();
        return;
    }
    QOpenGLWidget::mouseMoveEvent(event);
}

void WorldView::wheelEvent(QWheelEvent* event) {
    if (owner_ && !owner_->menuOpen() && !owner_->chatOpen()) {
        const int dy = event->angleDelta().y();
        if (dy != 0) {
            const QPointF p = event->position() * devicePixelRatioF();
            owner_->guiPointerWheel(static_cast<float>(p.x()), static_cast<float>(p.y()),
                                    static_cast<float>(dy) / 120.0f);
            event->accept();
            return;
        }
    }
    QOpenGLWidget::wheelEvent(event);
}

void WorldView::leaveEvent(QEvent* event) {
    if (owner_) owner_->guiPointerLeave();
    QOpenGLWidget::leaveEvent(event);
}

void WorldView::focusOutEvent(QFocusEvent* event) {
    held_.clear();
    right_drag_ = false;
    QOpenGLWidget::focusOutEvent(event);
}

// ---------------------------------------------------------------------------
// WorldPage
// ---------------------------------------------------------------------------
WorldPage::WorldPage(QWidget* parent) : QWidget(parent) {
    setObjectName(QStringLiteral("worldPage"));
    setAttribute(Qt::WA_StyledBackground, true);

    view_ = new WorldView(this, this);
    view_->setGeometry(rect());

    join_banner_ = new QLabel(this);
    join_banner_->setObjectName(QStringLiteral("joinBanner"));
    join_banner_->setAlignment(Qt::AlignCenter);
    join_banner_->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    join_banner_->hide();

    chat_log_ = new QTextEdit(this);
    chat_log_->setObjectName(QStringLiteral("chatLog"));
    chat_log_->setReadOnly(true);
    chat_log_->setFrameShape(QFrame::NoFrame);
    chat_log_->setFocusPolicy(Qt::NoFocus);
    chat_log_->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    chat_log_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    chat_log_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    if (chat_log_->document()) chat_log_->document()->setDocumentMargin(6);
    chat_log_->hide();

    chat_input_ = new QLineEdit(this);
    chat_input_->setObjectName(QStringLiteral("chatInput"));
    chat_input_->setPlaceholderText(QStringLiteral("Say something...  (Enter to send, Esc to cancel)"));
    chat_input_->setMaxLength(512);
    chat_input_->hide();
    chat_input_->installEventFilter(this);
    connect(chat_input_, &QLineEdit::returnPressed, this, [this]() { closeChat(true); });

    menu_backdrop_ = new QWidget(this);
    menu_backdrop_->setObjectName(QStringLiteral("menuBackdrop"));
    menu_backdrop_->setAttribute(Qt::WA_StyledBackground, true);
    menu_backdrop_->hide();

    menu_panel_ = new QFrame(menu_backdrop_);
    menu_panel_->setObjectName(QStringLiteral("sessionPanel"));
    menu_panel_->setFixedWidth(360);
    auto* panel_layout = new QVBoxLayout(menu_panel_);
    panel_layout->setContentsMargins(18, 16, 18, 16);
    panel_layout->setSpacing(10);

    auto* title = new QLabel(QStringLiteral("Session"), menu_panel_);
    title->setObjectName(QStringLiteral("dialogTitle"));
    panel_layout->addWidget(title);

    auto* grid = new QGridLayout();
    grid->setHorizontalSpacing(12);
    grid->setVerticalSpacing(6);
    grid->setColumnStretch(1, 1);
    auto addRow = [this, grid](int row, const QString& key, QLabel*& value) {
        auto* k = new QLabel(key, menu_panel_);
        k->setObjectName(QStringLiteral("mutedText"));
        value = new QLabel(QStringLiteral("-"), menu_panel_);
        value->setObjectName(QStringLiteral("valueText"));
        value->setWordWrap(true);
        grid->addWidget(k, row, 0);
        grid->addWidget(value, row, 1);
    };
    addRow(0, QStringLiteral("Room"), menu_room_);
    addRow(1, QStringLiteral("User"), menu_user_);
    addRow(2, QStringLiteral("Entity"), menu_entity_);
    addRow(3, QStringLiteral("Joined space"), menu_joined_);
    panel_layout->addLayout(grid);
    panel_layout->addWidget(makeDivider(menu_panel_));

    auto* quality_row = new QHBoxLayout();
    quality_row->setSpacing(10);
    auto* quality_label = new QLabel(QStringLiteral("Quality"), menu_panel_);
    quality_combo_ = new QComboBox(menu_panel_);
    quality_combo_->addItems({QStringLiteral("Primitive"), QStringLiteral("Standard"),
                              QStringLiteral("Ray Traced")});
    {
        const auto tier = crumblt::client_render::quality_tier();
        const int idx = tier == crumblt::render::QualityTier::RayTraced ? 2
            : (tier == crumblt::render::QualityTier::Standard ? 1 : 0);
        quality_combo_->setCurrentIndex(idx);
    }
    connect(quality_combo_, &QComboBox::currentIndexChanged, this, [](int index) {
        crumblt::client_render::set_quality_tier(
            index == 2 ? crumblt::render::QualityTier::RayTraced
            : (index == 1 ? crumblt::render::QualityTier::Standard
                          : crumblt::render::QualityTier::Primitive));
    });
    quality_row->addWidget(quality_label);
    quality_row->addWidget(quality_combo_, 1);
    panel_layout->addLayout(quality_row);

    auto* aa_row = new QHBoxLayout();
    aa_row->setSpacing(10);
    auto* aa_label = new QLabel(QStringLiteral("Anti-Aliasing"), menu_panel_);
    aa_combo_ = new QComboBox(menu_panel_);
    aa_combo_->addItems({QStringLiteral("Off"), QStringLiteral("FXAA"), QStringLiteral("Dynamic")});
    {
        const auto aa = crumblt::render::aa_mode();
        const int idx = aa == crumblt::render::AntiAliasingMode::Dynamic ? 2
            : (aa == crumblt::render::AntiAliasingMode::FXAA ? 1 : 0);
        aa_combo_->setCurrentIndex(idx);
    }
    connect(aa_combo_, &QComboBox::currentIndexChanged, this, [](int index) {
        crumblt::render::set_aa_mode(
            index == 2 ? crumblt::render::AntiAliasingMode::Dynamic
            : (index == 1 ? crumblt::render::AntiAliasingMode::FXAA
                          : crumblt::render::AntiAliasingMode::Off));
    });
    aa_row->addWidget(aa_label);
    aa_row->addWidget(aa_combo_, 1);
    panel_layout->addLayout(aa_row);
    panel_layout->addWidget(makeDivider(menu_panel_));

    auto* buttons = new QHBoxLayout();
    buttons->setSpacing(6);
    auto* resume = new QPushButton(QStringLiteral("Resume"), menu_panel_);
    resume->setObjectName(QStringLiteral("accentButton"));
    resume->setCursor(Qt::PointingHandCursor);
    connect(resume, &QPushButton::clicked, this, [this]() { setSessionMenuOpen(false); });
    auto* leave = new QPushButton(QStringLiteral("Leave Room"), menu_panel_);
    leave->setCursor(Qt::PointingHandCursor);
    connect(leave, &QPushButton::clicked, this, [this]() {
        if (runtime_) runtime_->request_leave();
    });
    auto* quit = new QPushButton(QStringLiteral("Quit"), menu_panel_);
    quit->setCursor(Qt::PointingHandCursor);
    connect(quit, &QPushButton::clicked, this, [this]() {
        if (runtime_) runtime_->request_quit();
    });
    buttons->addWidget(resume);
    buttons->addWidget(leave);
    buttons->addWidget(quit);
    panel_layout->addLayout(buttons);

    auto* hint = new QLabel(QStringLiteral("Press Esc to close this menu."), menu_panel_);
    hint->setObjectName(QStringLiteral("mutedText"));
    panel_layout->addWidget(hint);

    timer_ = new QTimer(this);
    timer_->setTimerType(Qt::PreciseTimer);
    connect(timer_, &QTimer::timeout, this, &WorldPage::tick);
}

WorldPage::~WorldPage() {
    stop();
}

void WorldPage::start(crumblt::client_session::SessionState& session, const WorldLaunch& launch) {
    stop();
    session_ = &session;
    crumblt::client_world::WorldParams wp;
    wp.headless = false;   // Qt shell owns the GL context (widget FBO)
    wp.window = nullptr;
    wp.gl_context = nullptr;
    {
        const qreal dpr = view_->devicePixelRatioF();
        wp.win_width = std::max(1, static_cast<int>(std::lround(view_->width() * dpr)));
        wp.win_height = std::max(1, static_cast<int>(std::lround(view_->height() * dpr)));
    }
    wp.client_name = launch.client_name;
    wp.face_name = launch.face_name;
    wp.initial_chat = launch.initial_chat;
    wp.simulate_wasd = launch.simulate_wasd;
    wp.duration_seconds = launch.duration_seconds;
    wp.max_packets = launch.max_packets;
    wp.simulated_loss_rate = launch.simulated_loss_rate;
    wp.verbose_network = launch.verbose_network;
    wp.latency_probe = launch.latency_probe;
    runtime_ = std::make_unique<crumblt::client_world::WorldRuntime>(session, wp);

    finishing_ = false;
    session_menu_open_ = false;
    chat_open_ = false;
    menu_backdrop_->hide();
    chat_input_->hide();
    chat_log_->hide();
    join_banner_->hide();
    orbit_dx_ = 0.0f;
    orbit_dy_ = 0.0f;
    last_chat_count_ = 0;
    chat_log_->clear();
    layoutOverlays();
    refreshOverlayLabels();
    refreshChatLog();
    if (view_) view_->setFocus(Qt::OtherFocusReason);
    timer_->start(16);
}

void WorldPage::stop() {
    if (timer_) timer_->stop();
    if (runtime_) {
        runtime_->stop_and_exit();
        runtime_.reset();
    }
    if (view_) view_->clearHeldKeys();
    session_ = nullptr;
    session_menu_open_ = false;
    chat_open_ = false;
    if (menu_backdrop_) menu_backdrop_->hide();
    if (chat_input_) chat_input_->hide();
    if (join_banner_) join_banner_->hide();
    if (chat_log_) chat_log_->hide();
}

void WorldPage::renderWorld(int width, int height) {
    if (runtime_) {
        runtime_->render(width, height);
        return;
    }
    glViewport(0, 0, width, height);
    glClearColor(0.047f, 0.047f, 0.055f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
}

void WorldPage::addOrbitDelta(float dx, float dy) {
    orbit_dx_ += dx;
    orbit_dy_ += dy;
}

void WorldPage::guiPointerMove(float x, float y) {
    if (runtime_) runtime_->gui_pointer_move(x, y);
}

void WorldPage::guiPointerDown(int button, float x, float y) {
    if (runtime_) runtime_->gui_pointer_down(button, x, y);
}

void WorldPage::guiPointerUp(int button, float x, float y) {
    if (runtime_) runtime_->gui_pointer_up(button, x, y);
}

void WorldPage::guiPointerWheel(float x, float y, float delta) {
    if (runtime_) runtime_->gui_pointer_wheel(x, y, delta);
}

void WorldPage::guiPointerLeave() {
    // Far outside the virtual canvas clears hover (mouse_left).
    if (runtime_) runtime_->gui_pointer_move(-1.0e6f, -1.0e6f);
}

bool WorldPage::guiHandleKey(QKeyEvent* event) {
    if (!runtime_) return false;
    const int key = event->key();
    if (runtime_->gui_keyboard_captured()) {
        if (key == Qt::Key_Escape) {
            if (!event->isAutoRepeat()) runtime_->gui_escape();
            return true;
        }
        if (key == Qt::Key_Return || key == Qt::Key_Enter) {
            if (!event->isAutoRepeat()) runtime_->gui_submit();
            return true;
        }
        if (key == Qt::Key_Backspace) {
            runtime_->gui_backspace();
            return true;
        }
        if (key == Qt::Key_Tab) {
            if (!event->isAutoRepeat()) {
                runtime_->gui_tab_focus((event->modifiers() & Qt::ShiftModifier) != 0);
            }
            return true;
        }
        // Consume every other key while a TextBox is focused so WASD/arrows
        // never leak into gameplay; printable text arrives via text().
        if ((event->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)) == 0) {
            QString filtered;
            const QString text = event->text();
            for (QChar ch : text) {
                if (ch.unicode() >= 32 && ch.unicode() != 127) filtered.append(ch);
            }
            if (!filtered.isEmpty()) {
                const QByteArray utf8 = filtered.toUtf8();
                runtime_->gui_char(std::string(utf8.constData(), static_cast<size_t>(utf8.size())));
            }
        }
        return true;
    }
    if (key == Qt::Key_Tab && !event->isAutoRepeat()) {
        return runtime_->gui_tab_focus((event->modifiers() & Qt::ShiftModifier) != 0);
    }
    return false;
}

void WorldPage::tick() {
    if (!runtime_ || finishing_) return;
    if (view_) {
        const qreal dpr = view_->devicePixelRatioF();
        runtime_->gui_set_view_size(
            std::max(1, static_cast<int>(std::lround(view_->width() * dpr))),
            std::max(1, static_cast<int>(std::lround(view_->height() * dpr))));
    }
    crumblt::client_world::WorldInput in;
    const bool allow = !session_menu_open_ && !chat_open_ && !runtime_->gui_keyboard_captured();
    if (allow && view_) {
        in.forward = view_->isHeld(Qt::Key_W) || view_->isHeld(Qt::Key_Up);
        in.backward = view_->isHeld(Qt::Key_S) || view_->isHeld(Qt::Key_Down);
        in.left = view_->isHeld(Qt::Key_A) || view_->isHeld(Qt::Key_Left);
        in.right = view_->isHeld(Qt::Key_D) || view_->isHeld(Qt::Key_Right);
        in.jump_held = view_->isHeld(Qt::Key_Space);
        in.orbit_dx = orbit_dx_;
        in.orbit_dy = orbit_dy_;
    }
    orbit_dx_ = 0.0f;
    orbit_dy_ = 0.0f;
    if (!runtime_->step(in, allow)) {
        const auto reason = runtime_->stop_and_exit();
        finish(reason == crumblt::client_world::WorldExit::Quit);
        return;
    }
    runtime_->finish_frame(false);
    refreshOverlayLabels();
    refreshChatLog();
    if (view_) view_->update();
}

void WorldPage::finish(bool quit) {
    if (finishing_) return;
    finishing_ = true;
    if (timer_) timer_->stop();
    runtime_.reset();
    session_ = nullptr;
    session_menu_open_ = false;
    chat_open_ = false;
    menu_backdrop_->hide();
    chat_input_->hide();
    join_banner_->hide();
    chat_log_->hide();
    if (view_) view_->clearHeldKeys();
    finishing_ = false;
    emit finished(quit);
}

void WorldPage::toggleSessionMenu() {
    if (!runtime_) return;
    setSessionMenuOpen(!session_menu_open_);
}

void WorldPage::setSessionMenuOpen(bool open) {
    if (session_menu_open_ == open) return;
    session_menu_open_ = open;
    if (open && chat_open_) closeChat(false);
    menu_backdrop_->setVisible(open);
    if (open) {
        refreshOverlayLabels();
        layoutOverlays();
    } else if (view_) {
        view_->setFocus(Qt::OtherFocusReason);
        layoutOverlays();
    }
}

void WorldPage::openChat() {
    if (!runtime_ || chat_open_ || session_menu_open_) return;
    chat_open_ = true;
    chat_input_->clear();
    chat_input_->show();
    layoutOverlays();
    chat_input_->setFocus(Qt::OtherFocusReason);
}

void WorldPage::closeChat(bool send) {
    if (!chat_open_) return;
    if (send) {
        const QString text = chat_input_->text().trimmed();
        if (!text.isEmpty() && runtime_) runtime_->send_chat(text.toStdString());
    }
    chat_open_ = false;
    chat_input_->hide();
    refreshChatLog();
    layoutOverlays();
    if (view_) view_->setFocus(Qt::OtherFocusReason);
}

bool WorldPage::eventFilter(QObject* watched, QEvent* event) {
    if (watched == chat_input_ && event->type() == QEvent::KeyPress) {
        auto* ke = static_cast<QKeyEvent*>(event);
        if (ke->key() == Qt::Key_Escape) {
            closeChat(false);
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void WorldPage::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    layoutOverlays();
}

void WorldPage::layoutOverlays() {
    const int w = width();
    const int h = height();
    if (w <= 0 || h <= 0) return;
    if (view_) view_->setGeometry(0, 0, w, h);
    if (menu_backdrop_) {
        menu_backdrop_->setGeometry(0, 0, w, h);
        if (menu_panel_) {
            menu_panel_->adjustSize();
            const QSize ps = menu_panel_->size();
            menu_panel_->move(std::max(0, (w - ps.width()) / 2), std::max(0, (h - ps.height()) / 2));
        }
    }
    if (join_banner_ && !join_banner_->isHidden()) {
        const QSize hint = join_banner_->sizeHint();
        const int bw = std::min(std::max(hint.width(), 200), std::max(200, w - 32));
        join_banner_->resize(bw, hint.height());
        join_banner_->move((w - bw) / 2, 18);
    }
    int bottom = h - 16;
    if (chat_input_ && !chat_input_->isHidden()) {
        const int cw = std::min(440, std::max(200, w - 32));
        chat_input_->setGeometry(16, bottom - 32, cw, 32);
        bottom -= 32 + 8;
    }
    if (chat_log_ && !chat_log_->isHidden()) {
        const int cw = std::min(440, std::max(200, w - 32));
        const int ch = std::min(150, std::max(48, bottom - 20));
        chat_log_->setGeometry(16, bottom - ch, cw, ch);
    }
    if (join_banner_) join_banner_->raise();
    if (chat_log_) chat_log_->raise();
    if (chat_input_) chat_input_->raise();
    if (menu_backdrop_) menu_backdrop_->raise();
}

void WorldPage::refreshOverlayLabels() {
    if (!runtime_) {
        if (join_banner_) join_banner_->hide();
        return;
    }
    const auto& ov = runtime_->overlay();
    if (join_banner_) {
        const bool show = ov.since_join_seconds < 4.0 && !runtime_->leave_requested() &&
                          !runtime_->quit_requested() && !session_menu_open_;
        const QString text = QStringLiteral("Joined space: %1 (%2 entities)")
            .arg(QString::fromStdString(ov.room_label))
            .arg(static_cast<qulonglong>(ov.entity_count));
        if (join_banner_->text() != text) join_banner_->setText(text);
        if (join_banner_->isHidden() == show) {
            join_banner_->setVisible(show);
            layoutOverlays();
        }
    }
    if (session_menu_open_ && menu_panel_) {
        menu_room_->setText(QString::fromStdString(ov.room_label));
        menu_user_->setText(QString::fromStdString(ov.face_label));
        menu_entity_->setText(QString::number(ov.entity_id));
        menu_joined_->setText(QStringLiteral("%1 entities (%2 avatars)")
            .arg(static_cast<qulonglong>(ov.entity_count)).arg(ov.avatar_count));
    }
}

void WorldPage::refreshChatLog() {
    if (!runtime_ || !chat_log_) return;
    const auto& log = runtime_->chat_log();
    if (log.size() == last_chat_count_) return;
    last_chat_count_ = log.size();
    QString html;
    const std::size_t start = log.size() > 50 ? log.size() - 50 : 0;
    for (std::size_t i = start; i < log.size(); ++i) {
        html += QStringLiteral(
            "<div style=\"margin:0 0 2px 0;\"><span style=\"color:#E63946;font-weight:600;\">%1</span> "
            "<span style=\"color:#F2F2F4;\">%2</span></div>")
            .arg(QString::fromStdString(log[i].sender).toHtmlEscaped(),
                 QString::fromStdString(log[i].text).toHtmlEscaped());
    }
    chat_log_->setHtml(html);
    QTextCursor cursor = chat_log_->textCursor();
    cursor.movePosition(QTextCursor::End);
    chat_log_->setTextCursor(cursor);
    const bool should_show = !log.empty();
    if (chat_log_->isHidden() == should_show) {
        chat_log_->setVisible(should_show);
        layoutOverlays();
    }
}

} // namespace crumblt::client_qt
