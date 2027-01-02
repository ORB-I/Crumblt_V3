#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include "join_types.hpp"
namespace crumblt::supervisor_client {
bool token_is_valid(const std::string& token);

struct BearerLogin {
    bool ok{false};
    int status{0};
    std::string user_id;
    std::string tier; // user | tester | owner ("" if server omitted it)
    std::vector<std::string> scopes;
    std::string token; // minted device token (acquire_device_login only; empty for pasted-token validation)
    std::string display_name; // profile face name (account logins only; empty otherwise)
    std::string username;     // profile @handle (account logins only; empty otherwise)
    std::string error;
};

// Tokenless ("continue without a token") flow: mints a per-device identity
// (user tier: join/upload, own rooms only) from POST /api/v1/auth/device.
// Passing the previously saved device token continues that identity; with
// no/invalid token the supervisor mints a fresh unguessable one. The caller
// persists out.token owner-only. Validates the minted token exactly like a
// pasted token.
bool acquire_device_login(const std::string& supervisor_url, const std::string& existing_device_token, BearerLogin& out);
// Phase 3 account login: verifies Supabase credentials, ensures the
// room_memberships bridge row, then mints + validates a supervisor
// device token for the linked supervisor_user_id (hashed into the
// membership row; the raw token is never sent to Supabase).
// "Remember me": restores the saved Supabase session, refreshes it if
// stale, and silently mints a fresh supervisor token (verified bridge
// first, device fallback) WITHOUT asking for a password. Returns false
// (and clears the saved session) when there's nothing usable to restore.
bool acquire_remembered_login(const std::string& supervisor_url,
                              const std::string& supabase_url,
                              const std::string& supabase_anon_key,
                              const std::string& session_path,
                              BearerLogin& out);
bool acquire_account_login(const std::string& supervisor_url,
                          const std::string& supabase_url,
                          const std::string& supabase_anon_key,
                          const std::string& email,
                          const std::string& password,
                          const std::string& session_path,
                          BearerLogin& out);
// Validates a bearer token against GET /api/v1/auth/me.
bool validate_bearer_token(const std::string& supervisor_url, const std::string& token, BearerLogin& out);
// POST /rooms/<id>/<action> (stop|delete|spawn) with the bearer token.
bool supervisor_room_action(const std::string& supervisor_url, const std::string& room_id,
                            const std::string& action, const std::string& bearer_token, std::string& error);
// GET /rooms/<id>/play-receipt: short-lived HMAC proving the caller has a
// live tunnel to the room. The bearer token must be an account session's
// supervisor token (sb-... identity).
bool fetch_play_receipt(const std::string& supervisor_url, const std::string& room_id,
                        const std::string& bearer_token,
                        int64_t& issued_at_out, std::string& receipt_out,
                        std::string& error);
bool room_id_is_valid(const std::string& id);
} // namespace crumblt::supervisor_client
