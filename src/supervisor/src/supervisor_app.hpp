#pragma once
#include "http_server.hpp"
#include "process.hpp"
#include "tunnel.hpp"
#include "supervisor_main_helpers.hpp"
#include "crumblt/core/auth.hpp"
#include "crumblt/core/tokens.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/json.hpp"
#include <atomic>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
namespace fs = std::filesystem;
using crumblt::json::Value;
using crumblt::sup::HttpRequest;
using crumblt::sup::HttpResponse;
using crumblt::sup::HttpServer;
namespace crumblt::supervisor_app {
class Supervisor {
public:
    explicit Supervisor(crumblt::sup_main::Config config);
    bool initialize(std::string& error);
    void run();
    // Bound listener port after initialize() (useful when configured with 0).
    uint16_t bound_port() const { return server_.bound_port(); }
    static void set_argv0(const char* argv0);
    static void request_stop();
    static bool stop_requested();
private:
    static inline const char* g_exe_argv0{"crumblt-supervisor"};
    crumblt::sup_main::Config cfg_;
    std::string exe_dir_;
    fs::path rooms_dir_;
    fs::path quarantine_dir_;
    fs::path registry_path_;
    fs::path log_path_;
    fs::path server_bin_;
    HttpServer server_;
    std::map<std::string, crumblt::sup_main::RoomRecord> rooms_;
    std::map<std::string, std::deque<int64_t>> upload_history_;
    std::map<std::string, std::deque<int64_t>> device_mint_history_;
    // Last known punishment state per account user_id (sb-...), used to keep
    // bans enforced when a Supabase check errors instead of failing open.
    std::map<std::string, bool> punishment_cache_;
    size_t usage_cache_bytes_{0};
    int64_t usage_cache_at_{0};
    std::shared_ptr<crumblt::sup_tunnel::AuditSink> audit_sink_{std::make_shared<crumblt::sup_tunnel::AuditSink>()};
    std::shared_ptr<std::atomic<size_t>> active_tunnels_{std::make_shared<std::atomic<size_t>>(0)};
    std::shared_ptr<crumblt::sup_tunnel::TunnelIpTracker> ip_tunnels_{std::make_shared<crumblt::sup_tunnel::TunnelIpTracker>()};
    bool registry_dirty_{false};
    crumblt::auth::TokenStore tokens_;
    fs::path tokens_path_;
    std::mutex tokens_mutex_;
    std::atomic<bool> tokens_dirty_{false};
    // Live room tunnels by token user_id (account sb- ids and device
    // ids), for the mid-session punishment kick. Entries are added
    // at WebSocket upgrade and removed when the forward thread ends.
    struct LiveTunnel { crumblt::sup_tunnel::sup_socket_t client_socket; std::string room_id; };
    std::mutex tunnels_mutex_;
    std::shared_ptr<std::map<std::string, std::vector<LiveTunnel>>> live_tunnels_{
        std::make_shared<std::map<std::string, std::vector<LiveTunnel>>>()};

public:

private:
        void audit(const std::string& event, const std::string& room_id,
               const std::string& uploader, const std::string& ip,
               const std::string& detail) ;
        fs::path room_dir(const std::string& id) const ;
        bool path_is_inside_rooms(const fs::path& candidate) const ;
        Value room_to_json(const crumblt::sup_main::RoomRecord& room) const ;
        std::string publish_receipt_for(const crumblt::sup_main::RoomRecord& room) const ;
        std::string play_receipt_for(const std::string& room_id, const std::string& supervisor_user_id, int64_t issued_at) const ;
        void mark_dirty() ;
        bool persist_registry() ;
        void apply_record_from_json(const Value& obj) ;
        void refresh_record_from_room_json(crumblt::sup_main::RoomRecord& room) ;
        bool load_registry(std::string& error) ;
        void refresh_room_record(crumblt::sup_main::RoomRecord& room) ;
        std::string uploader_from_request(const HttpRequest& req) const ;
        size_t directory_usage_bytes() ;
        bool init_tokens(std::string& error) ;
        void persist_tokens() ;
        void mark_tokens_dirty() ;
        bool check_rate_limit(std::map<std::string, std::deque<int64_t>>& history,
                              const std::string& key, int limit, int64_t window,
                              int64_t now) ;
        std::string presented_bearer(const HttpRequest& req) const ;
        bool require_scope(const HttpRequest& req, const std::string& scope, HttpResponse& out,
                       crumblt::auth::TokenRecord* matched = nullptr) ;
        bool require_any_valid(const HttpRequest& req, HttpResponse& out, crumblt::auth::TokenRecord* matched = nullptr) ;
        // Validates any non-empty scope presence (empty scope) and returns the
        // matched record; used by spawn/takedown/inspect gates.
        bool require_valid_token(const HttpRequest& req, HttpResponse& out, crumblt::auth::TokenRecord& matched) ;
        bool can_take_down(const HttpRequest& req, const std::string& room_id, HttpResponse& out) ;
        bool can_stop(const HttpRequest& req, const std::string& room_id, HttpResponse& out) ;
        HttpResponse room_action(const HttpRequest& req, const std::string& id, const std::string& action) ;
        Value room_public_json(const crumblt::sup_main::RoomRecord& room) const ;
        HttpResponse handle_health_redacted() const ;
        HttpResponse handle_delete_room(const std::string& id) ;
        bool handle_tunnel(const HttpRequest& req, uintptr_t socket_handle,
                       const std::string& initial_bytes, HttpResponse& error) ;
        HttpResponse handle_request(const HttpRequest& req) ;
        HttpResponse handle_upload(const HttpRequest& req) ;
        uint16_t choose_free_port() ;
        std::string quarantine_reason_path(const fs::path& dir) const ;
        fs::path quarantine_existing_dir(const std::string& id, const std::string& reason, bool move_files) ;
        HttpResponse handle_spawn(const std::string& id) ;
        HttpResponse handle_stop(const std::string& id) ;
        void request_stop(crumblt::sup_main::RoomRecord& room, const std::string& reason) ;
        void poll_status(crumblt::sup_main::RoomRecord& room) ;
        void poll_children() ;
        void enforce_idle() ;
        // Periodic re-check: any connected account user who has been
        // banned/suspended since login gets their room tunnels shut
        // down (and their tokens revoked), so a punishment applied
        // mid-session kicks them out of live rooms too.
        void enforce_punishments() ;
        void shutdown() ;
};
} // namespace crumblt::supervisor_app
