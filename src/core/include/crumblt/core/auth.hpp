#pragma once
#include <functional>
#include <string>
#include <utility>

namespace crumblt::auth {

// Authorization hooks (extension point, inert by default: allow).
// Phase 3 account auth does NOT use these: Supabase owns credentials and
// the supervisor verifies Supabase JWTs itself at POST /api/v1/auth/account
// (see src/core/src/supabase_client.cpp verify_access_token). These hooks
// remain available for host-local policy checks via set_hooks();
// supervisor + room-server call sites below already consult them.
// Supervisor: impl could check the request Authorization header on
//   /rooms/upload, POST /rooms/<id>/spawn and /stop.
// Room server: impl could validate the join token against a user DB in
//   handle_join_request before issuing user_id (currently token_tag based).

struct AuthHooks {
    std::function<bool(const std::string& remote_ip, const std::string& method,
                       const std::string& path, std::string& error)> authorize_supervisor;
    std::function<bool(const std::string& room_id, const std::string& token,
                       std::string& error)> authorize_join;
};

inline AuthHooks& hooks() { static AuthHooks h; return h; }
inline void set_hooks(AuthHooks h) { hooks() = std::move(h); }

inline bool supervisor_allowed(const std::string& ip, const std::string& method,
                               const std::string& path, std::string& error) {
    return !hooks().authorize_supervisor || hooks().authorize_supervisor(ip, method, path, error);
}
inline bool join_allowed(const std::string& room, const std::string& token, std::string& error) {
    return !hooks().authorize_join || hooks().authorize_join(room, token, error);
}

} // namespace crumblt::auth
