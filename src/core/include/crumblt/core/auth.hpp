#pragma once
#include <functional>
#include <string>
#include <utility>

namespace crumblt::auth {

// Authorization hooks for the (forthcoming) user-auth API/database.
// Inert by default (allow). Once the user DB exists, install implementations
// via set_hooks(); supervisor + room-server call sites below already consult
// them, so no protocol change will be needed.
// Supervisor: future impl checks the request Authorization header on
//   /rooms/upload, POST /rooms/<id>/spawn and /stop.
// Room server: future impl validates the join token against the user DB in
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
