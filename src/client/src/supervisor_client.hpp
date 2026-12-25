#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include "join_menu.hpp"
namespace crumblt::supervisor_client {
bool token_is_valid(const std::string& token);

struct BearerLogin {
    bool ok{false};
    int status{0};
    std::string user_id;
    std::string tier; // user | tester | owner ("" if server omitted it)
    std::vector<std::string> scopes;
    std::string error;
};

// Validates a bearer token against GET /api/v1/auth/me.
bool validate_bearer_token(const std::string& supervisor_url, const std::string& token, BearerLogin& out);
// POST /rooms/<id>/<action> (stop|delete|spawn) with the bearer token.
bool supervisor_room_action(const std::string& supervisor_url, const std::string& room_id,
                            const std::string& action, const std::string& bearer_token, std::string& error);
bool room_id_is_valid(const std::string& id);
} // namespace crumblt::supervisor_client
