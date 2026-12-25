#include "crumblt/core/ws_url.hpp"
#include <algorithm>
#include <cctype>
namespace crumblt::ws_url {
bool has_ctl(const std::string& value) { for (unsigned char c : value) { if (c == 0x7f) return true; if (c < 0x20) return true; } return false; }
std::string trim_ascii_copy(const std::string& value) { const auto not_space = [](unsigned char c) { return !std::isspace(c); }; auto b = std::find_if(value.begin(), value.end(), not_space); auto e = std::find_if(value.rbegin(), value.rend(), not_space).base(); if (b >= e) return {}; return std::string(b, e); }
std::string lower_ascii_copy(std::string value) { std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); }); return value; }
ParsedUrl parse_ws_url(const std::string& url) {
    ParsedUrl out;
    if (url.empty() || url.size() > 2048) return out;
    const std::string text = trim_ascii_copy(url);
    if (text.empty() || has_ctl(text) || text.find(' ') != std::string::npos || text.find('#') != std::string::npos) return out;
    const std::string lower = lower_ascii_copy(text);
    size_t offset = 0; bool tls = false;
    if (lower.rfind("wss://", 0) == 0) { offset = 6; tls = true; }
    else if (lower.rfind("ws://", 0) == 0) { offset = 5; tls = false; }
    else return out;
    std::string rest = text.substr(offset);
    const size_t slash = rest.find('/');
    std::string authority = slash == std::string::npos ? rest : rest.substr(0, slash);
    std::string path = slash == std::string::npos ? "/" : rest.substr(slash);
    if (authority.empty() || authority.size() > 255 || authority.find_first_of("@\\?#") != std::string::npos) return out;
    if (path.empty() || path[0] != '/' || path.size() > 2048 || has_ctl(path) || path.find(' ') != std::string::npos) return out;
    std::string host = authority;
    uint16_t port = tls ? 443 : 80;
    if (authority.front() == '[') {
        const size_t close = authority.find(']');
        if (close == std::string::npos || close <= 1) return out;
        host = authority.substr(1, close - 1);
        for (unsigned char c : host) if (!(std::isxdigit(c) || c == ':' || c == '.')) return out;
        const std::string tail = authority.substr(close + 1);
        if (!tail.empty()) {
            if (tail[0] != ':' || tail.size() < 2 || tail.size() > 6) return out;
            for (size_t i = 1; i < tail.size(); ++i) if (!std::isdigit(static_cast<unsigned char>(tail[i]))) return out;
            const long value = std::stol(tail.substr(1));
            if (value <= 0 || value > 65535) return out;
            port = static_cast<uint16_t>(value);
        }
    } else {
        const size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            if (authority.find(':') != colon) return out;
            host = authority.substr(0, colon);
            const std::string port_text = authority.substr(colon + 1);
            if (port_text.empty() || port_text.size() > 5) return out;
            long value = 0;
            for (char c : port_text) { if (c < '0' || c > '9') return out; value = value * 10 + (c - '0'); if (value > 65535) return out; }
            if (value <= 0) return out;
            port = static_cast<uint16_t>(value);
        }
        if (host.empty() || host.size() > 255) return out;
        for (unsigned char c : host) if (!(std::isalnum(c) || c == '.' || c == '-')) return out;
        if (host.front() == '.' || host.front() == '-') return out;
    }
    if (host.empty()) return out;
    out.valid = true; out.tls = tls; out.host = host; out.port = port; out.path = path.empty() ? "/" : path;
    return out;
}
} // namespace crumblt::ws_url
