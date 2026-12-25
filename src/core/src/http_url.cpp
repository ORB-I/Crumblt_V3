#include "http_url_internal.hpp"
#include <algorithm>
#include <cctype>
namespace crumblt::http {
std::string lower_ascii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

std::string trim_ascii(const std::string& value) {
    const auto not_space = [](unsigned char c) { return !std::isspace(c); };
    auto begin = std::find_if(value.begin(), value.end(), not_space);
    auto end = std::find_if(value.rbegin(), value.rend(), not_space).base();
    if (begin >= end) return {};
    return std::string(begin, end);
}

constexpr size_t kMaxUrlBytes = 4096;
constexpr size_t kMaxHostBytes = 255;

bool has_ctl_or_space(const std::string& value) {
    for (unsigned char c : value) {
        if (c <= 0x20 || c >= 0x7f) return true;
    }
    return false;
}

bool valid_host_name(const std::string& host) {
    if (host.empty() || host.size() > kMaxHostBytes) return false;
    for (unsigned char c : host) {
        if (c <= 0x20 || c >= 0x7f) return false;
        if (c == '/' || c == '\\' || c == '@' || c == '?' || c == '#' || c == '[' || c == ']') {
            return false;
        }
    }
    return true;
}

bool valid_header_name_impl(const std::string& name) {
    if (name.empty() || name.size() > 128) return false;
    for (unsigned char c : name) {
        const bool token = std::isalnum(c) || c == '!' || c == '#' || c == '$' || c == '%' ||
                           c == '&' || c == '\'' || c == '*' || c == '+' || c == '-' ||
                           c == '.' || c == '^' || c == '_' || c == '`' || c == '|' || c == '~';
        if (!token) return false;
    }
    return true;
}

bool valid_header_value_impl(const std::string& value) {
    if (value.size() > 8192) return false;
    for (unsigned char c : value) {
        if (c == '\r' || c == '\n' || c == 0 || c == 0x7f) return false;
        if (c < 0x20 && c != '\t') return false;
    }
    return true;
}

bool valid_method_token_impl(const std::string& method) {
    if (method.empty() || method.size() > 32) return false;
    for (unsigned char c : method) {
        if (!(std::isupper(c) || c == '_' || c == '-')) return false;
    }
    return true;
}

bool valid_request_target(const std::string& target) {
    if (target.empty() || target.size() > 4096 || target.front() != '/') return false;
    for (unsigned char c : target) {
        if (c <= 0x20 || c >= 0x7f || c == '#') return false;
    }
    return true;
}

bool parse_url(const std::string& raw, ParsedUrl& out, std::string& error) {
    std::string url = trim_ascii(raw);
    if (url.empty() || url.size() > kMaxUrlBytes || has_ctl_or_space(url)) {
        error = "empty, oversized, or invalid URL";
        return false;
    }
    const std::string lower = lower_ascii(url);
    if (lower.rfind("https://", 0) == 0) {
        out.tls = true;
        url = url.substr(8);
    } else if (lower.rfind("wss://", 0) == 0) {
        out.tls = true;
        url = url.substr(6);
    } else if (lower.rfind("http://", 0) == 0) {
        out.tls = false;
        url = url.substr(7);
    } else if (lower.rfind("ws://", 0) == 0) {
        out.tls = false;
        url = url.substr(5);
    } else if (url.find("://") != std::string::npos) {
        error = "unsupported URL scheme (expected http, https, ws or wss)";
        return false;
    }
    const uint16_t default_port = out.tls ? 443 : 80;
    const size_t slash = url.find('/');
    std::string authority = slash == std::string::npos ? url : url.substr(0, slash);
    out.target = slash == std::string::npos ? "/" : url.substr(slash);
    if (out.target.size() > 4096 || !valid_request_target(out.target)) {
        error = "invalid request target";
        return false;
    }
    if (authority.empty() || authority.find('@') != std::string::npos) {
        error = "missing host or credentials in URL are not allowed";
        return false;
    }
    std::string port_text;
    if (authority.front() == '[') {
        const size_t close = authority.find(']');
        if (close == std::string::npos) {
            error = "invalid IPv6 host";
            return false;
        }
        out.host = authority.substr(1, close - 1);
        if (close + 1 < authority.size()) {
            if (authority[close + 1] != ':') {
                error = "invalid authority";
                return false;
            }
            port_text = authority.substr(close + 2);
        }
    } else {
        const size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            out.host = authority.substr(0, colon);
            port_text = authority.substr(colon + 1);
        } else {
            out.host = authority;
        }
    }
    if (!port_text.empty() || (authority.back() == ':')) {
        if (port_text.empty()) {
            error = "missing port";
            return false;
        }
        long port = 0;
        for (char c : port_text) {
            if (c < '0' || c > '9') {
                error = "invalid port";
                return false;
            }
            port = port * 10 + (c - '0');
            if (port > 65535) {
                error = "port out of range";
                return false;
            }
        }
        if (port == 0) {
            error = "invalid port";
            return false;
        }
        out.port = static_cast<uint16_t>(port);
    } else {
        out.port = default_port;
    }
    if (!valid_host_name(out.host)) {
        error = "invalid host";
        return false;
    }
    return true;
}

uint16_t default_port_for(const ParsedUrl& url) {
    return url.tls ? 443 : 80;
}

std::string format_authority(const std::string& host, uint16_t port, uint16_t default_port) {
    std::string authority;
    if (host.find(':') != std::string::npos && !(host.size() >= 2 && host.front() == '[')) {
        authority = "[" + host + "]";
    } else {
        authority = host;
    }
    if (port != default_port) authority += ":" + std::to_string(port);
    return authority;
}


bool valid_header_name(const std::string& name) { return valid_header_name_impl(name); }
bool valid_header_value(const std::string& value) { return valid_header_value_impl(value); }
bool valid_method_token(const std::string& method) { return valid_method_token_impl(method); }
std::string url_encode_component(const std::string& value) {
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[(c >> 4) & 0xF]);
            out.push_back(hex[c & 0xF]);
        }
    }
    return out;
}

std::string url_decode_component(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    auto hex_value = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '%' && i + 2 < value.size()) {
            const int hi = hex_value(value[i + 1]);
            const int lo = hex_value(value[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        if (value[i] == '+') {
            out.push_back(' ');
        } else {
            out.push_back(value[i]);
        }
    }
    return out;
}

std::string join_url(const std::string& base, const std::string& path) {
    std::string result = trim_ascii(base);
    while (!result.empty() && result.back() == '/') result.pop_back();
    if (path.empty()) return result;
    if (path.front() == '/') return result + path;
    return result + "/" + path;
}

bool parse_base_url(const std::string& base, std::string& host, uint16_t& port,
                    std::string& error, bool* tls_out) {
    ParsedUrl parsed;
    if (!parse_url(base, parsed, error)) return false;
    host = parsed.host;
    port = parsed.port;
    if (tls_out) *tls_out = parsed.tls;
    return true;
}


bool host_is_loopback(const std::string& raw_host) {
    std::string host = lower_ascii(trim_ascii(raw_host));
    while (!host.empty() && (host.front() == '[' || host.front() == '"')) host.erase(host.begin());
    while (!host.empty() && (host.back() == ']' || host.back() == '"')) host.pop_back();
    if (host == "localhost" || host == "::1" || host == "0:0:0:0:0:0:0:1") return true;
    if (host.rfind("127.", 0) == 0) {
        int parts = 0; size_t start = 0;
        while (start < host.size()) {
            size_t dot = host.find('.', start);
            std::string part = host.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
            if (part.empty() || part.size() > 3) return false;
            for (char c : part) if (c < '0' || c > '9') return false;
            ++parts;
            if (dot == std::string::npos) break;
            start = dot + 1;
        }
        return parts == 4;
    }
    return false;
}

bool validate_secure_url(const std::string& url_or_host, bool tls,
                         const SecureUrlPolicy& policy, std::string& error) {
    if (tls) return true;
    std::string host = url_or_host;
    std::string parsed_error;
    ParsedUrl parsed;
    if (parse_url(url_or_host, parsed, parsed_error)) host = parsed.host;
    if (host_is_loopback(host)) return true;
    if (policy.allow_plaintext_remote) return true;
    error = "refusing plaintext connection to non-loopback host '" + host +
            "': a client token would be sent unencrypted. Use https:// (wss://) "
            "or rebuild with CRUMBLT_ALLOW_PLAINTEXT_REMOTE=ON for local dev.";
    return false;
}

bool resolve_supervisor_endpoint(const std::string& raw, SupervisorEndpoint& out,
                                 std::string& error,
                                 const SecureUrlPolicy& policy) {
    std::string text = trim_ascii(raw);
    if (text.empty()) text = "http://127.0.0.1:8080";
    const std::string lower = lower_ascii(text);
    if (lower.find("://") == std::string::npos) {
        text = "http://" + text;
    } else if (lower.rfind("http://", 0) != 0 && lower.rfind("https://", 0) != 0 &&
               lower.rfind("ws://", 0) != 0 && lower.rfind("wss://", 0) != 0) {
        error = "unsupported supervisor URL scheme (expected http, https, ws or wss)";
        return false;
    }
    ParsedUrl parsed;
    if (!parse_url(text, parsed, error)) return false;
    out = SupervisorEndpoint{};
    out.tls = parsed.tls;
    out.host = parsed.host;
    out.port = parsed.port;
    out.ws_scheme = out.tls ? "wss" : "ws";
    const uint16_t default_port = out.tls ? 443 : 80;
    if (!validate_secure_url(text, out.tls, policy, error)) return false;
    out.base_url = std::string(out.tls ? "https://" : "http://") +
                   format_authority(out.host, out.port, default_port);
    return true;
}

bool derive_ws_url(const std::string& supervisor_raw, const std::string& path,
                   std::string& ws_url_out, std::string& error,
                   const SecureUrlPolicy& policy) {
    SupervisorEndpoint endpoint;
    if (!resolve_supervisor_endpoint(supervisor_raw, endpoint, error, policy)) return false;
    if (!validate_secure_url(supervisor_raw, endpoint.tls, policy, error)) return false;
    const uint16_t default_port = endpoint.tls ? 443 : 80;
    std::string clean_path = trim_ascii(path);
    if (clean_path.empty()) clean_path = "/";
    if (clean_path.front() != '/') clean_path.insert(clean_path.begin(), '/');
    ws_url_out = endpoint.ws_scheme + "://" +
                 format_authority(endpoint.host, endpoint.port, default_port) + clean_path;
    return true;
}

} // namespace crumblt::http
