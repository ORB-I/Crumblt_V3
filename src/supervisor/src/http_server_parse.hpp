#pragma once
#include <cstddef>
#include <string>
#include <map>
#include "http_server.hpp"
namespace crumblt::sup_parse {
std::map<std::string, std::string> parse_query(const std::string& query);
bool parse_authority_host(std::string authority, std::string& host_out);
bool validate_origin(const std::string& origin, const std::string& host_header);
bool parse_decimal_size(const std::string& text, size_t& value);
int parse_request_headers(const std::string& header_block, crumblt::sup::HttpRequest& request, size_t& content_length, bool& has_content_length, bool& chunked, bool& wants_continue, std::string& error);
bool valid_header_name(const std::string& name);
} // namespace crumblt::sup_parse
