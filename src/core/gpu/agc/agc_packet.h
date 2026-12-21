// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// AGC/PM4 command packet decoding. The type-3 header layout and the opcode
// values used here are adapted from the SharpEmu reference project
// (src/SharpEmu.Libs/Gpu/GpuCommands/PacketHeader.cs), which is licensed under
// GPL-2.0-or-later:
//   Copyright (C) 2026 SharpEmu Emulator Project
// The implementation below is Layra's own C++ code; it is not a copy of the
// C# command interpreter.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core/memory/virtual_memory.h"

namespace Layra::Core::Gpu {

constexpr uint32_t kAgcPacketType3 = 3;
constexpr uint32_t kAgcHeaderOnlyNop = 0xFFFF1000u;

enum class AgcOpcode : uint32_t {
    Nop = 0x10,
    IndexBufferSize = 0x13,
    DispatchDirect = 0x15,
    IndexBase = 0x26,
    DrawIndex2 = 0x27,
    IndexType = 0x2A,
    DrawIndexAuto = 0x2D,
    NumInstances = 0x2F,
    DrawIndexOffset2 = 0x35,
    IndirectBuffer = 0x3F,
    EventWriteEndOfPipe = 0x47,
    SetContextRegister = 0x69,
    SetShaderRegister = 0x76,
};

struct AgcPacketHeader {
    uint32_t raw = 0;
    uint32_t type = 0;
    uint32_t opcode = 0;
    uint32_t custom = 0;
    uint32_t dwords = 0;
    bool headerOnlyNop = false;
    bool predicated = false;

    static AgcPacketHeader Parse(uint32_t raw);
};

struct AgcPacket {
    uint64_t address = 0;
    AgcPacketHeader header;
    uint32_t payloadDwords = 0;
};

/// Reads one bounded command stream from guest memory. The decoder never
/// dereferences a guest address directly and reports truncation, non-type-3
/// headers and oversized length fields instead of guessing.
class AgcPacketDecoder {
public:
    explicit AgcPacketDecoder(const Memory::IVirtualMemory& memory) : memory_(memory) {}

    /// Decodes the packet at `address`. `endAddress` is exclusive. Returns
    /// false with `error` set when the header or its payload is not readable or
    /// malformed.
    bool Decode(uint64_t address, uint64_t endAddress, AgcPacket& packet,
                std::string& error) const;

    /// Copies the packet payload as little-endian dwords.
    bool ReadPayload(const AgcPacket& packet, std::vector<uint32_t>& payload,
                     std::string& error) const;

private:
    const Memory::IVirtualMemory& memory_;
};

} // namespace Layra::Core::Gpu
