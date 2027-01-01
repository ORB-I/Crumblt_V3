#include "http_server.hpp"
#include "crumblt/core/auth.hpp"
#include "crumblt/core/tokens.hpp"
#include "crumblt/core/sha256.hpp"
#include "process.hpp"
#include "tunnel.hpp"
#include "supervisor_main_helpers.hpp"
#include "supervisor_app.hpp"
using crumblt::supervisor_app::Supervisor;

#include "crumblt/core/http_client.hpp"
#include "crumblt/core/identity.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/json.hpp"
#include "crumblt/core/room_schema.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using crumblt::json::Value;
using crumblt::sup::HttpRequest;
using crumblt::sup::HttpResponse;
using crumblt::sup::HttpServer;

namespace {


void signal_handler(int) {
    crumblt::supervisor_app::Supervisor::request_stop();
}

void append_owner_ids(const std::string& text, std::vector<std::string>& out) {
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = start;
        while (end < text.size() && text[end] != ',' && text[end] != ';' &&
               text[end] != '\r' && text[end] != '\n') {
            ++end;
        }
        std::string item = crumblt::io::trim_copy(text.substr(start, end - start));
        if (!item.empty()) out.push_back(std::move(item));
        if (end >= text.size()) break;
        start = end + 1;
    }
}

bool read_text_file_bounded(const fs::path& path, std::string& out) {
    out.clear();
    std::string read_error;
    if (!crumblt::io::read_file(path.generic_string(), out, &read_error, 64u * 1024u)) return false;
    return true;
}

bool is_publish_receipt_secret(const std::string& s) {
    if (s.size() != 64) return false;
    for (unsigned char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}







} // namespace

int main(int argc, char* argv[]) {
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);
    Supervisor::set_argv0(argv[0]);

    int i = 1;
    crumblt::sup_main::Config cfg;
    if (const char* env_secret = std::getenv("CRUMBLT_ADMIN_API_SECRET")) {
        const std::string secret = crumblt::io::trim_copy(env_secret);
        if (!secret.empty()) cfg.admin_api_secret = secret;
    }
    if (const char* env_allow = std::getenv("CRUMBLT_OWNER_ALLOWLIST")) {
        append_owner_ids(env_allow, cfg.owner_allowlist);
    }
    if (const char* env_receipt = std::getenv("CRUMBLT_PUBLISH_RECEIPT_SECRET")) {
        const std::string secret = crumblt::io::trim_copy(env_receipt);
        if (!secret.empty()) {
            if (!is_publish_receipt_secret(secret)) {
                std::cerr << "[Supervisor] CRUMBLT_PUBLISH_RECEIPT_SECRET must be 64 lowercase hex characters\n";
                return 2;
            }
            cfg.publish_receipt_secret = secret;
        }
    }
    bool upload_bytes_explicit = false;
    auto need_value = [&](const char* flag) -> std::string {
        if (i + 1 >= argc) {
            std::cerr << "[Supervisor] Missing value for " << flag << "\n";
            crumblt::sup_main::print_usage();
            std::exit(2);
        }
        return argv[++i];
    };
    auto parse_u64 = [&](const char* flag, uint64_t max_value, uint64_t& out) -> bool {
        const std::string text = need_value(flag);
        if (text.empty()) { std::cerr << "[Supervisor] Invalid value for " << flag << ": (empty)\n"; return false; }
        uint64_t value = 0;
        for (char c : text) {
            if (c < '0' || c > '9') { std::cerr << "[Supervisor] Invalid value for " << flag << ": " << text << "\n"; return false; }
            const unsigned digit = static_cast<unsigned>(c - '0');
            if (value > (max_value - digit) / 10) { std::cerr << "[Supervisor] Value out of range for " << flag << ": " << text << "\n"; return false; }
            value = value * 10 + digit;
        }
        out = value; return true;
    };
    auto parse_i64 = [&](const char* flag, int64_t min_value, int64_t& out) -> bool {
        uint64_t v = 0;
        if (!parse_u64(flag, 2147483647ull, v)) return false;
        if (static_cast<int64_t>(v) < min_value) { std::cerr << "[Supervisor] Value out of range for " << flag << "\n"; return false; }
        out = static_cast<int64_t>(v); return true;
    };
    for (; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            cfg.show_help = true;
        } else if (arg == "--port") {
            uint64_t v = 0; if (!parse_u64("--port", 65535, v) || v == 0) return 2; cfg.port = static_cast<uint16_t>(v);
        } else if (arg == "--bind") {
            cfg.bind_host = need_value("--bind");
            if (cfg.bind_host.empty()) { std::cerr << "[Supervisor] Invalid --bind value\n"; return 2; }
        } else if (arg == "--rooms-dir") {
            cfg.rooms_dir = need_value("--rooms-dir");
        } else if (arg == "--server-bin") {
            cfg.server_bin = need_value("--server-bin");
        } else if (arg == "--max-rooms") {
            uint64_t v = 0; if (!parse_u64("--max-rooms", 1000000, v)) return 2; cfg.max_rooms = static_cast<size_t>(v);
        } else if (arg == "--max-upload-mb") {
            uint64_t v = 0; if (!parse_u64("--max-upload-mb", 102400, v)) return 2;
            cfg.max_upload_bytes = static_cast<size_t>(v) * 1024u * 1024u; upload_bytes_explicit = false;
        } else if (arg == "--max-upload-bytes") {
            uint64_t v = 0; if (!parse_u64("--max-upload-bytes", 1099511627776ull, v)) return 2;
            cfg.max_upload_bytes = static_cast<size_t>(v); upload_bytes_explicit = true;
        } else if (arg == "--disk-quota-mb") {
            uint64_t v = 0; if (!parse_u64("--disk-quota-mb", 1048576, v)) return 2;
            cfg.disk_quota_bytes = static_cast<size_t>(v) * 1024ull * 1024ull;
        } else if (arg == "--upload-rate-limit") {
            int64_t v = 0; if (!parse_i64("--upload-rate-limit", 0, v)) return 2; cfg.upload_rate_limit = static_cast<int>(v);
        } else if (arg == "--upload-rate-window") {
            int64_t v = 0; if (!parse_i64("--upload-rate-window", 1, v)) return 2; cfg.upload_rate_window_seconds = static_cast<int>(v);
        } else if (arg == "--idle-timeout") {
            int64_t seconds = 0;
            if (!crumblt::io::parse_duration(need_value("--idle-timeout"), seconds)) { std::cerr << "[Supervisor] Invalid --idle-timeout value\n"; return 2; }
            cfg.idle_timeout_seconds = seconds;
        } else if (arg == "--memory-limit-mb") {
            int value = 0;
            if (!crumblt::sup_main::parse_memory_or_rate(need_value("--memory-limit-mb"), value)) return 2;
            cfg.memory_limit_mb = value;
        } else if (arg == "--cpu-rate") {
            int value = 0;
            if (!crumblt::sup_main::parse_memory_or_rate(need_value("--cpu-rate"), value)) return 2;
            cfg.cpu_rate_percent = std::min(100, value);
        } else if (arg == "--max-tunnels") {
            uint64_t v = 0; if (!parse_u64("--max-tunnels", 100000, v)) return 2;
            cfg.max_tunnels = static_cast<size_t>(v); if (cfg.max_tunnels == 0) cfg.max_tunnels = 1;
        } else if (arg == "--max-tunnels-per-ip") {
            uint64_t v = 0; if (!parse_u64("--max-tunnels-per-ip", 100000, v)) return 2; cfg.max_tunnels_per_ip = static_cast<size_t>(v);
        } else if (arg == "--max-tunnels-per-room") {
            uint64_t v = 0; if (!parse_u64("--max-tunnels-per-room", 100000, v)) return 2; cfg.max_tunnels_per_room = static_cast<size_t>(v);
        } else if (arg == "--no-auth") {
            cfg.auth_enabled = false;
        } else if (arg == "--supabase-url") {
            cfg.supabase_url = crumblt::io::trim_copy(need_value("--supabase-url"));
        } else if (arg == "--supabase-anon-key") {
            cfg.supabase_anon_key = crumblt::io::trim_copy(need_value("--supabase-anon-key"));
        } else if (arg == "--owner-allowlist-file") {
            // Owner ids are host-local operator config. Read from a file
            // (never argv, logs, or repo defaults).
            const std::string path = need_value("--owner-allowlist-file");
            std::string text;
            if (!read_text_file_bounded(path, text)) {
                std::cerr << "[Supervisor] Could not read owner allowlist file: " << path << "\n";
                return 2;
            }
            cfg.owner_allowlist.clear();
            append_owner_ids(text, cfg.owner_allowlist);
        } else if (arg == "--admin-secret-file") {
            const std::string path = need_value("--admin-secret-file");
            std::string text;
            if (!read_text_file_bounded(path, text)) {
                std::cerr << "[Supervisor] Could not read admin secret file: " << path << "\n";
                return 2;
            }
            const std::string secret = crumblt::io::trim_copy(text);
            if (secret.empty()) {
                std::cerr << "[Supervisor] Admin secret file is empty: " << path << "\n";
                return 2;
            }
            cfg.admin_api_secret = secret;
        } else if (arg == "--publish-receipt-secret-file") {
            const std::string path = need_value("--publish-receipt-secret-file");
            std::string text;
            if (!read_text_file_bounded(path, text)) {
                std::cerr << "[Supervisor] Could not read publish receipt secret file: " << path << "\n";
                return 2;
            }
            const std::string secret = crumblt::io::trim_copy(text);
            if (!is_publish_receipt_secret(secret)) {
                std::cerr << "[Supervisor] Publish receipt secret file must contain 64 lowercase hex characters: " << path << "\n";
                return 2;
            }
            cfg.publish_receipt_secret = secret;
        } else if (arg == "--cors-origin") {
            // Repeatable or comma-separated extra browser origins allowed
            // to call the API cross-origin (defaults include crumblt.com
            // and local web dev). Pass "none" to clear the default list.
            std::string list = need_value("--cors-origin");
            if (crumblt::io::trim_copy(list) == "none") { cfg.cors_origins.clear(); continue; }
            size_t pos = 0;
            while (pos <= list.size()) {
                size_t comma = list.find(',', pos);
                std::string item = crumblt::io::trim_copy(list.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos));
                if (!item.empty()) cfg.cors_origins.push_back(item);
                if (comma == std::string::npos) break;
                pos = comma + 1;
            }
        } else if (arg == "--admin-token-ttl") {
            int64_t s = 0;
            if (!crumblt::io::parse_duration(need_value("--admin-token-ttl"), s)) { std::cerr << "[Supervisor] Invalid --admin-token-ttl\n"; return 2; }
            cfg.admin_token_ttl_seconds = s;
        } else if (arg == "--tunnel-idle-timeout") {
            int64_t seconds = 0;
            if (!crumblt::io::parse_duration(need_value("--tunnel-idle-timeout"), seconds)) { std::cerr << "[Supervisor] Invalid --tunnel-idle-timeout value\n"; return 2; }
            cfg.tunnel_idle_timeout_seconds = seconds;
        } else {
            std::cerr << "[Supervisor] Unknown argument: " << arg << "\n";
            crumblt::sup_main::print_usage();
            return 2;
        }
    }    (void)upload_bytes_explicit;
    if (cfg.show_help) {
        crumblt::sup_main::print_usage();
        return 0;
    }

    if (!crumblt::http::host_is_loopback(cfg.bind_host)) {
        std::cerr << "[Supervisor] WARNING: binding " << cfg.bind_host
                  << " exposes unauthenticated room upload/spawn/stop APIs to the network.\n"
                  << "[Supervisor] Keep this on loopback behind a reverse proxy / tunnel, "
                  << "or install crumblt::auth hooks.\n";
    }
    Supervisor supervisor(cfg);
    std::string error;
    if (!supervisor.initialize(error)) {
        std::cerr << "[Supervisor] Initialization failed: " << error << "\n";
        return 1;
    }
    std::cout << "[Supervisor] Listening on http://" << cfg.bind_host << ":"
              << cfg.port << " (rooms dir: " << fs::absolute(cfg.rooms_dir).generic_string()
              << ", idle timeout: " << cfg.idle_timeout_seconds << "s, max tunnels: "
              << cfg.max_tunnels << ", tunnel idle timeout: "
              << cfg.tunnel_idle_timeout_seconds << "s)\n" << std::flush;
    supervisor.run();
    return 0;
}
