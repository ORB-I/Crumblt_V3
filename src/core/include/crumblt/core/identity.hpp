#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace crumblt::identity {

// Stable FNV-1a 64-bit hash used for deterministic per-room player identity.
uint64_t stable_hash(std::string_view text);

std::string hex_u64(uint64_t value);
std::string hex_u32(uint32_t value);

// Deterministic identity derived only from the room ID and the client token.
// The server computes this; the raw client-supplied entity ID is never used.
std::string player_user_id(const std::string& room_id, const std::string& token);
uint32_t player_slot(const std::string& room_id, const std::string& token);

// A one-way tag safe to write to logs instead of the raw token.
std::string token_tag(const std::string& token);

// Generates a 128-bit random token rendered as 32 lowercase hex characters.
std::string generate_token();

} // namespace crumblt::identity
