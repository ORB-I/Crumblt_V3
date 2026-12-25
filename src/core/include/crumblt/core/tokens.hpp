#pragma once
#include <cstdint>
#include <string>
#include <vector>
namespace crumblt::auth {
inline constexpr const char* kScopeRead = "room:read";
inline constexpr const char* kScopeJoin = "room:join";
inline constexpr const char* kScopeUpload = "room:upload";
inline constexpr const char* kScopeAdmin = "room:admin";
struct TokenRecord {
    std::string token_hash;
    std::string user_id;
    std::vector<std::string> scopes;
    int64_t issued_at{0};
    int64_t expires_at{0};
    int64_t revoked_at{0};
};
struct TokenStore {
    std::vector<TokenRecord> records;
};
std::string issue_token(TokenStore& store, const std::string& user_id,
                        const std::vector<std::string>& scopes, int64_t ttl_seconds, int64_t now);
bool authorize(const TokenStore& store, const std::string& presented_token,
               const std::string& required_scope, int64_t now, TokenRecord* matched = nullptr);
bool revoke_token(TokenStore& store, const std::string& presented_token, int64_t now);
bool has_scope(const TokenRecord& rec, const std::string& scope);
std::string tokens_to_json(const TokenStore& store);
bool tokens_from_json(const std::string& text, TokenStore& store);
std::string bearer_from_header(const std::string& authorization_header);
} // namespace crumblt::auth