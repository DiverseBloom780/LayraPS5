// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace Layra::HLE {

/// Full SHA-1 digest, used only to derive compatibility NIDs.
inline std::array<uint8_t, 20> Sha1Digest(std::string_view data) {
    const auto rotl = [](uint32_t value, unsigned bits) {
        return (value << bits) | (value >> (32u - bits));
    };
    uint32_t hash[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
    std::string message(data);
    const uint64_t bitLength = static_cast<uint64_t>(message.size()) * 8u;
    message.push_back(static_cast<char>(0x80));
    while ((message.size() % 64u) != 56u) message.push_back('\0');
    for (int shift = 56; shift >= 0; shift -= 8) {
        message.push_back(static_cast<char>((bitLength >> shift) & 0xFFu));
    }
    for (size_t offset = 0; offset < message.size(); offset += 64) {
        uint32_t words[80]{};
        for (size_t index = 0; index < 16; ++index) {
            const auto* bytes = reinterpret_cast<const uint8_t*>(
                message.data() + offset + index * 4);
            words[index] = (static_cast<uint32_t>(bytes[0]) << 24) |
                (static_cast<uint32_t>(bytes[1]) << 16) |
                (static_cast<uint32_t>(bytes[2]) << 8) |
                static_cast<uint32_t>(bytes[3]);
        }
        for (size_t index = 16; index < 80; ++index) {
            words[index] = rotl(words[index - 3] ^ words[index - 8] ^
                                words[index - 14] ^ words[index - 16], 1);
        }
        uint32_t a = hash[0], b = hash[1], c = hash[2], d = hash[3], e = hash[4];
        for (size_t index = 0; index < 80; ++index) {
            uint32_t f = 0, k = 0;
            if (index < 20) {
                f = (b & c) | (~b & d);
                k = 0x5A827999u;
            } else if (index < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1u;
            } else if (index < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDCu;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6u;
            }
            const uint32_t temp = rotl(a, 5) + f + e + k + words[index];
            e = d;
            d = c;
            c = rotl(b, 30);
            b = a;
            a = temp;
        }
        hash[0] += a;
        hash[1] += b;
        hash[2] += c;
        hash[3] += d;
        hash[4] += e;
    }
    std::array<uint8_t, 20> digest{};
    for (size_t index = 0; index < 5; ++index) {
        digest[index * 4 + 0] = static_cast<uint8_t>(hash[index] >> 24);
        digest[index * 4 + 1] = static_cast<uint8_t>(hash[index] >> 16);
        digest[index * 4 + 2] = static_cast<uint8_t>(hash[index] >> 8);
        digest[index * 4 + 3] = static_cast<uint8_t>(hash[index]);
    }
    return digest;
}

/// Sony PS NID encoding: the first eight SHA-1 bytes (name + salt) are read
/// as a little-endian 64-bit value, emitted big-endian, Base64-encoded without
/// '=' padding, and '/' is replaced by '-'.
inline std::string ComputePsNid(std::string_view name) {
    static constexpr uint8_t kSalt[16] = {
        0x51, 0x8D, 0x64, 0xA6, 0x35, 0xDE, 0xD8, 0xC1,
        0xE6, 0xB0, 0x39, 0xB1, 0xC3, 0xE5, 0x52, 0x30,
    };
    std::string input(name);
    input.append(reinterpret_cast<const char*>(kSalt), sizeof(kSalt));
    const auto digest = Sha1Digest(input);
    uint64_t value = 0;
    for (int index = 7; index >= 0; --index) {
        value = (value << 8) | digest[static_cast<size_t>(index)];
    }
    uint8_t bigEndian[8]{};
    for (int index = 0; index < 8; ++index) {
        bigEndian[index] = static_cast<uint8_t>(value >> (56 - index * 8));
    }
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string encoded;
    for (size_t index = 0; index < 8; index += 3) {
        const size_t remaining = 8 - index;
        uint32_t chunk = static_cast<uint32_t>(bigEndian[index]) << 16;
        if (remaining > 1) chunk |= static_cast<uint32_t>(bigEndian[index + 1]) << 8;
        if (remaining > 2) chunk |= static_cast<uint32_t>(bigEndian[index + 2]);
        encoded.push_back(kAlphabet[(chunk >> 18) & 0x3Fu]);
        encoded.push_back(kAlphabet[(chunk >> 12) & 0x3Fu]);
        if (remaining > 1) encoded.push_back(kAlphabet[(chunk >> 6) & 0x3Fu]);
        if (remaining > 2) encoded.push_back(kAlphabet[chunk & 0x3Fu]);
    }
    for (char& character : encoded) {
        if (character == '/') character = '-';
    }
    return encoded;
}

} // namespace Layra::HLE
