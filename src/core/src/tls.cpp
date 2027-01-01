#include "crumblt/core/tls.hpp"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstring>
#include <sstream>
#include <vector>

namespace {
constexpr size_t kMaxHandshakeBytes = 64u * 1024u;
constexpr size_t kMaxCipherPendingBytes = 256u * 1024u;
constexpr size_t kMaxPlainPendingBytes = 1024u * 1024u;
constexpr int kMaxTlsTimeoutMs = 120000;

bool valid_tls_host(const std::string& host) {
    if (host.empty() || host.size() > 255) return false;
    for (unsigned char c : host) {
        if (c <= 0x20 || c >= 0x7f) return false;
        switch (c) {
            case '/': case '\\': case '@': case '#': case '?':
            case ' ': case '\t': case '\r': case '\n':
                return false;
            default: break;
        }
    }
    return true;
}
} // namespace

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef SECURITY_WIN32
#define SECURITY_WIN32
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <sspi.h>
#include <schannel.h>
#include <security.h>
using tls_socket_t = SOCKET;
static constexpr tls_socket_t kInvalidTlsSocket = INVALID_SOCKET;
#else
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
using tls_socket_t = int;
static constexpr tls_socket_t kInvalidTlsSocket = -1;
#endif

namespace crumblt::tls {

namespace {

#ifdef _WIN32

bool wait_writable(tls_socket_t socket, int timeout_ms) {
    fd_set write_set;
    FD_ZERO(&write_set);
    FD_SET(socket, &write_set);
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    return select(0, nullptr, &write_set, nullptr, &tv) > 0;
}

bool would_block() {
    const int error = WSAGetLastError();
    return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS;
}

void close_socket(tls_socket_t socket) {
    if (socket != kInvalidTlsSocket) closesocket(socket);
}

bool set_socket_blocking(tls_socket_t socket, bool blocking) {
    u_long mode = blocking ? 0 : 1;
    return ioctlsocket(socket, FIONBIO, &mode) == 0;
}

void apply_timeout(tls_socket_t socket, int timeout_ms) {
    DWORD timeout = static_cast<DWORD>(std::max(1, timeout_ms));
    setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO,
               reinterpret_cast<const char*>(&timeout), sizeof(timeout));
}

bool raw_send_all(tls_socket_t socket, const void* data, size_t size,
                  int timeout_ms, std::string& error) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(std::max(1, timeout_ms));
    const char* bytes = static_cast<const char*>(data);
    size_t sent = 0;
    while (sent < size) {
        const int chunk = static_cast<int>(std::min<size_t>(size - sent, 64 * 1024));
        const int n = send(socket, bytes + sent, chunk, 0);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && would_block() &&
            std::chrono::steady_clock::now() < deadline &&
            wait_writable(socket, 50)) {
            continue;
        }
        error = "TLS socket send failed";
        return false;
    }
    return true;
}

std::string sec_error_text(const char* where, SECURITY_STATUS status) {
    std::ostringstream ss;
    ss << where << " failed (";
    switch (status) {
        case SEC_E_UNTRUSTED_ROOT:
            ss << "certificate chain is not trusted";
            break;
        case SEC_E_WRONG_PRINCIPAL:
            ss << "certificate does not match hostname";
            break;
        case SEC_E_ILLEGAL_MESSAGE:
            ss << "illegal TLS message";
            break;
        case SEC_E_INCOMPLETE_MESSAGE:
            ss << "incomplete TLS record";
            break;
        default:
            ss << "0x" << std::hex << static_cast<unsigned long>(status);
            break;
    }
    ss << ")";
    return ss.str();
}

bool valid_socket(tls_socket_t socket) {
    return socket != kInvalidTlsSocket;
}

#else

bool wait_writable(int socket, int timeout_ms) {
    fd_set write_set;
    FD_ZERO(&write_set);
    FD_SET(socket, &write_set);
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    return select(socket + 1, nullptr, &write_set, nullptr, &tv) > 0;
}

bool would_block() {
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS;
}

void close_socket(int socket) {
    if (socket >= 0) close(socket);
}

bool set_socket_blocking(int socket, bool blocking) {
    const int flags = fcntl(socket, F_GETFL, 0);
    if (flags < 0) return false;
    return fcntl(socket, F_SETFL, blocking ? (flags & ~O_NONBLOCK) : (flags | O_NONBLOCK)) == 0;
}

void apply_timeout(int socket, int timeout_ms) {
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

bool raw_send_all(int socket, const void* data, size_t size,
                  int timeout_ms, std::string& error) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(std::max(1, timeout_ms));
    const char* bytes = static_cast<const char*>(data);
    size_t sent = 0;
    while (sent < size) {
        const int chunk = static_cast<int>(std::min<size_t>(size - sent, 64 * 1024));
        const ssize_t n = send(socket, bytes + sent, static_cast<size_t>(chunk), 0);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && would_block() &&
            std::chrono::steady_clock::now() < deadline &&
            wait_writable(socket, 50)) {
            continue;
        }
        error = "TLS socket send failed";
        return false;
    }
    return true;
}

bool valid_socket(int socket) {
    return socket >= 0;
}

#endif

} // namespace

struct Client::Impl {
#ifdef _WIN32
    tls_socket_t socket{kInvalidTlsSocket};
    CredHandle credentials{};
    CtxtHandle context{};
    bool have_credentials{false};
    bool have_context{false};
    SecPkgContext_StreamSizes stream_sizes{};
    std::string host;
    std::string cipher_in;
    std::string plain_pending;
    bool closed{false};
    bool eof_flag{false};

    ~Impl() { close(); }

    void close() {
        if (have_context) {
            DeleteSecurityContext(&context);
            have_context = false;
        }
        if (have_credentials) {
            FreeCredentialsHandle(&credentials);
            have_credentials = false;
        }
        if (valid_socket(socket)) {
            closesocket(socket);
            socket = kInvalidTlsSocket;
        }
        cipher_in.clear();
        plain_pending.clear();
    }

    bool raw_recv_more(std::string& target, int timeout_ms, std::string& error) {
        if (target.size() >= kMaxHandshakeBytes) {
            error = "TLS handshake message exceeds size limit";
            return false;
        }
        DWORD timeout = static_cast<DWORD>(std::max(1, timeout_ms));
        setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO,
                   reinterpret_cast<const char*>(&timeout), sizeof(timeout));
        char buffer[16 * 1024];
        const size_t room = kMaxHandshakeBytes - target.size();
        const int n = recv(socket, buffer, static_cast<int>(std::min(sizeof(buffer), room)), 0);
        if (n > 0) {
            target.append(buffer, static_cast<size_t>(n));
            return true;
        }
        if (n == 0) {
            error = "TLS peer closed connection during handshake";
        } else {
            error = "TLS handshake timed out or failed while receiving";
        }
        return false;
    }

    static bool raw_connect_socket(const std::string& host_name, uint16_t port,
                                   int timeout_ms, tls_socket_t& out,
                                   std::string& error,
                                   const std::string& connect_host = {}) {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;
        addrinfo* result = nullptr;
        const std::string port_text = std::to_string(port);
        const std::string& resolve_name = connect_host.empty() ? host_name : connect_host;
        if (getaddrinfo(resolve_name.c_str(), port_text.c_str(), &hints, &result) != 0 || !result) {
            error = "could not resolve host " + host_name;
            return false;
        }
        tls_socket_t connected = kInvalidTlsSocket;
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(std::max(1, timeout_ms));
        for (addrinfo* ai = result; ai != nullptr; ai = ai->ai_next) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) break;
            const int remaining = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - now).count());
            tls_socket_t candidate = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
            if (candidate == kInvalidTlsSocket) continue;
            set_socket_blocking(candidate, false);
            int rc = ::connect(candidate, ai->ai_addr, static_cast<int>(ai->ai_addrlen));
            bool ok = rc == 0;
            if (!ok && would_block()) {
                if (remaining > 0 && wait_writable(candidate, remaining)) {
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
                set_socket_blocking(candidate, true);
                connected = candidate;
                break;
            }
            closesocket(candidate);
        }
        freeaddrinfo(result);
        if (!valid_socket(connected)) {
            error = "could not connect to " + host_name + ":" + port_text;
            return false;
        }
        out = connected;
        return true;
    }

    std::string format_error(const char* where, SECURITY_STATUS status) const {
        return sec_error_text(where, status);
    }

    bool handshake(int timeout_ms, std::string& error) {
        SCHANNEL_CRED schannel_cred{};
        schannel_cred.dwVersion = SCHANNEL_CRED_VERSION;
        schannel_cred.grbitEnabledProtocols = SP_PROT_TLS1_2_CLIENT | SP_PROT_TLS1_3_CLIENT;
        schannel_cred.dwFlags = SCH_CRED_AUTO_CRED_VALIDATION |
                                SCH_CRED_NO_DEFAULT_CREDS |
                                SCH_USE_STRONG_CRYPTO;
        TimeStamp expiry{};
        SECURITY_STATUS status = AcquireCredentialsHandleA(
            nullptr, const_cast<char*>(UNISP_NAME_A), SECPKG_CRED_OUTBOUND,
            nullptr, &schannel_cred, nullptr, nullptr, &credentials, &expiry);
        if (status != SEC_E_OK) {
            error = format_error("AcquireCredentialsHandle", status);
            return false;
        }
        have_credentials = true;

        DWORD flags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT |
                      ISC_REQ_CONFIDENTIALITY | ISC_REQ_EXTENDED_ERROR |
                      ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM;
        std::string input;
        bool first = true;
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(std::max(1, std::min(timeout_ms, kMaxTlsTimeoutMs)));
        auto remaining_timeout = [&]() -> int {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return 0;
            return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - now).count());
        };
        for (int round = 0; round < 32; ++round) {
            const int remaining = remaining_timeout();
            if (remaining <= 0) {
                error = "TLS handshake timed out";
                return false;
            }
            SecBuffer out_buffer{};
            out_buffer.BufferType = SECBUFFER_TOKEN;
            SecBufferDesc out_desc{};
            out_desc.ulVersion = SECBUFFER_VERSION;
            out_desc.cBuffers = 1;
            out_desc.pBuffers = &out_buffer;

            SecBuffer in_buffers[2]{};
            in_buffers[0].BufferType = input.empty() ? SECBUFFER_EMPTY : SECBUFFER_TOKEN;
            in_buffers[0].pvBuffer = input.empty() ? nullptr : input.data();
            in_buffers[0].cbBuffer = static_cast<unsigned long>(input.size());
            in_buffers[1].BufferType = SECBUFFER_EMPTY;
            SecBufferDesc in_desc{};
            in_desc.ulVersion = SECBUFFER_VERSION;
            in_desc.cBuffers = 2;
            in_desc.pBuffers = in_buffers;

            DWORD out_flags = 0;
            status = InitializeSecurityContextA(
                &credentials, first ? nullptr : &context,
                const_cast<char*>(host.c_str()), flags, 0, SECURITY_NATIVE_DREP,
                input.empty() ? nullptr : &in_desc, 0,
                first ? &context : nullptr, &out_desc, &out_flags, &expiry);
            first = false;

            if (out_buffer.pvBuffer && out_buffer.cbBuffer > 0) {
                if (out_buffer.cbBuffer > kMaxHandshakeBytes) {
                    FreeContextBuffer(out_buffer.pvBuffer);
                    error = "TLS handshake output exceeds size limit";
                    return false;
                }
                const bool sent = raw_send_all(socket, out_buffer.pvBuffer,
                                               out_buffer.cbBuffer, remaining, error);
                FreeContextBuffer(out_buffer.pvBuffer);
                if (!sent) return false;
            } else if (out_buffer.pvBuffer) {
                FreeContextBuffer(out_buffer.pvBuffer);
            }

            if (status == SEC_E_OK) {
                have_context = true;
                if (!input.empty() && in_buffers[1].BufferType == SECBUFFER_EXTRA &&
                    in_buffers[1].cbBuffer > 0) {
                    const size_t extra = in_buffers[1].cbBuffer;
                    if (extra > input.size() || extra > kMaxCipherPendingBytes) {
                        error = "invalid TLS handshake extra bytes";
                        return false;
                    }
                    cipher_in.assign(input.data() + input.size() - extra, extra);
                }
                if (QueryContextAttributesA(&context, SECPKG_ATTR_STREAM_SIZES,
                                            &stream_sizes) != SEC_E_OK) {
                    error = "could not query TLS stream sizes";
                    return false;
                }
                if (stream_sizes.cbHeader > 1024 || stream_sizes.cbTrailer > 1024 ||
                    stream_sizes.cbMaximumMessage == 0 ||
                    stream_sizes.cbMaximumMessage > 64u * 1024u) {
                    error = "invalid TLS stream sizes";
                    return false;
                }
                return true;
            }
            if (status == SEC_I_CONTINUE_NEEDED) {
                if (!input.empty() && in_buffers[1].BufferType == SECBUFFER_EXTRA &&
                    in_buffers[1].cbBuffer > 0) {
                    const size_t extra = in_buffers[1].cbBuffer;
                    if (extra > input.size()) {
                        error = "invalid TLS handshake extra bytes";
                        return false;
                    }
                    input = input.substr(input.size() - extra);
                } else {
                    input.clear();
                }
                if (input.empty()) {
                    const int recv_timeout = remaining_timeout();
                    if (recv_timeout <= 0 || !raw_recv_more(input, recv_timeout, error)) {
                        if (error.empty()) error = "TLS handshake timed out";
                        return false;
                    }
                }
                continue;
            }
            if (status == SEC_E_INCOMPLETE_MESSAGE) {
                const int recv_timeout = remaining_timeout();
                if (recv_timeout <= 0 || !raw_recv_more(input, recv_timeout, error)) {
                    if (error.empty()) error = "TLS handshake timed out";
                    return false;
                }
                continue;
            }
            error = format_error("TLS handshake", status);
            return false;
        }
        error = "TLS handshake did not converge";
        return false;
    }

    // Returns true when plain_pending has data; false when more cipher bytes
    // are needed. Sets error/closed on failure.
    bool decrypt_available(std::string& error) {
        if (cipher_in.empty()) return !plain_pending.empty();
        SecBuffer buffers[4]{};
        buffers[0].BufferType = SECBUFFER_DATA;
        buffers[0].pvBuffer = cipher_in.data();
        buffers[0].cbBuffer = static_cast<unsigned long>(cipher_in.size());
        for (int i = 1; i < 4; ++i) buffers[i].BufferType = SECBUFFER_EMPTY;
        SecBufferDesc desc{};
        desc.ulVersion = SECBUFFER_VERSION;
        desc.cBuffers = 4;
        desc.pBuffers = buffers;
        const SECURITY_STATUS status = DecryptMessage(&context, &desc, 0, nullptr);
        if (status == SEC_E_INCOMPLETE_MESSAGE) {
            return false;
        }
        if (status == SEC_I_CONTEXT_EXPIRED) {
            eof_flag = true;
            closed = true;
            cipher_in.clear();
            return !plain_pending.empty();
        }
        if (status == SEC_I_RENEGOTIATE) {
            closed = true;
            error = "TLS renegotiation is not supported";
            return false;
        }
        if (status != SEC_E_OK) {
            closed = true;
            error = format_error("DecryptMessage", status);
            return false;
        }
        const char* data_ptr = nullptr;
        size_t data_len = 0;
        size_t extra_len = 0;
        for (const auto& buffer : buffers) {
            if (buffer.BufferType == SECBUFFER_DATA && buffer.cbBuffer > 0) {
                data_ptr = static_cast<const char*>(buffer.pvBuffer);
                data_len = buffer.cbBuffer;
            } else if (buffer.BufferType == SECBUFFER_EXTRA) {
                extra_len = buffer.cbBuffer;
            }
        }
        if (data_ptr && data_len > 0) {
            if (plain_pending.size() + data_len > kMaxPlainPendingBytes) {
                closed = true;
                error = "TLS plaintext buffer exceeds size limit";
                return false;
            }
            plain_pending.append(data_ptr, data_len);
        }
        if (extra_len > 0 && extra_len <= cipher_in.size()) {
            cipher_in.erase(0, cipher_in.size() - extra_len);
        } else if (extra_len > cipher_in.size()) {
            closed = true;
            error = "TLS record boundary error";
            return false;
        } else {
            cipher_in.clear();
        }
        return !plain_pending.empty();
    }

    int take_plain(void* out, size_t out_size) {
        const size_t take = std::min(out_size, plain_pending.size());
        std::memcpy(out, plain_pending.data(), take);
        plain_pending.erase(0, take);
        return static_cast<int>(take);
    }
#else
    int socket{-1};
    bool closed{false};
    bool eof_flag{false};
    std::string plain_pending;
    void close() { close_socket(socket); socket = -1; }
#endif
};

Client::Client() : impl_(std::make_unique<Impl>()) {}
Client::~Client() = default;

bool Client::connect(const std::string& host, uint16_t port, int timeout_ms, std::string& error,
                     const std::string& pinned_ip) {
#ifdef _WIN32
    if (!valid_tls_host(host) || port == 0) {
        error = "invalid TLS host or port";
        return false;
    }
    if (!pinned_ip.empty()) {
        for (unsigned char c : pinned_ip) {
            if (!(std::isxdigit(c) || c == ':' || c == '.')) {
                error = "invalid pinned address";
                return false;
            }
        }
    }
    timeout_ms = std::max(1, std::min(timeout_ms, kMaxTlsTimeoutMs));
    close();
    impl_->plain_pending.clear();
    impl_->cipher_in.clear();
    impl_->closed = false;
    impl_->eof_flag = false;
    impl_->have_context = false;
    impl_->have_credentials = false;
    impl_->host = host;
    if (!Impl::raw_connect_socket(host, port, timeout_ms, impl_->socket, error, pinned_ip)) {
        return false;
    }
    apply_timeout(impl_->socket, timeout_ms);
    if (!impl_->handshake(timeout_ms, error)) {
        impl_->close();
        return false;
    }
    return true;
#else
    (void)host;
    (void)port;
    (void)timeout_ms;
    (void)pinned_ip;
    error = "TLS/wss requires SChannel support on Windows";
    return false;
#endif
}

bool Client::send_all(const void* data, size_t size, int timeout_ms, std::string& error) {
#ifdef _WIN32
    if (!impl_->have_context || !valid_socket(impl_->socket) || impl_->closed) {
        error = "TLS connection is not open";
        return false;
    }
    const char* bytes = static_cast<const char*>(data);
    size_t offset = 0;
    const size_t max_message = std::min<size_t>(
        std::max<size_t>(1, impl_->stream_sizes.cbMaximumMessage), 64u * 1024u);
    while (offset < size) {
        const size_t chunk = std::min(size - offset, max_message);
        const size_t record_size = impl_->stream_sizes.cbHeader + chunk +
                                   impl_->stream_sizes.cbTrailer;
        std::vector<char> record(record_size);
        std::memcpy(record.data() + impl_->stream_sizes.cbHeader, bytes + offset, chunk);
        SecBuffer buffers[3]{};
        buffers[0].BufferType = SECBUFFER_STREAM_HEADER;
        buffers[0].pvBuffer = record.data();
        buffers[0].cbBuffer = impl_->stream_sizes.cbHeader;
        buffers[1].BufferType = SECBUFFER_DATA;
        buffers[1].pvBuffer = record.data() + impl_->stream_sizes.cbHeader;
        buffers[1].cbBuffer = static_cast<unsigned long>(chunk);
        buffers[2].BufferType = SECBUFFER_STREAM_TRAILER;
        buffers[2].pvBuffer = record.data() + impl_->stream_sizes.cbHeader + chunk;
        buffers[2].cbBuffer = impl_->stream_sizes.cbTrailer;
        SecBufferDesc desc{};
        desc.ulVersion = SECBUFFER_VERSION;
        desc.cBuffers = 3;
        desc.pBuffers = buffers;
        const SECURITY_STATUS status = EncryptMessage(&impl_->context, 0, &desc, 0);
        if (status != SEC_E_OK) {
            error = sec_error_text("EncryptMessage", status);
            return false;
        }
        const size_t total = buffers[0].cbBuffer + buffers[1].cbBuffer + buffers[2].cbBuffer;
        if (!raw_send_all(impl_->socket, record.data(), total, timeout_ms, error)) {
            return false;
        }
        offset += chunk;
    }
    return true;
#else
    (void)data;
    (void)size;
    (void)timeout_ms;
    error = "TLS/wss requires SChannel support on Windows";
    return false;
#endif
}

int Client::recv_nonblocking(void* out, size_t out_size, std::string& error) {
#ifdef _WIN32
    if (!impl_->have_context || !valid_socket(impl_->socket)) {
        error = "TLS connection is not open";
        return -2;
    }
    if (!impl_->plain_pending.empty()) return impl_->take_plain(out, out_size);
    for (;;) {
        if (impl_->eof_flag) return 0;
        if (impl_->closed) {
            error = "TLS connection is closed";
            return -2;
        }
        std::string decrypt_error;
        const bool progressed = impl_->decrypt_available(decrypt_error);
        if (!decrypt_error.empty()) {
            error = decrypt_error;
            return -2;
        }
        if (progressed && !impl_->plain_pending.empty()) {
            return impl_->take_plain(out, out_size);
        }
        if (impl_->eof_flag) return 0;

        char buffer[16 * 1024];
        const int n = recv(impl_->socket, buffer, sizeof(buffer), 0);
        if (n > 0) {
            if (impl_->cipher_in.size() + static_cast<size_t>(n) > kMaxCipherPendingBytes) {
                impl_->closed = true;
                error = "TLS ciphertext buffer exceeds size limit";
                return -2;
            }
            impl_->cipher_in.append(buffer, static_cast<size_t>(n));
            continue;
        }
        if (n == 0) return 0;
        if (would_block()) return -1;
        error = "TLS receive failed";
        return -2;
    }
#else
    (void)out;
    (void)out_size;
    (void)error;
    return -2;
#endif
}

int Client::recv_blocking(void* out, size_t out_size, std::string& error) {
#ifdef _WIN32
    if (!impl_->have_context || !valid_socket(impl_->socket)) {
        error = "TLS connection is not open";
        return -1;
    }
    if (!impl_->plain_pending.empty()) return impl_->take_plain(out, out_size);
    for (;;) {
        if (impl_->eof_flag) return 0;
        if (impl_->closed) {
            error = "TLS connection is closed";
            return -1;
        }
        std::string decrypt_error;
        const bool progressed = impl_->decrypt_available(decrypt_error);
        if (!decrypt_error.empty()) {
            error = decrypt_error;
            return -1;
        }
        if (progressed && !impl_->plain_pending.empty()) {
            return impl_->take_plain(out, out_size);
        }
        if (impl_->eof_flag) return 0;

        char buffer[16 * 1024];
        const int n = recv(impl_->socket, buffer, sizeof(buffer), 0);
        if (n > 0) {
            if (impl_->cipher_in.size() + static_cast<size_t>(n) > kMaxCipherPendingBytes) {
                impl_->closed = true;
                error = "TLS ciphertext buffer exceeds size limit";
                return -1;
            }
            impl_->cipher_in.append(buffer, static_cast<size_t>(n));
            continue;
        }
        if (n == 0) {
            if (!impl_->cipher_in.empty()) {
                error = "TLS connection closed with incomplete record";
                return -1;
            }
            return 0;
        }
        error = "TLS receive timed out or failed";
        return -1;
    }
#else
    (void)out;
    (void)out_size;
    (void)error;
    return -1;
#endif
}

bool Client::set_recv_timeout(int timeout_ms) {
#ifdef _WIN32
    if (!valid_socket(impl_->socket)) return false;
    DWORD timeout = static_cast<DWORD>(std::max(1, timeout_ms));
    return setsockopt(impl_->socket, SOL_SOCKET, SO_RCVTIMEO,
                      reinterpret_cast<const char*>(&timeout), sizeof(timeout)) == 0;
#else
    (void)timeout_ms;
    return false;
#endif
}

bool Client::set_nonblocking(bool enabled) {
#ifdef _WIN32
    if (!valid_socket(impl_->socket)) return false;
    return set_socket_blocking(impl_->socket, !enabled);
#else
    (void)enabled;
    return false;
#endif
}

void Client::close() {
    impl_->close();
}

bool Client::valid() const {
#ifdef _WIN32
    return impl_->have_context && valid_socket(impl_->socket) && !impl_->closed;
#else
    return false;
#endif
}

bool Client::eof() const {
    return impl_->eof_flag;
}

uintptr_t Client::native_socket() const {
#ifdef _WIN32
    return valid_socket(impl_->socket) ? static_cast<uintptr_t>(impl_->socket) : 0;
#else
    return 0;
#endif
}

} // namespace crumblt::tls
