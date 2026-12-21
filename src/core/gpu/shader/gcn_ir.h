// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Minimal GFX10 shader IR for the first guest graphics slice. Encoding facts
// are adapted from SharpEmu's Gen5 shader decoder
// (src/SharpEmu.GnmMode/Shaders/GcnShaderDecoder.cs), GPL-2.0-or-later:
//   Copyright (C) 2026 SharpEmu Emulator Project

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core/memory/virtual_memory.h"

namespace Layra::Core::Gpu {

enum class GcnOpcode : uint8_t {
    Nop,
    EndProgram,
    MovB32,
    CmpEqU32,
    CndmaskB32,
    AddF32,
    MulF32,
    MadF32,
    InterpP1,
    InterpP2,
    ImageSample,
    Export,
    SLoadDword,
    SLoadDwordX2,
    SLoadDwordX4,
    BufferStoreDword,
};

enum class GcnOperandKind : uint8_t {
    Sgpr,
    Vgpr,
    InlineConstant,
    Literal,
    Vcc,
};

struct GcnOperand {
    GcnOperandKind kind = GcnOperandKind::Sgpr;
    /// SGPR/VGPR number, encoded inline-constant selector, or literal bits.
    uint32_t value = 0;
};

struct GcnInstruction {
    uint32_t pc = 0;
    GcnOpcode opcode = GcnOpcode::Nop;
    uint32_t word0 = 0;
    uint32_t word1 = 0;
    uint32_t word2 = 0;
    uint8_t destination = 0;
    uint8_t operandCount = 0;
    GcnOperand operands[4]{};
    uint8_t exportTarget = 0;
    uint8_t exportEnable = 0;
    uint8_t interpolationAttribute = 0;
    uint8_t interpolationChannel = 0;
    uint8_t imageVaddr = 0;
    uint8_t imageVdata = 0;
    uint8_t imageSrsrc = 0;
    uint8_t imageSsamp = 0;
    uint8_t imageDmask = 0;
    /// S_LOAD_DWORD* scalar-memory fields. `scalarBase` is the even SGPR of
    /// the 64-bit pointer pair; `scalarOffsetDwords` is the immediate offset.
    uint8_t scalarBase = 0;
    uint8_t scalarDestination = 0;
    uint8_t scalarOffsetDwords = 0;
    uint8_t scalarCount = 1;
    /// MUBUF BUFFER_STORE_DWORD fields. Only the immediate-offset form with a
    /// V# in user SGPRs is modeled; vaddr/vdata are VGPR numbers.
    uint8_t bufferVaddr = 0;
    uint8_t bufferVdata = 0;
    uint8_t bufferSrsrc = 0;
    uint8_t bufferSoffset = 0;
    uint16_t bufferOffset = 0;
    uint8_t sizeDwords = 1;
};

struct GcnProgram {
    std::vector<GcnInstruction> instructions;
    uint32_t sizeDwords = 0;
};

class GcnDecoder {
public:
    /// Decodes from `address` until S_ENDPGM. Every unsupported encoding,
    /// malformed operand or missing terminator is an error with the guest PC.
    bool Decode(const Memory::IVirtualMemory& memory, uint64_t address,
                GcnProgram& program, std::string& error) const;
};

} // namespace Layra::Core::Gpu
