// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Guest V# (four dwords) field decoding. The base/stride/record fields follow
// AMD GCN/GFX10 buffer-resource descriptors and SharpEmu's
// GcnBufferDescriptor.Normalize / ScalarBufferSize
// (GPL-2.0-or-later, Copyright (C) 2026 SharpEmu Emulator Project).

#pragma once

#include <cstdint>
#include <string>

namespace Layra::Core::Gpu {

struct AgcBufferDescriptor {
    uint32_t words[4]{};
    uint64_t baseAddress = 0;
    uint64_t sizeBytes = 0;
    uint32_t stride = 0;
    uint32_t records = 0;
    /// Only raw, untyped buffers are accepted by this slice. A typed or
    /// swizzled descriptor is rejected rather than reinterpreted.
    bool untyped = false;
    bool valid = false;
};

/// Decodes one guest V#. Null/unaligned bases, zero sizes, overflow, swizzled
/// addressing and typed formats are named rejections.
bool DecodeBufferDescriptor(const uint32_t* words,
                            AgcBufferDescriptor& descriptor,
                            std::string& error);

} // namespace Layra::Core::Gpu
