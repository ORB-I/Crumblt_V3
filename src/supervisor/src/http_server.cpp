#include "http_server.hpp"
#include "crumblt/core/http_client.hpp"
#include "crumblt/core/json.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <sstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
using sup_socket_t = SOCKET;
static constexpr sup_socket_t kSupInvalid = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
using sup_socket_t = int;
static constexpr sup_socket_t kSupInvalid = -1;
#endif

namespace crumblt::sup {

namespace {

constexpr size_t kMaxHeaderBytes = 32u * 1024u;
constexpr size_t kMaxRequestTargetBytes = 8192u;
constexpr size_t kMaxHeaderCount = 100u;
constexpr size_t kMaxConnections = 128u;
constexpr int kHeaderTimeoutMs = 10000;
constexpr int kBodyTimeoutMs = 30000;
constexpr int kResponseTimeoutMs = 10000;
constexpr uintptr_t kInvalidListen = static_cast<uintptr_t>(~0);

using Clock = std::chrono::steady_clock;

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

bool has_crlf(const std::string& value) {
    return value.find('\r') != std::string::npos || value.find('\n') != std::string::npos;
}

void close_sup_socket(sup_socket_t s) {
    if (s == kSupInvalid) return;
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}

bool ensure_winsock(std::string& error) {
#ifdef _WIN32
    static bool initialized = false;
    if (!initialized) {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            error = "WSAStartup failed";
            return false;
        }
        initialized = true;
    }
#else
    (void)error;
#endif
    return true;
}

bool set_nonblocking(sup_socket_t sock, bool enabled) {
#ifdef _WIN32
    u_long mode = enabled ? 1ul : 0ul;
    return ioctlsocket(sock, FIONBIO, &mode) == 0;
#else
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags < 0) return false;
    if (enabled) flags |= O_NONBLOCK;
    else flags &= ~O_NONBLOCK;
    return fcntl(sock, F_SETFL, flags) == 0;
#endif
}

bool would_block() {
#ifdef _WIN32
    const int err = WSAGetLastError();
    return err == WSAEWOULDBLOCK || err == WSAEINPROGRESS;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
}

void set_socket_timeout(sup_socket_t sock, int timeout_ms) {
#ifdef _WIN32
    DWORD timeout = static_cast<DWORD>(std::max(1, timeout_ms));
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
#else
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

const char* status_text(int status) {
    switch (status) {
        case 200: return "OK";
        case 201: return "Created";
        case 204: return "No Content";
        case 400: return "Bad Request";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 408: return "Request Timeout";
        case 409: return "Conflict";
        case 411: return "Length Required";
        case 413: return "Payload Too Large";
        case 417: return "Expectation Failed";
        case 422: return "Unprocessable Entity";
        case 426: return "Upgrade Required";
        case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 505: return "HTTP Version Not Supported";
        case 507: return "Insufficient Storage";
        default: return "OK";
    }
}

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
int parse_request_headers(const std::string& header_block, HttpRequest& request,
                          size_t& content_length, bool& has_content_length,
                          bool& chunked, bool& wants_continue, std::string& error) {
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
        error = "cross-origin requests are not allowed";
        return 403;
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

bool valid_header_name(const std::string& name) {
    if (name.empty()) return false;
    for (unsigned char c : name) {
        if (!is_tchar(c)) return false;
    }
    return true;
}

std::string serialize_response(const HttpResponse& response) {
    std::ostringstream ss;
    ss << "HTTP/1.1 " << response.status << " " << status_text(response.status) << "\r\n";
    ss << "Content-Type: " << sanitize_header_value(response.content_type) << "\r\n";
    ss << "Content-Length: " << response.body.size() << "\r\n";
    ss << "Connection: close\r\n";
    ss << "Cache-Control: no-store\r\n";
    ss << "X-Content-Type-Options: nosniff\r\n";
    ss << "Referrer-Policy: no-referrer\r\n";
    for (const auto& [key, value] : response.headers) {
        if (!valid_header_name(key)) continue;
        ss << key << ": " << sanitize_header_value(value) << "\r\n";
    }
    ss << "\r\n";
    ss << response.body;
    return ss.str();
}

} // namespace

struct HttpServer::Connection {
    enum class Phase { Headers, Body, Chunked, Write };
    sup_socket_t sock{kSupInvalid};
    std::string remote_ip;
    std::string input;
    std::string output;
    std::string control;
    size_t output_offset{0};
    size_t control_offset{0};
    HttpRequest request;
    Phase phase{Phase::Headers};
    Clock::time_point deadline{};
    size_t limit{0};
    size_t content_length{0};
    size_t decoded_size{0};
    size_t chunk_remaining{0};
    size_t trailer_bytes{0};
    int trailer_count{0};
    int chunk_phase{0}; // 0=size, 1=data, 2=data CRLF, 3=trailers
    bool peer_closed{false};
    bool wants_continue{false};
    bool continue_sent{false};
    bool dead{false};
};

std::string HttpRequest::header(const std::string& name) const {
    auto it = headers.find(lower_ascii(name));
    return it == headers.end() ? std::string{} : it->second;
}

std::string HttpRequest::query_param(const std::string& name) const {
    auto it = query_params.find(name);
    return it == query_params.end() ? std::string{} : it->second;
}

HttpResponse HttpResponse::json(int status, const std::string& body) {
    HttpResponse response;
    response.status = status;
    response.content_type = "application/json";
    response.body = body;
    return response;
}

HttpResponse HttpResponse::text(int status, const std::string& body, const std::string& content_type) {
    HttpResponse response;
    response.status = status;
    response.content_type = content_type;
    response.body = body;
    return response;
}

HttpServer::HttpServer(size_t max_upload_bytes, size_t max_body_bytes)
    : max_upload_bytes_(max_upload_bytes), max_body_bytes_(max_body_bytes) {}

HttpServer::~HttpServer() {
    stop();
}

bool HttpServer::start(const std::string& bind_host, uint16_t port, std::string& error) {
    if (!ensure_winsock(error)) return false;
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags = AI_PASSIVE;
    addrinfo* result = nullptr;
    const std::string port_text = std::to_string(port);
    const int gai = getaddrinfo(bind_host.empty() ? nullptr : bind_host.c_str(), port_text.c_str(), &hints, &result);
    if (gai != 0 || !result) {
        error = "could not resolve bind address " + bind_host;
        return false;
    }
    sup_socket_t sock = kSupInvalid;
    for (addrinfo* ai = result; ai != nullptr; ai = ai->ai_next) {
        sock = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (sock == kSupInvalid) continue;
        int yes = 1;
        setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
        if (bind(sock, ai->ai_addr, static_cast<int>(ai->ai_addrlen)) == 0 &&
            listen(sock, 64) == 0) {
            break;
        }
        close_sup_socket(sock);
        sock = kSupInvalid;
    }
    freeaddrinfo(result);
    if (sock == kSupInvalid) {
        error = "could not bind " + bind_host + ":" + port_text;
        return false;
    }
    if (!set_nonblocking(sock, true)) {
        close_sup_socket(sock);
        error = "could not configure listening socket";
        return false;
    }
    sockaddr_in bound{};
    socklen_t len = sizeof(bound);
    if (getsockname(sock, reinterpret_cast<sockaddr*>(&bound), &len) == 0) {
        bound_port_ = ntohs(bound.sin_port);
    } else {
        bound_port_ = port;
    }
    listen_socket_ = static_cast<uintptr_t>(sock);
    return true;
}

void HttpServer::stop() {
    for (auto& conn : connections_) {
        if (conn && conn->sock != kSupInvalid) {
            close_sup_socket(conn->sock);
            conn->sock = kSupInvalid;
        }
    }
    connections_.clear();
    if (listen_socket_ == kInvalidListen) return;
    auto sock = static_cast<sup_socket_t>(listen_socket_);
    close_sup_socket(sock);
    listen_socket_ = kInvalidListen;
}

void HttpServer::poll(int timeout_ms, const Handler& handler) {
    if (listen_socket_ == kInvalidListen) return;
    auto listen_sock = static_cast<sup_socket_t>(listen_socket_);

    fd_set read_set;
    fd_set write_set;
    FD_ZERO(&read_set);
    FD_ZERO(&write_set);
    FD_SET(listen_sock, &read_set);
    int max_fd = static_cast<int>(listen_sock);
    for (const auto& conn : connections_) {
        if (!conn || conn->dead || conn->sock == kSupInvalid) continue;
        const int fd = static_cast<int>(conn->sock);
        if (conn->phase == Connection::Phase::Write) {
            FD_SET(conn->sock, &write_set);
        } else {
            FD_SET(conn->sock, &read_set);
            if (!conn->control.empty() && conn->control_offset < conn->control.size()) {
                FD_SET(conn->sock, &write_set);
            }
        }
        if (fd > max_fd) max_fd = fd;
    }

    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    const int ready = select(max_fd + 1, &read_set, &write_set, nullptr, &tv);
    const Clock::time_point now = Clock::now();

    if (ready > 0 && FD_ISSET(listen_sock, &read_set)) {
        while (true) {
            sockaddr_storage client_addr{};
            socklen_t addr_len = sizeof(client_addr);
            sup_socket_t client = accept(listen_sock, reinterpret_cast<sockaddr*>(&client_addr), &addr_len);
            if (client == kSupInvalid) {
                if (would_block()) break;
                break;
            }
            if (connections_.size() >= kMaxConnections) {
                HttpResponse busy = HttpResponse::json(503, "{\"error\":\"too many connections\"}");
                const std::string data = serialize_response(busy);
                send(client, data.data(), static_cast<int>(std::min<size_t>(data.size(), 64 * 1024)), 0);
                close_sup_socket(client);
                continue;
            }
            int yes = 1;
            setsockopt(client, IPPROTO_TCP, TCP_NODELAY,
                       reinterpret_cast<const char*>(&yes), sizeof(yes));
            set_nonblocking(client, true);
            auto conn = std::make_unique<Connection>();
            conn->sock = client;
            conn->deadline = now + std::chrono::milliseconds(kHeaderTimeoutMs);
            char ip_text[INET6_ADDRSTRLEN]{};
            if (client_addr.ss_family == AF_INET) {
                const auto* a = reinterpret_cast<const sockaddr_in*>(&client_addr);
                inet_ntop(AF_INET, &a->sin_addr, ip_text, sizeof(ip_text));
            } else if (client_addr.ss_family == AF_INET6) {
                const auto* a = reinterpret_cast<const sockaddr_in6*>(&client_addr);
                inet_ntop(AF_INET6, &a->sin6_addr, ip_text, sizeof(ip_text));
            }
            conn->remote_ip = ip_text[0] ? std::string(ip_text) : std::string("unknown");
            connections_.push_back(std::move(conn));
        }
    }

    auto queue_response = [](Connection& conn, const HttpResponse& response) {
        conn.output = serialize_response(response);
        conn.output_offset = 0;
        conn.phase = Connection::Phase::Write;
        conn.deadline = Clock::now() + std::chrono::milliseconds(kResponseTimeoutMs);
    };
    auto queue_error = [&](Connection& conn, int status, const std::string& message) {
        queue_response(conn, HttpResponse::json(status, "{\"error\":\"" +
            crumblt::json::escape_string(message) + "\"}"));
    };

    // Process connections. Newly accepted sockets are not in read_set until the
    // next poll; their short header deadline still bounds them.
    for (size_t i = 0; i < connections_.size();) {
        Connection& conn = *connections_[i];
        const bool readable = ready > 0 && conn.sock != kSupInvalid && FD_ISSET(conn.sock, &read_set);
        const bool writable = ready > 0 && conn.sock != kSupInvalid && FD_ISSET(conn.sock, &write_set);

        auto flush_control = [&]() {
            while (conn.control_offset < conn.control.size()) {
                const int n = send(conn.sock, conn.control.data() + conn.control_offset,
                                   static_cast<int>(std::min<size_t>(conn.control.size() - conn.control_offset, 4096)), 0);
                if (n > 0) {
                    conn.control_offset += static_cast<size_t>(n);
                    continue;
                }
                if (n < 0 && would_block()) return true;
                return false;
            }
            conn.control.clear();
            conn.control_offset = 0;
            return true;
        };

        if (conn.phase == Connection::Phase::Write) {
            if (writable) {
                while (conn.output_offset < conn.output.size()) {
                    const int n = send(conn.sock, conn.output.data() + conn.output_offset,
                                       static_cast<int>(std::min<size_t>(conn.output.size() - conn.output_offset, 64 * 1024)), 0);
                    if (n > 0) {
                        conn.output_offset += static_cast<size_t>(n);
                    } else if (n < 0 && would_block()) {
                        break;
                    } else {
                        conn.dead = true;
                        break;
                    }
                }
                if (conn.output_offset >= conn.output.size()) conn.dead = true;
            }
        } else {
            if (writable && !conn.control.empty()) {
                if (!flush_control()) conn.dead = true;
            }
            if (!conn.dead && readable) {
                char buf[16 * 1024];
                size_t added = 0;
                while (true) {
                    const int n = recv(conn.sock, buf, sizeof(buf), 0);
                    if (n > 0) {
                        conn.input.append(buf, static_cast<size_t>(n));
                        added += static_cast<size_t>(n);
                        if (added >= 256u * 1024u) break; // yield between large uploads
                        continue;
                    }
                    if (n == 0) {
                        conn.peer_closed = true;
                        break;
                    }
                    if (would_block()) break;
                    conn.dead = true;
                    break;
                }
            }

            bool advance = !conn.dead && (readable || conn.phase != Connection::Phase::Headers);
            while (advance && !conn.dead) {
                if (conn.phase == Connection::Phase::Headers) {
                    if (conn.input.size() > kMaxHeaderBytes) {
                        queue_error(conn, 431, "request headers too large");
                        break;
                    }
                    const size_t end = conn.input.find("\r\n\r\n");
                    if (end == std::string::npos) {
                        if (conn.peer_closed) {
                            queue_error(conn, 400, "incomplete request headers");
                        }
                        break;
                    }
                    if (end > kMaxHeaderBytes) {
                        queue_error(conn, 431, "request headers too large");
                        break;
                    }
                    const std::string header_block = conn.input.substr(0, end);
                    std::string parse_error;
                    size_t content_length = 0;
                    bool has_content_length = false;
                    bool chunked = false;
                    bool wants_continue = false;
                    conn.request.remote_ip = conn.remote_ip;
                    const int status = parse_request_headers(header_block, conn.request, content_length,
                                                             has_content_length, chunked, wants_continue, parse_error);
                    if (status != 0) {
                        queue_error(conn, status, parse_error);
                        break;
                    }
                    conn.wants_continue = wants_continue;

                    if (tunnel_handler_ && conn.request.path.rfind("/room/", 0) == 0) {
                        const std::string initial_bytes = conn.input;
                        set_nonblocking(conn.sock, false);
                        set_socket_timeout(conn.sock, 10000);
                        HttpResponse tunnel_error = HttpResponse::json(500, "{\"error\":\"tunnel failed\"}");
                        const bool taken = tunnel_handler_(conn.request, static_cast<uintptr_t>(conn.sock),
                                                           initial_bytes, tunnel_error);
                        if (taken) {
                            conn.sock = kSupInvalid; // ownership transferred
                            conn.dead = true;
                            break;
                        }
                        set_nonblocking(conn.sock, true);
                        queue_response(conn, tunnel_error);
                        break;
                    }

                    if (conn.request.method == "OPTIONS") {
                        HttpResponse options = HttpResponse::json(204, "");
                        options.headers["Allow"] = "GET, POST, OPTIONS";
                        queue_response(conn, options);
                        break;
                    }

                    conn.limit = conn.request.path == "/rooms/upload" ? max_upload_bytes_ : max_body_bytes_;
                    if (chunked) {
                        if (!has_content_length && conn.request.method == "GET") {
                            // GET with chunked transfer is permitted by RFC but
                            // has no handler meaning here; still bound and drain.
                        }
                        if (conn.input.size() > end + 4) conn.input.erase(0, end + 4);
                        else conn.input.clear();
                        conn.phase = Connection::Phase::Chunked;
                        conn.deadline = Clock::now() + std::chrono::milliseconds(kBodyTimeoutMs);
                        if (conn.wants_continue && !conn.continue_sent) {
                            conn.control = "HTTP/1.1 100 Continue\r\n\r\n";
                            conn.continue_sent = true;
                            if (!flush_control()) {
                                conn.dead = true;
                                break;
                            }
                        }
                        continue;
                    }
                    conn.content_length = content_length;
                    if (content_length > conn.limit) {
                        queue_error(conn, 413, "upload exceeds " + std::to_string(conn.limit) + " byte limit");
                        break;
                    }
                    if (conn.input.size() > end + 4) conn.input.erase(0, end + 4);
                    else conn.input.clear();
                    if (conn.wants_continue && !conn.continue_sent) {
                        conn.control = "HTTP/1.1 100 Continue\r\n\r\n";
                        conn.continue_sent = true;
                        if (!flush_control()) {
                            conn.dead = true;
                            break;
                        }
                    }
                    if (content_length == 0) {
                        conn.request.body.clear();
                        HttpResponse response;
                        try {
                            response = handler(conn.request);
                        } catch (const std::exception& ex) {
                            response = HttpResponse::json(500, "{\"error\":\"" +
                                crumblt::json::escape_string(ex.what()) + "\"}");
                        } catch (...) {
                            response = HttpResponse::json(500, "{\"error\":\"internal supervisor error\"}");
                        }
                        queue_response(conn, response);
                        break;
                    }
                    conn.phase = Connection::Phase::Body;
                    conn.deadline = Clock::now() + std::chrono::milliseconds(kBodyTimeoutMs);
                    continue;
                }

                if (conn.phase == Connection::Phase::Body) {
                    if (conn.input.size() < conn.content_length) {
                        if (conn.input.size() > conn.limit) {
                            queue_error(conn, 413, "upload exceeds size limit");
                        } else if (conn.peer_closed) {
                            queue_error(conn, 400, "truncated request body");
                        }
                        break;
                    }
                    conn.request.body = conn.input.substr(0, conn.content_length);
                    conn.input.clear();
                    HttpResponse response;
                    try {
                        response = handler(conn.request);
                    } catch (const std::exception& ex) {
                        response = HttpResponse::json(500, "{\"error\":\"" +
                            crumblt::json::escape_string(ex.what()) + "\"}");
                    } catch (...) {
                        response = HttpResponse::json(500, "{\"error\":\"internal supervisor error\"}");
                    }
                    queue_response(conn, response);
                    break;
                }

                if (conn.phase == Connection::Phase::Chunked) {
                    bool complete = false;
                    bool failed = false;
                    bool too_large = false;
                    while (!complete && !failed) {
                        if (conn.chunk_phase == 0) {
                            const size_t eol = conn.input.find("\r\n");
                            if (eol == std::string::npos) {
                                if (conn.input.size() > 4096) {
                                    failed = true;
                                    queue_error(conn, 400, "chunk size line too long");
                                } else if (conn.peer_closed) {
                                    failed = true;
                                    queue_error(conn, 400, "connection closed in chunk header");
                                }
                                break;
                            }
                            std::string line = conn.input.substr(0, eol);
                            conn.input.erase(0, eol + 2);
                            const size_t semi = line.find(';');
                            if (semi != std::string::npos) {
                                const std::string ext = line.substr(semi + 1);
                                if (has_ctl(ext)) {
                                    failed = true;
                                    queue_error(conn, 400, "invalid chunk extension");
                                    break;
                                }
                                line.resize(semi);
                            }
                            if (line.empty() || line.size() > 16) {
                                failed = true;
                                queue_error(conn, 400, "invalid chunk size");
                                break;
                            }
                            uint64_t chunk_size = 0;
                            for (unsigned char c : line) {
                                uint64_t digit = 0;
                                if (c >= '0' && c <= '9') digit = c - '0';
                                else if (c >= 'a' && c <= 'f') digit = 10 + (c - 'a');
                                else if (c >= 'A' && c <= 'F') digit = 10 + (c - 'A');
                                else {
                                    failed = true;
                                    queue_error(conn, 400, "invalid chunk size");
                                    break;
                                }
                                if (chunk_size > (UINT64_MAX - digit) / 16) {
                                    failed = true;
                                    queue_error(conn, 413, "chunk size overflow");
                                    break;
                                }
                                chunk_size = chunk_size * 16 + digit;
                            }
                            if (failed) break;
                            if (chunk_size == 0) {
                                conn.chunk_phase = 3;
                            } else if (chunk_size > static_cast<uint64_t>(conn.limit) ||
                                       chunk_size > static_cast<uint64_t>(conn.limit - conn.request.body.size())) {
                                failed = true;
                                too_large = true;
                                queue_error(conn, 413, "upload exceeds size limit");
                            } else {
                                conn.chunk_remaining = static_cast<size_t>(chunk_size);
                                conn.chunk_phase = 1;
                            }
                        } else if (conn.chunk_phase == 1) {
                            if (conn.chunk_remaining == 0) {
                                conn.chunk_phase = 2;
                                continue;
                            }
                            if (conn.input.empty()) {
                                if (conn.peer_closed) {
                                    failed = true;
                                    queue_error(conn, 400, "connection closed in chunk data");
                                }
                                break;
                            }
                            const size_t take = std::min(conn.chunk_remaining, conn.input.size());
                            conn.request.body.append(conn.input.data(), take);
                            conn.input.erase(0, take);
                            conn.chunk_remaining -= take;
                            if (conn.chunk_remaining == 0) conn.chunk_phase = 2;
                        } else if (conn.chunk_phase == 2) {
                            if (conn.input.size() < 2) {
                                if (conn.input.size() == 1 && conn.input[0] != '\r') {
                                    failed = true;
                                    queue_error(conn, 400, "invalid chunk terminator");
                                } else if (conn.peer_closed) {
                                    failed = true;
                                    queue_error(conn, 400, "connection closed in chunk data");
                                }
                                break;
                            }
                            if (conn.input[0] != '\r' || conn.input[1] != '\n') {
                                failed = true;
                                queue_error(conn, 400, "invalid chunk terminator");
                                break;
                            }
                            conn.input.erase(0, 2);
                            conn.chunk_phase = 0;
                        } else {
                            const size_t eol = conn.input.find("\r\n");
                            if (eol == std::string::npos) {
                                if (conn.input.size() > 8192) {
                                    failed = true;
                                    queue_error(conn, 400, "chunk trailers too large");
                                } else if (conn.peer_closed) {
                                    failed = true;
                                    queue_error(conn, 400, "connection closed in chunk trailers");
                                }
                                break;
                            }
                            const std::string line = conn.input.substr(0, eol);
                            conn.input.erase(0, eol + 2);
                            conn.trailer_bytes += line.size() + 2;
                            if (conn.trailer_bytes > 8192 || ++conn.trailer_count > kMaxHeaderCount) {
                                failed = true;
                                queue_error(conn, 400, "chunk trailers too large");
                                break;
                            }
                            if (line.empty()) {
                                complete = true;
                                break;
                            }
                            const size_t colon = line.find(':');
                            if (colon == std::string::npos || colon == 0 || has_ctl(line, true)) {
                                failed = true;
                                queue_error(conn, 400, "malformed chunk trailer");
                                break;
                            }
                            for (size_t j = 0; j < colon; ++j) {
                                if (!is_tchar(static_cast<unsigned char>(line[j]))) {
                                    failed = true;
                                    queue_error(conn, 400, "malformed chunk trailer");
                                    break;
                                }
                            }
                            if (failed) break;
                        }
                    }
                    if (failed) break;
                    if (complete) {
                        HttpResponse response;
                        try {
                            response = handler(conn.request);
                        } catch (const std::exception& ex) {
                            response = HttpResponse::json(500, "{\"error\":\"" +
                                crumblt::json::escape_string(ex.what()) + "\"}");
                        } catch (...) {
                            response = HttpResponse::json(500, "{\"error\":\"internal supervisor error\"}");
                        }
                        queue_response(conn, response);
                    }
                    break;
                }
            }
        }

        if (!conn.dead && Clock::now() > conn.deadline) {
            if (conn.phase == Connection::Phase::Write) {
                conn.dead = true;
            } else {
                queue_error(conn, 408, "request timed out");
            }
        }

        if (conn.dead) {
            if (conn.sock != kSupInvalid) close_sup_socket(conn.sock);
            connections_.erase(connections_.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
}

} // namespace crumblt::sup
