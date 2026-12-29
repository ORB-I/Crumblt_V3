#pragma once
#include <cstdint>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#else
#include <sys/socket.h>

#endif
namespace crumblt::sup_tunnel {
#ifdef _WIN32
using sup_socket_t = SOCKET;
inline constexpr sup_socket_t kSupInvalidSocket = INVALID_SOCKET;
#else
using sup_socket_t = int;
inline constexpr sup_socket_t kSupInvalidSocket = -1;
#endif
struct TunnelResult { bool timed_out{false}; int64_t duration_ms{0}; uint64_t client_to_upstream{0}; uint64_t upstream_to_client{0}; };
TunnelResult forward_tunnel(sup_socket_t client, sup_socket_t upstream, int64_t idle_timeout_seconds);
sup_socket_t connect_loopback(uint16_t port, int timeout_ms);
void close_socket(sup_socket_t sock);
// Half-close for writes: wakes a forward_tunnel blocked in select()
// on this socket (used to kick punished users mid-session). The
// tunnel thread owns the final close.
void shutdown_socket(sup_socket_t sock);
bool send_all(sup_socket_t s, const char* data, size_t n);
std::string make_audit_line(const std::string& event, const std::string& room_id, const std::string& uploader, const std::string& ip, const std::string& detail);
struct TunnelIpTracker { std::mutex mutex; std::map<std::string, size_t> counts; bool try_acquire(const std::string& ip, size_t max_per_ip); void release(const std::string& ip); };
struct AuditSink { std::mutex mutex; std::ofstream file; void write(const std::string& line); };
} // namespace crumblt::sup_tunnel
