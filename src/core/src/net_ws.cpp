#include "crumblt/core/net_ws.hpp"
#include "crumblt/core/tls.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
using ws_socket_t = SOCKET;
static constexpr ws_socket_t kInvalidSocket = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
using ws_socket_t = int;
static constexpr ws_socket_t kInvalidSocket = -1;
#endif

namespace {

constexpr uintptr_t kInvalidSocketValue = ~static_cast<uintptr_t>(0);
constexpr size_t kMaxHeaderBytes = 32 * 1024;
constexpr size_t kMaxFrameBytes = 16u * 1024u * 1024u;
constexpr size_t kMaxPendingHandshakes = 32;
constexpr int kConnectTimeoutMs = 5000;
constexpr int kHandshakeTimeoutMs = 5000;
constexpr int kSendTimeoutMs = 5000;

std::atomic<int> g_socket_refs{0};
std::mutex g_path_mutex;
std::string g_ws_path{"/"};
bool g_ws_path_valid{true};
bool g_ws_url_set{false};
bool g_ws_url_valid{false};
bool g_ws_url_tls{false};
std::string g_ws_url_host;
uint16_t g_ws_url_port{80};
std::string g_ws_url_path{"/"};
std::string g_ws_bearer;
bool g_ws_bearer_valid{true};

ws_socket_t to_socket(uintptr_t handle) {
    return static_cast<ws_socket_t>(handle);
}

uintptr_t from_socket(ws_socket_t socket) {
    return static_cast<uintptr_t>(socket);
}

bool socket_valid(uintptr_t handle) {
    return handle != kInvalidSocketValue;
}

bool ensure_sockets() {
#ifdef _WIN32
    if (g_socket_refs.fetch_add(1) == 0) {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            g_socket_refs.fetch_sub(1);
            return false;
        }
    }
#else
    g_socket_refs.fetch_add(1);
#endif
    return true;
}

void release_sockets() {
#ifdef _WIN32
    if (g_socket_refs.fetch_sub(1) == 1) {
        WSACleanup();
    }
#else
    g_socket_refs.fetch_sub(1);
#endif
}

void close_socket(ws_socket_t socket) {
    if (socket == kInvalidSocket) return;
#ifdef _WIN32
    closesocket(socket);
#else
    close(socket);
#endif
}

bool would_block() {
#ifdef _WIN32
    return WSAGetLastError() == WSAEWOULDBLOCK;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}

void set_tcp_nodelay(ws_socket_t socket) {
    int yes = 1;
    setsockopt(socket, IPPROTO_TCP, TCP_NODELAY,
               reinterpret_cast<const char*>(&yes), sizeof(yes));
}

void set_socket_timeout(ws_socket_t socket, int timeout_ms) {
#ifdef _WIN32
    DWORD timeout = static_cast<DWORD>(std::max(1, timeout_ms));
    setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO,
               reinterpret_cast<const char*>(&timeout), sizeof(timeout));
#else
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

bool set_nonblocking(ws_socket_t socket, bool enabled) {
#ifdef _WIN32
    u_long mode = enabled ? 1 : 0;
    return ioctlsocket(socket, FIONBIO, &mode) == 0;
#else
    const int flags = fcntl(socket, F_GETFL, 0);
    if (flags < 0) return false;
    return fcntl(socket, F_SETFL, enabled ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK)) == 0;
#endif
}

bool wait_writable(ws_socket_t socket, int timeout_ms) {
    fd_set write_set;
    FD_ZERO(&write_set);
    FD_SET(socket, &write_set);
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    return select(static_cast<int>(socket) + 1, nullptr, &write_set, nullptr, &tv) > 0;
}

bool wait_readable(ws_socket_t socket, int timeout_ms) {
    fd_set read_set;
    FD_ZERO(&read_set);
    FD_SET(socket, &read_set);
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    return select(static_cast<int>(socket) + 1, &read_set, nullptr, nullptr, &tv) > 0;
}

bool send_all(ws_socket_t socket, const void* data, size_t size, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(std::max(1, timeout_ms));
    const char* bytes = static_cast<const char*>(data);
    size_t sent = 0;
    while (sent < size) {
        const int chunk = static_cast<int>(std::min<size_t>(size - sent, 64 * 1024));
#ifdef _WIN32
        const int n = send(socket, bytes + sent, chunk, 0);
#else
        const int n = static_cast<int>(send(socket, bytes + sent, chunk, 0));
#endif
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && would_block() &&
            std::chrono::steady_clock::now() < deadline &&
            wait_writable(socket, 50)) {
            continue;
        }
        return false;
    }
    return true;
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

std::string header_value(const std::string& headers, const std::string& name) {
    std::istringstream stream(headers);
    std::string line;
    const std::string wanted = lower_ascii(name);
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        if (lower_ascii(trim_ascii(line.substr(0, colon))) == wanted) {
            return trim_ascii(line.substr(colon + 1));
        }
    }
    return {};
}

int64_t steady_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool is_ws_tchar(unsigned char c) {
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

bool has_ws_ctl(const std::string& value, bool allow_tab = false) {
    for (unsigned char c : value) {
        if (c == 0x7f) return true;
        if (c < 0x20 && !(allow_tab && c == '\t')) return true;
    }
    return false;
}

bool ws_header_has_token(const std::string& value, const std::string& token) {
    const std::string lowered = lower_ascii(value);
    size_t pos = 0;
    while (pos <= lowered.size()) {
        const size_t comma = lowered.find(',', pos);
        const std::string part = trim_ascii(
            comma == std::string::npos ? lowered.substr(pos) : lowered.substr(pos, comma - pos));
        if (part == token) return true;
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return false;
}

bool valid_ws_key(const std::string& key) {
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
        if (has_ws_ctl(line)) {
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
            if (!is_ws_tchar(c)) {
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
        if (has_ws_ctl(value, true)) {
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
    if (host.empty() || host.size() > 255 || has_ws_ctl(host)) return false;
    if (host.find_first_of(" /\\@#?") != std::string::npos) return false;
    return true;
}

bool read_headers(ws_socket_t socket, std::string& buffer, size_t max_bytes) {
    while (buffer.find("\r\n\r\n") == std::string::npos) {
        char chunk[4096];
        const int n = recv(socket, chunk, sizeof(chunk), 0);
        if (n <= 0) return false;
        buffer.append(chunk, static_cast<size_t>(n));
        if (buffer.size() > max_bytes) return false;
    }
    return true;
}

bool read_headers_tls(crumblt::tls::Client& tls, std::string& buffer, size_t max_bytes) {
    while (buffer.find("\r\n\r\n") == std::string::npos) {
        char chunk[4096];
        std::string error;
        const int n = tls.recv_blocking(chunk, sizeof(chunk), error);
        if (n <= 0) return false;
        buffer.append(chunk, static_cast<size_t>(n));
        if (buffer.size() > max_bytes) return false;
    }
    return true;
}

bool connect_tcp_host(const std::string& host, uint16_t port, int timeout_ms,
                      ws_socket_t& out_socket) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* result = nullptr;
    const std::string port_text = std::to_string(port);
    if (getaddrinfo(host.c_str(), port_text.c_str(), &hints, &result) != 0 || !result) {
        return false;
    }
    ws_socket_t connected = kInvalidSocket;
    for (addrinfo* ai = result; ai != nullptr; ai = ai->ai_next) {
        ws_socket_t candidate = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (candidate == kInvalidSocket) continue;
        set_nonblocking(candidate, true);
        const int connect_result = ::connect(candidate, ai->ai_addr,
                                             static_cast<int>(ai->ai_addrlen));
        bool ok = connect_result == 0;
        if (!ok && would_block()) {
            if (wait_writable(candidate, timeout_ms)) {
                int error = 0;
                socklen_t length = sizeof(error);
                getsockopt(candidate, SOL_SOCKET, SO_ERROR,
                           reinterpret_cast<char*>(&error), &length);
                ok = error == 0;
            }
        }
        if (ok) {
            set_tcp_nodelay(candidate);
            set_nonblocking(candidate, false);
            connected = candidate;
            break;
        }
        close_socket(candidate);
    }
    freeaddrinfo(result);
    if (connected == kInvalidSocket) return false;
    out_socket = connected;
    return true;
}

// --- SHA-1 (RFC 3174), only used for the WebSocket accept key. ---

uint32_t rol(uint32_t value, int bits) {
    return (value << bits) | (value >> (32 - bits));
}

void sha1(const uint8_t* data, size_t length, uint8_t out[20]) {
    uint32_t h0 = 0x67452301;
    uint32_t h1 = 0xEFCDAB89;
    uint32_t h2 = 0x98BADCFE;
    uint32_t h3 = 0x10325476;
    uint32_t h4 = 0xC3D2E1F0;

    std::vector<uint8_t> message(data, data + length);
    const uint64_t bit_length = static_cast<uint64_t>(length) * 8;
    message.push_back(0x80);
    while (message.size() % 64 != 56) message.push_back(0);
    for (int i = 7; i >= 0; --i) {
        message.push_back(static_cast<uint8_t>((bit_length >> (i * 8)) & 0xFF));
    }

    for (size_t offset = 0; offset < message.size(); offset += 64) {
        uint32_t w[80]{};
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(message[offset + i * 4]) << 24) |
                   (static_cast<uint32_t>(message[offset + i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(message[offset + i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(message[offset + i * 4 + 3]);
        }
        for (int i = 16; i < 80; ++i) {
            w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }

        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; ++i) {
            uint32_t f = 0;
            uint32_t k = 0;
            if (i < 20) {
                f = (b & c) | ((~b) & d);
                k = 0x5A827999;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDC;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6;
            }
            const uint32_t temp = rol(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rol(b, 30);
            b = a;
            a = temp;
        }

        h0 += a;
        h1 += b;
        h2 += c;
        h3 += d;
        h4 += e;
    }

    const uint32_t words[5] = {h0, h1, h2, h3, h4};
    for (int i = 0; i < 5; ++i) {
        out[i * 4] = static_cast<uint8_t>((words[i] >> 24) & 0xFF);
        out[i * 4 + 1] = static_cast<uint8_t>((words[i] >> 16) & 0xFF);
        out[i * 4 + 2] = static_cast<uint8_t>((words[i] >> 8) & 0xFF);
        out[i * 4 + 3] = static_cast<uint8_t>(words[i] & 0xFF);
    }
}

std::string base64_encode(const uint8_t* data, size_t length) {
    static const char table[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((length + 2) / 3 * 4);
    size_t i = 0;
    while (i + 2 < length) {
        const uint32_t value = (static_cast<uint32_t>(data[i]) << 16) |
                               (static_cast<uint32_t>(data[i + 1]) << 8) |
                               static_cast<uint32_t>(data[i + 2]);
        out.push_back(table[(value >> 18) & 0x3F]);
        out.push_back(table[(value >> 12) & 0x3F]);
        out.push_back(table[(value >> 6) & 0x3F]);
        out.push_back(table[value & 0x3F]);
        i += 3;
    }
    if (i < length) {
        uint32_t value = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < length) value |= static_cast<uint32_t>(data[i + 1]) << 8;
        out.push_back(table[(value >> 18) & 0x3F]);
        out.push_back(table[(value >> 12) & 0x3F]);
        out.push_back(i + 1 < length ? table[(value >> 6) & 0x3F] : '=');
        out.push_back('=');
    }
    return out;
}

bool secure_random_bytes(void* buffer, size_t size) {
    if (!buffer || size == 0) return true;
#ifdef _WIN32
    return BCryptGenRandom(nullptr, static_cast<PUCHAR>(buffer), static_cast<ULONG>(size),
                           BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#else
    std::ifstream urandom("/dev/urandom", std::ios::binary);
    if (!urandom) return false;
    return static_cast<bool>(urandom.read(static_cast<char*>(buffer),
                                          static_cast<std::streamsize>(size)));
#endif
}

std::string make_ws_key() {
    std::array<uint8_t, 16> nonce{};
    if (!secure_random_bytes(nonce.data(), nonce.size())) return {};
    return base64_encode(nonce.data(), nonce.size());
}

std::string ws_accept_key(const std::string& client_key) {
    const std::string source = client_key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    uint8_t digest[20]{};
    sha1(reinterpret_cast<const uint8_t*>(source.data()), source.size(), digest);
    return base64_encode(digest, sizeof(digest));
}

bool ws_send_frame(ENetPeer* peer, uint8_t opcode, const std::string& payload) {
    if (!peer || !socket_valid(peer->socket)) return false;
    std::string frame;
    frame.reserve(payload.size() + 14);
    frame.push_back(static_cast<char>(0x80 | (opcode & 0x0F)));
    const uint8_t mask_bit = peer->mask_frames ? 0x80 : 0x00;
    if (payload.size() <= 125) {
        frame.push_back(static_cast<char>(mask_bit | payload.size()));
    } else if (payload.size() <= 0xFFFF) {
        frame.push_back(static_cast<char>(mask_bit | 126));
        frame.push_back(static_cast<char>((payload.size() >> 8) & 0xFF));
        frame.push_back(static_cast<char>(payload.size() & 0xFF));
    } else {
        frame.push_back(static_cast<char>(mask_bit | 127));
        const uint64_t size = payload.size();
        for (int i = 7; i >= 0; --i) {
            frame.push_back(static_cast<char>((size >> (i * 8)) & 0xFF));
        }
    }
    if (peer->mask_frames) {
        std::array<uint8_t, 4> mask{};
        if (!secure_random_bytes(mask.data(), mask.size())) return false;
        frame.append(reinterpret_cast<const char*>(mask.data()), mask.size());
        const size_t payload_offset = frame.size();
        frame.append(payload);
        for (size_t i = 0; i < payload.size(); ++i) {
            frame[payload_offset + i] = static_cast<char>(
                static_cast<uint8_t>(frame[payload_offset + i]) ^ mask[i % 4]);
        }
    } else {
        frame.append(payload);
    }
    if (peer->tls) {
        std::string error;
        return peer->tls->send_all(frame.data(), frame.size(), kSendTimeoutMs, error);
    }
    return send_all(to_socket(peer->socket), frame.data(), frame.size(), kSendTimeoutMs);
}

void queue_event(ENetHost* host, ENetEvent event) {
    if (host) host->events.push_back(event);
}

void mark_disconnected(ENetPeer* peer, bool queue) {
    if (!peer) return;
    if (peer->state == ENET_PEER_STATE_CONNECTED ||
        peer->state == ENET_PEER_STATE_DISCONNECTING) {
        if (peer->host && peer->host->connectedPeers > 0) --peer->host->connectedPeers;
    }
    peer->state = ENET_PEER_STATE_DISCONNECTED;
    if (peer->tls) {
        peer->tls->close();
        peer->tls.reset();
        peer->socket = kInvalidSocketValue;
    } else if (socket_valid(peer->socket)) {
        close_socket(to_socket(peer->socket));
        peer->socket = kInvalidSocketValue;
    }
    peer->inbuf.clear();
    peer->fragment.clear();
    peer->fragment_opcode = 0;
    if (queue && peer->host) {
        ENetEvent event;
        event.type = ENET_EVENT_TYPE_DISCONNECT;
        event.peer = peer;
        queue_event(peer->host, event);
    }
}

void deliver_message(ENetPeer* peer, const std::string& payload) {
    if (!peer || !peer->host || payload.empty()) return;
    const uint8_t channel = static_cast<uint8_t>(payload[0]);
    ENetPacket* packet = enet_packet_create(payload.data() + 1, payload.size() - 1, 0);
    if (!packet) return;
    ENetEvent event;
    event.type = ENET_EVENT_TYPE_RECEIVE;
    event.peer = peer;
    event.channelID = channel;
    event.packet = packet;
    queue_event(peer->host, event);
}

void handle_frame(ENetPeer* peer, uint8_t opcode, const std::string& payload) {
    switch (opcode) {
        case 0x0: // continuation
            peer->fragment += payload;
            if (peer->fragment.size() > kMaxFrameBytes) {
                mark_disconnected(peer, true);
                return;
            }
            break;
        case 0x1: // text (treat like binary for protocol compatibility)
        case 0x2: // binary
            peer->fragment = payload;
            peer->fragment_opcode = opcode;
            break;
        case 0x8: // close
            if (!peer->close_sent) {
                peer->close_sent = true;
                ws_send_frame(peer, 0x8, payload);
            }
            mark_disconnected(peer, true);
            return;
        case 0x9: // ping
            ws_send_frame(peer, 0xA, payload);
            return;
        case 0xA: // pong
            return;
        default:
            return;
    }
    // Fragmented frames are only delivered once the final fragment arrives;
    // handle_frame is called with the FIN flag folded into this check by the
    // caller for the first/continuation frame.
}

void pump_peer(ENetPeer* peer) {
    if (!peer || peer->state != ENET_PEER_STATE_CONNECTED ||
        !socket_valid(peer->socket)) {
        return;
    }
    const ws_socket_t socket = to_socket(peer->socket);
    char buffer[16 * 1024];
    if (peer->tls) {
        for (;;) {
            std::string error;
            const int n = peer->tls->recv_nonblocking(buffer, sizeof(buffer), error);
            if (n > 0) {
                peer->inbuf.append(buffer, static_cast<size_t>(n));
                if (peer->inbuf.size() > kMaxFrameBytes + 64) {
                    mark_disconnected(peer, true);
                    return;
                }
                continue;
            }
            if (n == 0) {
                mark_disconnected(peer, true);
                return;
            }
            if (n == -1) break;
            mark_disconnected(peer, true);
            return;
        }
    } else {
        for (;;) {
            const int n = recv(socket, buffer, sizeof(buffer), 0);
            if (n > 0) {
                peer->inbuf.append(buffer, static_cast<size_t>(n));
                if (peer->inbuf.size() > kMaxFrameBytes + 64) {
                    mark_disconnected(peer, true);
                    return;
                }
                continue;
            }
            if (n == 0) {
                mark_disconnected(peer, true);
                return;
            }
            if (would_block()) break;
            mark_disconnected(peer, true);
            return;
        }
    }

    while (peer->state == ENET_PEER_STATE_CONNECTED && peer->inbuf.size() >= 2) {
        const uint8_t b0 = static_cast<uint8_t>(peer->inbuf[0]);
        const uint8_t b1 = static_cast<uint8_t>(peer->inbuf[1]);
        const bool fin = (b0 & 0x80) != 0;
        const uint8_t opcode = b0 & 0x0F;
        if ((b0 & 0x70) != 0) { // RSV bits are unsupported without extensions.
            mark_disconnected(peer, true);
            return;
        }
        const bool masked = (b1 & 0x80) != 0;
        if (masked != !peer->mask_frames) { // Server peers require masked client frames.
            mark_disconnected(peer, true);
            return;
        }
        uint64_t length = b1 & 0x7F;
        const bool control_frame = opcode >= 0x8;
        if (control_frame && (length > 125 || !fin)) {
            mark_disconnected(peer, true);
            return;
        }
        size_t offset = 2;
        if (length == 126) {
            if (peer->inbuf.size() < 4) break;
            length = (static_cast<uint64_t>(static_cast<uint8_t>(peer->inbuf[2])) << 8) |
                     static_cast<uint8_t>(peer->inbuf[3]);
            offset = 4;
        } else if (length == 127) {
            if (peer->inbuf.size() < 10) break;
            length = 0;
            for (int i = 0; i < 8; ++i) {
                length = (length << 8) |
                         static_cast<uint8_t>(peer->inbuf[2 + static_cast<size_t>(i)]);
            }
            offset = 10;
        }
        if (control_frame && length > 125) {
            mark_disconnected(peer, true);
            return;
        }
        if (length > kMaxFrameBytes) {
            mark_disconnected(peer, true);
            return;
        }
        std::array<uint8_t, 4> mask{};
        if (masked) {
            if (peer->inbuf.size() < offset + 4) break;
            for (int i = 0; i < 4; ++i) {
                mask[static_cast<size_t>(i)] =
                    static_cast<uint8_t>(peer->inbuf[offset + static_cast<size_t>(i)]);
            }
            offset += 4;
        }
        if (peer->inbuf.size() < offset + length) break;
        std::string payload = peer->inbuf.substr(offset, static_cast<size_t>(length));
        peer->inbuf.erase(0, offset + static_cast<size_t>(length));
        if (masked) {
            for (size_t i = 0; i < payload.size(); ++i) {
                payload[i] = static_cast<char>(
                    static_cast<uint8_t>(payload[i]) ^ mask[i % 4]);
            }
        }

        if (opcode == 0x0) {
            if (peer->fragment_opcode == 0) {
                mark_disconnected(peer, true);
                return;
            }
            peer->fragment += payload;
            if (peer->fragment.size() > kMaxFrameBytes) {
                mark_disconnected(peer, true);
                return;
            }
            if (fin) {
                deliver_message(peer, peer->fragment);
                peer->fragment.clear();
                peer->fragment_opcode = 0;
            }
            continue;
        }
        if (opcode == 0x1 || opcode == 0x2) {
            if (peer->fragment_opcode != 0) {
                mark_disconnected(peer, true);
                return;
            }
            if (!fin) {
                peer->fragment = payload;
                peer->fragment_opcode = opcode;
                continue;
            }
            deliver_message(peer, payload);
            continue;
        }
        if (opcode != 0x8 && opcode != 0x9 && opcode != 0xA) {
            mark_disconnected(peer, true);
            return;
        }
        handle_frame(peer, opcode, payload);
    }
}

ENetPeer* find_free_peer(ENetHost* host, size_t& index_out) {
    for (size_t i = 0; i < host->peerCount; ++i) {
        ENetPeer& candidate = host->peer_storage[i];
        if (candidate.state == ENET_PEER_STATE_DISCONNECTED &&
            !socket_valid(candidate.socket) && !candidate.tls &&
            candidate.data == nullptr) {
            index_out = i;
            return &candidate;
        }
    }
    return nullptr;
}

void close_pending_at(ENetHost* host, size_t index) {
    auto& pending = host->pending_handshakes[index];
    if (socket_valid(pending.socket)) close_socket(to_socket(pending.socket));
    host->pending_handshakes.erase(host->pending_handshakes.begin() +
                                   static_cast<std::ptrdiff_t>(index));
}

void reject_pending(ENetHost* host, size_t index, const char* status) {
    auto& pending = host->pending_handshakes[index];
    if (socket_valid(pending.socket)) {
        const std::string response = std::string("HTTP/1.1 ") + status +
            "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send_all(to_socket(pending.socket), response.data(), response.size(), 250);
    }
    close_pending_at(host, index);
}

void accept_connections(ENetHost* host) {
    if (!host || !socket_valid(host->listen_socket)) return;
    for (int accepted = 0; accepted < 16; ++accepted) {
        sockaddr_in client_addr{};
        socklen_t addr_length = sizeof(client_addr);
        const ws_socket_t client = accept(to_socket(host->listen_socket),
            reinterpret_cast<sockaddr*>(&client_addr), &addr_length);
        if (client == kInvalidSocket) break;
        if (host->pending_handshakes.size() >= kMaxPendingHandshakes) {
            const std::string busy =
                "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            set_nonblocking(client, true);
            send_all(client, busy.data(), busy.size(), 100);
            close_socket(client);
            continue;
        }
        set_tcp_nodelay(client);
        // Accepted sockets stay nonblocking: handshake bytes are accumulated
        // incrementally in enet_host_service and bounded by a hard deadline.
        set_nonblocking(client, true);
        ENetPendingHandshake pending;
        pending.socket = from_socket(client);
        pending.deadline_ms = steady_now_ms() + kHandshakeTimeoutMs;
        pending.address_host = client_addr.sin_addr.s_addr;
        pending.address_port = ntohs(client_addr.sin_port);
        host->pending_handshakes.push_back(std::move(pending));
    }
}

void service_pending_handshakes(ENetHost* host) {
    if (!host) return;
    const int64_t now = steady_now_ms();
    for (size_t i = 0; i < host->pending_handshakes.size();) {
        ENetPendingHandshake& pending = host->pending_handshakes[i];
        if (now >= pending.deadline_ms) {
            close_pending_at(host, i);
            continue;
        }
        bool close_now = false;
        char chunk[4096];
        while (true) {
            const int n = recv(to_socket(pending.socket), chunk, sizeof(chunk), 0);
            if (n > 0) {
                pending.input.append(chunk, static_cast<size_t>(n));
                if (pending.input.size() > kMaxHeaderBytes) {
                    close_now = true;
                    break;
                }
                continue;
            }
            if (n == 0) {
                close_now = true;
                break;
            }
            if (would_block()) break;
            close_now = true;
            break;
        }
        if (close_now) {
            close_pending_at(host, i);
            continue;
        }
        const size_t header_end = pending.input.find("\r\n\r\n");
        if (header_end == std::string::npos) {
            ++i;
            continue;
        }
        const std::string headers = pending.input.substr(0, header_end);
        const std::string leftover = pending.input.substr(header_end + 4);

        const size_t first_end = headers.find("\r\n");
        const std::string request_line = first_end == std::string::npos
            ? headers : headers.substr(0, first_end);
        const size_t sp1 = request_line.find(' ');
        const size_t sp2 = sp1 == std::string::npos ? std::string::npos
                                                     : request_line.find(' ', sp1 + 1);
        if (sp1 == std::string::npos || sp2 == std::string::npos ||
            request_line.find(' ', sp2 + 1) != std::string::npos) {
            reject_pending(host, i, "400 Bad Request");
            continue;
        }
        const std::string method = request_line.substr(0, sp1);
        const std::string target = request_line.substr(sp1 + 1, sp2 - sp1 - 1);
        const std::string version = request_line.substr(sp2 + 1);
        std::string error;
        std::vector<std::pair<std::string, std::string>> parsed_headers;
        const std::string header_lines = first_end == std::string::npos
            ? std::string{} : headers.substr(first_end + 2);
        if (method != "GET" || version != "HTTP/1.1" ||
            target.empty() || target[0] != '/' || target.size() > 2048 ||
            has_ws_ctl(target) || target.find('#') != std::string::npos ||
            !parse_strict_headers(header_lines, parsed_headers, error)) {
            reject_pending(host, i, "400 Bad Request");
            continue;
        }
        const std::string expected_path = host->expected_ws_path.empty()
            ? std::string("/") : host->expected_ws_path;
        // The authoritative room path is /room/<id>, but loopback direct
        // connections (local diagnostics/tests) historically dial "/". Accept
        // both while still rejecting every other target and the invalid marker.
        const bool path_ok = target == expected_path ||
            (target == "/" && expected_path != "/" && expected_path != "\x01invalid");
        if (!path_ok) {
            reject_pending(host, i, "404 Not Found");
            continue;
        }
        const std::string host_header = ws_header_get(parsed_headers, "host");
        const std::string upgrade = lower_ascii(ws_header_get(parsed_headers, "upgrade"));
        const std::string connection = ws_header_get(parsed_headers, "connection");
        const std::string ws_version = ws_header_get(parsed_headers, "sec-websocket-version");
        const std::string key = ws_header_get(parsed_headers, "sec-websocket-key");
        if (!valid_ws_host_header(host_header) || upgrade != "websocket" ||
            !ws_header_has_token(connection, "upgrade") || ws_version != "13" ||
            !valid_ws_key(key)) {
            reject_pending(host, i, "400 Bad Request");
            continue;
        }

        size_t peer_index = 0;
        ENetPeer* peer = find_free_peer(host, peer_index);
        if (!peer) {
            reject_pending(host, i, "503 Service Unavailable");
            continue;
        }
        const std::string response =
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: " + ws_accept_key(key) + "\r\n\r\n";
        if (!send_all(to_socket(pending.socket), response.data(), response.size(),
                      kSendTimeoutMs)) {
            close_pending_at(host, i);
            continue;
        }

        peer->host = host;
        peer->socket = pending.socket;
        peer->tls.reset();
        peer->state = ENET_PEER_STATE_CONNECTED;
        peer->incomingPeerID = static_cast<uint32_t>(peer_index);
        peer->mask_frames = false;
        peer->close_sent = false;
        peer->data = nullptr;
        peer->address.host = pending.address_host;
        peer->address.port = pending.address_port;
        peer->inbuf = std::move(leftover);
        peer->fragment.clear();
        peer->fragment_opcode = 0;
        ++host->connectedPeers;

        ENetEvent event;
        event.type = ENET_EVENT_TYPE_CONNECT;
        event.peer = peer;
        queue_event(host, event);
        host->pending_handshakes.erase(host->pending_handshakes.begin() +
                                       static_cast<std::ptrdiff_t>(i));
    }
}

void service_peer(ENetPeer* peer) {
    if (!peer) return;
    pump_peer(peer);
}

} // namespace

int enet_initialize() {
    return ensure_sockets() ? 0 : -1;
}

void enet_deinitialize() {
    release_sockets();
}

ENetHost* enet_host_create(const ENetAddress* address,
                           size_t peerCount,
                           size_t channelLimit,
                           uint32_t incomingBandwidth,
                           uint32_t outgoingBandwidth) {
    (void)channelLimit;
    (void)incomingBandwidth;
    (void)outgoingBandwidth;
    if (!ensure_sockets()) return nullptr;
    if (peerCount == 0) peerCount = 1;

    ENetHost* host = new ENetHost();
    host->peer_storage.resize(peerCount);
    host->peerCount = peerCount;
    host->peers = host->peer_storage.data();
    host->listen_socket = kInvalidSocketValue;

    if (address && address->port != 0) {
        const ws_socket_t listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener == kInvalidSocket) {
            delete host;
            release_sockets();
            return nullptr;
        }
        int yes = 1;
        setsockopt(listener, SOL_SOCKET, SO_REUSEADDR,
                   reinterpret_cast<const char*>(&yes), sizeof(yes));
        sockaddr_in bind_address{};
        bind_address.sin_family = AF_INET;
        // The room server transport is loopback-only by default. ENET_HOST_ANY
        // means loopback here; callers that need another bind address must use
        // an explicit numeric host.
        bind_address.sin_addr.s_addr =
            address->host == ENET_HOST_ANY ? htonl(INADDR_LOOPBACK) : address->host;
        bind_address.sin_port = htons(address->port);
        if (bind(listener, reinterpret_cast<sockaddr*>(&bind_address),
                 sizeof(bind_address)) != 0 ||
            listen(listener, 64) != 0) {
            close_socket(listener);
            delete host;
            release_sockets();
            return nullptr;
        }
        set_nonblocking(listener, true);
        host->listen_socket = from_socket(listener);
        host->is_server = true;
    }
    return host;
}

void enet_host_destroy(ENetHost* host) {
    if (!host) return;
    if (socket_valid(host->listen_socket)) {
        close_socket(to_socket(host->listen_socket));
        host->listen_socket = kInvalidSocketValue;
    }
    for (auto& pending : host->pending_handshakes) {
        if (socket_valid(pending.socket)) close_socket(to_socket(pending.socket));
    }
    host->pending_handshakes.clear();
    for (auto& peer : host->peer_storage) {
        if (peer.tls) {
            peer.tls->close();
            peer.tls.reset();
            peer.socket = kInvalidSocketValue;
        } else if (socket_valid(peer.socket)) {
            close_socket(to_socket(peer.socket));
            peer.socket = kInvalidSocketValue;
        }
        peer.state = ENET_PEER_STATE_DISCONNECTED;
    }
    for (auto& event : host->events) {
        if (event.packet) enet_packet_destroy(event.packet);
    }
    host->events.clear();
    delete host;
    release_sockets();
}

ENetPeer* enet_host_connect(ENetHost* host,
                            const ENetAddress* address,
                            size_t channelCount,
                            uint32_t data) {
    (void)channelCount;
    (void)data;
    if (!host || !address) return nullptr;
    ENetPeer* peer = nullptr;
    for (size_t i = 0; i < host->peerCount; ++i) {
        ENetPeer& candidate = host->peer_storage[i];
        if (candidate.state == ENET_PEER_STATE_DISCONNECTED &&
            !socket_valid(candidate.socket) && !candidate.tls && candidate.data == nullptr) {
            peer = &candidate;
            peer->incomingPeerID = static_cast<uint32_t>(i);
            break;
        }
    }
    if (!peer) return nullptr;

    bool url_set = false;
    bool url_valid = false;
    bool use_tls = false;
    std::string ws_host;
    uint16_t ws_port = 0;
    std::string ws_path;
    {
        std::lock_guard<std::mutex> lock(g_path_mutex);
        url_set = g_ws_url_set;
        if (url_set) {
            url_valid = g_ws_url_valid;
            use_tls = g_ws_url_tls;
            ws_host = g_ws_url_host;
            ws_port = g_ws_url_port;
            ws_path = g_ws_url_path;
        } else {
            char ip_text[INET_ADDRSTRLEN]{};
            inet_ntop(AF_INET, &address->host, ip_text, sizeof(ip_text));
            ws_host = ip_text;
            ws_port = address->port;
            if (!g_ws_path_valid) return nullptr;
            ws_path = g_ws_path.empty() ? "/" : g_ws_path;
        }
    }
    if (url_set && !url_valid) return nullptr;
    if (ws_host.empty() || ws_port == 0) return nullptr;
    if (ws_path.empty()) ws_path = "/";

    const std::string key = make_ws_key();
    if (key.empty()) return nullptr;
    const uint16_t default_port = use_tls ? 443 : 80;
    const bool ipv6_host = ws_host.find(':') != std::string::npos;
    std::ostringstream request;
    request << "GET " << ws_path << " HTTP/1.1\r\n"
            << "Host: " << (ipv6_host ? "[" + ws_host + "]" : ws_host);
    if (ws_port != default_port) request << ":" << ws_port;
    request << "\r\n"
            << "Upgrade: websocket\r\n"
            << "Connection: Upgrade\r\n"
            << "Sec-WebSocket-Key: " << key << "\r\n"
            << "Sec-WebSocket-Version: 13\r\n";
    { std::string b; { std::lock_guard<std::mutex> lk(g_path_mutex); b = g_ws_bearer_valid ? g_ws_bearer : std::string{}; } if (!b.empty()) request << "Authorization: Bearer " << b << "\r\n"; }
    request << "\r\n";
    const std::string request_text = request.str();

    std::string response;
    const std::string expected_accept = ws_accept_key(key);
    ws_socket_t client = kInvalidSocket;
    std::shared_ptr<crumblt::tls::Client> tls_client;

    if (use_tls) {
        tls_client = std::make_shared<crumblt::tls::Client>();
        std::string tls_error;
        if (!tls_client->connect(ws_host, ws_port, kConnectTimeoutMs, tls_error)) {
            return nullptr;
        }
        if (!tls_client->send_all(request_text.data(), request_text.size(),
                                  kSendTimeoutMs, tls_error)) {
            tls_client->close();
            return nullptr;
        }
        if (!read_headers_tls(*tls_client, response, kMaxHeaderBytes)) {
            tls_client->close();
            return nullptr;
        }
        client = to_socket(static_cast<uintptr_t>(tls_client->native_socket()));
        if (client == kInvalidSocket) {
            tls_client->close();
            return nullptr;
        }
    } else {
        if (!connect_tcp_host(ws_host, ws_port, kConnectTimeoutMs, client)) {
            return nullptr;
        }
        set_socket_timeout(client, kHandshakeTimeoutMs);
        if (!send_all(client, request_text.data(), request_text.size(), kSendTimeoutMs)) {
            close_socket(client);
            return nullptr;
        }
        if (!read_headers(client, response, kMaxHeaderBytes)) {
            close_socket(client);
            return nullptr;
        }
    }

    const size_t header_end = response.find("\r\n\r\n");
    if (header_end == std::string::npos) {
        if (tls_client) tls_client->close(); else close_socket(client);
        return nullptr;
    }
    const std::string headers = response.substr(0, header_end);
    const std::string leftover = response.substr(header_end + 4);
    const size_t first_end = headers.find("\r\n");
    const std::string status_line = first_end == std::string::npos
        ? headers : headers.substr(0, first_end);
    const size_t status_sp1 = status_line.find(' ');
    const size_t status_sp2 = status_sp1 == std::string::npos
        ? std::string::npos : status_line.find(' ', status_sp1 + 1);
    bool response_ok = false;
    if (status_sp1 != std::string::npos && status_sp2 != std::string::npos &&
        status_line.substr(0, status_sp1) == "HTTP/1.1" &&
        status_line.substr(status_sp1 + 1, status_sp2 - status_sp1 - 1) == "101" &&
        !has_ws_ctl(status_line)) {
        std::vector<std::pair<std::string, std::string>> parsed;
        std::string parse_error;
        const std::string header_lines = first_end == std::string::npos
            ? std::string{} : headers.substr(first_end + 2);
        if (parse_strict_headers(header_lines, parsed, parse_error)) {
            const std::string upgrade = lower_ascii(ws_header_get(parsed, "upgrade"));
            const std::string connection = ws_header_get(parsed, "connection");
            response_ok = upgrade == "websocket" &&
                          ws_header_has_token(connection, "upgrade") &&
                          ws_header_get(parsed, "sec-websocket-accept") == expected_accept;
        }
    }
    if (!response_ok) {
        if (tls_client) tls_client->close(); else close_socket(client);
        return nullptr;
    }

    peer->host = host;
    peer->address = *address;
    peer->socket = from_socket(client);
    peer->tls = tls_client;
    peer->state = ENET_PEER_STATE_CONNECTED;
    peer->mask_frames = true;
    peer->close_sent = false;
    peer->data = nullptr;
    peer->inbuf = leftover;
    peer->fragment.clear();
    peer->fragment_opcode = 0;
    if (tls_client) tls_client->set_nonblocking(true);
    else set_nonblocking(client, true);
    ++host->connectedPeers;

    ENetEvent event;
    event.type = ENET_EVENT_TYPE_CONNECT;
    event.peer = peer;
    queue_event(host, event);
    return peer;
}

int enet_host_service(ENetHost* host, ENetEvent* event, uint32_t timeout) {
    if (!host || !event) return 0;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout);
    for (;;) {
        if (socket_valid(host->listen_socket)) accept_connections(host);
        service_pending_handshakes(host);
        for (size_t i = 0; i < host->peerCount; ++i) {
            service_peer(&host->peer_storage[i]);
        }
        if (!host->events.empty()) {
            *event = host->events.front();
            host->events.pop_front();
            return 1;
        }
        if (timeout == 0) return 0;

        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return 0;
        int remaining = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        if (remaining <= 0) return 0;
        if (!host->pending_handshakes.empty() && remaining > 50) remaining = 50;

        fd_set read_set;
        FD_ZERO(&read_set);
        ws_socket_t max_socket = kInvalidSocket;
        auto add_socket = [&](uintptr_t handle) {
            if (!socket_valid(handle)) return;
            const ws_socket_t socket = to_socket(handle);
            FD_SET(socket, &read_set);
            if (max_socket == kInvalidSocket || socket > max_socket) max_socket = socket;
        };
        add_socket(host->listen_socket);
        for (const auto& pending : host->pending_handshakes) {
            add_socket(pending.socket);
        }
        for (size_t i = 0; i < host->peerCount; ++i) {
            const auto& peer = host->peer_storage[i];
            if (peer.state == ENET_PEER_STATE_CONNECTED) add_socket(peer.socket);
        }
        if (max_socket == kInvalidSocket) {
            return 0;
        }
        timeval tv{};
        tv.tv_sec = remaining / 1000;
        tv.tv_usec = (remaining % 1000) * 1000;
        const int ready = select(static_cast<int>(max_socket) + 1, &read_set,
                                 nullptr, nullptr, &tv);
        if (ready < 0) return 0;
        if (ready == 0) {
            // Re-check pending deadlines even when the caller asked for a
            // longer timeout; do not report timeout prematurely if timeout>50.
            service_pending_handshakes(host);
            if (!host->events.empty()) {
                *event = host->events.front();
                host->events.pop_front();
                return 1;
            }
            if (std::chrono::steady_clock::now() >= deadline) return 0;
            continue;
        }
    }
}

void enet_host_flush(ENetHost* host) {
    (void)host;
}

void enet_host_broadcast(ENetHost* host, uint8_t channelID, ENetPacket* packet) {
    if (!host || !packet) {
        if (packet) enet_packet_destroy(packet);
        return;
    }
    for (size_t i = 0; i < host->peerCount; ++i) {
        ENetPeer& peer = host->peer_storage[i];
        if (peer.state != ENET_PEER_STATE_CONNECTED) continue;
        ENetPacket* copy = enet_packet_create(packet->data, packet->dataLength, packet->flags);
        enet_peer_send(&peer, channelID, copy);
    }
    enet_packet_destroy(packet);
}

int enet_peer_send(ENetPeer* peer, uint8_t channelID, ENetPacket* packet) {
    if (!peer || !packet) return -1;
    if (peer->state != ENET_PEER_STATE_CONNECTED) {
        enet_packet_destroy(packet);
        return -1;
    }
    std::string payload;
    payload.reserve(packet->dataLength + 1);
    payload.push_back(static_cast<char>(channelID));
    if (packet->dataLength > 0) {
        payload.append(reinterpret_cast<const char*>(packet->data), packet->dataLength);
    }
    const bool sent = ws_send_frame(peer, 0x2, payload);
    enet_packet_destroy(packet);
    return sent ? 0 : -1;
}

void enet_peer_disconnect(ENetPeer* peer, uint32_t data) {
    (void)data;
    if (!peer) return;
    if (peer->state == ENET_PEER_STATE_CONNECTED) {
        peer->close_sent = true;
        ws_send_frame(peer, 0x8, {});
    }
    mark_disconnected(peer, false);
}

void enet_peer_disconnect_now(ENetPeer* peer, uint32_t data) {
    (void)data;
    if (!peer) return;
    mark_disconnected(peer, false);
}

void enet_peer_timeout(ENetPeer* peer, uint32_t timeoutLimit,
                       uint32_t timeoutMinimum, uint32_t timeoutMaximum) {
    (void)peer;
    (void)timeoutLimit;
    (void)timeoutMinimum;
    (void)timeoutMaximum;
}

int enet_address_set_host(ENetAddress* address, const char* name) {
    if (!address || !name) return -1;
    in_addr parsed{};
    if (inet_pton(AF_INET, name, &parsed) == 1) {
        address->host = parsed.s_addr;
        return 0;
    }
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* result = nullptr;
    if (getaddrinfo(name, nullptr, &hints, &result) != 0 || !result) return -1;
    const auto* found = reinterpret_cast<const sockaddr_in*>(result->ai_addr);
    address->host = found->sin_addr.s_addr;
    freeaddrinfo(result);
    return 0;
}

ENetPacket* enet_packet_create(const void* data, size_t dataLength, uint32_t flags) {
    ENetPacket* packet = new ENetPacket();
    packet->flags = flags;
    packet->dataLength = dataLength;
    if (dataLength > 0) {
        packet->data = new uint8_t[dataLength];
        if (data) {
            std::memcpy(packet->data, data, dataLength);
        } else {
            std::memset(packet->data, 0, dataLength);
        }
    }
    return packet;
}

void enet_packet_destroy(ENetPacket* packet) {
    if (!packet) return;
    delete[] packet->data;
    delete packet;
}

void enet_host_set_expected_path(ENetHost* host, const std::string& path) {
    if (!host) return;
    if (path.empty()) {
        host->expected_ws_path = "/";
        return;
    }
    if (path.size() > 2048 || path[0] != '/' || has_ws_ctl(path) ||
        path.find(' ') != std::string::npos || path.find('#') != std::string::npos) {
        host->expected_ws_path = "\x01invalid"; // rejects every valid request target
        return;
    }
    host->expected_ws_path = path;
}

void enet_ws_set_path(const std::string& path) {
    std::lock_guard<std::mutex> lock(g_path_mutex);
    const bool valid = !path.empty() && path.size() <= 2048 && path[0] == '/' &&
                       !has_ws_ctl(path) && path.find(' ') == std::string::npos &&
                       path.find('#') == std::string::npos;
    g_ws_path = valid ? path : "/";
    g_ws_path_valid = valid;
    g_ws_url_set = false;
    g_ws_url_valid = false;
    g_ws_url_host.clear();
}

void enet_ws_set_bearer_token(const std::string& token) {
    std::lock_guard<std::mutex> lock(g_path_mutex);
    bool valid = token.size() <= 512;
    for (unsigned char c : token) if (c < 0x21 || c > 0x7e) valid = false;
    g_ws_bearer = valid ? token : std::string{};
    g_ws_bearer_valid = valid;
}

void enet_ws_set_url(const std::string& url) {
    std::lock_guard<std::mutex> lock(g_path_mutex);
    g_ws_url_set = true;
    g_ws_url_valid = false;
    g_ws_url_host.clear();
    g_ws_url_port = 0;
    g_ws_url_tls = false;
    g_ws_url_path = "/";
    if (url.empty() || url.size() > 2048) return;
    const std::string text = trim_ascii(url);
    if (text.empty() || has_ws_ctl(text) || text.find(' ') != std::string::npos ||
        text.find('#') != std::string::npos) {
        return;
    }
    const std::string lower = lower_ascii(text);
    size_t offset = 0;
    bool tls = false;
    if (lower.rfind("wss://", 0) == 0) {
        offset = 6;
        tls = true;
    } else if (lower.rfind("ws://", 0) == 0) {
        offset = 5;
        tls = false;
    } else {
        return; // Only ws:// and wss:// are accepted for client connections.
    }
    std::string rest = text.substr(offset);
    const size_t slash = rest.find('/');
    std::string authority = slash == std::string::npos ? rest : rest.substr(0, slash);
    std::string path = slash == std::string::npos ? "/" : rest.substr(slash);
    if (authority.empty() || authority.size() > 255 ||
        authority.find_first_of("@\\?#") != std::string::npos) {
        return;
    }
    if (path.empty() || path[0] != '/' || path.size() > 2048 ||
        has_ws_ctl(path) || path.find(' ') != std::string::npos) {
        return;
    }
    std::string host = authority;
    uint16_t port = tls ? 443 : 80;
    bool ipv6_literal = false;
    if (authority.front() == '[') {
        const size_t close = authority.find(']');
        if (close == std::string::npos || close <= 1) return;
        host = authority.substr(1, close - 1);
        ipv6_literal = true;
        for (unsigned char c : host) {
            if (!(std::isxdigit(c) || c == ':' || c == '.')) return;
        }
        const std::string tail = authority.substr(close + 1);
        if (!tail.empty()) {
            if (tail[0] != ':' || tail.size() < 2 || tail.size() > 6) return;
            for (size_t i = 1; i < tail.size(); ++i) {
                if (!std::isdigit(static_cast<unsigned char>(tail[i]))) return;
            }
            const long value = std::stol(tail.substr(1));
            if (value <= 0 || value > 65535) return;
            port = static_cast<uint16_t>(value);
        }
    } else {
        const size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            if (authority.find(':') != colon) return;
            host = authority.substr(0, colon);
            const std::string port_text = authority.substr(colon + 1);
            if (port_text.empty() || port_text.size() > 5) return;
            long value = 0;
            for (char c : port_text) {
                if (c < '0' || c > '9') return;
                value = value * 10 + (c - '0');
                if (value > 65535) return;
            }
            if (value <= 0) return;
            port = static_cast<uint16_t>(value);
        }
        if (host.empty() || host.size() > 255) return;
        for (unsigned char c : host) {
            if (!(std::isalnum(c) || c == '.' || c == '-')) return;
        }
        if (host.front() == '.' || host.front() == '-') return;
    }
    if (host.empty()) return;
    (void)ipv6_literal;
    g_ws_url_tls = tls;
    g_ws_url_host = host;
    g_ws_url_port = port;
    g_ws_url_path = path.empty() ? "/" : path;
    g_ws_path = g_ws_url_path;
    g_ws_url_valid = true;
}
