#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "crumblt/core/io.hpp"

struct SupervisorRoom {
    std::string id;
    std::string name;
    std::string status{"inactive"};
    std::string uploaded_by;
    std::string last_active;
    bool active{false};
    bool faulted{false};
    bool quarantined{false};
    uint32_t players{0};
    uint32_t max_occupants{64};
    uint16_t port{0};
};

struct JoinMenuConfig {
    std::string supervisor_url{crumblt::io::kDefaultSupervisorUrl};
    std::string display_name{"Player"};
    std::string token;
    std::string bearer_token; // Stage-1 admin/device bearer for supervisor calls
    std::string login_user_id; // set after a successful login screen validation
    std::string login_tier;    // user | tester | owner
    std::vector<std::string> login_scopes;
    bool skip_login{false}; // CLI/headless already supplied a bearer: no login gate
    bool guest_login{false}; // tokenless continue: silent device token (user tier), hook for Phase 2 accounts
    // Phase 3 account login (public path): Supabase email + password.
    // On success the supervisor bearer is minted internally for the
    // linked supervisor_user_id; account_email is shown in the UI.
    std::string account_email;
    std::string account_display_name; // profile face name (UI only)
    std::string account_username;     // profile @handle (UI only)
    std::string account_user_id; // linked supervisor_user_id (== login_user_id)
    bool account_login{false};
    std::string upload_path;
    std::string selected_room;
};

struct JoinMenuResult {
    enum class Action {
        None,
        JoinRoom,
        Quit,
        PlayLocal
    };
    Action action{Action::None};
    std::string room_id;
    std::string host;
    uint16_t port{0};
    std::string ws_url;  // actual join URL, e.g. ws://host:8080/room/<id> or wss://...
    std::string ws_path; // e.g. "/room/<id>" when joining through the supervisor
    std::string username;
    std::string face_name; // profile display name for UI (empty = use username); never an identity
    std::string error;
};

// Blocking helpers shared by the headless CLI path and the join menu.
bool fetch_rooms_once(const std::string& supervisor_url,
                      std::vector<SupervisorRoom>& rooms,
                      std::string& error,
                      const std::string& bearer_token = {});
bool supervisor_prepare_room(const std::string& supervisor_url,
                             const std::string& room_id,
                             bool allow_spawn,
                             std::string& host_out,
                             uint16_t& port_out,
                             std::string& error,
                             const std::string& bearer_token = {});
bool upload_room_file(const std::string& supervisor_url,
                      const std::string& file_path,
                      const std::string& uploader,
                      std::string& room_id_out,
                      std::string& error,
                      const std::function<void(uint64_t, uint64_t)>& progress = {},
                      const std::string& bearer_token = {});
std::string load_or_create_token(const std::string& explicit_token,
                                 const std::string& token_file_override,
                                 std::string& token_path_out);
bool launch_studio_process(const std::string& client_exe_dir, std::string& error);

// Dear ImGui join menu. draw() must be called inside an ImGui frame.
class JoinMenu {
public:
    explicit JoinMenu(JoinMenuConfig cfg);
    ~JoinMenu();

    JoinMenuResult draw(float dt);
    void shutdown();
    const JoinMenuConfig& config() const { return cfg_; }

private:
    struct WorkState {
        std::mutex mutex;
        std::atomic<bool> done{false};
        std::atomic<uint64_t> progress_bytes{0};
        std::atomic<uint64_t> total_bytes{0};
        bool ok{false};
        std::string error;
        std::string action; // fetch | upload | spawn | login | takedown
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
        bool remembered{false}; // silent restore attempt (failure is quiet)
        bool handed{false}; // handed-bearer auto-validate (failure is quiet)
    };

    bool auth_ready_{false};
    std::string token_buf_;
    std::string email_buf_;
    std::string password_buf_;
    std::string login_error_;
    bool logging_in_{false};
    bool logged_in_{false};
    bool remembered_tried_{false}; // one silent restore attempt per launch
    bool handed_token_tried_{false}; // one auto-validate of a handed bearer
    void start_login();
    void start_guest_login(); // tokenless continue via /api/v1/auth/device (user tier)
    void start_account_login(); // Supabase email login (Phase 3 public path)
    void start_remembered_login(); // silent restore on launch (saved session)
    bool has_scope(const std::string& scope) const;
    bool can_inspect(const SupervisorRoom& room) const;
    bool can_take_down(const SupervisorRoom& room) const;
    bool can_spawn(const SupervisorRoom& room) const;
    void start_take_down(const std::string& room_id, const std::string& action);
    JoinMenuResult draw_login();
    void start_fetch();
    void start_upload();
    void start_spawn(const std::string& room_id);
    void poll_work();
    std::string current_base_url() const;
    std::string uploader_name() const;
    std::string face_name() const;

    JoinMenuConfig cfg_;
    char host_buf_[128]{};
    char port_buf_[16]{};
    bool secure_{false}; // https API + wss:// join URLs; never silently downgraded
    std::string name_buf_;
    std::string upload_path_buf_;
    std::string selected_room_;
    std::string pending_join_room_;
    std::string message_;
    std::string error_;
    std::string work_error_;
    std::vector<SupervisorRoom> rooms_;
    bool fetched_once_{false};
    bool fetching_{false};
    bool uploading_{false};
    bool spawning_{false};
    double last_fetch_time_{0.0};
    double now_time_{0.0};

    std::thread worker_;
    std::shared_ptr<WorkState> work_;
    std::optional<JoinMenuResult> ready_result_;
};
