#include "join_menu.hpp"
#include "supervisor_client.hpp"

#include "crumblt/core/http_client.hpp"
#include "crumblt/core/identity.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/json.hpp"
#include "crumblt/core/supabase_client.hpp"

#include <SDL3/SDL_process.h>

#include "imgui.h"
#include "misc/cpp/imgui_stdlib.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <system_error>

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace fs = std::filesystem;
using crumblt::json::Value;

namespace {

constexpr size_t kMaxRoomIdBytes = 64;
constexpr size_t kMaxDisplayNameBytes = 64;
constexpr size_t kMaxUploaderBytes = 64;
constexpr size_t kMaxRoomListEntries = 10000;
constexpr size_t kMaxTokenFileBytes = 512;
} // namespace

namespace {
// --- Tokenless continue (public release): stable per-install identity ---
// The install_id persists next to the client token file so the same guest
// keeps ownership of rooms they uploaded ("delete only ones they own").
// The minted device token itself is NOT stored long-term: each guest login
// mints a fresh user-tier token for the same install_id (Phase 2 accounts
// will replace this hook). Pasted tokens bypass this entirely.
std::string guest_install_dir() {
#ifdef _WIN32
    if (const char* local = std::getenv("LOCALAPPDATA"); local && *local) {
        return (fs::path(local) / "Crumblt").generic_string();
    }
#else
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) {
        return (fs::path(xdg) / "crumblt").generic_string();
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return (fs::path(home) / ".config" / "crumblt").generic_string();
    }
#endif
    return std::string();
}
std::string load_or_create_install_id() {
    const std::string dir = guest_install_dir();
    if (dir.empty()) return "device-" + crumblt::identity::hex_u64(crumblt::identity::stable_hash("crumblt-guest-ephemeral"));
    const fs::path path = fs::path(dir) / "install_id.txt";
    std::string existing;
    if (crumblt::io::read_file(path.generic_string(), existing)) {
        existing = crumblt::io::trim_copy(existing);
        if (!existing.empty() && existing.size() <= 128) return existing;
    }
    const std::string fresh = "device-" + crumblt::identity::generate_token();
    std::error_code ec;
    fs::create_directories(dir, ec);
    std::string werr;
    crumblt::io::atomic_write_file(path.generic_string(), fresh + "\n", &werr);
    return fresh;
}

std::string supabase_session_path() {
    const std::string dir = guest_install_dir();
    if (dir.empty()) return std::string();
    return (fs::path(dir) / "supabase_session.json").generic_string();
}

struct SupabasePublicConfig { std::string url; std::string anon_key; };
SupabasePublicConfig load_supabase_public_config() {
    SupabasePublicConfig pc;
    crumblt::supabase::Config cfg;
    std::string error;
    const std::vector<std::string> candidates = {
        "supabase.json",
        guest_install_dir().empty() ? std::string() : (fs::path(guest_install_dir()) / "supabase.json").generic_string()};
    for (const auto& c : candidates) {
        if (!c.empty() && crumblt::supabase::load_config(cfg, error, c)) {
            pc.url = cfg.url; pc.anon_key = cfg.anon_key; return pc;
        }
    }
    if (crumblt::supabase::load_config(cfg, error, std::string())) {
        pc.url = cfg.url; pc.anon_key = cfg.anon_key;
    }
    return pc;
}

// Supervisor <-> website room sync (best-effort, never blocks the UI):
// loads the shared saved account session, refreshes it if stale, then
// reconciles the caller's supervisor rooms with their website rows.
// Quiet no-op for guests / no saved session / unconfigured Supabase.
void sync_rooms_best_effort(const std::string& supervisor_base,
                            const std::string& bearer_token) {
    SupabasePublicConfig pc = load_supabase_public_config();
    if (pc.url.empty() || pc.anon_key.empty()) return;
    const std::string session_path = supabase_session_path();
    crumblt::supabase::Config cfg{pc.url, pc.anon_key};
    crumblt::supabase::Session session;
    if (!crumblt::supabase::load_session(session, session_path)) return;
    if (!crumblt::supabase::session_fresh(session, crumblt::io::unix_now_seconds())) {
        crumblt::supabase::Session refreshed; std::string rerr;
        if (!crumblt::supabase::refresh_session(cfg, session, refreshed, rerr)) return;
        session = refreshed;
    }
    int created = 0, updated = 0, deleted = 0;
    std::string error;
    (void)crumblt::supabase::sync_rooms_with_supervisor(
        cfg, session, supervisor_base, bearer_token, created, updated, deleted, error);
}

// Handed/launcher (and pasted) token face-name enrichment: validate_bearer_token
// only knows the supervisor identity ("sb-..."), never the website profile.
// If the shared saved Supabase session derives to the SAME supervisor id
// as the validated token, fetch the profile so the header can show the
// real display name / @handle. Face-only: user_id/tier/scopes untouched,
// and a non-matching or absent session leaves everything unchanged.
bool enrich_login_from_saved_session(crumblt::supervisor_client::BearerLogin& login, std::string* email_out = nullptr) {
    if (login.user_id.empty()) return false;
    SupabasePublicConfig pc = load_supabase_public_config();
    crumblt::supabase::Config cfg;
    if (!pc.url.empty() && !pc.anon_key.empty()) cfg = crumblt::supabase::Config{pc.url, pc.anon_key};
    else { std::string cerr; if (!crumblt::supabase::load_config_anywhere(cfg, cerr)) return false; }
    if (cfg.url.empty() || cfg.anon_key.empty()) return false;
    const std::string session_path = supabase_session_path();
    crumblt::supabase::Session session;
    if (!crumblt::supabase::load_session(session, session_path)) return false;
    if (!crumblt::supabase::session_fresh(session, crumblt::io::unix_now_seconds())) {
        crumblt::supabase::Session refreshed; std::string rerr;
        if (!crumblt::supabase::refresh_session(cfg, session, refreshed, rerr)) return false;
        session = refreshed;
        std::string serr;
        (void)crumblt::supabase::save_session(session, session_path, serr);
    }
    if (session.user_id.empty()) return false;
    if (crumblt::supabase::supervisor_user_id_for(session.user_id) != login.user_id) return false;
    crumblt::supabase::Profile profile; std::string perr;
    if (!crumblt::supabase::fetch_profile(cfg, session, profile, perr)) return false;
    login.display_name = profile.display_name;
    login.username = profile.username;
    if (email_out) *email_out = session.email;
    return true;
}

// Play history (best-effort): after the supervisor accepts a spawn for
// an account login, record the play against the saved account session
// so the dashboard "Recently Played" fills in. Quiet no-op for guests /
// handed tokens without a matching saved session / unapplied patch.
void record_play_best_effort(const std::string& supervisor_room_id) {
    if (supervisor_room_id.empty()) return;
    SupabasePublicConfig pc = load_supabase_public_config();
    crumblt::supabase::Config cfg;
    if (!pc.url.empty() && !pc.anon_key.empty()) cfg = crumblt::supabase::Config{pc.url, pc.anon_key};
    else { std::string cerr; if (!crumblt::supabase::load_config_anywhere(cfg, cerr)) return; }
    if (cfg.url.empty() || cfg.anon_key.empty()) return;
    const std::string session_path = supabase_session_path();
    crumblt::supabase::Session session;
    if (!crumblt::supabase::load_session(session, session_path)) return;
    if (!crumblt::supabase::session_fresh(session, crumblt::io::unix_now_seconds())) {
        crumblt::supabase::Session refreshed; std::string rerr;
        if (!crumblt::supabase::refresh_session(cfg, session, refreshed, rerr)) return;
        session = refreshed;
        std::string serr;
        (void)crumblt::supabase::save_session(session, session_path, serr);
    }
    std::string error;
    (void)crumblt::supabase::record_play(cfg, session, supervisor_room_id, error);
}
crumblt::http::SecureUrlPolicy join_secure_policy() {
    crumblt::http::SecureUrlPolicy policy;
#ifdef CRUMBLT_ALLOW_PLAINTEXT_REMOTE
    policy.allow_plaintext_remote = true;
#endif
    return policy;
}
} // namespace

JoinMenu::JoinMenu(JoinMenuConfig cfg) : cfg_(std::move(cfg)) {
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
    host = crumblt::io::bounded_ui_text(host, sizeof(host_buf_) - 1);
    port = crumblt::io::bounded_ui_text(port, sizeof(port_buf_) - 1);
    std::snprintf(host_buf_, sizeof(host_buf_), "%s", host.c_str());
    std::snprintf(port_buf_, sizeof(port_buf_), "%s", port.c_str());
    name_buf_ = cfg_.display_name.empty()
        ? "Player"
        : crumblt::io::bounded_ui_text(cfg_.display_name, kMaxDisplayNameBytes);
    if (name_buf_.empty()) name_buf_ = "Player";
    upload_path_buf_ = crumblt::io::bounded_ui_text(cfg_.upload_path, 4096);
    token_buf_ = cfg_.bearer_token;
    // The GUI always gates on the login screen (a CLI-supplied bearer is
    // prefilled into the token field and validated the same way). skip_login
    // is for tests/headless callers that already hold a validated session.
    logged_in_ = cfg_.skip_login;
    if (logged_in_ && cfg_.login_tier.empty()) {
        bool admin = false, inspect = false;
        for (const auto& s : cfg_.login_scopes) {
            if (s == "room:admin") admin = true;
            if (s == "room:inspect") inspect = true;
        }
        if (!cfg_.login_scopes.empty()) cfg_.login_tier = admin ? "owner" : (inspect ? "tester" : "user");
    }
    selected_room_ = crumblt::supervisor_client::room_id_is_valid(cfg_.selected_room) ? cfg_.selected_room : std::string();
}

JoinMenu::~JoinMenu() {
    shutdown();
}

void JoinMenu::shutdown() {
    if (worker_.joinable()) worker_.join();
    work_.reset();
    fetching_ = uploading_ = spawning_ = false;
}

std::string JoinMenu::current_base_url() const {
    // SecureUrlPolicy enforced by resolve/derive callers; plaintext remote
    // hosts are refused there with a clear error.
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
    // Allow pasting host:port into the host field.
    if (host.find(':') != std::string::npos && host.find(']') == std::string::npos) {
        return std::string(secure ? "https://" : "http://") + host;
    }
    std::string port = crumblt::io::trim_copy(port_buf_);
    if (port.empty()) port = secure ? "443" : "8080";
    return std::string(secure ? "https://" : "http://") + host + ":" + port;
}

std::string JoinMenu::face_name() const {
    if (!cfg_.account_display_name.empty()) return cfg_.account_display_name;
    if (!cfg_.account_username.empty()) return "@" + cfg_.account_username;
    return std::string();
}

std::string JoinMenu::uploader_name() const {
    if (cfg_.account_login && !cfg_.account_user_id.empty()) return cfg_.account_user_id;
    if (cfg_.account_login && !cfg_.login_user_id.empty()) return cfg_.login_user_id;
    std::string name = crumblt::io::bounded_ui_text(crumblt::io::trim_copy(name_buf_),
                                      kMaxDisplayNameBytes);
    if (name.empty()) name = "anonymous";
    return name;
}


bool JoinMenu::has_scope(const std::string& scope) const {
    if (cfg_.skip_login && cfg_.bearer_token.empty()) return false;
    for (const auto& s : cfg_.login_scopes) if (s == scope) return true;
    return false;
}
bool JoinMenu::can_inspect(const SupervisorRoom& room) const {
    if (cfg_.login_tier == "owner" || cfg_.login_tier == "tester") return true;
    return !cfg_.login_user_id.empty() && cfg_.login_user_id == room.uploaded_by;
}
bool JoinMenu::can_take_down(const SupervisorRoom& room) const {
    if (cfg_.login_tier == "owner") return true;
    return !cfg_.login_user_id.empty() && cfg_.login_user_id == room.uploaded_by;
}
bool JoinMenu::can_spawn(const SupervisorRoom& room) const {
    (void)room;
    // Any logged-in token with room:join may start any room (matches the
    // supervisor gate); guests included, so Start & Join is never greyed
    // out for a signed-in user just because someone else uploaded it.
    if (cfg_.skip_login) return true;
    return has_scope("room:join");
}
void JoinMenu::start_login() {
    if (logging_in_ || fetching_ || uploading_ || spawning_) return;
    const std::string tok = crumblt::io::trim_copy(token_buf_);
    if (tok.empty()) { login_error_ = "invalid"; return; }
    if (worker_.joinable()) worker_.join();
    logging_in_ = true;
    login_error_.clear();
    auto state = std::make_shared<WorkState>();
    state->action = "login";
    // Runs when this login was the one-shot handed-bearer auto-validate.
    state->handed = handed_token_tried_ && !logging_in_;
    state->login_token = tok;
    work_ = state;
    const std::string base = current_base_url();
    worker_ = std::thread([state, base, tok]() {
        crumblt::supervisor_client::BearerLogin login;
        const bool ok = validate_bearer_token(base, tok, login);
        std::string enriched_email;
        const bool enriched = ok && enrich_login_from_saved_session(login, &enriched_email);
        if (enriched) sync_rooms_best_effort(base, tok);
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->ok = ok;
            state->error = ok ? std::string() : (login.error.empty() ? "invalid" : login.error);
            if (ok) {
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
void JoinMenu::start_take_down(const std::string& room_id, const std::string& action) {
    if (fetching_ || uploading_ || spawning_ || logging_in_) return;
    if (!crumblt::supervisor_client::room_id_is_valid(room_id)) { error_ = "invalid room id"; return; }
    if (worker_.joinable()) worker_.join();
    spawning_ = true; // reuse busy flag so join/upload stay disabled
    work_error_.clear();
    error_.clear();
    auto state = std::make_shared<WorkState>();
    state->action = "takedown";
    state->uploaded_room_id = action;
    work_ = state;
    const std::string base = current_base_url();
    const std::string bearer = cfg_.bearer_token;
    state->room.id = room_id;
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

void JoinMenu::start_account_login() {
    if (logging_in_ || fetching_ || uploading_ || spawning_) return;
    const std::string email = crumblt::supabase::resolve_login_email(crumblt::io::trim_copy(email_buf_));
    if (crumblt::io::trim_copy(email_buf_).empty() || password_buf_.empty()) { login_error_ = "enter your email or username, and your password"; return; }
    if (worker_.joinable()) worker_.join();
    logging_in_ = true;
    login_error_.clear();
    auto state = std::make_shared<WorkState>();
    state->action = "login";
    state->account = true;
    work_ = state;
    const std::string base = current_base_url();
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
            state->error = ok ? std::string() : (login.error.empty() ? "invalid email or password" : login.error);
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
// Tokenless continue: mint a guest (user-tier) device token silently.
// Same validation path as a pasted token afterwards (/api/v1/auth/me), so
// tier/scopes/user_id flow through identically; cfg_.guest_login marks it.
void JoinMenu::start_guest_login() {
    if (logging_in_ || fetching_ || uploading_ || spawning_) return;
    if (worker_.joinable()) worker_.join();
    logging_in_ = true;
    login_error_.clear();
    auto state = std::make_shared<WorkState>();
    state->action = "login";
    state->guest = true;
    work_ = state;
    const std::string base = current_base_url();
    const std::string install_id = load_or_create_install_id();
    worker_ = std::thread([state, base, install_id]() {
        crumblt::supervisor_client::BearerLogin login;
        const bool ok = crumblt::supervisor_client::acquire_device_login(base, install_id, login);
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

void JoinMenu::start_fetch() {
    if (fetching_ || uploading_ || spawning_) return;
    if (worker_.joinable()) worker_.join();
    fetching_ = true;
    work_error_.clear();
    auto state = std::make_shared<WorkState>();
    state->action = "fetch";
    work_ = state;
    const std::string base = current_base_url();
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

void JoinMenu::start_upload() {
    if (fetching_ || uploading_ || spawning_) return;
    const std::string path = crumblt::io::bounded_ui_text(crumblt::io::trim_copy(upload_path_buf_), 4096);
    if (path.empty()) {
        error_ = "choose a room JSON file to upload";
        return;
    }
    if (worker_.joinable()) worker_.join();
    uploading_ = true;
    work_error_.clear();
    message_.clear();
    error_.clear();
    auto state = std::make_shared<WorkState>();
    state->action = "upload";
    work_ = state;
    const std::string base = current_base_url();
    const std::string uploader = uploader_name();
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

void JoinMenu::start_spawn(const std::string& room_id) {
    if (fetching_ || uploading_ || spawning_) return;
    if (!crumblt::supervisor_client::room_id_is_valid(room_id)) {
        error_ = "invalid room id";
        return;
    }
    const std::string base = current_base_url();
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
    work_error_.clear();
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

void JoinMenu::poll_work() {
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
                // Handed/launcher token has no typed email; the enriched
                // session carries it. Typed logins keep the typed value.
                cfg_.account_email = login_email.empty() ? crumblt::io::trim_copy(email_buf_) : login_email;
            }
            cfg_.login_user_id = login_user_id;
            cfg_.login_tier = login_tier;
            cfg_.login_scopes = login_scopes;
            logged_in_ = true;
            login_error_.clear();
            // jump straight into the room list
            fetched_once_ = false;
            last_fetch_time_ = -1000.0;
        } else if (!login_remembered && !login_handed) {
            login_error_ = error.empty() ? "invalid" : error;
        }
        // Remembered-login failure is silent: no saved/expired session
        // just leaves the normal login form up.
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
            last_fetch_time_ = -1000.0;
        } else {
            error_ = "Upload rejected: " + error;
        }
    } else if (action == "spawn") {
        spawning_ = false;
        if (ok && spawned_port != 0) {
            JoinMenuResult result;
            result.action = JoinMenuResult::Action::JoinRoom;
            result.room_id = pending_join_room_;
            const std::string base = current_base_url();
            std::string host;
            uint16_t sup_port = 0;
            std::string parse_error;
            if (crumblt::http::parse_base_url(base, host, sup_port, parse_error)) {
                result.host = host;
                result.port = sup_port;
                result.ws_path = "/room/" + pending_join_room_;
                std::string ws_error;
                if (!crumblt::http::derive_ws_url(
                        base, result.ws_path, result.ws_url, ws_error, join_secure_policy()))
                    result.error = ws_error;
            } else {
                // Never guess a ws:// fallback from an unparsable supervisor
                // address; leave ws_url empty so the join fails visibly instead
                // of silently downgrading a TLS endpoint.
                result.host = crumblt::io::trim_copy(host_buf_);
                result.port = spawned_port;
                result.ws_path = "/room/" + pending_join_room_;
                result.error = "invalid supervisor address: " + parse_error;
            }
            result.username = uploader_name();
            result.face_name = face_name();
            ready_result_ = result;
            if (cfg_.account_login) {
                const std::string played_room = pending_join_room_;
                std::thread([played_room]() { record_play_best_effort(played_room); }).detach();
            }
        } else {
            error_ = "Could not start room: " + error;
        }
        pending_join_room_.clear();
    }
}


JoinMenuResult JoinMenu::draw_login() {
    poll_work();
    JoinMenuResult result;
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const ImVec2 center = viewport->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(560, 330), ImGuiCond_Appearing);
    ImGui::Begin("Crumblt - Login", nullptr, ImGuiWindowFlags_NoCollapse);
    ImGui::TextUnformatted("Sign in with your Crumblt account, or continue as a guest.");
    ImGui::Separator();
    ImGui::TextUnformatted("Supervisor");
    ImGui::SetNextItemWidth(200);
    ImGui::InputText("Host", host_buf_, sizeof(host_buf_));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(70);
    ImGui::InputText("Port", port_buf_, sizeof(port_buf_));
    ImGui::SameLine();
    ImGui::Checkbox("TLS (https + wss)", &secure_);
    ImGui::Separator();
    ImGui::TextUnformatted("Email or username");
    ImGui::SetNextItemWidth(-1);
    const bool acct_enter = ImGui::InputText("##crumblt_identifier", &email_buf_) ||
                            ImGui::InputText("Password", &password_buf_, ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::BeginDisabled(logging_in_);
    if (ImGui::Button(logging_in_ ? "Signing in..." : "Log in", ImVec2(140, 0)) || acct_enter) {
        start_account_login();
    }
    ImGui::SameLine();
    if (ImGui::Button(logging_in_ ? "Getting guest token..." : "Continue as Guest", ImVec2(200, 0))) {
        start_guest_login();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Quit", ImVec2(100, 0))) {
        result.action = JoinMenuResult::Action::Quit;
        ImGui::End();
        return result;
    }
    if (logging_in_) {
        ImGui::TextDisabled("Welcome back - restoring your saved login...");
    }
    if (!login_error_.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.45f, 0.40f, 1.0f));
        ImGui::TextWrapped("%s", login_error_.c_str());
        ImGui::PopStyleColor();
    }
    ImGui::TextDisabled("New here? Create a free account (username and/or email) at crumblt.com, then log in above.");
    ImGui::TextDisabled("No account yet? Continue as Guest!");
    ImGui::End();
    return result;
}

void JoinMenu::start_remembered_login() {
    if (logging_in_ || cfg_.skip_login) return;
    if (worker_.joinable()) worker_.join();
    logging_in_ = true;
    login_error_.clear();
    auto state = std::make_shared<WorkState>();
    state->action = "login";
    state->account = true;
    state->remembered = true;
    work_ = state;
    const std::string base = current_base_url();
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

JoinMenuResult JoinMenu::draw(float dt) {
    (void)dt;
    if (!logged_in_) {
        // Launcher/CLI handoff: a bearer was supplied at launch. Validate
        // it once (fills tier/scopes) instead of sitting on the form, so
        // the user lands signed in at the verified tier.
        if (!logging_in_ && !handed_token_tried_ && !cfg_.bearer_token.empty()) {
            handed_token_tried_ = true;
            token_buf_ = cfg_.bearer_token;
            start_login();
        }
        // One silent remembered-login attempt per launch: restore the
        // saved Supabase session and mint a supervisor token. On failure
        // (no session / refresh refused) fall through to the form.
        if (!logging_in_ && !remembered_tried_) {
            remembered_tried_ = true;
            const std::string saved_email = [&]() {
                crumblt::supabase::Session s;
                return crumblt::supabase::load_session(s, supabase_session_path()) ? s.email : std::string();
            }();
            if (!saved_email.empty()) email_buf_ = saved_email;
            start_remembered_login();
            if (!logging_in_) {
                // No usable saved session: show the normal form.
            }
        }
        return draw_login();
    }
    if (ready_result_) {
        JoinMenuResult result = std::move(*ready_result_);
        ready_result_.reset();
        return result;
    }
    poll_work();
    if (ready_result_) {
        JoinMenuResult result = std::move(*ready_result_);
        ready_result_.reset();
        return result;
    }

    now_time_ = ImGui::GetTime();
    if (!fetching_ && !uploading_ && !spawning_ &&
        (now_time_ - last_fetch_time_ > 3.0 || !fetched_once_)) {
        last_fetch_time_ = now_time_;
        start_fetch();
    }

    JoinMenuResult result;
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const ImVec2 center = viewport->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(720, 620), ImGuiCond_FirstUseEver);
    ImGui::Begin("Crumblt - Join a Room", nullptr, ImGuiWindowFlags_NoCollapse);


    // --- Connection settings ---
    ImGui::TextUnformatted("Supervisor");
    ImGui::SetNextItemWidth(240);
    if (ImGui::InputText("Host", host_buf_, sizeof(host_buf_))) {
        fetched_once_ = false;
        last_fetch_time_ = -1000.0;
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(90);
    if (ImGui::InputText("Port", port_buf_, sizeof(port_buf_))) {
        fetched_once_ = false;
        last_fetch_time_ = -1000.0;
    }
    ImGui::SameLine();
    if (ImGui::Checkbox("TLS (https + wss)", &secure_)) {
        fetched_once_ = false;
        last_fetch_time_ = -1000.0;
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("https:// supervisors use HTTPS API calls and derive wss:// join URLs.\n"
                          "Never downgrades wss:// to plain ws://.");
    }
    ImGui::SameLine();
    const bool can_refresh = !fetching_ && !uploading_ && !spawning_;
    ImGui::BeginDisabled(!can_refresh);
    if (ImGui::Button(fetching_ ? "Refreshing..." : "Refresh")) {
        start_fetch();
    }
    ImGui::EndDisabled();
    ImGui::SetNextItemWidth(240);
    if (ImGui::InputText("Display name", &name_buf_)) {
        name_buf_ = crumblt::io::bounded_ui_text(name_buf_, kMaxDisplayNameBytes);
    } else if (name_buf_.size() > kMaxDisplayNameBytes) {
        name_buf_ = crumblt::io::bounded_ui_text(name_buf_, kMaxDisplayNameBytes);
    }
    ImGui::SameLine();
    ImGui::TextDisabled("id: %s", cfg_.token.empty() ? "(pending)" : crumblt::identity::token_tag(cfg_.token).substr(0, 8).c_str());
    if (logged_in_ && !cfg_.login_user_id.empty()) {
        ImGui::SameLine();
        {
            const std::string face = cfg_.account_login
                ? (!cfg_.account_display_name.empty() ? cfg_.account_display_name
                   : (!cfg_.account_username.empty() ? ("@" + cfg_.account_username) : cfg_.login_user_id))
                : cfg_.login_user_id;
            ImGui::Text("Signed in as %s (%s%s)", face.c_str(), cfg_.login_tier.empty() ? "user" : cfg_.login_tier.c_str(), cfg_.guest_login ? ", guest" : (cfg_.account_login ? ", account" : ""));
        }
    }
    if (!error_.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.45f, 0.40f, 1.0f));
        ImGui::TextWrapped("%s", error_.c_str());
        ImGui::PopStyleColor();
    }
    if (!message_.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.45f, 0.95f, 0.55f, 1.0f));
        ImGui::TextWrapped("%s", message_.c_str());
        ImGui::PopStyleColor();
    }

    ImGui::Separator();
    // --- Room list ---
    int active_count = 0;
    for (const auto& room : rooms_) if (room.active) ++active_count;
    ImGui::Text("Rooms (%d active / %d total)", active_count, static_cast<int>(rooms_.size()));
    if (fetched_once_ && rooms_.empty() && error_.empty()) {
        ImGui::TextDisabled("No rooms have been uploaded yet.");
    }
    if (active_count == 0 && fetched_once_ && !rooms_.empty()) {
        ImGui::TextDisabled("No active rooms. Start an uploaded room below or upload a room JSON.");
    }
    ImGui::BeginChild("RoomList", ImVec2(0, 220), ImGuiChildFlags_Borders);
    if (rooms_.empty()) {
        ImGui::TextDisabled(fetching_ ? "Fetching rooms from supervisor..." : "No rooms available.");
    } else {
        // Active rooms first, then inactive/faulted rooms.
        std::vector<const SupervisorRoom*> ordered;
        ordered.reserve(rooms_.size());
        for (const auto& room : rooms_) if (room.active) ordered.push_back(&room);
        for (const auto& room : rooms_) if (!room.active) ordered.push_back(&room);
        for (const SupervisorRoom* rp : ordered) {
            const SupervisorRoom& room = *rp;
            ImGui::PushID(room.id.c_str());
            std::string label = room.name + "  [" + room.id + "]";
            const bool selected = (room.id == selected_room_);
            if (ImGui::Selectable(label.c_str(), selected, ImGuiSelectableFlags_SpanAllColumns)) {
                selected_room_ = room.id;
            }
            ImGui::SameLine();
            std::string badge = room.active ? "ACTIVE"
                : (room.quarantined ? "QUARANTINED" : (room.faulted ? "FAULTED" : room.status));
            ImVec4 color = room.active ? ImVec4(0.45f, 0.95f, 0.55f, 1.0f)
                : (room.faulted ? ImVec4(1.0f, 0.45f, 0.40f, 1.0f) : ImVec4(0.75f, 0.75f, 0.80f, 1.0f));
            ImGui::TextColored(color, "%s", badge.c_str());
            ImGui::SameLine();
            ImGui::TextDisabled("players %u/%u  by %s",
                room.players, room.max_occupants, room.uploaded_by.c_str());
            ImGui::PopID();
        }
    }
    ImGui::EndChild();

    const SupervisorRoom* selected = nullptr;
    for (const auto& room : rooms_) {
        if (room.id == selected_room_) { selected = &room; break; }
    }
    bool join_disabled = !selected || spawning_ || fetching_ || uploading_ ||
                         selected->quarantined || (selected->active && selected->port == 0) ||
                         (selected && !selected->active && !can_spawn(*selected));
    if (selected && selected->active && selected->port != 0) {
        join_disabled = spawning_ || fetching_ || uploading_;
    }
    ImGui::BeginDisabled(join_disabled);
    const char* join_label = spawning_ ? "Starting room..."
        : (selected && !selected->active ? "Start & Join" : "Join");
    bool join_now = false;
    if (ImGui::Button(join_label, ImVec2(160, 0))) {
        if (selected) {
            if (selected->active && selected->port != 0) {
                result.action = JoinMenuResult::Action::JoinRoom;
                result.room_id = selected->id;
                std::string host;
                uint16_t sup_port = 0;
                std::string parse_error;
                if (crumblt::http::parse_base_url(current_base_url(), host, sup_port, parse_error)) {
                    result.host = host;
                    result.port = sup_port;
                    result.ws_path = "/room/" + selected->id;
                    std::string ws_error;
                    if (!crumblt::http::derive_ws_url(
                            current_base_url(), result.ws_path, result.ws_url, ws_error, join_secure_policy()))
                        result.error = ws_error;
                } else {
                    result.host = crumblt::io::trim_copy(host_buf_);
                    result.port = 0;
                    result.ws_path = "/room/" + selected->id;
                    result.error = "invalid supervisor address: " + parse_error;
                }
                result.username = uploader_name();
                result.face_name = face_name();
                join_now = true;
            } else {
                start_spawn(selected->id);
            }
        }
    }
    ImGui::EndDisabled();
    if (join_now) {
        ImGui::End();
        return result;
    }
    if (selected) {
        ImGui::SameLine();
        ImGui::TextDisabled("Selected: %s (%s)", selected->name.c_str(), selected->id.c_str());
        if (selected->quarantined) {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.40f, 1.0f), "quarantined - cannot start");
        }
    }

    if (selected && can_inspect(*selected)) {
        ImGui::TextDisabled("Internal: status=%s port=%u players=%u/%u uploaded_by=%s last_active=%s",
            selected->status.c_str(), selected->port, selected->players, selected->max_occupants,
            selected->uploaded_by.c_str(), selected->last_active.c_str());
    }
    if (selected && can_take_down(*selected)) {
        ImGui::BeginDisabled(spawning_ || fetching_ || uploading_);
        if (ImGui::Button("Stop room", ImVec2(120, 0))) start_take_down(selected->id, "stop");
        ImGui::SameLine();
        if (ImGui::Button("Delete room", ImVec2(120, 0))) start_take_down(selected->id, "delete");
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::TextDisabled("owner takedown");
    }

    ImGui::Separator();
    // --- Local room upload ---
    ImGui::TextUnformatted("Upload a local room JSON");
    if (active_count == 0) {
        ImGui::TextDisabled("No active rooms: upload a room file, then Start & Join.");
    }
    ImGui::SetNextItemWidth(-150);
    if (ImGui::InputTextWithHint("##room_json_path", "path to room.json (e.g. rooms/Test_Room.json)", &upload_path_buf_)) {
        upload_path_buf_ = crumblt::io::bounded_ui_text(upload_path_buf_, 4096);
    } else if (upload_path_buf_.size() > 4096) {
        upload_path_buf_ = crumblt::io::bounded_ui_text(upload_path_buf_, 4096);
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(uploading_ || fetching_ || spawning_ || crumblt::io::trim_copy(upload_path_buf_).empty() || (logged_in_ && !cfg_.login_scopes.empty() && !has_scope("room:upload")));
    if (ImGui::Button(uploading_ ? "Uploading..." : "Upload", ImVec2(120, 0))) {
        start_upload();
    }
    ImGui::EndDisabled();
    if (uploading_) {
        const uint64_t sent = work_ ? work_->progress_bytes.load() : 0;
        const uint64_t total = work_ ? work_->total_bytes.load() : 0;
        const float frac = total > 0 ? static_cast<float>(static_cast<double>(sent) / static_cast<double>(total)) : 0.0f;
        char overlay[96];
        std::snprintf(overlay, sizeof(overlay), "%llu / %llu bytes",
                      static_cast<unsigned long long>(sent), static_cast<unsigned long long>(total));
        ImGui::ProgressBar(frac, ImVec2(-1.0f, 0.0f), overlay);
    }

    ImGui::Separator();
    if (ImGui::Button("Play Local / Studio", ImVec2(220, 0))) {
        result.action = JoinMenuResult::Action::PlayLocal;
        result.username = uploader_name();
        result.face_name = face_name();
    }
    ImGui::SameLine();
    if (ImGui::Button("Quit", ImVec2(100, 0))) {
        result.action = JoinMenuResult::Action::Quit;
    }
    ImGui::SameLine();
    ImGui::TextDisabled("Local editor loop, no network required.");

    ImGui::End();
    return result;
}
