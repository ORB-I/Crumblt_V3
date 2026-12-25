#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace crumblt::io {

// Reads a complete file. Returns false and sets error on failure. When
// max_bytes is non-zero, files larger than that are rejected before reading.
bool read_file(const std::filesystem::path& path, std::string& out, std::string* error = nullptr,
               size_t max_bytes = 0);

// Writes content through "<stem>.tmp" in the destination directory and then
// renames it over the destination. The rename is the commit point, so readers
// never observe a partially written document. Returns false and sets error on
// failure; the temporary file is removed when possible.
bool atomic_write_file(const std::filesystem::path& path, const std::string& content,
                       std::string* error = nullptr);

// Writes content then restricts the file to the current user only
// (POSIX 0600; Windows: DACL granting only the current user). Use for secrets.
bool write_file_owner_only(const std::filesystem::path& path, const std::string& content,
                           std::string* error = nullptr);

// Creates a directory (and parents) when missing.
bool ensure_directory(const std::filesystem::path& path, std::string* error = nullptr);

std::string utc_now_iso8601();
int64_t unix_now_seconds();

// Parses durations such as "5", "5s", "30m", "2h", "1d". A bare number is
// interpreted as seconds. Returns false for malformed or negative values.
bool parse_duration(const std::string& text, int64_t& out_seconds);
std::string format_duration(int64_t seconds);

// Lower-cases ASCII characters.
std::string ascii_lower(std::string value);

// Trims ASCII whitespace.
std::string trim_copy(const std::string& value);

// --- Shared defaults (single source; was literals scattered everywhere) ---
inline constexpr const char* kLoopbackHost = "127.0.0.1";
inline constexpr uint16_t kDefaultSupervisorPort = 8080;
inline constexpr uint16_t kDefaultRoomPort = 7777;
inline constexpr char kDefaultSupervisorUrl[] = "https://crumblt-dev.tuzy.dev";
inline constexpr const char* kDefaultSupervisorHost = "crumblt-dev.tuzy.dev";

// --- Shared text helpers (were duplicated across supervisor/server/client) ---
// Strip control chars, cap at max_bytes, trim; empty -> fallback.
std::string sanitize_display_name(const std::string& raw, size_t max_len, const std::string& fallback);
std::string sanitize_display_name(const std::string& raw, const std::string& fallback); // 48-byte cap
std::string sanitize_username(const std::string& raw, const std::string& fallback); // 32-byte cap
// Bounded single-line text for logs/audit/chat: control chars become spaces
// (log/chat) or are dropped, then trimmed for chat variant.
std::string sanitize_log_text(const std::string& raw, size_t max_len = 256);
std::string sanitize_chat_text(const std::string& raw, size_t max_len);
std::string sanitize_audit_field(const std::string& raw, size_t max_len);
// Drop control chars and cap length (UI fields, CLI args).
std::string bounded_ui_text(const std::string& raw, size_t max_bytes);
// Header value: drop CR/LF/NUL/DEL and other controls except tab.
std::string sanitize_header_value(const std::string& value);
// Case-insensitive comma-list token check for HTTP headers (e.g. Connection).
bool header_has_token(const std::string& value, const std::string& token);

} // namespace crumblt::io
