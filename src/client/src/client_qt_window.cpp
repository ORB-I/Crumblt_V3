#include "client_qt_window.hpp"

#include "client_login_helpers.hpp"
#include "client_render.hpp"
#include "supervisor_client.hpp"

#include "crumblt/core/aa_gl.hpp"
#include "crumblt/core/ecs.hpp"
#include "crumblt/core/http_client.hpp"
#include "crumblt/core/identity.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/render_quality.hpp"
#include "crumblt/core/supabase_client.hpp"

#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QFileDialog>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QTimer>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QVBoxLayout>


#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>

namespace crumblt::client_qt {
namespace {

constexpr size_t kMaxDisplayNameBytes = 64;
constexpr size_t kMaxUploaderBytes = 64;
constexpr size_t kMaxRoomListEntries = 10000;

double now_seconds() {
    return std::chrono::duration<double>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

QLabel* makeLabel(const QString& text, const char* objectName, QWidget* parent, bool wrap = false) {
    auto* label = new QLabel(text, parent);
    label->setObjectName(QString::fromLatin1(objectName));
    if (wrap) label->setWordWrap(true);
    return label;
}

QFrame* makeDivider(QWidget* parent) {
    auto* divider = new QFrame(parent);
    divider->setObjectName(QStringLiteral("divider"));
    divider->setFixedHeight(1);
    return divider;
}

QFrame* makeCard(QWidget* parent) {
    auto* card = new QFrame(parent);
    card->setObjectName(QStringLiteral("card"));
    return card;
}

QWidget* makePageRoot() {
    auto* page = new QWidget();
    page->setObjectName(QStringLiteral("pageBackground"));
    page->setAttribute(Qt::WA_StyledBackground, true);
    return page;
}

QString statusBadge(const SupervisorRoom& room) {
    if (room.active) return QStringLiteral("ACTIVE");
    if (room.quarantined) return QStringLiteral("QUARANTINED");
    if (room.faulted) return QStringLiteral("FAULTED");
    if (room.status.empty()) return QStringLiteral("inactive");
    return QString::fromStdString(room.status).toUpper();
}

// Client-only additions on top of the shared V1 theme (near-black surfaces,
// thin seams, red accent, 2px radius).
const char* clientStylesheet() {
    return R"QSS(
QStackedWidget#clientStack { background: #0C0C0E; border: none; }
QWidget#pageBackground { background: #0C0C0E; }
QScrollArea#pageScroll { background: #0C0C0E; border: none; }
QScrollArea#pageScroll > QWidget > QWidget { background: #0C0C0E; }

QLabel#brandTag { color: #E63946; font-weight: 800; font-size: 10px; letter-spacing: 2px; }
QLabel#pageTitle { color: #F2F2F4; font-size: 20px; font-weight: 700; }
QLabel#dialogTitle { color: #F2F2F4; font-size: 16px; font-weight: 700; }
QLabel#cardTitle { color: #F2F2F4; font-size: 12px; font-weight: 600; }
QLabel#sectionLabel { color: #8A8A94; font-size: 10px; font-weight: 700; letter-spacing: 1px; }
QLabel#mutedText { color: #8A8A94; font-size: 11px; }
QLabel#hintText { color: #8A8A94; font-size: 11px; }
QLabel#valueText { color: #F2F2F4; font-size: 12px; }
QLabel#errorText { color: #FF6B72; font-size: 11px; font-weight: 600; }
QLabel#okText { color: #64E08A; font-size: 11px; font-weight: 600; }
QLabel#signedInText { color: #B9B9C2; font-size: 11px; }
QLabel#internalText { color: #8A8A94; font-family: "Cascadia Mono", "Consolas", monospace; font-size: 10px; }
QLabel#emptyStateText { color: #8A8A94; font-size: 12px; }

QFrame#roomListFrame { background: #0C0C0E; border: 1px solid #33333A; border-radius: 2px; }
QTreeWidget#roomList { background: #0C0C0E; color: #B9B9C2; border: none; alternate-background-color: #101012; }
QTreeWidget#roomList::item { padding: 5px 4px; border-radius: 0; }
QTreeWidget#roomList::item:hover { background: #1E1E22; color: #F2F2F4; }
QTreeWidget#roomList::item:selected { background: #2E1A1D; color: #F2F2F4; }
QTreeWidget#roomList::item:selected:active { background: #3A1C20; }
QTreeWidget#roomList::item:selected:!active { background: #2E1A1D; }
QHeaderView::section { background: #141416; color: #8A8A94; padding: 6px 8px; border: none; border-bottom: 1px solid #33333A; font-weight: 700; font-size: 10px; }

QProgressBar { background: #0C0C0E; color: #F2F2F4; border: 1px solid #33333A; border-radius: 2px; height: 16px; text-align: center; font-size: 10px; }
QProgressBar::chunk { background: #E63946; }

QWidget#worldPage { background: #0C0C0E; }
QWidget#menuBackdrop { background: rgba(0, 0, 0, 150); }
QFrame#sessionPanel { background: #141416; border: 1px solid #33333A; border-radius: 2px; }
QLabel#joinBanner { background: rgba(20, 20, 22, 238); color: #F2F2F4; border: 1px solid #33333A; border-radius: 2px; padding: 7px 14px; font-weight: 600; font-size: 12px; }
QTextEdit#chatLog { background: rgba(12, 12, 14, 205); color: #F2F2F4; border: 1px solid #33333A; border-radius: 2px; font-size: 12px; }
QLineEdit#chatInput { background: rgba(12, 12, 14, 240); color: #F2F2F4; border: 1px solid #33333A; border-radius: 2px; padding: 5px 8px; }
QLineEdit#chatInput:focus { border: 1px solid #E63946; }
)QSS";
}

} // namespace

using namespace crumblt::client_login;

ClientQtWindow::ClientQtWindow(ClientQtOptions options, QWidget* parent)
    : QMainWindow(parent), options_(std::move(options)), token_(options_.token) {
    const std::string title_name = options_.display_name.empty() ? std::string("Player") : options_.display_name;
    setWindowTitle(QStringLiteral("Crumblt Spatial Client - %1").arg(QString::fromStdString(title_name)));
    setMinimumSize(900, 640);
    resize(1180, 800);
    setObjectName(QStringLiteral("clientWindow"));

    if (qApp && !qApp->property("crumbltClientStyle").toBool()) {
        qApp->setStyleSheet(qApp->styleSheet() + QString::fromLatin1(clientStylesheet()));
        qApp->setProperty("crumbltClientStyle", true);
    }

    cfg_.supervisor_url = options_.supervisor_url.empty()
        ? std::string(crumblt::io::kDefaultSupervisorUrl) : options_.supervisor_url;
    cfg_.display_name = title_name;
    cfg_.token = options_.token;
    cfg_.bearer_token = options_.bearer_token;
    cfg_.skip_login = false;
    cfg_.upload_path = options_.upload_path;
    cfg_.selected_room = options_.selected_room;
    initSupervisorFields();

    stack_ = new QStackedWidget(this);
    stack_->setObjectName(QStringLiteral("clientStack"));
    setCentralWidget(stack_);

    stack_->addWidget(buildLoginPage());
    stack_->addWidget(buildRoomsPage());
    stack_->addWidget(buildHandshakePage());
    world_page_ = new WorldPage(stack_);
    stack_->addWidget(world_page_);
    connect(world_page_, &WorldPage::finished, this, &ClientQtWindow::onWorldFinished);

    // Prefill the saved account email so "remember me" failures leave the
    // form ready for a password entry.
    {
        crumblt::supabase::Session saved;
        if (crumblt::supabase::load_session(saved, supabase_session_path()) && !saved.email.empty()) {
            email_buf_ = crumblt::io::bounded_ui_text(saved.email, 256);
        }
    }
    populateLoginFields();
    stack_->setCurrentWidget(login_page_);
    syncLoginUi();

    timer_ = new QTimer(this);
    timer_->setTimerType(Qt::PreciseTimer);
    connect(timer_, &QTimer::timeout, this, &ClientQtWindow::tick);
    timer_->start(16);

    // Dev/visual hooks drive a specific state themselves; don't race them
    // with a remembered/account login against the network.
    if (qEnvironmentVariableIsEmpty("CRUMBLT_QT_ACTION")) {
        QTimer::singleShot(0, this, &ClientQtWindow::initiateAutoLogin);
    }
}

ClientQtWindow::~ClientQtWindow() {
    if (timer_) timer_->stop();
    if (world_page_) world_page_->stop();
    shutdownWorker();
    teardownConnection();
}

void ClientQtWindow::closeEvent(QCloseEvent* event) {
    if (timer_) timer_->stop();
    if (world_page_) world_page_->stop();
    shutdownWorker();
    teardownConnection();
    event->accept();
}

// ---------------------------------------------------------------------------
// Page construction
// ---------------------------------------------------------------------------
QWidget* ClientQtWindow::buildLoginPage() {
    login_page_ = makePageRoot();
    auto* root = new QVBoxLayout(login_page_);
    root->setContentsMargins(24, 24, 24, 24);
    root->setSpacing(0);
    root->addStretch(1);

    auto* card = makeCard(login_page_);
    card->setFixedWidth(520);
    auto* center_row = new QHBoxLayout();
    center_row->addStretch(1);
    center_row->addWidget(card);
    center_row->addStretch(1);
    root->addLayout(center_row);
    root->addStretch(1);

    auto* lay = new QVBoxLayout(card);
    lay->setContentsMargins(26, 24, 26, 24);
    lay->setSpacing(10);

    lay->addWidget(makeLabel(QStringLiteral("CRUMBLT"), "brandTag", card));
    lay->addWidget(makeLabel(QStringLiteral("Sign in to Crumblt"), "pageTitle", card));
    lay->addWidget(makeLabel(QStringLiteral("Sign in with your Crumblt account, or continue as a guest."),
                             "mutedText", card, true));
    lay->addWidget(makeDivider(card));
    lay->addWidget(makeLabel(QStringLiteral("SUPERVISOR"), "sectionLabel", card));

    auto* conn_row = new QHBoxLayout();
    conn_row->setSpacing(8);
    conn_row->addWidget(makeLabel(QStringLiteral("Host"), "mutedText", card));
    login_host_ = new QLineEdit(card);
    login_host_->setPlaceholderText(QStringLiteral("supervisor host"));
    login_host_->setMinimumWidth(220);
    login_host_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    conn_row->addWidget(login_host_, 1);
    conn_row->addWidget(makeLabel(QStringLiteral("Port"), "mutedText", card));
    login_port_ = new QLineEdit(card);
    login_port_->setFixedWidth(68);
    login_port_->setAlignment(Qt::AlignCenter);
    conn_row->addWidget(login_port_);
    login_tls_ = new QCheckBox(QStringLiteral("TLS"), card);
    login_tls_->setToolTip(QStringLiteral("https:// supervisors use HTTPS API calls and derive wss:// join URLs.\nNever downgrades wss:// to plain ws://."));
    conn_row->addWidget(login_tls_);
    lay->addLayout(conn_row);

    lay->addWidget(makeDivider(card));

    lay->addWidget(makeLabel(QStringLiteral("Email or username"), "mutedText", card));
    login_email_ = new QLineEdit(card);
    login_email_->setPlaceholderText(QStringLiteral("you@example.com or @username"));
    login_email_->setMaxLength(256);
    lay->addWidget(login_email_);

    lay->addWidget(makeLabel(QStringLiteral("Password"), "mutedText", card));
    login_password_ = new QLineEdit(card);
    login_password_->setEchoMode(QLineEdit::Password);
    login_password_->setPlaceholderText(QStringLiteral("Password"));
    login_password_->setMaxLength(256);
    lay->addWidget(login_password_);

    login_info_label_ = makeLabel(QStringLiteral("Welcome back - restoring your saved login..."),
                            "mutedText", card, true);
    login_info_label_->hide();
    lay->addWidget(login_info_label_);

    login_error_label_ = makeLabel(QString(), "errorText", card, true);
    login_error_label_->hide();
    lay->addWidget(login_error_label_);

    auto* button_row = new QHBoxLayout();
    button_row->setSpacing(8);
    login_button_ = new QPushButton(QStringLiteral("Log in"), card);
    login_button_->setObjectName(QStringLiteral("accentButton"));
    login_button_->setCursor(Qt::PointingHandCursor);
    login_button_->setMinimumWidth(130);
    guest_button_ = new QPushButton(QStringLiteral("Continue as Guest"), card);
    guest_button_->setCursor(Qt::PointingHandCursor);
    guest_button_->setMinimumWidth(190);
    auto* quit_button = new QPushButton(QStringLiteral("Quit"), card);
    quit_button->setCursor(Qt::PointingHandCursor);
    quit_button->setFixedWidth(84);
    button_row->addWidget(login_button_);
    button_row->addWidget(guest_button_);
    button_row->addStretch(1);
    button_row->addWidget(quit_button);
    lay->addSpacing(4);
    lay->addLayout(button_row);

    lay->addWidget(makeLabel(QStringLiteral("New here? Create a free account (username and/or email) at crumblt.com, then log in above."),
                             "mutedText", card, true));
    lay->addWidget(makeLabel(QStringLiteral("No account yet? Continue as Guest!"),
                             "mutedText", card, true));

    connect(login_button_, &QPushButton::clicked, this, &ClientQtWindow::onLoginClicked);
    connect(guest_button_, &QPushButton::clicked, this, &ClientQtWindow::onGuestClicked);
    connect(quit_button, &QPushButton::clicked, qApp, &QCoreApplication::quit);
    connect(login_email_, &QLineEdit::returnPressed, this, &ClientQtWindow::onLoginClicked);
    connect(login_password_, &QLineEdit::returnPressed, this, &ClientQtWindow::onLoginClicked);
    connect(login_host_, &QLineEdit::textEdited, this, [this](const QString&) { syncBuffersFromLogin(); });
    connect(login_port_, &QLineEdit::textEdited, this, [this](const QString&) { syncBuffersFromLogin(); });
    connect(login_tls_, &QCheckBox::toggled, this, [this](bool checked) {
        secure_ = checked;
    });

    setTabOrder(login_host_, login_port_);
    setTabOrder(login_port_, login_tls_);
    setTabOrder(login_tls_, login_email_);
    setTabOrder(login_email_, login_password_);
    setTabOrder(login_password_, login_button_);
    setTabOrder(login_button_, guest_button_);
    return login_page_;
}

QWidget* ClientQtWindow::buildRoomsPage() {
    rooms_page_ = makePageRoot();
    auto* outer = new QVBoxLayout(rooms_page_);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);

    auto* scroll = new QScrollArea(rooms_page_);
    scroll->setObjectName(QStringLiteral("pageScroll"));
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    outer->addWidget(scroll);

    auto* content = new QWidget(scroll);
    content->setObjectName(QStringLiteral("pageBackground"));
    content->setAttribute(Qt::WA_StyledBackground, true);
    scroll->setWidget(content);

    auto* layout = new QVBoxLayout(content);
    layout->setContentsMargins(32, 22, 32, 22);
    layout->setSpacing(12);

    // Header
    auto* header = new QHBoxLayout();
    header->setSpacing(12);
    header->addWidget(makeLabel(QStringLiteral("CRUMBLT"), "brandTag", content));
    header->addWidget(makeLabel(QStringLiteral("Join a Room"), "pageTitle", content));
    header->addStretch(1);
    rooms_signed_in_ = makeLabel(QString(), "signedInText", content);
    rooms_signed_in_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    header->addWidget(rooms_signed_in_);
    layout->addLayout(header);

    // Supervisor + room list card
    auto* card = makeCard(content);
    auto* card_layout = new QVBoxLayout(card);
    card_layout->setContentsMargins(16, 14, 16, 14);
    card_layout->setSpacing(10);

    auto* conn_row = new QHBoxLayout();
    conn_row->setSpacing(8);
    conn_row->addWidget(makeLabel(QStringLiteral("Host"), "mutedText", card));
    rooms_host_ = new QLineEdit(card);
    rooms_host_->setPlaceholderText(QStringLiteral("supervisor host"));
    rooms_host_->setMinimumWidth(200);
    rooms_host_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    conn_row->addWidget(rooms_host_, 1);
    conn_row->addWidget(makeLabel(QStringLiteral("Port"), "mutedText", card));
    rooms_port_ = new QLineEdit(card);
    rooms_port_->setFixedWidth(64);
    rooms_port_->setAlignment(Qt::AlignCenter);
    conn_row->addWidget(rooms_port_);
    rooms_tls_ = new QCheckBox(QStringLiteral("TLS"), card);
    rooms_tls_->setToolTip(QStringLiteral("https:// supervisors use HTTPS API calls and derive wss:// join URLs.\nNever downgrades wss:// to plain ws://."));
    conn_row->addWidget(rooms_tls_);
    refresh_button_ = new QPushButton(QStringLiteral("Refresh"), card);
    refresh_button_->setCursor(Qt::PointingHandCursor);
    conn_row->addWidget(refresh_button_);
    card_layout->addLayout(conn_row);

    auto* identity_row = new QHBoxLayout();
    identity_row->setSpacing(8);
    identity_row->addWidget(makeLabel(QStringLiteral("Display name"), "mutedText", card));
    rooms_name_ = new QLineEdit(card);
    rooms_name_->setFixedWidth(220);
    rooms_name_->setMaxLength(static_cast<int>(kMaxDisplayNameBytes));
    identity_row->addWidget(rooms_name_);
    rooms_id_ = makeLabel(QString(), "mutedText", card);
    identity_row->addWidget(rooms_id_);
    identity_row->addStretch(1);
    card_layout->addLayout(identity_row);

    rooms_error_ = makeLabel(QString(), "errorText", card, true);
    rooms_error_->hide();
    card_layout->addWidget(rooms_error_);
    rooms_message_ = makeLabel(QString(), "okText", card, true);
    rooms_message_->hide();
    card_layout->addWidget(rooms_message_);
    card_layout->addWidget(makeDivider(card));

    rooms_count_ = makeLabel(QStringLiteral("Rooms"), "cardTitle", card);
    card_layout->addWidget(rooms_count_);

    room_list_frame_ = new QFrame(card);
    room_list_frame_->setObjectName(QStringLiteral("roomListFrame"));
    room_list_frame_->setMinimumHeight(210);
    auto* list_layout = new QVBoxLayout(room_list_frame_);
    list_layout->setContentsMargins(1, 1, 1, 1);
    list_layout->setSpacing(0);

    room_list_ = new QTreeWidget(room_list_frame_);
    room_list_->setObjectName(QStringLiteral("roomList"));
    room_list_->setHeaderLabels({QStringLiteral("Room"), QStringLiteral("Status"),
                                 QStringLiteral("Players"), QStringLiteral("Uploaded By")});
    room_list_->setRootIsDecorated(false);
    room_list_->setAlternatingRowColors(true);
    room_list_->setSelectionMode(QAbstractItemView::SingleSelection);
    room_list_->setSelectionBehavior(QAbstractItemView::SelectRows);
    room_list_->setUniformRowHeights(true);
    room_list_->setIndentation(0);
    room_list_->setAllColumnsShowFocus(true);
    room_list_->setMinimumHeight(200);
    if (QHeaderView* header_view = room_list_->header()) {
        header_view->setStretchLastSection(false);
        header_view->setHighlightSections(false);
        header_view->setSectionResizeMode(0, QHeaderView::Stretch);
        header_view->setSectionResizeMode(1, QHeaderView::ResizeToContents);
        header_view->setSectionResizeMode(2, QHeaderView::ResizeToContents);
        header_view->setSectionResizeMode(3, QHeaderView::ResizeToContents);
        header_view->setMinimumSectionSize(72);
    }
    list_layout->addWidget(room_list_);
    rooms_empty_ = makeLabel(QStringLiteral("No rooms available."), "emptyStateText", room_list_frame_, true);
    rooms_empty_->setAlignment(Qt::AlignCenter);
    rooms_empty_->setWordWrap(true);
    list_layout->addWidget(rooms_empty_, 1);
    rooms_empty_->hide();
    card_layout->addWidget(room_list_frame_, 1);

    rooms_selected_ = makeLabel(QString(), "mutedText", card, true);
    rooms_selected_->hide();
    card_layout->addWidget(rooms_selected_);
    rooms_internal_ = makeLabel(QString(), "internalText", card, true);
    rooms_internal_->hide();
    card_layout->addWidget(rooms_internal_);

    auto* action_row = new QHBoxLayout();
    action_row->setSpacing(8);
    join_button_ = new QPushButton(QStringLiteral("Join"), card);
    join_button_->setObjectName(QStringLiteral("accentButton"));
    join_button_->setCursor(Qt::PointingHandCursor);
    join_button_->setMinimumWidth(150);
    stop_button_ = new QPushButton(QStringLiteral("Stop room"), card);
    stop_button_->setCursor(Qt::PointingHandCursor);
    stop_button_->setFixedWidth(120);
    delete_button_ = new QPushButton(QStringLiteral("Delete room"), card);
    delete_button_->setCursor(Qt::PointingHandCursor);
    delete_button_->setFixedWidth(120);
    action_row->addWidget(join_button_);
    action_row->addWidget(stop_button_);
    action_row->addWidget(delete_button_);
    action_row->addStretch(1);
    card_layout->addLayout(action_row);
    layout->addWidget(card);

    // Upload card
    auto* upload_card = makeCard(content);
    auto* upload_layout = new QVBoxLayout(upload_card);
    upload_layout->setContentsMargins(16, 14, 16, 14);
    upload_layout->setSpacing(9);
    upload_layout->addWidget(makeLabel(QStringLiteral("UPLOAD A LOCAL ROOM JSON"), "sectionLabel", upload_card));
    upload_hint_ = makeLabel(QStringLiteral("No active rooms: upload a room file, then Start & Join."),
                             "mutedText", upload_card, true);
    upload_hint_->hide();
    upload_layout->addWidget(upload_hint_);

    auto* upload_row = new QHBoxLayout();
    upload_row->setSpacing(8);
    upload_path_ = new QLineEdit(upload_card);
    upload_path_->setPlaceholderText(QStringLiteral("path to room.json (e.g. rooms/Test_Room.json)"));
    upload_path_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    upload_path_->setMaxLength(4096);
    upload_row->addWidget(upload_path_, 1);
    browse_button_ = new QPushButton(QStringLiteral("Browse..."), upload_card);
    browse_button_->setCursor(Qt::PointingHandCursor);
    browse_button_->setFixedWidth(96);
    upload_button_ = new QPushButton(QStringLiteral("Upload"), upload_card);
    upload_button_->setCursor(Qt::PointingHandCursor);
    upload_button_->setFixedWidth(110);
    upload_row->addWidget(browse_button_);
    upload_row->addWidget(upload_button_);
    upload_layout->addLayout(upload_row);

    upload_progress_ = new QProgressBar(upload_card);
    upload_progress_->setRange(0, 1000);
    upload_progress_->setValue(0);
    upload_progress_->setTextVisible(true);
    upload_progress_->setFormat(QStringLiteral("0 / 0 bytes"));
    upload_progress_->hide();
    upload_layout->addWidget(upload_progress_);
    layout->addWidget(upload_card);

    // Footer
    auto* footer = new QHBoxLayout();
    footer->setSpacing(10);
    play_local_button_ = new QPushButton(QStringLiteral("Play Local / Studio"), content);
    play_local_button_->setCursor(Qt::PointingHandCursor);
    play_local_button_->setMinimumWidth(170);
    footer->addWidget(play_local_button_);
    footer->addWidget(makeLabel(QStringLiteral("Local editor loop, no network required."), "mutedText", content));
    footer->addStretch(1);
    auto* quit_button = new QPushButton(QStringLiteral("Quit"), content);
    quit_button->setCursor(Qt::PointingHandCursor);
    quit_button->setFixedWidth(90);
    footer->addWidget(quit_button);
    layout->addLayout(footer);
    layout->addStretch(1);

    connect(refresh_button_, &QPushButton::clicked, this, &ClientQtWindow::onRefreshClicked);
    connect(join_button_, &QPushButton::clicked, this, &ClientQtWindow::onJoinClicked);
    connect(stop_button_, &QPushButton::clicked, this, &ClientQtWindow::onStopClicked);
    connect(delete_button_, &QPushButton::clicked, this, &ClientQtWindow::onDeleteClicked);
    connect(browse_button_, &QPushButton::clicked, this, &ClientQtWindow::onBrowseClicked);
    connect(upload_button_, &QPushButton::clicked, this, &ClientQtWindow::onUploadClicked);
    connect(play_local_button_, &QPushButton::clicked, this, &ClientQtWindow::onPlayLocalClicked);
    connect(quit_button, &QPushButton::clicked, qApp, &QCoreApplication::quit);
    connect(room_list_, &QTreeWidget::itemSelectionChanged, this, &ClientQtWindow::onRoomSelectionChanged);
    connect(room_list_, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem*, int) {
        onJoinClicked();
    });

    connect(rooms_host_, &QLineEdit::textEdited, this, [this](const QString&) { onRoomsConnectionEdited(); });
    connect(rooms_port_, &QLineEdit::textEdited, this, [this](const QString&) { onRoomsConnectionEdited(); });
    connect(rooms_tls_, &QCheckBox::toggled, this, [this](bool) { onRoomsConnectionEdited(); });
    connect(rooms_name_, &QLineEdit::textEdited, this, [this](const QString&) { syncBuffersFromRooms(); });
    connect(upload_path_, &QLineEdit::textEdited, this, [this](const QString& text) {
        if (text.toStdString().size() > 4096) {
            const QString clamped = QString::fromStdString(
                crumblt::io::bounded_ui_text(text.toStdString(), 4096));
            upload_path_->setText(clamped);
        }
        syncBuffersFromRooms();
        syncRoomsUi();
    });
    return rooms_page_;
}

QWidget* ClientQtWindow::buildHandshakePage() {
    handshake_page_ = makePageRoot();
    auto* root = new QVBoxLayout(handshake_page_);
    root->setContentsMargins(24, 24, 24, 24);
    root->setSpacing(0);
    root->addStretch(1);

    auto* card = makeCard(handshake_page_);
    card->setFixedWidth(500);
    auto* center_row = new QHBoxLayout();
    center_row->addStretch(1);
    center_row->addWidget(card);
    center_row->addStretch(1);
    root->addLayout(center_row);
    root->addStretch(1);

    auto* lay = new QVBoxLayout(card);
    lay->setContentsMargins(24, 22, 24, 22);
    lay->setSpacing(10);
    lay->addWidget(makeLabel(QStringLiteral("CRUMBLT"), "brandTag", card));
    lay->addWidget(makeLabel(QStringLiteral("Joining Room"), "pageTitle", card));
    lay->addWidget(makeLabel(QStringLiteral("Handshaking with the room server and waiting for the world snapshot."),
                             "mutedText", card, true));
    lay->addWidget(makeDivider(card));

    auto* grid = new QGridLayout();
    grid->setHorizontalSpacing(14);
    grid->setVerticalSpacing(8);
    grid->setColumnStretch(1, 1);
    auto add_row = [this, card, grid](int row, const QString& key) {
        grid->addWidget(makeLabel(key, "mutedText", card), row, 0, Qt::AlignTop);
        auto* value = makeLabel(QStringLiteral("-"), "valueText", card, true);
        value->setTextInteractionFlags(Qt::TextSelectableByMouse);
        grid->addWidget(value, row, 1);
        return value;
    };
    hs_room_ = add_row(0, QStringLiteral("Room"));
    hs_name_ = add_row(1, QStringLiteral("Display name"));
    hs_status_ = add_row(2, QStringLiteral("Status"));
    lay->addLayout(grid);

    hs_error_ = makeLabel(QString(), "errorText", card, true);
    hs_error_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    hs_error_->hide();
    lay->addWidget(hs_error_);
    lay->addWidget(makeDivider(card));

    auto* buttons = new QHBoxLayout();
    buttons->setSpacing(8);
    hs_retry_ = new QPushButton(QStringLiteral("Retry"), card);
    hs_retry_->setObjectName(QStringLiteral("accentButton"));
    hs_retry_->setCursor(Qt::PointingHandCursor);
    hs_retry_->setFixedWidth(110);
    hs_back_ = new QPushButton(QStringLiteral("Back to Menu"), card);
    hs_back_->setCursor(Qt::PointingHandCursor);
    hs_back_->setFixedWidth(130);
    hs_cancel_ = new QPushButton(QStringLiteral("Cancel"), card);
    hs_cancel_->setCursor(Qt::PointingHandCursor);
    hs_cancel_->setFixedWidth(110);
    hs_quit_ = new QPushButton(QStringLiteral("Quit"), card);
    hs_quit_->setCursor(Qt::PointingHandCursor);
    hs_quit_->setFixedWidth(90);
    buttons->addWidget(hs_retry_);
    buttons->addWidget(hs_back_);
    buttons->addStretch(1);
    buttons->addWidget(hs_cancel_);
    buttons->addWidget(hs_quit_);
    lay->addLayout(buttons);

    connect(hs_retry_, &QPushButton::clicked, this, &ClientQtWindow::onHandshakeRetry);
    connect(hs_back_, &QPushButton::clicked, this, &ClientQtWindow::onHandshakeBack);
    connect(hs_cancel_, &QPushButton::clicked, this, &ClientQtWindow::onHandshakeCancel);
    connect(hs_quit_, &QPushButton::clicked, qApp, &QCoreApplication::quit);
    return handshake_page_;
}

// ---------------------------------------------------------------------------
// Supervisor / login helpers
// ---------------------------------------------------------------------------
void ClientQtWindow::initSupervisorFields() {
    std::string host = crumblt::io::kDefaultSupervisorHost;
    std::string port = "443";
    bool secure = true;
    crumblt::http::SupervisorEndpoint endpoint;
    std::string endpoint_error;
    if (crumblt::http::resolve_supervisor_endpoint(cfg_.supervisor_url, endpoint, endpoint_error)) {
        host = endpoint.host;
        port = std::to_string(endpoint.port);
        secure = endpoint.tls;
    } else {
        std::string base = crumblt::io::trim_copy(cfg_.supervisor_url);
        const std::string lower_base = crumblt::io::ascii_lower(base);
        if (lower_base.rfind("http://", 0) == 0) base = base.substr(7);
        else if (lower_base.rfind("https://", 0) == 0) { base = base.substr(8); secure = true; }
        else if (lower_base.rfind("ws://", 0) == 0) base = base.substr(5);
        else if (lower_base.rfind("wss://", 0) == 0) { base = base.substr(6); secure = true; }
        while (!base.empty() && base.back() == '/') base.pop_back();
        host = base;
        const size_t colon = base.rfind(':');
        if (colon != std::string::npos && base.find(']') == std::string::npos) {
            host = base.substr(0, colon);
            port = base.substr(colon + 1);
            if (port.empty() || port.size() > 5) port = secure ? "443" : "80";
        }
        if (host.empty()) host = crumblt::io::kDefaultSupervisorHost;
    }
    secure_ = secure;
    host_buf_ = crumblt::io::bounded_ui_text(host, 127);
    port_buf_ = crumblt::io::bounded_ui_text(port, 15);
    name_buf_ = cfg_.display_name.empty()
        ? std::string("Player")
        : crumblt::io::bounded_ui_text(cfg_.display_name, kMaxDisplayNameBytes);
    if (name_buf_.empty()) name_buf_ = "Player";
    upload_path_buf_ = crumblt::io::bounded_ui_text(cfg_.upload_path, 4096);
    selected_room_ = crumblt::supervisor_client::room_id_is_valid(cfg_.selected_room)
        ? cfg_.selected_room : std::string();
}

void ClientQtWindow::populateLoginFields() {
    if (!login_page_) return;
    const QSignalBlocker b_tls(login_tls_);
    login_host_->setText(QString::fromStdString(host_buf_));
    login_port_->setText(QString::fromStdString(port_buf_));
    login_tls_->setChecked(secure_);
    login_email_->setText(QString::fromStdString(email_buf_));
    login_password_->setText(QString::fromStdString(password_buf_));
}

void ClientQtWindow::populateRoomsFields() {
    if (!rooms_page_) return;
    // setChecked emits toggled(); block it so prefilling the form doesn't run
    // onRoomsConnectionEdited() -> syncBuffersFromRooms() and wipe the other
    // fields from their not-yet-populated widgets.
    const QSignalBlocker b_tls(rooms_tls_);
    const QSignalBlocker b_host(rooms_host_);
    const QSignalBlocker b_port(rooms_port_);
    const QSignalBlocker b_name(rooms_name_);
    const QSignalBlocker b_path(upload_path_);
    rooms_host_->setText(QString::fromStdString(host_buf_));
    rooms_port_->setText(QString::fromStdString(port_buf_));
    rooms_tls_->setChecked(secure_);
    rooms_name_->setText(QString::fromStdString(name_buf_));
    upload_path_->setText(QString::fromStdString(upload_path_buf_));
}

void ClientQtWindow::syncBuffersFromLogin() {
    if (!login_page_) return;
    host_buf_ = crumblt::io::bounded_ui_text(
        crumblt::io::trim_copy(login_host_->text().toStdString()), 127);
    port_buf_ = crumblt::io::bounded_ui_text(
        crumblt::io::trim_copy(login_port_->text().toStdString()), 15);
    secure_ = login_tls_->isChecked();
    email_buf_ = crumblt::io::bounded_ui_text(
        crumblt::io::trim_copy(login_email_->text().toStdString()), 256);
    password_buf_ = login_password_->text().toStdString();
}

void ClientQtWindow::syncBuffersFromRooms() {
    if (!rooms_page_) return;
    host_buf_ = crumblt::io::bounded_ui_text(
        crumblt::io::trim_copy(rooms_host_->text().toStdString()), 127);
    port_buf_ = crumblt::io::bounded_ui_text(
        crumblt::io::trim_copy(rooms_port_->text().toStdString()), 15);
    secure_ = rooms_tls_->isChecked();
    name_buf_ = crumblt::io::bounded_ui_text(
        crumblt::io::trim_copy(rooms_name_->text().toStdString()), kMaxDisplayNameBytes);
    upload_path_buf_ = crumblt::io::bounded_ui_text(
        crumblt::io::trim_copy(upload_path_->text().toStdString()), 4096);
}

void ClientQtWindow::onRoomsConnectionEdited() {
    syncBuffersFromRooms();
    fetched_once_ = false;
    last_fetch_time_ = -1000.0;
}

std::string ClientQtWindow::currentBaseUrl() const {
    std::string host = crumblt::io::trim_copy(host_buf_);
    bool secure = secure_;
    const std::string lower_host = crumblt::io::ascii_lower(host);
    if (lower_host.rfind("https://", 0) == 0) {
        secure = true;
        host = host.substr(8);
    } else if (lower_host.rfind("wss://", 0) == 0) {
        secure = true;
        host = host.substr(6);
    } else if (lower_host.rfind("http://", 0) == 0) {
        secure = false;
        host = host.substr(7);
    } else if (lower_host.rfind("ws://", 0) == 0) {
        secure = false;
        host = host.substr(5);
    }
    while (!host.empty() && host.back() == '/') host.pop_back();
    if (host.find(':') != std::string::npos && host.find(']') == std::string::npos) {
        return std::string(secure ? "https://" : "http://") + host;
    }
    std::string port = crumblt::io::trim_copy(port_buf_);
    if (port.empty()) port = secure ? "443" : "8080";
    return std::string(secure ? "https://" : "http://") + host + ":" + port;
}

std::string ClientQtWindow::faceName() const {
    if (!cfg_.account_display_name.empty()) return cfg_.account_display_name;
    if (!cfg_.account_username.empty()) return "@" + cfg_.account_username;
    return std::string();
}

std::string ClientQtWindow::uploaderName() const {
    if (cfg_.account_login && !cfg_.account_user_id.empty()) return cfg_.account_user_id;
    if (cfg_.account_login && !cfg_.login_user_id.empty()) return cfg_.login_user_id;
    std::string name = crumblt::io::bounded_ui_text(
        crumblt::io::trim_copy(name_buf_), kMaxDisplayNameBytes);
    if (name.empty()) name = "anonymous";
    return name;
}

bool ClientQtWindow::hasScope(const std::string& scope) const {
    if (cfg_.skip_login && cfg_.bearer_token.empty()) return false;
    for (const auto& s : cfg_.login_scopes) if (s == scope) return true;
    return false;
}

bool ClientQtWindow::canInspect(const SupervisorRoom& room) const {
    if (cfg_.login_tier == "owner" || cfg_.login_tier == "tester") return true;
    return !cfg_.login_user_id.empty() && cfg_.login_user_id == room.uploaded_by;
}

bool ClientQtWindow::canTakeDown(const SupervisorRoom& room) const {
    if (cfg_.login_tier == "owner") return true;
    return !cfg_.login_user_id.empty() && cfg_.login_user_id == room.uploaded_by;
}

bool ClientQtWindow::canSpawn(const SupervisorRoom& room) const {
    (void)room;
    // Any logged-in token with room:join may start any room (matches the
    // supervisor gate); guests included.
    if (cfg_.skip_login) return true;
    return hasScope("room:join");
}

const SupervisorRoom* ClientQtWindow::selectedRoom() const {
    for (const auto& room : rooms_) {
        if (room.id == selected_room_) return &room;
    }
    return nullptr;
}

JoinMenuResult ClientQtWindow::makeJoinRequest(const std::string& room_id) const {
    JoinMenuResult result;
    result.action = JoinMenuResult::Action::JoinRoom;
    result.room_id = room_id;
    const std::string base = currentBaseUrl();
    std::string host;
    uint16_t sup_port = 0;
    std::string parse_error;
    if (crumblt::http::parse_base_url(base, host, sup_port, parse_error)) {
        result.host = host;
        result.port = sup_port;
        result.ws_path = "/room/" + room_id;
        std::string ws_error;
        if (!crumblt::http::derive_ws_url(base, result.ws_path, result.ws_url, ws_error,
                                           join_secure_policy())) {
            result.error = ws_error;
        }
    } else {
        // Never guess a ws:// fallback from an unparsable supervisor address.
        result.host = crumblt::io::trim_copy(host_buf_);
        result.port = 0;
        result.ws_path = "/room/" + room_id;
        result.error = "invalid supervisor address: " + parse_error;
    }
    const std::string face = faceName();
    result.username = join_username_for_display(face, uploaderName());
    result.face_name = face;
    return result;
}

void ClientQtWindow::shutdownWorker() {
    if (worker_.joinable()) worker_.join();
    work_.reset();
    fetching_ = uploading_ = spawning_ = logging_in_ = false;
}

// ---------------------------------------------------------------------------
// Auto login + worker request starts
// ---------------------------------------------------------------------------
void ClientQtWindow::initiateAutoLogin() {
    if (handed_token_tried_ || remembered_tried_ || demo_mode_) return;
    syncBuffersFromLogin();
    if (!cfg_.bearer_token.empty()) {
        handed_token_tried_ = true;
        startLogin(true);
        return;
    }
    remembered_tried_ = true;
    startRememberedLogin();
}

void ClientQtWindow::startLogin(bool handed) {
    if (logging_in_ || fetching_ || uploading_ || spawning_) return;
    const std::string tok = crumblt::io::trim_copy(cfg_.bearer_token);
    if (tok.empty()) { login_error_ = "invalid"; return; }
    if (worker_.joinable()) worker_.join();
    logging_in_ = true;
    login_error_.clear();
    auto state = std::make_shared<WorkState>();
    state->action = "login";
    state->handed = handed;
    state->login_token = tok;
    work_ = state;
    const std::string base = currentBaseUrl();
    worker_ = std::thread([state, base, tok]() {
        crumblt::supervisor_client::BearerLogin login;
        const bool ok = crumblt::supervisor_client::validate_bearer_token(base, tok, login);
        std::string enriched_email;
        const bool enriched = ok && enrich_login_from_saved_session(login, &enriched_email);
        if (enriched) sync_rooms_best_effort(base, tok);
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->ok = ok;
            state->error = ok ? std::string() : (login.error.empty() ? "invalid" : login.error);
            if (ok) {
                state->login_token = tok;
                state->login_user_id = login.user_id;
                state->login_tier = login.tier;
                state->login_scopes = login.scopes;
                state->login_display_name = login.display_name;
                state->login_username = login.username;
                state->login_email = enriched_email;
                if (enriched) state->account = true;
            }
        }
        state->done.store(true);
    });
}

void ClientQtWindow::startAccountLogin() {
    if (logging_in_ || fetching_ || uploading_ || spawning_) return;
    const std::string raw_email = crumblt::io::trim_copy(email_buf_);
    if (raw_email.empty() || password_buf_.empty()) {
        login_error_ = "enter your email or username, and your password";
        return;
    }
    // Pass the raw identifier through: sign_in resolves bare usernames
    // through the password-gated RPC (with a legacy fallback).
    const std::string email = raw_email;
    if (worker_.joinable()) worker_.join();
    logging_in_ = true;
    login_error_.clear();
    auto state = std::make_shared<WorkState>();
    state->action = "login";
    state->account = true;
    work_ = state;
    const std::string base = currentBaseUrl();
    const std::string password = password_buf_;
    const std::string session_path = supabase_session_path();
    worker_ = std::thread([state, base, email, password, session_path]() {
        SupabasePublicConfig pc = load_supabase_public_config();
        crumblt::supervisor_client::BearerLogin login;
        bool ok = false;
        if (pc.url.empty() || pc.anon_key.empty()) {
            login.error = "account login is not configured in this build";
        } else {
            ok = crumblt::supervisor_client::acquire_account_login(
                base, pc.url, pc.anon_key, email, password, session_path, login);
            if (ok) sync_rooms_best_effort(base, login.token);
        }
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->ok = ok;
            state->error = ok ? std::string()
                              : (login.error.empty() ? "invalid email or password" : login.error);
            if (ok) {
                state->login_token = login.token;
                state->login_display_name = login.display_name;
                state->login_username = login.username;
                state->login_user_id = login.user_id;
                state->login_tier = login.tier;
                state->login_scopes = login.scopes;
            }
        }
        state->done.store(true);
    });
}

void ClientQtWindow::startGuestLogin() {
    if (logging_in_ || fetching_ || uploading_ || spawning_) return;
    if (worker_.joinable()) worker_.join();
    logging_in_ = true;
    login_error_.clear();
    auto state = std::make_shared<WorkState>();
    state->action = "login";
    state->guest = true;
    work_ = state;
    const std::string base = currentBaseUrl();
    const std::string saved_device_token = load_device_token();
    worker_ = std::thread([state, base, saved_device_token]() {
        crumblt::supervisor_client::BearerLogin login;
        const bool ok = crumblt::supervisor_client::acquire_device_login(base, saved_device_token, login);
        if (ok && !login.token.empty()) (void)save_device_token(login.token);
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->ok = ok;
            state->error = ok ? std::string() : (login.error.empty() ? "invalid" : login.error);
            if (ok) {
                state->login_token = login.token;
                state->login_display_name = login.display_name;
                state->login_username = login.username;
                state->login_user_id = login.user_id;
                state->login_tier = login.tier;
                state->login_scopes = login.scopes;
            }
        }
        state->done.store(true);
    });
}

void ClientQtWindow::startRememberedLogin() {
    if (logging_in_ || cfg_.skip_login) return;
    if (worker_.joinable()) worker_.join();
    logging_in_ = true;
    login_error_.clear();
    auto state = std::make_shared<WorkState>();
    state->action = "login";
    state->account = true;
    state->remembered = true;
    work_ = state;
    const std::string base = currentBaseUrl();
    const std::string session_path = supabase_session_path();
    worker_ = std::thread([state, base, session_path]() {
        SupabasePublicConfig pc = load_supabase_public_config();
        crumblt::supervisor_client::BearerLogin login;
        bool ok = false;
        if (!pc.url.empty() && !pc.anon_key.empty()) {
            ok = crumblt::supervisor_client::acquire_remembered_login(
                base, pc.url, pc.anon_key, session_path, login);
            if (ok) sync_rooms_best_effort(base, login.token);
        }
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->ok = ok;
            state->error = ok ? std::string() : std::string();
            if (ok) {
                state->login_token = login.token;
                state->login_display_name = login.display_name;
                state->login_username = login.username;
                state->login_user_id = login.user_id;
                state->login_tier = login.tier;
                state->login_scopes = login.scopes;
            }
        }
        state->done.store(true);
    });
}

void ClientQtWindow::startFetch() {
    if (fetching_ || uploading_ || spawning_ || logging_in_ || demo_mode_) return;
    if (worker_.joinable()) worker_.join();
    fetching_ = true;
    auto state = std::make_shared<WorkState>();
    state->action = "fetch";
    work_ = state;
    const std::string base = currentBaseUrl();
    const std::string bearer = cfg_.bearer_token;
    worker_ = std::thread([state, base, bearer]() {
        std::vector<SupervisorRoom> rooms;
        std::string error;
        const bool ok = fetch_rooms_once(base, rooms, error, bearer);
        if (ok) sync_rooms_best_effort(base, bearer);
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->ok = ok;
            state->error = error;
            state->rooms = std::move(rooms);
        }
        state->done.store(true);
    });
}

void ClientQtWindow::startUpload() {
    if (fetching_ || uploading_ || spawning_ || logging_in_ || demo_mode_) return;
    const std::string path = crumblt::io::bounded_ui_text(crumblt::io::trim_copy(upload_path_buf_), 4096);
    if (path.empty()) {
        error_ = "choose a room JSON file to upload";
        return;
    }
    if (worker_.joinable()) worker_.join();
    uploading_ = true;
    message_.clear();
    error_.clear();
    auto state = std::make_shared<WorkState>();
    state->action = "upload";
    work_ = state;
    const std::string base = currentBaseUrl();
    const std::string uploader = uploaderName();
    const std::string bearer = cfg_.bearer_token;
    worker_ = std::thread([state, base, path, uploader, bearer]() {
        std::string room_id;
        std::string error;
        const bool ok = upload_room_file(base, path, uploader, room_id, error,
            [state](uint64_t sent, uint64_t total) {
                state->progress_bytes.store(sent);
                state->total_bytes.store(total);
            }, bearer);
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->ok = ok;
            state->error = error;
            state->uploaded_room_id = room_id;
        }
        state->done.store(true);
    });
}

void ClientQtWindow::startSpawn(const std::string& room_id) {
    if (fetching_ || uploading_ || spawning_ || logging_in_) return;
    if (!crumblt::supervisor_client::room_id_is_valid(room_id)) {
        error_ = "invalid room id";
        return;
    }
    const std::string base = currentBaseUrl();
    std::string host;
    uint16_t sup_port = 0;
    std::string parse_error;
    if (!crumblt::http::parse_base_url(base, host, sup_port, parse_error)) {
        error_ = "invalid supervisor address: " + parse_error;
        return;
    }
    if (worker_.joinable()) worker_.join();
    spawning_ = true;
    pending_join_room_ = room_id;
    error_.clear();
    auto state = std::make_shared<WorkState>();
    state->action = "spawn";
    work_ = state;
    const std::string bearer = cfg_.bearer_token;
    worker_ = std::thread([state, base, host, room_id, bearer]() {
        std::string error;
        uint16_t port = 0;
        std::string resolved_host;
        const bool ok = supervisor_prepare_room(base, room_id, true, resolved_host, port, error, bearer);
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->ok = ok;
            state->error = error;
            if (ok) {
                state->room.id = room_id;
                state->room.port = port;
            }
        }
        state->done.store(true);
    });
}

void ClientQtWindow::startTakeDown(const std::string& room_id, const std::string& action) {
    if (fetching_ || uploading_ || spawning_ || logging_in_) return;
    if (!crumblt::supervisor_client::room_id_is_valid(room_id)) { error_ = "invalid room id"; return; }
    if (worker_.joinable()) worker_.join();
    spawning_ = true;  // reuse busy flag so join/upload stay disabled
    error_.clear();
    auto state = std::make_shared<WorkState>();
    state->action = "takedown";
    state->uploaded_room_id = action;
    state->room.id = room_id;
    work_ = state;
    const std::string base = currentBaseUrl();
    const std::string bearer = cfg_.bearer_token;
    worker_ = std::thread([state, base, room_id, action, bearer]() {
        std::string error;
        const bool ok = crumblt::supervisor_client::supervisor_room_action(base, room_id, action, bearer, error);
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->ok = ok;
            state->error = error;
        }
        state->done.store(true);
    });
}

void ClientQtWindow::pollWork() {
    if (!work_ || !work_->done.load()) return;
    if (worker_.joinable()) worker_.join();
    auto state = work_;
    work_.reset();

    std::string action;
    bool ok = false;
    std::string error;
    std::vector<SupervisorRoom> rooms;
    std::string uploaded_id;
    std::string login_token;
    std::string login_display_name;
    std::string login_username;
    std::string login_email;
    std::string login_user_id;
    std::string login_tier;
    std::vector<std::string> login_scopes;
    bool login_guest = false;
    bool login_account = false;
    bool login_remembered = false;
    bool login_handed = false;
    uint16_t spawned_port = 0;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        action = state->action;
        ok = state->ok;
        error = state->error;
        rooms = state->rooms;
        uploaded_id = state->uploaded_room_id;
        login_token = state->login_token;
        login_display_name = state->login_display_name;
        login_username = state->login_username;
        login_email = state->login_email;
        login_user_id = state->login_user_id;
        login_tier = state->login_tier;
        login_scopes = state->login_scopes;
        login_guest = state->guest;
        login_account = state->account;
        login_remembered = state->remembered;
        login_handed = state->handed;
        spawned_port = state->room.port;
    }

    if (action == "login") {
        logging_in_ = false;
        if (ok) {
            cfg_.bearer_token = login_token;
            cfg_.guest_login = login_guest;
            cfg_.account_login = login_account;
            if (login_account) {
                cfg_.account_user_id = login_user_id;
                cfg_.account_display_name = login_display_name;
                cfg_.account_username = login_username;
                const std::string typed_email = crumblt::io::trim_copy(email_buf_);
                cfg_.account_email = login_email.empty() ? typed_email : login_email;
            }
            cfg_.login_user_id = login_user_id;
            cfg_.login_tier = login_tier;
            cfg_.login_scopes = login_scopes;
            logged_in_ = true;
            login_error_.clear();
            password_buf_.clear();
            if (login_password_) login_password_->clear();
            fetched_once_ = false;
            last_fetch_time_ = -1000.0;
            showRooms();
        } else if (!login_remembered && !login_handed) {
            login_error_ = error.empty() ? "invalid" : error;
        }
    } else if (action == "takedown") {
        spawning_ = false;
        if (ok) {
            message_ = "Room " + uploaded_id + " complete";
            error_.clear();
            last_fetch_time_ = -1000.0;
        } else {
            error_ = (uploaded_id == "delete" ? "Could not delete room: " : "Could not stop room: ") + error;
        }
    } else if (action == "fetch") {
        fetching_ = false;
        fetched_once_ = true;
        if (ok) {
            rooms_ = std::move(rooms);
            room_list_dirty_ = true;
            error_.clear();
            bool selection_valid = false;
            for (const auto& room : rooms_) {
                if (room.id == selected_room_) { selection_valid = true; break; }
            }
            if (!selection_valid) {
                selected_room_.clear();
                for (const auto& room : rooms_) {
                    if (room.active) { selected_room_ = room.id; break; }
                }
                if (selected_room_.empty() && !rooms_.empty()) selected_room_ = rooms_.front().id;
            }
        } else {
            error_ = "Supervisor error: " + error;
        }
    } else if (action == "upload") {
        uploading_ = false;
        if (ok) {
            message_ = "Uploaded room " + uploaded_id + " (website listing synced)";
            error_.clear();
            selected_room_ = uploaded_id;
            room_list_dirty_ = true;
            last_fetch_time_ = -1000.0;
        } else {
            error_ = "Upload rejected: " + error;
        }
    } else if (action == "spawn") {
        spawning_ = false;
        if (ok && spawned_port != 0) {
            JoinMenuResult result = makeJoinRequest(pending_join_room_);
            pending_join_room_.clear();
            showHandshake(result);
        } else {
            error_ = "Could not start room: " + error;
            pending_join_room_.clear();
        }
    }

    if (stack_->currentWidget() == login_page_) syncLoginUi();
    else if (stack_->currentWidget() == rooms_page_) syncRoomsUi();
    else if (stack_->currentWidget() == handshake_page_) syncHandshakeUi();
}

// ---------------------------------------------------------------------------
// Page switching and handshake
// ---------------------------------------------------------------------------
void ClientQtWindow::showLogin() {
    populateLoginFields();
    stack_->setCurrentWidget(login_page_);
    syncLoginUi();
}

void ClientQtWindow::showRooms() {
    demo_handshake_ = false;
    populateRoomsFields();
    stack_->setCurrentWidget(rooms_page_);
    syncRoomsUi();
}

void ClientQtWindow::showHandshake(const JoinMenuResult& request) {
    join_request_ = request;
    demo_handshake_ = false;
    stack_->setCurrentWidget(handshake_page_);
    startHandshakeAttempt();
    syncHandshakeUi();
}

void ClientQtWindow::teardownConnection() {
    crumblt::client_session::teardown_connection(session_, true);
    session_ = crumblt::client_session::SessionState{};
}

void ClientQtWindow::startHandshakeAttempt() {
    teardownConnection();
    play_recorded_this_attempt_ = false;
    if (!join_request_.error.empty()) {
        session_.phase = crumblt::client_session::SessionState::Phase::Failed;
        session_.error = join_request_.error;
    } else if (join_request_.ws_url.empty()) {
        session_.phase = crumblt::client_session::SessionState::Phase::Failed;
        session_.error = "missing WebSocket join URL";
    } else {
        if (!cfg_.bearer_token.empty()) crumblt::client_session::g_join_bearer = cfg_.bearer_token;
        std::string connect_error;
        const std::string log_name = options_.display_name.empty() ? std::string("Client") : options_.display_name;
        if (!crumblt::client_session::begin_connection(
                session_, join_request_.host, join_request_.port, token_,
                join_request_.username, join_request_.room_id, join_request_.ws_url, connect_error)) {
            session_.phase = crumblt::client_session::SessionState::Phase::Failed;
            session_.error = connect_error;
        } else {
            session_.face_name = join_request_.face_name;
            std::cout << "[" << log_name << "] Join state: connecting to " << session_.ws_url << "\n";
        }
    }
    syncHandshakeUi();
}

void ClientQtWindow::tickHandshake() {
    if (demo_handshake_) return;
    if (session_.host &&
        session_.phase != crumblt::client_session::SessionState::Phase::Failed &&
        session_.phase != crumblt::client_session::SessionState::Phase::Joined) {
        ENetEvent event;
        int serviced = 0;
        const std::string log_name = options_.display_name.empty() ? std::string("Client") : options_.display_name;
        while (session_.host &&
               session_.phase != crumblt::client_session::SessionState::Phase::Failed &&
               session_.phase != crumblt::client_session::SessionState::Phase::Joined &&
               serviced < 64 &&
               enet_host_service(session_.host, &event, 0) > 0) {
            ++serviced;
            crumblt::client_session::handle_handshake_event(session_, event, log_name);
        }
        crumblt::client_session::update_handshake_timeout(session_);
        if (session_.phase == crumblt::client_session::SessionState::Phase::Failed) {
            crumblt::client_session::teardown_connection(session_, true);
        }
    }
    if (session_.phase == crumblt::client_session::SessionState::Phase::Joined) {
        if (cfg_.account_login && !play_recorded_this_attempt_) {
            // Record the play only once the join completed, so the
            // supervisor sees an active tunnel for this identity and can
            // issue the signed play receipt Supabase requires.
            play_recorded_this_attempt_ = true;
            const std::string played_room = join_request_.room_id.empty()
                ? session_.room_id : join_request_.room_id;
            const std::string supervisor_base = currentBaseUrl();
            const std::string bearer = cfg_.bearer_token;
            std::thread([supervisor_base, played_room, bearer]() {
                record_play_best_effort(supervisor_base, played_room, bearer);
            }).detach();
        }
        enterWorld();
    }
}

void ClientQtWindow::enterWorld() {
    WorldLaunch launch;
    launch.client_name = join_request_.username.empty() ? uploaderName() : join_request_.username;
    launch.face_name = join_request_.face_name;
    launch.initial_chat = options_.initial_chat;
    launch.simulate_wasd = options_.simulate_wasd;
    launch.duration_seconds = options_.duration_seconds;
    launch.max_packets = options_.max_packets;
    launch.simulated_loss_rate = options_.simulated_loss_rate;
    launch.verbose_network = options_.verbose_network;
    launch.latency_probe = options_.latency_probe;
    stack_->setCurrentWidget(world_page_);
    world_page_->start(session_, launch);
}

void ClientQtWindow::onWorldFinished(bool quit) {
    if (world_page_) world_page_->stop();
    teardownConnection();
    if (quit) {
        QCoreApplication::quit();
        return;
    }
    showRooms();
}

void ClientQtWindow::tick() {
    pollWork();
    QWidget* current = stack_ ? stack_->currentWidget() : nullptr;
    if (current == login_page_) {
        syncLoginUi();
    } else if (current == rooms_page_) {
        if (!demo_mode_ && !logging_in_ && !fetching_ && !uploading_ && !spawning_ &&
            (now_seconds() - last_fetch_time_ > 3.0 || !fetched_once_)) {
            last_fetch_time_ = now_seconds();
            syncBuffersFromRooms();
            startFetch();
        }
        syncRoomsUi();
    } else if (current == handshake_page_) {
        tickHandshake();
        if (stack_->currentWidget() == handshake_page_) syncHandshakeUi();
    }
}

// ---------------------------------------------------------------------------
// UI state sync
// ---------------------------------------------------------------------------
void ClientQtWindow::syncLoginUi() {
    if (!login_page_) return;
    const bool guest_busy = logging_in_ && work_ && work_->guest;
    login_button_->setText((logging_in_ && !guest_busy) ? QStringLiteral("Signing in...")
                                                        : QStringLiteral("Log in"));
    guest_button_->setText(guest_busy ? QStringLiteral("Getting guest token...")
                                      : QStringLiteral("Continue as Guest"));
    login_button_->setEnabled(!logging_in_);
    guest_button_->setEnabled(!logging_in_);
    login_info_label_->setVisible(logging_in_ && login_error_.empty());
    login_error_label_->setText(QString::fromStdString(login_error_));
    login_error_label_->setVisible(!login_error_.empty());
}

void ClientQtWindow::syncHandshakeUi() {
    if (!handshake_page_) return;
    hs_room_->setText(QString::fromStdString(join_request_.room_id));
    const std::string display = !join_request_.face_name.empty()
        ? join_request_.face_name
        : (session_.username.empty() ? join_request_.username : session_.username);
    hs_name_->setText(display.empty() ? QStringLiteral("Player") : QString::fromStdString(display));

    using Phase = crumblt::client_session::SessionState::Phase;
    QString status;
    bool failed = false;
    switch (session_.phase) {
        case Phase::Connecting:
            status = QStringLiteral("Status: connecting...");
            break;
        case Phase::AwaitingAccept:
            status = QStringLiteral("Status: connected - waiting for join acceptance...");
            break;
        case Phase::AwaitingSnapshot:
            status = QStringLiteral("Status: accepted as %1 - waiting for snapshot...")
                .arg(QString::fromStdString(!join_request_.face_name.empty()
                                                ? join_request_.face_name : session_.user_id));
            break;
        case Phase::Failed:
            status = QStringLiteral("Status: connection failed.");
            failed = true;
            break;
        case Phase::Joined:
            status = QStringLiteral("Status: joined - entering room...");
            break;
    }
    hs_status_->setText(status);
    hs_error_->setText(QStringLiteral("Error: %1").arg(QString::fromStdString(session_.error)));
    hs_error_->setVisible(failed && !session_.error.empty());
    hs_retry_->setVisible(failed);
    hs_back_->setVisible(failed);
    hs_cancel_->setVisible(!failed);
    hs_quit_->setVisible(!failed);
    hs_retry_->setEnabled(!failed || !logging_in_);
}

void ClientQtWindow::rebuildRoomList() {
    if (!room_list_) return;
    const QSignalBlocker blocker(room_list_);
    room_list_->clear();
    QTreeWidgetItem* selected_item = nullptr;

    std::vector<const SupervisorRoom*> ordered;
    ordered.reserve(rooms_.size());
    for (const auto& room : rooms_) if (room.active) ordered.push_back(&room);
    for (const auto& room : rooms_) if (!room.active) ordered.push_back(&room);

    for (const SupervisorRoom* rp : ordered) {
        const SupervisorRoom& room = *rp;
        auto* item = new QTreeWidgetItem(room_list_);
        item->setText(0, QStringLiteral("%1  [%2]")
                             .arg(QString::fromStdString(room.name), QString::fromStdString(room.id)));
        item->setData(0, Qt::UserRole, QString::fromStdString(room.id));
        item->setText(1, statusBadge(room));
        item->setText(2, QStringLiteral("%1/%2").arg(room.players).arg(room.max_occupants));
        item->setText(3, room.uploaded_by.empty() ? QStringLiteral("-")
                                                  : QString::fromStdString(room.uploaded_by));
        QColor badge_color(138, 138, 148);
        if (room.active) badge_color = QColor(0x64, 0xE0, 0x8A);
        else if (room.faulted || room.quarantined) badge_color = QColor(0xFF, 0x6B, 0x72);
        item->setForeground(1, badge_color);
        item->setTextAlignment(1, Qt::AlignLeft | Qt::AlignVCenter);
        item->setTextAlignment(2, Qt::AlignLeft | Qt::AlignVCenter);
        if (room.id == selected_room_) selected_item = item;
    }
    if (selected_item) {
        room_list_->setCurrentItem(selected_item);
        room_list_->scrollToItem(selected_item);
    }
    room_list_dirty_ = false;
}

void ClientQtWindow::syncRoomsUi() {
    if (!rooms_page_) return;
    const SupervisorRoom* selected = selectedRoom();
    int active_count = 0;
    for (const auto& room : rooms_) if (room.active) ++active_count;

    const bool has_rooms = !rooms_.empty();
    room_list_->setVisible(has_rooms);
    rooms_empty_->setVisible(!has_rooms);
    if (!has_rooms) {
        QString empty_text;
        if (fetching_) empty_text = QStringLiteral("Fetching rooms from supervisor...");
        else if (fetched_once_ && error_.empty()) empty_text = QStringLiteral("No rooms have been uploaded yet.");
        else empty_text = QStringLiteral("No rooms available.");
        rooms_empty_->setText(empty_text);
    }
    if (room_list_dirty_) rebuildRoomList();

    rooms_count_->setText(QStringLiteral("Rooms (%1 active / %2 total)")
                              .arg(active_count).arg(static_cast<int>(rooms_.size())));

    if (logged_in_ && !cfg_.login_user_id.empty()) {
        std::string face;
        if (cfg_.account_login) {
            if (!cfg_.account_display_name.empty()) face = cfg_.account_display_name;
            else if (!cfg_.account_username.empty()) face = "@" + cfg_.account_username;
            else face = cfg_.login_user_id;
        } else {
            face = cfg_.login_user_id;
        }
        const std::string tier = cfg_.login_tier.empty() ? "user" : cfg_.login_tier;
        const std::string kind = cfg_.guest_login ? ", guest" : (cfg_.account_login ? ", account" : "");
        rooms_signed_in_->setText(QStringLiteral("Signed in as %1 (%2%3)")
                                      .arg(QString::fromStdString(face), QString::fromStdString(tier),
                                           QString::fromStdString(kind)));
    } else {
        rooms_signed_in_->clear();
    }
    rooms_id_->setText(QStringLiteral("id: %1").arg(
        cfg_.token.empty() ? QStringLiteral("(pending)")
                           : QString::fromStdString(crumblt::identity::token_tag(cfg_.token).substr(0, 8))));

    rooms_error_->setText(QString::fromStdString(error_));
    rooms_error_->setVisible(!error_.empty());
    rooms_message_->setText(QString::fromStdString(message_));
    rooms_message_->setVisible(!message_.empty());

    upload_hint_->setVisible(fetched_once_ && active_count == 0);

    if (selected) {
        QString selected_text = QStringLiteral("Selected: %1 (%2)")
            .arg(QString::fromStdString(selected->name), QString::fromStdString(selected->id));
        if (selected->quarantined) selected_text += QStringLiteral("  -  quarantined - cannot start");
        rooms_selected_->setText(selected_text);
        rooms_selected_->setVisible(true);
    } else {
        rooms_selected_->setVisible(false);
    }

    if (selected && canInspect(*selected)) {
        rooms_internal_->setText(
            QStringLiteral("Internal: status=%1 port=%2 players=%3/%4 uploaded_by=%5 last_active=%6")
                .arg(QString::fromStdString(selected->status)).arg(selected->port)
                .arg(selected->players).arg(selected->max_occupants)
                .arg(QString::fromStdString(selected->uploaded_by),
                     QString::fromStdString(selected->last_active)));
        rooms_internal_->setVisible(true);
    } else {
        rooms_internal_->setVisible(false);
    }

    const bool busy = fetching_ || uploading_ || spawning_ || logging_in_;
    const bool can_refresh = !busy && !demo_mode_;
    refresh_button_->setText(fetching_ ? QStringLiteral("Refreshing...") : QStringLiteral("Refresh"));
    refresh_button_->setEnabled(can_refresh);

    bool join_disabled = !selected || busy || selected->quarantined ||
        (selected->active && selected->port == 0) ||
        (!selected->active && !canSpawn(*selected));
    if (selected && selected->active && selected->port != 0) join_disabled = busy;
    join_button_->setText(spawning_ ? QStringLiteral("Starting room...")
        : (selected && !selected->active ? QStringLiteral("Start && Join") : QStringLiteral("Join")));
    join_button_->setEnabled(!join_disabled);

    const bool owner_takedown = selected && canTakeDown(*selected);
    stop_button_->setVisible(owner_takedown);
    delete_button_->setVisible(owner_takedown);
    stop_button_->setEnabled(!busy);
    delete_button_->setEnabled(!busy);

    rooms_host_->setEnabled(!logging_in_);
    rooms_port_->setEnabled(!logging_in_);
    rooms_tls_->setEnabled(!logging_in_);
    rooms_name_->setEnabled(!logging_in_);

    const bool path_empty = crumblt::io::trim_copy(upload_path_buf_).empty();
    const bool upload_scope_ok = !(logged_in_ && !cfg_.login_scopes.empty() && !hasScope("room:upload"));
    const bool can_edit_upload = !busy;
    browse_button_->setEnabled(can_edit_upload);
    upload_button_->setEnabled(!(busy || path_empty || !upload_scope_ok || demo_mode_));
    upload_button_->setText(uploading_ ? QStringLiteral("Uploading...") : QStringLiteral("Upload"));

    if (uploading_) {
        const uint64_t sent = work_ ? work_->progress_bytes.load() : 0;
        const uint64_t total = work_ ? work_->total_bytes.load() : 0;
        const double frac = total > 0
            ? std::clamp(static_cast<double>(sent) / static_cast<double>(total), 0.0, 1.0)
            : 0.0;
        upload_progress_->setValue(static_cast<int>(std::lround(frac * 1000.0)));
        upload_progress_->setFormat(QStringLiteral("%1 / %2 bytes")
                                        .arg(static_cast<qulonglong>(sent))
                                        .arg(static_cast<qulonglong>(total)));
        upload_progress_->setVisible(true);
    } else {
        upload_progress_->setVisible(false);
    }
}

// ---------------------------------------------------------------------------
// Button handlers
// ---------------------------------------------------------------------------
void ClientQtWindow::onLoginClicked() {
    if (logging_in_) return;
    syncBuffersFromLogin();
    startAccountLogin();
    syncLoginUi();
}

void ClientQtWindow::onGuestClicked() {
    if (logging_in_) return;
    syncBuffersFromLogin();
    startGuestLogin();
    syncLoginUi();
}

void ClientQtWindow::onRefreshClicked() {
    if (fetching_ || uploading_ || spawning_ || logging_in_) return;
    syncBuffersFromRooms();
    last_fetch_time_ = now_seconds();
    startFetch();
    syncRoomsUi();
}

void ClientQtWindow::onJoinClicked() {
    if (fetching_ || uploading_ || spawning_ || logging_in_) return;
    syncBuffersFromRooms();
    const SupervisorRoom* selected = selectedRoom();
    if (!selected) return;
    if (demo_mode_) {
        showDemoHandshake();
        return;
    }
    const bool disabled = selected->quarantined ||
        (selected->active && selected->port == 0) ||
        (!selected->active && !canSpawn(*selected));
    if (disabled) return;
    if (selected->active && selected->port != 0) {
        showHandshake(makeJoinRequest(selected->id));
    } else {
        startSpawn(selected->id);
        syncRoomsUi();
    }
}

void ClientQtWindow::onStopClicked() {
    const SupervisorRoom* selected = selectedRoom();
    if (selected) {
        startTakeDown(selected->id, "stop");
        syncRoomsUi();
    }
}

void ClientQtWindow::onDeleteClicked() {
    const SupervisorRoom* selected = selectedRoom();
    if (selected) {
        startTakeDown(selected->id, "delete");
        syncRoomsUi();
    }
}

void ClientQtWindow::onBrowseClicked() {
    if (fetching_ || uploading_ || spawning_ || logging_in_) return;
    const QString path = QFileDialog::getOpenFileName(
        this, QStringLiteral("Choose a room JSON"),
        QString(), QStringLiteral("Room JSON (*.json);;All files (*.*)"));
    if (path.isEmpty()) return;
    upload_path_buf_ = crumblt::io::bounded_ui_text(path.toStdString(), 4096);
    upload_path_->setText(QString::fromStdString(upload_path_buf_));
    syncRoomsUi();
}

void ClientQtWindow::onUploadClicked() {
    if (fetching_ || uploading_ || spawning_ || logging_in_) return;
    syncBuffersFromRooms();
    startUpload();
    syncRoomsUi();
}

void ClientQtWindow::onPlayLocalClicked() {
    if (logging_in_) return;
    std::string launch_error;
    const std::string client_exe_dir = QCoreApplication::applicationDirPath().toStdString();
    if (launch_studio_process(client_exe_dir, launch_error)) {
        std::cout << "[Client] Launched Crumblt Studio (Play Local).\n";
        QCoreApplication::quit();
    } else {
        error_ = "Could not launch Studio: " + launch_error;
        syncRoomsUi();
    }
}

void ClientQtWindow::onRoomSelectionChanged() {
    if (!room_list_) return;
    QTreeWidgetItem* item = room_list_->currentItem();
    if (!item) return;
    const std::string id = item->data(0, Qt::UserRole).toString().toStdString();
    if (id.empty() || id == selected_room_) return;
    selected_room_ = id;
    syncRoomsUi();
}

void ClientQtWindow::onHandshakeRetry() {
    if (demo_handshake_) return;
    startHandshakeAttempt();
    syncHandshakeUi();
}

void ClientQtWindow::onHandshakeBack() {
    teardownConnection();
    demo_handshake_ = false;
    showRooms();
    last_fetch_time_ = -1000.0;
}

void ClientQtWindow::onHandshakeCancel() {
    if (!demo_handshake_) teardownConnection();
    demo_handshake_ = false;
    showRooms();
    last_fetch_time_ = -1000.0;
}

// ---------------------------------------------------------------------------
// Developer actions (visual checks without a server)
// ---------------------------------------------------------------------------
void ClientQtWindow::applyDemoAccount() {
    demo_mode_ = true;
    logged_in_ = true;
    logging_in_ = false;
    cfg_.bearer_token = "demo-bearer";
    cfg_.guest_login = false;
    cfg_.account_login = true;
    cfg_.login_user_id = "usr_demo";
    cfg_.login_tier = "owner";
    cfg_.login_scopes = {"room:join", "room:upload", "room:inspect", "room:admin"};
    cfg_.account_user_id = "usr_demo";
    cfg_.account_display_name = "Avery";
    cfg_.account_username = "avery";
    cfg_.account_email = "avery@example.com";
    error_.clear();
    message_.clear();
}

void ClientQtWindow::enterDemoRooms() {
    applyDemoAccount();
    rooms_.clear();
    auto add_room = [this](const std::string& id, const std::string& name, const std::string& status,
                           bool active, bool faulted, bool quarantined, uint32_t players,
                           const std::string& uploader, uint16_t port) {
        SupervisorRoom room;
        room.id = id;
        room.name = name;
        room.status = status;
        room.uploaded_by = uploader;
        room.last_active = "just now";
        room.active = active;
        room.faulted = faulted;
        room.quarantined = quarantined;
        room.players = players;
        room.max_occupants = 24;
        room.port = port;
        rooms_.push_back(std::move(room));
    };
    add_room("room_demo_4f2a", "Neon District", "running", true, false, false, 3, "usr_demo", 7801);
    add_room("room_demo_91bc", "Sky Islands", "running", true, false, false, 1, "usr_mira", 7802);
    add_room("room_demo_7c30", "Test Room", "stopped", false, false, false, 0, "usr_demo", 0);
    add_room("room_demo_2e18", "Faulted Sandbox", "quarantined", false, true, true, 0, "usr_mira", 0);
    selected_room_ = "room_demo_4f2a";
    fetched_once_ = true;
    fetching_ = false;
    uploading_ = false;
    spawning_ = false;
    room_list_dirty_ = true;
    if (upload_path_buf_.empty()) upload_path_buf_ = "rooms/Test_Room.json";
    showRooms();
}

void ClientQtWindow::showDemoHandshake() {
    demo_handshake_ = true;
    join_request_ = JoinMenuResult{};
    join_request_.action = JoinMenuResult::Action::JoinRoom;
    join_request_.room_id = "room_demo_4f2a";
    join_request_.host = "127.0.0.1";
    join_request_.port = 8080;
    join_request_.ws_path = "/room/room_demo_4f2a";
    join_request_.ws_url = "ws://127.0.0.1:8080/room/room_demo_4f2a";
    join_request_.username = "usr_demo";
    join_request_.face_name = "Avery";
    teardownConnection();
    session_.phase = crumblt::client_session::SessionState::Phase::AwaitingAccept;
    session_.ip = join_request_.host;
    session_.port = join_request_.port;
    session_.ws_url = join_request_.ws_url;
    session_.room_id = join_request_.room_id;
    session_.username = join_request_.username;
    session_.face_name = join_request_.face_name;
    stack_->setCurrentWidget(handshake_page_);
    syncHandshakeUi();
}

void ClientQtWindow::enterDemoWorld() {
    applyDemoAccount();
    demo_handshake_ = false;
    join_request_ = JoinMenuResult{};
    join_request_.room_id = "room_demo_4f2a";
    join_request_.username = "usr_demo";
    join_request_.face_name = "Avery";

    teardownConnection();
    session_.host = enet_host_create(nullptr, 1, 2, 0, 0);
    session_.peer = nullptr;
    session_.phase = crumblt::client_session::SessionState::Phase::Joined;
    session_.ip = "127.0.0.1";
    session_.port = 8080;
    session_.ws_url = "ws://127.0.0.1:8080/room/room_demo_4f2a";
    session_.room_id = "room_demo_4f2a";
    session_.resolved_room_id = "Neon District";
    session_.username = "Avery";
    session_.face_name = "Avery";
    session_.user_id = "usr_demo";
    session_.entity_id = 7;
    session_.players = 3;
    session_.max_occupants = 24;

    using crumblt::ecs::EntitySnapshot;
    auto make_prim = [](uint32_t id, crumblt::math::Vec3 pos, float scale_y, const char* asset,
                        crumblt::math::Vec3 tint, bool avatar) {
        EntitySnapshot e;
        e.id = id;
        e.has_transform = true;
        e.transform.position = pos;
        e.transform.rotation = crumblt::math::Quat{0.0f, 0.0f, 0.0f, 1.0f};
        e.transform.scale = crumblt::math::Vec3{1.0f, scale_y, 1.0f};
        if (avatar) {
            e.has_avatar = true;
            e.avatar = crumblt::ecs::Avatar{"usr_demo", "Avery", 0};
            e.has_name = true;
            e.name = crumblt::ecs::Name{"Avery"};
        } else {
            e.has_mesh = true;
            e.mesh.mesh_asset = asset;
            e.mesh.tint_color = tint;
            e.mesh.is_visible = true;
            e.mesh.cast_shadows = true;
        }
        return e;
    };

    EntitySnapshot baseplate = make_prim(
        0, crumblt::math::Vec3{0.0f, -0.5f, 0.0f}, 1.0f, "models/primitive_cube.obj",
        crumblt::math::Vec3{0.20f, 0.22f, 0.26f}, false);
    baseplate.transform.scale = crumblt::math::Vec3{100.0f, 1.0f, 100.0f};
    baseplate.has_name = true;
    baseplate.name = crumblt::ecs::Name{"Baseplate"};
    session_.snapshot.entities.push_back(baseplate);

    session_.snapshot.entities.push_back(make_prim(
        1, crumblt::math::Vec3{-2.4f, 0.51f, -0.6f}, 1.0f, "models/primitive_cube.obj",
        crumblt::math::Vec3{0.85f, 0.24f, 0.28f}, false));
    session_.snapshot.entities.push_back(make_prim(
        2, crumblt::math::Vec3{0.0f, 0.55f, 0.9f}, 1.1f, "ugc_orb",
        crumblt::math::Vec3{0.95f, 0.55f, 0.20f}, false));
    session_.snapshot.entities.push_back(make_prim(
        3, crumblt::math::Vec3{2.2f, 0.5f, -0.8f}, 1.0f, "ugc_pyramid",
        crumblt::math::Vec3{0.30f, 0.65f, 0.95f}, false));
    session_.snapshot.entities.push_back(make_prim(
        7, crumblt::math::Vec3{0.0f, 1.0f, 0.0f}, 1.0f, "", {}, true));
    EntitySnapshot remote = make_prim(
        8, crumblt::math::Vec3{2.0f, 1.0f, 1.0f}, 1.0f, "", {}, true);
    remote.avatar = crumblt::ecs::Avatar{"usr_blake", "Blake", 0};
    remote.name = crumblt::ecs::Name{"Blake"};
    session_.snapshot.entities.push_back(remote);

    session_.snapshot.tick = 1;
    session_.snapshot.room_name = "Neon District";
    session_.snapshot.apply_to(session_.registry);
    session_.connected = true;
    session_.accepted = true;
    session_.has_snapshot = true;

    WorldLaunch launch;
    launch.client_name = "Avery";
    launch.face_name = "Avery";
    launch.initial_chat = "Welcome to the room!";
    launch.duration_seconds = -1;
    stack_->setCurrentWidget(world_page_);
    world_page_->start(session_, launch);
}

void ClientQtWindow::runDevAction(const QString& action) {
    const std::string act = action.trimmed().toLower().toStdString();
    if (act == "guest") {
        syncBuffersFromLogin();
        startGuestLogin();
        syncLoginUi();
    } else if (act == "rooms" || act == "demo-rooms") {
        enterDemoRooms();
    } else if (act == "handshake" || act == "demo-handshake") {
        enterDemoRooms();
        showDemoHandshake();
    } else if (act == "world" || act == "demo-world") {
        enterDemoWorld();
    } else if (act == "login-error") {
        login_error_ = "invalid email or password";
        syncLoginUi();
    } else {
        std::cerr << "[Client] Unknown CRUMBLT_QT_ACTION: " << act << "\n";
    }
}

} // namespace crumblt::client_qt
