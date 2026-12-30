#include "http_server_parse.hpp"
#include "crumblt/core/http_client.hpp"
#include "crumblt/core/io.hpp"
#include <algorithm>
#include <cctype>
namespace crumblt::sup_parse {
namespace {
std::string lower_ascii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

std::string trim_ows(const std::string& value) {
    size_t begin = 0;
    while (begin < value.size() && (value[begin] == ' ' || value[begin] == '\t')) ++begin;
    size_t end = value.size();
    while (end > begin && (value[end - 1] == ' ' || value[end - 1] == '\t')) --end;
    return value.substr(begin, end - begin);
}

bool is_tchar(unsigned char c) {
    if (std::isalnum(c)) return true;
    switch (c) {
        case '!': case '#': case '$': case '%': case '&': case '\'':
        case '*': case '+': case '-': case '.': case '^': case '_':
        case '`': case '|': case '~':
            return true;
        default:
            return false;
    }
}

bool has_ctl(const std::string& value, bool allow_tab = false) {
    for (unsigned char c : value) {
        if (c == 0x7f) return true;
        if (c < 0x20 && !(allow_tab && c == '\t')) return true;
    }
    return false;
}


inline constexpr size_t kMaxRequestTargetBytes = 8192u;
inline constexpr size_t kMaxHeaderCount = 100u;
} // namespace
std::map<std::string, std::string> parse_query(const std::string& query) {
    std::map<std::string, std::string> params;
    size_t pos = 0;
    while (pos <= query.size()) {
        const size_t amp = query.find('&', pos);
        const std::string pair = query.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
        if (!pair.empty()) {
            const size_t eq = pair.find('=');
            const std::string key = pair.substr(0, eq);
            const std::string value = eq == std::string::npos ? std::string{} : pair.substr(eq + 1);
            params[crumblt::http::url_decode_component(key)] =
                crumblt::http::url_decode_component(value);
        }
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return params;
}

// Validates an authority (Host header or Origin authority) and extracts its
// lower-case hostname without brackets/port.
bool parse_authority_host(std::string authority, std::string& host_out) {
    if (authority.empty() || authority.size() > 255) return false;
    if (has_ctl(authority) || authority.find_first_of(" /\\@#?") != std::string::npos) return false;
    std::string host;
    if (authority.front() == '[') {
        const size_t close = authority.find(']');
        if (close == std::string::npos || close <= 1) return false;
        host = authority.substr(1, close - 1);
        for (unsigned char c : host) {
            if (!(std::isxdigit(c) || c == ':' || c == '.')) return false;
        }
        const std::string rest = authority.substr(close + 1);
        if (!rest.empty()) {
            if (rest[0] != ':' || rest.size() < 2 || rest.size() > 6) return false;
            for (size_t i = 1; i < rest.size(); ++i) {
                if (!std::isdigit(static_cast<unsigned char>(rest[i]))) return false;
            }
        }
    } else {
        const size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            if (authority.find(':') != colon) return false; // unbracketed IPv6
            const std::string port = authority.substr(colon + 1);
            if (port.empty() || port.size() > 5) return false;
            for (unsigned char c : port) {
                if (!std::isdigit(c)) return false;
            }
            host = authority.substr(0, colon);
        } else {
            host = authority;
        }
        if (host.empty()) return false;
        for (unsigned char c : host) {
            if (!(std::isalnum(c) || c == '.' || c == '-')) return false;
        }
        if (host.front() == '.' || host.front() == '-') return false;
    }
    host_out = lower_ascii(host);
    return !host_out.empty();
}

bool validate_origin(const std::string& origin, const std::string& host_header) {
    if (origin.empty() || origin == "null") return false;
    std::string rest;
    if (origin.rfind("http://", 0) == 0) rest = origin.substr(7);
    else if (origin.rfind("https://", 0) == 0) rest = origin.substr(8);
    else return false;
    if (const size_t slash = rest.find('/'); slash != std::string::npos) {
        if (slash + 1 != rest.size()) return false;
        rest.resize(slash);
    }
    if (rest.find_first_of("?#") != std::string::npos) return false;
    std::string origin_host;
    std::string host_host;
    if (!parse_authority_host(rest, origin_host)) return false;
    if (!parse_authority_host(host_header, host_host)) return false;
    return origin_host == host_host;
}

std::string normalize_origin(const std::string& origin) {
    if (origin.empty() || origin.size() > 255) return {};
    std::string rest;
    if (origin.rfind("http://", 0) == 0) rest = origin.substr(7);
    else if (origin.rfind("https://", 0) == 0) rest = origin.substr(8);
    else return {};
    while (!rest.empty() && rest.back() == '/') rest.pop_back();
    if (rest.find_first_of("/?#@ \t") != std::string::npos) return {};
    std::string host;
    if (!parse_authority_host(rest, host)) return {};
    // Origin host is case-insensitive; lower-case the whole authority
    // (host already lower-cased; any IPv6 literal hex letters too).
    const std::string scheme = origin.rfind("https://", 0) == 0 ? "https://" : "http://";
    std::string authority = rest;
    for (char& c : authority) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return scheme + authority;
}

bool origin_in_allowlist(const std::string& origin, const std::vector<std::string>& allowed_origins) {
    const std::string want = normalize_origin(origin);
    if (want.empty()) return false;
    for (const auto& entry : allowed_origins) {
        const std::string normalized = normalize_origin(entry);
        if (!normalized.empty() && normalized == want) return true;
    }
    return false;
}

bool parse_decimal_size(const std::string& text, size_t& value) {
    if (text.empty() || text.size() > 18) return false;
    size_t result = 0;
    for (unsigned char c : text) {
        if (!std::isdigit(c)) return false;
        const size_t digit = static_cast<size_t>(c - '0');
        if (result > (static_cast<size_t>(-1) - digit) / 10) return false;
        result = result * 10 + digit;
    }
    value = result;
    return true;
}

// Parses and strictly validates a complete request header block.
int parse_request_headers(const std::string& header_block, crumblt::sup::HttpRequest& request,
                          size_t& content_length, bool& has_content_length,
                          bool& chunked, bool& wants_continue, std::string& error,
                          const std::vector<std::string>* cors_origins) {
    content_length = 0;
    has_content_length = false;
    chunked = false;
    wants_continue = false;

    size_t line_end = header_block.find("\r\n");
    std::string request_line = line_end == std::string::npos
        ? header_block : header_block.substr(0, line_end);
    if (request_line.empty() || has_ctl(request_line)) {
        error = "malformed request line";
        return 400;
    }
    const size_t sp1 = request_line.find(' ');
    const size_t sp2 = sp1 == std::string::npos ? std::string::npos : request_line.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos ||
        request_line.find(' ', sp2 + 1) != std::string::npos) {
        error = "malformed request line";
        return 400;
    }
    request.method = request_line.substr(0, sp1);
    request.target = request_line.substr(sp1 + 1, sp2 - sp1 - 1);
    request.version = request_line.substr(sp2 + 1);
    if (request.method.empty() || request.method.size() > 16) {
        error = "invalid method";
        return 400;
    }
    for (unsigned char c : request.method) {
        if (!is_tchar(c)) {
            error = "invalid method";
            return 400;
        }
    }
    if (request.version != "HTTP/1.1") {
        error = "unsupported HTTP version";
        return request.version.rfind("HTTP/", 0) == 0 ? 505 : 400;
    }
    if (request.target.empty() || request.target.size() > kMaxRequestTargetBytes ||
        request.target[0] != '/' || has_ctl(request.target) ||
        request.target.find('#') != std::string::npos) {
        error = "invalid request target";
        return 400;
    }
    {
        const size_t q = request.target.find('?');
        const std::string raw_path = q == std::string::npos ? request.target : request.target.substr(0, q);
        request.path = crumblt::http::url_decode_component(raw_path);
        if (request.path.empty() || request.path[0] != '/' || request.path.size() > 4096 ||
            has_ctl(request.path) || request.path.find('\\') != std::string::npos ||
            request.path.find('\0') != std::string::npos) {
            error = "invalid request path";
            return 400;
        }
        size_t seg = 0;
        while (seg <= request.path.size()) {
            const size_t slash = request.path.find('/', seg);
            const std::string segment = request.path.substr(
                seg, slash == std::string::npos ? std::string::npos : slash - seg);
            if (segment == "." || segment == "..") {
                error = "invalid request path";
                return 400;
            }
            if (slash == std::string::npos) break;
            seg = slash + 1;
        }
        if (q != std::string::npos) {
            request.query = request.target.substr(q + 1);
            if (request.query.size() > 4096) {
                error = "query string too long";
                return 400;
            }
            request.query_params = parse_query(request.query);
        }
    }

    size_t pos = line_end == std::string::npos ? header_block.size() : line_end + 2;
    size_t count = 0;
    while (pos < header_block.size()) {
        const size_t next = header_block.find("\r\n", pos);
        const std::string line = next == std::string::npos
            ? header_block.substr(pos) : header_block.substr(pos, next - pos);
        pos = next == std::string::npos ? header_block.size() : next + 2;
        if (line.empty()) {
            error = "malformed header block";
            return 400;
        }
        if (++count > kMaxHeaderCount) {
            error = "too many headers";
            return 431;
        }
        if (line[0] == ' ' || line[0] == '\t') {
            error = "obsolete header folding is not allowed";
            return 400;
        }
        if (has_ctl(line)) {
            error = "control character in header";
            return 400;
        }
        const size_t colon = line.find(':');
        if (colon == std::string::npos || colon == 0) {
            error = "malformed header";
            return 400;
        }
        const std::string name = lower_ascii(line.substr(0, colon));
        for (unsigned char c : name) {
            if (!is_tchar(c)) {
                error = "invalid header name";
                return 400;
            }
        }
        std::string value = trim_ows(line.substr(colon + 1));
        if (has_ctl(value, true)) {
            error = "control character in header value";
            return 400;
        }
        if (request.headers.count(name)) {
            error = "duplicate header: " + name;
            return 400;
        }
        request.headers.emplace(name, std::move(value));
    }

    const std::string host_header = request.header("host");
    std::string host_only;
    if (host_header.empty() || !parse_authority_host(host_header, host_only)) {
        error = "missing or invalid Host header";
        return 400;
    }
    const std::string origin = request.header("origin");
    if (!origin.empty() && !validate_origin(origin, host_header)) {
        if (!cors_origins || !origin_in_allowlist(origin, *cors_origins)) {
            error = "cross-origin requests are not allowed";
            return 403;
        }
    }

    const std::string transfer_encoding = request.header("transfer-encoding");
    if (!transfer_encoding.empty()) {
        if (lower_ascii(transfer_encoding) != "chunked") {
            error = "unsupported Transfer-Encoding";
            return 400;
        }
        chunked = true;
    }
    const std::string length_header = request.header("content-length");
    if (!length_header.empty()) {
        if (chunked) {
            error = "Content-Length is not allowed with Transfer-Encoding";
            return 400;
        }
        if (!parse_decimal_size(length_header, content_length)) {
            error = "invalid Content-Length";
            return 400;
        }
        has_content_length = true;
    }
    const std::string expect = request.header("expect");
    if (!expect.empty()) {
        if (lower_ascii(expect) != "100-continue") {
            error = "unsupported Expect header";
            return 417;
        }
        wants_continue = true;
    }
    return 0;
}


bool valid_header_name(const std::string& name) {
    if (name.empty()) return false;
    for (unsigned char c : name) {
        if (!is_tchar(c)) return false;
    }
    return true;
}

} // namespace crumblt::sup_parse
