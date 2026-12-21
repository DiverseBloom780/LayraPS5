// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "agc_command_processor.h"
#include "agc_packet.h"

#include <algorithm>
#include <iomanip>
#include <sstream>

namespace Layra::Core::Gpu {
namespace {

std::string Hex(uint64_t value) {
    std::ostringstream out;
    out << "0x" << std::hex << value;
    return out.str();
}

bool CheckedAdd(uint64_t address, uint64_t size, uint64_t& end) {
    if (address > UINT64_MAX - size) return false;
    end = address + size;
    return true;
}

} // namespace

bool AgcCommandProcessor::Process(uint64_t address, uint64_t size,
                                  AgcCommandList& commandList,
                                  std::string& error) const {
    return ProcessRanges({{address, size}}, commandList, error);
}

bool AgcCommandProcessor::ProcessRanges(
    const std::vector<AgcCommandBufferRange>& ranges,
    AgcCommandList& commandList, std::string& error) const {
    commandList = {};
    error.clear();
    if (ranges.empty()) {
        error = "AGC submission contains no command buffers.";
        return false;
    }
    uint64_t totalBytes = 0;
    for (const auto& range : ranges) {
        if (range.address == 0) {
            error = "AGC command buffer address is null.";
            return false;
        }
        if (range.size < sizeof(uint32_t) || (range.size % sizeof(uint32_t)) != 0) {
            error = "AGC command buffer size must be a non-zero multiple of four bytes.";
            return false;
        }
        if (totalBytes > UINT64_MAX - range.size) {
            error = "AGC submitted command data overflows the address space.";
            return false;
        }
        totalBytes += range.size;
        uint64_t end = 0;
        if (!CheckedAdd(range.address, range.size, end)) {
            error = "AGC command buffer range overflows the address space.";
            return false;
        }
    }
    std::vector<uint64_t> activeBuffers;
    for (const auto& range : ranges) {
        if (!ProcessRange(range.address, range.size, commandList, error, 0,
                          activeBuffers)) {
            return false;
        }
    }
    if (commandList.draws.empty() && commandList.dispatches.empty()) {
        // A command stream with only state and events is valid; it just
        // performs no work. The caller decides whether work was expected.
        commandList.diagnostics.push_back(
            "AGC command stream contained no draw or dispatch.");
    }
    if (!commandList.draws.empty()) {
        if (commandList.VertexShaderAddress() == 0 ||
            commandList.PixelShaderAddress() == 0) {
            error = "AGC draw stream does not configure both shader programs.";
            return false;
        }
        const AgcColorTarget target = commandList.Color0();
        if (target.baseAddress == 0 || target.Width() == 0 || target.Height() == 0) {
            error = "AGC draw stream does not configure a usable color target.";
            return false;
        }
        const uint32_t colorCount = commandList.ColorAttachmentCount();
        if (colorCount == 0 || colorCount > 8) {
            error = "AGC draw stream configures an unsupported number of color targets.";
            return false;
        }
        for (uint32_t index = 0; index < colorCount; ++index) {
            const AgcColorTarget attachment = commandList.Color(index);
            if (attachment.baseAddress == 0 || attachment.Width() == 0 ||
                attachment.Height() == 0) {
                error = "AGC MRT slot " + std::to_string(index) +
                        " is missing or has a zero extent.";
                return false;
            }
            if (attachment.Width() != target.Width() ||
                attachment.Height() != target.Height()) {
                error = "AGC MRT slot " + std::to_string(index) +
                        " does not share the COLOR0 extent.";
                return false;
            }
        }
        if (!DecodeAgcState(commandList.contextRegisters,
                            commandList.shaderRegisters, target.Width(),
                            target.Height(), memory_, commandList.state, error)) {
            error = "AGC graphics state rejected: " + error;
            return false;
        }
        for (const auto& draw : commandList.draws) {
            if (!draw.indexed) continue;
            if (draw.indexAddress == 0 || draw.indexCount == 0 ||
                (draw.indexStride != 1 && draw.indexStride != 2 && draw.indexStride != 4)) {
                error = "AGC indexed draw has an invalid index address, count or stride.";
                return false;
            }
            const uint64_t bytes = static_cast<uint64_t>(draw.indexCount) * draw.indexStride;
            if (draw.indexAddress > UINT64_MAX - bytes) {
                error = "AGC indexed draw index range overflows.";
                return false;
            }
        }
    }
    if (!commandList.dispatches.empty()) {
        if (!commandList.draws.empty()) {
            error = "AGC stream mixes graphics draws and compute dispatches.";
            return false;
        }
        if (commandList.dispatches.size() != 1) {
            error = "AGC compute stream must contain exactly one dispatch.";
            return false;
        }
        const AgcDispatchCommand& dispatch = commandList.dispatches.front();
        for (uint32_t axis = 0; axis < 3; ++axis) {
            if (dispatch.groups[axis] == 0 || dispatch.groups[axis] > 65535u) {
                error = "AGC compute dispatch dimension " + std::to_string(axis) +
                        " is outside 1..65535.";
                return false;
            }
        }
        if (commandList.ComputeShaderAddress() == 0) {
            error = "AGC compute stream does not configure a compute shader.";
            return false;
        }
    }
    return true;
}

bool AgcCommandProcessor::ProcessRange(
    uint64_t address, uint64_t size, AgcCommandList& commandList,
    std::string& error, uint32_t depth, std::vector<uint64_t>& activeBuffers) const {
    if (depth > 4) {
        error = "AGC indirect command buffers exceed the recursion limit.";
        return false;
    }
    if (std::find(activeBuffers.begin(), activeBuffers.end(), address) != activeBuffers.end()) {
        error = "AGC indirect command buffer cycle at " + Hex(address) + ".";
        return false;
    }
    uint64_t endAddress = 0;
    if (!CheckedAdd(address, size, endAddress)) {
        error = "AGC command buffer range overflows the address space.";
        return false;
    }
    activeBuffers.push_back(address);

    AgcPacketDecoder decoder(memory_);
    uint64_t cursor = address;
    while (cursor < endAddress) {
        AgcPacket packet;
        if (!decoder.Decode(cursor, endAddress, packet, error)) {
            activeBuffers.pop_back();
            return false;
        }
        if (packet.header.predicated) {
            error = "AGC packet at " + Hex(cursor) +
                    " is predicated; predicated packets are not implemented.";
            activeBuffers.pop_back();
            return false;
        }
        if (packet.header.custom != 0) {
            error = "AGC packet at " + Hex(cursor) + " uses unsupported custom code " +
                    Hex(packet.header.custom) + ".";
            activeBuffers.pop_back();
            return false;
        }
        std::vector<uint32_t> payload;
        if (!decoder.ReadPayload(packet, payload, error)) {
            activeBuffers.pop_back();
            return false;
        }
        const uint32_t opcode = packet.header.opcode;

        if (opcode == static_cast<uint32_t>(AgcOpcode::Nop)) {
            // NOP payloads have no architectural effect.
        } else if (opcode == static_cast<uint32_t>(AgcOpcode::SetShaderRegister) ||
                   opcode == static_cast<uint32_t>(AgcOpcode::SetContextRegister)) {
            if (payload.size() < 2) {
                error = "AGC register packet at " + Hex(cursor) +
                        " has no register value.";
                activeBuffers.pop_back();
                return false;
            }
            const uint32_t offset = payload[0] & 0xFFFFu;
            auto& registers = opcode == static_cast<uint32_t>(AgcOpcode::SetShaderRegister)
                ? commandList.shaderRegisters
                : commandList.contextRegisters;
            for (size_t index = 1; index < payload.size(); ++index) {
                if (offset > 0xFFFFu - static_cast<uint32_t>(index - 1)) {
                    error = "AGC register packet offset overflows at " + Hex(cursor) + ".";
                    activeBuffers.pop_back();
                    return false;
                }
                registers[offset + static_cast<uint32_t>(index - 1)] = payload[index];
            }
        } else if (opcode == static_cast<uint32_t>(AgcOpcode::DrawIndexAuto)) {
            if (payload.size() != 2) {
                error = "AGC DrawIndexAuto at " + Hex(cursor) +
                        " must carry count and flags.";
                activeBuffers.pop_back();
                return false;
            }
            if ((payload[1] & ~0x22u) != 0) {
                error = "AGC DrawIndexAuto at " + Hex(cursor) +
                        " uses unsupported flags " + Hex(payload[1]) + ".";
                activeBuffers.pop_back();
                return false;
            }
            if (payload[0] == 0) {
                error = "AGC DrawIndexAuto at " + Hex(cursor) + " has zero vertices.";
                activeBuffers.pop_back();
                return false;
            }
            AgcDrawCommand draw;
            draw.packetAddress = cursor;
            draw.vertexCount = payload[0];
            draw.flags = payload[1];
            draw.instanceCount = commandList.instanceCount;
            commandList.draws.push_back(draw);
        } else if (opcode == static_cast<uint32_t>(AgcOpcode::IndexBase)) {
            if (payload.size() != 2) {
                error = "AGC IndexBase at " + Hex(cursor) +
                        " must carry low and high address dwords.";
                activeBuffers.pop_back();
                return false;
            }
            commandList.indexBase = static_cast<uint64_t>(payload[0]) |
                (static_cast<uint64_t>(payload[1] & 0xFFFFu) << 32);
        } else if (opcode == static_cast<uint32_t>(AgcOpcode::IndexBufferSize)) {
            if (payload.size() != 1) {
                error = "AGC IndexBufferSize at " + Hex(cursor) +
                        " must carry one count dword.";
                activeBuffers.pop_back();
                return false;
            }
            commandList.indexBufferCount = payload[0];
        } else if (opcode == static_cast<uint32_t>(AgcOpcode::IndexType)) {
            if (payload.size() != 1) {
                error = "AGC IndexType at " + Hex(cursor) +
                        " must carry one type dword.";
                activeBuffers.pop_back();
                return false;
            }
            commandList.indexSize = payload[0] & 0x3u;
        } else if (opcode == static_cast<uint32_t>(AgcOpcode::NumInstances)) {
            if (payload.size() != 1) {
                error = "AGC NumInstances at " + Hex(cursor) +
                        " must carry one count dword.";
                activeBuffers.pop_back();
                return false;
            }
            commandList.instanceCount = (std::max)(1u, payload[0]);
        } else if (opcode == static_cast<uint32_t>(AgcOpcode::DrawIndex2)) {
            if (payload.size() != 5 || payload[3] == 0) {
                error = "AGC DrawIndex2 at " + Hex(cursor) +
                        " must carry a maximum count, index base and non-zero index count.";
                activeBuffers.pop_back();
                return false;
            }
            AgcDrawCommand draw;
            draw.packetAddress = cursor;
            draw.indexed = true;
            draw.indexAddress = static_cast<uint64_t>(payload[1]) |
                (static_cast<uint64_t>(payload[2] & 0xFFFFu) << 32);
            draw.indexCount = payload[3];
            draw.indexStride = AgcCommandList::IndexStride(commandList.indexSize);
            draw.vertexCount = payload[3];
            draw.flags = payload[4];
            draw.instanceCount = commandList.instanceCount;
            commandList.draws.push_back(draw);
        } else if (opcode == static_cast<uint32_t>(AgcOpcode::DrawIndexOffset2)) {
            if (payload.size() != 4 || payload[2] == 0) {
                error = "AGC DrawIndexOffset2 at " + Hex(cursor) +
                        " must carry a maximum count, offset and non-zero index count.";
                activeBuffers.pop_back();
                return false;
            }
            const uint32_t stride = AgcCommandList::IndexStride(commandList.indexSize);
            const uint64_t offsetBytes = static_cast<uint64_t>(payload[1]) * stride;
            if (commandList.indexBase > UINT64_MAX - offsetBytes) {
                error = "AGC DrawIndexOffset2 at " + Hex(cursor) + " index offset overflows.";
                activeBuffers.pop_back();
                return false;
            }
            AgcDrawCommand draw;
            draw.packetAddress = cursor;
            draw.indexed = true;
            draw.indexAddress = commandList.indexBase + offsetBytes;
            draw.indexCount = payload[2];
            draw.indexStride = stride;
            draw.vertexCount = payload[2];
            draw.flags = payload[3];
            draw.instanceCount = commandList.instanceCount;
            commandList.draws.push_back(draw);
        } else if (opcode == static_cast<uint32_t>(AgcOpcode::DispatchDirect)) {
            if (payload.size() != 4) {
                error = "AGC DispatchDirect at " + Hex(cursor) +
                        " must carry three dimensions and a control word.";
                activeBuffers.pop_back();
                return false;
            }
            AgcDispatchCommand dispatch;
            dispatch.packetAddress = cursor;
            dispatch.groups[0] = payload[0];
            dispatch.groups[1] = payload[1];
            dispatch.groups[2] = payload[2];
            commandList.dispatches.push_back(dispatch);
        } else if (opcode == static_cast<uint32_t>(AgcOpcode::EventWriteEndOfPipe)) {
            if (payload.size() != 5) {
                error = "AGC EventWriteEndOfPipe at " + Hex(cursor) +
                        " must carry five payload dwords.";
                activeBuffers.pop_back();
                return false;
            }
            commandList.endOfPipe = true;
        } else if (opcode == static_cast<uint32_t>(AgcOpcode::IndirectBuffer)) {
            if (payload.size() != 3) {
                error = "AGC IndirectBuffer at " + Hex(cursor) +
                        " must carry an address and a dword count.";
                activeBuffers.pop_back();
                return false;
            }
            const uint64_t indirectAddress =
                payload[0] | (static_cast<uint64_t>(payload[1] & 0xFFFFu) << 32);
            const uint32_t dwordCount = payload[2] & 0xFFFFFu;
            const uint32_t jumpMode = (payload[2] >> 20) & 1u;
            if (indirectAddress == 0 || dwordCount == 0) {
                error = "AGC IndirectBuffer at " + Hex(cursor) +
                        " has a null target or zero length.";
                activeBuffers.pop_back();
                return false;
            }
            if (jumpMode != 0) {
                error = "AGC IndirectBuffer at " + Hex(cursor) +
                        " uses chained jump mode, which is not implemented.";
                activeBuffers.pop_back();
                return false;
            }
            if (dwordCount > 0x10000u) {
                error = "AGC IndirectBuffer at " + Hex(cursor) +
                        " exceeds the 64K-dword command limit.";
                activeBuffers.pop_back();
                return false;
            }
            if (!ProcessRange(indirectAddress,
                              static_cast<uint64_t>(dwordCount) * sizeof(uint32_t),
                              commandList, error, depth + 1, activeBuffers)) {
                activeBuffers.pop_back();
                return false;
            }
        } else {
            error = "Unsupported AGC packet opcode " + Hex(opcode) +
                    " at " + Hex(cursor) + ".";
            activeBuffers.pop_back();
            return false;
        }
        cursor += static_cast<uint64_t>(packet.header.dwords) * sizeof(uint32_t);
    }

    activeBuffers.pop_back();
    return true;
}

} // namespace Layra::Core::Gpu
