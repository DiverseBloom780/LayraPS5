// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Guest T# (eight dwords) and S# (four dwords) field decoding. Layouts follow
// SharpEmu's TextureDescriptorWords / SamplerDescriptorWords
// (GPL-2.0-or-later, Copyright (C) 2026 SharpEmu Emulator Project) and public
// AMD GFX10 image-descriptor documentation.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace Layra::Core::Gpu {

struct AgcTextureDescriptor {
    uint32_t words[8]{};
    uint64_t baseAddress = 0;
    uint32_t format = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t tileMode = 0;
    uint32_t baseLevel = 0;
    uint32_t lastLevel = 0;
    uint32_t type = 0;
    /// T# DST_SEL channels are Z,Y,X,W (6,5,4,7) instead of the identity
    /// X,Y,Z,W. This is the GFX10 byte order used for a BGRA8 texture view.
    bool bgraSwap = false;
    bool valid = false;
};

struct AgcTextureFormatInfo {
    uint32_t format = 0;
    uint32_t bytesPerPixel = 0;
    const char* name = "";
};

/// Maps a guest T# data format to the implemented element layout. The accepted
/// set is deliberately small and every other value is rejected by name.
bool LookupTextureFormat(uint32_t format, AgcTextureFormatInfo& info,
                         std::string& error);

struct AgcSamplerDescriptor {
    uint32_t words[4]{};
    uint32_t clampX = 0;
    uint32_t clampY = 0;
    uint32_t minFilter = 0;
    uint32_t magFilter = 0;
    uint32_t mipFilter = 0;
    float minLod = 0.0f;
    float maxLod = 0.0f;
    bool valid = false;
};

bool DecodeTextureDescriptor(const uint32_t* words,
                             AgcTextureDescriptor& descriptor,
                             std::string& error);
bool DecodeSamplerDescriptor(const uint32_t* words,
                             AgcSamplerDescriptor& descriptor,
                             std::string& error);

/// Detiles a guest texture into tightly packed pixels. Linear supports any
/// element size; the Standard4KB and Standard64KB 32-bpp block swizzles use
/// the documented GFX10 bit permutations (no lookup tables). Every block is
/// bounds checked against the source span.
bool DetileTexture(const uint8_t* source, size_t sourceSize, uint32_t width,
                   uint32_t height, uint32_t bytesPerPixel, uint32_t tileMode,
                   std::vector<uint8_t>& output, std::string& error);

/// Byte offset of one element in a tiled surface. Exposed for the detile test
/// fixture so it can build tiled bytes independently of the upload path.
bool TiledElementOffset(uint32_t x, uint32_t y, uint32_t bytesPerPixel,
                        uint32_t tileMode, uint32_t width, uint32_t height,
                        uint64_t& offset, std::string& error);

} // namespace Layra::Core::Gpu
