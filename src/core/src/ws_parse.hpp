#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <utility>
namespace crumblt::ws_parse {
bool parse_strict_headers(const std::string& header_block, std::vector<std::pair<std::string, std::string>>& headers, std::string& error);
std::string ws_header_get(const std::vector<std::pair<std::string, std::string>>& headers, const std::string& name);
bool valid_ws_host_header(const std::string& host);
bool valid_ws_key_hdr(const std::string& key);
bool has_ctl_ws(const std::string& value, bool allow_tab = false);
} // namespace crumblt::ws_parse
