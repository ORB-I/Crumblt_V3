#include "http_server.hpp"
#include "http_server_parse.hpp"
#include "crumblt/core/io.hpp"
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

} // namespace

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

std::string serialize_response(const HttpResponse& response) {
    std::ostringstream ss;
    ss << "HTTP/1.1 " << response.status << " " << status_text(response.status) << "\r\n";
    ss << "Content-Type: " << crumblt::io::sanitize_header_value(response.content_type) << "\r\n";
    ss << "Content-Length: " << response.body.size() << "\r\n";
    ss << "Connection: close\r\n";
    ss << "Cache-Control: no-store\r\n";
    ss << "X-Content-Type-Options: nosniff\r\n";
    ss << "Referrer-Policy: no-referrer\r\n";
    for (const auto& [key, value] : response.headers) {
        if (!crumblt::sup_parse::valid_header_name(key)) continue;
        ss << key << ": " << crumblt::io::sanitize_header_value(value) << "\r\n";
    }
    ss << "\r\n";
    ss << response.body;
    return ss.str();
}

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
    std::string cors_origin; // echo of an allowlisted cross-origin request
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

void HttpServer::add_cors_origin(const std::string& origin) {
    const std::string normalized = crumblt::sup_parse::normalize_origin(origin);
    if (normalized.empty()) return;
    for (const auto& existing : cors_origins_) {
        if (existing == normalized) return;
    }
    cors_origins_.push_back(normalized);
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

    auto queue_response = [](Connection& conn, HttpResponse response) {
        if (!conn.cors_origin.empty()) {
            response.headers["Access-Control-Allow-Origin"] = conn.cors_origin;
            response.headers["Vary"] = "Origin";
        }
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
                    const std::vector<std::string>* cors = cors_origins_.empty() ? nullptr : &cors_origins_;
                    const int status = crumblt::sup_parse::parse_request_headers(header_block, conn.request, content_length,
                                                             has_content_length, chunked, wants_continue, parse_error, cors);
                    if (status != 0) {
                        queue_error(conn, status, parse_error);
                        break;
                    }
                    conn.wants_continue = wants_continue;
                    {
                        const std::string origin = conn.request.header("origin");
                        if (!origin.empty() && cors &&
                            crumblt::sup_parse::origin_in_allowlist(origin, cors_origins_)) {
                            conn.cors_origin = origin;
                        }
                    }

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
                        if (!conn.cors_origin.empty()) {
                            options.headers["Access-Control-Allow-Methods"] = "GET, POST, OPTIONS";
                            options.headers["Access-Control-Allow-Headers"] = "Authorization, Content-Type";
                            options.headers["Access-Control-Max-Age"] = "600";
                        }
                        queue_response(conn, options);
                        break;
                    }

                    // Both the legacy and v1 upload routes get the larger
                    // upload body limit; every other route keeps max_body.
                    const bool is_upload_route =
                        conn.request.path == "/rooms/upload" ||
                        conn.request.path == "/api/v1/rooms/upload";
                    conn.limit = is_upload_route ? max_upload_bytes_ : max_body_bytes_;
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
                            if (conn.trailer_bytes > 8192 || ++conn.trailer_count > static_cast<int>(kMaxHeaderCount)) {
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
