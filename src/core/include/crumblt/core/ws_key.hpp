#pragma once
#include <cstdint>
#include <string>
namespace crumblt::ws_key {
std::string make_ws_key();
std::string ws_accept_key(const std::string& client_key);
} // namespace crumblt::ws_key
