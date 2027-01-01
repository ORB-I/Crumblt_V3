#pragma once
#include <string>
namespace crumblt::crypto {
std::string sha256_hex(const std::string& input);
std::string hmac_sha256_hex(const std::string& key, const std::string& message);
bool constant_time_equal(const std::string& a, const std::string& b);
bool secure_random_bytes(void* buffer, size_t size);
std::string generate_opaque_token();
} // namespace crumblt::crypto