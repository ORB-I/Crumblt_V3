#pragma once

// Minimal TLS client used for https:// supervisor API calls and wss:// room
// connections. On Windows this uses SChannel with system certificate
// validation; on other platforms it is unavailable and connect() returns an
// explanatory error instead of silently downgrading to plaintext.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace crumblt::tls {

class Client {
public:
    Client();
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    // Resolves host (or connects to pinned_ip when non-empty, still validating
    // the certificate chain and hostname against host), opens a TCP connection,
    // and performs a blocking TLS handshake. Leaves the socket in blocking mode
    // with timeout_ms send/recv timeouts.
    bool connect(const std::string& host, uint16_t port, int timeout_ms, std::string& error,
                 const std::string& pinned_ip = {});

    // Sends all bytes. Works with both blocking and nonblocking sockets; when
    // nonblocking it waits for writability using select() up to timeout_ms.
    bool send_all(const void* data, size_t size, int timeout_ms, std::string& error);

    // Nonblocking receive. Returns >0 plaintext bytes, 0 on clean EOF,
    // -1 if no data is currently available (error untouched), or -2 on error.
    int recv_nonblocking(void* out, size_t out_size, std::string& error);

    // Blocking receive used by the HTTP client. Returns >0 plaintext bytes,
    // 0 on EOF, or -1 on error/timeout.
    int recv_blocking(void* out, size_t out_size, std::string& error);

    bool set_recv_timeout(int timeout_ms);
    bool set_nonblocking(bool enabled);
    void close();

    bool valid() const;
    bool eof() const;
    uintptr_t native_socket() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace crumblt::tls
