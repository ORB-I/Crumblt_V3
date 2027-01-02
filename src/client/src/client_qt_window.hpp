#pragma once

#include <QMainWindow>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "client_qt_world.hpp"
#include "client_session.hpp"
#include "join_types.hpp"

class QCheckBox;
class QCloseEvent;
class QFrame;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;
class QStackedWidget;
class QTimer;
class QTreeWidget;
class QTreeWidgetItem;
class QWidget;

namespace crumblt::client_qt {

// Launch options for the Qt client shell (parsed in main_qt.cpp).
struct ClientQtOptions {
    std::string supervisor_url;
    std::string display_name{"Player"};
    std::string token;         // local client identity token (WS/join token)
    std::string bearer_token;  // handed admin/device bearer (--bearer/--admin-token/--bearer-file)
    std::string upload_path;
    std::string selected_room;
    std::string initial_chat;
    bool simulate_wasd{false};
    int duration_seconds{-1};
    int max_packets{-1};
    float simulated_loss_rate{0.0f};
    bool verbose_network{false};
    bool latency_probe{false};
};

// Qt 6 Widgets client shell: login page -> room browser -> handshake page ->
// in-world WorldPage (OpenGL viewport + Qt overlays). Networking, login and
// room logic reuse the same helpers as the headless client path.
class ClientQtWindow : public QMainWindow {
    Q_OBJECT
public:
    explicit ClientQtWindow(ClientQtOptions options, QWidget* parent = nullptr);
    ~ClientQtWindow() override;

    // Developer hook used by CRUMBLT_QT_ACTION for visual checks.
    void runDevAction(const QString& action);

protected:
    void closeEvent(QCloseEvent* event) override;

private:
    struct WorkState {
        std::mutex mutex;
        std::atomic<bool> done{false};
        std::atomic<uint64_t> progress_bytes{0};
        std::atomic<uint64_t> total_bytes{0};
        bool ok{false};
        std::string error;
        std::string action;  // fetch | upload | spawn | login | takedown
        std::vector<SupervisorRoom> rooms;
        SupervisorRoom room;
        std::string uploaded_room_id;
        std::string login_token;
        std::string login_display_name;
        std::string login_username;
        std::string login_email;
        std::string login_user_id;
        std::string login_tier;
        std::vector<std::string> login_scopes;
        bool guest{false};
        bool account{false};
        bool remembered{false};
        bool handed{false};
    };

    QWidget* buildLoginPage();
    QWidget* buildRoomsPage();
    QWidget* buildHandshakePage();

    void initiateAutoLogin();
    void shutdownWorker();
    void pollWork();

    // Login
    void startLogin(bool handed);
    void startGuestLogin();
    void startAccountLogin();
    void startRememberedLogin();

    // Room browser
    void startFetch();
    void startUpload();
    void startSpawn(const std::string& room_id);
    void startTakeDown(const std::string& room_id, const std::string& action);
    void rebuildRoomList();
    void syncRoomsUi();
    void syncLoginUi();
    void syncHandshakeUi();

    // Page switching / handshake / world
    void showLogin();
    void showRooms();
    void showHandshake(const JoinMenuResult& request);
    void startHandshakeAttempt();
    void teardownConnection();
    void tickHandshake();
    void enterWorld();
    void onWorldFinished(bool quit);
    void tick();

    // Button handlers
    void onLoginClicked();
    void onGuestClicked();
    void onRefreshClicked();
    void onJoinClicked();
    void onStopClicked();
    void onDeleteClicked();
    void onBrowseClicked();
    void onUploadClicked();
    void onPlayLocalClicked();
    void onRoomSelectionChanged();
    void onHandshakeRetry();
    void onHandshakeBack();
    void onHandshakeCancel();

    // Demo/dev helpers
    void applyDemoAccount();
    void enterDemoRooms();
    void showDemoHandshake();
    void enterDemoWorld();

    // State helpers
    void initSupervisorFields();
    void syncBuffersFromLogin();
    void syncBuffersFromRooms();
    void populateLoginFields();
    void populateRoomsFields();
    void onRoomsConnectionEdited();
    std::string currentBaseUrl() const;
    std::string faceName() const;
    std::string uploaderName() const;
    bool hasScope(const std::string& scope) const;
    bool canInspect(const SupervisorRoom& room) const;
    bool canTakeDown(const SupervisorRoom& room) const;
    bool canSpawn(const SupervisorRoom& room) const;
    const SupervisorRoom* selectedRoom() const;
    JoinMenuResult makeJoinRequest(const std::string& room_id) const;

    ClientQtOptions options_;
    JoinMenuConfig cfg_;
    std::string token_;  // local identity token passed to begin_connection

    // Supervisor/login form state (single source of truth between pages).
    std::string host_buf_;
    std::string port_buf_;
    bool secure_{false};
    std::string email_buf_;
    std::string password_buf_;
    std::string name_buf_;
    std::string upload_path_buf_;
    std::string selected_room_;
    std::string pending_join_room_;
    std::string login_error_;
    std::string message_;
    std::string error_;

    bool logged_in_{false};
    bool logging_in_{false};
    bool fetching_{false};
    bool uploading_{false};
    bool spawning_{false};
    bool fetched_once_{false};
    bool remembered_tried_{false};
    bool handed_token_tried_{false};
    bool demo_mode_{false};
    bool demo_handshake_{false};
    bool play_recorded_this_attempt_{false};
    double last_fetch_time_{-1000.0};
    bool room_list_dirty_{true};

    std::vector<SupervisorRoom> rooms_;
    std::thread worker_;
    std::shared_ptr<WorkState> work_;

    JoinMenuResult join_request_;
    crumblt::client_session::SessionState session_;

    QTimer* timer_{nullptr};
    QStackedWidget* stack_{nullptr};
    WorldPage* world_page_{nullptr};

    // Login page
    QWidget* login_page_{nullptr};
    QLineEdit* login_host_{nullptr};
    QLineEdit* login_port_{nullptr};
    QCheckBox* login_tls_{nullptr};
    QLineEdit* login_email_{nullptr};
    QLineEdit* login_password_{nullptr};
    QLabel* login_error_label_{nullptr};
    QLabel* login_info_label_{nullptr};
    QPushButton* login_button_{nullptr};
    QPushButton* guest_button_{nullptr};

    // Rooms page
    QWidget* rooms_page_{nullptr};
    QLineEdit* rooms_host_{nullptr};
    QLineEdit* rooms_port_{nullptr};
    QCheckBox* rooms_tls_{nullptr};
    QLineEdit* rooms_name_{nullptr};
    QLineEdit* upload_path_{nullptr};
    QLabel* rooms_count_{nullptr};
    QLabel* rooms_empty_{nullptr};
    QLabel* rooms_signed_in_{nullptr};
    QLabel* rooms_id_{nullptr};
    QLabel* rooms_error_{nullptr};
    QLabel* rooms_message_{nullptr};
    QLabel* rooms_selected_{nullptr};
    QLabel* rooms_internal_{nullptr};
    QLabel* upload_hint_{nullptr};
    QTreeWidget* room_list_{nullptr};
    QFrame* room_list_frame_{nullptr};
    QProgressBar* upload_progress_{nullptr};
    QPushButton* refresh_button_{nullptr};
    QPushButton* join_button_{nullptr};
    QPushButton* stop_button_{nullptr};
    QPushButton* delete_button_{nullptr};
    QPushButton* browse_button_{nullptr};
    QPushButton* upload_button_{nullptr};
    QPushButton* play_local_button_{nullptr};

    // Handshake page
    QWidget* handshake_page_{nullptr};
    QLabel* hs_room_{nullptr};
    QLabel* hs_name_{nullptr};
    QLabel* hs_status_{nullptr};
    QLabel* hs_error_{nullptr};
    QPushButton* hs_retry_{nullptr};
    QPushButton* hs_back_{nullptr};
    QPushButton* hs_cancel_{nullptr};
    QPushButton* hs_quit_{nullptr};
};

} // namespace crumblt::client_qt
