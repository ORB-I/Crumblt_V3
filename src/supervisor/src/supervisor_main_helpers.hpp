#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>
#include <memory>
#include <atomic>
#include "process.hpp"
#include "crumblt/core/io.hpp"
namespace crumblt::sup_main {
struct Config {
    std::string bind_host{crumblt::io::kLoopbackHost};
    uint16_t port{crumblt::io::kDefaultSupervisorPort};
    std::filesystem::path rooms_dir{"rooms"};
    std::filesystem::path server_bin;
    size_t max_rooms{32};
    size_t max_upload_bytes{100u * 1024u * 1024u};
    size_t disk_quota_bytes{1024ull * 1024ull * 1024ull};
    int upload_rate_limit{10};
    int upload_rate_window_seconds{60};
    int64_t idle_timeout_seconds{30 * 60};
    int memory_limit_mb{512};
    int cpu_rate_percent{50};
    size_t max_tunnels{64};
    size_t max_tunnels_per_ip{8};
    size_t max_tunnels_per_room{16};
    int64_t tunnel_idle_timeout_seconds{300};
    bool show_help{false};
    bool auth_enabled{true};
    int64_t admin_token_ttl_seconds{0};
    // Device identities persist across relaunches, so their token is
    // non-expiring by default (0); owners may opt into a positive TTL.
    int64_t join_token_ttl_seconds{0};
    int64_t account_token_ttl_seconds{7 * 24 * 3600}; // verified accounts: 7d bearer
    // Verified account bridge: when supabase_url + supabase_anon_key are
    // set, POST /api/v1/auth/account verifies the caller's Supabase
    // access token server-side. Identities in owner_allowlist (derived
    // supervisor ids like "sb-..." and/or raw profile UUIDs) receive
    // owner-tier tokens; everyone else verified receives user tier.
    // The allowlist is host-local config only (env or file) - never
    // shipped to the client, never exposed over the API, never in argv.
    std::string supabase_url;
    std::string supabase_anon_key;
    std::vector<std::string> owner_allowlist;
    // Optional operator secret for X-Admin-Secret on /api/v1/admin/token.
    // Loaded from CRUMBLT_ADMIN_API_SECRET or --admin-secret-file; never
    // logged, echoed, or passed on the command line by helper scripts.
    std::string admin_api_secret;
    // Optional HMAC key (64 lowercase hex chars) used to sign short-lived
    // publish receipts that Supabase verifies before linking a supervisor
    // room to a website listing. Loaded from CRUMBLT_PUBLISH_RECEIPT_SECRET
    // or --publish-receipt-secret-file; never logged or echoed.
    std::string publish_receipt_secret;
    // Browser origins allowed to call the API cross-origin (CORS). The
    // website admin Servers pane mints a verified account token with the
    // user's Supabase access token and inspects/stops rooms. Same-origin
    // requests, native clients and every other origin keep working exactly
    // as before (unknown origins are still rejected with 403).
    std::vector<std::string> cors_origins{
        "https://crumblt.com",
        "https://www.crumblt.com",
        "http://localhost:3000",
        "http://127.0.0.1:3000",
    };
};
struct RoomRecord {
    std::string id; std::string name; std::string uploaded_by{"anonymous"}; std::string uploaded_ip; std::string uploaded_at; std::string last_active; std::string status{"uploaded"};
    bool faulted{false}; bool quarantined{false}; bool stop_requested{false};
    uint32_t players{0}; uint32_t max_occupants{64}; uint16_t port{0};
    int64_t last_player_left_at{0}; int64_t spawned_unix{0}; int64_t stop_requested_ms{0}; int64_t last_status_poll_ms{0}; int64_t last_crash_unix{0};
    int crash_count{0}; uint64_t last_status_tick{0}; uint32_t server_tunnels{0};
    std::shared_ptr<std::atomic<uint32_t>> active_tunnels{std::make_shared<std::atomic<uint32_t>>(0)};
    std::string quarantine_dir; crumblt::sup::ChildProcess child;
};
struct MultipartPart { std::string name; std::string filename; std::string content; };
bool is_valid_room_id(const std::string& id);
bool is_safe_filename(const std::string& name);
bool is_valid_ws_key(const std::string& key);
bool parse_multipart(const std::string& content_type, const std::string& body, std::vector<MultipartPart>& parts, std::string& error);
std::string current_executable_dir(const char* argv0);
std::filesystem::path discover_server_binary(const Config& cfg, const std::filesystem::path& exe_dir);
bool parse_memory_or_rate(const std::string& text, int& out);
void print_usage();
} // namespace crumblt::sup_main
