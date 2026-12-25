#include "crumblt/core/ws_key.hpp"
#include "crumblt/core/sha256.hpp"
#include <array>
#include <vector>
namespace crumblt::ws_key {
namespace {
// --- SHA-1 (RFC 3174), only used for the WebSocket accept key. ---

uint32_t rol(uint32_t value, int bits) {
    return (value << bits) | (value >> (32 - bits));
}

void sha1(const uint8_t* data, size_t length, uint8_t out[20]) {
    uint32_t h0 = 0x67452301;
    uint32_t h1 = 0xEFCDAB89;
    uint32_t h2 = 0x98BADCFE;
    uint32_t h3 = 0x10325476;
    uint32_t h4 = 0xC3D2E1F0;

    std::vector<uint8_t> message(data, data + length);
    const uint64_t bit_length = static_cast<uint64_t>(length) * 8;
    message.push_back(0x80);
    while (message.size() % 64 != 56) message.push_back(0);
    for (int i = 7; i >= 0; --i) {
        message.push_back(static_cast<uint8_t>((bit_length >> (i * 8)) & 0xFF));
    }

    for (size_t offset = 0; offset < message.size(); offset += 64) {
        uint32_t w[80]{};
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(message[offset + i * 4]) << 24) |
                   (static_cast<uint32_t>(message[offset + i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(message[offset + i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(message[offset + i * 4 + 3]);
        }
        for (int i = 16; i < 80; ++i) {
            w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }

        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; ++i) {
            uint32_t f = 0;
            uint32_t k = 0;
            if (i < 20) {
                f = (b & c) | ((~b) & d);
                k = 0x5A827999;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDC;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6;
            }
            const uint32_t temp = rol(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rol(b, 30);
            b = a;
            a = temp;
        }

        h0 += a;
        h1 += b;
        h2 += c;
        h3 += d;
        h4 += e;
    }

    const uint32_t words[5] = {h0, h1, h2, h3, h4};
    for (int i = 0; i < 5; ++i) {
        out[i * 4] = static_cast<uint8_t>((words[i] >> 24) & 0xFF);
        out[i * 4 + 1] = static_cast<uint8_t>((words[i] >> 16) & 0xFF);
        out[i * 4 + 2] = static_cast<uint8_t>((words[i] >> 8) & 0xFF);
        out[i * 4 + 3] = static_cast<uint8_t>(words[i] & 0xFF);
    }
}

std::string base64_encode(const uint8_t* data, size_t length) {
    static const char table[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((length + 2) / 3 * 4);
    size_t i = 0;
    while (i + 2 < length) {
        const uint32_t value = (static_cast<uint32_t>(data[i]) << 16) |
                               (static_cast<uint32_t>(data[i + 1]) << 8) |
                               static_cast<uint32_t>(data[i + 2]);
        out.push_back(table[(value >> 18) & 0x3F]);
        out.push_back(table[(value >> 12) & 0x3F]);
        out.push_back(table[(value >> 6) & 0x3F]);
        out.push_back(table[value & 0x3F]);
        i += 3;
    }
    if (i < length) {
        uint32_t value = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < length) value |= static_cast<uint32_t>(data[i + 1]) << 8;
        out.push_back(table[(value >> 18) & 0x3F]);
        out.push_back(table[(value >> 12) & 0x3F]);
        out.push_back(i + 1 < length ? table[(value >> 6) & 0x3F] : '=');
        out.push_back('=');
    }
    return out;
}


} // namespace
std::string make_ws_key() {
    std::array<uint8_t, 16> nonce{};
    if (!crumblt::crypto::secure_random_bytes(nonce.data(), nonce.size())) return {};
    return base64_encode(nonce.data(), nonce.size());
}

std::string ws_accept_key(const std::string& client_key) {
    const std::string source = client_key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    uint8_t digest[20]{};
    sha1(reinterpret_cast<const uint8_t*>(source.data()), source.size(), digest);
    return base64_encode(digest, sizeof(digest));
}

} // namespace crumblt::ws_key
