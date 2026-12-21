// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

namespace Layra::Core::Loader {

#pragma pack(push, 1)

/// ELF64 header — byte-identical layout to the PS5 eboot.bin / .elf format.
/// Ported from SharpEmu.Core.Loader.ElfHeader.
struct ElfHeader {
    uint8_t  ident[16];
    uint16_t type;
    uint16_t machine;
    uint32_t version;
    uint64_t entryPoint;
    uint64_t programHeaderOffset;
    uint64_t sectionHeaderOffset;
    uint32_t flags;
    uint16_t headerSize;
    uint16_t programHeaderEntrySize;
    uint16_t programHeaderCount;
    uint16_t sectionHeaderEntrySize;
    uint16_t sectionHeaderCount;
    uint16_t sectionHeaderStringIndex;

    [[nodiscard]] bool HasElfMagic() const {
        return ident[0] == 0x7F &&
               ident[1] == 'E'  &&
               ident[2] == 'L'  &&
               ident[3] == 'F';
    }

    [[nodiscard]] bool Is64Bit() const { return ident[4] == 2; }

    [[nodiscard]] bool IsLittleEndian() const { return ident[5] == 1; }

    /// EI_OSABI — 0x09 = FreeBSD (PS4), values vary for PS5.
    [[nodiscard]] uint8_t Abi() const { return ident[7]; }

    /// ABI version: 2 = Gen5 (PS5), other = Gen4 (PS4).
    [[nodiscard]] uint8_t AbiVersion() const { return ident[8]; }
};

#pragma pack(pop)

static_assert(sizeof(ElfHeader) == 64, "ElfHeader must be 64 bytes");

} // namespace Layra::Core::Loader
