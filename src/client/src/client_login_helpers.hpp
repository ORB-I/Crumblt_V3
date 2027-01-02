#pragma once

#include <string>

#include "crumblt/core/http_client.hpp"
#include "supervisor_client.hpp"

namespace crumblt::client_login {

struct SupabasePublicConfig {
    std::string url;
    std::string anon_key;
};

std::string guest_install_dir();
// Per-device supervisor identity token. Persisted owner-only next to the
// account session; sent back to /api/v1/auth/device to continue the same
// device identity across relaunches.
std::string device_token_path();
std::string load_device_token();
bool save_device_token(const std::string& token);
std::string supabase_session_path();
SupabasePublicConfig load_supabase_public_config();
void sync_rooms_best_effort(const std::string& supervisor_base,
                            const std::string& bearer_token);
bool enrich_login_from_saved_session(crumblt::supervisor_client::BearerLogin& login,
                                     std::string* email_out = nullptr);
// Best-effort play history after a room join: fetches a short-lived
// supervisor play receipt (issued only while the caller has a live
// tunnel to the room) and submits it to the Supabase record_play RPC.
// Quiet no-op for guests, missing sessions, or unapplied patches.
void record_play_best_effort(const std::string& supervisor_url,
                             const std::string& supervisor_room_id,
                             const std::string& bearer_token);
crumblt::http::SecureUrlPolicy join_secure_policy();

// Display label sent as join_request.username (used by the room server for
// chat and avatar labels): profile face name when known, else the identity
// label. Capped/sanitized the same way the server sanitizes usernames.
std::string join_username_for_display(const std::string& face_name,
                                      const std::string& fallback_name);

} // namespace crumblt::client_login
