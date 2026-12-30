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
std::string load_or_create_install_id();
std::string supabase_session_path();
SupabasePublicConfig load_supabase_public_config();
void sync_rooms_best_effort(const std::string& supervisor_base,
                            const std::string& bearer_token);
bool enrich_login_from_saved_session(crumblt::supervisor_client::BearerLogin& login,
                                     std::string* email_out = nullptr);
void record_play_best_effort(const std::string& supervisor_room_id);
crumblt::http::SecureUrlPolicy join_secure_policy();

} // namespace crumblt::client_login
