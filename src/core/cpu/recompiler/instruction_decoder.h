// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "recompiler_types.h"
#include "core/memory/virtual_memory.h"

namespace Layra::Core::Cpu::Recompiler {

class InstructionDecoder {
public:
    bool DecodeOne(const Memory::IVirtualMemory& memory, uint64_t address,
                   DecodedInstruction& decoded, std::string& error) const;
};

} // namespace Layra::Core::Cpu::Recompiler
