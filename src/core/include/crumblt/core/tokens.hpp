#pragma once
#include <cstdint>
#include <string>
#include <vector>
namespace crumblt::auth {
inline constexpr const char* kScopeRead = "room:read";
inline constexpr const char* kScopeJoin = "room:join";
inline constexpr const char* kScopeUpload = "room:upload";
inline constexpr const char* kScopeAdmin = "room:admin";
inline constexpr const char* kScopeInspect = "room:inspect";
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
// Hard cap on persisted token records. Expired/revoked records are pruned
// first; if still full, the oldest record by issue time is evicted. This
// keeps unauthenticated device minting from growing memory/disk without
// bound while still allowing the active token population to exceed the cap
// only by the number of live sessions being served.
inline constexpr size_t kMaxTokenRecords = 4096;
std::string issue_token(TokenStore& store, const std::string& user_id,
                        const std::vector<std::string>& scopes, int64_t ttl_seconds, int64_t now);
bool authorize(const TokenStore& store, const std::string& presented_token,
               const std::string& required_scope, int64_t now, TokenRecord* matched = nullptr);
bool revoke_token(TokenStore& store, const std::string& presented_token, int64_t now);
// Revokes every live token for a user (used when an account login is
// refused for ban/suspend, so previously minted 7-day tokens stop
// working too). Returns the number revoked.
int revoke_tokens_for_user(TokenStore& store, const std::string& user_id, int64_t now);
bool has_scope(const TokenRecord& rec, const std::string& scope);
std::string tokens_to_json(const TokenStore& store);
bool tokens_from_json(const std::string& text, TokenStore& store);
std::string bearer_from_header(const std::string& authorization_header);

// Bearer-token tiers. A tier is derived from scopes, never stored separately:
//   owner  - room:admin (all permissions, any room)
//   tester - room:inspect (join + upload + see any room's internal state and
//            stop any room server; never delete)
//   user   - read/join/upload (join + upload; may take down only own rooms)
enum class Tier { User, Tester, Owner };
Tier tier_of(const TokenRecord& rec);
const char* tier_name(Tier tier);
// Scopes issued for a tier name ("user"/"normal", "tester", "owner"; anything
// else falls back to "user").
std::vector<std::string> scopes_for_tier(const std::string& tier);
// True when the token may see a room's full internal state: owners and
// testers for any room, normal users only for rooms they uploaded.
bool can_inspect_room(const TokenRecord& rec, const std::string& uploaded_by);
// True when the token may stop a room server: owners and testers for any
// room, everyone else only for rooms whose uploaded_by matches the token's
// user_id. Stopping does not delete the room directory.
bool can_stop_room(const TokenRecord& rec, const std::string& uploaded_by);
// True when the token may delete a room: owners for any room, everyone
// else (including testers) only for rooms whose uploaded_by matches the
// token's user_id.
bool can_take_down_room(const TokenRecord& rec, const std::string& uploaded_by);
// True when the token may start (spawn) a room: any authenticated token with
// room:join (user/tester/owner incl. tokenless guests) -- starting is how a
// user joins an inactive world, so it is not ownership-gated. Stop is gated
// by can_stop_room; delete stays owner/uploader-only via can_take_down_room.
bool can_spawn_room(const TokenRecord& rec);
} // namespace crumblt::auth