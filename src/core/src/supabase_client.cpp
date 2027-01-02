#include "crumblt/core/supabase_client.hpp"

#include "crumblt/core/http_client.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/json.hpp"
#include "crumblt/core/sha256.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <map>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace crumblt::supabase {
namespace {

using crumblt::json::Value;

std::string strip_trailing_slash(std::string s) {
    while (!s.empty() && s.back() == '/') s.pop_back();
    return s;
}

std::string base_url(const Config& cfg) {
    std::string u = strip_trailing_slash(crumblt::io::trim_copy(cfg.url));
    // Config must be the bare project origin; tolerate a pasted
    // /rest/v1 or /auth/v1 suffix by trimming it (the client appends).
    const std::string rest = "/rest/v1";
    const std::string auth = "/auth/v1";
    if (u.size() > rest.size() && u.compare(u.size() - rest.size(), rest.size(), rest) == 0)
        u.erase(u.size() - rest.size());
    if (u.size() > auth.size() && u.compare(u.size() - auth.size(), auth.size(), auth) == 0)
        u.erase(u.size() - auth.size());
    return strip_trailing_slash(u);
}

std::map<std::string, std::string> auth_headers(const Config& cfg, const std::string& bearer = {}) {
    std::map<std::string, std::string> h;
    h["apikey"] = cfg.anon_key;
    h["Authorization"] = "Bearer " + (bearer.empty() ? cfg.anon_key : bearer);
    h["Content-Type"] = "application/json";
    return h;
}

std::string error_from(const http::Response& resp) {
    if (!resp.error.empty()) return crumblt::io::sanitize_log_text(resp.error);
    const std::string msg = resp.error_message();
    if (!msg.empty()) return crumblt::io::sanitize_log_text(msg);
    return "HTTP " + std::to_string(resp.status);
}

bool parse_profile_body(const std::string& body, Profile& out) {
    Value root;
    std::string pe;
    if (!Value::parse(body, root, pe)) return false;
    const Value* obj = &root;
    if (root.is_array()) {
        if (root.as_array().empty()) return false;
        obj = &root.as_array().front();
    }
    if (!obj->is_object()) return false;
    out.id = (*obj)["id"].as_string();
    out.username = (*obj)["username"].as_string();
    out.display_name = (*obj)["display_name"].as_string();
    out.bio = (*obj)["bio"].as_string();
    return !out.id.empty();
}

bool session_from_token_body(const std::string& body, Session& out) {
    return parse_auth_session(body, out);
}

} // namespace

std::string supervisor_user_id_for(const std::string& profile_id) {
    const std::string h = crumblt::crypto::sha256_hex(profile_id);
    return "sb-" + h.substr(0, 16);
}

bool parse_auth_session(const std::string& body, Session& out) {
    Value root;
    std::string pe;
    if (!Value::parse(body, root, pe) || !root.is_object()) return false;
    Session s;
    s.access_token = root["access_token"].as_string();
    s.refresh_token = root["refresh_token"].as_string();
    if (const Value* user = root.find("user")) {
        if (user->is_object()) {
            s.user_id = (*user)["id"].as_string();
            s.email = (*user)["email"].as_string();
        }
    }
    if (s.user_id.empty()) s.user_id = root["user_id"].as_string();
    const int64_t expires_in = root["expires_in"].as_int64(0);
    if (expires_in > 0) s.expires_at = crumblt::io::unix_now_seconds() + expires_in;
    if (s.access_token.empty() || s.user_id.empty()) return false;
    out = std::move(s);
    return true;
}

bool load_config(Config& out, std::string& error, const std::string& json_path) {
    Config cfg;
    if (const char* u = std::getenv("CRUMBLT_SUPABASE_URL")) cfg.url = u;
    if (const char* k = std::getenv("CRUMBLT_SUPABASE_ANON_KEY")) cfg.anon_key = k;
    cfg.url = crumblt::io::trim_copy(cfg.url);
    cfg.anon_key = crumblt::io::trim_copy(cfg.anon_key);

    if ((cfg.url.empty() || cfg.anon_key.empty()) && !json_path.empty()) {
        std::string text;
        if (crumblt::io::read_file(json_path, text, nullptr, 64 * 1024)) {
            Value root;
            std::string pe;
            if (Value::parse(text, root, pe) && root.is_object()) {
                if (cfg.url.empty()) cfg.url = crumblt::io::trim_copy(root["url"].as_string());
                if (cfg.anon_key.empty()) {
                    cfg.anon_key = crumblt::io::trim_copy(root["anon_key"].as_string());
                    if (cfg.anon_key.empty())
                        cfg.anon_key = crumblt::io::trim_copy(root["anonKey"].as_string());
                }
            }
        }
    }
    cfg.url = base_url(cfg);
    if (cfg.url.empty() || cfg.anon_key.empty() ||
        cfg.url.find("YOUR-") != std::string::npos ||
        cfg.anon_key.find("YOUR-") != std::string::npos) {
        error = "Supabase is not configured (set CRUMBLT_SUPABASE_URL / "
                "CRUMBLT_SUPABASE_ANON_KEY or a supabase.json next to the client)";
        return false;
    }
    if (cfg.url.rfind("https://", 0) != 0 && cfg.url.rfind("http://", 0) != 0) {
        error = "Supabase URL must start with https://";
        return false;
    }
    out = std::move(cfg);
    return true;
}

std::string exe_dir_supabase_json() {
#ifdef _WIN32
    char buf[1024]{};
    DWORD n = GetModuleFileNameA(nullptr, buf, static_cast<DWORD>(sizeof(buf)));
    if (n > 0 && n < sizeof(buf)) {
        std::filesystem::path p(buf);
        if (p.has_parent_path()) return (p.parent_path() / "supabase.json").generic_string();
    }
#endif
    return {};
}

std::string localappdata_crumblt_dir() {
#ifdef _WIN32
    if (const char* local = std::getenv("LOCALAPPDATA")) {
        if (*local) return std::string(local) + "\\Crumblt";
    }
#endif
    return {};
}

bool load_config_anywhere(Config& out, std::string& error) {
    std::string err;
    if (load_config(out, err)) return true;
    const std::string exe_json = exe_dir_supabase_json();
    if (!exe_json.empty() && load_config(out, err, exe_json)) return true;
    const std::string dir = localappdata_crumblt_dir();
    if (!dir.empty()) {
        const std::string p = dir + "\\supabase.json";
        if (load_config(out, err, p)) return true;
        // Versioned launcher installs: client/<ver>/ and studio/<ver>/.
        std::error_code ec;
        const std::filesystem::path base(dir);
        for (const char* sub : {"client", "studio"}) {
            const std::filesystem::path subdir = base / sub;
            if (!std::filesystem::is_directory(subdir, ec)) continue;
            for (const auto& entry : std::filesystem::directory_iterator(subdir, ec)) {
                if (!entry.is_directory(ec)) continue;
                const std::string cand = (entry.path() / "supabase.json").generic_string();
                if (load_config(out, err, cand)) return true;
            }
        }
    }
    error = err.empty() ? "Supabase is not configured" : err;
    return false;
}

bool load_session(Session& out, const std::string& path) {
    if (path.empty()) return false;
    std::string text;
    if (!crumblt::io::read_file(path, text, nullptr, 64 * 1024)) return false;
    Value root;
    std::string pe;
    if (!Value::parse(text, root, pe) || !root.is_object()) return false;
    Session s;
    s.access_token = root["access_token"].as_string();
    s.refresh_token = root["refresh_token"].as_string();
    s.user_id = root["user_id"].as_string();
    s.email = root["email"].as_string();
    s.expires_at = root["expires_at"].as_int64(0);
    if (s.access_token.empty() || s.user_id.empty()) return false;
    out = std::move(s);
    return true;
}

bool save_session(const Session& session, const std::string& path, std::string& error) {
    if (path.empty()) { error = "no local session path"; return false; }
    Value root = Value::make_object();
    root["access_token"] = Value::make_string(session.access_token);
    root["refresh_token"] = Value::make_string(session.refresh_token);
    root["user_id"] = Value::make_string(session.user_id);
    root["email"] = Value::make_string(session.email);
    root["expires_at"] = Value::make_integer(session.expires_at);
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    return crumblt::io::write_file_owner_only(path, root.dump(), &error);
}

void clear_session(const std::string& path) {
    if (path.empty()) return;
    std::error_code ec;
    std::filesystem::remove(path, ec);
}


bool record_play(const Config& cfg, const Session& session,
                 const std::string& supervisor_room_id,
                 int64_t issued_at, const std::string& play_receipt,
                 std::string& error) {
    error.clear();
    if (session.user_id.empty() || session.access_token.empty()) { error = "missing account session"; return false; }
    if (supervisor_room_id.empty() || supervisor_room_id.size() > 64) { error = "invalid supervisor room id"; return false; }
    if (issued_at <= 0 || play_receipt.size() != 64) { error = "invalid play receipt"; return false; }
    http::Options opts; opts.timeout_ms = 10000;
    auto hdrs = auth_headers(cfg, session.access_token);
    Value body = Value::make_object();
    body["p_supervisor_room_id"] = Value::make_string(supervisor_room_id);
    body["p_issued_at"] = Value::make_integer(issued_at);
    body["p_play_receipt"] = Value::make_string(play_receipt);
    const std::string url = http::join_url(base_url(cfg), "/rest/v1/rpc/record_play");
    auto resp = http::request("POST", url, body.dump(), hdrs, opts);
    if (!resp.ok()) { error = error_from(resp); return false; }
    return true;
}

bool session_fresh(const Session& session, int64_t now_seconds) {
    if (session.access_token.empty()) return false;
    if (session.expires_at == 0) return true;
    return session.expires_at > now_seconds + 30;
}

bool fetch_profile(const Config& cfg, const Session& session, Profile& out, std::string& error) {
    http::Options opts;
    opts.timeout_ms = 10000;
    const std::string url = http::join_url(base_url(cfg),
        "/rest/v1/profiles?select=id,username,display_name,bio&id=eq." +
            http::url_encode_component(session.user_id) + "&limit=1");
    auto resp = http::request("GET", url, {}, auth_headers(cfg, session.access_token), opts);
    if (!resp.ok()) { error = error_from(resp); return false; }
    if (!parse_profile_body(resp.body, out)) { error = "profile not found"; return false; }
    return true;
}

bool refresh_session(const Config& cfg, const Session& current, Session& out, std::string& error) {
    if (current.refresh_token.empty()) { error = "no refresh token"; return false; }
    Value body = Value::make_object();
    body["grant_type"] = Value::make_string("refresh_token");
    body["refresh_token"] = Value::make_string(current.refresh_token);
    http::Options opts;
    opts.timeout_ms = 10000;
    auto resp = http::request("POST",
        http::join_url(base_url(cfg), "/auth/v1/token?grant_type=refresh_token"),
        body.dump(), auth_headers(cfg), opts);
    if (!resp.ok()) { error = error_from(resp); return false; }
    if (!session_from_token_body(resp.body, out)) { error = "refresh returned invalid session"; return false; }
    if (out.refresh_token.empty()) out.refresh_token = current.refresh_token;
    if (out.user_id.empty()) out.user_id = current.user_id;
    if (out.email.empty()) out.email = current.email;
    return true;
}

namespace {

bool auth_with_password(const Config& cfg, const std::string& path, const std::string& email,
                        const std::string& password, LoginResult& out) {
    Value body = Value::make_object();
    body["email"] = Value::make_string(email);
    body["password"] = Value::make_string(password);
    http::Options opts;
    opts.timeout_ms = 15000;
    auto resp = http::request("POST", http::join_url(base_url(cfg), path),
                              body.dump(), auth_headers(cfg), opts);
    if (!resp.ok()) {
        out.error = error_from(resp);
        if (resp.status == 400 || resp.status == 401 || resp.status == 403)
            out.error = "invalid email or password";
        return false;
    }
    // Sign-up with email confirmation enabled returns no session yet.
    if (!session_from_token_body(resp.body, out.session)) {
        Value root;
        std::string pe;
        if (Value::parse(resp.body, root, pe) && root.is_object()) {
            out.needs_email_confirmation = true;
            out.error = "check your email to confirm your account, then log in";
            return false;
        }
        out.error = "login returned invalid session";
        return false;
    }
    std::string perr;
    Profile p;
    if (fetch_profile(cfg, out.session, p, perr)) out.profile = p;
    out.ok = true;
    return true;
}

} // namespace

bool is_username_identifier(const std::string& identifier) {
    const std::string v = crumblt::io::trim_copy(identifier);
    if (v.size() < 3 || v.size() > 24) return false;
    if (v.find('@') != std::string::npos) return false;
    for (char c : v) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
        if (!ok) return false;
    }
    const char first = v.front();
    return (first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z') ||
           (first >= '0' && first <= '9') || first == '_';
}

std::string synthetic_email_for_username(const std::string& username) {
    std::string u = crumblt::io::trim_copy(username);
    for (char& c : u) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return u + "@users.crumblt.com";
}

std::string resolve_login_email(const std::string& identifier) {
    const std::string v = crumblt::io::trim_copy(identifier);
    if (v.find('@') != std::string::npos) return v;
    return synthetic_email_for_username(v);
}

bool is_synthetic_email(const std::string& email) {
    static const std::string kDomain = "@users.crumblt.com";
    const std::string e = crumblt::io::trim_copy(email);
    return e.size() > kDomain.size() &&
           e.compare(e.size() - kDomain.size(), kDomain.size(), kDomain) == 0;
}
namespace {

bool lookup_contact_email(const Config& cfg, const std::string& username, std::string& out) {
    http::Options opts;
    opts.timeout_ms = 10000;
    const std::string url = http::join_url(base_url(cfg),
        "/rest/v1/profiles?select=contact_email&username=eq." +
            http::url_encode_component(synthetic_email_for_username(username).substr(0, synthetic_email_for_username(username).find('@'))) +
            "&limit=1");
    auto resp = http::request("GET", url, {}, auth_headers(cfg), opts);
    if (!resp.ok()) return false;
    Value root;
    std::string pe;
    if (!Value::parse(resp.body, root, pe) || !root.is_array() || root.as_array().empty()) return false;
    out = crumblt::io::trim_copy(root.as_array().front()["contact_email"].as_string());
    return !out.empty() && out.find('@') != std::string::npos;
}

// Password-gated username login. Returns true when the RPC responded
// (out is the real login email, or empty when the username is unknown,
// the password is wrong, or it is a username-only account). Returns
// false only when the RPC is not deployed yet so sign_in can use the
// legacy contact_email lookup as a pre-migration fallback.
bool resolve_login_email_rpc(const Config& cfg, const std::string& username,
                             const std::string& password, std::string& out) {
    out.clear();
    std::string u = crumblt::io::trim_copy(username);
    for (char& c : u) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    Value body = Value::make_object();
    body["p_username"] = Value::make_string(u);
    body["p_password"] = Value::make_string(password);
    http::Options opts;
    opts.timeout_ms = 15000;
    auto resp = http::request("POST",
        http::join_url(base_url(cfg), "/rest/v1/rpc/resolve_login_email"),
        body.dump(), auth_headers(cfg), opts);
    if (!resp.ok()) return false;
    Value root;
    std::string pe;
    if (!Value::parse(resp.body, root, pe)) return false;
    const std::string email = root.is_string() ? crumblt::io::trim_copy(root.as_string()) : std::string{};
    if (!email.empty() && email.find('@') != std::string::npos && !is_synthetic_email(email)) {
        std::string low;
        for (char c : email) low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        out = low;
    }
    return true;
}

} // namespace

bool sign_in(const Config& cfg, const std::string& email, const std::string& password,
             LoginResult& out) {
    out = LoginResult{};
    std::string login_email = resolve_login_email(email);
    // Accounts created with a real email use it as the Auth identity, so a
    // bare username must resolve to it first. The RPC only returns the
    // address after checking the password; it is deployed with
    // security_hardening_patch.sql. Until then fall back to the old
    // profiles.contact_email lookup. If the RPC responds with null we do NOT
    // fall back: that means wrong password, unknown username, or a
    // username-only account (which uses the synthetic address above).
    if (is_username_identifier(email)) {
        std::string rpc_email;
        if (resolve_login_email_rpc(cfg, email, password, rpc_email)) {
            if (!rpc_email.empty()) login_email = rpc_email;
        } else {
            std::string contact;
            if (lookup_contact_email(cfg, email, contact)) login_email = contact;
        }
    }
    return auth_with_password(cfg, "/auth/v1/token?grant_type=password", login_email, password, out);
}

bool sign_up(const Config& cfg, const std::string& email, const std::string& password,
             LoginResult& out) {
    out = LoginResult{};
    return auth_with_password(cfg, "/auth/v1/signup", resolve_login_email(email), password, out);
}

bool verify_access_token(const Config& cfg, const std::string& access_token,
                         std::string& user_id_out, std::string& error) {
    user_id_out.clear();
    error.clear();
    if (access_token.empty() || cfg.url.empty() || cfg.anon_key.empty()) {
        error = "missing token or Supabase config"; return false;
    }
    http::Options opts; opts.timeout_ms = 10000;
    auto resp = http::request("GET", http::join_url(base_url(cfg), "/auth/v1/user"), {},
                              auth_headers(cfg, access_token), opts);
    if (!resp.ok()) { error = error_from(resp); return false; }
    Value root; std::string pe;
    if (!Value::parse(resp.body, root, pe) || !root.is_object()) { error = "invalid user response"; return false; }
    user_id_out = root["id"].as_string();
    if (user_id_out.empty()) { error = "no user id in response"; return false; }
    return true;
}

bool site_role_for_access_token(const Config& cfg, const std::string& access_token,
                                std::string& role_out, std::string& error) {
    role_out = "user";
    error.clear();
    if (access_token.empty() || cfg.url.empty() || cfg.anon_key.empty()) {
        error = "missing token or Supabase config"; return false;
    }
    http::Options opts; opts.timeout_ms = 10000;
    auto resp = http::request("POST", http::join_url(base_url(cfg), "/rest/v1/rpc/my_site_role"),
                              "{}", auth_headers(cfg, access_token), opts);
    if (!resp.ok()) { error = error_from(resp); return false; }
    Value root; std::string pe;
    if (!Value::parse(resp.body, root, pe)) { error = "invalid site role response"; return false; }
    std::string role;
    if (root.is_string()) role = root.as_string();
    else if (root.is_array() && !root.as_array().empty()) role = root.as_array().front().as_string();
    else if (root.is_object()) role = root["my_site_role"].as_string();
    std::string low;
    for (char ch : role) low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    if (low == "tester" || low == "moderator" || low == "admin" || low == "owner" || low == "user") {
        role_out = low;
    } else {
        role_out = "user";
    }
    return true;
}

bool check_active_punishment(const Config& cfg, const std::string& access_token,
                             std::string& kind_out, std::string& reason_out,
                             std::string& expires_at_out, std::string& error) {
    kind_out.clear(); reason_out.clear(); expires_at_out.clear(); error.clear();
    if (access_token.empty() || cfg.url.empty() || cfg.anon_key.empty()) {
        error = "missing token or Supabase config"; return false;
    }
    http::Options opts; opts.timeout_ms = 10000;
    auto resp = http::request("POST", http::join_url(base_url(cfg), "/rest/v1/rpc/my_active_punishment"),
                              "{}", auth_headers(cfg, access_token), opts);
    if (!resp.ok()) { error = error_from(resp); return false; }
    Value root; std::string pe;
    if (!Value::parse(resp.body, root, pe)) { error = "invalid punishment response"; return false; }
    if (root.is_array() && !root.as_array().empty()) {
        const Value& first = root.as_array().front();
        kind_out = first["kind"].as_string();
        reason_out = first["reason"].as_string();
        expires_at_out = first["expires_at"].as_string();
        return !kind_out.empty();
    }
    if (root.is_object() && !root["kind"].as_string().empty()) {
        kind_out = root["kind"].as_string();
        reason_out = root["reason"].as_string();
        expires_at_out = root["expires_at"].as_string();
        return true;
    }
    return false;
}

bool punishment_for_supervisor_user(const Config& cfg, const std::string& supervisor_user_id,
                                    const std::string& server_proof,
                                    std::string& kind_out, std::string& expires_at_out,
                                    std::string& error) {
    kind_out.clear(); expires_at_out.clear(); error.clear();
    if (supervisor_user_id.empty() || cfg.url.empty() || cfg.anon_key.empty()) {
        error = "missing supervisor id or Supabase config"; return false;
    }
    if (server_proof.empty()) {
        // The RPC requires an HMAC proof; without it the lookup would
        // silently return no rows and look "not punished". Report an
        // error so the caller falls back to its last-known cache.
        error = "missing punishment proof"; return false;
    }
    http::Options opts; opts.timeout_ms = 8000;
    Value body = Value::make_object();
    body["p_supervisor_user_id"] = Value::make_string(supervisor_user_id);
    body["p_proof"] = Value::make_string(server_proof);
    auto resp = http::request("POST", http::join_url(base_url(cfg), "/rest/v1/rpc/punishment_for_supervisor_user"),
                              body.dump(), auth_headers(cfg), opts);
    if (!resp.ok()) { error = error_from(resp); return false; }
    Value root; std::string pe;
    if (!Value::parse(resp.body, root, pe)) { error = "invalid punishment lookup response"; return false; }
    if (root.is_array() && !root.as_array().empty()) {
        const Value& first = root.as_array().front();
        kind_out = first["kind"].as_string();
        expires_at_out = first["expires_at"].as_string();
        return !kind_out.empty();
    }
    if (root.is_object() && !root["kind"].as_string().empty()) {
        kind_out = root["kind"].as_string();
        expires_at_out = root["expires_at"].as_string();
        return true;
    }
    return false;
}

bool ensure_membership(const Config& cfg, const Session& session,
                       const std::string& device_token,
                       std::string& supervisor_user_id_out, std::string& error) {
    supervisor_user_id_out.clear();
    error.clear();
    if (session.user_id.empty() || session.access_token.empty()) {
        error = "missing account session"; return false;
    }
    const std::string expected = supervisor_user_id_for(session.user_id);
    Value body = Value::make_object();
    if (!device_token.empty())
        body["p_device_token_hash"] = Value::make_string(crumblt::crypto::sha256_hex(device_token));

    http::Options opts;
    opts.timeout_ms = 10000;
    auto resp = http::request("POST", http::join_url(base_url(cfg), "/rest/v1/rpc/ensure_room_membership"),
                              body.dump(), auth_headers(cfg, session.access_token), opts);
    if (!resp.ok()) { error = error_from(resp); return false; }

    Value root;
    std::string pe;
    if (!Value::parse(resp.body, root, pe)) { error = "invalid membership response"; return false; }
    const Value* obj = &root;
    if (root.is_array()) {
        if (root.as_array().empty()) { error = "membership RPC returned no identity"; return false; }
        obj = &root.as_array().front();
    }
    if (!obj->is_object()) { error = "membership RPC returned no identity"; return false; }
    const std::string stored = (*obj)["supervisor_user_id"].as_string();
    if (stored.empty() || !crumblt::crypto::constant_time_equal(stored, expected)) {
        error = "membership RPC returned an unexpected supervisor identity";
        return false;
    }
    supervisor_user_id_out = expected;
    return true;
}

bool ensure_published_room(const Config& cfg, const Session& session,
                           const std::string& room_name,
                           const std::string& supervisor_room_id,
                           const std::string& publish_receipt,
                           const std::string& instance_status,
                           std::string& game_id_out, std::string& error) {
    game_id_out.clear();
    error.clear();
    if (session.user_id.empty() || session.access_token.empty() || supervisor_room_id.empty()) {
        error = "missing account session or room id"; return false;
    }
    if (publish_receipt.empty()) {
        error = "missing supervisor publish receipt (supervisor signing may not be configured)";
        return false;
    }
    const std::string status = instance_status.empty() ? std::string("uploaded") : instance_status;
    if (status != "uploaded" && status != "faulted" && status != "deleted") {
        error = "invalid room instance status"; return false;
    }

    Value body = Value::make_object();
    body["p_supervisor_room_id"] = Value::make_string(supervisor_room_id);
    body["p_room_name"] = Value::make_string(room_name.empty() ? std::string("Untitled room") : room_name);
    body["p_publish_receipt"] = Value::make_string(publish_receipt);
    body["p_instance_status"] = Value::make_string(status);

    http::Options opts; opts.timeout_ms = 10000;
    auto resp = http::request("POST", http::join_url(base_url(cfg), "/rest/v1/rpc/claim_supervisor_room"),
                              body.dump(), auth_headers(cfg, session.access_token), opts);
    if (!resp.ok()) { error = error_from(resp); return false; }

    Value root; std::string pe;
    if (!Value::parse(resp.body, root, pe)) { error = "invalid room claim response"; return false; }
    const Value* obj = &root;
    if (root.is_array()) {
        if (root.as_array().empty()) { error = "room claim RPC returned no game id"; return false; }
        obj = &root.as_array().front();
    }
    if (!obj->is_object()) { error = "room claim RPC returned no game id"; return false; }
    game_id_out = (*obj)["game_id"].as_string();
    if (game_id_out.empty()) { error = "room claim RPC returned no game id"; return false; }
    return true;
}

bool sync_rooms_with_supervisor(const Config& cfg, const Session& session,
                                const std::string& supervisor_url,
                                const std::string& bearer_token,
                                int& created_out, int& updated_out,
                                int& deleted_out, std::string& error) {
    created_out = 0; updated_out = 0; deleted_out = 0;
    error.clear();
    if (session.user_id.empty() || session.access_token.empty()) { error = "missing account session"; return false; }
    if (supervisor_url.empty()) { error = "missing supervisor url"; return false; }

    http::Options opts; opts.timeout_ms = 10000;
    auto hdrs = auth_headers(cfg, session.access_token);

    // 1) Supervisor rooms for this caller. The bearer carries the
    // caller's supervisor tier, so the full room_to_json (including
    // uploaded_by) comes back for rooms they may inspect; public rooms
    // they cannot inspect come back redacted without uploaded_by and
    // are skipped. Only rooms uploaded_by this caller are synced, and
    // only that same exact identity receives their publish receipt.
    struct SupRoom {
        std::string id; std::string name; std::string status;
        bool faulted{false}; std::string receipt;
    };
    std::vector<SupRoom> sup_rooms;
    {
        std::map<std::string, std::string> sh;
        sh["Accept"] = "application/json";
        if (!bearer_token.empty()) sh["Authorization"] = "Bearer " + bearer_token;
        const std::string url = http::join_url(supervisor_url, "/api/v1/rooms");
        auto resp = http::request("GET", url, {}, sh, opts);
        if (!resp.ok()) { error = "supervisor rooms: " + error_from(resp); return false; }
        Value root; std::string pe;
        if (!Value::parse(resp.body, root, pe) || !root.is_array()) { error = "supervisor rooms: invalid response"; return false; }
        const std::string me = supervisor_user_id_for(session.user_id);
        for (const auto& el : root.as_array()) {
            if (!el.is_object()) continue;
            const std::string by = el["uploaded_by"].as_string();
            if (by.empty() || by != me) continue; // redacted or someone else's
            SupRoom sr;
            sr.id = el["id"].as_string();
            sr.name = el["name"].as_string();
            sr.status = el["status"].as_string();
            sr.faulted = el["faulted"].as_bool();
            sr.receipt = el["publish_receipt"].as_string();
            if (!sr.id.empty()) sup_rooms.push_back(std::move(sr));
        }
    }

    // 2) Website rows for this caller (games carrying a supervisor id,
    // plus their instances for status).
    struct WebGame {
        std::string id; std::string supervisor_room_id; std::string title;
        bool verified{false};
    };
    std::vector<WebGame> web_games;
    std::map<std::string, std::string> web_instance_status; // supervisor_room_id -> status
    {
        const std::string url = http::join_url(base_url(cfg),
            "/rest/v1/games?select=id,title,supervisor_room_id,room_verified_at&owner_id=eq." +
                http::url_encode_component(session.user_id));
        auto resp = http::request("GET", url, {}, hdrs, opts);
        if (!resp.ok()) { error = "website games: " + error_from(resp); return false; }
        Value root; std::string pe;
        if (!Value::parse(resp.body, root, pe) || !root.is_array()) { error = "website games: invalid response"; return false; }
        for (const auto& el : root.as_array()) {
            if (!el.is_object()) continue;
            WebGame g;
            g.id = el["id"].as_string();
            g.supervisor_room_id = el["supervisor_room_id"].as_string();
            g.title = el["title"].as_string();
            g.verified = !el["room_verified_at"].as_string().empty();
            if (!g.id.empty() && !g.supervisor_room_id.empty()) web_games.push_back(std::move(g));
        }
    }
    {
        const std::string url = http::join_url(base_url(cfg),
            "/rest/v1/room_instances?select=supervisor_room_id,status&owner_id=eq." +
                http::url_encode_component(session.user_id));
        auto resp = http::request("GET", url, {}, hdrs, opts);
        if (!resp.ok()) { error = "website instances: " + error_from(resp); return false; }
        Value root; std::string pe;
        if (!Value::parse(resp.body, root, pe) || !root.is_array()) { error = "website instances: invalid response"; return false; }
        for (const auto& el : root.as_array()) {
            if (!el.is_object()) continue;
            const std::string rid = el["supervisor_room_id"].as_string();
            if (!rid.empty()) web_instance_status[rid] = el["status"].as_string();
        }
    }

    std::map<std::string, const WebGame*> by_room_id;
    for (const auto& g : web_games) by_room_id[g.supervisor_room_id] = &g;

    std::string first_error;
    auto note_error = [&](const std::string& msg) {
        if (first_error.empty()) first_error = msg;
    };
    auto normalized_title = [](const std::string& name) {
        std::string title = name.empty() ? std::string("Untitled room") : name;
        if (title.size() > 80) title.resize(80);
        return title;
    };

    // 3) Supervisor -> website. Every create/re-claim/rename/status
    // refresh goes through claim_supervisor_room with the receipt the
    // supervisor handed to this exact uploader; direct table writes are
    // revoked.
    for (const auto& sr : sup_rooms) {
        const std::string want = sr.faulted ? std::string("faulted") : std::string("uploaded");
        const std::string title = normalized_title(sr.name);
        auto it = by_room_id.find(sr.id);
        if (it == by_room_id.end()) {
            std::string gid, gerr;
            if (ensure_published_room(cfg, session, title, sr.id, sr.receipt, want, gid, gerr)) {
                ++created_out;
            } else {
                note_error("room " + sr.id + ": " + gerr);
            }
        } else {
            const WebGame* g = it->second;
            const std::string cur = web_instance_status.count(sr.id) ? web_instance_status[sr.id] : std::string();
            const bool title_changed = g->title != title;
            const bool instance_changed = cur.empty() || (cur != want && cur != "deleted");
            if (!g->verified || title_changed || instance_changed) {
                std::string gid, gerr;
                if (ensure_published_room(cfg, session, title, sr.id, sr.receipt, want, gid, gerr)) {
                    ++updated_out;
                } else {
                    note_error("room " + sr.id + ": " + gerr);
                }
            }
        }
    }

    // 4) Website -> supervisor: instances whose room vanished from the
    // supervisor get marked deleted through the RPC (the games row itself
    // stays). Legacy unverified rows are still the caller's own rows.
    std::map<std::string, bool> live;
    for (const auto& sr : sup_rooms) live[sr.id] = true;
    for (const auto& g : web_games) {
        if (live.count(g.supervisor_room_id)) continue;
        const std::string cur = web_instance_status.count(g.supervisor_room_id) ? web_instance_status[g.supervisor_room_id] : std::string();
        if (!cur.empty() && cur != "deleted") {
            Value body = Value::make_object();
            body["p_supervisor_room_id"] = Value::make_string(g.supervisor_room_id);
            auto resp = http::request("POST",
                http::join_url(base_url(cfg), "/rest/v1/rpc/mark_room_instance_deleted"),
                body.dump(), hdrs, opts);
            if (resp.ok()) ++deleted_out;
            else note_error("room " + g.supervisor_room_id + ": " + error_from(resp));
        }
    }
    if (!first_error.empty()) { error = first_error; return false; }
    return true;
}

} // namespace crumblt::supabase