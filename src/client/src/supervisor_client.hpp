#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include "join_menu.hpp"
namespace crumblt::supervisor_client {
bool token_is_valid(const std::string& token);
bool room_id_is_valid(const std::string& id);
} // namespace crumblt::supervisor_client
