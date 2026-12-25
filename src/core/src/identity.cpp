#include "crumblt/core/identity.hpp"

#include <array>
#include <fstream>
#include <iomanip>
#include <sstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#endif

namespace crumblt::identity {

uint64_t stable_hash(std::string_view text) {
    uint64_t hash = 1469598103934665603ULL; // FNV offset basis
    for (unsigned char c : text) {
        hash ^= static_cast<uint64_t>(c);
        hash *= 1099511628211ULL; // FNV prime
    }
    return hash;
}

std::string hex_u64(uint64_t value) {
    std::ostringstream ss;
    ss << std::hex << std::setfill('0') << std::setw(16) << value;
    return ss.str();
}

std::string hex_u32(uint32_t value) {
    std::ostringstream ss;
    ss << std::hex << std::setfill('0') << std::setw(8) << value;
    return ss.str();
}

std::string player_user_id(const std::string& room_id, const std::string& token) {
    return "usr_" + hex_u64(stable_hash(room_id + "\x1f" + token));
}

uint32_t player_slot(const std::string& room_id, const std::string& token) {
    // Player avatars live in [100, 499]; UGC entities are allocated from 500+.
    const uint64_t hash = stable_hash("slot\x1f" + room_id + "\x1f" + token);
    return 100u + static_cast<uint32_t>(hash % 400u);
}

std::string token_tag(const std::string& token) {
    return hex_u64(stable_hash("token\x1f" + token));
}

namespace {

bool secure_random_bytes(void* buffer, size_t size) {
    if (!buffer || size == 0) return true;
#ifdef _WIN32
    return BCryptGenRandom(nullptr, static_cast<PUCHAR>(buffer), static_cast<ULONG>(size),
                           BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#else
    std::ifstream urandom("/dev/urandom", std::ios::binary);
    if (!urandom) return false;
    return static_cast<bool>(urandom.read(static_cast<char*>(buffer),
                                          static_cast<std::streamsize>(size)));
#endif
}

} // namespace

std::string generate_token() {
    std::array<unsigned char, 16> bytes{};
    if (!secure_random_bytes(bytes.data(), bytes.size())) {
        return {};
    }
    std::ostringstream ss;
    ss << std::hex << std::setfill('0');
    for (unsigned char byte : bytes) {
        ss << std::setw(2) << static_cast<unsigned>(byte);
    }
    return ss.str();
}

} // namespace crumblt::identity
