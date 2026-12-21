// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "agc_registers.h"
#include "agc_state.h"
#include "core/memory/virtual_memory.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace Layra::Core::Gpu {

struct AgcColorTarget {
    uint64_t baseAddress = 0;
    uint32_t info = 0;
    uint32_t attrib2 = 0;
    uint32_t Width() const { return AgcRegisters::ColorWidth(attrib2); }
    uint32_t Height() const { return AgcRegisters::ColorHeight(attrib2); }
};

struct AgcDrawCommand {
    uint64_t packetAddress = 0;
    uint32_t vertexCount = 0;
    uint32_t flags = 0;
    bool indexed = false;
    uint64_t indexAddress = 0;
    uint32_t indexCount = 0;
    uint32_t indexStride = 2;
    uint32_t instanceCount = 1;
};

struct AgcDispatchCommand {
    uint64_t packetAddress = 0;
    uint32_t groups[3]{};
};

struct AgcCommandBufferRange {
    uint64_t address = 0;
    uint64_t size = 0;
};

struct AgcCommandList {
    std::map<uint32_t, uint32_t> shaderRegisters;
    std::map<uint32_t, uint32_t> contextRegisters;
    std::vector<AgcDrawCommand> draws;
    std::vector<AgcDispatchCommand> dispatches;
    std::vector<std::string> diagnostics;
    AgcState state;
    bool endOfPipe = false;
    uint64_t indexBase = 0;
    uint32_t indexBufferCount = 0;
    uint32_t indexSize = 0;
    uint32_t instanceCount = 1;
    uint32_t drawIndexOffset = 0;

    static uint32_t IndexStride(uint32_t indexSize) {
        switch (indexSize & 0x3u) {
        case 1: return 4;
        case 2: return 1;
        default: return 2;
        }
    }

    uint64_t ShaderAddress(uint32_t lowOffset, uint32_t highOffset) const {
        const auto low = shaderRegisters.find(lowOffset);
        if (low == shaderRegisters.end()) return 0;
        const auto high = shaderRegisters.find(highOffset);
        const uint64_t highValue = high == shaderRegisters.end() ? 0 : high->second;
        return static_cast<uint64_t>(low->second) | ((highValue & 0xFFFFu) << 32);
    }

    bool HasIndexedDraw() const {
        for (const auto& draw : draws) if (draw.indexed) return true;
        return false;
    }

    uint64_t VertexShaderAddress() const {
        return ShaderAddress(AgcRegisters::SpiShaderPgmLoVs,
                             AgcRegisters::SpiShaderPgmHiVs);
    }

    uint64_t PixelShaderAddress() const {
        return ShaderAddress(AgcRegisters::SpiShaderPgmLoPs,
                             AgcRegisters::SpiShaderPgmHiPs);
    }

    uint64_t ComputeShaderAddress() const {
        return ShaderAddress(AgcRegisters::SpiShaderPgmLoCs,
                             AgcRegisters::SpiShaderPgmHiCs);
    }

    AgcColorTarget Color(uint32_t index) const {
        AgcColorTarget target;
        auto value = [&](uint32_t offset, uint32_t fallback) {
            const auto it = contextRegisters.find(offset);
            return it == contextRegisters.end() ? fallback : it->second;
        };
        const uint64_t low = value(AgcRegisters::CbColor0Base +
                                       AgcRegisters::CbColorBaseStride * index,
                                   0);
        const uint64_t high = value(AgcRegisters::CbColor0BaseExt +
                                        AgcRegisters::CbColorExtStride * index,
                                    0);
        target.baseAddress = low | ((high & 0xFFFFu) << 32);
        target.info = value(AgcRegisters::CbColor0Info +
                                AgcRegisters::CbColorBaseStride * index,
                            0);
        target.attrib2 = value(AgcRegisters::CbColor0Attrib2 +
                                   AgcRegisters::CbColorAttrib2Stride * index,
                               0);
        return target;
    }

    AgcColorTarget Color0() const { return Color(0); }

    /// Highest configured render target plus one, capped at the eight GFX10
    /// color attachments. A zero gap below the highest target is validated by
    /// the command processor.
    uint32_t ColorAttachmentCount() const {
        uint32_t count = 0;
        for (uint32_t index = 0; index < 8; ++index) {
            const AgcColorTarget target = Color(index);
            if (target.baseAddress != 0 && target.Width() != 0 &&
                target.Height() != 0) {
                count = index + 1;
            }
        }
        return count;
    }

    std::vector<AgcColorTarget> ColorAttachments() const {
        std::vector<AgcColorTarget> targets;
        const uint32_t count = ColorAttachmentCount();
        targets.reserve(count);
        for (uint32_t index = 0; index < count; ++index) targets.push_back(Color(index));
        return targets;
    }
};

/// Executes the supported AGC command set against a register model and builds
/// an immutable draw list, including indexed draws with 8/16/32-bit guest
/// indices. Unknown packets fail the stream. Register writes outside the
/// modeled fields are retained in the maps but have no effect, so they are
/// visible to diagnostics instead of being silently dropped.
class AgcCommandProcessor {
public:
    explicit AgcCommandProcessor(const Memory::IVirtualMemory& memory)
        : memory_(memory) {}

    bool Process(uint64_t address, uint64_t size, AgcCommandList& commandList,
                 std::string& error) const;

    /// Parses several submitted buffers into one register state. Every range is
    /// validated before processing; validation of the assembled draw stream is
    /// performed once, after the last buffer.
    bool ProcessRanges(const std::vector<AgcCommandBufferRange>& ranges,
                       AgcCommandList& commandList, std::string& error) const;

private:
    bool ProcessRange(uint64_t address, uint64_t size, AgcCommandList& commandList,
                      std::string& error, uint32_t depth,
                      std::vector<uint64_t>& activeBuffers) const;

    const Memory::IVirtualMemory& memory_;
};

} // namespace Layra::Core::Gpu
