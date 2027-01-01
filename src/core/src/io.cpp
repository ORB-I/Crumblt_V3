#include "crumblt/core/io.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <system_error>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <sddl.h>
#else
#include <sys/stat.h>
#endif

namespace crumblt::io {

bool read_file(const std::filesystem::path& path, std::string& out, std::string* error,
               size_t max_bytes) {
    std::error_code ec;
    if (max_bytes > 0) {
        const auto size = std::filesystem::file_size(path, ec);
        if (!ec && size > static_cast<std::uintmax_t>(max_bytes)) {
            if (error) *error = "file is too large: " + path.generic_string();
            return false;
        }
    }
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        if (error) *error = "could not open " + path.generic_string();
        return false;
    }
    std::ostringstream buffer;
    if (max_bytes > 0) {
        // Read at most max_bytes + 1 so growth between stat and read is caught.
        std::string data;
        data.resize(max_bytes + 1);
        file.read(data.data(), static_cast<std::streamsize>(data.size()));
        const std::streamsize got = file.gcount();
        if (file.bad()) {
            if (error) *error = "failed while reading " + path.generic_string();
            return false;
        }
        if (static_cast<size_t>(got) > max_bytes) {
            if (error) *error = "file is too large: " + path.generic_string();
            return false;
        }
        data.resize(static_cast<size_t>(got));
        out = std::move(data);
        return true;
    }
    buffer << file.rdbuf();
    if (file.bad()) {
        if (error) *error = "failed while reading " + path.generic_string();
        return false;
    }
    out = buffer.str();
    return true;
}


namespace {

std::string unique_temp_suffix() {
    static std::atomic<uint64_t> counter{0};
    const uint64_t n = counter.fetch_add(1, std::memory_order_relaxed);
    const uint64_t t = static_cast<uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    std::ostringstream ss;
    ss << ".tmp-" << std::hex << t << '-' << std::dec << n;
    return ss.str();
}

#ifdef _WIN32
bool write_through_temp_windows(const std::filesystem::path& tmp,
                                const std::filesystem::path& path,
                                const std::string& content,
                                bool owner_only, std::string* error) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    SECURITY_ATTRIBUTES sa{};
    if (owner_only) {
        // Build the protected owner-only DACL before creating the file so
        // there is no permissive window and inherited ACEs are never applied.
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:P(A;;FA;;;OW)", SDDL_REVISION_1, &sd, nullptr)) {
            if (error) *error = "could not build owner-only DACL";
            return false;
        }
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = sd;
        sa.bInheritHandle = FALSE;
    }
    HANDLE handle = CreateFileW(tmp.wstring().c_str(), GENERIC_WRITE, 0,
                                owner_only ? &sa : nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (sd) LocalFree(sd);
    if (handle == INVALID_HANDLE_VALUE) {
        if (error) *error = "could not open temporary file " + tmp.generic_string();
        return false;
    }
    size_t written = 0;
    bool ok = true;
    while (written < content.size()) {
        const DWORD chunk = static_cast<DWORD>(
            std::min<size_t>(content.size() - written, 1024u * 1024u));
        DWORD got = 0;
        if (!WriteFile(handle, content.data() + written, chunk, &got, nullptr) || got == 0) {
            ok = false;
            break;
        }
        written += got;
    }
    if (ok && !FlushFileBuffers(handle)) ok = false;
    CloseHandle(handle);
    if (!ok) {
        if (error) *error = "failed while writing " + tmp.generic_string();
        DeleteFileW(tmp.wstring().c_str());
        return false;
    }
    // Replace atomically in one call; never delete the destination first.
    if (!MoveFileExW(tmp.wstring().c_str(), path.wstring().c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD e = GetLastError();
        if (error) *error = "could not replace " + path.generic_string() +
            " (Win32 " + std::to_string(static_cast<unsigned long>(e)) + ")";
        DeleteFileW(tmp.wstring().c_str());
        return false;
    }
    return true;
}

} // namespace

bool write_file_owner_only(const std::filesystem::path& path, const std::string& content,
                           std::string* error) {
    std::error_code ec;
    if (!path.parent_path().empty()) {
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) {
            if (error) *error = "could not create parent directory: " + ec.message();
            return false;
        }
    }
    for (int attempt = 0; attempt < 16; ++attempt) {
        const std::filesystem::path tmp = path.string() + unique_temp_suffix();
        if (write_through_temp_windows(tmp, path, content, true, error)) return true;
        // CreateFileW CREATE_NEW only fails here if the name collided.
        if (error && error->find("could not open temporary file") != std::string::npos) continue;
        return false;
    }
    if (error) *error = "could not create a unique temporary file for " + path.generic_string();
    return false;
}
#else
} // namespace

bool write_file_owner_only(const std::filesystem::path& path, const std::string& content,
                           std::string* error) {
    // Create 0600 from the start so there is no permissive window.
    mode_t old_umask = ::umask(0077);
    bool ok = atomic_write_file(path, content, error);
    ::umask(old_umask);
    if (ok) ::chmod(path.c_str(), 0600);
    return ok;
}
#endif

bool ensure_directory(const std::filesystem::path& path, std::string* error) {
    std::error_code ec;
    if (std::filesystem::is_directory(path, ec)) return true;
    std::filesystem::create_directories(path, ec);
    if (ec) {
        if (error) *error = "could not create " + path.generic_string() + ": " + ec.message();
        return false;
    }
    return true;
}

bool atomic_write_file(const std::filesystem::path& path, const std::string& content,
                       std::string* error) {
    std::error_code ec;
    if (!path.parent_path().empty()) {
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) {
            if (error) *error = "could not create parent directory: " + ec.message();
            return false;
        }
    }
#ifdef _WIN32
    for (int attempt = 0; attempt < 16; ++attempt) {
        const std::filesystem::path tmp = path.string() + unique_temp_suffix();
        if (write_through_temp_windows(tmp, path, content, false, error)) return true;
        if (error && error->find("could not open temporary file") != std::string::npos) continue;
        return false;
    }
    if (error) *error = "could not create a unique temporary file for " + path.generic_string();
    return false;
#else
    const std::filesystem::path tmp = path.string() + unique_temp_suffix();
    {
        std::ofstream file(tmp, std::ios::binary | std::ios::trunc);
        if (!file.is_open()) {
            if (error) *error = "could not open temporary file " + tmp.generic_string();
            return false;
        }
        file.write(content.data(), static_cast<std::streamsize>(content.size()));
        file.flush();
        if (!file.good()) {
            if (error) *error = "failed while writing " + tmp.generic_string();
            file.close();
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        if (error) *error = "could not replace " + path.generic_string() + ": " + ec.message();
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
#endif
}

std::string utc_now_iso8601() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t time = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &time);
#else
    gmtime_r(&time, &tm);
#endif
    std::ostringstream ss;
    ss << std::put_time(&tm, "%Y-%m-%dT%H:%M:%SZ");
    return ss.str();
}

int64_t unix_now_seconds() {
    return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}

bool parse_duration(const std::string& text, int64_t& out_seconds) {
    std::string value = trim_copy(text);
    if (value.empty()) return false;
    int64_t multiplier = 1;
    const char suffix = static_cast<char>(std::tolower(static_cast<unsigned char>(value.back())));
    if (suffix == 's' || suffix == 'm' || suffix == 'h' || suffix == 'd') {
        value.pop_back();
        if (suffix == 's') multiplier = 1;
        else if (suffix == 'm') multiplier = 60;
        else if (suffix == 'h') multiplier = 3600;
        else multiplier = 86400;
    }
    value = trim_copy(value);
    if (value.empty()) return false;
    int64_t amount = 0;
    for (char c : value) {
        if (c < '0' || c > '9') return false;
        if (amount > (INT64_MAX - (c - '0')) / 10) return false;
        amount = amount * 10 + (c - '0');
    }
    if (amount < 0) return false;
    if (amount > INT64_MAX / multiplier) return false;
    out_seconds = amount * multiplier;
    return true;
}

std::string format_duration(int64_t seconds) {
    if (seconds <= 0) return "0s";
    if (seconds % 86400 == 0) return std::to_string(seconds / 86400) + "d";
    if (seconds % 3600 == 0) return std::to_string(seconds / 3600) + "h";
    if (seconds % 60 == 0) return std::to_string(seconds / 60) + "m";
    return std::to_string(seconds) + "s";
}

std::string ascii_lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

std::string trim_copy(const std::string& value) {
    const auto not_space = [](unsigned char c) { return !std::isspace(c); };
    auto begin = std::find_if(value.begin(), value.end(), not_space);
    auto end = std::find_if(value.rbegin(), value.rend(), not_space).base();
    if (begin >= end) return {};
    return std::string(begin, end);
}


// --- Shared text helpers ---
std::string sanitize_display_name(const std::string& raw, size_t max_len, const std::string& fallback) {
    std::string out;
    for (unsigned char c : raw) {
        if (c >= 0x20 && c != 0x7f) out.push_back(static_cast<char>(c));
        if (out.size() >= max_len) break;
    }
    out = trim_copy(out);
    if (out.empty()) return fallback;
    return out;
}
std::string sanitize_display_name(const std::string& raw, const std::string& fallback) {
    return sanitize_display_name(raw, 48, fallback);
}
std::string sanitize_username(const std::string& raw, const std::string& fallback) {
    return sanitize_display_name(raw, 32, fallback);
}
std::string sanitize_log_text(const std::string& raw, size_t max_len) {
    std::string out;
    out.reserve(std::min(raw.size(), max_len));
    for (unsigned char c : raw) {
        if (out.size() >= max_len) break;
        if (c < 0x20 || c == 0x7f) out.push_back(' ');
        else out.push_back(static_cast<char>(c));
    }
    return out;
}
std::string sanitize_chat_text(const std::string& raw, size_t max_len) {
    return trim_copy(sanitize_log_text(raw, max_len));
}
std::string sanitize_audit_field(const std::string& raw, size_t max_len) {
    std::string out;
    out.reserve(std::min(raw.size(), max_len));
    for (unsigned char c : raw) {
        if (out.size() >= max_len) break;
        if (c < 0x20 || c == 0x7f) out.push_back(' ');
        else if (c == '"') out.push_back('\'');
        else if (c == '\\') out.push_back('/');
        else out.push_back(static_cast<char>(c));
    }
    return out;
}
std::string bounded_ui_text(const std::string& raw, size_t max_bytes) {
    std::string out;
    out.reserve(std::min(raw.size(), max_bytes));
    for (unsigned char c : raw) {
        if (c < 0x20 || c == 0x7f) continue;
        if (out.size() >= max_bytes) break;
        out.push_back(static_cast<char>(c));
    }
    return out;
}
std::string sanitize_header_value(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (unsigned char c : value) {
        if (c == '\r' || c == '\n' || c == 0 || c == 0x7f) continue;
        if (c < 0x20 && c != '\t') continue;
        out.push_back(static_cast<char>(c));
    }
    return out;
}
bool header_has_token(const std::string& value, const std::string& token) {
    const std::string lowered = ascii_lower(value);
    const std::string want = ascii_lower(token);
    size_t pos = 0;
    while (pos <= lowered.size()) {
        const size_t comma = lowered.find(',', pos);
        const std::string part = trim_copy(
            comma == std::string::npos ? lowered.substr(pos) : lowered.substr(pos, comma - pos));
        if (part == want) return true;
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return false;
}

} // namespace crumblt::io
