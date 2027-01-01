#include "supervisor_main_helpers.hpp"
#include "crumblt/core/io.hpp"
#include <cctype>
#include <cstdlib>
#include <iostream>
#include <sstream>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
namespace crumblt::sup_main {
namespace fs = std::filesystem;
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
        << "  --supabase-url <url>         Supabase project origin (verified account bridge)" << std::endl
        << "  --supabase-anon-key <key>    Supabase anon/publishable key (public, RLS-protected)" << std::endl
        << "  --owner-allowlist-file <path> Owner ids (comma/newline separated; or CRUMBLT_OWNER_ALLOWLIST)" << std::endl
        << "  --admin-secret-file <path>   Secret for X-Admin-Secret admin calls (or CRUMBLT_ADMIN_API_SECRET)" << std::endl
        << "  --publish-receipt-secret-file <path> 64-hex HMAC key for website publish receipts (or CRUMBLT_PUBLISH_RECEIPT_SECRET)" << std::endl
        << "  --cors-origin <origin,...>   Extra browser origins allowed cross-origin (defaults: crumblt.com, localhost:3000; 'none' clears)" << std::endl
        << "  --help                       Show this help\n";
}

} // namespace crumblt::sup_main
