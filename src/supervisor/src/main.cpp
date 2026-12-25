#include "http_server.hpp"
#include "crumblt/core/auth.hpp"
#include "crumblt/core/tokens.hpp"
#include "crumblt/core/sha256.hpp"
#include "process.hpp"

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

std::atomic<bool> g_stop{false};

void signal_handler(int) {
    g_stop = true;
}

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string random_hex(size_t bytes) {
    if (bytes == 0) return {};
    std::vector<unsigned char> raw(bytes);
#ifdef _WIN32
    if (BCryptGenRandom(nullptr, raw.data(), static_cast<ULONG>(raw.size()),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        return {};
    }
#else
    std::ifstream urandom("/dev/urandom", std::ios::binary);
    if (!urandom.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size()))) {
        return {};
    }
#endif
    static const char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes * 2);
    for (unsigned char byte : raw) {
        out.push_back(digits[byte >> 4]);
        out.push_back(digits[byte & 0x0F]);
    }
    return out;
}

std::string json_error(const std::string& message) {
    Value root = Value::make_object();
    root["error"] = Value::make_string(message);
    return root.dump();
}

std::string json_ok() {
    return "{\"ok\":true}";
}

#ifdef _WIN32
using sys_socket_t = SOCKET;
constexpr sys_socket_t kSysInvalidSocket = INVALID_SOCKET;
#else
using sys_socket_t = int;
constexpr sys_socket_t kSysInvalidSocket = -1;
#endif

void sys_close_socket(sys_socket_t sock) {
    if (sock == kSysInvalidSocket) return;
#ifdef _WIN32
    closesocket(sock);
#else
    close(sock);
#endif
}

bool sys_send_all(sys_socket_t sock, const char* data, size_t size) {
    size_t sent = 0;
    while (sent < size) {
        const int chunk = static_cast<int>(std::min<size_t>(size - sent, 64 * 1024));
        const int n = send(sock, data + sent, chunk, 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

void sys_set_nodelay(sys_socket_t sock) {
    int yes = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY,
               reinterpret_cast<const char*>(&yes), sizeof(yes));
}

sys_socket_t sys_connect_loopback(uint16_t port, int timeout_ms) {
    sys_socket_t sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == kSysInvalidSocket) return kSysInvalidSocket;
#ifdef _WIN32
    u_long mode = 1;
    ioctlsocket(sock, FIONBIO, &mode);
#else
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags >= 0) fcntl(sock, F_SETFL, flags | O_NONBLOCK);
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    int rc = connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    bool connected = rc == 0;
    if (!connected) {
        fd_set write_set;
        FD_ZERO(&write_set);
        FD_SET(sock, &write_set);
        timeval tv{};
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        if (select(static_cast<int>(sock) + 1, nullptr, &write_set, nullptr, &tv) > 0) {
            int error = 0;
            socklen_t length = sizeof(error);
            getsockopt(sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &length);
            connected = error == 0;
        }
    }
    if (!connected) {
        sys_close_socket(sock);
        return kSysInvalidSocket;
    }
    sys_set_nodelay(sock); // Forwarded WebSocket frames must not wait on Nagle.
#ifdef _WIN32
    mode = 0;
    ioctlsocket(sock, FIONBIO, &mode);
#else
    if (flags >= 0) fcntl(sock, F_SETFL, flags);
#endif
    return sock;
}

void sys_shutdown_send(sys_socket_t sock) {
#ifdef _WIN32
    shutdown(sock, SD_SEND);
#else
    shutdown(sock, SHUT_WR);
#endif
}

void sys_set_send_timeout(sys_socket_t sock, int timeout_ms) {
#ifdef _WIN32
    DWORD timeout = static_cast<DWORD>(std::max(1, timeout_ms));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO,
               reinterpret_cast<const char*>(&timeout), sizeof(timeout));
#else
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

struct TunnelResult {
    bool timed_out{false};
    int64_t duration_ms{0};
    uint64_t client_to_upstream{0};
    uint64_t upstream_to_client{0};
};

TunnelResult sys_forward_tunnel(sys_socket_t client, sys_socket_t upstream,
                                int64_t idle_timeout_seconds) {
    TunnelResult result;
    const auto started = std::chrono::steady_clock::now();
    auto last_activity = started;
    // A blocked send must never pin a tunnel thread forever when the peer
    // stops reading. Bounded send + bounded select wait below give every
    // tunnel a hard idle lifetime.
    sys_set_send_timeout(client, 5000);
    sys_set_send_timeout(upstream, 5000);
    char buffer[16 * 1024];
    bool client_open = true;
    bool upstream_open = true;
    while (client_open || upstream_open) {
        fd_set read_set;
        FD_ZERO(&read_set);
        if (client_open) FD_SET(client, &read_set);
        if (upstream_open) FD_SET(upstream, &read_set);
        const int max_socket = static_cast<int>(std::max(client, upstream)) + 1;
        timeval tv{};
        tv.tv_sec = 1;
        tv.tv_usec = 0;
        const int ready = select(max_socket, &read_set, nullptr, nullptr, &tv);
        if (ready < 0) break;
        if (ready == 0) {
            if (idle_timeout_seconds > 0) {
                const auto idle_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - last_activity).count();
                if (idle_ms >= idle_timeout_seconds * 1000) {
                    result.timed_out = true;
                    break;
                }
            }
            continue;
        }
        if (client_open && FD_ISSET(client, &read_set)) {
            const int n = recv(client, buffer, sizeof(buffer), 0);
            if (n <= 0) {
                client_open = false;
                if (upstream_open) sys_shutdown_send(upstream);
            } else if (upstream_open) {
                if (!sys_send_all(upstream, buffer, static_cast<size_t>(n))) {
                    upstream_open = false;
                    sys_shutdown_send(client);
                    continue;
                }
                result.client_to_upstream += static_cast<uint64_t>(n);
                last_activity = std::chrono::steady_clock::now();
            }
        }
        if (upstream_open && FD_ISSET(upstream, &read_set)) {
            const int n = recv(upstream, buffer, sizeof(buffer), 0);
            if (n <= 0) {
                upstream_open = false;
                if (client_open) sys_shutdown_send(client);
            } else if (client_open) {
                if (!sys_send_all(client, buffer, static_cast<size_t>(n))) {
                    client_open = false;
                    sys_shutdown_send(upstream);
                    continue;
                }
                result.upstream_to_client += static_cast<uint64_t>(n);
                last_activity = std::chrono::steady_clock::now();
            }
        }
    }
    result.duration_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started).count();
    sys_close_socket(client);
    sys_close_socket(upstream);
    return result;
}

std::string sanitize_audit_field(const std::string& raw, size_t max_len) {
    std::string out;
    out.reserve(std::min(raw.size(), max_len));
    for (unsigned char c : raw) {
        if (out.size() >= max_len) break;
        if (c < 0x20 || c == 0x7f) {
            out.push_back(' ');
        } else if (c == '"') {
            out.push_back('\'');
        } else if (c == '\\') {
            out.push_back('/');
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

std::string make_audit_line(const std::string& event, const std::string& room_id,
                            const std::string& uploader, const std::string& ip,
                            const std::string& detail) {
    std::ostringstream ss;
    ss << crumblt::io::utc_now_iso8601()
       << " event=" << sanitize_audit_field(event, 64);
    const std::string clean_room = sanitize_audit_field(room_id, 64);
    if (!clean_room.empty()) ss << " room=" << clean_room;
    const std::string clean_uploader = sanitize_audit_field(uploader, 96);
    if (!clean_uploader.empty()) ss << " uploader=\"" << clean_uploader << "\"";
    const std::string clean_ip = sanitize_audit_field(ip, 64);
    if (!clean_ip.empty()) ss << " ip=" << clean_ip;
    const std::string clean_detail = sanitize_audit_field(detail, 1024);
    if (!clean_detail.empty()) ss << " " << clean_detail;
    return ss.str();
}

struct TunnelIpTracker {
    std::mutex mutex;
    std::map<std::string, size_t> counts;

    bool try_acquire(const std::string& ip, size_t max_per_ip) {
        std::lock_guard<std::mutex> lock(mutex);
        size_t& count = counts[ip];
        if (max_per_ip > 0 && count >= max_per_ip) return false;
        ++count;
        return true;
    }

    void release(const std::string& ip) {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = counts.find(ip);
        if (it == counts.end()) return;
        if (it->second <= 1) counts.erase(it);
        else --it->second;
    }
};

// Thread-safe audit file sink shared with detached tunnel threads.
struct AuditSink {
    std::mutex mutex;
    std::ofstream file;
    void write(const std::string& line) {
        std::lock_guard<std::mutex> lock(mutex);
        if (file.is_open()) {
            file << line << "\n";
            file.flush();
        }
    }
};

struct Config {
    std::string bind_host{"127.0.0.1"};
    uint16_t port{8080};
    fs::path rooms_dir{"rooms"};
    fs::path server_bin;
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
    int64_t join_token_ttl_seconds{3600};
};

struct RoomRecord {
    std::string id;
    std::string name;
    std::string uploaded_by{"anonymous"};
    std::string uploaded_ip;
    std::string uploaded_at;
    std::string last_active;
    std::string status{"uploaded"};
    bool faulted{false};
    bool quarantined{false};
    bool stop_requested{false};
    uint32_t players{0};
    uint32_t max_occupants{64};
    uint16_t port{0};
    int64_t last_player_left_at{0};
    int64_t spawned_unix{0};
    int64_t stop_requested_ms{0};
    int64_t last_status_poll_ms{0};
    int64_t last_crash_unix{0};
    int crash_count{0};
    uint64_t last_status_tick{0};
    uint32_t server_tunnels{0};
    // Number of supervisor proxy threads currently forwarding this room.
    // Shared so detached tunnel threads can decrement it safely.
    std::shared_ptr<std::atomic<uint32_t>> active_tunnels{std::make_shared<std::atomic<uint32_t>>(0)};
    std::string quarantine_dir;
    crumblt::sup::ChildProcess child;
};

bool is_valid_room_id(const std::string& id) {
    if (id.empty() || id.size() > 64) return false;
    if (id == "." || id == "..") return false;
    for (unsigned char c : id) {
        if (!(std::isalnum(c) || c == '_' || c == '-')) return false;
    }
    return true;
}

bool is_safe_filename(const std::string& name) {
    if (name.empty() || name.size() > 128) return false;
    if (name == "." || name == "..") return false;
    if (name.front() == '.') return false;
    for (unsigned char c : name) {
        if (c == '/' || c == '\\' || c == ':' || c < 0x20 || c == 0x7f) return false;
        if (!(std::isalnum(c) || c == '.' || c == '_' || c == '-' || c == ' ')) return false;
    }
    if (name.front() == ' ' || name.back() == ' ') return false;
    if (name.find("..") != std::string::npos) return false;
    return true;
}

std::string sanitize_display_name(const std::string& raw, const std::string& fallback) {
    std::string out;
    for (unsigned char c : raw) {
        if (c >= 0x20 && c != 0x7f) out.push_back(static_cast<char>(c));
        if (out.size() >= 48) break;
    }
    out = crumblt::io::trim_copy(out);
    if (out.empty()) return fallback;
    return out;
}

bool header_has_token(const std::string& value, const std::string& token) {
    const std::string lowered = crumblt::io::ascii_lower(value);
    size_t pos = 0;
    while (pos <= lowered.size()) {
        const size_t comma = lowered.find(',', pos);
        const std::string part = crumblt::io::trim_copy(
            comma == std::string::npos ? lowered.substr(pos) : lowered.substr(pos, comma - pos));
        if (part == token) return true;
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return false;
}

bool is_valid_ws_key(const std::string& key) {
    if (key.size() != 24 || key[22] != '=' || key[23] != '=') return false;
    for (size_t i = 0; i < 22; ++i) {
        const unsigned char c = static_cast<unsigned char>(key[i]);
        if (!(std::isalnum(c) || c == '+' || c == '/')) return false;
    }
    // The final data character must have zero unused low bits.
    const char c = key[21];
    const std::string alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const size_t index = alphabet.find(c);
    return index != std::string::npos && (index & 0x0F) == 0;
}

std::string base64_or_plain(const std::string& value) {
    return value;
}

struct MultipartPart {
    std::string name;
    std::string filename;
    std::string content;
};

bool parse_multipart(const std::string& content_type, const std::string& body,
                     std::vector<MultipartPart>& parts, std::string& error) {
    std::string lower = crumblt::io::ascii_lower(content_type);
    const size_t boundary_pos = lower.find("boundary=");
    if (boundary_pos == std::string::npos) {
        error = "multipart request is missing a boundary";
        return false;
    }
    std::string boundary = content_type.substr(boundary_pos + 9);
    const size_t semi = boundary.find(';');
    if (semi != std::string::npos) boundary = boundary.substr(0, semi);
    boundary = crumblt::io::trim_copy(boundary);
    if (boundary.size() >= 2 &&
        ((boundary.front() == '"' && boundary.back() == '"') ||
         (boundary.front() == '\'' && boundary.back() == '\''))) {
        boundary = boundary.substr(1, boundary.size() - 2);
    }
    if (boundary.empty()) {
        error = "multipart request has an empty boundary";
        return false;
    }
    const std::string delimiter = "--" + boundary;
    size_t pos = body.find(delimiter);
    if (pos == std::string::npos) {
        error = "multipart boundary not found in body";
        return false;
    }
    while (true) {
        pos += delimiter.size();
        if (body.compare(pos, 2, "--") == 0) break;
        if (body.compare(pos, 2, "\r\n") == 0) pos += 2;
        else if (body.compare(pos, 1, "\n") == 0) pos += 1;

        const size_t header_end = body.find("\r\n\r\n", pos);
        if (header_end == std::string::npos) break;
        const std::string header_block = body.substr(pos, header_end - pos);
        const size_t content_start = header_end + 4;
        const size_t next = body.find("\r\n" + delimiter, content_start);
        const size_t content_end = next == std::string::npos ? body.size() : next;

        MultipartPart part;
        part.content = body.substr(content_start, content_end - content_start);
        std::istringstream hs(header_block);
        std::string line;
        while (std::getline(hs, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const std::string lower_line = crumblt::io::ascii_lower(line);
            if (lower_line.rfind("content-disposition:", 0) == 0) {
                const size_t name_pos = lower_line.find("name=\"");
                if (name_pos != std::string::npos) {
                    const size_t q1 = name_pos + 6;
                    const size_t q2 = line.find('"', q1);
                    if (q2 != std::string::npos) part.name = line.substr(q1, q2 - q1);
                }
                const size_t file_pos = lower_line.find("filename=\"");
                if (file_pos != std::string::npos) {
                    const size_t q1 = file_pos + 10;
                    const size_t q2 = line.find('"', q1);
                    if (q2 != std::string::npos) part.filename = line.substr(q1, q2 - q1);
                }
            }
        }
        parts.push_back(std::move(part));
        if (next == std::string::npos) break;
        pos = next + 2; // points at delimiter
    }
    return true;
}

std::string current_executable_dir(const char* argv0) {
#ifdef _WIN32
    char buffer[MAX_PATH]{};
    const DWORD len = GetModuleFileNameA(nullptr, buffer, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        return fs::path(std::string(buffer, len)).parent_path().generic_string();
    }
#else
    std::error_code ec;
    const fs::path self = fs::read_symlink("/proc/self/exe", ec);
    if (!ec) return self.parent_path().generic_string();
#endif
    std::error_code ec;
    fs::path p = fs::absolute(argv0 && argv0[0] ? argv0 : ".", ec);
    if (ec) return fs::current_path().generic_string();
    return p.parent_path().generic_string();
}

fs::path discover_server_binary(const Config& cfg, const fs::path& exe_dir) {
    if (!cfg.server_bin.empty()) return cfg.server_bin;
    if (const char* env = std::getenv("CRUMBLT_SERVER_BIN")) {
        if (env[0]) return fs::path(env);
    }
    const std::string name =
#ifdef _WIN32
        "crumblt-server.exe";
#else
        "crumblt-server";
#endif
    // Only search next to the supervisor executable (or its sibling build
    // target directory). Never execute a same-named binary from the current
    // working directory or an arbitrary project tree.
    std::vector<fs::path> candidates = {
        exe_dir / name,
        exe_dir / ".." / "server" / name
    };
    for (const auto& candidate : candidates) {
        std::error_code ec;
        if (fs::is_regular_file(candidate, ec)) {
            return fs::weakly_canonical(candidate, ec);
        }
    }
    return exe_dir / name;
}

bool parse_memory_or_rate(const std::string& text, int& out) {
    try {
        size_t consumed = 0;
        const long value = std::stol(text, &consumed);
        if (consumed != text.size() || value < 0 || value > 1000000) return false;
        out = static_cast<int>(value);
        return true;
    } catch (...) {
        return false;
    }
}

void print_usage() {
    std::cout
        << "Usage: crumblt-supervisor [options]\n"
        << "  --port <port>                HTTP listen port (default 8080)\n"
        << "  --bind <address>             Bind address (default 127.0.0.1)\n"
        << "  --rooms-dir <path>           Room storage directory (default rooms)\n"
        << "  --server-bin <path>          crumblt-server executable (default: auto-discover)\n"
        << "  --max-rooms <n>              Maximum stored rooms (default 32)\n"
        << "  --max-upload-mb <n>          Upload cap in MiB (default 100)\n"
        << "  --max-upload-bytes <n>       Upload cap in bytes (overrides --max-upload-mb)\n"
        << "  --disk-quota-mb <n>          Rooms directory quota in MiB (default 1024)\n"
        << "  --upload-rate-limit <n>      Uploads per IP per window (default 10)\n"
        << "  --upload-rate-window <sec>   Rate limit window in seconds (default 60)\n"
        << "  --idle-timeout <duration>    Empty-room timeout, e.g. 30m, 5s (default 30m)\n"
        << "  --memory-limit-mb <n>        Per-room process memory cap (default 512)\n"
        << "  --cpu-rate <percent>         Per-room CPU hard cap (default 50)\n"
        << "  --max-tunnels <n>            Max concurrent /room/<id> tunnel threads (default 64)\n"
        << "  --max-tunnels-per-ip <n>     Max concurrent tunnels per client IP (default 8)\n"
        << "  --max-tunnels-per-room <n>   Max concurrent tunnels per room (default 16)\n"
        << "  --tunnel-idle-timeout <dur>  Close a tunnel with no traffic for this long (default 300s)" << std::endl
        << "  --no-auth                    Disable Stage-1 bearer auth (dev only)" << std::endl
        << "  --admin-token-ttl <dur>      Admin token expiry, e.g. 24h (default: never)" << std::endl
        << "  --help                       Show this help\n";
}

} // namespace

class Supervisor {
public:
    explicit Supervisor(Config config)
        : cfg_(std::move(config)),
          exe_dir_(current_executable_dir(g_exe_argv0)),
          server_(cfg_.max_upload_bytes, 1024u * 1024u) {}

    bool initialize(std::string& error) {
        if (!is_valid_room_id("room_test")) {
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
        server_bin_ = discover_server_binary(cfg_, exe_dir_);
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

    void run() {
        auto last_registry_save = now_ms();
        while (!g_stop.load()) {
            HttpServer::Handler handler = [this](const HttpRequest& req) {
                return handle_request(req);
            };
            server_.poll(50, handler);
            poll_children();
            enforce_idle();
            const int64_t now = now_ms();
            if (registry_dirty_ && now - last_registry_save >= 1000) {
                persist_registry();
                last_registry_save = now;
            }
        }
        shutdown();
    }

private:
    Config cfg_;
    std::string exe_dir_;
    fs::path rooms_dir_;
    fs::path quarantine_dir_;
    fs::path registry_path_;
    fs::path log_path_;
    fs::path server_bin_;
    HttpServer server_;
    std::map<std::string, RoomRecord> rooms_;
    std::map<std::string, std::deque<int64_t>> upload_history_;
    std::shared_ptr<AuditSink> audit_sink_{std::make_shared<AuditSink>()};
    std::shared_ptr<std::atomic<size_t>> active_tunnels_{std::make_shared<std::atomic<size_t>>(0)};
    std::shared_ptr<TunnelIpTracker> ip_tunnels_{std::make_shared<TunnelIpTracker>()};
    bool registry_dirty_{false};
    crumblt::auth::TokenStore tokens_;
    fs::path tokens_path_;
    std::mutex tokens_mutex_;
    static inline const char* g_exe_argv0{"crumblt-supervisor"};

public:
    static void set_argv0(const char* argv0) { g_exe_argv0 = argv0; }

private:
    void audit(const std::string& event, const std::string& room_id,
               const std::string& uploader, const std::string& ip,
               const std::string& detail) {
        const std::string line = make_audit_line(event, room_id, uploader, ip, detail);
        audit_sink_->write(line);
        std::cout << "[Supervisor] " << line << "\n" << std::flush;
    }

    fs::path room_dir(const std::string& id) const {
        return rooms_dir_ / id;
    }

    bool path_is_inside_rooms(const fs::path& candidate) const {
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

    Value room_to_json(const RoomRecord& room) const {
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

    void mark_dirty() { registry_dirty_ = true; }

    bool persist_registry() {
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

    void apply_record_from_json(const Value& obj) {
        RoomRecord room;
        room.id = obj["id"].as_string();
        if (!is_valid_room_id(room.id)) return;
        room.name = sanitize_display_name(obj["name"].as_string(), "Untitled Room");
        room.uploaded_by = sanitize_display_name(obj["uploaded_by"].as_string(), "anonymous");
        room.uploaded_ip = sanitize_display_name(obj["uploaded_ip"].as_string(), "");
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

    void refresh_record_from_room_json(RoomRecord& room) {
        std::string text;
        if (!crumblt::io::read_file(room_dir(room.id) / "room.json", text)) return;
        Value root;
        std::string parse_error;
        if (!Value::parse(text, root, parse_error) || !root.is_object()) return;
        if (room.name.empty() || room.name == "Untitled Room") {
            const std::string name = root["room_name"].as_string();
            if (!name.empty()) room.name = sanitize_display_name(name, "Untitled Room");
        }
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

    bool load_registry(std::string& error) {
        (void)error;
        std::string text;
        if (crumblt::io::read_file(registry_path_, text)) {
            Value root;
            std::string parse_error;
            if (Value::parse(text, root, parse_error) && root.is_object()) {
                if (const Value* arr = root.find("rooms")) {
                    for (const auto& obj : arr->as_array()) {
                        apply_record_from_json(obj);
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
                if (!is_valid_room_id(id)) continue;
                if (rooms_.count(id)) continue;
                if (!fs::is_regular_file(entry.path() / "room.json", ec)) continue;
                RoomRecord room;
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
                        room.name = sanitize_display_name(summary.room_name, "Untitled Room");
                        room.max_occupants = summary.max_occupants ? summary.max_occupants : 64;
                        rooms_[id] = std::move(room);
                    } else {
                        quarantine_existing_dir(id, "invalid room.json: " + validation_error, true);
                    }
                }
            }
        }
        persist_registry();
        return true;
    }

    void refresh_room_record(RoomRecord& room) {
        std::string text;
        if (!crumblt::io::read_file(room_dir(room.id) / "room.json", text)) return;
        Value root;
        std::string parse_error;
        if (!Value::parse(text, root, parse_error) || !root.is_object()) return;
        crumblt::room::RoomSummary summary;
        std::string validation_error;
        if (crumblt::room::validate_room_json(text, validation_error, &summary)) {
            room.name = sanitize_display_name(summary.room_name, "Untitled Room");
            room.max_occupants = summary.max_occupants ? summary.max_occupants : 64;
        }
    }

    std::string uploader_from_request(const HttpRequest& req) const {
        std::string uploader = req.header("x-uploader");
        if (uploader.empty()) uploader = req.header("x-user-id");
        if (uploader.empty()) uploader = req.query_param("uploaded_by");
        if (uploader.empty()) uploader = req.query_param("uploader");
        return sanitize_display_name(uploader, "anonymous");
    }

    size_t directory_usage_bytes() const {
        size_t total = 0;
        std::error_code ec;
        if (!fs::is_directory(rooms_dir_, ec)) return 0;
        for (auto it = fs::recursive_directory_iterator(rooms_dir_, ec);
             !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (it->is_regular_file(ec)) {
                const auto size = it->file_size(ec);
                if (!ec) total += static_cast<size_t>(size);
            }
        }
        return total;
    }

    // ---- Stage 1 auth helpers ----
    bool init_tokens(std::string& error) {
        std::string text;
        if (crumblt::io::read_file(tokens_path_, text)) {
            if (!crumblt::auth::tokens_from_json(text, tokens_)) {
                std::cerr << "[Supervisor] WARNING: tokens.json unreadable; starting with empty store\n";
            }
        }
        persist_tokens();
        const int64_t now = crumblt::io::unix_now_seconds();
        bool have_admin = false;
        for (const auto& r : tokens_.records) {
            if (r.user_id == "admin" && r.revoked_at == 0 && (r.expires_at == 0 || now < r.expires_at)
                && crumblt::auth::has_scope(r, crumblt::auth::kScopeAdmin)) { have_admin = true; break; }
        }
        if (!have_admin) {
            std::vector<std::string> scopes{crumblt::auth::kScopeRead, crumblt::auth::kScopeJoin,
                                            crumblt::auth::kScopeUpload, crumblt::auth::kScopeAdmin};
            const std::string plain = crumblt::auth::issue_token(tokens_, "admin", scopes, cfg_.admin_token_ttl_seconds, now);
            if (plain.empty()) { error = "CSPRNG failure issuing admin token"; return false; }
            persist_tokens();
            std::cout << "[Supervisor] Stage-1 admin token (shown once; save it now):\n"
                      << "[Supervisor]   " << plain << "\n" << std::flush;
            audit("admin_token_issued", "", "admin", "", "token_hash=" + crumblt::crypto::sha256_hex(plain).substr(0,12));
        }
        return true;
    }
    void persist_tokens() {
        std::string error;
        if (!crumblt::io::write_file_owner_only(tokens_path_, crumblt::auth::tokens_to_json(tokens_), &error)) {
            std::cerr << "[Supervisor] Failed to persist tokens: " << error << "\n";
        }
    }
    std::string presented_bearer(const HttpRequest& req) const {
        std::string tok = crumblt::auth::bearer_from_header(req.header("authorization"));
        if (tok.empty()) tok = req.query_param("token");
        return tok;
    }
    bool require_scope(const HttpRequest& req, const std::string& scope, HttpResponse& out,
                       crumblt::auth::TokenRecord* matched = nullptr) {
        if (!cfg_.auth_enabled) return true;
        std::string tok = presented_bearer(req);
        if (tok.empty()) { out = HttpResponse::json(401, json_error("missing bearer token")); return false; }
        bool ok = false;
        { std::lock_guard<std::mutex> lk(tokens_mutex_); ok = crumblt::auth::authorize(tokens_, tok, scope, crumblt::io::unix_now_seconds(), matched); }
        if (!ok) { out = HttpResponse::json(403, json_error("bearer token lacks required scope: " + scope)); audit("auth_rejected","","",req.remote_ip,"missing_scope=" + scope); return false; }
        return true;
    }
    bool require_any_valid(const HttpRequest& req, HttpResponse& out, crumblt::auth::TokenRecord* matched = nullptr) {
        if (!cfg_.auth_enabled) return true;
        std::string tok = presented_bearer(req);
        if (tok.empty()) { out = HttpResponse::json(401, json_error("missing bearer token")); return false; }
        bool ok = false;
        { std::lock_guard<std::mutex> lk(tokens_mutex_); ok = crumblt::auth::authorize(tokens_, tok, "", crumblt::io::unix_now_seconds(), matched); }
        if (!ok) { out = HttpResponse::json(401, json_error("invalid or expired token")); return false; }
        return true;
    }
    Value room_public_json(const RoomRecord& room) const {
        Value obj = Value::make_object();
        obj["id"] = Value::make_string(room.id);
        obj["name"] = Value::make_string(room.name);
        obj["status"] = Value::make_string(room.faulted ? "faulted" : room.status);
        obj["players"] = Value::make_unsigned(room.players);
        obj["max_occupants"] = Value::make_unsigned(room.max_occupants);
        obj["join_path"] = Value::make_string("/room/" + room.id);
        return obj;
    }
    HttpResponse handle_health_redacted() const {
        Value root = Value::make_object();
        root["status"] = Value::make_string("ok");
        size_t active_rooms = 0; for (const auto& kv : rooms_) if (kv.second.child.running) active_rooms++;
        root["active_rooms"] = Value::make_unsigned(active_rooms);
        root["active_tunnels"] = Value::make_unsigned(static_cast<uint64_t>(active_tunnels_->load()));
        return HttpResponse::json(200, root.dump());
    }
    HttpResponse handle_delete_room(const std::string& id) {
        auto it = rooms_.find(id); if (it == rooms_.end()) return HttpResponse::json(404, json_error("room not found"));
        RoomRecord& room = it->second;
        if (room.child.running) request_stop(room, "admin_delete");
        const fs::path dir = room_dir(id);
        std::error_code ec; fs::remove_all(dir, ec);
        if (ec) { audit("delete_failed", id, room.uploaded_by, "", "reason=remove_failed"); return HttpResponse::json(500, json_error("could not delete room directory")); }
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
    bool handle_tunnel(const HttpRequest& req, uintptr_t socket_handle,
                       const std::string& initial_bytes, HttpResponse& error) {
        if (req.method != "GET") {
            error = HttpResponse::json(405, json_error("method not allowed"));
            return false;
        }
        const std::string prefix = "/room/";
        if (req.path.rfind(prefix, 0) != 0) {
            error = HttpResponse::json(404, json_error("not found"));
            return false;
        }
        const std::string id = req.path.substr(prefix.size());
        if (id.find('/') != std::string::npos || !is_valid_room_id(id)) {
            error = HttpResponse::json(400, json_error("invalid room id"));
            return false;
        }
        auto it = rooms_.find(id);
        if (it == rooms_.end()) {
            error = HttpResponse::json(404, json_error("room not found"));
            return false;
        }
        RoomRecord& room = it->second;
        if (room.quarantined) {
            error = HttpResponse::json(409, json_error("room is quarantined"));
            return false;
        }
        if (room.faulted) {
            error = HttpResponse::json(503, json_error("room is faulted"));
            return false;
        }
        if (!room.child.running || room.port == 0) {
            error = HttpResponse::json(409, json_error("room is not running"));
            return false;
        }
        if (crumblt::io::ascii_lower(req.header("upgrade")) != "websocket") {
            error = HttpResponse::json(426,
                json_error("upgrade required: connect with WebSocket to /room/<id>"));
            return false;
        }
        if (!header_has_token(req.header("connection"), "upgrade")) {
            error = HttpResponse::json(426, json_error("Connection: Upgrade required"));
            return false;
        }
        if (req.header("sec-websocket-version") != "13") {
            error = HttpResponse::json(426, json_error("Sec-WebSocket-Version 13 required"));
            return false;
        }
        if (!is_valid_ws_key(req.header("sec-websocket-key"))) {
            error = HttpResponse::json(400, json_error("invalid Sec-WebSocket-Key"));
            return false;
        }
        if (cfg_.auth_enabled) {
            // Strip any ?token= from the forwarded upgrade so the room server
            // sees a clean path; the client also sends Bearer + join token.
            std::string tok = presented_bearer(req);
            bool ok = false; crumblt::auth::TokenRecord rec;
            { std::lock_guard<std::mutex> lk(tokens_mutex_); ok = crumblt::auth::authorize(tokens_, tok, crumblt::auth::kScopeJoin, crumblt::io::unix_now_seconds(), &rec); }
            if (!ok) {
                audit("tunnel_rejected", id, room.uploaded_by, req.remote_ip, "reason=missing_scope room:join");
                error = HttpResponse::json(401, json_error("bearer token with room:join scope required"));
                return false;
            }
        }

        const std::string remote_ip = req.remote_ip.empty() ? std::string("unknown") : req.remote_ip;
        if (!ip_tunnels_->try_acquire(remote_ip, cfg_.max_tunnels_per_ip)) {
            audit("tunnel_cap", id, room.uploaded_by, remote_ip,
                  "reason=ip_cap active=0 max=" + std::to_string(cfg_.max_tunnels_per_ip));
            error = HttpResponse::json(503, json_error("tunnel capacity reached for client IP"));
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
            error = HttpResponse::json(503, json_error("tunnel capacity reached"));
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
            error = HttpResponse::json(503, json_error("tunnel capacity reached for room"));
            return false;
        }
        const sys_socket_t upstream = sys_connect_loopback(room.port, 2000);
        if (upstream == kSysInvalidSocket) {
            room.active_tunnels->fetch_sub(1);
            active_tunnels_->fetch_sub(1);
            ip_tunnels_->release(remote_ip);
            error = HttpResponse::json(502, json_error("could not connect to room process"));
            return false;
        }
        if (!initial_bytes.empty() &&
            !sys_send_all(upstream, initial_bytes.data(), initial_bytes.size())) {
            sys_close_socket(upstream);
            room.active_tunnels->fetch_sub(1);
            active_tunnels_->fetch_sub(1);
            ip_tunnels_->release(remote_ip);
            error = HttpResponse::json(502, json_error("could not forward upgrade request"));
            return false;
        }
        const sys_socket_t client = static_cast<sys_socket_t>(socket_handle);
        audit("tunnel_open", id, room.uploaded_by, remote_ip,
              "port=" + std::to_string(room.port) + " path=" + req.path +
              " active=" + std::to_string(active_tunnels_->load()) +
              " max=" + std::to_string(cfg_.max_tunnels));
        auto room_tunnels = room.active_tunnels;
        auto global_tunnels = active_tunnels_;
        auto ip_tracker = ip_tunnels_;
        auto sink = audit_sink_;
        const std::string uploader = room.uploaded_by;
        const std::string path = req.path;
        const uint16_t room_port = room.port;
        const int64_t idle_timeout = cfg_.tunnel_idle_timeout_seconds;
        std::thread([client, upstream, room_tunnels, global_tunnels, ip_tracker, sink,
                     id, uploader, remote_ip, path, room_port, idle_timeout]() {
            TunnelResult result = sys_forward_tunnel(client, upstream, idle_timeout);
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
            sink->write(make_audit_line(result.timed_out ? "tunnel_timeout" : "tunnel_close",
                                        id, uploader, remote_ip, detail));
        }).detach();
        return true;
    }

    HttpResponse handle_request(const HttpRequest& req) {
        {
            std::string auth_error;
            if (!crumblt::auth::supervisor_allowed(req.remote_ip, req.method, req.path, auth_error)) {
                audit("auth_rejected", "", "", req.remote_ip, "reason=auth_hook");
                return HttpResponse::json(401, json_error(auth_error.empty() ? "unauthorized" : auth_error));
            }
        }
        std::string path = req.path;
        while (path.size() > 1 && path.back() == '/') path.pop_back();

        // ---- /api/v1 (Stage 1) ----
        if (path == "/api/v1/health" && req.method == "GET") return handle_health_redacted();
        if (path == "/api/v1/rooms" && req.method == "GET") {
            Value arr = Value::make_array();
            for (const auto& kv : rooms_) arr.push_back(room_public_json(kv.second));
            return HttpResponse::json(200, arr.dump());
        }
        if (path == "/api/v1/admin/rooms" && req.method == "GET") {
            HttpResponse deny; if (!require_scope(req, crumblt::auth::kScopeAdmin, deny)) return deny;
            Value arr = Value::make_array();
            for (const auto& kv : rooms_) arr.push_back(room_to_json(kv.second));
            return HttpResponse::json(200, arr.dump());
        }
        if (path == "/api/v1/admin/token" && req.method == "POST") {
            if (cfg_.auth_enabled && !crumblt::http::host_is_loopback(req.remote_ip)) {
                audit("auth_rejected","","",req.remote_ip,"reason=admin_token_not_loopback");
                return HttpResponse::json(403, json_error("admin token issuance is host-local only"));
            }
            std::string uid = "admin";
            int64_t ttl = cfg_.admin_token_ttl_seconds;
            if (!req.body.empty()) { Value b; std::string pe; if (Value::parse(req.body, b, pe) && b.is_object()) { if (!b["user_id"].as_string().empty()) uid = sanitize_display_name(b["user_id"].as_string(), "admin"); ttl = b["ttl_seconds"].as_int64(ttl); } }
            std::vector<std::string> scopes{crumblt::auth::kScopeRead, crumblt::auth::kScopeJoin, crumblt::auth::kScopeUpload, crumblt::auth::kScopeAdmin};
            std::string plain;
            { std::lock_guard<std::mutex> lk(tokens_mutex_); plain = crumblt::auth::issue_token(tokens_, uid, scopes, ttl, crumblt::io::unix_now_seconds()); persist_tokens(); }
            if (plain.empty()) return HttpResponse::json(500, json_error("token issuance failed"));
            audit("admin_token_issued","","admin",req.remote_ip,"via=api");
            Value root = Value::make_object(); root["access_token"] = Value::make_string(plain); root["token_type"] = Value::make_string("Bearer"); root["user_id"] = Value::make_string(uid);
            return HttpResponse::json(201, root.dump());
        }
        if (path == "/api/v1/auth/logout" && req.method == "POST") {
            std::string tok = presented_bearer(req); bool ok = false;
            { std::lock_guard<std::mutex> lk(tokens_mutex_); ok = crumblt::auth::revoke_token(tokens_, tok, crumblt::io::unix_now_seconds()); if (ok) persist_tokens(); }
            if (!ok) return HttpResponse::json(401, json_error("invalid token"));
            return HttpResponse::json(204, "");
        }
        if (path == "/api/v1/auth/me" && req.method == "GET") {
            HttpResponse deny; crumblt::auth::TokenRecord rec;
            if (!require_any_valid(req, deny, &rec)) return deny;
            Value root = Value::make_object(); root["user_id"] = Value::make_string(rec.user_id); root["username"] = Value::make_string(rec.user_id);
            Value roles = Value::make_array(); for (const auto& s : rec.scopes) roles.push_back(Value::make_string(s));
            root["roles"] = std::move(roles); root["created_at"] = Value::make_integer(rec.issued_at);
            if (rec.expires_at) root["expires_at"] = Value::make_integer(rec.expires_at);
            return HttpResponse::json(200, root.dump());
        }
        if (path == "/api/v1/auth/device" && req.method == "POST") {
            // Stage-1 bridge: anonymous per-install token with join scope.
            std::string uid = "device";
            if (!req.body.empty()) { Value b; std::string pe; if (Value::parse(req.body, b, pe) && b.is_object() && !b["install_id"].as_string().empty()) uid = sanitize_display_name(b["install_id"].as_string(), "device"); }
            std::string plain; std::vector<std::string> scopes{crumblt::auth::kScopeRead, crumblt::auth::kScopeJoin};
            { std::lock_guard<std::mutex> lk(tokens_mutex_); plain = crumblt::auth::issue_token(tokens_, uid, scopes, cfg_.join_token_ttl_seconds, crumblt::io::unix_now_seconds()); persist_tokens(); }
            if (plain.empty()) return HttpResponse::json(500, json_error("token issuance failed"));
            Value root = Value::make_object(); root["device_token"] = Value::make_string(plain); root["access_token"] = Value::make_string(plain); root["token_type"] = Value::make_string("Bearer"); root["user_id"] = Value::make_string(uid);
            return HttpResponse::json(201, root.dump());
        }
        if ((path == "/api/v1/auth/register" || path == "/api/v1/auth/login" || path == "/api/v1/auth/refresh") && req.method == "POST") {
            return HttpResponse::json(501, json_error("accounts arrive in Phase 3; use /api/v1/auth/device or the admin token for now"));
        }
        if (path == "/api/v1/rooms/upload" && req.method == "POST") {
            HttpResponse deny; if (!require_scope(req, crumblt::auth::kScopeUpload, deny)) return deny;
            return handle_upload(req);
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
                if (!is_valid_room_id(id)) return HttpResponse::json(400, json_error("invalid room id"));
                if (admin_route) {
                    HttpResponse deny; if (!require_scope(req, crumblt::auth::kScopeAdmin, deny)) return deny;
                    auto it = rooms_.find(id); if (it == rooms_.end()) return HttpResponse::json(404, json_error("room not found"));
                    if (action == "spawn" && req.method == "POST") return handle_spawn(id);
                    if (action == "stop" && req.method == "POST") return handle_stop(id);
                    if (action == "delete" && req.method == "POST") return handle_delete_room(id);
                    if (action.empty() && req.method == "GET") return HttpResponse::json(200, room_to_json(it->second).dump());
                    return HttpResponse::json(405, json_error("method or action not allowed"));
                }
                if (action.empty() && req.method == "GET") {
                    auto it = rooms_.find(id); if (it == rooms_.end()) return HttpResponse::json(404, json_error("room not found"));
                    return HttpResponse::json(200, room_public_json(it->second).dump());
                }
                return HttpResponse::json(405, json_error("method or action not allowed"));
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
            if (req.method != "GET") return HttpResponse::json(405, json_error("method not allowed"));
            HttpResponse deny2; crumblt::auth::TokenRecord rec2; bool authed = !cfg_.auth_enabled || require_scope(req, crumblt::auth::kScopeRead, deny2, &rec2);
            (void)deny2;
            Value arr = Value::make_array();
            for (const auto& [id, room] : rooms_) arr.push_back(authed ? room_to_json(room) : room_public_json(room));
            return HttpResponse::json(200, arr.dump());
        }

        if (path == "/rooms/upload") {
            if (req.method != "POST") return HttpResponse::json(405, json_error("method not allowed"));
            HttpResponse deny; if (!require_scope(req, crumblt::auth::kScopeUpload, deny)) return deny;
            return handle_upload(req);
        }

        if (path.rfind("/rooms/", 0) == 0) {
            const std::string rest = path.substr(7);
            const size_t slash = rest.find('/');
            if (slash != std::string::npos) {
                const std::string id = rest.substr(0, slash);
                const std::string action = rest.substr(slash + 1);
                if (!is_valid_room_id(id)) {
                    return HttpResponse::json(400, json_error("invalid room id"));
                }
                if (!path_is_inside_rooms(room_dir(id))) {
                    return HttpResponse::json(400, json_error("invalid room path"));
                }
                if (action == "spawn" && req.method == "POST") { HttpResponse deny; if (!require_scope(req, crumblt::auth::kScopeAdmin, deny)) return deny;
                    return handle_spawn(id);
                }
                if (action == "stop" && req.method == "POST") { HttpResponse deny; if (!require_scope(req, crumblt::auth::kScopeAdmin, deny)) return deny;
                    return handle_stop(id);
                }
                if (action == "status" && req.method == "GET") {
                    auto it = rooms_.find(id);
                    if (it == rooms_.end()) return HttpResponse::json(404, json_error("room not found"));
                    HttpResponse deny4; crumblt::auth::TokenRecord rec4; bool authed4 = !cfg_.auth_enabled || require_scope(req, crumblt::auth::kScopeRead, deny4, &rec4); (void)deny4; return HttpResponse::json(200, (authed4 ? room_to_json(it->second) : room_public_json(it->second)).dump());
                }
                if (action == "delete" && req.method == "POST") { HttpResponse deny; if (!require_scope(req, crumblt::auth::kScopeAdmin, deny)) return deny; return handle_delete_room(id); }
                return HttpResponse::json(405, json_error("method or action not allowed"));
            }
            const std::string id = rest;
            if (!is_valid_room_id(id)) {
                return HttpResponse::json(400, json_error("invalid room id"));
            }
            if (req.method != "GET") return HttpResponse::json(405, json_error("method not allowed"));
            auto it = rooms_.find(id);
            if (it == rooms_.end()) return HttpResponse::json(404, json_error("room not found"));
            HttpResponse deny5; crumblt::auth::TokenRecord rec5; bool authed5 = !cfg_.auth_enabled || require_scope(req, crumblt::auth::kScopeRead, deny5, &rec5); (void)deny5; return HttpResponse::json(200, (authed5 ? room_to_json(it->second) : room_public_json(it->second)).dump());
        }

        return HttpResponse::json(404, json_error("not found"));
    }

    HttpResponse handle_upload(const HttpRequest& req) {
        const std::string ip = req.remote_ip.empty() ? "unknown" : req.remote_ip;
        std::string uploader = uploader_from_request(req);
        { crumblt::auth::TokenRecord rec; std::string tok = presented_bearer(req); bool ok=false; { std::lock_guard<std::mutex> lk(tokens_mutex_); ok = crumblt::auth::authorize(tokens_, tok, crumblt::auth::kScopeUpload, crumblt::io::unix_now_seconds(), &rec); } if (ok && !rec.user_id.empty()) uploader = sanitize_display_name(rec.user_id, "anonymous"); }
        const std::string content_type = req.header("content-type");
        const std::string lower_ct = crumblt::io::ascii_lower(content_type);

        // Per-IP upload rate limit. Count every admitted upload attempt,
        // including ones that fail later validation, multipart parsing, or
        // storage, so rejected probes cannot bypass the limiter.
        const int64_t now = crumblt::io::unix_now_seconds();
        auto& history = upload_history_[ip];
        while (!history.empty() && now - history.front() >= cfg_.upload_rate_window_seconds) {
            history.pop_front();
        }
        if (cfg_.upload_rate_limit > 0 &&
            static_cast<int>(history.size()) >= cfg_.upload_rate_limit) {
            audit("upload_rejected", "", uploader, ip, "reason=rate_limited");
            return HttpResponse::json(429, json_error("upload rate limit exceeded for this IP"));
        }
        history.push_back(now);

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
            std::vector<MultipartPart> parts;
            std::string error;
            if (!parse_multipart(content_type, req.body, parts, error)) {
                audit("upload_rejected", "", uploader, ip, "reason=multipart_error detail=\"" + error + "\"");
                return HttpResponse::json(400, json_error(error));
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
                return HttpResponse::json(400, json_error("multipart upload is missing a file part"));
            }
        }

        if (explicit_filename.empty()) explicit_filename = filename;
        if (!explicit_filename.empty() && !is_safe_filename(explicit_filename)) {
            audit("upload_rejected", "", uploader, ip,
                  "reason=unsafe_filename filename=\"" + explicit_filename + "\"");
            return HttpResponse::json(400, json_error("unsafe filename: path traversal or invalid characters are not allowed"));
        }
        if (explicit_filename.empty()) explicit_filename = "upload.json";

        if (rooms_.size() >= cfg_.max_rooms) {
            audit("upload_rejected", "", uploader, ip, "reason=max_rooms");
            return HttpResponse::json(507, json_error("room limit reached (" + std::to_string(cfg_.max_rooms) + ")"));
        }

        const size_t usage = directory_usage_bytes();
        if (usage + json_text.size() > cfg_.disk_quota_bytes) {
            audit("upload_rejected", "", uploader, ip, "reason=disk_quota");
            return HttpResponse::json(507, json_error("disk quota exceeded"));
        }

        std::string validation_error;
        crumblt::room::RoomSummary summary;
        if (!crumblt::room::validate_room_json(json_text, validation_error, &summary)) {
            audit("upload_rejected", "", uploader, ip,
                  "reason=invalid_json filename=\"" + explicit_filename + "\" error=\"" + validation_error + "\"");
            return HttpResponse::json(400, json_error("invalid room JSON: " + validation_error));
        }

        std::string id;
        for (int attempt = 0; attempt < 32; ++attempt) {
            const std::string suffix = random_hex(8);
            if (suffix.empty()) break;
            id = "room_" + std::to_string(now) + "_" + suffix;
            if (!rooms_.count(id) && !fs::exists(room_dir(id))) break;
            id.clear();
        }
        if (id.empty()) {
            audit("upload_rejected", "", uploader, ip, "reason=id_generation_failed");
            return HttpResponse::json(500, json_error("could not allocate a room id"));
        }

        const fs::path dir = room_dir(id);
        std::string write_error;
        if (!crumblt::io::ensure_directory(dir, &write_error)) {
            audit("upload_rejected", id, uploader, ip, "reason=storage_error");
            return HttpResponse::json(500, json_error(write_error));
        }
        if (!crumblt::io::atomic_write_file(dir / "room.json", json_text, &write_error) ||
            !crumblt::io::atomic_write_file(dir / "state.json", json_text, &write_error)) {
            std::error_code ec;
            fs::remove_all(dir, ec);
            audit("upload_rejected", id, uploader, ip, "reason=storage_error detail=\"" + write_error + "\"");
            return HttpResponse::json(500, json_error("could not store room: " + write_error));
        }

        RoomRecord room;
        room.id = id;
        room.name = sanitize_display_name(summary.room_name, explicit_filename);
        room.uploaded_by = uploader;
        room.uploaded_ip = ip;
        room.uploaded_at = crumblt::io::utc_now_iso8601();
        room.last_active = room.uploaded_at;
        room.status = "uploaded";
        room.max_occupants = summary.max_occupants ? summary.max_occupants : 64;
        rooms_[id] = std::move(room);
        mark_dirty();
        persist_registry();

        // Keep the filename visible in the audit trail without ever using it
        // as a filesystem path (room ids are generated above).
        audit("upload", id, uploader, ip,
              "filename=\"" + explicit_filename + "\" bytes=" + std::to_string(json_text.size()) +
              " entities=" + std::to_string(summary.entity_count) +
              " name=\"" + rooms_[id].name + "\"");

        Value response = room_to_json(rooms_[id]);
        response["room_id"] = Value::make_string(id);
        response["uploaded"] = Value::make_bool(true);
        return HttpResponse::json(201, response.dump(2));
    }

    uint16_t choose_free_port() {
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

    std::string quarantine_reason_path(const fs::path& dir) const {
        return (dir / "reason.txt").generic_string();
    }

    fs::path quarantine_existing_dir(const std::string& id, const std::string& reason, bool move_files) {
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

    HttpResponse handle_spawn(const std::string& id) {
        auto it = rooms_.find(id);
        if (it == rooms_.end()) return HttpResponse::json(404, json_error("room not found"));
        RoomRecord& room = it->second;
        if (room.quarantined) {
            return HttpResponse::json(409, json_error("room is quarantined"));
        }
        if (room.child.running) {
            return HttpResponse::json(409, json_error("room is already running"));
        }
        const fs::path dir = room_dir(id);
        std::string body;
        if (!crumblt::io::read_file(dir / "room.json", body)) {
            return HttpResponse::json(422, json_error("room.json is missing"));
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
            mark_dirty();
            persist_registry();
            audit("quarantine", id, room.uploaded_by, room.uploaded_ip,
                  "reason=invalid_room_json detail=\"" + validation_error + "\"");
            return HttpResponse::json(422, json_error("invalid room JSON: " + validation_error));
        }
        room.name = sanitize_display_name(summary.room_name, "Untitled Room");
        room.max_occupants = summary.max_occupants ? summary.max_occupants : 64;

        std::error_code ec;
        if (!fs::is_regular_file(server_bin_, ec)) {
            const std::string msg = "crumblt-server executable not found: " + server_bin_.generic_string();
            audit("spawn_failed", id, room.uploaded_by, "", "reason=\"" + msg + "\"");
            return HttpResponse::json(500, json_error(msg));
        }

        const uint16_t port = choose_free_port();
        if (port == 0) {
            room.status = "faulted";
            room.faulted = true;
            room.last_active = crumblt::io::utc_now_iso8601();
            mark_dirty();
            persist_registry();
            audit("spawn_failed", id, room.uploaded_by, "", "reason=no_free_port");
            return HttpResponse::json(500, json_error("could not allocate a loopback port for room process"));
        }
        std::vector<std::string> args = {
            "--room", id,
            "--rooms-dir", rooms_dir_.generic_string(),
            "--bind", "127.0.0.1",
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
            mark_dirty();
            persist_registry();
            audit("spawn_failed", id, room.uploaded_by, "", "reason=\"" + spawn_error + "\"");
            return HttpResponse::json(500, json_error("failed to spawn room process: " + spawn_error));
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
        mark_dirty();
        persist_registry();
        audit("spawn", id, room.uploaded_by, "",
              "pid=" + std::to_string(room.child.pid) + " port=" + std::to_string(port) +
              " server_bin=" + server_bin_.generic_string());
        Value response = room_to_json(room);
        response["room_id"] = Value::make_string(id);
        response["pid"] = Value::make_integer(room.child.pid);
        return HttpResponse::json(200, response.dump(2));
    }

    HttpResponse handle_stop(const std::string& id) {
        auto it = rooms_.find(id);
        if (it == rooms_.end()) return HttpResponse::json(404, json_error("room not found"));
        RoomRecord& room = it->second;
        if (!room.child.running) {
            room.status = room.faulted ? "faulted" : "inactive";
            room.port = 0;
            room.players = 0;
            return HttpResponse::json(200, room_to_json(room).dump(2));
        }
        request_stop(room, "manual_stop");
        return HttpResponse::json(200, room_to_json(room).dump(2));
    }

    void request_stop(RoomRecord& room, const std::string& reason) {
        if (!room.child.running || room.stop_requested) return;
        room.stop_requested = true;
        room.stop_requested_ms = now_ms();
        room.status = "stopping";
        const bool sent = crumblt::sup::write_child_stdin(room.child, "quit\n");
        audit("stop_requested", room.id, room.uploaded_by, "",
              "reason=" + reason + " stdin=" + (sent ? "ok" : "failed") +
              " pid=" + std::to_string(room.child.pid));
        mark_dirty();
    }

    void poll_status(RoomRecord& room) {
        const int64_t now = now_ms();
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

    void poll_children() {
        for (auto& [id, room] : rooms_) {
            if (!room.child.running) continue;
            if (room.stop_requested && room.stop_requested_ms > 0 &&
                now_ms() - room.stop_requested_ms > 8000) {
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
            mark_dirty();
            persist_registry();
        }
    }

    void enforce_idle() {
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
                request_stop(room, "idle_timeout");
            }
        }
    }

    void shutdown() {
        for (auto& [id, room] : rooms_) {
            if (room.child.running) {
                request_stop(room, "supervisor_shutdown");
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
        persist_registry();
        server_.stop();
        audit("supervisor_stop", "", "", "", "rooms=" + std::to_string(rooms_.size()));
    }
};

int main(int argc, char* argv[]) {
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);
    Supervisor::set_argv0(argv[0]);

    Config cfg;
    bool upload_bytes_explicit = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 < argc) return argv[++i];
            return {};
        };
        if (arg == "--help" || arg == "-h") {
            cfg.show_help = true;
        } else if (arg == "--port") {
            cfg.port = static_cast<uint16_t>(std::stoi(next()));
        } else if (arg == "--bind") {
            cfg.bind_host = next();
        } else if (arg == "--rooms-dir") {
            cfg.rooms_dir = next();
        } else if (arg == "--server-bin") {
            cfg.server_bin = next();
        } else if (arg == "--max-rooms") {
            cfg.max_rooms = static_cast<size_t>(std::stoull(next()));
        } else if (arg == "--max-upload-mb") {
            cfg.max_upload_bytes = static_cast<size_t>(std::stoull(next())) * 1024u * 1024u;
            upload_bytes_explicit = false;
        } else if (arg == "--max-upload-bytes") {
            cfg.max_upload_bytes = static_cast<size_t>(std::stoull(next()));
            upload_bytes_explicit = true;
        } else if (arg == "--disk-quota-mb") {
            cfg.disk_quota_bytes = static_cast<size_t>(std::stoull(next())) * 1024u * 1024u;
        } else if (arg == "--upload-rate-limit") {
            cfg.upload_rate_limit = std::stoi(next());
        } else if (arg == "--upload-rate-window") {
            cfg.upload_rate_window_seconds = std::stoi(next());
        } else if (arg == "--idle-timeout") {
            int64_t seconds = 0;
            if (!crumblt::io::parse_duration(next(), seconds)) {
                std::cerr << "[Supervisor] Invalid --idle-timeout value\n";
                return 2;
            }
            cfg.idle_timeout_seconds = seconds;
        } else if (arg == "--memory-limit-mb") {
            int value = 0;
            if (!parse_memory_or_rate(next(), value)) return 2;
            cfg.memory_limit_mb = value;
        } else if (arg == "--cpu-rate") {
            int value = 0;
            if (!parse_memory_or_rate(next(), value)) return 2;
            cfg.cpu_rate_percent = std::min(100, value);
        } else if (arg == "--max-tunnels") {
            cfg.max_tunnels = static_cast<size_t>(std::stoull(next()));
            if (cfg.max_tunnels == 0) cfg.max_tunnels = 1;
        } else if (arg == "--max-tunnels-per-ip") {
            cfg.max_tunnels_per_ip = static_cast<size_t>(std::stoull(next()));
        } else if (arg == "--max-tunnels-per-room") {
            cfg.max_tunnels_per_room = static_cast<size_t>(std::stoull(next()));
        } else if (arg == "--no-auth") { cfg.auth_enabled = false; } else if (arg == "--admin-token-ttl") { int64_t s=0; if (!crumblt::io::parse_duration(next(), s)) { std::cerr << "[Supervisor] Invalid --admin-token-ttl\n"; return 2; } cfg.admin_token_ttl_seconds = s;
                } else if (arg == "--tunnel-idle-timeout") {
            int64_t seconds = 0;
            if (!crumblt::io::parse_duration(next(), seconds)) {
                std::cerr << "[Supervisor] Invalid --tunnel-idle-timeout value\n";
                return 2;
            }
            cfg.tunnel_idle_timeout_seconds = seconds;
        } else {
            std::cerr << "[Supervisor] Unknown argument: " << arg << "\n";
            print_usage();
            return 2;
        }
    }
    (void)upload_bytes_explicit;
    if (cfg.show_help) {
        print_usage();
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
