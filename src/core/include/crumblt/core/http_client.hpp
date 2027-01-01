#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <string>

namespace crumblt::http {

struct Response {
    int status{0};
    std::string reason;
    std::map<std::string, std::string> headers;
    std::string body;
    std::string error;

    bool ok() const { return error.empty() && status >= 200 && status < 300; }

    // Returns the server-provided "error" JSON field when present, otherwise
    // a compact status/body summary.
    std::string error_message() const;

    std::string header(const std::string& name) const;
};

struct Options {
    int timeout_ms{10000};
    size_t max_response_bytes{16u * 1024u * 1024u};
    // Optional validated numeric IP address to connect to instead of resolving
    // the host again. TLS still validates the certificate against the URL host.
    std::string pinned_address;
};

// Performs a blocking HTTP/1.1 request against an http:// or https:// URL
// (https uses SChannel with system certificate + hostname validation).
Response request(const std::string& method,
                 const std::string& url,
                 const std::string& body = {},
                 const std::map<std::string, std::string>& headers = {},
                 const Options& options = {});

// Uploads a local file as the request body, streaming it in chunks so the UI
// can display progress. The file size is declared via Content-Length.
Response upload_file(const std::string& url,
                     const std::filesystem::path& file,
                     const std::map<std::string, std::string>& headers = {},
                     const std::function<void(uint64_t, uint64_t)>& progress = {},
                     const Options& options = {});

std::string url_encode_component(const std::string& value);
std::string url_decode_component(const std::string& value);
std::string join_url(const std::string& base, const std::string& path);

// Splits an http://host:port/path base into host and port. When tls_out is
// non-null it receives whether the URL uses https:// / wss://.
bool parse_base_url(const std::string& base, std::string& host, uint16_t& port,
                    std::string& error, bool* tls_out = nullptr);

// Shared scheme rule (single source of truth for the client):
//   http://  (or a bare host:port) -> HTTP API + ws:// join URLs
//   https://                       -> HTTPS API + wss:// join URLs
//   ws:// is treated as http://, wss:// as https:// for supervisor input.
// An https:// or wss:// supervisor never yields plaintext http:// or ws://;
// TLS schemes are never silently downgraded.
struct SupervisorEndpoint {
    bool tls{false};
    std::string host;
    uint16_t port{0};
    std::string base_url;   // normalized http:// or https:// base
    std::string ws_scheme;  // "ws" or "wss"
};

// True for 127.0.0.0/8, ::1 and localhost (case-insensitive).
bool host_is_loopback(const std::string& host);

// True when the host is (or looks like) a non-public address: loopback,
// private, link-local, CGNAT, multicast/reserved, documentation/benchmark
// ranges, IPv6 unique-local/link-local/IPv4-mapped, numeric shorthand or
// localhost names. Used to prevent plugin HTTP SSRF.
bool host_is_non_public(const std::string& host);

// Validates an HTTPS-only, public-internet URL for plugin network access:
// https:// scheme, no userinfo/control characters, syntactically valid host
// and port, and a host that is not a non-public literal or localhost name.
bool validate_public_https_url(const std::string& url, std::string& error);

// Resolves host and fails closed unless every returned address is public.
// Returns one validated numeric address suitable for Options::pinned_address.
bool resolve_public_address(const std::string& host, uint16_t port,
                            std::string& address, std::string& error);

// Plaintext http/ws is refused for non-loopback hosts unless
// allow_plaintext_remote is true (CRUMBLT_ALLOW_PLAINTEXT_REMOTE).
struct SecureUrlPolicy {
    bool allow_plaintext_remote{false};
};

bool validate_secure_url(const std::string& url_or_host, bool tls,
                         const SecureUrlPolicy& policy, std::string& error);

bool resolve_supervisor_endpoint(const std::string& raw,
                                 SupervisorEndpoint& out,
                                 std::string& error,
                                 const SecureUrlPolicy& policy = {});

// Builds the actual WebSocket join URL through the supervisor, e.g.
// https://host -> wss://host/room/<id>, http://host:8080 -> ws://host:8080/room/<id>.
bool derive_ws_url(const std::string& supervisor_raw,
                   const std::string& path,
                   std::string& ws_url_out,
                   std::string& error,
                   const SecureUrlPolicy& policy = {});

} // namespace crumblt::http
