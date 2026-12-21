// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "vertex_input.h"

#include <algorithm>
#include <cstring>
#include <iomanip>
#include <sstream>

namespace Layra::Core::Gpu {
namespace {

constexpr uint32_t kMaxVertexBuffers = 8;
constexpr uint32_t kMaxVertexAttributes = 16;
constexpr uint32_t kUnusedBufferIndex = 0x1Fu;

std::string Hex(uint64_t value) {
    std::ostringstream out;
    out << "0x" << std::hex << value;
    return out.str();
}

bool ReadDword(const Memory::IVirtualMemory& memory, uint64_t address,
               uint32_t& value, std::string& error) {
    uint8_t bytes[4]{};
    if (!memory.TryRead(address, bytes, sizeof(bytes))) {
        error = "vertex table dword is unreadable at " + Hex(address) + ".";
        return false;
    }
    std::memcpy(&value, bytes, sizeof(value));
    return true;
}

bool ReadDwords(const Memory::IVirtualMemory& memory, uint64_t address,
                uint32_t count, std::vector<uint32_t>& values,
                std::string& error) {
    values.assign(count, 0);
    for (uint32_t index = 0; index < count; ++index) {
        if (!ReadDword(memory, address + static_cast<uint64_t>(index) * 4u,
                       values[index], error)) {
            return false;
        }
    }
    return true;
}

} // namespace

bool LookupVertexFormat(uint32_t gcnFormat, GuestVertexFormat& format,
                        std::string& error) {
    switch (gcnFormat) {
    case 77: format = {gcnFormat, 4, false, "R32G32B32A32_FLOAT"}; return true;
    case 74: format = {gcnFormat, 3, false, "R32G32B32_FLOAT"}; return true;
    case 64: format = {gcnFormat, 2, false, "R32G32_FLOAT"}; return true;
    case 56: format = {gcnFormat, 4, false, "R8G8B8A8_UNORM"}; return true;
    case 60: format = {gcnFormat, 4, true, "R8G8B8A8_UINT"}; return true;
    case 29: format = {gcnFormat, 2, false, "R16G16_FLOAT"}; return true;
    case 22: format = {gcnFormat, 1, false, "R32_FLOAT"}; return true;
    case 1:  format = {gcnFormat, 1, false, "R8_UNORM"}; return true;
    case 7:  format = {gcnFormat, 1, false, "R16_UNORM"}; return true;
    default:
        error = "vertex buffer format " + std::to_string(gcnFormat) +
                " is not supported by the guest vertex-fetch slice.";
        return false;
    }
}

bool NarrowVertexFormat(uint32_t gcnFormat, uint32_t components,
                        GuestVertexFormat& format) {
    if (components == 0) return false;
    switch (gcnFormat) {
    case 77:
        switch (components) {
        case 1: format = {22, 1, false, "R32_FLOAT"}; return true;
        case 2: format = {64, 2, false, "R32G32_FLOAT"}; return true;
        case 3: format = {74, 3, false, "R32G32B32_FLOAT"}; return true;
        case 4: format = {77, 4, false, "R32G32B32A32_FLOAT"}; return true;
        default: return false;
        }
    case 74:
        switch (components) {
        case 1: format = {22, 1, false, "R32_FLOAT"}; return true;
        case 2: format = {64, 2, false, "R32G32_FLOAT"}; return true;
        case 3: format = {74, 3, false, "R32G32B32_FLOAT"}; return true;
        default: return false;
        }
    case 64:
        switch (components) {
        case 1: format = {22, 1, false, "R32_FLOAT"}; return true;
        case 2: format = {64, 2, false, "R32G32_FLOAT"}; return true;
        default: return false;
        }
    case 56:
        switch (components) {
        case 1: format = {1, 1, false, "R8_UNORM"}; return true;
        case 2: format = {14, 2, false, "R8G8_UNORM"}; return true;
        case 4: format = {56, 4, false, "R8G8B8A8_UNORM"}; return true;
        default: return false;
        }
    case 60:
        switch (components) {
        case 1: format = {5, 1, true, "R8_UINT"}; return true;
        case 2: format = {18, 2, true, "R8G8_UINT"}; return true;
        case 4: format = {60, 4, true, "R8G8B8A8_UINT"}; return true;
        default: return false;
        }
    case 29:
        switch (components) {
        case 1: format = {13, 1, false, "R16_FLOAT"}; return true;
        case 2: format = {29, 2, false, "R16G16_FLOAT"}; return true;
        default: return false;
        }
    case 22:
    case 1:
    case 7:
        if (components == 1) {
            format = {gcnFormat, 1, false, "R32_FLOAT"};
            return true;
        }
        return false;
    default:
        return false;
    }
}

bool DecodeVertexInput(const Memory::IVirtualMemory& memory,
                       const std::array<uint32_t, 32>& vsUserData,
                       AgcVertexInput& input, std::string& error) {
    input = {};
    error.clear();
    const uint64_t bufferTable =
        static_cast<uint64_t>(vsUserData[8]) |
        (static_cast<uint64_t>(vsUserData[9]) << 32);
    const uint64_t attributeTable =
        static_cast<uint64_t>(vsUserData[10]) |
        (static_cast<uint64_t>(vsUserData[11]) << 32);
    if (bufferTable == 0 && attributeTable == 0) {
        return true;
    }
    if (bufferTable == 0 || attributeTable == 0) {
        error = "vertex input has only one of the V# table and attribute table.";
        return false;
    }
    if ((bufferTable & 3u) != 0 || (attributeTable & 3u) != 0) {
        error = "vertex input table addresses must be 4-byte aligned.";
        return false;
    }

    std::vector<uint32_t> attributes;
    if (!ReadDwords(memory, attributeTable, kMaxVertexAttributes, attributes, error)) {
        return false;
    }

    std::array<bool, kMaxVertexBuffers> seenBuffers{};
    std::array<size_t, kMaxVertexBuffers> bufferSlots{};
    uint32_t location = 0;
    for (uint32_t index = 0; index < kMaxVertexAttributes; ++index) {
        const uint32_t descriptor = attributes[index];
        const uint32_t bufferIndex = descriptor & 0x1Fu;
        if (bufferIndex == kUnusedBufferIndex) break;
        if (bufferIndex >= kMaxVertexBuffers) {
            error = "vertex attribute " + std::to_string(index) +
                    " references buffer " + std::to_string(bufferIndex) +
                    " beyond the 8-buffer limit.";
            return false;
        }
        const uint32_t rawFormat = (descriptor >> 5) & 0x1FFu;
        const uint32_t offset = (descriptor >> 14) & 0xFFFu;
        const bool perInstance = ((descriptor >> 26) & 1u) != 0;
        if (rawFormat == 0) {
            error = "vertex attribute " + std::to_string(index) +
                    " uses format 0, which is not modeled.";
            return false;
        }
        const uint32_t requestedComponents = (rawFormat & 3u) + 1u;
        const uint32_t bufferFormat = rawFormat >> 2;
        GuestVertexFormat format;
        if (!LookupVertexFormat(bufferFormat, format, error)) {
            error = "vertex attribute " + std::to_string(index) + ": " + error;
            return false;
        }
        if (requestedComponents > format.components) {
            error = "vertex attribute " + std::to_string(index) +
                    " fetches more components than its buffer format holds.";
            return false;
        }
        GuestVertexFormat narrowed;
        if (!NarrowVertexFormat(bufferFormat, requestedComponents, narrowed)) {
            error = "vertex attribute " + std::to_string(index) +
                    " cannot be narrowed to its fetched component count.";
            return false;
        }

        if (!seenBuffers[bufferIndex]) {
            std::vector<uint32_t> descriptorWords;
            if (!ReadDwords(memory, bufferTable + static_cast<uint64_t>(bufferIndex) * 16u,
                            4, descriptorWords, error)) {
                error = "vertex buffer " + std::to_string(bufferIndex) + ": " + error;
                return false;
            }
            AgcVertexBuffer buffer;
            buffer.binding = bufferIndex;
            buffer.baseAddress = static_cast<uint64_t>(descriptorWords[0]) |
                (static_cast<uint64_t>(descriptorWords[1] & 0xFFFFu) << 32);
            buffer.baseAddress &= 0xFFFFFFFFFFFFull;
            buffer.stride = (descriptorWords[1] >> 16) & 0x3FFFu;
            buffer.recordCount = descriptorWords[2];
            buffer.descriptorFormat = (descriptorWords[3] >> 12) & 0x7Fu;
            buffer.perInstance = perInstance;
            if (buffer.baseAddress == 0) {
                error = "vertex buffer " + std::to_string(bufferIndex) +
                        " has a null base address.";
                return false;
            }
            if (buffer.stride == 0) {
                error = "vertex buffer " + std::to_string(bufferIndex) +
                        " has a zero stride.";
                return false;
            }
            const uint64_t size =
                static_cast<uint64_t>(buffer.stride) * buffer.recordCount;
            if (size == 0 || size > 16ull * 1024ull * 1024ull) {
                error = "vertex buffer " + std::to_string(bufferIndex) +
                        " size is zero or exceeds the 16 MiB vertex limit.";
                return false;
            }
            if (buffer.baseAddress > UINT64_MAX - size) {
                error = "vertex buffer " + std::to_string(bufferIndex) +
                        " range overflows the address space.";
                return false;
            }
            buffer.size = static_cast<uint32_t>(size);
            seenBuffers[bufferIndex] = true;
            bufferSlots[bufferIndex] = input.buffers.size();
            input.buffers.push_back(buffer);
        } else if (input.buffers[bufferSlots[bufferIndex]].perInstance != perInstance) {
            error = "vertex buffer " + std::to_string(bufferIndex) +
                    " mixes per-vertex and per-instance attributes.";
            return false;
        }

        AgcVertexAttribute attribute;
        attribute.location = location;
        attribute.binding = bufferIndex;
        attribute.offset = offset;
        attribute.format = bufferFormat;
        attribute.vulkanFormat = narrowed.format;
        attribute.components = requestedComponents;
        attribute.integer = format.integer;
        attribute.perInstance = perInstance;
        input.attributes.push_back(attribute);
        location += requestedComponents;
    }

    if (input.attributes.empty()) {
        error = "vertex input tables contain no active attributes.";
        return false;
    }
    if (location > 32) {
        error = "vertex input consumes more than 32 VGPR components.";
        return false;
    }
    // Keep the vector ordered by binding number for deterministic pipeline
    // descriptions, independent of the guest's attribute order.
    std::sort(input.buffers.begin(), input.buffers.end(),
              [](const AgcVertexBuffer& a, const AgcVertexBuffer& b) {
                  return a.binding < b.binding;
              });
    input.totalComponents = location;
    input.enabled = true;
    return true;
}

} // namespace Layra::Core::Gpu
