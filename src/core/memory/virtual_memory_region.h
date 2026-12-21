// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include "../loader/program_header.h"

namespace Layra::Core::Memory {

/// Describes a single mapped region in virtual memory.
/// Ported from SharpEmu.Core.Memory.VirtualMemoryRegion.
struct VirtualMemoryRegion {
    uint64_t virtualAddress = 0;
    uint64_t memorySize     = 0;
    uint64_t fileOffset     = 0;
    uint64_t fileSize       = 0;
    Loader::ProgramHeaderFlags protection = Loader::ProgramHeaderFlags::None;
    /// A reservation owns only guest address space. It has no host pages and
    /// must not be readable or writable until a later Map commits a subrange.
    bool reserved = false;
    /// The guest range is a view into the direct-memory backing store. The
    /// backing bytes live at backingOffset, so every alias sees the same data.
    bool directBacked = false;
    uint64_t backingOffset = 0;

    VirtualMemoryRegion() = default;

    VirtualMemoryRegion(
        uint64_t va,
        uint64_t memSz,
        uint64_t fOff,
        uint64_t fSz,
        Loader::ProgramHeaderFlags prot,
        bool isReserved = false,
        bool isDirectBacked = false,
        uint64_t directOffset = 0)
        : virtualAddress(va)
        , memorySize(memSz)
        , fileOffset(fOff)
        , fileSize(fSz)
        , protection(prot)
        , reserved(isReserved)
        , directBacked(isDirectBacked)
        , backingOffset(directOffset)
    {}
};

} // namespace Layra::Core::Memory
