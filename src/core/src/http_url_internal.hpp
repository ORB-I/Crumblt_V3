#pragma once
#include "crumblt/core/http_client.hpp"
#include <cctype>
#include <string>
namespace crumblt::http {
struct ParsedUrl { std::string host; uint16_t port{80}; std::string target{"/"}; bool tls{false}; };
std::string lower_ascii(std::string value);
std::string trim_ascii(const std::string& value);
bool parse_url(const std::string& raw, ParsedUrl& out, std::string& error);
uint16_t default_port_for(const ParsedUrl& url);
std::string format_authority(const std::string& host, uint16_t port, uint16_t default_port);
bool valid_header_name(const std::string& name);
bool valid_header_value(const std::string& value);
bool valid_method_token(const std::string& method);
inline constexpr size_t kMaxHeaderBlockBytes = 64u * 1024u;
inline constexpr size_t kMaxResponseHeaders = 128;
inline constexpr int kMaxHttpTimeoutMs = 120000;
} // namespace crumblt::http
