#include "supervisor_app.hpp"
#include "crumblt/core/sha256.hpp"
#include "crumblt/core/http_client.hpp"
#include "crumblt/core/supabase_client.hpp"
#include "crumblt/core/identity.hpp"
#include "crumblt/core/room_schema.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <sstream>
#include <thread>
#include <vector>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif
#include <atomic>
namespace {
std::atomic<bool> g_stop{false};
int64_t sup_now_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
std::string sup_json_error(const std::string& message) { Value root = Value::make_object(); root["error"] = Value::make_string(message); return root.dump(); }
bool sup_owner_allowlisted(const crumblt::sup_main::Config& cfg, const std::string& sup_uid, const std::string& profile_id) {
    for (const auto& entry : cfg.owner_allowlist) {
        if (entry == sup_uid || entry == profile_id) return true;
    }
    return false;
}
std::string sup_random_hex(size_t bytes) { if(bytes==0) return {}; std::vector<unsigned char> raw(bytes); if(!crumblt::crypto::secure_random_bytes(raw.data(), raw.size())) return {}; static const char digits[] = "0123456789abcdef"; std::string out; out.reserve(bytes*2); for(unsigned char byte: raw){ out.push_back(digits[byte>>4]); out.push_back(digits[byte & 0x0F]); } return out; }
bool sup_stdout_is_tty() {
#ifdef _WIN32
    return _isatty(_fileno(stdout)) != 0;
#else
    return isatty(STDOUT_FILENO) != 0;
#endif
}
bool sup_admin_secret_matches(const std::string& provided, const std::string& expected) {
    if (provided.empty() || expected.empty()) return false;
    return crumblt::crypto::constant_time_equal(
        crumblt::crypto::sha256_hex(provided),
        crumblt::crypto::sha256_hex(expected));
}
}
namespace crumblt::supervisor_app {
Supervisor::Supervisor(crumblt::sup_main::Config config) : cfg_(std::move(config)), exe_dir_(crumblt::sup_main::current_executable_dir(g_exe_argv0)), server_(cfg_.max_upload_bytes, 1024u * 1024u) {
    for (const auto& origin : cfg_.cors_origins) server_.add_cors_origin(origin);
}
void Supervisor::set_argv0(const char* argv0) { g_exe_argv0 = argv0; }
void Supervisor::request_stop() { g_stop = true; }
bool Supervisor::stop_requested() { return g_stop.load(); }
    bool Supervisor::initialize(std::string& error) {
        if (!crumblt::sup_main::is_valid_room_id("room_test")) {
            error = "internal id validation failure";
            return false;
        }
        std::error_code ec;
        rooms_dir_ = fs::absolute(cfg_.rooms_dir, ec);
        if (ec) rooms_dir_ = cfg_.rooms_dir;
        quarantine_dir_ = rooms_dir_.parent_path() / "quarantine";
        registry_path_ = rooms_dir_ / "registry.json";
        tokens_path_ = rooms_dir_ / "tokens.json";
        log_path_ = rooms_dir_ / "supervisor.log";
        if (!crumblt::io::ensure_directory(rooms_dir_, &error)) return false;
        if (!crumblt::io::ensure_directory(quarantine_dir_, &error)) return false;
        {
            std::error_code ec2;
            fs::remove_all(rooms_dir_ / ".uploads", ec2);
        }
        audit_sink_->file.open(log_path_, std::ios::app);
        if (cfg_.auth_enabled) { if (!init_tokens(error)) return false; }
        server_bin_ = crumblt::sup_main::discover_server_binary(cfg_, exe_dir_);
        crumblt::sup::HttpServer::Handler handler = [this](const HttpRequest& req) {
            return handle_request(req);
        };
        server_.set_tunnel_handler(
            [this](const HttpRequest& req, uintptr_t socket_handle,
                   const std::string& initial_bytes, HttpResponse& error_response) {
                return handle_tunnel(req, socket_handle, initial_bytes, error_response);
            });
        if (!server_.start(cfg_.bind_host, cfg_.port, error)) return false;
        if (!load_registry(error)) return false;
        audit("supervisor_start", "", "", "", "port=" + std::to_string(server_.bound_port()) +
              " rooms_dir=" + rooms_dir_.generic_string() +
              " server_bin=" + server_bin_.generic_string() +
              " idle_timeout=" + std::to_string(cfg_.idle_timeout_seconds) + "s");
        return true;
    }

    void Supervisor::run() {
        auto last_registry_save = sup_now_ms();
        auto last_tokens_save = last_registry_save;
        while (!g_stop.load()) {
            HttpServer::Handler handler = [this](const HttpRequest& req) {
                return handle_request(req);
            };
            server_.poll(50, handler);
            poll_children();
            enforce_idle();
            {
                static int64_t last_punish_sweep = 0;
                const int64_t now_ms = sup_now_ms();
                if (now_ms - last_punish_sweep >= 30000) { last_punish_sweep = now_ms; enforce_punishments(); }
            }
            const int64_t now = sup_now_ms();
            if (registry_dirty_ && now - last_registry_save >= 1000) {
                persist_registry();
                last_registry_save = now;
            }
            // Coalesce token-store rewrites off the request path: minting
            // only marks the store dirty; the file is written at most twice a
            // second and once on shutdown.
            if (tokens_dirty_.load() && now - last_tokens_save >= 500) {
                persist_tokens();
                last_tokens_save = now;
            }
        }
        shutdown();
    }

    void Supervisor::audit(const std::string& event, const std::string& room_id,
               const std::string& uploader, const std::string& ip,
               const std::string& detail) {
        const std::string line = crumblt::sup_tunnel::make_audit_line(event, room_id, uploader, ip, detail);
        audit_sink_->write(line);
        std::cout << "[Supervisor] " << line << "\n" << std::flush;
    }

    fs::path Supervisor::room_dir(const std::string& id) const {
        return rooms_dir_ / id;
    }

    bool Supervisor::path_is_inside_rooms(const fs::path& candidate) const {
        std::error_code ec;
        const fs::path base = fs::weakly_canonical(rooms_dir_, ec);
        const fs::path target = fs::weakly_canonical(candidate, ec);
        if (ec) return false;
        const std::string base_s = base.generic_string();
        const std::string target_s = target.generic_string();
        if (target_s == base_s) return true;
        if (target_s.size() > base_s.size() &&
            target_s.compare(0, base_s.size(), base_s) == 0 &&
            (base_s.back() == '/' || target_s[base_s.size()] == '/')) {
            return true;
        }
        return false;
    }

    Value Supervisor::room_to_json(const crumblt::sup_main::RoomRecord& room) const {
        Value obj = Value::make_object();
        obj["id"] = Value::make_string(room.id);
        obj["name"] = Value::make_string(room.name);
        obj["active"] = Value::make_bool(room.child.running && !room.faulted);
        obj["players"] = Value::make_unsigned(room.players);
        obj["port"] = Value::make_unsigned(room.port);
        obj["uploaded_by"] = Value::make_string(room.uploaded_by);
        obj["last_active"] = Value::make_string(room.last_active);
        obj["status"] = Value::make_string(room.faulted ? "faulted" : room.status);
        obj["faulted"] = Value::make_bool(room.faulted);
        obj["quarantined"] = Value::make_bool(room.quarantined);
        obj["max_occupants"] = Value::make_unsigned(room.max_occupants);
        obj["last_player_left_at"] = Value::make_integer(room.last_player_left_at);
        obj["active_tunnels"] = Value::make_unsigned(static_cast<uint64_t>(room.active_tunnels->load()));
        obj["connected_tunnels"] = Value::make_unsigned(room.server_tunnels);
        if (!room.uploaded_at.empty()) obj["uploaded_at"] = Value::make_string(room.uploaded_at);
        if (room.child.running) obj["pid"] = Value::make_integer(room.child.pid);
        return obj;
    }

    std::string Supervisor::publish_receipt_for(const crumblt::sup_main::RoomRecord& room) const {
        if (cfg_.publish_receipt_secret.empty()) return {};
        if (room.uploaded_by.rfind("sb-", 0) != 0) return {};
        return crumblt::crypto::hmac_sha256_hex(
            cfg_.publish_receipt_secret,
            "crumblt-publish-v1\n" + room.id + "\n" + room.uploaded_by);
    }

    std::string Supervisor::play_receipt_for(const std::string& room_id,
                                             const std::string& supervisor_user_id,
                                             int64_t issued_at) const {
        if (cfg_.publish_receipt_secret.empty()) return {};
        if (room_id.empty() || room_id.size() > 64) return {};
        if (supervisor_user_id.rfind("sb-", 0) != 0) return {};
        return crumblt::crypto::hmac_sha256_hex(
            cfg_.publish_receipt_secret,
            "crumblt-play-v1\n" + room_id + "\n" + supervisor_user_id + "\n" +
                std::to_string(issued_at));
    }

    void Supervisor::mark_dirty() { registry_dirty_ = true; }

    bool Supervisor::persist_registry() {
        Value root = Value::make_object();
        root["version"] = Value::make_integer(1);
        Value arr = Value::make_array();
        for (const auto& [id, room] : rooms_) {
            Value obj = room_to_json(room);
            obj["uploaded_at"] = Value::make_string(room.uploaded_at);
            obj["uploaded_ip"] = Value::make_string(room.uploaded_ip);
            obj["crash_count"] = Value::make_integer(room.crash_count);
            obj["quarantine_dir"] = Value::make_string(room.quarantine_dir);
            obj["players"] = Value::make_unsigned(room.players);
            obj["max_occupants"] = Value::make_unsigned(room.max_occupants);
            obj["last_player_left_at"] = Value::make_integer(room.last_player_left_at);
            obj.as_object().erase("pid");
            arr.push_back(std::move(obj));
        }
        root["rooms"] = std::move(arr);
        std::string error;
        if (!crumblt::io::atomic_write_file(registry_path_, root.dump(2), &error)) {
            std::cerr << "[Supervisor] Failed to persist registry: " << error << "\n";
            return false;
        }
        registry_dirty_ = false;
        return true;
    }

    void Supervisor::apply_record_from_json(const Value& obj) {
        crumblt::sup_main::RoomRecord room;
        room.id = obj["id"].as_string();
        if (!crumblt::sup_main::is_valid_room_id(room.id)) return;
        room.name = crumblt::io::sanitize_display_name(obj["name"].as_string(), "Untitled Room");
        room.uploaded_by = crumblt::io::sanitize_display_name(obj["uploaded_by"].as_string(), "anonymous");
        room.uploaded_ip = crumblt::io::sanitize_display_name(obj["uploaded_ip"].as_string(), "");
        room.uploaded_at = obj["uploaded_at"].as_string();
        if (room.uploaded_at.size() > 64) room.uploaded_at.resize(64);
        room.last_active = obj["last_active"].as_string();
        if (room.last_active.size() > 64) room.last_active.resize(64);
        room.status = obj["status"].as_string();
        if (room.status.empty() || room.status.size() > 32) room.status = "uploaded";
        if (room.status == "starting" || room.status == "running" ||
            room.status == "idle" || room.status == "stopping") {
            room.status = "inactive";
        }
        if (room.status != "uploaded" && room.status != "inactive" &&
            room.status != "faulted" && room.status != "quarantined") {
            room.status = "inactive";
        }
        room.faulted = obj["faulted"].as_bool(false) || room.status == "faulted";
        room.quarantined = obj["quarantined"].as_bool(false);
        const uint64_t players = obj["players"].as_uint64(0);
        const uint64_t max_occ = obj["max_occupants"].as_uint64(64);
        room.max_occupants = static_cast<uint32_t>(std::clamp<uint64_t>(max_occ == 0 ? 64 : max_occ, 1, 100000));
        room.players = static_cast<uint32_t>(std::min<uint64_t>(players, room.max_occupants));
        room.port = 0;
        const int64_t left_at = obj["last_player_left_at"].as_int64(0);
        room.last_player_left_at = std::max<int64_t>(0, left_at);
        const int64_t crash_count = obj["crash_count"].as_int64(0);
        room.crash_count = static_cast<int>(std::clamp<int64_t>(crash_count, 0, 1000));
        room.quarantine_dir = obj["quarantine_dir"].as_string();
        if (room.quarantine_dir.size() > 1024) room.quarantine_dir.resize(1024);
        rooms_[room.id] = std::move(room);
    }

    void Supervisor::refresh_record_from_room_json(crumblt::sup_main::RoomRecord& room) {
        std::string text;
        if (!crumblt::io::read_file(room_dir(room.id) / "room.json", text)) return;
        Value root;
        std::string parse_error;
        if (!Value::parse(text, root, parse_error) || !root.is_object()) return;
        if (room.name.empty() || room.name == "Untitled Room") {
            const std::string name = root["room_name"].as_string();
            if (!name.empty()) room.name = crumblt::io::sanitize_display_name(name, "Untitled Room");
        }
        bool got_occupants = false;
        if (const Value* rs = root.find("room_settings")) {
            if (rs->is_object()) {
                if (const Value* occ = rs->find("max_occupants")) {
                    const uint64_t max_occ = occ->as_uint64(0);
                    if (max_occ > 0) {
                        room.max_occupants = static_cast<uint32_t>(
                            std::clamp<uint64_t>(max_occ, 1, 100000));
                        got_occupants = true;
                    }
                }
            }
        }
        if (!got_occupants) {
            if (const Value* entities = root.find("entities")) {
                for (const auto& entity : entities->as_array()) {
                    const Value* space = entity.find("space");
                    if (space && space->is_object()) {
                        const uint64_t max_occ = (*space)["max_occupants"].as_uint64(64);
                        if (max_occ > 0) {
                            room.max_occupants = static_cast<uint32_t>(
                                std::clamp<uint64_t>(max_occ, 1, 100000));
                        }
                        break;
                    }
                }
            }
        }
    }

    bool Supervisor::load_registry(std::string& error) {
        (void)error;
        std::string text;
        if (crumblt::io::read_file(registry_path_, text)) {
            Value root;
            std::string parse_error;
            if (Value::parse(text, root, parse_error) && root.is_object()) {
                if (const Value* arr = root.find("rooms")) {
                    for (const auto& obj : arr->as_array()) {
                        Supervisor::apply_record_from_json(obj);
                    }
                }
            }
        }
        // Discover any room directories that are missing from the registry and
        // drop registry entries whose directory disappeared.
        std::error_code ec;
        for (auto it = rooms_.begin(); it != rooms_.end();) {
            const bool dir_exists = fs::is_directory(room_dir(it->first), ec);
            if (!dir_exists && !it->second.quarantined) {
                it = rooms_.erase(it);
            } else {
                if (dir_exists) refresh_record_from_room_json(it->second);
                ++it;
            }
        }
        if (fs::is_directory(rooms_dir_, ec)) {
            for (const auto& entry : fs::directory_iterator(rooms_dir_, ec)) {
                if (ec) break;
                if (!entry.is_directory(ec)) continue;
                const std::string id = entry.path().filename().generic_string();
                if (!crumblt::sup_main::is_valid_room_id(id)) continue;
                if (rooms_.count(id)) continue;
                if (!fs::is_regular_file(entry.path() / "room.json", ec)) continue;
                crumblt::sup_main::RoomRecord room;
                room.id = id;
                room.name = "Untitled Room";
                std::string now_iso = crumblt::io::utc_now_iso8601();
                room.uploaded_at = now_iso;
                room.last_active = now_iso;
                room.status = "inactive";
                std::string validation_error;
                std::string body;
                crumblt::room::RoomSummary summary;
                if (crumblt::io::read_file(entry.path() / "room.json", body)) {
                    if (crumblt::room::validate_room_json(body, validation_error, &summary)) {
                        room.name = crumblt::io::sanitize_display_name(summary.room_name, "Untitled Room");
                        room.max_occupants = summary.max_occupants ? summary.max_occupants : 64;
                        rooms_[id] = std::move(room);
                    } else {
                        Supervisor::quarantine_existing_dir(id, "invalid room.json: " + validation_error, true);
                    }
                }
            }
        }
        Supervisor::persist_registry();
        return true;
    }

    void Supervisor::refresh_room_record(crumblt::sup_main::RoomRecord& room) {
        std::string text;
        if (!crumblt::io::read_file(room_dir(room.id) / "room.json", text)) return;
        Value root;
        std::string parse_error;
        if (!Value::parse(text, root, parse_error) || !root.is_object()) return;
        crumblt::room::RoomSummary summary;
        std::string validation_error;
        if (crumblt::room::validate_room_json(text, validation_error, &summary)) {
            room.name = crumblt::io::sanitize_display_name(summary.room_name, "Untitled Room");
            room.max_occupants = summary.max_occupants ? summary.max_occupants : 64;
        }
    }

    std::string Supervisor::uploader_from_request(const HttpRequest& req) const {
        std::string uploader = req.header("x-uploader");
        if (uploader.empty()) uploader = req.header("x-user-id");
        if (uploader.empty()) uploader = req.query_param("uploaded_by");
        if (uploader.empty()) uploader = req.query_param("uploader");
        return crumblt::io::sanitize_display_name(uploader, "anonymous");
    }

    size_t Supervisor::directory_usage_bytes() {
        // Cache the recursive scan briefly: uploads are the only callers and
        // walking the whole rooms tree inline on the event loop for every
        // upload is needlessly expensive. The cache is adjusted on store and
        // invalidated on delete, and re-scanned at most every 15s.
        const int64_t now = crumblt::io::unix_now_seconds();
        if (usage_cache_at_ > 0 && now - usage_cache_at_ < 15) return usage_cache_bytes_;
        size_t total = 0;
        std::error_code ec;
        if (!fs::is_directory(rooms_dir_, ec)) { usage_cache_at_ = now; usage_cache_bytes_ = 0; return 0; }
        for (auto it = fs::recursive_directory_iterator(rooms_dir_, ec);
             !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (it->is_regular_file(ec)) {
                const auto size = it->file_size(ec);
                if (!ec) total += static_cast<size_t>(size);
            }
        }
        usage_cache_at_ = now;
        usage_cache_bytes_ = total;
        return total;
    }

    // ---- Stage 1 auth helpers ----
    bool Supervisor::init_tokens(std::string& error) {
        std::string text;
        if (crumblt::io::read_file(tokens_path_, text)) {
            if (!crumblt::auth::tokens_from_json(text, tokens_)) {
                std::cerr << "[Supervisor] WARNING: tokens.json unreadable; starting with empty store\n";
            }
        }
        Supervisor::persist_tokens();
        const int64_t now = crumblt::io::unix_now_seconds();
        bool have_admin = false;
        for (const auto& r : tokens_.records) {
            if (r.user_id == "admin" && r.revoked_at == 0 && (r.expires_at == 0 || now < r.expires_at)
                && crumblt::auth::has_scope(r, crumblt::auth::kScopeAdmin)) { have_admin = true; break; }
        }
        if (!have_admin) {
            std::vector<std::string> scopes = crumblt::auth::scopes_for_tier("owner");
            const std::string plain = crumblt::auth::issue_token(tokens_, "admin", scopes, cfg_.admin_token_ttl_seconds, now);
            if (plain.empty()) { error = "CSPRNG failure issuing admin token"; return false; }
            const fs::path admin_token_path = rooms_dir_ / "admin_token.txt";
            std::string write_error;
            if (!crumblt::io::write_file_owner_only(admin_token_path, plain + "\n", &write_error)) {
                // Never keep an admin token whose plaintext we failed to save.
                if (!tokens_.records.empty()) tokens_.records.pop_back();
                error = "failed to write bootstrap admin token file: " + write_error;
                return false;
            }
            Supervisor::persist_tokens();
            // Only an interactive console sees the plaintext bootstrap token;
            // non-interactive service logs get the owner-only file + hash.
            if (sup_stdout_is_tty()) {
                std::cout << "[Supervisor] Stage-1 admin token (saved owner-only; shown once):\n"
                          << "[Supervisor]   " << plain << "\n" << std::flush;
            }
            audit("admin_token_issued", "", "admin", "",
                  "path=" + admin_token_path.generic_string() +
                  " token_hash=" + crumblt::crypto::sha256_hex(plain).substr(0,12));
        }
        return true;
    }
    void Supervisor::mark_tokens_dirty() { tokens_dirty_.store(true); }
    void Supervisor::persist_tokens() {
        std::string text;
        {
            std::lock_guard<std::mutex> lk(tokens_mutex_);
            tokens_dirty_.store(false);
            text = crumblt::auth::tokens_to_json(tokens_);
        }
        std::string error;
        if (!crumblt::io::write_file_owner_only(tokens_path_, text, &error)) {
            tokens_dirty_.store(true);
            std::cerr << "[Supervisor] Failed to persist tokens: " << error << "\n";
        }
    }
    bool Supervisor::check_rate_limit(std::map<std::string, std::deque<int64_t>>& history,
                                      const std::string& key, int limit, int64_t window,
                                      int64_t now) {
        if (limit <= 0 || window <= 0) return true;
        auto& entries = history[key];
        while (!entries.empty() && now - entries.front() >= window) entries.pop_front();
        if (static_cast<int>(entries.size()) >= limit) return false;
        entries.push_back(now);
        // Bound the map so spoofed/diverse source IPs cannot grow it forever.
        if (history.size() > 1024) {
            for (auto it = history.begin(); it != history.end();) {
                auto& d = it->second;
                while (!d.empty() && now - d.front() >= window) d.pop_front();
                if (d.empty()) it = history.erase(it);
                else ++it;
            }
        }
        return true;
    }
    std::string Supervisor::presented_bearer(const HttpRequest& req) const {
        // Header-only: tokens never appear in URLs, so they cannot leak into
        // proxy logs, browser history, or Referer headers.
        return crumblt::auth::bearer_from_header(req.header("authorization"));
    }
    bool Supervisor::require_scope(const HttpRequest& req, const std::string& scope, HttpResponse& out,
                       crumblt::auth::TokenRecord* matched) {
        if (!cfg_.auth_enabled) return true;
        std::string tok = presented_bearer(req);
        if (tok.empty()) { out = HttpResponse::json(401, sup_json_error("missing bearer token")); return false; }
        bool ok = false;
        { std::lock_guard<std::mutex> lk(tokens_mutex_); ok = crumblt::auth::authorize(tokens_, tok, scope, crumblt::io::unix_now_seconds(), matched); }
        if (!ok) { out = HttpResponse::json(403, sup_json_error("bearer token lacks required scope: " + scope)); audit("auth_rejected","","",req.remote_ip,"missing_scope=" + scope); return false; }
        return true;
    }
    bool Supervisor::require_any_valid(const HttpRequest& req, HttpResponse& out, crumblt::auth::TokenRecord* matched) {
        if (!cfg_.auth_enabled) return true;
        std::string tok = presented_bearer(req);
        if (tok.empty()) { out = HttpResponse::json(401, sup_json_error("missing bearer token")); return false; }
        bool ok = false;
        { std::lock_guard<std::mutex> lk(tokens_mutex_); ok = crumblt::auth::authorize(tokens_, tok, "", crumblt::io::unix_now_seconds(), matched); }
        if (!ok) { out = HttpResponse::json(401, sup_json_error("invalid or expired token")); return false; }
        return true;
    }
    bool Supervisor::require_valid_token(const HttpRequest& req, HttpResponse& out, crumblt::auth::TokenRecord& matched) {
        if (!cfg_.auth_enabled) { matched = crumblt::auth::TokenRecord{}; matched.user_id = "admin"; matched.scopes = crumblt::auth::scopes_for_tier("owner"); matched.token_hash = "auth-disabled"; return true; }
        return require_any_valid(req, out, &matched);
    }
    bool Supervisor::can_take_down(const HttpRequest& req, const std::string& room_id, HttpResponse& out) {
        // Delete gate: owners for any room, everyone else (testers included)
        // only for rooms their own user_id uploaded.
        auto it = rooms_.find(room_id);
        if (it == rooms_.end()) { out = HttpResponse::json(404, sup_json_error("room not found")); return false; }
        crumblt::auth::TokenRecord rec;
        if (!require_valid_token(req, out, rec)) return false;
        if (!crumblt::auth::can_take_down_room(rec, it->second.uploaded_by)) {
            audit("auth_rejected", room_id, it->second.uploaded_by, req.remote_ip, "reason=take_down_not_owner tier=" + std::string(crumblt::auth::tier_name(crumblt::auth::tier_of(rec))));
            out = HttpResponse::json(403, sup_json_error("only the room owner or an owner token may delete this room"));
            return false;
        }
        return true;
    }
    bool Supervisor::can_stop(const HttpRequest& req, const std::string& room_id, HttpResponse& out) {
        // Manual stop gate: owners and testers for any room (stopping only
        // shuts the server process down, the room directory stays), everyone
        // else only for rooms their own user_id uploaded.
        auto it = rooms_.find(room_id);
        if (it == rooms_.end()) { out = HttpResponse::json(404, sup_json_error("room not found")); return false; }
        crumblt::auth::TokenRecord rec;
        if (!require_valid_token(req, out, rec)) return false;
        if (!crumblt::auth::can_stop_room(rec, it->second.uploaded_by)) {
            audit("auth_rejected", room_id, it->second.uploaded_by, req.remote_ip, "reason=stop_not_allowed tier=" + std::string(crumblt::auth::tier_name(crumblt::auth::tier_of(rec))));
            out = HttpResponse::json(403, sup_json_error("only the room owner, a tester, or an owner token may stop this room"));
            return false;
        }
        return true;
    }
    HttpResponse Supervisor::room_action(const HttpRequest& req, const std::string& id, const std::string& action) {
        auto it = rooms_.find(id); if (it == rooms_.end()) return HttpResponse::json(404, sup_json_error("room not found"));
        if (action == "spawn" && req.method == "POST") {
            // Spawn starts the room server. Any authenticated token with
            // room:join (user/tester/owner, incl. tokenless guests) may start
            // any inactive room -- otherwise a user could only join worlds
            // someone else remembered to start. Stop is allowed for owners,
            // testers and the room's uploader (can_stop); delete stays
            // owner/uploader-only (can_take_down).
            crumblt::auth::TokenRecord rec; HttpResponse deny;
            if (!require_valid_token(req, deny, rec)) return deny;
            if (!crumblt::auth::can_spawn_room(rec)) {
                audit("auth_rejected", id, it->second.uploaded_by, req.remote_ip, "reason=spawn_missing_join_scope tier=" + std::string(crumblt::auth::tier_name(crumblt::auth::tier_of(rec))));
                return HttpResponse::json(403, sup_json_error("a token with room:join scope is required to start this room"));
            }
            return handle_spawn(id);
        }
        if (action == "stop" && req.method == "POST") {
            HttpResponse deny; if (!can_stop(req, id, deny)) return deny;
            return handle_stop(id);
        }
        if (action == "delete" && req.method == "POST") {
            HttpResponse deny; if (!can_take_down(req, id, deny)) return deny;
            return handle_delete_room(id);
        }
        if (action == "publish-receipt" && req.method == "GET") {
            crumblt::auth::TokenRecord rec; HttpResponse deny;
            if (!require_valid_token(req, deny, rec)) return deny;
            if (it->second.uploaded_by.rfind("sb-", 0) != 0 ||
                rec.user_id != it->second.uploaded_by) {
                audit("auth_rejected", id, it->second.uploaded_by, req.remote_ip,
                      "reason=publish_receipt_not_owner");
                return HttpResponse::json(403, sup_json_error("only the website account that uploaded this room may fetch its publish receipt"));
            }
            const std::string receipt = publish_receipt_for(it->second);
            if (receipt.empty()) {
                return HttpResponse::json(503, sup_json_error("publish receipt signing is not configured on this supervisor"));
            }
            Value root = Value::make_object();
            root["room_id"] = Value::make_string(it->second.id);
            root["uploader"] = Value::make_string(it->second.uploaded_by);
            root["publish_receipt"] = Value::make_string(receipt);
            return HttpResponse::json(200, root.dump());
        }
        if (action == "play-receipt" && req.method == "GET") {
            // Short-lived proof that the caller's supervisor identity has a
            // live tunnel to this room. Supabase verifies the HMAC before
            // recording a play, so play history cannot be forged from room
            // ids alone. Only account identities (sb-...) are eligible.
            crumblt::auth::TokenRecord rec; HttpResponse deny;
            if (!require_scope(req, crumblt::auth::kScopeJoin, deny, &rec)) return deny;
            if (rec.user_id.rfind("sb-", 0) != 0) {
                audit("auth_rejected", id, it->second.uploaded_by, req.remote_ip,
                      "reason=play_receipt_not_account");
                return HttpResponse::json(403, sup_json_error("play receipts are only issued for account sessions"));
            }
            bool has_tunnel = false;
            {
                std::lock_guard<std::mutex> lk(tunnels_mutex_);
                auto tit = live_tunnels_->find(rec.user_id);
                if (tit != live_tunnels_->end()) {
                    for (const auto& t : tit->second) {
                        if (t.room_id == id) { has_tunnel = true; break; }
                    }
                }
            }
            if (!has_tunnel) {
                audit("auth_rejected", id, it->second.uploaded_by, req.remote_ip,
                      "reason=play_receipt_no_tunnel");
                return HttpResponse::json(403, sup_json_error("join the room before requesting a play receipt"));
            }
            const int64_t issued_at = crumblt::io::unix_now_seconds();
            const std::string receipt = play_receipt_for(id, rec.user_id, issued_at);
            if (receipt.empty()) {
                return HttpResponse::json(503, sup_json_error("play receipt signing is not configured on this supervisor"));
            }
            Value root = Value::make_object();
            root["room_id"] = Value::make_string(id);
            root["issued_at"] = Value::make_integer(issued_at);
            root["receipt"] = Value::make_string(receipt);
            return HttpResponse::json(200, root.dump());
        }
        if (action.empty() && req.method == "GET") {
            crumblt::auth::TokenRecord rec; HttpResponse deny;
            if (!cfg_.auth_enabled || require_valid_token(req, deny, rec)) {
                if (crumblt::auth::can_inspect_room(rec, it->second.uploaded_by))
                    return HttpResponse::json(200, room_to_json(it->second).dump());
            }
            return HttpResponse::json(200, room_public_json(it->second).dump());
        }
        if (action == "status" && req.method == "GET") {
            crumblt::auth::TokenRecord rec; HttpResponse deny;
            if (!cfg_.auth_enabled || require_valid_token(req, deny, rec)) {
                if (crumblt::auth::can_inspect_room(rec, it->second.uploaded_by))
                    return HttpResponse::json(200, room_to_json(it->second).dump());
            }
            return HttpResponse::json(200, room_public_json(it->second).dump());
        }
        return HttpResponse::json(405, sup_json_error("method or action not allowed"));
    }
    Value Supervisor::room_public_json(const crumblt::sup_main::RoomRecord& room) const {
        Value obj = Value::make_object();
        obj["id"] = Value::make_string(room.id);
        obj["name"] = Value::make_string(room.name);
        obj["status"] = Value::make_string(room.faulted ? "faulted" : room.status);
        obj["players"] = Value::make_unsigned(room.players);
        obj["max_occupants"] = Value::make_unsigned(room.max_occupants);
        obj["join_path"] = Value::make_string("/room/" + room.id);
        return obj;
    }
    HttpResponse Supervisor::handle_health_redacted() const {
        Value root = Value::make_object();
        root["status"] = Value::make_string("ok");
        size_t active_rooms = 0; for (const auto& kv : rooms_) if (kv.second.child.running) active_rooms++;
        root["active_rooms"] = Value::make_unsigned(active_rooms);
        root["active_tunnels"] = Value::make_unsigned(static_cast<uint64_t>(active_tunnels_->load()));
        return HttpResponse::json(200, root.dump());
    }
    HttpResponse Supervisor::handle_delete_room(const std::string& id) {
        auto it = rooms_.find(id); if (it == rooms_.end()) return HttpResponse::json(404, sup_json_error("room not found"));
        crumblt::sup_main::RoomRecord& room = it->second;
        // A running server holds its room directory open (log/status files,
        // and on Windows the working directory itself), so remove_all would
        // 500. Graceful quit first, then force-terminate if it lingers, and
        // only delete once the child is confirmed exited.
        if (room.child.running) {
            request_stop(room, "admin_delete");
            if (!crumblt::sup::wait_child(room.child, 5000)) {
                crumblt::sup::terminate_child(room.child, true);
            }
            crumblt::sup::close_child(room.child);
            room.child.running = false;
        }
        const fs::path dir = room_dir(id);
        std::error_code ec; fs::remove_all(dir, ec);
        // Windows antivirus/indexer can briefly hold a file; one retry.
        if (ec) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            ec.clear(); fs::remove_all(dir, ec);
        }
        if (ec) { audit("delete_failed", id, room.uploaded_by, "", "reason=remove_failed"); return HttpResponse::json(500, sup_json_error("could not delete room directory")); }
        usage_cache_at_ = 0; // force a fresh disk-usage scan after deletion
        if (fs::is_directory(quarantine_dir_, ec)) {
            for (auto& e : fs::directory_iterator(quarantine_dir_, ec)) {
                const std::string name = e.path().filename().generic_string();
                if (name.rfind(id + "_", 0) == 0) { std::error_code ec2; fs::remove_all(e.path(), ec2); }
            }
        }
        audit("room_deleted", id, room.uploaded_by, "", "by=admin");
        rooms_.erase(it); mark_dirty(); persist_registry();
        Value root = Value::make_object(); root["deleted"] = Value::make_bool(true); root["room_id"] = Value::make_string(id);
        return HttpResponse::json(200, root.dump());
    }
    bool Supervisor::handle_tunnel(const HttpRequest& req, uintptr_t socket_handle,
                       const std::string& initial_bytes, HttpResponse& error) {
        if (req.method != "GET") {
            error = HttpResponse::json(405, sup_json_error("method not allowed"));
            return false;
        }
        const std::string prefix = "/room/";
        if (req.path.rfind(prefix, 0) != 0) {
            error = HttpResponse::json(404, sup_json_error("not found"));
            return false;
        }
        const std::string id = req.path.substr(prefix.size());
        if (id.find('/') != std::string::npos || !crumblt::sup_main::is_valid_room_id(id)) {
            error = HttpResponse::json(400, sup_json_error("invalid room id"));
            return false;
        }
        auto it = rooms_.find(id);
        if (it == rooms_.end()) {
            error = HttpResponse::json(404, sup_json_error("room not found"));
            return false;
        }
        crumblt::sup_main::RoomRecord& room = it->second;
        if (room.quarantined) {
            error = HttpResponse::json(409, sup_json_error("room is quarantined"));
            return false;
        }
        if (room.faulted) {
            error = HttpResponse::json(503, sup_json_error("room is faulted"));
            return false;
        }
        if (!room.child.running || room.port == 0) {
            error = HttpResponse::json(409, sup_json_error("room is not running"));
            return false;
        }
        if (crumblt::io::ascii_lower(req.header("upgrade")) != "websocket") {
            error = HttpResponse::json(426,
                sup_json_error("upgrade required: connect with WebSocket to /room/<id>"));
            return false;
        }
        if (!crumblt::io::header_has_token(req.header("connection"), "upgrade")) {
            error = HttpResponse::json(426, sup_json_error("Connection: Upgrade required"));
            return false;
        }
        if (req.header("sec-websocket-version") != "13") {
            error = HttpResponse::json(426, sup_json_error("Sec-WebSocket-Version 13 required"));
            return false;
        }
        if (!crumblt::sup_main::is_valid_ws_key(req.header("sec-websocket-key"))) {
            error = HttpResponse::json(400, sup_json_error("invalid Sec-WebSocket-Key"));
            return false;
        }
        std::string tunnel_user;
        if (cfg_.auth_enabled) {
            // Strip any ?token= from the forwarded upgrade so the room server
            // sees a clean path; the client also sends Bearer + join token.
            std::string tok = presented_bearer(req);
            bool ok = false; crumblt::auth::TokenRecord rec;
            { std::lock_guard<std::mutex> lk(tokens_mutex_); ok = crumblt::auth::authorize(tokens_, tok, crumblt::auth::kScopeJoin, crumblt::io::unix_now_seconds(), &rec); }
            if (!ok) {
                audit("tunnel_rejected", id, room.uploaded_by, req.remote_ip, "reason=missing_scope room:join");
                error = HttpResponse::json(401, sup_json_error("bearer token with room:join scope required"));
                return false;
            }
            tunnel_user = crumblt::io::sanitize_display_name(rec.user_id, "");
        }

        const std::string remote_ip = req.remote_ip.empty() ? std::string("unknown") : req.remote_ip;
        if (!ip_tunnels_->try_acquire(remote_ip, cfg_.max_tunnels_per_ip)) {
            audit("tunnel_cap", id, room.uploaded_by, remote_ip,
                  "reason=ip_cap active=0 max=" + std::to_string(cfg_.max_tunnels_per_ip));
            error = HttpResponse::json(503, sup_json_error("tunnel capacity reached for client IP"));
            return false;
        }
        // Reserve tunnel slots atomically before doing any I/O so bursts of
        // concurrent upgrades cannot exceed global, per-room, or per-IP caps.
        const size_t slot = active_tunnels_->fetch_add(1);
        if (slot >= cfg_.max_tunnels) {
            active_tunnels_->fetch_sub(1);
            ip_tunnels_->release(remote_ip);
            audit("tunnel_cap", id, room.uploaded_by, remote_ip,
                  "reason=global_cap active=" + std::to_string(slot) +
                  " max=" + std::to_string(cfg_.max_tunnels));
            error = HttpResponse::json(503, sup_json_error("tunnel capacity reached"));
            return false;
        }
        const uint32_t room_slot = room.active_tunnels->fetch_add(1);
        if (cfg_.max_tunnels_per_room > 0 && room_slot >= cfg_.max_tunnels_per_room) {
            room.active_tunnels->fetch_sub(1);
            active_tunnels_->fetch_sub(1);
            ip_tunnels_->release(remote_ip);
            audit("tunnel_cap", id, room.uploaded_by, remote_ip,
                  "reason=room_cap active=" + std::to_string(room_slot) +
                  " max=" + std::to_string(cfg_.max_tunnels_per_room));
            error = HttpResponse::json(503, sup_json_error("tunnel capacity reached for room"));
            return false;
        }
        const crumblt::sup_tunnel::sup_socket_t upstream = crumblt::sup_tunnel::connect_loopback(room.port, 2000);
        if (upstream == crumblt::sup_tunnel::kSupInvalidSocket) {
            room.active_tunnels->fetch_sub(1);
            active_tunnels_->fetch_sub(1);
            ip_tunnels_->release(remote_ip);
            error = HttpResponse::json(502, sup_json_error("could not connect to room process"));
            return false;
        }
        if (!initial_bytes.empty() &&
            !crumblt::sup_tunnel::send_all(upstream, initial_bytes.data(), initial_bytes.size())) {
            crumblt::sup_tunnel::close_socket(upstream);
            room.active_tunnels->fetch_sub(1);
            active_tunnels_->fetch_sub(1);
            ip_tunnels_->release(remote_ip);
            error = HttpResponse::json(502, sup_json_error("could not forward upgrade request"));
            return false;
        }
        const crumblt::sup_tunnel::sup_socket_t client = static_cast<crumblt::sup_tunnel::sup_socket_t>(socket_handle);
        audit("tunnel_open", id, room.uploaded_by, remote_ip,
              "port=" + std::to_string(room.port) + " path=" + req.path +
              " active=" + std::to_string(active_tunnels_->load()) +
              " max=" + std::to_string(cfg_.max_tunnels));
        auto room_tunnels = room.active_tunnels;
        auto global_tunnels = active_tunnels_;
        auto ip_tracker = ip_tunnels_;
        auto sink = audit_sink_;
        auto live_tunnels = live_tunnels_;
        const crumblt::sup_tunnel::sup_socket_t kick_socket = client;
        const std::string kick_user = tunnel_user;
        if (!kick_user.empty()) {
            std::lock_guard<std::mutex> lk(tunnels_mutex_);
            (*live_tunnels)[kick_user].push_back(LiveTunnel{client, id});
        }
        // The sweep needs the same mutex the registry uses; capture a
        // pointer to this Supervisor's mutex via the shared registry
        // owner's lifetime (Supervisor outlives its tunnels in run()).
        auto* tunnels_mu = &tunnels_mutex_;
        const std::string uploader = room.uploaded_by;
        const std::string path = req.path;
        const uint16_t room_port = room.port;
        const int64_t idle_timeout = cfg_.tunnel_idle_timeout_seconds;
        std::thread([client, upstream, room_tunnels, global_tunnels, ip_tracker, sink,
                     id, uploader, remote_ip, path, room_port, idle_timeout, live_tunnels, kick_user, kick_socket, tunnels_mu]() {
            crumblt::sup_tunnel::TunnelResult result = crumblt::sup_tunnel::forward_tunnel(client, upstream, idle_timeout);
            if (!kick_user.empty()) {
                std::lock_guard<std::mutex> lk(*tunnels_mu);
                auto it = live_tunnels->find(kick_user);
                if (it != live_tunnels->end()) {
                    auto& vec = it->second;
                    vec.erase(std::remove_if(vec.begin(), vec.end(),
                        [kick_socket](const LiveTunnel& t) { return t.client_socket == kick_socket; }),
                        vec.end());
                    if (vec.empty()) live_tunnels->erase(it);
                }
            }
            const uint32_t room_left = room_tunnels->fetch_sub(1) - 1;
            const size_t global_left = global_tunnels->fetch_sub(1) - 1;
            ip_tracker->release(remote_ip);
            const std::string detail =
                "port=" + std::to_string(room_port) + " path=" + path +
                " duration_ms=" + std::to_string(result.duration_ms) +
                " client_to_upstream=" + std::to_string(result.client_to_upstream) +
                " upstream_to_client=" + std::to_string(result.upstream_to_client) +
                " idle_timeout=" + std::to_string(idle_timeout) + "s" +
                " room_tunnels=" + std::to_string(room_left) +
                " global_tunnels=" + std::to_string(global_left) +
                (result.timed_out ? " reason=idle_timeout" : " reason=closed");
            sink->write(crumblt::sup_tunnel::make_audit_line(result.timed_out ? "tunnel_timeout" : "tunnel_close",
                                        id, uploader, remote_ip, detail));
        }).detach();
        return true;
    }

    HttpResponse Supervisor::handle_request(const HttpRequest& req) {
        {
            std::string auth_error;
            if (!crumblt::auth::supervisor_allowed(req.remote_ip, req.method, req.path, auth_error)) {
                audit("auth_rejected", "", "", req.remote_ip, "reason=auth_hook");
                return HttpResponse::json(401, sup_json_error(auth_error.empty() ? "unauthorized" : auth_error));
            }
        }
        std::string path = req.path;
        while (path.size() > 1 && path.back() == '/') path.pop_back();

        // ---- /api/v1 (Stage 1) ----
        if (path == "/api/v1/health" && req.method == "GET") return handle_health_redacted();
        if (path == "/api/v1/rooms" && req.method == "GET") {
            crumblt::auth::TokenRecord rec; HttpResponse deny; bool authed = require_valid_token(req, deny, rec);
            Value arr = Value::make_array();
            for (const auto& kv : rooms_) arr.push_back((authed && crumblt::auth::can_inspect_room(rec, kv.second.uploaded_by)) ? room_to_json(kv.second) : room_public_json(kv.second));
            return HttpResponse::json(200, arr.dump());
        }
        if (path == "/api/v1/admin/rooms" && req.method == "GET") {
            HttpResponse deny; if (!require_scope(req, crumblt::auth::kScopeAdmin, deny)) return deny;
            Value arr = Value::make_array();
            for (const auto& kv : rooms_) arr.push_back(room_to_json(kv.second));
            return HttpResponse::json(200, arr.dump());
        }
        if (path == "/api/v1/admin/token" && req.method == "POST") {
            // Authorized by an owner-tier bearer or the operator's configured
            // X-Admin-Secret; never by source IP (reverse proxies make every
            // request appear to come from loopback).
            if (cfg_.auth_enabled) {
                bool authorized = false;
                const std::string admin_secret = req.header("x-admin-secret");
                if (sup_admin_secret_matches(admin_secret, cfg_.admin_api_secret)) authorized = true;
                if (!authorized) {
                    const std::string bearer = presented_bearer(req);
                    if (!bearer.empty()) {
                        std::lock_guard<std::mutex> lk(tokens_mutex_);
                        authorized = crumblt::auth::authorize(
                            tokens_, bearer, crumblt::auth::kScopeAdmin,
                            crumblt::io::unix_now_seconds(), nullptr);
                    }
                }
                if (!authorized) {
                    audit("auth_rejected","","admin",req.remote_ip,"reason=admin_token_unauthorized");
                    return HttpResponse::json(401, sup_json_error(
                        "admin token issuance requires an owner bearer token or X-Admin-Secret"));
                }
            }
            std::string uid = "admin";
            int64_t ttl = cfg_.admin_token_ttl_seconds;
            // Fail-closed (see docs/world-structure-amendment-2026-12-25.md §12):
            // unparseable/non-object body -> 400; missing tier defaults to
            // least-privilege "user"; unknown tier -> 400. Never default to owner.
            std::string want_tier = "user";
            bool body_ok = true;
            if (!req.body.empty()) {
                Value b; std::string pe;
                if (Value::parse(req.body, b, pe) && b.is_object()) {
                    if (!b["user_id"].as_string().empty()) uid = crumblt::io::sanitize_display_name(b["user_id"].as_string(), "admin");
                    ttl = b["ttl_seconds"].as_int64(ttl);
                    if (!b["tier"].as_string().empty()) want_tier = b["tier"].as_string();
                } else body_ok = false;
            }
            if (!body_ok) { audit("auth_rejected","","admin",req.remote_ip,"reason=admin_token_bad_body"); return HttpResponse::json(400, sup_json_error("invalid JSON body")); }
            {
                std::string tlow; for (char ch : want_tier) tlow.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
                if (tlow != "user" && tlow != "normal" && tlow != "tester" && tlow != "owner" && tlow != "admin") { audit("auth_rejected","","admin",req.remote_ip,"reason=admin_token_bad_tier"); return HttpResponse::json(400, sup_json_error("unknown tier")); }
            }
            std::vector<std::string> scopes = crumblt::auth::scopes_for_tier(want_tier);
            std::string plain;
            { std::lock_guard<std::mutex> lk(tokens_mutex_); plain = crumblt::auth::issue_token(tokens_, uid, scopes, ttl, crumblt::io::unix_now_seconds()); mark_tokens_dirty(); }
            if (plain.empty()) return HttpResponse::json(500, sup_json_error("token issuance failed"));
            audit("admin_token_issued","","admin",req.remote_ip,"via=api");
            Value root = Value::make_object(); root["access_token"] = Value::make_string(plain); root["token_type"] = Value::make_string("Bearer"); root["user_id"] = Value::make_string(uid); root["tier"] = Value::make_string(crumblt::auth::tier_name(crumblt::auth::tier_of([&]{ crumblt::auth::TokenRecord t; t.user_id = uid; t.scopes = scopes; return t; }())));
            return HttpResponse::json(201, root.dump());
        }
        if (path == "/api/v1/auth/logout" && req.method == "POST") {
            std::string tok = presented_bearer(req); bool ok = false;
            { std::lock_guard<std::mutex> lk(tokens_mutex_); ok = crumblt::auth::revoke_token(tokens_, tok, crumblt::io::unix_now_seconds()); if (ok) mark_tokens_dirty(); }
            if (!ok) return HttpResponse::json(401, sup_json_error("invalid token"));
            return HttpResponse::json(204, "");
        }
        if (path == "/api/v1/auth/me" && req.method == "GET") {
            HttpResponse deny; crumblt::auth::TokenRecord rec;
            if (!require_any_valid(req, deny, &rec)) return deny;
            Value root = Value::make_object(); root["user_id"] = Value::make_string(rec.user_id); root["username"] = Value::make_string(rec.user_id);
            Value roles = Value::make_array(); for (const auto& s : rec.scopes) roles.push_back(Value::make_string(s));
            root["roles"] = std::move(roles); root["tier"] = Value::make_string(crumblt::auth::tier_name(crumblt::auth::tier_of(rec))); root["created_at"] = Value::make_integer(rec.issued_at);
            if (rec.expires_at) root["expires_at"] = Value::make_integer(rec.expires_at);
            return HttpResponse::json(200, root.dump());
        }
        if (path == "/api/v1/auth/account" && req.method == "POST") {
            // Verified account bridge. The caller presents its Supabase
            // access_token in the JSON body; the supervisor confirms it
            // with Supabase Auth ITSELF (never trusting a body-claimed
            // user_id/tier), derives the sb- id, and only an entry on
            // the host-local owner allowlist elevates to owner tier.
            // Everyone else verified gets ordinary user tier (same as
            // the device mint, but bound to the verified identity).
            if (cfg_.supabase_url.empty() || cfg_.supabase_anon_key.empty()) {
                return HttpResponse::json(501, sup_json_error("verified account login is not configured on this supervisor"));
            }
            std::string access_token;
            if (!req.body.empty()) {
                Value b; std::string pe;
                if (Value::parse(req.body, b, pe) && b.is_object()) access_token = b["access_token"].as_string();
            }
            if (access_token.empty()) {
                audit("auth_rejected","","",req.remote_ip,"reason=account_missing_token");
                return HttpResponse::json(401, sup_json_error("missing Supabase access token"));
            }
            crumblt::supabase::Config scfg{cfg_.supabase_url, cfg_.supabase_anon_key};
            std::string profile_id; std::string verr;
            if (!crumblt::supabase::verify_access_token(scfg, access_token, profile_id, verr)) {
                audit("auth_rejected","","",req.remote_ip,"reason=account_unverified");
                return HttpResponse::json(401, sup_json_error("could not verify account with Supabase"));
            }
            const std::string sup_uid = crumblt::supabase::supervisor_user_id_for(profile_id);
            const bool is_owner = sup_owner_allowlisted(cfg_, sup_uid, profile_id);
            // Punishment enforcement (same table as the website):
            // banned/suspended accounts get no supervisor token.
            // Owner-tier identities are never punished server-side.
            // A failed check (Supabase unreachable / RPC missing)
            // fails OPEN with an audit note - a Supabase outage must
            // not lock out every account login.
            if (!is_owner) {
                std::string p_kind, p_reason, p_expires, p_err;
                bool punished = crumblt::supabase::check_active_punishment(scfg, access_token, p_kind, p_reason, p_expires, p_err);
                if (!p_err.empty()) {
                    audit("punishment_check_failed", "", sup_uid, req.remote_ip, "error=" + p_err);
                    // Use the last known state instead of failing open: a
                    // Supabase outage must not reset an active ban. With no
                    // cached state at all, fail closed.
                    auto cached = punishment_cache_.find(sup_uid);
                    if (cached != punishment_cache_.end()) {
                        punished = cached->second;
                    } else {
                        audit("account_login_unavailable", "", sup_uid, req.remote_ip, "reason=punishment_state_unknown");
                        return HttpResponse::json(503, sup_json_error("punishment check unavailable; try again later"));
                    }
                } else {
                    punishment_cache_[sup_uid] = punished;
                }
                if (punished) {
                    audit("account_login_punished", "", sup_uid, req.remote_ip, "kind=" + p_kind);
                    // Kill any previously minted tokens for this
                    // account so a 7-day bearer cannot outlive the ban.
                    { std::lock_guard<std::mutex> lk(tokens_mutex_);
                      const int rev = crumblt::auth::revoke_tokens_for_user(tokens_, sup_uid, crumblt::io::unix_now_seconds());
                      if (rev > 0) { mark_tokens_dirty(); audit("account_tokens_revoked", "", sup_uid, req.remote_ip, "count=" + std::to_string(rev)); } }
                    Value root = Value::make_object();
                    root["error"] = Value::make_string(p_kind == "ban" ? "account_banned" : "account_suspended");
                    root["kind"] = Value::make_string(p_kind);
                    if (!p_reason.empty()) root["reason"] = Value::make_string(p_reason);
                    if (!p_expires.empty()) root["expires_at"] = Value::make_string(p_expires);
                    return HttpResponse::json(403, root.dump());
                }
            }
            // Website staff roles (tester/moderator/admin) receive the
            // supervisor tester tier: inspect every room's internal state and
            // stop room servers, but never delete rooms they do not own.
            // Owner tier still requires the host-local owner allowlist above;
            // a website role is never trusted for deletion. A missing RPC or
            // Supabase error fails closed to plain user tier.
            std::string tier = is_owner ? "owner" : "user";
            if (!is_owner) {
                std::string site_role, role_err;
                if (!crumblt::supabase::site_role_for_access_token(scfg, access_token, site_role, role_err)) {
                    audit("site_role_lookup_failed", "", sup_uid, req.remote_ip, "error=" + role_err);
                } else if (site_role == "tester" || site_role == "moderator" || site_role == "admin" || site_role == "owner") {
                    tier = "tester";
                }
            }
            std::vector<std::string> scopes = crumblt::auth::scopes_for_tier(tier);
            std::string plain;
            { std::lock_guard<std::mutex> lk(tokens_mutex_); plain = crumblt::auth::issue_token(tokens_, sup_uid, scopes, cfg_.account_token_ttl_seconds, crumblt::io::unix_now_seconds()); mark_tokens_dirty(); }
            if (plain.empty()) return HttpResponse::json(500, sup_json_error("token issuance failed"));
            audit("account_token_issued", "", sup_uid, req.remote_ip, "tier=" + tier);
            Value root = Value::make_object();
            root["access_token"] = Value::make_string(plain);
            root["token_type"] = Value::make_string("Bearer");
            root["user_id"] = Value::make_string(sup_uid);
            root["tier"] = Value::make_string(tier);
            return HttpResponse::json(201, root.dump());
        }
        if (path == "/api/v1/auth/device" && req.method == "POST") {
            // Anonymous per-device identity. Rate-limit minting per source IP
            // (including re-issue requests) so unauthenticated callers cannot
            // flood the bounded token store.
            {
                const std::string ip = req.remote_ip.empty() ? "unknown" : req.remote_ip;
                const int64_t now_s = crumblt::io::unix_now_seconds();
                if (!check_rate_limit(device_mint_history_, ip, 30, 300, now_s)) {
                    audit("auth_rejected", "", "", ip, "reason=device_mint_rate_limited");
                    return HttpResponse::json(429, sup_json_error("device token mint rate limit exceeded"));
                }
            }
            // Anonymous per-device identity. The caller may continue an
            // existing device identity only by presenting its valid user-tier
            // device token; caller-supplied install_id/user_id is ignored.
            // Otherwise mint a fresh unguessable "device-<random>" identity.
            // Device identities are anonymous and not bound to a website
            // account, so a suspended account can still obtain a fresh guest
            // token; account bans apply to sb- tokens only (documented
            // limitation, see docs/self-hosting.md).
            std::string uid;
            const std::string existing = presented_bearer(req);
            if (!existing.empty()) {
                crumblt::auth::TokenRecord rec;
                bool valid = false;
                {
                    std::lock_guard<std::mutex> lk(tokens_mutex_);
                    valid = crumblt::auth::authorize(
                        tokens_, existing, "room:join",
                        crumblt::io::unix_now_seconds(), &rec);
                }
                if (valid && crumblt::auth::tier_of(rec) == crumblt::auth::Tier::User &&
                    rec.user_id.rfind("device-", 0) == 0) {
                    uid = rec.user_id;
                }
            }
            if (uid.empty()) {
                const std::string suffix = sup_random_hex(16);
                if (suffix.empty()) return HttpResponse::json(500, sup_json_error("CSPRNG failure issuing device identity"));
                uid = "device-" + suffix;
            }
            std::string plain; std::vector<std::string> scopes = crumblt::auth::scopes_for_tier("user");
            { std::lock_guard<std::mutex> lk(tokens_mutex_); plain = crumblt::auth::issue_token(tokens_, uid, scopes, cfg_.join_token_ttl_seconds, crumblt::io::unix_now_seconds()); mark_tokens_dirty(); }
            if (plain.empty()) return HttpResponse::json(500, sup_json_error("token issuance failed"));
            Value root = Value::make_object(); root["device_token"] = Value::make_string(plain); root["access_token"] = Value::make_string(plain); root["token_type"] = Value::make_string("Bearer"); root["user_id"] = Value::make_string(uid); root["tier"] = Value::make_string("user");
            return HttpResponse::json(201, root.dump());
        }
        if (path == "/api/v1/rooms/upload" && req.method == "POST") {
            HttpResponse deny; if (!require_scope(req, crumblt::auth::kScopeUpload, deny)) return deny;
            return Supervisor::handle_upload(req);
        }
        {
            const std::string v1pre = "/api/v1/rooms/"; const std::string apre = "/api/v1/admin/rooms/";
            std::string rest; bool admin_route = false;
            if (path.rfind(apre, 0) == 0) { rest = path.substr(apre.size()); admin_route = true; }
            else if (path.rfind(v1pre, 0) == 0) { rest = path.substr(v1pre.size()); }
            if (!rest.empty()) {
                const size_t slash = rest.find('/');
                const std::string id = slash == std::string::npos ? rest : rest.substr(0, slash);
                const std::string action = slash == std::string::npos ? "" : rest.substr(slash + 1);
                if (!crumblt::sup_main::is_valid_room_id(id)) return HttpResponse::json(400, sup_json_error("invalid room id"));
                if (admin_route) {
                    // The /api/v1/admin/rooms/<id> prefix requires admin scope
                    // (it was previously parsed then ignored, leaving the
                    // route with only uploader-level permissions).
                    HttpResponse deny;
                    if (!require_scope(req, crumblt::auth::kScopeAdmin, deny)) return deny;
                    return room_action(req, id, action);
                }
                if (action.empty() && req.method == "GET") return room_action(req, id, action);
                if ((action == "publish-receipt" || action == "play-receipt") && req.method == "GET") return room_action(req, id, action);
                if ((action == "spawn" || action == "stop" || action == "delete") && req.method == "POST") return room_action(req, id, action);
                return HttpResponse::json(405, sup_json_error("method or action not allowed"));
            }
        }

        if (req.method == "GET" && (path == "/" || path == "/health")) {
            Value root = Value::make_object();
            root["service"] = Value::make_string("crumblt-supervisor");
            root["status"] = Value::make_string("ok");
            root["idle_timeout_seconds"] = Value::make_integer(cfg_.idle_timeout_seconds);
            root["max_upload_bytes"] = Value::make_unsigned(cfg_.max_upload_bytes);
            root["active_tunnels"] = Value::make_unsigned(
                static_cast<uint64_t>(active_tunnels_->load()));
            root["max_tunnels"] = Value::make_unsigned(static_cast<uint64_t>(cfg_.max_tunnels));
            root["tunnel_idle_timeout_seconds"] = Value::make_integer(cfg_.tunnel_idle_timeout_seconds);
            return HttpResponse::json(200, root.dump());
        }

        if (path == "/rooms") {
            if (req.method != "GET") return HttpResponse::json(405, sup_json_error("method not allowed"));
            HttpResponse deny2; crumblt::auth::TokenRecord rec2; bool authed = true; { crumblt::auth::TokenRecord vrec; HttpResponse vdeny; authed = require_valid_token(req, vdeny, vrec); if (authed) rec2 = vrec; }
            (void)deny2;
            Value arr = Value::make_array();
            for (const auto& [id, room] : rooms_) {
                Value item = (authed && crumblt::auth::can_inspect_room(rec2, room.uploaded_by))
                    ? room_to_json(room) : room_public_json(room);
                // Receipts are bound to the room's uploader; return one only to
                // that exact supervisor identity so sync can refresh a listing.
                if (authed && rec2.user_id == room.uploaded_by) {
                    const std::string receipt = publish_receipt_for(room);
                    if (!receipt.empty()) item["publish_receipt"] = Value::make_string(receipt);
                }
                arr.push_back(std::move(item));
            }
            return HttpResponse::json(200, arr.dump());
        }

        if (path == "/rooms/upload") {
            if (req.method != "POST") return HttpResponse::json(405, sup_json_error("method not allowed"));
            HttpResponse deny; if (!require_scope(req, crumblt::auth::kScopeUpload, deny)) return deny;
            return Supervisor::handle_upload(req);
        }

        if (path.rfind("/rooms/", 0) == 0) {
            const std::string rest = path.substr(7);
            const size_t slash = rest.find('/');
            if (slash != std::string::npos) {
                const std::string id = rest.substr(0, slash);
                const std::string action = rest.substr(slash + 1);
                if (!crumblt::sup_main::is_valid_room_id(id)) {
                    return HttpResponse::json(400, sup_json_error("invalid room id"));
                }
                if (!path_is_inside_rooms(room_dir(id))) {
                    return HttpResponse::json(400, sup_json_error("invalid room path"));
                }
                if ((action == "spawn" || action == "stop" || action == "delete") && req.method == "POST") return room_action(req, id, action);
                if ((action == "status" || action == "play-receipt") && req.method == "GET") return room_action(req, id, action);
                return HttpResponse::json(405, sup_json_error("method or action not allowed"));
            }
            const std::string id = rest;
            if (!crumblt::sup_main::is_valid_room_id(id)) {
                return HttpResponse::json(400, sup_json_error("invalid room id"));
            }
            if (req.method != "GET") return HttpResponse::json(405, sup_json_error("method not allowed"));
            auto it = rooms_.find(id);
            if (it == rooms_.end()) return HttpResponse::json(404, sup_json_error("room not found"));
            return room_action(req, id, "");
        }

        return HttpResponse::json(404, sup_json_error("not found"));
    }

    HttpResponse Supervisor::handle_upload(const HttpRequest& req) {
        const std::string ip = req.remote_ip.empty() ? "unknown" : req.remote_ip;
        std::string uploader = uploader_from_request(req);
        { crumblt::auth::TokenRecord rec; std::string tok = presented_bearer(req); bool ok=false; { std::lock_guard<std::mutex> lk(tokens_mutex_); ok = crumblt::auth::authorize(tokens_, tok, crumblt::auth::kScopeUpload, crumblt::io::unix_now_seconds(), &rec); } if (ok && !rec.user_id.empty()) uploader = crumblt::io::sanitize_display_name(rec.user_id, "anonymous"); }
        const std::string content_type = req.header("content-type");
        const std::string lower_ct = crumblt::io::ascii_lower(content_type);

        // Per-IP upload rate limit. Count every admitted upload attempt,
        // including ones that fail later validation, multipart parsing, or
        // storage, so rejected probes cannot bypass the limiter.
        const int64_t now = crumblt::io::unix_now_seconds();
        if (!check_rate_limit(upload_history_, ip, cfg_.upload_rate_limit,
                              cfg_.upload_rate_window_seconds, now)) {
            audit("upload_rejected", "", uploader, ip, "reason=rate_limited");
            return HttpResponse::json(429, sup_json_error("upload rate limit exceeded for this IP"));
        }

        std::string json_text = req.body;
        std::string filename;
        const std::string header_filename = !req.header("x-room-filename").empty()
            ? req.header("x-room-filename")
            : (!req.header("x-filename").empty() ? req.header("x-filename")
                                                  : req.header("x-upload-filename"));
        const std::string query_filename = !req.query_param("filename").empty()
            ? req.query_param("filename") : req.query_param("name");
        std::string explicit_filename = !header_filename.empty() ? header_filename : query_filename;

        if (lower_ct.rfind("multipart/form-data", 0) == 0) {
            std::vector<crumblt::sup_main::MultipartPart> parts;
            std::string error;
            if (!crumblt::sup_main::parse_multipart(content_type, req.body, parts, error)) {
                audit("upload_rejected", "", uploader, ip, "reason=multipart_error detail=\"" + error + "\"");
                return HttpResponse::json(400, sup_json_error(error));
            }
            bool found = false;
            for (const auto& part : parts) {
                if (!part.filename.empty() || part.name == "file" || part.name == "room" || part.name == "room.json") {
                    json_text = part.content;
                    if (!part.filename.empty()) filename = part.filename;
                    found = true;
                    break;
                }
            }
            if (!found && parts.size() == 1) {
                json_text = parts[0].content;
                filename = parts[0].filename;
                found = true;
            }
            if (!found) {
                audit("upload_rejected", "", uploader, ip, "reason=multipart_missing_file");
                return HttpResponse::json(400, sup_json_error("multipart upload is missing a file part"));
            }
        }

        if (explicit_filename.empty()) explicit_filename = filename;
        if (!explicit_filename.empty() && !crumblt::sup_main::is_safe_filename(explicit_filename)) {
            audit("upload_rejected", "", uploader, ip,
                  "reason=unsafe_filename filename=\"" + explicit_filename + "\"");
            return HttpResponse::json(400, sup_json_error("unsafe filename: path traversal or invalid characters are not allowed"));
        }
        if (explicit_filename.empty()) explicit_filename = "upload.json";

        if (rooms_.size() >= cfg_.max_rooms) {
            audit("upload_rejected", "", uploader, ip, "reason=max_rooms");
            return HttpResponse::json(507, sup_json_error("room limit reached (" + std::to_string(cfg_.max_rooms) + ")"));
        }

        const size_t usage = directory_usage_bytes();
        if (usage + json_text.size() > cfg_.disk_quota_bytes) {
            audit("upload_rejected", "", uploader, ip, "reason=disk_quota");
            return HttpResponse::json(507, sup_json_error("disk quota exceeded"));
        }

        std::string validation_error;
        crumblt::room::RoomSummary summary;
        if (!crumblt::room::validate_room_json(json_text, validation_error, &summary)) {
            audit("upload_rejected", "", uploader, ip,
                  "reason=invalid_json filename=\"" + explicit_filename + "\" error=\"" + validation_error + "\"");
            return HttpResponse::json(400, sup_json_error("invalid room JSON: " + validation_error));
        }

        std::string id;
        for (int attempt = 0; attempt < 32; ++attempt) {
            const std::string suffix = sup_random_hex(8);
            if (suffix.empty()) break;
            id = "room_" + std::to_string(now) + "_" + suffix;
            if (!rooms_.count(id) && !fs::exists(room_dir(id))) break;
            id.clear();
        }
        if (id.empty()) {
            audit("upload_rejected", "", uploader, ip, "reason=id_generation_failed");
            return HttpResponse::json(500, sup_json_error("could not allocate a room id"));
        }

        const fs::path dir = room_dir(id);
        std::string write_error;
        if (!crumblt::io::ensure_directory(dir, &write_error)) {
            audit("upload_rejected", id, uploader, ip, "reason=storage_error");
            return HttpResponse::json(500, sup_json_error(write_error));
        }
        if (!crumblt::io::atomic_write_file(dir / "room.json", json_text, &write_error) ||
            !crumblt::io::atomic_write_file(dir / "state.json", json_text, &write_error)) {
            std::error_code ec;
            fs::remove_all(dir, ec);
            audit("upload_rejected", id, uploader, ip, "reason=storage_error detail=\"" + write_error + "\"");
            return HttpResponse::json(500, sup_json_error("could not store room: " + write_error));
        }
        // room.json + state.json both hold the validated JSON.
        if (usage_cache_at_ > 0) usage_cache_bytes_ += json_text.size() * 2;

        crumblt::sup_main::RoomRecord room;
        room.id = id;
        room.name = crumblt::io::sanitize_display_name(summary.room_name, explicit_filename);
        room.uploaded_by = uploader;
        room.uploaded_ip = ip;
        room.uploaded_at = crumblt::io::utc_now_iso8601();
        room.last_active = room.uploaded_at;
        room.status = "uploaded";
        room.max_occupants = summary.max_occupants ? summary.max_occupants : 64;
        rooms_[id] = std::move(room);
        Supervisor::mark_dirty();
        Supervisor::persist_registry();

        // Keep the filename visible in the audit trail without ever using it
        // as a filesystem path (room ids are generated above).
        audit("upload", id, uploader, ip,
              "filename=\"" + explicit_filename + "\" bytes=" + std::to_string(json_text.size()) +
              " entities=" + std::to_string(summary.entity_count) +
              " name=\"" + rooms_[id].name + "\"");

        Value response = room_to_json(rooms_[id]);
        response["room_id"] = Value::make_string(id);
        response["uploaded"] = Value::make_bool(true);
        const std::string receipt = publish_receipt_for(rooms_[id]);
        if (!receipt.empty()) response["publish_receipt"] = Value::make_string(receipt);
        return HttpResponse::json(201, response.dump(2));
    }

    uint16_t Supervisor::choose_free_port() {
        std::set<uint16_t> used;
        for (const auto& [id, room] : rooms_) {
            if (room.child.running && room.port != 0) used.insert(room.port);
        }
        for (int attempt = 0; attempt < 128; ++attempt) {
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr.sin_port = 0;
#ifdef _WIN32
            SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (sock == INVALID_SOCKET) continue;
#else
            int sock = socket(AF_INET, SOCK_STREAM, 0);
            if (sock < 0) continue;
#endif
            uint16_t port = 0;
            if (bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
                sockaddr_in bound{};
                socklen_t len = sizeof(bound);
                if (getsockname(sock, reinterpret_cast<sockaddr*>(&bound), &len) == 0) {
                    port = ntohs(bound.sin_port);
                }
            }
#ifdef _WIN32
            closesocket(sock);
#else
            close(sock);
#endif
            if (port != 0 && !used.count(port)) return port;
        }
        return 0;
    }

    std::string Supervisor::quarantine_reason_path(const fs::path& dir) const {
        return (dir / "reason.txt").generic_string();
    }

    fs::path Supervisor::quarantine_existing_dir(const std::string& id, const std::string& reason, bool move_files) {
        const fs::path source = room_dir(id);
        const fs::path target = quarantine_dir_ / (id + "_" + std::to_string(crumblt::io::unix_now_seconds()) +
                                                   (move_files ? "" : "_copy"));
        std::error_code ec;
        fs::create_directories(target, ec);
        if (fs::is_directory(source, ec)) {
            if (move_files) {
                fs::rename(source, target, ec);
                if (ec) {
                    ec.clear();
                    fs::copy(source, target, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
                    std::error_code rec;
                    fs::remove_all(source, rec);
                }
            } else {
                fs::copy(source, target, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
            }
        }
        std::ofstream out(target / "reason.txt", std::ios::trunc);
        out << "room: " << id << "\nreason: " << reason << "\ntime: "
            << crumblt::io::utc_now_iso8601() << "\n";
        return target;
    }

    HttpResponse Supervisor::handle_spawn(const std::string& id) {
        auto it = rooms_.find(id);
        if (it == rooms_.end()) return HttpResponse::json(404, sup_json_error("room not found"));
        crumblt::sup_main::RoomRecord& room = it->second;
        if (room.quarantined) {
            return HttpResponse::json(409, sup_json_error("room is quarantined"));
        }
        if (room.child.running) {
            return HttpResponse::json(409, sup_json_error("room is already running"));
        }
        const fs::path dir = room_dir(id);
        std::string body;
        if (!crumblt::io::read_file(dir / "room.json", body)) {
            return HttpResponse::json(422, sup_json_error("room.json is missing"));
        }
        std::string validation_error;
        crumblt::room::RoomSummary summary;
        if (!crumblt::room::validate_room_json(body, validation_error, &summary)) {
            const fs::path qdir = quarantine_existing_dir(id, "invalid room.json at spawn: " + validation_error, true);
            room.faulted = true;
            room.status = "faulted";
            room.quarantined = true;
            room.quarantine_dir = qdir.generic_string();
            room.last_active = crumblt::io::utc_now_iso8601();
            Supervisor::mark_dirty();
            Supervisor::persist_registry();
            audit("quarantine", id, room.uploaded_by, room.uploaded_ip,
                  "reason=invalid_room_json detail=\"" + validation_error + "\"");
            return HttpResponse::json(422, sup_json_error("invalid room JSON: " + validation_error));
        }
        room.name = crumblt::io::sanitize_display_name(summary.room_name, "Untitled Room");
        room.max_occupants = summary.max_occupants ? summary.max_occupants : 64;

        std::error_code ec;
        if (!fs::is_regular_file(server_bin_, ec)) {
            const std::string msg = "crumblt-server executable not found: " + server_bin_.generic_string();
            audit("spawn_failed", id, room.uploaded_by, "", "reason=\"" + msg + "\"");
            return HttpResponse::json(500, sup_json_error(msg));
        }

        const uint16_t port = choose_free_port();
        if (port == 0) {
            room.status = "faulted";
            room.faulted = true;
            room.last_active = crumblt::io::utc_now_iso8601();
            Supervisor::mark_dirty();
            Supervisor::persist_registry();
            audit("spawn_failed", id, room.uploaded_by, "", "reason=no_free_port");
            return HttpResponse::json(500, sup_json_error("could not allocate a loopback port for room process"));
        }
        std::vector<std::string> args = {
            "--room", id,
            "--rooms-dir", rooms_dir_.generic_string(),
            "--bind", crumblt::io::kLoopbackHost,
            "--port", std::to_string(port),
            "--idle-timeout", std::to_string(cfg_.idle_timeout_seconds),
            "--tokens-file", tokens_path_.generic_string()
        };
        const fs::path log_path = dir / "server.log";
        std::string spawn_error;
        if (!crumblt::sup::spawn_child(server_bin_, args, fs::current_path(), log_path,
                                       cfg_.memory_limit_mb, cfg_.cpu_rate_percent,
                                       room.child, spawn_error)) {
            room.status = "faulted";
            room.faulted = true;
            room.last_active = crumblt::io::utc_now_iso8601();
            Supervisor::mark_dirty();
            Supervisor::persist_registry();
            audit("spawn_failed", id, room.uploaded_by, "", "reason=\"" + spawn_error + "\"");
            return HttpResponse::json(500, sup_json_error("failed to spawn room process: " + spawn_error));
        }

        room.status = "starting";
        room.faulted = false;
        room.stop_requested = false;
        room.port = port;
        room.players = 0;
        room.last_player_left_at = 0;
        room.server_tunnels = 0;
        room.spawned_unix = crumblt::io::unix_now_seconds();
        room.last_status_poll_ms = 0;
        room.last_status_tick = 0;
        // Drop the previous process's status snapshot so a freshly spawned
        // room cannot inherit a stale last_player_left_at and be stopped
        // immediately by the idle watchdog.
        std::error_code stale_ec;
        fs::remove(dir / "status.json", stale_ec);
        room.last_active = crumblt::io::utc_now_iso8601();
        Supervisor::mark_dirty();
        Supervisor::persist_registry();
        audit("spawn", id, room.uploaded_by, "",
              "pid=" + std::to_string(room.child.pid) + " port=" + std::to_string(port) +
              " server_bin=" + server_bin_.generic_string());
        Value response = room_to_json(room);
        response["room_id"] = Value::make_string(id);
        response["pid"] = Value::make_integer(room.child.pid);
        return HttpResponse::json(200, response.dump(2));
    }

    HttpResponse Supervisor::handle_stop(const std::string& id) {
        auto it = rooms_.find(id);
        if (it == rooms_.end()) return HttpResponse::json(404, sup_json_error("room not found"));
        crumblt::sup_main::RoomRecord& room = it->second;
        if (!room.child.running) {
            room.status = room.faulted ? "faulted" : "inactive";
            room.port = 0;
            room.players = 0;
            return HttpResponse::json(200, room_to_json(room).dump(2));
        }
        Supervisor::request_stop(room, "manual_stop");
        return HttpResponse::json(200, room_to_json(room).dump(2));
    }

    void Supervisor::request_stop(crumblt::sup_main::RoomRecord& room, const std::string& reason) {
        if (!room.child.running || room.stop_requested) return;
        room.stop_requested = true;
        room.stop_requested_ms = sup_now_ms();
        room.status = "stopping";
        const bool sent = crumblt::sup::write_child_stdin(room.child, "quit\n");
        audit("stop_requested", room.id, room.uploaded_by, "",
              "reason=" + reason + " stdin=" + (sent ? "ok" : "failed") +
              " pid=" + std::to_string(room.child.pid));
        Supervisor::mark_dirty();
    }

    void Supervisor::poll_status(crumblt::sup_main::RoomRecord& room) {
        const int64_t now = sup_now_ms();
        if (now - room.last_status_poll_ms < 400) return;
        room.last_status_poll_ms = now;
        std::string text;
        if (!crumblt::io::read_file(room_dir(room.id) / "status.json", text)) return;
        Value root;
        std::string error;
        if (!Value::parse(text, root, error) || !root.is_object()) return;
        const uint32_t new_players = static_cast<uint32_t>(root["players"].as_uint64(room.players));
        const uint32_t new_max = static_cast<uint32_t>(root["max_occupants"].as_uint64(room.max_occupants));
        const uint64_t new_tick = root["tick"].as_uint64(room.last_status_tick);
        const int64_t left_at = root["last_player_left_at"].as_int64(room.last_player_left_at);
        const uint32_t new_server_tunnels = static_cast<uint32_t>(
            root["connected_tunnels"].as_uint64(room.server_tunnels));
        if (new_server_tunnels != room.server_tunnels) {
            room.server_tunnels = new_server_tunnels;
        }
        bool changed = false;
        if (new_players != room.players) {
            if (new_players == 0 && room.players > 0) {
                room.last_player_left_at = left_at > 0 ? left_at : crumblt::io::unix_now_seconds();
                audit("room_empty", room.id, "", "", "players=0");
            } else if (new_players > 0) {
                room.last_player_left_at = 0;
                if (room.players == 0) audit("room_occupied", room.id, "", "", "players=" + std::to_string(new_players));
            }
            room.players = new_players;
            changed = true;
        }
        if (new_max != 0 && new_max != room.max_occupants) {
            room.max_occupants = new_max;
        }
        if (left_at > 0 && room.players == 0) {
            room.last_player_left_at = left_at;
        }
        if (new_tick != room.last_status_tick) {
            room.last_status_tick = new_tick;
            if (new_players > 0) {
                room.last_active = crumblt::io::utc_now_iso8601();
                changed = true;
            }
        }
        if (!room.stop_requested && room.faulted == false) {
            const std::string state = root["status"].as_string();
            if (state == "idle") room.status = "idle";
            else if (state == "running") room.status = "running";
        }
        if (changed) mark_dirty();
    }

    void Supervisor::poll_children() {
        for (auto& [id, room] : rooms_) {
            if (!room.child.running) continue;
            if (room.stop_requested && room.stop_requested_ms > 0 &&
                sup_now_ms() - room.stop_requested_ms > 8000) {
                audit("stop_force", id, room.uploaded_by, "", "pid=" + std::to_string(room.child.pid));
                crumblt::sup::terminate_child(room.child, true);
            }
            poll_status(room);
            if (crumblt::sup::child_running(room.child)) continue;

            const int exit_code = room.child.exit_code;
            const bool expected_stop = room.stop_requested;
            room.port = 0;
            room.players = 0;
            room.server_tunnels = 0;
            room.last_active = crumblt::io::utc_now_iso8601();
            if (expected_stop || exit_code == 0) {
                const bool idle_exit = !expected_stop;
                room.status = "inactive";
                room.faulted = false;
                room.stop_requested = false;
                if (idle_exit) {
                    audit("idle_exit", id, room.uploaded_by, "",
                          "exit_code=" + std::to_string(exit_code) + " idle_timeout=" +
                          std::to_string(cfg_.idle_timeout_seconds) + "s");
                } else {
                    audit("stopped", id, room.uploaded_by, "",
                          "exit_code=" + std::to_string(exit_code));
                }
            } else {
                room.status = "faulted";
                room.faulted = true;
                room.stop_requested = false;
                const int64_t now = crumblt::io::unix_now_seconds();
                if (room.last_crash_unix > 0 && now - room.last_crash_unix <= 300) {
                    room.crash_count += 1;
                } else {
                    room.crash_count = 1;
                }
                room.last_crash_unix = now;
                const bool move_files = room.crash_count >= 2;
                const fs::path qdir = quarantine_existing_dir(
                    id, "room process exited unexpectedly with code " + std::to_string(exit_code) +
                    " (crash #" + std::to_string(room.crash_count) + ")", move_files);
                room.quarantine_dir = qdir.generic_string();
                if (move_files) room.quarantined = true;
                audit("faulted", id, room.uploaded_by, "",
                      "exit_code=" + std::to_string(exit_code) +
                      " crash_count=" + std::to_string(room.crash_count) +
                      " quarantine=\"" + room.quarantine_dir + "\"");
            }
            crumblt::sup::close_child(room.child);
            Supervisor::mark_dirty();
            Supervisor::persist_registry();
        }
    }


    void Supervisor::enforce_punishments() {
        // Mid-session punishment kick. Every ~30s (called from run()),
        // re-check each account user (sb- id) with a live room
        // tunnel against Supabase via punishment_for_supervisor_user
        // (anon key; the supervisor holds bearers, not Supabase JWTs,
        // so lookup is keyed by the derived sb- id). Punished users
        // get their tokens revoked and their live tunnel sockets
        // shut down, so the forward thread ends and the room server
        // sees a disconnect. Supabase failures fail OPEN (outage
        // must not kick everyone). Owners/guests exempt.
        // Snapshot live sb- users (device/guest ids are not sb- and
        // are never punished; owners are exempt).
        std::map<std::string, std::vector<LiveTunnel>> snapshot;
        {
            std::lock_guard<std::mutex> lk(tunnels_mutex_);
            for (const auto& [user, tunnels] : *live_tunnels_) {
                if (user.rfind("sb-", 0) != 0) continue;
                if (sup_owner_allowlisted(cfg_, user, "")) continue;
                snapshot[user] = tunnels;
            }
        }
        if (snapshot.empty()) return;
        crumblt::supabase::Config scfg{cfg_.supabase_url, cfg_.supabase_anon_key};
        if (scfg.url.empty() || scfg.anon_key.empty()) return;
        for (const auto& [user, tunnels] : snapshot) {
            std::string p_kind, p_expires, p_err;
            std::string proof;
            if (!cfg_.publish_receipt_secret.empty()) {
                proof = crumblt::crypto::hmac_sha256_hex(
                    cfg_.publish_receipt_secret, "crumblt-punish-v1\n" + user);
            }
            bool punished = crumblt::supabase::punishment_for_supervisor_user(scfg, user, proof, p_kind, p_expires, p_err);
            if (!p_err.empty()) {
                audit("punishment_sweep_failed", "", user, "", "error=" + p_err);
                // Fall back to the last known state; never fail open for a
                // user whose most recent check said they were punished.
                auto cached = punishment_cache_.find(user);
                if (cached == punishment_cache_.end() || !cached->second) continue;
                punished = true;
                p_kind = "cached";
            } else {
                punishment_cache_[user] = punished;
            }
            if (!punished) continue;
            { std::lock_guard<std::mutex> lk(tokens_mutex_);
              const int rev = crumblt::auth::revoke_tokens_for_user(tokens_, user, crumblt::io::unix_now_seconds());
              if (rev > 0) { mark_tokens_dirty(); audit("account_tokens_revoked", "", user, "", "count=" + std::to_string(rev) + " reason=mid_session_punishment"); } }
            // Kick the live tunnels: shutdown wakes the forward select loop.
            audit("punishment_kick", "", user, "", "kind=" + p_kind + " tunnels=" + std::to_string(tunnels.size()));
            for (const auto& t : tunnels) {
                crumblt::sup_tunnel::shutdown_socket(t.client_socket);
            }
        }
    }

    void Supervisor::enforce_idle() {
        if (cfg_.idle_timeout_seconds <= 0) return;
        const int64_t now = crumblt::io::unix_now_seconds();
        for (auto& [id, room] : rooms_) {
            if (!room.child.running || room.stop_requested) continue;
            if (room.players != 0) continue;
            // Never run the idle timer while any tunnel is open, either on
            // the supervisor side or reported by the room process status.
            if (room.active_tunnels->load() != 0) continue;
            if (room.server_tunnels != 0) continue;
            if (room.last_player_left_at <= 0) continue;
            if (now - room.last_player_left_at >= cfg_.idle_timeout_seconds) {
                Supervisor::request_stop(room, "idle_timeout");
            }
        }
    }

    void Supervisor::shutdown() {
        for (auto& [id, room] : rooms_) {
            if (room.child.running) {
                Supervisor::request_stop(room, "supervisor_shutdown");
            }
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (std::chrono::steady_clock::now() < deadline) {
            bool any_running = false;
            for (auto& [id, room] : rooms_) {
                if (room.child.running) {
                    if (crumblt::sup::child_running(room.child)) any_running = true;
                    else {
                        room.port = 0;
                        room.players = 0;
                        room.status = room.faulted ? "faulted" : "inactive";
                        room.stop_requested = false;
                        crumblt::sup::close_child(room.child);
                    }
                }
            }
            if (!any_running) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        for (auto& [id, room] : rooms_) {
            if (room.child.running) {
                crumblt::sup::terminate_child(room.child, true);
                room.port = 0;
                room.players = 0;
                room.status = "inactive";
                room.stop_requested = false;
                crumblt::sup::close_child(room.child);
            }
        }
        Supervisor::persist_registry();
        Supervisor::persist_tokens();
        server_.stop();
        audit("supervisor_stop", "", "", "", "rooms=" + std::to_string(rooms_.size()));
    }
} // namespace crumblt::supervisor_app
