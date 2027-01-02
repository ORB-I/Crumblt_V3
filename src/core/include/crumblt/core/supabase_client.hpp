#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace crumblt::supabase {

// Phase 3 account client: talks to Supabase Auth + PostgREST over the
// shared HTTPS client. The browser/anon key is a *public* identifier
// (Row Level Security protects the data) - the service_role key must
// never be used here.
//
// Bridge to the supervisor: after a successful account login the
// client ensures a room_memberships row linking the Supabase profile
// to a stable supervisor_user_id, then mints a normal supervisor
// device token for that user_id and stores only its SHA-256 hash.
// Supervisor ownership (token.user_id == room.uploaded_by) then treats
// the website account as owner of everything it publishes - with no
// supervisor code change.

struct Config {
    std::string url;     // project origin only, e.g. https://<ref>.supabase.co
    std::string anon_key;
};

struct Session {
    std::string access_token;
    std::string refresh_token;
    std::string user_id; // auth.users uuid
    std::string email;
    int64_t expires_at{0}; // unix seconds (0 = unknown)
};

struct Profile {
    std::string id;
    std::string username;
    std::string display_name;
    std::string bio;
};

struct LoginResult {
    bool ok{false};
    bool needs_email_confirmation{false};
    Session session;
    Profile profile;
    std::string error; // sanitized, safe to show in UI
};

// Loads config from, in order: explicit args, environment variables
// (CRUMBLT_SUPABASE_URL / CRUMBLT_SUPABASE_ANON_KEY), then a
// {"url": ..., "anon_key"/"anonKey": ...} JSON file at the given path
// (default: supabase.json next to the given config dir / CWD).
// Returns false with a short error when nothing usable is configured.
bool load_config(Config& out, std::string& error, const std::string& json_path = {});

// Like load_config, but when no explicit path + env vars fail it also
// tries supabase.json next to the running executable and in the shared
// %LOCALAPPDATA%\Crumblt folder (where the client/launcher installs
// keep theirs). Launcher-installed Studio/Client run from versioned
// dirs with a random CWD, so CWD-only lookup misses them.
bool load_config_anywhere(Config& out, std::string& error);

// Loads the local session file written by save_session(). Returns true
// when a plausible session was read (tokens may still be expired;
// callers should refresh_session() first when in doubt).
bool load_session(Session& out, const std::string& path);
bool save_session(const Session& session, const std::string& path, std::string& error);
void clear_session(const std::string& path);

// Stable, non-secret supervisor identity for a Supabase profile id:
// "sb-" + first 16 hex chars of sha256(profile_id).
std::string supervisor_user_id_for(const std::string& profile_id);

// Parses a Supabase Auth token response body into `out.session`.
// Public for tests; returns false on malformed/empty token fields.
bool parse_auth_session(const std::string& body, Session& out);

// Identifier helpers for email-or-username login (mirrors web/public/auth.js):
// Supabase Auth is email-based, so a bare username maps to a reserved
// synthetic address that is never mailed to. Real-email benefits require
// profiles.email_verified (verified contact email added later).
bool is_username_identifier(const std::string& identifier);
std::string resolve_login_email(const std::string& identifier);
std::string synthetic_email_for_username(const std::string& username);
bool is_synthetic_email(const std::string& email);

bool sign_in(const Config& cfg, const std::string& email, const std::string& password,
             LoginResult& out);
bool sign_up(const Config& cfg, const std::string& email, const std::string& password,
             LoginResult& out);
bool refresh_session(const Config& cfg, const Session& current, Session& out, std::string& error);
bool fetch_profile(const Config& cfg, const Session& session, Profile& out, std::string& error);
// Verifies a Supabase access token with Supabase Auth (GET /auth/v1/user)
// and returns the auth user id. Used by the SUPERVISOR for the verified
// account bridge (POST /api/v1/auth/account): grade is NEVER taken from
// the request body - only a token Supabase confirms, whose derived
// supervisor_user_id matches the supervisor's host allowlist, elevates.
bool verify_access_token(const Config& cfg, const std::string& access_token,
                         std::string& user_id_out, std::string& error);

// Reads the caller's OWN website role via the my_site_role() RPC using
// their verified Supabase access token ('user', 'tester', 'moderator',
// 'admin', 'owner'; unknown values normalize to 'user'). The supervisor
// uses this to grant the tester tier (inspect + stop, never delete) to
// website staff. Returns false with error set on transport/RPC failure;
// callers should fail closed to 'user' tier.
bool site_role_for_access_token(const Config& cfg, const std::string& access_token,
                                std::string& role_out, std::string& error);

// Checks the caller's OWN active punishment (ban/suspend) via the
// my_active_punishment() RPC, presented with their verified Supabase
// access token. Returns true when a punishment is active; fills
// kind/reason/expires_at for display. Returns false with an empty
// kind when clean. A transport/RPC failure sets error and returns
// false (caller decides whether to fail open) - distinguish via error.
bool check_active_punishment(const Config& cfg, const std::string& access_token,
                             std::string& kind_out, std::string& reason_out,
                             std::string& expires_at_out, std::string& error);

// Server-side variant for the SUPERVISOR's mid-session sweep: asks
// whether a derived sb- supervisor id is currently punished, using
// only the anon key (the supervisor holds bearers, not Supabase
// JWTs). The lookup requires server_proof =
// HMAC-SHA256(publish_receipt_secret, "crumblt-punish-v1\n<sb-id>"),
// because the sb- id is derivable from a public profile UUID. Returns
// true when punished; error non-empty on transport failure or an
// empty proof (caller fails closed via its last-known cache).
bool punishment_for_supervisor_user(const Config& cfg, const std::string& supervisor_user_id,
                                    const std::string& server_proof,
                                    std::string& kind_out, std::string& expires_at_out,
                                    std::string& error);

// Ensures the room_memberships bridge row for this account through the
// ensure_room_membership RPC. The supervisor_user_id is derived
// server-side from auth.uid() and must equal the deterministic id for
// this session (see supervisor_user_id_for); a mismatch fails closed.
//  - When device_token is non-empty its SHA-256 hex is stored in
//    device_token_hash; the raw token is never sent to Supabase.
// Returns the effective supervisor_user_id in `supervisor_user_id_out`.
bool ensure_membership(const Config& cfg, const Session& session,
                       const std::string& device_token,
                       std::string& supervisor_user_id_out, std::string& error);

// Phase 3 #1: publish listing sync. After the supervisor accepts a
// room upload under the caller's account, Studio calls
// claim_supervisor_room with the supervisor-issued publish receipt to
// find-or-create the games row keyed by supervisor_room_id (published
// and private unless the row already carries a status the user set on
// the web), then link/refresh the matching room_instances row.
// instance_status is "uploaded", "faulted" or "deleted". Returns the
// games row id.
bool ensure_published_room(const Config& cfg, const Session& session,
                           const std::string& room_name,
                           const std::string& supervisor_room_id,
                           const std::string& publish_receipt,
                           const std::string& instance_status,
                           std::string& game_id_out, std::string& error);

// Supervisor <-> website room sync: reconciles the caller's rooms
// between the supervisor room list and the games/room_instances rows.
// New supervisor rooms get website rows; renames update titles; faulted
// rooms mark their instance faulted; rooms deleted on the supervisor
// mark their instance deleted (games rows are never auto-deleted).
// owner_id in the synced rows is session.user_id, so this only ever
// touches the caller's own listings. Counts are reported via the outs.
bool sync_rooms_with_supervisor(const Config& cfg, const Session& session,
                                const std::string& supervisor_url,
                                const std::string& bearer_token,
                                int& created_out, int& updated_out,
                                int& deleted_out, std::string& error);

// Play history: records (or refreshes) one play of a supervisor room
// for the signed-in account via the record_play RPC. The supervisor
// must supply a short-lived HMAC play receipt (only issued while the
// caller has a live tunnel to the room). Best-effort by design:
// callers treat failure as non-fatal (guests / unapplied patch /
// offline). Never throws; error is informational only.
bool record_play(const Config& cfg, const Session& session,
                 const std::string& supervisor_room_id,
                 int64_t issued_at, const std::string& play_receipt,
                 std::string& error);

// Session is usable right now (has an access token and is not within
// 30 s of expiry). Sessions with expires_at == 0 count as usable.
bool session_fresh(const Session& session, int64_t now_seconds);

} // namespace crumblt::supabase