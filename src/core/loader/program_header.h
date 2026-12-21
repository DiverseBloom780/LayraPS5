// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

namespace Layra::Core::Loader {

/// Program header type constants — matches PS4/PS5 ELF types.
/// Ported from SharpEmu.Core.Loader.ProgramHeaderType.
enum class ProgramHeaderType : uint32_t {
    Null           = 0,
    Load           = 1,
    Dynamic        = 2,
    Tls            = 7,
    GnuEhFrame     = 0x6474E550,
    SceRela        = 0x60000000,
    SceProcParam   = 0x61000001,
    SceDynLibData  = 0x61000000,
    SceRelro       = 0x61000010,
};

/// Program header protection flags.
/// Ported from SharpEmu.Core.Loader.ProgramHeaderFlags.
enum class ProgramHeaderFlags : uint32_t {
    None    = 0,
    Execute = 0x1,
    Write   = 0x2,
    Read    = 0x4,
};

inline ProgramHeaderFlags operator|(ProgramHeaderFlags a, ProgramHeaderFlags b) {
    return static_cast<ProgramHeaderFlags>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}
inline ProgramHeaderFlags operator&(ProgramHeaderFlags a, ProgramHeaderFlags b) {
    return static_cast<ProgramHeaderFlags>(static_cast<uint32_t>(a) & static_cast<uint32_t>(b));
}

#pragma pack(push, 1)

/// ELF64 program header — maps directly to the on-disk format.
/// Ported from SharpEmu.Core.Loader.ProgramHeader.
struct ProgramHeader {
    uint32_t type;
    uint32_t flags;
    uint64_t offset;
    uint64_t virtualAddress;
    uint64_t physicalAddress;
    uint64_t fileSize;
    uint64_t memorySize;
    uint64_t alignment;

    [[nodiscard]] ProgramHeaderType HeaderType() const {
        return static_cast<ProgramHeaderType>(type);
    }

    [[nodiscard]] ProgramHeaderFlags Flags() const {
        return static_cast<ProgramHeaderFlags>(flags);
    }
};

#pragma pack(pop)

static_assert(sizeof(ProgramHeader) == 56, "ProgramHeader must be 56 bytes");

} // namespace Layra::Core::Loader
