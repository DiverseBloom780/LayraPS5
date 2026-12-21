// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

namespace Layra::Core::Loader {

/// Flag used to detect blocked SELF segments.
constexpr uint64_t kSelfSegmentFlag = 0x800;

#pragma pack(push, 1)

/// SELF container header — wraps the actual ELF payload in a signed container.
/// PS5 eboots are typically fake-signed (fSELF) for homebrew/emulation.
/// Ported from SharpEmu.Core.Loader.SelfLoader.SelfHeader.
struct SelfHeader {
    uint8_t  ident[12];
    uint16_t size1;
    uint16_t size2;
    uint64_t fileSize;
    uint16_t segmentCount;
    uint16_t unknown;
    uint32_t padding;

    /// Validate the magic/version signature bytes.
    [[nodiscard]] bool HasKnownLayout() const {
        const bool isPs4Self = ident[0] == 0x4F && ident[1] == 0x15 && ident[2] == 0x3D && ident[3] == 0x1D;
        const bool isPs5Self = ident[0] == 0x54 && ident[1] == 0x14 && ident[2] == 0xF5 && ident[3] == 0xEE;
        return (isPs4Self || isPs5Self) &&
               ident[4]  == 0x00 &&
               ident[5]  == 0x01 &&
               ident[6]  == 0x01 &&
               ident[7]  == 0x12 &&
               ident[8]  == 0x01 &&
               ident[9]  == 0x01 &&
               ident[10] == 0x00 &&
               ident[11] == 0x00;
    }
};

/// SELF segment entry — describes a segment within the SELF container.
/// Ported from SharpEmu.Core.Loader.SelfLoader.SelfSegment.
struct SelfSegment {
    uint64_t type;
    uint64_t offset;
    uint64_t compressedSize;
    uint64_t decompressedSize;

    [[nodiscard]] bool IsBlocked() const {
        return (type & kSelfSegmentFlag) != 0;
    }

    [[nodiscard]] uint64_t ProgramHeaderId() const {
        return (type >> 20) & 0xFFF;
    }

    [[nodiscard]] bool IsEncrypted() const {
        return (type & 0x2) != 0;
    }

    [[nodiscard]] bool IsCompressed() const {
        return (type & 0x8) != 0;
    }
};

#pragma pack(pop)

static_assert(sizeof(SelfHeader) == 32, "SelfHeader must be 32 bytes");
static_assert(sizeof(SelfSegment) == 32, "SelfSegment must be 32 bytes");

/// SELF magic constants used by PS4 and PS5 fake-signed SELF containers.
constexpr uint32_t kSelfMagic = 0x4F153D1D;
constexpr uint32_t kPs5SelfMagic = 0x5414F5EE;

} // namespace Layra::Core::Loader
