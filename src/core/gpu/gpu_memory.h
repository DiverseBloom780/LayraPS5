// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/memory/virtual_memory.h"

#include <cstdint>
#include <string>
#include <vector>

namespace Layra::Core::Gpu {

/// Bounded guest-memory staging for GPU resources. Every access goes through
/// checked guest memory; no host pointer is derived from a guest address.
class GuestGpuMemory {
public:
    explicit GuestGpuMemory(Memory::IVirtualMemory& memory) : memory_(memory) {}

    bool ReadBytes(uint64_t address, size_t byteCount, std::vector<uint8_t>& bytes,
                   std::string& error) const;
    bool WriteBytes(uint64_t address, const std::vector<uint8_t>& bytes,
                    std::string& error) const;

private:
    Memory::IVirtualMemory& memory_;
};

} // namespace Layra::Core::Gpu
