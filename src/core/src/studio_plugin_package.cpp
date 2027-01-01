#include "crumblt/core/studio_plugins.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/sha256.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <regex>
#include <sstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace crumblt::studio_plugins {

namespace fs = std::filesystem;
using crumblt::json::Value;

namespace {

std::string lower(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

std::string extension_of(const std::string& path) {
    const auto slash = path.find_last_of('/');
    const auto dot = path.find_last_of('.');
    if (dot == std::string::npos) return "";
    if (slash != std::string::npos && dot < slash) return "";
    return lower(path.substr(dot));
}

bool forbidden_extension(const std::string& path) {
    const std::string ext = extension_of(path);
    return ext == ".exe" || ext == ".dll" || ext == ".bat" || ext == ".cmd" ||
           ext == ".ps1" || ext == ".sh" || ext == ".com" || ext == ".msi" ||
           ext == ".scr" || ext == ".so" || ext == ".dylib";
}

bool read_whole(const fs::path& path, std::string& out, size_t max_bytes, std::string& error) {
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec) { error = "cannot stat '" + path.string() + "'"; return false; }
    if (size > max_bytes) {
        error = "file too large: " + path.filename().string() + " (" + std::to_string(size) + " bytes)";
        return false;
    }
    return crumblt::io::read_file(path, out, &error, max_bytes + 1);
}

bool write_whole(const fs::path& path, const std::string& data, std::string& error) {
    std::error_code ec;
    if (path.has_parent_path()) fs::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) { error = "cannot write '" + path.string() + "'"; return false; }
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    if (!out) { error = "write failed for '" + path.string() + "'"; return false; }
    return true;
}

bool read_bool_field(const Value& obj, const char* key, bool required, bool& out, bool& present,
                     std::string& error) {
    present = false;
    const Value* v = obj.find(key);
    if (!v) {
        if (required) { error = std::string("missing required field '") + key + "'"; return false; }
        return true;
    }
    present = true;
    if (!v->is_bool()) { error = std::string("field '") + key + "' must be a boolean"; return false; }
    out = v->as_bool();
    return true;
}

bool read_string_field(const Value& obj, const char* key, bool required, std::string& out,
                       bool& present, std::string& error) {
    present = false;
    const Value* v = obj.find(key);
    if (!v) {
        if (required) { error = std::string("missing required field '") + key + "'"; return false; }
        return true;
    }
    present = true;
    if (!v->is_string()) { error = std::string("field '") + key + "' must be a string"; return false; }
    out = v->as_string();
    return true;
}

uint64_t read_u64_value(const Value& v, const char* key, bool& ok) {
    ok = false;
    if (!v.is_number()) return 0;
    const double d = v.as_number();
    if (d < 0.0 || d > 9007199254740992.0 || static_cast<double>(static_cast<uint64_t>(d)) != d) return 0;
    ok = true;
    return static_cast<uint64_t>(d);
}

uint32_t crc32_bytes(const std::string& data) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        init = true;
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (unsigned char ch : data) crc = table[(crc ^ ch) & 0xFFu] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

void put16(std::string& s, uint16_t v) {
    s.push_back(static_cast<char>(v & 0xFF));
    s.push_back(static_cast<char>((v >> 8) & 0xFF));
}
void put32(std::string& s, uint32_t v) {
    s.push_back(static_cast<char>(v & 0xFF));
    s.push_back(static_cast<char>((v >> 8) & 0xFF));
    s.push_back(static_cast<char>((v >> 16) & 0xFF));
    s.push_back(static_cast<char>((v >> 24) & 0xFF));
}
uint16_t get16(const std::string& s, size_t off) {
    return static_cast<uint16_t>(static_cast<unsigned char>(s[off]) |
                                 (static_cast<unsigned char>(s[off + 1]) << 8));
}
uint32_t get32(const std::string& s, size_t off) {
    return static_cast<uint32_t>(static_cast<unsigned char>(s[off])) |
           (static_cast<uint32_t>(static_cast<unsigned char>(s[off + 1])) << 8) |
           (static_cast<uint32_t>(static_cast<unsigned char>(s[off + 2])) << 16) |
           (static_cast<uint32_t>(static_cast<unsigned char>(s[off + 3])) << 24);
}

} // namespace

const std::vector<std::string>& plugin_capability_names() {
    static const std::vector<std::string> names = {
        "studio_ui", "studio_scene_read", "studio_scene_write", "studio_project_write",
        "studio_files_read", "studio_files_write", "studio_network", "studio_clipboard",
    };
    return names;
}

bool is_plugin_capability(const std::string& name) {
    for (const auto& n : plugin_capability_names()) if (n == name) return true;
    return false;
}

bool is_valid_relative_path(const std::string& path, std::string* error) {
    auto fail = [&](const std::string& msg) {
        if (error) *error = msg;
        return false;
    };
    if (path.empty()) return fail("path is empty");
    if (path.size() > kMaxPathLength) return fail("path exceeds 240 bytes");
    if (path.find('\\') != std::string::npos) return fail("path must use forward slashes");
    if (path.front() == '/') return fail("absolute paths are not allowed");
    if (path.find(':') != std::string::npos) return fail("drive and stream paths are not allowed");
    auto reserved_device = [](const std::string& part) {
        const size_t dot = part.find('.');
        std::string stem = part.substr(0, dot);
        for (char& c : stem) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL") return true;
        return stem.size() == 4 && (stem.rfind("COM", 0) == 0 || stem.rfind("LPT", 0) == 0) &&
               stem[3] >= '1' && stem[3] <= '9';
    };
    for (unsigned char c : path) {
        if (c < 0x20 || c == 0x7f) return fail("path contains control characters");
        if (c == '<' || c == '>' || c == '"' || c == '|' || c == '?' || c == '*') {
            return fail("path contains characters that are not allowed");
        }
    }
    size_t start = 0;
    while (start <= path.size()) {
        size_t slash = path.find('/', start);
        std::string part = path.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
        if (part.empty()) return fail("path contains an empty component");
        if (part == "." || part == "..") return fail("path traversal ('..') is not allowed");
        if (part.front() == '.') return fail("hidden files are not allowed");
        if (part.back() == '.' || part.back() == ' ') {
            return fail("path components may not end with a dot or space");
        }
        if (reserved_device(part)) return fail("Windows reserved device names are not allowed");
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    return true;
}

bool parse_plugin_manifest(const std::string& text, PluginManifest& out, std::string& error) {
    out = PluginManifest{};
    error.clear();
    if (text.size() > 64u * 1024u) { error = "plugin.json exceeds 64 KiB"; return false; }
    Value root;
    std::string perr;
    if (!Value::parse(text, root, perr)) { error = "plugin.json is not valid JSON: " + perr; return false; }
    if (!root.is_object()) { error = "plugin.json must be a JSON object"; return false; }

    static const std::set<std::string> allowed = {
        "id", "name", "version", "studio_api", "entry", "capabilities", "deny",
        "description", "author", "icon", "limits"};
    for (const auto& kv : root.as_object()) {
        if (!allowed.count(kv.first)) { error = "unknown plugin.json field '" + kv.first + "'"; return false; }
    }

    bool present = false;
    if (!read_string_field(root, "id", true, out.id, present, error)) return false;
    static const std::regex id_re("^[a-z0-9][a-z0-9_-]{0,63}$");
    if (!std::regex_match(out.id, id_re)) { error = "field 'id' must be a lowercase slug (a-z, 0-9, '_', '-'; max 64)"; return false; }
    if (!read_string_field(root, "name", true, out.name, present, error)) return false;
    if (out.name.empty() || out.name.size() > 128) { error = "field 'name' must be 1..128 bytes"; return false; }

    if (!read_string_field(root, "version", true, out.version, present, error)) return false;
    static const std::regex semver_re(
        "^[0-9]+\\.[0-9]+\\.[0-9]+(-[0-9A-Za-z.-]+)?(\\+[0-9A-Za-z.-]+)?$");
    if (out.version.size() > 64 || !std::regex_match(out.version, semver_re)) {
        error = "field 'version' must be semver (major.minor.patch)"; return false;
    }

    if (!read_string_field(root, "studio_api", true, out.studio_api, present, error)) return false;
    if (out.studio_api != "1") {
        error = "unsupported studio_api '" + out.studio_api + "' (this Studio supports \"1\")";
        return false;
    }
    if (!read_string_field(root, "entry", true, out.entry, present, error)) return false;
    std::string path_err;
    if (!is_valid_relative_path(out.entry, &path_err)) { error = "invalid entry path: " + path_err; return false; }
    const std::string entry_ext = extension_of(out.entry);
    if (entry_ext != ".luau" && entry_ext != ".lua") { error = "entry must be a .luau source file"; return false; }

    if (!read_string_field(root, "description", false, out.description, present, error)) return false;
    if (out.description.size() > 1024) { error = "field 'description' is too long (max 1024)"; return false; }
    if (!read_string_field(root, "author", false, out.author, present, error)) return false;
    if (out.author.size() > 128) { error = "field 'author' is too long (max 128)"; return false; }
    if (!read_string_field(root, "icon", false, out.icon, present, error)) return false;
    if (present && !out.icon.empty()) {
        if (!is_valid_relative_path(out.icon, &path_err)) { error = "invalid icon path: " + path_err; return false; }
        const std::string icon_ext = extension_of(out.icon);
        if (icon_ext != ".png" && icon_ext != ".svg") { error = "icon must be a PNG or SVG file"; return false; }
    }

    auto read_caps = [&](const char* key, std::set<std::string>& target, bool required) -> bool {
        const Value* v = root.find(key);
        if (!v) {
            if (required) { error = std::string("missing required field '") + key + "'"; return false; }
            return true;
        }
        if (!v->is_array()) { error = std::string("field '") + key + "' must be an array"; return false; }
        const auto& arr = v->as_array();
        if (arr.size() > 16) { error = std::string("field '") + key + "' has too many entries"; return false; }
        for (const auto& item : arr) {
            if (!item.is_string()) { error = std::string("field '") + key + "' entries must be strings"; return false; }
            if (!is_plugin_capability(item.as_string())) {
                error = "unknown plugin capability '" + item.as_string() + "'"; return false;
            }
            target.insert(item.as_string());
        }
        return true;
    };
    if (!read_caps("capabilities", out.capabilities, true)) return false;
    if (!read_caps("deny", out.deny, false)) return false;

    static const std::set<std::string> limit_keys = {
        "instruction_budget", "memory_bytes", "max_coroutines", "log_lines_per_sec",
        "callback_warn_ms", "callback_limit_ms"};
    if (const Value* limits = root.find("limits")) {
        if (!limits->is_object()) { error = "field 'limits' must be an object"; return false; }
        for (const auto& kv : limits->as_object()) {
            if (!limit_keys.count(kv.first)) { error = "unknown limits key '" + kv.first + "'"; return false; }
            bool ok = false;
            const uint64_t v = read_u64_value(kv.second, kv.first.c_str(), ok);
            if (!ok) { error = "limits." + kv.first + " must be a non-negative integer"; return false; }
            auto clamp = [](uint64_t x, uint64_t lo, uint64_t hi) { return x < lo ? lo : (x > hi ? hi : x); };
            if (kv.first == "instruction_budget") out.limits.instruction_budget = clamp(v, 1000, 10000000);
            else if (kv.first == "memory_bytes") out.limits.memory_bytes = clamp(v, 1024u * 1024u, 128u * 1024u * 1024u);
            else if (kv.first == "max_coroutines") out.limits.max_coroutines = static_cast<uint32_t>(clamp(v, 1, 256));
            else if (kv.first == "log_lines_per_sec") out.limits.log_lines_per_sec = static_cast<uint32_t>(clamp(v, 0, 1000));
            else if (kv.first == "callback_warn_ms") out.limits.callback_warn_ms = static_cast<uint32_t>(clamp(v, 1, 1000));
            else if (kv.first == "callback_limit_ms") out.limits.callback_limit_ms = static_cast<uint32_t>(clamp(v, 1, 5000));
        }
        if (out.limits.callback_limit_ms < out.limits.callback_warn_ms) {
            out.limits.callback_limit_ms = out.limits.callback_warn_ms;
        }
    }
    out.valid = true;
    return true;
}

std::string compute_package_hash(const fs::path& dir, const std::vector<std::string>& files,
                                 std::string& error) {
    std::string material;
    for (const auto& rel : files) {
        std::string data;
        if (!read_whole(dir / fs::path(rel), data, kMaxPackageBytes, error)) return "";
        material += rel;
        material.push_back('\0');
        material += std::to_string(data.size());
        material.push_back('\0');
        material += data;
        material.push_back('\0');
    }
    return crumblt::crypto::sha256_hex(material);
}

bool validate_plugin_directory(const fs::path& dir, PluginManifest& out, std::string& hash,
                               std::string& error, std::vector<std::string>* files_out) {
    out = PluginManifest{};
    error.clear();
    hash.clear();
    std::error_code ec;
    if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec)) {
        error = "plugin package is not a directory";
        return false;
    }
    std::vector<std::string> files;
    size_t total = 0;
    for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
         it != end; it.increment(ec)) {
        if (ec) { error = "cannot enumerate plugin package: " + ec.message(); return false; }
        const fs::directory_entry& entry = *it;
        if (entry.is_symlink(ec)) { error = "symlinks are not allowed in plugin packages"; return false; }
#ifdef _WIN32
        {
            const DWORD attrs = GetFileAttributesW(entry.path().wstring().c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES) { error = "cannot inspect plugin package path"; return false; }
            if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
                error = "symlinks and junctions are not allowed in plugin packages";
                return false;
            }
        }
#endif
        if (entry.is_directory(ec)) continue;
        if (!entry.is_regular_file(ec)) { error = "non-regular file in plugin package"; return false; }
        const std::string rel = fs::relative(entry.path(), dir, ec).generic_string();
        if (ec) { error = "cannot resolve package path"; return false; }
        std::string perr;
        if (!is_valid_relative_path(rel, &perr)) { error = "invalid package path '" + rel + "': " + perr; return false; }
        if (forbidden_extension(rel)) { error = "forbidden file type in plugin package: " + rel; return false; }
        const auto size = entry.file_size(ec);
        if (ec) { error = "cannot stat plugin file '" + rel + "'"; return false; }
        if (files.size() >= kMaxPackageFiles) { error = "plugin package has too many files (max 500)"; return false; }
        total += static_cast<size_t>(size);
        if (total > kMaxPackageBytes) { error = "plugin package exceeds 2 MiB"; return false; }
        files.push_back(rel);
    }
    std::sort(files.begin(), files.end());
    std::string manifest_text;
    if (!read_whole(dir / "plugin.json", manifest_text, 64u * 1024u, error)) {
        error = "plugin.json missing or unreadable: " + error;
        return false;
    }
    if (!parse_plugin_manifest(manifest_text, out, error)) return false;
    if (!std::binary_search(files.begin(), files.end(), out.entry)) {
        error = "entry file '" + out.entry + "' is not inside the plugin package";
        return false;
    }
    if (!out.icon.empty()) {
        if (!std::binary_search(files.begin(), files.end(), out.icon)) {
            error = "icon file '" + out.icon + "' is not inside the plugin package";
            return false;
        }
        const auto icon_size = fs::file_size(dir / fs::path(out.icon), ec);
        if (ec || icon_size > kMaxIconBytes) { error = "icon exceeds 512 KiB"; return false; }
    }
    hash = compute_package_hash(dir, files, error);
    if (hash.empty()) return false;
    if (files_out) *files_out = files;
    return true;
}

bool write_plugin_package(const fs::path& dir, const fs::path& out_zip, std::string& hash,
                          std::string& error) {
    PluginManifest manifest;
    std::vector<std::string> files;
    if (!validate_plugin_directory(dir, manifest, hash, error, &files)) return false;
    std::string zip;
    struct Central { std::string name; uint32_t crc, size, offset; };
    std::vector<Central> central;
    for (const auto& rel : files) {
        std::string data;
        if (!read_whole(dir / fs::path(rel), data, kMaxPackageBytes, error)) return false;
        Central c;
        c.name = rel;
        c.crc = crc32_bytes(data);
        c.size = static_cast<uint32_t>(data.size());
        c.offset = static_cast<uint32_t>(zip.size());
        put32(zip, 0x04034b50u);
        put16(zip, 20);           // version needed
        put16(zip, 0);            // flags
        put16(zip, 0);            // stored
        put16(zip, 0);            // fixed time 00:00:00
        put16(zip, 0x0021);       // fixed date 1980-01-01
        put32(zip, c.crc);
        put32(zip, c.size);
        put32(zip, c.size);
        put16(zip, static_cast<uint16_t>(rel.size()));
        put16(zip, 0);
        zip += rel;
        zip += data;
        central.push_back(std::move(c));
    }
    const uint32_t cd_offset = static_cast<uint32_t>(zip.size());
    for (const auto& c : central) {
        put32(zip, 0x02014b50u);
        put16(zip, 20);           // version made by
        put16(zip, 20);           // version needed
        put16(zip, 0);
        put16(zip, 0);            // stored
        put16(zip, 0);            // fixed time
        put16(zip, 0x0021);       // fixed date
        put32(zip, c.crc);
        put32(zip, c.size);
        put32(zip, c.size);
        put16(zip, static_cast<uint16_t>(c.name.size()));
        put16(zip, 0);            // extra
        put16(zip, 0);            // comment
        put16(zip, 0);            // disk start
        put16(zip, 0);            // internal attrs
        put32(zip, 0);            // external attrs (no unix mode bits)
        put32(zip, c.offset);
        zip += c.name;
    }
    const uint32_t cd_size = static_cast<uint32_t>(zip.size()) - cd_offset;
    put32(zip, 0x06054b50u);
    put16(zip, 0);
    put16(zip, 0);
    put16(zip, static_cast<uint16_t>(central.size()));
    put16(zip, static_cast<uint16_t>(central.size()));
    put32(zip, cd_size);
    put32(zip, cd_offset);
    put16(zip, 0);
    if (zip.size() > kMaxPackageBytes + 64u * 1024u) {
        error = "packaged archive exceeds size cap";
        return false;
    }
    if (out_zip.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(out_zip.parent_path(), ec);
    }
    return write_whole(out_zip, zip, error);
}

bool extract_plugin_package(const fs::path& zip_path, const fs::path& dest_dir, std::string& error) {
    error.clear();
    std::string zip;
    if (!read_whole(zip_path, zip, kMaxPackageBytes + 128u * 1024u, error)) return false;
    if (zip.size() < 22) { error = "not a valid .crumblt-plugin archive (too small)"; return false; }
    size_t eocd = std::string::npos;
    const size_t min_pos = zip.size() > 65557 ? zip.size() - 65557 : 0;
    for (size_t i = zip.size() - 22; ; --i) {
        if (get32(zip, i) == 0x06054b50u) { eocd = i; break; }
        if (i == min_pos) break;
    }
    if (eocd == std::string::npos) { error = "not a valid .crumblt-plugin archive (no end record)"; return false; }
    const uint16_t count = get16(zip, eocd + 10);
    const uint32_t cd_size = get32(zip, eocd + 12);
    const uint32_t cd_offset = get32(zip, eocd + 16);
    if (count == 0 || count > kMaxPackageFiles) { error = "plugin archive entry count out of range"; return false; }
    if (static_cast<uint64_t>(cd_offset) + cd_size > zip.size()) { error = "plugin archive central directory is out of range"; return false; }

    std::error_code ec;
    if (fs::exists(dest_dir, ec)) fs::remove_all(dest_dir, ec);
    fs::create_directories(dest_dir, ec);
    if (ec) { error = "cannot create plugin destination directory"; return false; }

    size_t pos = cd_offset;
    size_t total_uncompressed = 0;
    std::set<std::string> seen;
    for (uint16_t i = 0; i < count; ++i) {
        if (pos + 46 > zip.size() || get32(zip, pos) != 0x02014b50u) {
            error = "corrupt plugin archive central directory";
            return false;
        }
        const uint16_t flags = get16(zip, pos + 8);
        const uint16_t method = get16(zip, pos + 10);
        const uint32_t crc = get32(zip, pos + 16);
        const uint32_t comp_size = get32(zip, pos + 20);
        const uint32_t uncomp_size = get32(zip, pos + 24);
        const uint16_t name_len = get16(zip, pos + 28);
        const uint16_t extra_len = get16(zip, pos + 30);
        const uint16_t comment_len = get16(zip, pos + 32);
        const uint32_t ext_attrs = get32(zip, pos + 38);
        const uint32_t local_offset = get32(zip, pos + 42);
        if (pos + 46 + name_len + extra_len + comment_len > zip.size()) {
            error = "corrupt plugin archive entry header";
            return false;
        }
        const std::string name = zip.substr(pos + 46, name_len);
        pos += 46 + name_len + extra_len + comment_len;
        if (((ext_attrs >> 16) & 0xF000u) == 0xA000u) {
            error = "symlinks are not allowed in plugin archives: " + name;
            return false;
        }
        if (flags & 1u) { error = "encrypted plugin archives are not supported"; return false; }
        if (method != 0) { error = "unsupported compression in plugin archive (packages must be stored/uncompressed)"; return false; }
        if (comp_size != uncomp_size) { error = "corrupt stored entry sizes"; return false; }
        std::string perr;
        if (!is_valid_relative_path(name, &perr)) { error = "invalid archive path '" + name + "': " + perr; return false; }
        if (forbidden_extension(name)) { error = "forbidden file type in plugin archive: " + name; return false; }
        if (!seen.insert(name).second) { error = "duplicate archive entry: " + name; return false; }
        total_uncompressed += uncomp_size;
        if (total_uncompressed > kMaxPackageBytes) { error = "plugin archive expands beyond 2 MiB"; return false; }
        if (local_offset + 30 > zip.size() || get32(zip, local_offset) != 0x04034b50u) {
            error = "corrupt plugin archive local header";
            return false;
        }
        const uint16_t l_name = get16(zip, local_offset + 26);
        const uint16_t l_extra = get16(zip, local_offset + 28);
        const size_t data_off = static_cast<size_t>(local_offset) + 30 + l_name + l_extra;
        if (data_off + comp_size > zip.size()) { error = "plugin archive entry data out of range"; return false; }
        const std::string data = zip.substr(data_off, comp_size);
        if (crc32_bytes(data) != crc) { error = "plugin archive CRC mismatch for " + name; return false; }
        if (!write_whole(dest_dir / fs::path(name), data, error)) return false;
    }
    return true;
}

} // namespace crumblt::studio_plugins