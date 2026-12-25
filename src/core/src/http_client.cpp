#include "crumblt/core/http_client.hpp"
#include "crumblt/core/json.hpp"
#include "crumblt/core/tls.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fstream>
#include <limits>
#include <sstream>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
using socket_t = SOCKET;
static constexpr socket_t kInvalidSocket = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
using socket_t = int;
static constexpr socket_t kInvalidSocket = -1;
#endif

namespace crumblt::http {

namespace {

bool ensure_sockets(std::string& error) {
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

void close_socket(socket_t s) {
    if (s == kInvalidSocket) return;
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}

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
constexpr size_t kMaxHeaderBlockBytes = 64u * 1024u;
constexpr size_t kMaxResponseHeaders = 128;
constexpr int kMaxHttpTimeoutMs = 120000;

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

bool valid_header_name(const std::string& name) {
    if (name.empty() || name.size() > 128) return false;
    for (unsigned char c : name) {
        const bool token = std::isalnum(c) || c == '!' || c == '#' || c == '$' || c == '%' ||
                           c == '&' || c == '\'' || c == '*' || c == '+' || c == '-' ||
                           c == '.' || c == '^' || c == '_' || c == '`' || c == '|' || c == '~';
        if (!token) return false;
    }
    return true;
}

bool valid_header_value(const std::string& value) {
    if (value.size() > 8192) return false;
    for (unsigned char c : value) {
        if (c == '\r' || c == '\n' || c == 0 || c == 0x7f) return false;
        if (c < 0x20 && c != '\t') return false;
    }
    return true;
}

bool valid_method_token(const std::string& method) {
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

struct ParsedUrl {
    std::string host;
    uint16_t port{80};
    std::string target{"/"};
    bool tls{false};
};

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

#ifdef _WIN32
bool plain_would_block() {
    const int error = WSAGetLastError();
    return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS;
}
bool set_plain_nonblocking(socket_t sock, bool nonblocking) {
    u_long mode = nonblocking ? 1 : 0;
    return ioctlsocket(sock, FIONBIO, &mode) == 0;
}
bool wait_plain_writable(socket_t sock, int timeout_ms) {
    fd_set write_set;
    FD_ZERO(&write_set);
    FD_SET(sock, &write_set);
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    return select(0, nullptr, &write_set, nullptr, &tv) > 0;
}
#else
#include <netinet/tcp.h>
bool plain_would_block() {
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS;
}
bool set_plain_nonblocking(socket_t sock, bool nonblocking) {
    const int flags = fcntl(sock, F_GETFL, 0);
    if (flags < 0) return false;
    return fcntl(sock, F_SETFL, nonblocking ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK)) == 0;
}
bool wait_plain_writable(socket_t sock, int timeout_ms) {
    fd_set write_set;
    FD_ZERO(&write_set);
    FD_SET(sock, &write_set);
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    return select(sock + 1, nullptr, &write_set, nullptr, &tv) > 0;
}
#endif

// Uniform blocking connection: plain TCP socket or SChannel TLS stream. TLS
// URLs never fall back to plaintext; a handshake/certificate failure is
// surfaced as an error.
class Connection {
public:
    Connection() = default;
    ~Connection() { close(); }
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    bool connect(const ParsedUrl& url, int timeout_ms, std::string& error) {
        close();
        timeout_ms = std::max(1, std::min(timeout_ms, kMaxHttpTimeoutMs));
        timeout_ms_ = timeout_ms;
        if (url.tls) {
            tls_ = std::make_unique<crumblt::tls::Client>();
            if (!tls_->connect(url.host, url.port, timeout_ms, error)) {
                tls_.reset();
                return false;
            }
            return true;
        }
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;
        addrinfo* result = nullptr;
        const std::string port_text = std::to_string(url.port);
        const int gai = getaddrinfo(url.host.c_str(), port_text.c_str(), &hints, &result);
        if (gai != 0 || !result) {
            error = "could not resolve host " + url.host;
            return false;
        }
        socket_t sock = kInvalidSocket;
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(timeout_ms);
        for (addrinfo* ai = result; ai != nullptr; ai = ai->ai_next) {
            socket_t candidate = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
            if (candidate == kInvalidSocket) continue;
            set_plain_nonblocking(candidate, true);
            int rc = ::connect(candidate, ai->ai_addr, static_cast<int>(ai->ai_addrlen));
            bool ok = rc == 0;
            if (!ok && plain_would_block()) {
                const auto now = std::chrono::steady_clock::now();
                const int remaining = now < deadline
                    ? static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                          deadline - now).count())
                    : 0;
                if (remaining > 0 && wait_plain_writable(candidate, remaining)) {
                    int so_error = 0;
                    socklen_t length = sizeof(so_error);
                    getsockopt(candidate, SOL_SOCKET, SO_ERROR,
                               reinterpret_cast<char*>(&so_error), &length);
                    ok = so_error == 0;
                }
            }
            if (ok) {
                int nodelay = 1;
                setsockopt(candidate, IPPROTO_TCP, TCP_NODELAY,
                           reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
                set_plain_nonblocking(candidate, false);
                sock = candidate;
                break;
            }
            close_plain(candidate);
        }
        freeaddrinfo(result);
        if (sock == kInvalidSocket) {
            error = "could not connect to " + url.host + ":" + port_text;
            return false;
        }
#ifdef _WIN32
        DWORD timeout = static_cast<DWORD>(timeout_ms);
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
#else
        timeval tv{};
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
        sock_ = sock;
        return true;
    }

    bool send_all(const char* data, size_t size, std::string& error) {
        if (tls_) return tls_->send_all(data, size, timeout_ms_, error);
        size_t sent = 0;
        while (sent < size) {
            const int chunk = static_cast<int>(std::min<size_t>(size - sent, 64 * 1024));
#ifdef _WIN32
            const int n = ::send(sock_, data + sent, chunk, 0);
#else
            const ssize_t n = ::send(sock_, data + sent, static_cast<size_t>(chunk), 0);
#endif
            if (n <= 0) {
                error = "connection closed while sending request";
                return false;
            }
            sent += static_cast<size_t>(n);
        }
        return true;
    }

    int recv(char* buffer, size_t size, std::string& error) {
        if (tls_) return tls_->recv_blocking(buffer, size, error);
#ifdef _WIN32
        return ::recv(sock_, buffer, static_cast<int>(size), 0);
#else
        return static_cast<int>(::recv(sock_, buffer, size, 0));
#endif
    }

    void set_recv_timeout(int timeout_ms) {
        if (tls_) {
            (void)tls_->set_recv_timeout(timeout_ms);
            return;
        }
        if (sock_ == kInvalidSocket) return;
#ifdef _WIN32
        DWORD timeout = static_cast<DWORD>(std::max(1, timeout_ms));
        setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
#else
        timeval tv{};
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
    }

    void close() {
        if (tls_) {
            tls_->close();
            tls_.reset();
        }
        if (sock_ != kInvalidSocket) {
            close_plain(sock_);
            sock_ = kInvalidSocket;
        }
    }

private:
    static void close_plain(socket_t sock) {
        if (sock == kInvalidSocket) return;
#ifdef _WIN32
        closesocket(sock);
#else
        close(sock);
#endif
    }

    socket_t sock_{kInvalidSocket};
    std::unique_ptr<crumblt::tls::Client> tls_;
    int timeout_ms_{10000};
};

bool decode_chunked_body(const std::string& input, size_t max_output,
                         std::string& output, std::string& error) {
    size_t pos = 0;
    size_t trailer_bytes = 0;
    size_t trailer_count = 0;
    output.clear();
    while (true) {
        const size_t line_end = input.find("\r\n", pos);
        if (line_end == std::string::npos) {
            error = "truncated chunked response";
            return false;
        }
        if (line_end - pos > 4096) {
            error = "chunk size line too long";
            return false;
        }
        std::string size_text = input.substr(pos, line_end - pos);
        const size_t semi = size_text.find(';');
        if (semi != std::string::npos) size_text = size_text.substr(0, semi);
        size_text = trim_ascii(size_text);
        if (size_text.empty()) {
            error = "invalid chunk size";
            return false;
        }
        size_t chunk_size = 0;
        for (char c : size_text) {
            if (!std::isxdigit(static_cast<unsigned char>(c))) {
                error = "invalid chunk size";
                return false;
            }
            const size_t digit = (c >= '0' && c <= '9') ? static_cast<size_t>(c - '0')
                : static_cast<size_t>(std::tolower(static_cast<unsigned char>(c)) - 'a' + 10);
            if (chunk_size > (std::numeric_limits<size_t>::max() - digit) / 16) {
                error = "chunk size overflow";
                return false;
            }
            chunk_size = chunk_size * 16 + digit;
        }
        pos = line_end + 2;
        if (chunk_size == 0) {
            // Consume optional trailer headers up to the terminating blank line.
            while (true) {
                const size_t trailer_end = input.find("\r\n", pos);
                if (trailer_end == std::string::npos) {
                    error = "truncated chunked trailer";
                    return false;
                }
                if (trailer_end == pos) {
                    return true;
                }
                const size_t line_len = trailer_end - pos;
                if (line_len > 8192 || ++trailer_count > kMaxResponseHeaders ||
                    (trailer_bytes += line_len) > kMaxHeaderBlockBytes) {
                    error = "invalid or oversized chunked trailer";
                    return false;
                }
                const std::string line = input.substr(pos, line_len);
                const size_t colon = line.find(':');
                if (colon == std::string::npos ||
                    !valid_header_name(line.substr(0, colon)) ||
                    !valid_header_value(trim_ascii(line.substr(colon + 1)))) {
                    error = "malformed chunked trailer";
                    return false;
                }
                pos = trailer_end + 2;
            }
        }
        if (chunk_size > max_output || output.size() > max_output - chunk_size) {
            error = "response exceeded size limit";
            return false;
        }
        if (chunk_size > input.size() - pos) {
            error = "truncated chunk data";
            return false;
        }
        if (input.size() - pos - chunk_size < 2) {
            error = "truncated chunk terminator";
            return false;
        }
        output.append(input, pos, chunk_size);
        pos += chunk_size;
        if (input[pos] != '\r' || input[pos + 1] != '\n') {
            error = "invalid chunk terminator";
            return false;
        }
        pos += 2;
    }
}

bool read_response(Connection& conn, const Options& options, Response& out, std::string& error,
                   std::string initial = {}) {
    std::string raw = std::move(initial);
    char buffer[16 * 1024];
    size_t header_end = std::string::npos;
    size_t expected_body = 0;
    bool has_length = false;
    bool chunked = false;

    while (true) {
        if (header_end == std::string::npos) {
            header_end = raw.find("\r\n\r\n");
            if (header_end != std::string::npos) {
                if (header_end > kMaxHeaderBlockBytes) {
                    error = "response headers exceeded size limit";
                    return false;
                }
                const std::string header_block = raw.substr(0, header_end);
                const size_t first_line_end = header_block.find("\r\n");
                const std::string status_line = first_line_end == std::string::npos
                    ? header_block : header_block.substr(0, first_line_end);
                if (status_line.size() < 12 || status_line.compare(0, 7, "HTTP/1.") != 0 ||
                    (status_line[7] != '0' && status_line[7] != '1') || status_line[8] != ' ') {
                    error = "malformed HTTP status line";
                    return false;
                }
                for (size_t i = 9; i < status_line.size(); ++i) {
                    const unsigned char c = static_cast<unsigned char>(status_line[i]);
                    if (c < 0x20 && c != '\t') {
                        error = "invalid characters in HTTP status line";
                        return false;
                    }
                }
                if (status_line.size() < 12 || !std::isdigit(static_cast<unsigned char>(status_line[9])) ||
                    !std::isdigit(static_cast<unsigned char>(status_line[10])) ||
                    !std::isdigit(static_cast<unsigned char>(status_line[11]))) {
                    error = "malformed HTTP status code";
                    return false;
                }
                out.status = (status_line[9] - '0') * 100 + (status_line[10] - '0') * 10 +
                             (status_line[11] - '0');
                if (out.status < 100 || out.status > 599) {
                    error = "invalid HTTP status code";
                    return false;
                }
                out.reason = status_line.size() > 12 ? trim_ascii(status_line.substr(12)) : std::string();

                size_t line_start = first_line_end == std::string::npos
                    ? header_block.size() : first_line_end + 2;
                size_t header_count = 0;
                while (line_start < header_block.size()) {
                    const size_t line_end = header_block.find("\r\n", line_start);
                    const std::string line = line_end == std::string::npos
                        ? header_block.substr(line_start)
                        : header_block.substr(line_start, line_end - line_start);
                    if (line.empty()) break;
                    if (line[0] == ' ' || line[0] == '\t') {
                        error = "folded HTTP response headers are not supported";
                        return false;
                    }
                    if (line.size() > 8192 || ++header_count > kMaxResponseHeaders) {
                        error = "response headers exceeded size limit";
                        return false;
                    }
                    const size_t colon = line.find(':');
                    if (colon == std::string::npos) {
                        error = "malformed HTTP response header";
                        return false;
                    }
                    const std::string name = line.substr(0, colon);
                    const std::string value = trim_ascii(line.substr(colon + 1));
                    if (!valid_header_name(name) || !valid_header_value(value)) {
                        error = "invalid HTTP response header";
                        return false;
                    }
                    const std::string lower_name = lower_ascii(name);
                    auto existing = out.headers.find(lower_name);
                    if (existing != out.headers.end() && existing->second != value) {
                        error = "conflicting duplicate HTTP response header";
                        return false;
                    }
                    out.headers[lower_name] = value;
                    if (line_end == std::string::npos) break;
                    line_start = line_end + 2;
                }

                const auto length_it = out.headers.find("content-length");
                const auto transfer_it = out.headers.find("transfer-encoding");
                if (transfer_it != out.headers.end()) {
                    if (lower_ascii(transfer_it->second) != "chunked") {
                        error = "unsupported Transfer-Encoding in response";
                        return false;
                    }
                    chunked = true;
                }
                if (length_it != out.headers.end()) {
                    if (chunked) {
                        error = "response has both Content-Length and Transfer-Encoding";
                        return false;
                    }
                    if (length_it->second.empty() ||
                        !std::all_of(length_it->second.begin(), length_it->second.end(),
                                     [](unsigned char c) { return std::isdigit(c); })) {
                        error = "invalid Content-Length in response";
                        return false;
                    }
                    size_t value = 0;
                    for (char c : length_it->second) {
                        const size_t digit = static_cast<size_t>(c - '0');
                        if (value > (std::numeric_limits<size_t>::max() - digit) / 10) {
                            error = "Content-Length overflow";
                            return false;
                        }
                        value = value * 10 + digit;
                    }
                    if (value > options.max_response_bytes) {
                        error = "response exceeded size limit";
                        return false;
                    }
                    expected_body = value;
                    has_length = true;
                }
            } else if (raw.size() > kMaxHeaderBlockBytes) {
                error = "response headers exceeded size limit";
                return false;
            }
        }
        if (header_end != std::string::npos) {
            const size_t body_so_far = raw.size() - (header_end + 4);
            if (has_length && body_so_far >= expected_body) break;
        }
        const int n = conn.recv(buffer, sizeof(buffer), error);
        if (n < 0) {
            if (header_end != std::string::npos && has_length &&
                raw.size() - (header_end + 4) >= expected_body) {
                break;
            }
            if (error.empty()) error = "timed out or failed while reading response";
            return false;
        }
        if (n == 0) break;
        raw.append(buffer, static_cast<size_t>(n));
        if (raw.size() > options.max_response_bytes + kMaxHeaderBlockBytes) {
            error = "response exceeded size limit";
            return false;
        }
    }

    if (header_end == std::string::npos) {
        error = "malformed HTTP response (missing headers)";
        return false;
    }
    std::string body = raw.substr(header_end + 4);
    if (chunked) {
        std::string decoded;
        if (!decode_chunked_body(body, options.max_response_bytes, decoded, error)) return false;
        body = std::move(decoded);
    } else if (has_length) {
        if (body.size() < expected_body) {
            error = "truncated HTTP response body";
            return false;
        }
        if (body.size() > expected_body) body.resize(expected_body);
    }
    if (body.size() > options.max_response_bytes) {
        error = "response exceeded size limit";
        return false;
    }
    out.body = std::move(body);
    return true;
}
bool validate_request_headers(const std::map<std::string, std::string>& headers,
                              std::string& error) {
    if (headers.size() > 64) {
        error = "too many request headers";
        return false;
    }
    size_t total = 0;
    for (const auto& [key, value] : headers) {
        if (!valid_header_name(key) || !valid_header_value(value)) {
            error = "invalid request header";
            return false;
        }
        total += key.size() + value.size() + 4;
        if (total > kMaxHeaderBlockBytes) {
            error = "request headers exceed size limit";
            return false;
        }
    }
    return true;
}

std::string build_headers(const ParsedUrl& url, const std::string& method,
                          size_t content_length, bool has_body,
                          const std::map<std::string, std::string>& headers) {
    std::ostringstream ss;
    ss << method << " " << url.target << " HTTP/1.1\r\n";
    ss << "Host: " << format_authority(url.host, url.port, default_port_for(url));
    ss << "\r\n";
    ss << "Connection: close\r\n";
    ss << "Accept: application/json\r\n";
    if (has_body) ss << "Content-Length: " << content_length << "\r\n";
    for (const auto& [key, value] : headers) {
        const std::string lower = lower_ascii(key);
        if (lower == "host" || lower == "content-length" || lower == "connection" ||
            lower == "expect") {
            continue;
        }
        ss << key << ": " << value << "\r\n";
    }
    ss << "\r\n";
    return ss.str();
}

Response perform(const std::string& method, const std::string& url,
                 const std::string& body, bool has_body,
                 const std::map<std::string, std::string>& headers,
                 const Options& options) {
    Response response;
    std::string error;
    if (!valid_method_token(method)) {
        response.error = "invalid HTTP method";
        return response;
    }
    if (!validate_request_headers(headers, error)) {
        response.error = error;
        return response;
    }
    if (!ensure_sockets(error)) {
        response.error = error;
        return response;
    }
    ParsedUrl parsed;
    if (!parse_url(url, parsed, error)) {
        response.error = error;
        return response;
    }
    Connection conn;
    if (!conn.connect(parsed, options.timeout_ms, error)) {
        response.error = error;
        return response;
    }
    const std::string header_text =
        build_headers(parsed, method, body.size(), has_body, headers);
    if (!conn.send_all(header_text.data(), header_text.size(), error)) {
        response.error = error;
        return response;
    }
    if (has_body && !body.empty() &&
        !conn.send_all(body.data(), body.size(), error)) {
        response.error = error;
        return response;
    }
    if (!read_response(conn, options, response, error)) {
        response.error = error;
        return response;
    }
    return response;
}

} // namespace

std::string Response::header(const std::string& name) const {
    auto it = headers.find(lower_ascii(name));
    return it == headers.end() ? std::string{} : it->second;
}

std::string Response::error_message() const {
    if (!error.empty()) return error;
    json::Value parsed;
    std::string parse_error;
    if (!body.empty() && json::Value::parse(body, parsed, parse_error) && parsed.is_object()) {
        if (const auto* value = parsed.find("error")) {
            if (value->is_string() && !value->as_string().empty()) return value->as_string();
        }
        if (const auto* value = parsed.find("message")) {
            if (value->is_string() && !value->as_string().empty()) return value->as_string();
        }
    }
    std::ostringstream ss;
    ss << "HTTP " << status;
    if (!reason.empty()) ss << " " << reason;
    if (!body.empty()) {
        const std::string excerpt = body.substr(0, std::min<size_t>(body.size(), 300));
        ss << ": " << excerpt;
    }
    return ss.str();
}

Response request(const std::string& method,
                 const std::string& url,
                 const std::string& body,
                 const std::map<std::string, std::string>& headers,
                 const Options& options) {
    return perform(method, url, body, !body.empty(), headers, options);
}

Response upload_file(const std::string& url,
                     const std::filesystem::path& file,
                     const std::map<std::string, std::string>& headers,
                     const std::function<void(uint64_t, uint64_t)>& progress,
                     const Options& options) {
    Response response;
    std::error_code ec;
    const uint64_t total = std::filesystem::file_size(file, ec);
    if (ec) {
        response.error = "could not read file size: " + ec.message();
        return response;
    }
    if (total > static_cast<uint64_t>(SIZE_MAX)) {
        response.error = "file is too large";
        return response;
    }
    std::ifstream input(file, std::ios::binary);
    if (!input.is_open()) {
        response.error = "could not open file: " + file.generic_string();
        return response;
    }
    std::string error;
    if (!validate_request_headers(headers, error)) {
        response.error = error;
        return response;
    }
    if (!ensure_sockets(error)) {
        response.error = error;
        return response;
    }
    ParsedUrl parsed;
    if (!parse_url(url, parsed, error)) {
        response.error = error;
        return response;
    }
    Connection conn;
    if (!conn.connect(parsed, options.timeout_ms, error)) {
        response.error = error;
        return response;
    }
    std::ostringstream header_stream;
    header_stream << "POST " << parsed.target << " HTTP/1.1\r\n";
    const uint16_t default_port = default_port_for(parsed);
    header_stream << "Host: " << format_authority(parsed.host, parsed.port, default_port)
                  << "\r\nConnection: close\r\nAccept: application/json\r\n";
    header_stream << "Content-Length: " << total << "\r\n";
    header_stream << "Expect: 100-continue\r\n";
    for (const auto& [key, value] : headers) {
        const std::string lower = lower_ascii(key);
        if (lower == "host" || lower == "content-length" || lower == "connection" ||
            lower == "expect") continue;
        header_stream << key << ": " << value << "\r\n";
    }
    header_stream << "\r\n";
    const std::string header_text = header_stream.str();
    if (!conn.send_all(header_text.data(), header_text.size(), error)) {
        response.error = error;
        return response;
    }

    // Wait briefly for an interim "100 Continue" (or an immediate final error
    // such as 413) before streaming the body. Servers that ignore Expect are
    // handled by falling through to sending the body after the short timeout.
    std::string preface;
    size_t preface_end = std::string::npos;
    conn.set_recv_timeout(500);
    while (true) {
        preface_end = preface.find("\r\n\r\n");
        if (preface_end != std::string::npos) break;
        if (preface.size() > 64 * 1024) break;
        char interim[4096];
        std::string interim_error;
        const int n = conn.recv(interim, sizeof(interim), interim_error);
        if (n <= 0) break;
        preface.append(interim, static_cast<size_t>(n));
    }
    conn.set_recv_timeout(options.timeout_ms);

    std::string leftover;
    if (preface_end != std::string::npos) {
        std::istringstream status_line(preface.substr(0, preface.find("\r\n")));
        std::string version;
        int interim_status = 0;
        status_line >> version >> interim_status;
        if (interim_status == 100) {
            leftover = preface.substr(preface_end + 4);
        } else if (interim_status >= 200) {
            // Early final response (for example, 413 Payload Too Large).
            if (!read_response(conn, options, response, error, preface)) {
                response.error = error;
                return response;
            }
            return response;
        }
    }

    std::vector<char> buffer(64 * 1024);
    uint64_t sent_total = 0;
    while (sent_total < total) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize got = input.gcount();
        if (got <= 0) {
            response.error = "file changed or could not be read during upload";
            return response;
        }
        if (!conn.send_all(buffer.data(), static_cast<size_t>(got), error)) {
            response.error = error;
            return response;
        }
        sent_total += static_cast<uint64_t>(got);
        if (progress) progress(sent_total, total);
    }
    if (!read_response(conn, options, response, error, leftover)) {
        response.error = error;
        return response;
    }
    return response;
}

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
