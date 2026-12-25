#include "ws_parse.hpp"
#include <algorithm>
#include <cctype>
#include <algorithm>
namespace crumblt::ws_parse {
namespace {
std::string lower_ascii(std::string value) { std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); }); return value; }
std::string trim_ascii(const std::string& value) { const auto not_space = [](unsigned char c) { return !std::isspace(c); }; auto begin = std::find_if(value.begin(), value.end(), not_space); auto end = std::find_if(value.rbegin(), value.rend(), not_space).base(); if (begin >= end) return {}; return std::string(begin, end); }
bool is_tchar_ws(unsigned char c) { if (std::isalnum(c)) return true; switch (c) { case 33: case 35: case 36: case 37: case 38: case 39: case 42: case 43: case 45: case 46: case 94: case 95: case 96: case 124: case 126: return true; default: return false; } }
bool has_ctl_ws_impl(const std::string& value, bool allow_tab = false) { for (unsigned char c : value) { if (c == 0x7f) return true; if (c < 0x20 && !(allow_tab && (c == 9))) return true; } return false; }
} // namespace
bool has_ctl_ws(const std::string& value, bool allow_tab) { return has_ctl_ws_impl(value, allow_tab); }




bool valid_ws_key_hdr(const std::string& key) {
    if (key.size() != 24 || key[22] != '=' || key[23] != '=') return false;
    for (size_t i = 0; i < 22; ++i) {
        const unsigned char c = static_cast<unsigned char>(key[i]);
        if (!(std::isalnum(c) || c == '+' || c == '/')) return false;
    }
    const std::string alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const size_t index = alphabet.find(key[21]);
    return index != std::string::npos && (index & 0x0F) == 0;
}

bool parse_strict_headers(const std::string& header_block,
                          std::vector<std::pair<std::string, std::string>>& headers,
                          std::string& error) {
    headers.clear();
    size_t pos = 0;
    size_t count = 0;
    while (pos < header_block.size()) {
        const size_t next = header_block.find("\r\n", pos);
        const std::string line = next == std::string::npos
            ? header_block.substr(pos) : header_block.substr(pos, next - pos);
        pos = next == std::string::npos ? header_block.size() : next + 2;
        if (line.empty()) {
            error = "empty header line";
            return false;
        }
        if (++count > 100) {
            error = "too many headers";
            return false;
        }
        if (line[0] == ' ' || line[0] == '\t') {
            error = "obsolete header folding";
            return false;
        }
        if (has_ctl_ws_impl(line)) {
            error = "control character in header";
            return false;
        }
        const size_t colon = line.find(':');
        if (colon == std::string::npos || colon == 0) {
            error = "malformed header";
            return false;
        }
        std::string name = lower_ascii(line.substr(0, colon));
        for (unsigned char c : name) {
            if (!is_tchar_ws(c)) {
                error = "invalid header name";
                return false;
            }
        }
        for (const auto& existing : headers) {
            if (existing.first == name) {
                error = "duplicate header";
                return false;
            }
        }
        std::string value = trim_ascii(line.substr(colon + 1));
        if (has_ctl_ws_impl(value, true)) {
            error = "control character in header value";
            return false;
        }
        headers.emplace_back(std::move(name), std::move(value));
    }
    return true;
}

std::string ws_header_get(const std::vector<std::pair<std::string, std::string>>& headers,
                          const std::string& name) {
    for (const auto& [key, value] : headers) {
        if (key == name) return value;
    }
    return {};
}

bool valid_ws_host_header(const std::string& host) {
    if (host.empty() || host.size() > 255 || has_ctl_ws_impl(host)) return false;
    if (host.find_first_of(" /\\@#?") != std::string::npos) return false;
    return true;
}


} // namespace crumblt::ws_parse
