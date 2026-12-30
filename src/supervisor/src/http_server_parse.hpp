#pragma once
#include <cstddef>
#include <string>
#include <map>
#include <vector>
#include "http_server.hpp"
namespace crumblt::sup_parse {
std::map<std::string, std::string> parse_query(const std::string& query);
bool parse_authority_host(std::string authority, std::string& host_out);
bool validate_origin(const std::string& origin, const std::string& host_header);
// Normalizes a configured origin ("https://Crumblt.com/" -> "https://crumblt.com").
// Returns empty when the value is not a bare http(s) origin.
std::string normalize_origin(const std::string& origin);
// True when "origin" is a syntactically valid origin exactly matching one of
// the configured allowlist entries (scheme + host[:port], case-insensitive).
bool origin_in_allowlist(const std::string& origin, const std::vector<std::string>& allowed_origins);
bool parse_decimal_size(const std::string& text, size_t& value);
// cors_origins (optional): extra cross-origin origins accepted in addition to
// same-origin requests. Only exact allowlist matches pass; all other
// cross-origin requests are still rejected with 403.
int parse_request_headers(const std::string& header_block, crumblt::sup::HttpRequest& request, size_t& content_length, bool& has_content_length, bool& chunked, bool& wants_continue, std::string& error, const std::vector<std::string>* cors_origins = nullptr);
bool valid_header_name(const std::string& name);
} // namespace crumblt::sup_parse
