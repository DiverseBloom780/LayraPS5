// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Guest vertex-fetch decoding. The V# (16-byte buffer descriptor) and the
// 32-bit attribute descriptor layout follow the GFX10 definitions used by
// SharpEmu's VertexInputResolver (GPL-2.0-or-later, Copyright (C) 2026
// SharpEmu Emulator Project), cross-checked against the public AMD GFX10
// register documentation:
//   attribute: bits 0-4 buffer index, 5-13 format, 14-25 offset, 26 fetch rate
//   V#:        base (48 bits), stride (14 bits), record count, format (7 bits)
// Only the formats named in the Cycle 3 plan are accepted; everything else is
// rejected instead of being silently reinterpreted.

#pragma once

#include "core/memory/virtual_memory.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace Layra::Core::Gpu {

struct AgcVertexBuffer {
    uint32_t binding = 0;
    uint64_t baseAddress = 0;
    uint32_t size = 0;
    uint32_t stride = 0;
    uint32_t recordCount = 0;
    uint32_t descriptorFormat = 0;
    bool perInstance = false;
};

struct AgcVertexAttribute {
    uint32_t location = 0;
    uint32_t binding = 0;
    uint32_t offset = 0;
    /// Raw GFX10 unified buffer format (the V#/attribute format code).
    uint32_t format = 0;
    /// Vulkan format used for the vertex input binding.
    uint32_t vulkanFormat = 0;
    uint32_t components = 0;
    bool integer = false;
    bool perInstance = false;
};

struct AgcVertexInput {
    bool enabled = false;
    std::vector<AgcVertexBuffer> buffers;
    std::vector<AgcVertexAttribute> attributes;
    uint32_t totalComponents = 0;
};

struct GuestVertexFormat {
    uint32_t format = 0;
    uint32_t components = 0;
    bool integer = false;
    const char* name = "";
};

/// Resolves a GFX10 unified buffer format used by the vertex descriptors.
bool LookupVertexFormat(uint32_t gcnFormat, GuestVertexFormat& format,
                        std::string& error);

/// Narrows a vector format to `components` components when a shader fetches
/// fewer channels than the buffer format holds. Returns false when no matching
/// narrower Vulkan format is modeled.
bool NarrowVertexFormat(uint32_t gcnFormat, uint32_t components,
                        GuestVertexFormat& format);

/// Decodes 32 dwords of VS user data. Registers 8/9 hold the V# table address
/// and 10/11 hold the attribute table address. Zero in both means there is no
/// guest vertex fetch and the legacy index-only path is preserved. The tables
/// are read through checked guest memory and bounded to 8 buffers / 16
/// attributes.
bool DecodeVertexInput(const Memory::IVirtualMemory& memory,
                       const std::array<uint32_t, 32>& vsUserData,
                       AgcVertexInput& input, std::string& error);

} // namespace Layra::Core::Gpu
