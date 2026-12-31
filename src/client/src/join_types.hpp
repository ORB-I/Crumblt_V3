#pragma once

#include <cstdint>
#include <functional>
#include <string>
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

// Blocking helpers shared by the headless CLI path and the Qt shell.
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
