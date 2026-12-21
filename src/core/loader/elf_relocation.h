// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <string>

namespace Layra::Core::Loader {

// Standard ELF64 and SCE dynamic tags
constexpr int64_t DT_NULL_TAG        = 0;
constexpr int64_t DT_NEEDED_TAG      = 1;
constexpr int64_t DT_PLTRELSZ_TAG   = 0x02;
constexpr int64_t DT_PLTGOT_TAG     = 0x03;
constexpr int64_t DT_STRTAB_TAG     = 0x05;
constexpr int64_t DT_SYMTAB_TAG     = 0x06;
constexpr int64_t DT_RELA_TAG       = 0x07;
constexpr int64_t DT_RELASZ_TAG     = 0x08;
constexpr int64_t DT_RELAENT_TAG    = 0x09;
constexpr int64_t DT_STRSZ_TAG      = 0x0A;
constexpr int64_t DT_SYMENT_TAG     = 0x0B;
constexpr int64_t DT_INIT_TAG       = 0x0C;
constexpr int64_t DT_FINI_TAG       = 0x0D;
constexpr int64_t DT_JMPREL_TAG     = 0x17;
constexpr int64_t DT_PLTREL_TAG     = 0x14;
constexpr int64_t DT_INIT_ARRAY_TAG = 0x19;
constexpr int64_t DT_FINI_ARRAY_TAG = 0x1A;
constexpr int64_t DT_INIT_ARRAYSZ_TAG = 0x1B;
constexpr int64_t DT_FINI_ARRAYSZ_TAG = 0x1C;
constexpr int64_t DT_PREINIT_ARRAY_TAG = 0x20;
constexpr int64_t DT_PREINIT_ARRAYSZ_TAG = 0x21;

// Sony PS4/PS5 specific dynamic tags
constexpr int64_t DT_SCE_JMPREL_TAG     = 0x61000029;
constexpr int64_t DT_SCE_PLTRELSZ_TAG   = 0x6100002D;
constexpr int64_t DT_SCE_RELA_TAG       = 0x6100002F;
constexpr int64_t DT_SCE_RELASZ_TAG     = 0x61000031;
constexpr int64_t DT_SCE_STRTAB_TAG     = 0x61000035;
constexpr int64_t DT_SCE_STRSZ_TAG      = 0x61000037;
constexpr int64_t DT_SCE_SYMTAB_TAG     = 0x61000039;
constexpr int64_t DT_SCE_SYMTABSZ_TAG   = 0x6100003F;
constexpr int64_t DT_SCE_NEEDED_MODULE_TAG = 0x6100000F;
constexpr int64_t DT_SCE_NEEDED_MODULE_NEXT_TAG = 0x61000045;

/// SCE packs module metadata (id/version/flags) into the upper 32 bits of a
/// DT_SCE_NEEDED_MODULE* value and the DT_STRTAB name offset into the lower
/// 32 bits. Plain DT_NEEDED values are already bare string offsets.
constexpr bool IsSceNeededModuleTag(int64_t tag) {
    return tag == DT_SCE_NEEDED_MODULE_TAG || tag == DT_SCE_NEEDED_MODULE_NEXT_TAG;
}

constexpr uint32_t SceNeededModuleNameOffset(uint64_t value) {
    return static_cast<uint32_t>(value & 0xFFFFFFFFULL);
}

/// SCE dynamic symbol names append "#<module-id>#<library-id>" version tags
/// to the NID (for example "onNY9Byn-W8#E#F"). Imports and exports are
/// matched by the bare NID, exactly as SharpEmu's ExtractNid does.
inline std::string ExtractSceNid(const std::string& symbolName) {
    const auto separator = symbolName.find('#');
    if (separator == std::string::npos || separator == 0) return symbolName;
    return symbolName.substr(0, separator);
}

inline std::string ExtractSceModule(const std::string& symbolName) {
    const auto first = symbolName.find('#');
    if (first == std::string::npos) return {};
    const auto second = symbolName.find('#', first + 1);
    if (second == std::string::npos || second == first + 1) return {};
    return symbolName.substr(first + 1, second - first - 1);
}

inline std::string ExtractSceLibrary(const std::string& symbolName) {
    const auto first = symbolName.find('#');
    if (first == std::string::npos) return {};
    const auto second = symbolName.find('#', first + 1);
    if (second == std::string::npos) return {};
    const auto third = symbolName.find('#', second + 1);
    if (third == std::string::npos || third == second + 1) return {};
    return symbolName.substr(second + 1, third - second - 1);
}

// ELF x86-64 Relocation Types
constexpr uint32_t R_X86_64_NONE        = 0;
constexpr uint32_t R_X86_64_64          = 1;
constexpr uint32_t R_X86_64_PC32        = 2;
constexpr uint32_t R_X86_64_GOT32       = 3;
constexpr uint32_t R_X86_64_PLT32       = 4;
constexpr uint32_t R_X86_64_COPY        = 5;
constexpr uint32_t R_X86_64_GLOB_DAT    = 6;
constexpr uint32_t R_X86_64_JUMP_SLOT   = 7;
constexpr uint32_t R_X86_64_RELATIVE    = 8;
constexpr uint32_t R_X86_64_GOTPCREL    = 9;
constexpr uint32_t R_X86_64_32          = 10;
constexpr uint32_t R_X86_64_32S         = 11;
constexpr uint32_t R_X86_64_DTPMOD64    = 16;
constexpr uint32_t R_X86_64_DTPOFF64    = 17;
constexpr uint32_t R_X86_64_TPOFF64     = 18;
constexpr uint32_t R_X86_64_PC64        = 24;
constexpr uint32_t R_X86_64_SIZE32      = 32;
constexpr uint32_t R_X86_64_SIZE64      = 33;
constexpr uint32_t R_X86_64_RELATIVE64  = 38;

#pragma pack(push, 1)
struct ElfDynamicEntry {
    int64_t tag;
    uint64_t val;
};

struct Elf64Rela {
    uint64_t offset;
    uint64_t info;
    int64_t addend;

    uint32_t SymbolIndex() const { return static_cast<uint32_t>(info >> 32); }
    uint32_t Type() const { return static_cast<uint32_t>(info & 0xFFFFFFFF); }
};

struct Elf64Sym {
    uint32_t name;
    uint8_t  info;
    uint8_t  other;
    uint16_t shndx;
    uint64_t value;
    uint64_t size;

    uint8_t Binding() const { return info >> 4; }
    uint8_t Type() const { return info & 0xF; }
    bool IsWeak() const { return Binding() == 2; }
};
#pragma pack(pop)

struct RelocationDescriptor {
    uint64_t targetAddress = 0;
    uint32_t type = 0;
    uint32_t symbolIndex = 0;
    int64_t addend = 0;
    uint64_t symbolValue = 0;
    std::string symbolName;
    std::string importNid;
    bool isWeak = false;
    bool isImport = false;
};

} // namespace Layra::Core::Loader
