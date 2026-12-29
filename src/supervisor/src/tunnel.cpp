#include "tunnel.hpp"
#include "crumblt/core/io.hpp"
#include <algorithm>
#include <chrono>
#include <sstream>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif
namespace crumblt::sup_tunnel {
namespace {
using sys_socket_t = sup_socket_t;
constexpr sys_socket_t kSysInvalidSocket = kSupInvalidSocket;
#ifdef _WIN32


#else


#endif

void sys_close_socket(sys_socket_t sock) {
    if (sock == kSysInvalidSocket) return;
#ifdef _WIN32
    closesocket(sock);
#else
    close(sock);
#endif
}

bool sys_send_all(sys_socket_t sock, const char* data, size_t size) {
    size_t sent = 0;
    while (sent < size) {
        const int chunk = static_cast<int>(std::min<size_t>(size - sent, 64 * 1024));
        const int n = send(sock, data + sent, chunk, 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

void sys_set_nodelay(sys_socket_t sock) {
    int yes = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY,
               reinterpret_cast<const char*>(&yes), sizeof(yes));
}

sys_socket_t connect_loopback_impl(uint16_t port, int timeout_ms) {
    sys_socket_t sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == kSysInvalidSocket) return kSysInvalidSocket;
#ifdef _WIN32
    u_long mode = 1;
    ioctlsocket(sock, FIONBIO, &mode);
#else
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags >= 0) fcntl(sock, F_SETFL, flags | O_NONBLOCK);
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    int rc = connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    bool connected = rc == 0;
    if (!connected) {
        fd_set write_set;
        FD_ZERO(&write_set);
        FD_SET(sock, &write_set);
        timeval tv{};
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        if (select(static_cast<int>(sock) + 1, nullptr, &write_set, nullptr, &tv) > 0) {
            int error = 0;
            socklen_t length = sizeof(error);
            getsockopt(sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &length);
            connected = error == 0;
        }
    }
    if (!connected) {
        sys_close_socket(sock);
        return kSysInvalidSocket;
    }
    sys_set_nodelay(sock); // Forwarded WebSocket frames must not wait on Nagle.
#ifdef _WIN32
    mode = 0;
    ioctlsocket(sock, FIONBIO, &mode);
#else
    if (flags >= 0) fcntl(sock, F_SETFL, flags);
#endif
    return sock;
}

void sys_shutdown_send(sys_socket_t sock) {
#ifdef _WIN32
    shutdown(sock, SD_SEND);
#else
    shutdown(sock, SHUT_WR);
#endif
}

void sys_shutdown_socket(sys_socket_t sock) {
    if (sock == kSysInvalidSocket) return;
#ifdef _WIN32
    shutdown(sock, SD_BOTH);
#else
    shutdown(sock, SHUT_RDWR);
#endif
}

void sys_set_send_timeout(sys_socket_t sock, int timeout_ms) {
#ifdef _WIN32
    DWORD timeout = static_cast<DWORD>(std::max(1, timeout_ms));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO,
               reinterpret_cast<const char*>(&timeout), sizeof(timeout));
#else
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

TunnelResult forward_tunnel_impl(sys_socket_t client, sys_socket_t upstream,
                                int64_t idle_timeout_seconds) {
    TunnelResult result;
    const auto started = std::chrono::steady_clock::now();
    auto last_activity = started;
    // A blocked send must never pin a tunnel thread forever when the peer
    // stops reading. Bounded send + bounded select wait below give every
    // tunnel a hard idle lifetime.
    sys_set_send_timeout(client, 5000);
    sys_set_send_timeout(upstream, 5000);
    char buffer[16 * 1024];
    bool client_open = true;
    bool upstream_open = true;
    while (client_open || upstream_open) {
        fd_set read_set;
        FD_ZERO(&read_set);
        if (client_open) FD_SET(client, &read_set);
        if (upstream_open) FD_SET(upstream, &read_set);
        const int max_socket = static_cast<int>(std::max(client, upstream)) + 1;
        timeval tv{};
        tv.tv_sec = 1;
        tv.tv_usec = 0;
        const int ready = select(max_socket, &read_set, nullptr, nullptr, &tv);
        if (ready < 0) break;
        if (ready == 0) {
            if (idle_timeout_seconds > 0) {
                const auto idle_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - last_activity).count();
                if (idle_ms >= idle_timeout_seconds * 1000) {
                    result.timed_out = true;
                    break;
                }
            }
            continue;
        }
        if (client_open && FD_ISSET(client, &read_set)) {
            const int n = recv(client, buffer, sizeof(buffer), 0);
            if (n <= 0) {
                client_open = false;
                if (upstream_open) sys_shutdown_send(upstream);
            } else if (upstream_open) {
                if (!sys_send_all(upstream, buffer, static_cast<size_t>(n))) {
                    upstream_open = false;
                    sys_shutdown_send(client);
                    continue;
                }
                result.client_to_upstream += static_cast<uint64_t>(n);
                last_activity = std::chrono::steady_clock::now();
            }
        }
        if (upstream_open && FD_ISSET(upstream, &read_set)) {
            const int n = recv(upstream, buffer, sizeof(buffer), 0);
            if (n <= 0) {
                upstream_open = false;
                if (client_open) sys_shutdown_send(client);
            } else if (client_open) {
                if (!sys_send_all(client, buffer, static_cast<size_t>(n))) {
                    client_open = false;
                    sys_shutdown_send(upstream);
                    continue;
                }
                result.upstream_to_client += static_cast<uint64_t>(n);
                last_activity = std::chrono::steady_clock::now();
            }
        }
    }
    result.duration_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started).count();
    sys_close_socket(client);
    sys_close_socket(upstream);
    return result;
}



} // namespace
TunnelResult forward_tunnel(sup_socket_t client, sup_socket_t upstream, int64_t idle_timeout_seconds) { return forward_tunnel_impl(client, upstream, idle_timeout_seconds); }
sup_socket_t connect_loopback(uint16_t port, int timeout_ms) { return connect_loopback_impl(port, timeout_ms); }
void close_socket(sup_socket_t sock) { sys_close_socket(sock); }
void shutdown_socket(sup_socket_t sock) { sys_shutdown_socket(sock); }
bool TunnelIpTracker::try_acquire(const std::string& ip, size_t max_per_ip) { std::lock_guard<std::mutex> lock(mutex); size_t& count = counts[ip]; if (max_per_ip > 0 && count >= max_per_ip) return false; ++count; return true; }
void TunnelIpTracker::release(const std::string& ip) { std::lock_guard<std::mutex> lock(mutex); auto it = counts.find(ip); if (it == counts.end()) return; if (it->second <= 1) counts.erase(it); else --it->second; }
void AuditSink::write(const std::string& line) { std::lock_guard<std::mutex> lock(mutex); if (file.is_open()) { file << line << "\n"; file.flush(); } }
std::string make_audit_line(const std::string& event, const std::string& room_id,
                            const std::string& uploader, const std::string& ip,
                            const std::string& detail) {
    std::ostringstream ss;
    ss << crumblt::io::utc_now_iso8601()
       << " event=" << crumblt::io::sanitize_audit_field(event, 64);
    const std::string clean_room = crumblt::io::sanitize_audit_field(room_id, 64);
    if (!clean_room.empty()) ss << " room=" << clean_room;
    const std::string clean_uploader = crumblt::io::sanitize_audit_field(uploader, 96);
    if (!clean_uploader.empty()) ss << " uploader=\"" << clean_uploader << "\"";
    const std::string clean_ip = crumblt::io::sanitize_audit_field(ip, 64);
    if (!clean_ip.empty()) ss << " ip=" << clean_ip;
    const std::string clean_detail = crumblt::io::sanitize_audit_field(detail, 1024);
    if (!clean_detail.empty()) ss << " " << clean_detail;
    return ss.str();
}



bool send_all(sup_socket_t s, const char* data, size_t n) { return sys_send_all(s, data, n); }

} // namespace crumblt::sup_tunnel
