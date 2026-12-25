#pragma once
#include <cstdint>
#include <string>
namespace crumblt::ws_url {
struct ParsedUrl { bool valid{false}; bool tls{false}; std::string host; uint16_t port{0}; std::string path{"/"}; };
ParsedUrl parse_ws_url(const std::string& url);
bool has_ctl(const std::string& value);
std::string trim_ascii_copy(const std::string& value);
std::string lower_ascii_copy(std::string value);
} // namespace crumblt::ws_url
