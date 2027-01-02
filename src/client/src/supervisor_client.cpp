#include "supervisor_client.hpp"
#include "crumblt/core/http_client.hpp"
#include "crumblt/core/identity.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/json.hpp"
#include "crumblt/core/sha256.hpp"
#include "crumblt/core/supabase_client.hpp"
#include "crumblt/core/logger.hpp"
#include <SDL3/SDL_process.h>
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <map>
#include <system_error>
#include <vector>
#include <thread>
#include <chrono>
#include <ctime>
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
namespace crumblt::supervisor_client {
bool token_is_valid(const std::string& token) {
    if (token.size() < 8 || token.size() > 256) return false;
    for (unsigned char c : token) {
        if (c < 0x21 || c > 0x7e) return false;
    }
    return true;
}
bool room_id_is_valid(const std::string& id) {
    if (id.empty() || id.size() > kMaxRoomIdBytes) return false;
    if (id == "." || id == "..") return false;
    for (unsigned char c : id) {
        if (!(std::isalnum(c) || c == '_' || c == '-')) return false;
    }
    return true;
}
} // namespace crumblt::supervisor_client



std::string clean_room_text(const std::string& raw, size_t max_bytes, const char* fallback) {
    std::string cleaned = crumblt::io::bounded_ui_text(raw, max_bytes);
    if (cleaned.empty() && fallback) return fallback;
    return cleaned;
}

std::string default_token_path() {
#ifdef _WIN32
    if (const char* local = std::getenv("LOCALAPPDATA"); local && *local) {
        return (fs::path(local) / "Crumblt" / "client_token.txt").generic_string();
    }
#else
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) {
        return (fs::path(xdg) / "crumblt" / "client_token.txt").generic_string();
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return (fs::path(home) / ".config" / "crumblt" / "client_token.txt").generic_string();
    }
#endif
    // No CWD fallback: a token in the working directory is world-readable
    // and can be planted by other local users. Fail closed (empty path).
    return std::string();
}

bool parse_room_json(const Value& obj, SupervisorRoom& room) {
    if (!obj.is_object()) return false;
    SupervisorRoom parsed;
    parsed.id = obj["id"].as_string();
    if (!crumblt::supervisor_client::room_id_is_valid(parsed.id)) return false;
    parsed.name = clean_room_text(obj["name"].as_string(), 128, "Untitled Room");
    parsed.status = clean_room_text(obj["status"].as_string(), 32, nullptr);
    parsed.uploaded_by = clean_room_text(obj["uploaded_by"].as_string(), kMaxDisplayNameBytes,
                                         "anonymous");
    parsed.last_active = clean_room_text(obj["last_active"].as_string(), 64, nullptr);
    parsed.active = obj["active"].as_bool(false);
    parsed.faulted = obj["faulted"].as_bool(false) || parsed.status == "faulted";
    parsed.quarantined = obj["quarantined"].as_bool(false);
    parsed.players = static_cast<uint32_t>(std::min<uint64_t>(obj["players"].as_uint64(0), 1000000));
    parsed.max_occupants = static_cast<uint32_t>(
        std::min<uint64_t>(obj["max_occupants"].as_uint64(64), 1000000));
    if (parsed.max_occupants == 0) parsed.max_occupants = 64;
    const uint64_t port = obj["port"].as_uint64(0);
    parsed.port = (port > 0 && port <= 65535) ? static_cast<uint16_t>(port) : 0;
    room = std::move(parsed);
    return true;
}


std::string format_punishment_expiry(const std::string& iso) {
    // "2026-12-30T02:41:14.547591+00:00" -> "Dec 30, 2:41 AM"
    // (local time). Unparseable/date-only input passes through trimmed.
    const std::string s = crumblt::io::trim_copy(iso);
    if (s.size() < 16 || s[4] != '-' || s[7] != '-' || (s[10] != 'T' && s[10] != ' ')) return s;
    auto num = [&](size_t pos, size_t len) -> int {
        int v = 0;
        for (size_t i = pos; i < pos + len && i < s.size(); ++i) {
            if (s[i] < '0' || s[i] > '9') return -1;
            v = v * 10 + (s[i] - '0');
        }
        return v;
    };
    const int year = num(0, 4), mon = num(5, 2), day = num(8, 2);
    const int hour = num(11, 2), min = num(14, 2);
    if (year < 1970 || mon < 1 || mon > 12 || day < 1 || day > 31 || hour < 0 || hour > 23 || min < 0 || min > 59) return s;
    // Convert the UTC wall time to local display via mktime on a tm
    // built from the parsed fields (input carries +00:00 from Postgres;
    // offsets other than that are rare enough to display as-given).
    std::tm tmv{};
    tmv.tm_year = year - 1900; tmv.tm_mon = mon - 1; tmv.tm_mday = day;
    tmv.tm_hour = hour; tmv.tm_min = min; tmv.tm_sec = 0; tmv.tm_isdst = -1;
#ifdef _WIN32
    const std::time_t utc = _mkgmtime(&tmv);
#else
    const std::time_t utc = timegm(&tmv);
#endif
    std::tm local{};
    localtime_s(&local, &utc);
    char buf[64]{};
    std::strftime(buf, sizeof(buf), "%b %d, %I:%M %p", &local);
    std::string out(buf);
    // strftime %d zero-pads ("Dec 05"); drop the leading zero.
    const size_t comma = out.find(", ");
    if (comma != std::string::npos && comma + 2 < out.size() && out[comma + 2] == '0') out.erase(comma + 2, 1);
    // %I zero-pads the 12-hour ("02:41 PM"); drop it for friendliness.
    const size_t colon = out.find(':');
    if (colon != std::string::npos && colon >= 2 && out[colon - 2] == '0') out.erase(colon - 2, 1);
    return out;
}

std::string punishment_message(const std::string& kind, const std::string& expires_at, const std::string& reason) {
    std::string msg = std::string("This account is ") + (kind == "ban" ? "banned" : "suspended");
    if (!expires_at.empty()) msg += " until " + format_punishment_expiry(expires_at) + ".";
    else if (kind == "ban") msg += " permanently.";
    else msg += ".";
    if (!reason.empty()) msg += " Reason: " + reason;
    return msg;
}

std::string response_error(const crumblt::http::Response& resp) {
    if (!resp.error.empty()) return resp.error;
    std::string msg = resp.error_message();
    if (msg.empty()) msg = "HTTP " + std::to_string(resp.status);
    return msg;
}

std::string http_base(const std::string& raw) {
    crumblt::http::SupervisorEndpoint endpoint;
    std::string error;
    if (crumblt::http::resolve_supervisor_endpoint(raw, endpoint, error)) {
        return endpoint.base_url;
    }
    return crumblt::io::trim_copy(raw);
}

bool fetch_rooms_once(const std::string& supervisor_url,
                      std::vector<SupervisorRoom>& rooms,
                      std::string& error,
                      const std::string& bearer_token) {
    rooms.clear();
    crumblt::http::Options opts;
    opts.timeout_ms = 8000;
    // Listing rooms may include a large registry, allow a generous response.
    opts.max_response_bytes = 64u * 1024u * 1024u;
    std::map<std::string, std::string> hdrs;
    if (!bearer_token.empty()) hdrs["Authorization"] = "Bearer " + bearer_token;
    auto resp = crumblt::http::request("GET",
        crumblt::http::join_url(http_base(supervisor_url), "/rooms"), {}, hdrs, opts);
    if (!resp.ok()) {
        error = response_error(resp);
        return false;
    }
    Value root;
    std::string parse_error;
    if (!Value::parse(resp.body, root, parse_error) || !root.is_array()) {
        error = "supervisor returned invalid room list: " + (parse_error.empty() ? "expected array" : parse_error);
        return false;
    }
    if (root.as_array().size() > kMaxRoomListEntries) {
        error = "supervisor returned too many rooms";
        return false;
    }
    for (const auto& item : root.as_array()) {
        SupervisorRoom room;
        if (parse_room_json(item, room)) rooms.push_back(std::move(room));
    }
    return true;
}

bool supervisor_prepare_room(const std::string& supervisor_url,
                             const std::string& room_id,
                             bool allow_spawn,
                             std::string& host_out,
                             uint16_t& port_out,
                             std::string& error,
                             const std::string& bearer_token) {
    if (!crumblt::supervisor_client::room_id_is_valid(room_id)) {
        error = "invalid room id";
        return false;
    }
    const std::string base = http_base(supervisor_url);
    std::string host;
    uint16_t sup_port = 0;
    if (!crumblt::http::parse_base_url(base, host, sup_port, error)) return false;
    host_out = host;
    port_out = 0;

    std::vector<SupervisorRoom> rooms;
    if (!fetch_rooms_once(base, rooms, error, bearer_token)) return false;
    const SupervisorRoom* found = nullptr;
    for (const auto& room : rooms) {
        if (room.id == room_id) { found = &room; break; }
    }
    if (!found) {
        error = "room not found: " + room_id;
        return false;
    }
    if (found->active && found->port != 0) {
        port_out = found->port;
        return true;
    }
    if (found->quarantined) {
        error = "room is quarantined";
        return false;
    }
    if (!allow_spawn) {
        error = "room is not active";
        return false;
    }
    crumblt::http::Options opts;
    opts.timeout_ms = 10000;
    std::map<std::string, std::string> spawn_hdrs{{"Content-Type", "application/json"}};
    if (!bearer_token.empty()) spawn_hdrs["Authorization"] = "Bearer " + bearer_token;
    auto resp = crumblt::http::request("POST",
        crumblt::http::join_url(base, "/rooms/" + crumblt::http::url_encode_component(room_id) + "/spawn"),
        "{}", spawn_hdrs, opts);
    if (!resp.ok()) {
        // Concurrent spawn by another client may report 409; re-check listing
        // (with a brief wait: a just-spawned room's status flips briefly after
        // the supervisor records it). Non-inspect tokens only ever see the
        // redacted public view (no port/active), so a 409 may be the only
        // signal that the room is running -- and the tunnel join does not
        // need the loopback port, so proceed rather than fail the join.
        for (int attempt = 0; attempt < 3; ++attempt) {
            std::vector<SupervisorRoom> again;
            std::string ignored;
            if (fetch_rooms_once(base, again, ignored, bearer_token)) {
                for (const auto& room : again) {
                    if (room.id == room_id && room.active && room.port != 0) {
                        port_out = room.port;
                        return true;
                    }
                }
            }
            if (resp.status == 409) {
                // Port 0 signals "running via tunnel, port redacted".
                port_out = 0;
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
        error = response_error(resp);
        return false;
    }
    Value root;
    std::string parse_error;
    if (!Value::parse(resp.body, root, parse_error) || !root.is_object()) {
        error = "spawn returned invalid JSON: " + parse_error;
        return false;
    }
    SupervisorRoom spawned;
    if (!parse_room_json(root, spawned) || spawned.port == 0) {
        error = "spawn did not report a room port";
        return false;
    }
    port_out = spawned.port;
    return true;
}

bool upload_room_file(const std::string& supervisor_url,
                      const std::string& file_path,
                      const std::string& uploader,
                      std::string& room_id_out,
                      std::string& error,
                      const std::function<void(uint64_t, uint64_t)>& progress,
                      const std::string& bearer_token) {
    room_id_out.clear();
    std::error_code ec;
    fs::path path(file_path);
    if (file_path.empty() || !fs::is_regular_file(path, ec)) {
        error = "file not found: " + file_path;
        return false;
    }
    std::string filename = path.filename().generic_string();
    if (filename.empty() || filename.size() > 128) {
        error = "unsafe room filename";
        return false;
    }
    for (unsigned char c : filename) {
        if (c == '/' || c == '\\' || c == ':' || c < 0x20 || c == 0x7f) {
            error = "unsafe room filename";
            return false;
        }
    }
    const std::string clean_uploader = uploader.empty()
        ? std::string("anonymous")
        : crumblt::io::bounded_ui_text(uploader, kMaxUploaderBytes);
    crumblt::http::Options opts;
    opts.timeout_ms = 120000;
    std::map<std::string, std::string> headers;
    headers["Content-Type"] = "application/json";
    headers["X-Room-Filename"] = filename;
    headers["X-Uploader"] = clean_uploader.empty() ? std::string("anonymous") : clean_uploader;
    if (!bearer_token.empty()) headers["Authorization"] = "Bearer " + bearer_token;
    auto resp = crumblt::http::upload_file(
        crumblt::http::join_url(http_base(supervisor_url), "/rooms/upload"),
        path, headers, progress, opts);
    if (!resp.ok()) {
        error = response_error(resp);
        return false;
    }
    Value root;
    std::string parse_error;
    if (!Value::parse(resp.body, root, parse_error) || !root.is_object()) {
        error = "upload returned invalid JSON: " + parse_error;
        return false;
    }
    room_id_out = root["room_id"].as_string();
    if (room_id_out.empty()) room_id_out = root["id"].as_string();
    if (!crumblt::supervisor_client::room_id_is_valid(room_id_out)) {
        room_id_out.clear();
        error = "upload response is missing a valid room id";
        return false;
    }
    return true;
}


bool crumblt::supervisor_client::validate_bearer_token(const std::string& supervisor_url, const std::string& token, crumblt::supervisor_client::BearerLogin& out) {
    out = crumblt::supervisor_client::BearerLogin{};
    const std::string tok = crumblt::io::trim_copy(token);
    if (tok.empty()) { out.error = "enter a bearer token"; return false; }
    crumblt::http::Options opts;
    opts.timeout_ms = 10000;
    std::map<std::string, std::string> hdrs;
    hdrs["Authorization"] = "Bearer " + tok;
    auto resp = crumblt::http::request("GET",
        crumblt::http::join_url(http_base(supervisor_url), "/api/v1/auth/me"), {}, hdrs, opts);
    out.status = resp.status;
    if (!resp.ok()) {
        out.error = (resp.status == 401 || resp.status == 403)
            ? "invalid" : response_error(resp);
        return false;
    }
    Value root; std::string parse_error;
    if (!Value::parse(resp.body, root, parse_error) || !root.is_object()) {
        out.error = "login returned invalid JSON";
        return false;
    }
    out.user_id = root["user_id"].as_string();
    if (out.user_id.empty()) out.user_id = root["username"].as_string();
    out.tier = root["tier"].as_string();
    if (const Value* roles = root.find("roles")) {
        for (const auto& r : roles->as_array()) out.scopes.push_back(r.as_string());
    }
    if (out.tier.empty()) {
        bool admin = false, inspect = false;
        for (const auto& s : out.scopes) {
            if (s == "room:admin") admin = true;
            if (s == "room:inspect") inspect = true;
        }
        out.tier = admin ? "owner" : (inspect ? "tester" : "user");
    }
    out.ok = true;
    return true;
}

bool crumblt::supervisor_client::acquire_device_login(const std::string& supervisor_url, const std::string& existing_device_token, BearerLogin& out) {
    out = BearerLogin{};
    const std::string existing = crumblt::io::trim_copy(existing_device_token);
    crumblt::http::Options opts;
    opts.timeout_ms = 10000;
    std::map<std::string, std::string> hdrs{{"Content-Type", "application/json"}};
    if (!existing.empty() && token_is_valid(existing)) hdrs["Authorization"] = "Bearer " + existing;
    auto resp = crumblt::http::request("POST",
        crumblt::http::join_url(http_base(supervisor_url), "/api/v1/auth/device"), "{}", hdrs, opts);
    out.status = resp.status;
    if (!resp.ok()) {
        out.error = resp.error.empty() ? "could not get a guest token (HTTP " + std::to_string(resp.status) + ")" : resp.error;
        return false;
    }
    Value root; std::string parse_error;
    if (!Value::parse(resp.body, root, parse_error) || !root.is_object()) { out.error = "device login returned invalid JSON"; return false; }
    const std::string tok = root["access_token"].as_string();
    if (tok.empty()) { out.error = "device login returned no token"; return false; }
    // Validate exactly like a pasted token (fills user_id/tier/scopes).
    BearerLogin validated;
    if (!validate_bearer_token(supervisor_url, tok, validated)) {
        out.error = validated.error.empty() ? "invalid" : validated.error;
        return false;
    }
    out = validated;
    out.token = tok;
    out.ok = true;
    return true;
}

namespace {
// Shared tail of password + remembered login: given a verified Supabase
// session, mint a supervisor token for its derived sb- id through the
// verified account bridge (fail closed: never downgrade to a guest device
// token), ensure the membership row, and save the (possibly refreshed)
// session back. Raw token never leaves here.
bool mint_for_session(const std::string& supervisor_url,
                      const crumblt::supabase::Config& cfg,
                      const crumblt::supabase::Session& session,
                      const std::string& session_path,
                      crumblt::supervisor_client::BearerLogin& out) {
    const std::string sup_uid = crumblt::supabase::supervisor_user_id_for(session.user_id);
    crumblt::supervisor_client::BearerLogin device;
    bool verified = false;
    std::string bridge_error;
    {
        crumblt::http::Options opts; opts.timeout_ms = 10000;
        const std::map<std::string, std::string> hdrs{{"Content-Type", "application/json"}};
        Value body = Value::make_object();
        body["access_token"] = Value::make_string(session.access_token);
        auto resp = crumblt::http::request("POST",
            crumblt::http::join_url(http_base(supervisor_url), "/api/v1/auth/account"), body.dump(), hdrs, opts);
        if (!resp.ok()) {
            bridge_error = "HTTP " + std::to_string(resp.status) + (resp.error.empty() ? std::string{} : " " + resp.error);
        // Punished account (403 from the verified bridge): do NOT
        // fall back to a device token - that would mint a fresh
        // user-tier token for a banned/suspended account and punch
        // straight through the supervisor enforcement.
        if (resp.status == 403 && !resp.body.empty()) {
            Value rb; std::string rpe;
            if (Value::parse(resp.body, rb, rpe) && rb.is_object()
                && (rb["error"].as_string() == "account_banned" || rb["error"].as_string() == "account_suspended")) {
                bridge_error = "PUNISHED|" + punishment_message(rb["kind"].as_string(), rb["expires_at"].as_string(), rb["reason"].as_string());
            }
        }

        } else {
            Value root; std::string pe;
            if (Value::parse(resp.body, root, pe) && root.is_object() && !root["access_token"].as_string().empty()) {
                const std::string tok = root["access_token"].as_string();
                crumblt::supervisor_client::BearerLogin validated;
                if (crumblt::supervisor_client::validate_bearer_token(supervisor_url, tok, validated)) {
                    device = validated; device.token = tok; device.ok = true; verified = true;
                } else {
                    bridge_error = validated.error.empty() ? "minted token failed validation" : validated.error;
                }
            } else {
                bridge_error = "bridge response missing access_token";
            }
        }
    }
    if (!verified) {
        crumblt::log::warn(0, -1, -1, "AccountLogin",
            "Verified account bridge unavailable - refusing guest fallback: " + bridge_error);
        if (bridge_error.rfind("PUNISHED|", 0) == 0) {
            out.error = bridge_error.substr(9);
            return false;
        }
        out.error = "verified account login is unavailable on this supervisor (" + bridge_error + ")";
        return false;
    }
    std::string muid; std::string merr;
    if (!crumblt::supabase::ensure_membership(cfg, session, device.token, muid, merr)) {
        out.error = merr.empty() ? "could not link this account to a supervisor identity" : merr;
        return false;
    }
    if (!crumblt::crypto::constant_time_equal(muid, sup_uid) ||
        !crumblt::crypto::constant_time_equal(device.user_id, sup_uid)) {
        out.error = "supervisor token identity does not match this account";
        return false;
    }
    if (!session_path.empty()) {
        std::string serr;
        crumblt::supabase::save_session(session, session_path, serr);
    }
    out = device;
    out.user_id = sup_uid;
    {
        crumblt::supabase::Profile profile; std::string perr;
        if (crumblt::supabase::fetch_profile(cfg, session, profile, perr)) {
            out.display_name = profile.display_name;
            out.username = profile.username;
        }
    }
    out.ok = true;
    return true;
}
} // namespace

bool crumblt::supervisor_client::acquire_remembered_login(const std::string& supervisor_url,
                                                          const std::string& supabase_url,
                                                          const std::string& supabase_anon_key,
                                                          const std::string& session_path,
                                                          BearerLogin& out) {
    out = BearerLogin{};
    crumblt::supabase::Config cfg{supabase_url, supabase_anon_key};
    crumblt::supabase::Session session;
    if (!crumblt::supabase::load_session(session, session_path)) return false;
    if (!crumblt::supabase::session_fresh(session, crumblt::io::unix_now_seconds())) {
        crumblt::supabase::Session refreshed; std::string rerr;
        if (!crumblt::supabase::refresh_session(cfg, session, refreshed, rerr)) {
            crumblt::supabase::clear_session(session_path);
            return false;
        }
        session = refreshed;
    }
    return mint_for_session(supervisor_url, cfg, session, session_path, out);
}

bool crumblt::supervisor_client::acquire_account_login(const std::string& supervisor_url,
                                                      const std::string& supabase_url,
                                                      const std::string& supabase_anon_key,
                                                      const std::string& email,
                                                      const std::string& password,
                                                      const std::string& session_path,
                                                      BearerLogin& out) {
    out = BearerLogin{};
    crumblt::supabase::Config cfg{supabase_url, supabase_anon_key};
    crumblt::supabase::LoginResult login;
    if (!crumblt::supabase::sign_in(cfg, email, password, login)) {
        out.error = login.error.empty() ? "invalid email or password" : login.error;
        return false;
    }
    const std::string sup_uid = crumblt::supabase::supervisor_user_id_for(login.session.user_id);
    BearerLogin device;
    // Verified account bridge only (owner-tier for allowlisted accounts on
    // supervisors that configure it). Older supervisors without the bridge
    // fail closed instead of silently downgrading to a guest device token.
    bool verified = false;
    std::string bridge_error;
    {
        crumblt::http::Options opts; opts.timeout_ms = 10000;
        const std::map<std::string, std::string> hdrs{{"Content-Type", "application/json"}};
        Value body = Value::make_object();
        body["access_token"] = Value::make_string(login.session.access_token);
        auto resp = crumblt::http::request("POST",
            crumblt::http::join_url(http_base(supervisor_url), "/api/v1/auth/account"), body.dump(), hdrs, opts);
        if (!resp.ok()) {
            bridge_error = "HTTP " + std::to_string(resp.status) + (resp.error.empty() ? std::string{} : " " + resp.error);
        // Punished account (403 from the verified bridge): do NOT
        // fall back to a device token - that would mint a fresh
        // user-tier token for a banned/suspended account and punch
        // straight through the supervisor enforcement.
        if (resp.status == 403 && !resp.body.empty()) {
            Value rb; std::string rpe;
            if (Value::parse(resp.body, rb, rpe) && rb.is_object()
                && (rb["error"].as_string() == "account_banned" || rb["error"].as_string() == "account_suspended")) {
                bridge_error = "PUNISHED|" + punishment_message(rb["kind"].as_string(), rb["expires_at"].as_string(), rb["reason"].as_string());
            }
        }

        } else {
            Value root; std::string pe;
            if (Value::parse(resp.body, root, pe) && root.is_object() && !root["access_token"].as_string().empty()) {
                const std::string tok = root["access_token"].as_string();
                BearerLogin validated;
                if (validate_bearer_token(supervisor_url, tok, validated)) {
                    device = validated; device.token = tok; device.ok = true; verified = true;
                } else {
                    bridge_error = validated.error.empty() ? "minted token failed validation" : validated.error;
                }
            } else {
                bridge_error = "bridge response missing access_token";
            }
        }
    }
    if (!verified) {
        crumblt::log::warn(0, -1, -1, "AccountLogin",
            "Verified account bridge unavailable - refusing guest fallback: " + bridge_error);
        if (bridge_error.rfind("PUNISHED|", 0) == 0) {
            out.error = bridge_error.substr(9);
            return false;
        }
        out.error = "verified account login is unavailable on this supervisor (" + bridge_error + ")";
        return false;
    }
    std::string muid;
    std::string merr;
    if (!crumblt::supabase::ensure_membership(cfg, login.session, device.token, muid, merr)) {
        out.error = merr.empty() ? "could not link this account to a supervisor identity" : merr;
        return false;
    }
    if (!crumblt::crypto::constant_time_equal(muid, sup_uid) ||
        !crumblt::crypto::constant_time_equal(device.user_id, sup_uid)) {
        out.error = "supervisor token identity does not match this account";
        return false;
    }
    if (!session_path.empty()) {
        std::string serr;
        crumblt::supabase::save_session(login.session, session_path, serr);
    }
    out = device;
    out.user_id = sup_uid;
    out.display_name = login.profile.display_name;
    out.username = login.profile.username;
    if (out.display_name.empty() && out.username.empty()) {
        crumblt::supabase::Profile profile; std::string perr;
        if (crumblt::supabase::fetch_profile(cfg, login.session, profile, perr)) {
            out.display_name = profile.display_name;
            out.username = profile.username;
        }
    }
    out.ok = true;
    return true;
}

bool crumblt::supervisor_client::supervisor_room_action(const std::string& supervisor_url, const std::string& room_id,
                            const std::string& action, const std::string& bearer_token, std::string& error) {
    if (!crumblt::supervisor_client::room_id_is_valid(room_id)) { error = "invalid room id"; return false; }
    if (action != "stop" && action != "delete" && action != "spawn") { error = "invalid room action"; return false; }
    crumblt::http::Options opts;
    opts.timeout_ms = 15000;
    std::map<std::string, std::string> hdrs{{"Content-Type", "application/json"}};
    if (!bearer_token.empty()) hdrs["Authorization"] = "Bearer " + bearer_token;
    auto resp = crumblt::http::request("POST",
        crumblt::http::join_url(http_base(supervisor_url),
            "/rooms/" + crumblt::http::url_encode_component(room_id) + "/" + action),
        "{}", hdrs, opts);
    if (!resp.ok()) { error = response_error(resp); return false; }
    return true;
}

bool crumblt::supervisor_client::fetch_play_receipt(
        const std::string& supervisor_url, const std::string& room_id,
        const std::string& bearer_token,
        int64_t& issued_at_out, std::string& receipt_out, std::string& error) {
    issued_at_out = 0;
    receipt_out.clear();
    if (!crumblt::supervisor_client::room_id_is_valid(room_id)) { error = "invalid room id"; return false; }
    if (bearer_token.empty()) { error = "missing bearer token"; return false; }
    crumblt::http::Options opts;
    opts.timeout_ms = 8000;
    std::map<std::string, std::string> hdrs{{"Authorization", "Bearer " + bearer_token}};
    auto resp = crumblt::http::request("GET",
        crumblt::http::join_url(http_base(supervisor_url),
            "/rooms/" + crumblt::http::url_encode_component(room_id) + "/play-receipt"),
        {}, hdrs, opts);
    if (!resp.ok()) { error = response_error(resp); return false; }
    Value root;
    std::string parse_error;
    if (!Value::parse(resp.body, root, parse_error) || !root.is_object()) {
        error = "supervisor returned invalid play receipt";
        return false;
    }
    const int64_t issued = root["issued_at"].as_int64(0);
    const std::string receipt = root["receipt"].as_string();
    if (issued <= 0 || receipt.size() != 64) {
        error = "supervisor returned invalid play receipt";
        return false;
    }
    issued_at_out = issued;
    receipt_out = receipt;
    return true;
}

std::string load_or_create_token(const std::string& explicit_token,
                                 const std::string& token_file_override,
                                 std::string& token_path_out) {
    const std::string token_path = token_file_override.empty()
        ? default_token_path() : token_file_override;
    if (token_path.empty()) return std::string(); // no safe default location
    token_path_out = token_path;
    if (!explicit_token.empty()) {
        // An explicitly supplied malformed token is rejected instead of being
        // silently replaced by a different local token file identity.
        return crumblt::supervisor_client::token_is_valid(explicit_token) ? explicit_token : std::string();
    }

    std::string existing;
    std::string ignored;
    if (crumblt::io::read_file(token_path, existing, &ignored, kMaxTokenFileBytes)) {
        existing = crumblt::io::trim_copy(existing);
        if (crumblt::supervisor_client::token_is_valid(existing)) return existing;
    }
    const std::string generated = crumblt::identity::generate_token();
    if (!crumblt::supervisor_client::token_is_valid(generated)) return {};
    const fs::path p(token_path);
    if (p.has_parent_path()) {
        (void)crumblt::io::ensure_directory(p.parent_path(), &ignored);
    }
    const bool wrote = crumblt::io::write_file_owner_only(p, generated + "\n", &ignored);
    if (!wrote) return std::string();
    return generated;
}

bool launch_studio_process(const std::string& client_exe_dir, std::string& error) {
    if (client_exe_dir.empty()) {
        error = "client executable directory is unknown";
        return false;
    }
    std::vector<fs::path> candidates;
    const fs::path base(client_exe_dir);
#ifdef _WIN32
    const std::string studio_name = "crumblt-studio.exe";
#else
    const std::string studio_name = "crumblt-studio";
#endif
    // Only look next to the client or in the sibling Studio build directory.
    // Never search the current working directory or honor env overrides, which
    // could launch an unrelated executable dropped into a shared directory.
    candidates.push_back(base / studio_name);
    candidates.push_back(base / ".." / "studio" / studio_name);

    // Launcher layout: <root>/client/<version>/crumblt-client.exe with
    // <root>/studio/<version>/crumblt-studio.exe. Prefer the Studio build
    // matching the client's version, then fall back to the newest Studio
    // installed under the same Crumblt root.
    auto is_version_dir = [](const std::string& name) {
        if (name.empty() || name.front() == '.' || name.back() == '.') return false;
        bool prev_dot = false;
        for (char c : name) {
            if (c == '.') {
                if (prev_dot) return false;
                prev_dot = true;
                continue;
            }
            if (c < '0' || c > '9') return false;
            prev_dot = false;
        }
        return true;
    };
    auto version_parts = [](const std::string& s) {
        std::vector<long long> out;
        long long cur = 0;
        bool have = false;
        for (char c : s) {
            if (c == '.') { out.push_back(have ? cur : 0); cur = 0; have = false; continue; }
            if (cur > 9999999999LL) { have = true; continue; }
            cur = cur * 10 + (c - '0'); have = true;
        }
        out.push_back(have ? cur : 0);
        return out;
    };
    const std::string client_version = base.filename().string();
    if (is_version_dir(client_version)) {
        const fs::path root = base.parent_path().parent_path();
        const fs::path studio_root = root / "studio";
        candidates.push_back(studio_root / client_version / studio_name);
        std::error_code dir_ec;
        if (fs::is_directory(studio_root, dir_ec) && !dir_ec) {
            std::string best_version;
            for (const auto& entry : fs::directory_iterator(studio_root, dir_ec)) {
                if (dir_ec) break;
                if (!entry.is_directory(dir_ec) || dir_ec) continue;
                const std::string name = entry.path().filename().string();
                if (!is_version_dir(name)) continue;
                std::error_code exe_ec;
                if (!fs::is_regular_file(entry.path() / studio_name, exe_ec) || exe_ec) continue;
                if (best_version.empty()) { best_version = name; continue; }
                const auto a = version_parts(name), b = version_parts(best_version);
                const size_t n = std::max(a.size(), b.size());
                for (size_t i = 0; i < n; ++i) {
                    const long long av = i < a.size() ? a[i] : 0;
                    const long long bv = i < b.size() ? b[i] : 0;
                    if (av != bv) {
                        if (av > bv) best_version = name;
                        break;
                    }
                }
            }
            if (!best_version.empty()) candidates.push_back(studio_root / best_version / studio_name);
        }
    }

    std::error_code ec;
    fs::path studio_path;
    for (const auto& candidate : candidates) {
        ec.clear();
        if (!fs::is_regular_file(candidate, ec) || ec) continue;
        fs::path canonical = fs::weakly_canonical(candidate, ec);
        if (ec) {
            ec.clear();
            canonical = fs::absolute(candidate, ec);
        }
        if (!canonical.empty() && fs::is_regular_file(canonical, ec) && !ec) {
            studio_path = std::move(canonical);
            break;
        }
    }
    if (studio_path.empty()) {
        error = "crumblt-studio executable was not found next to the client or in the Studio install folder";
        return false;
    }
    std::string studio_str = studio_path.generic_string();
    const char* args[2] = { studio_str.c_str(), nullptr };
    SDL_PropertiesID props = SDL_CreateProperties();
    if (props == 0) {
        error = std::string("SDL_CreateProperties failed: ") + SDL_GetError();
        return false;
    }
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, const_cast<char**>(args));
    SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true);
    SDL_Process* proc = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);
    if (!proc) {
        error = std::string("could not launch Studio: ") + SDL_GetError();
        return false;
    }
    SDL_DestroyProcess(proc);
    return true;
}
