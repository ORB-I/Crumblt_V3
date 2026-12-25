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

} // namespace crumblt::io
