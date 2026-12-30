#include "client_login_helpers.hpp"

#include "crumblt/core/identity.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/supabase_client.hpp"

#include <cstdlib>
#include <filesystem>
#include <system_error>

namespace fs = std::filesystem;

namespace crumblt::client_login {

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
bool enrich_login_from_saved_session(crumblt::supervisor_client::BearerLogin& login, std::string* email_out) {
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

std::string join_username_for_display(const std::string& face_name,
                                      const std::string& fallback_name) {
    const std::string fallback = crumblt::io::sanitize_username(fallback_name, "Player");
    return crumblt::io::sanitize_username(face_name, fallback);
}

} // namespace crumblt::client_login
