#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace crumblt::sup {

struct HttpRequest {
    std::string method;
    std::string target;
    std::string path;
    std::string query;
    std::string version;
    std::string remote_ip;
    std::map<std::string, std::string> headers; // lower-case names
    std::map<std::string, std::string> query_params;
    std::string body;

    std::string header(const std::string& name) const;
    std::string query_param(const std::string& name) const;
};

struct HttpResponse {
    int status{200};
    std::string content_type{"application/json"};
    std::map<std::string, std::string> headers;
    std::string body;

    static HttpResponse json(int status, const std::string& body);
    static HttpResponse text(int status, const std::string& body, const std::string& content_type);
};

class HttpServer {
public:
    using Handler = std::function<HttpResponse(const HttpRequest&)>;
    // Raw TCP tunnel handoff (used for /room/<id> WebSocket upgrades). The
    // handler receives the client socket (as uintptr_t) and the already-read
    // request bytes. Returning true transfers socket ownership to the handler;
    // returning false sends error_response and closes the socket.
    using TunnelHandler = std::function<bool(const HttpRequest&, uintptr_t, const std::string&,
                                             HttpResponse&)>;

    HttpServer(size_t max_upload_bytes, size_t max_body_bytes);
    ~HttpServer();

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    bool start(const std::string& bind_host, uint16_t port, std::string& error);
    void stop();
    // Allows browser requests from this exact origin (e.g. the crumblt.com
    // website admin page) in addition to same-origin requests. Preflight
    // OPTIONS responses are answered automatically; authorization stays
    // bearer-token based (no cookies), so no credentials header is sent.
    void add_cors_origin(const std::string& origin);
    void poll(int timeout_ms, const Handler& handler);
    void set_tunnel_handler(TunnelHandler handler) { tunnel_handler_ = std::move(handler); }
    uint16_t bound_port() const { return bound_port_; }

private:
    struct Connection;

    size_t max_upload_bytes_{100u * 1024u * 1024u};
    size_t max_body_bytes_{1u * 1024u * 1024u};
    uintptr_t listen_socket_{static_cast<uintptr_t>(~0)};
    uint16_t bound_port_{0};
    std::vector<std::string> cors_origins_;
    TunnelHandler tunnel_handler_;
    std::vector<std::unique_ptr<Connection>> connections_;
};

} // namespace crumblt::sup
