// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "texture_descriptor.h"

#include <cstring>

namespace Layra::Core::Gpu {
namespace {

bool IsPowerOfTwo(uint32_t value) {
    return value != 0 && (value & (value - 1)) == 0;
}

uint32_t Log2(uint32_t value) {
    uint32_t result = 0;
    while (value > 1) {
        value >>= 1;
        ++result;
    }
    return result;
}

uint32_t Standard4KB32Offset(uint32_t x, uint32_t y) {
    uint32_t offset = 0;
    offset ^= (y << 4) & 0x070u;
    offset ^= (y << 5) & 0x100u;
    offset ^= (y << 6) & 0x400u;
    offset ^= (x << 2) & 0x00Cu;
    offset ^= (x << 5) & 0x080u;
    offset ^= (x << 6) & 0x200u;
    offset ^= (x << 7) & 0x800u;
    return offset;
}

// 32-bpp Standard64KB block, 128x128 elements. The x and y address
// contributions are the documented bit permutations for the 64 KiB swizzle.
uint32_t Standard64KB32Offset(uint32_t x, uint32_t y) {
    const uint32_t xd =
        (((x << 2) & 0x0Cu) ^ ((x << 5) & 0x80u) ^ ((x << 6) & 0x200u) ^
         ((x << 7) & 0x800u) ^ ((x << 8) & 0x2000u) ^ ((x << 9) & 0x8000u)) >> 2;
    const uint32_t yd =
        (((y << 4) & 0x70u) ^ ((y << 5) & 0x100u) ^ ((y << 6) & 0x400u) ^
         ((y << 7) & 0x1000u) ^ ((y << 8) & 0x4000u)) >> 2;
    return (xd + yd) * 4u;
}

bool IsSupportedTileMode(uint32_t tileMode) {
    return tileMode == 0 || tileMode == 5 || tileMode == 9;
}

} // namespace

bool LookupTextureFormat(uint32_t format, AgcTextureFormatInfo& info,
                         std::string& error) {
    info = {};
    switch (format) {
    case 1: info = {format, 1, "R8_UNORM"}; return true;
    case 56: info = {format, 4, "R8G8B8A8_UNORM"}; return true;
    default:
        error = "texture format " + std::to_string(format) +
                " is not supported (R8_UNORM=1, R8G8B8A8_UNORM=56); "
                "BGRA8 uses format 56 with a DST_SEL swizzle.";
        return false;
    }
}

bool DecodeTextureDescriptor(const uint32_t* words,
                             AgcTextureDescriptor& descriptor,
                             std::string& error) {
    descriptor = {};
    if (words == nullptr) {
        error = "texture descriptor words are null.";
        return false;
    }
    for (uint32_t index = 0; index < 8; ++index) descriptor.words[index] = words[index];
    descriptor.baseAddress =
        ((static_cast<uint64_t>(words[0]) |
          (static_cast<uint64_t>(words[1]) << 32)) & 0xFFFFFFFFFFull) << 8;
    descriptor.format = (words[1] >> 20) & 0x1FFu;
    descriptor.width =
        ((words[1] >> 30) & 0x3u) | (((words[2] >> 0) & 0xFFFu) << 2);
    descriptor.height = (words[2] >> 14) & 0x3FFFu;
    descriptor.baseLevel = (words[3] >> 12) & 0xFu;
    descriptor.lastLevel = (words[3] >> 16) & 0xFu;
    descriptor.tileMode = (words[3] >> 20) & 0x1Fu;
    descriptor.type = (words[3] >> 28) & 0xFu;
    const uint32_t dstSelect = words[3] & 0xFFFu;
    descriptor.bgraSwap = dstSelect == 0xF2Eu; // Z,Y,X,W = 6,5,4,7
    if (descriptor.baseAddress == 0) {
        error = "texture descriptor has a null base address.";
        return false;
    }
    if (descriptor.width == 0 || descriptor.height == 0 ||
        descriptor.width > 4096 || descriptor.height > 4096) {
        error = "texture extent is outside the supported 4096x4096 range.";
        return false;
    }
    AgcTextureFormatInfo formatInfo;
    if (!LookupTextureFormat(descriptor.format, formatInfo, error)) return false;
    if (formatInfo.bytesPerPixel != 1 && formatInfo.bytesPerPixel != 4) {
        error = "texture format " + std::string(formatInfo.name) +
                " is not supported by this executor.";
        return false;
    }
    if (descriptor.type != 9) {
        error = "only 2D guest textures (image type 9) are supported.";
        return false;
    }
    if (descriptor.lastLevel != 0 || descriptor.baseLevel != 0) {
        error = "guest texture mip levels are not supported yet.";
        return false;
    }
    if (!IsSupportedTileMode(descriptor.tileMode)) {
        error = "texture tile mode " + std::to_string(descriptor.tileMode) +
                " is not supported (linear=0, 4KB=5, 64KB=9).";
        return false;
    }
    descriptor.valid = true;
    return true;
}

bool DecodeSamplerDescriptor(const uint32_t* words,
                             AgcSamplerDescriptor& descriptor,
                             std::string& error) {
    descriptor = {};
    if (words == nullptr) {
        error = "sampler descriptor words are null.";
        return false;
    }
    for (uint32_t index = 0; index < 4; ++index) descriptor.words[index] = words[index];
    descriptor.clampX = words[0] & 0x7u;
    descriptor.clampY = (words[0] >> 3) & 0x7u;
    descriptor.minLod = static_cast<float>((words[1] >> 0) & 0xFFFu) / 256.0f;
    descriptor.maxLod = static_cast<float>((words[1] >> 12) & 0xFFFu) / 256.0f;
    descriptor.magFilter = (words[2] >> 20) & 0x3u;
    descriptor.minFilter = (words[2] >> 22) & 0x3u;
    descriptor.mipFilter = (words[2] >> 26) & 0x3u;
    auto addressSupported = [](uint32_t mode) {
        return mode == 0 || mode == 1 || mode == 2;
    };
    if (!addressSupported(descriptor.clampX) || !addressSupported(descriptor.clampY)) {
        error = "sampler address mode is not supported (repeat, mirror, clamp).";
        return false;
    }
    if (descriptor.magFilter > 1 || descriptor.minFilter > 1 ||
        descriptor.mipFilter > 1) {
        error = "sampler filter is not supported (nearest or linear only).";
        return false;
    }
    if (descriptor.minLod > descriptor.maxLod) {
        error = "sampler minLod exceeds maxLod.";
        return false;
    }
    descriptor.valid = true;
    return true;
}

bool TiledElementOffset(uint32_t x, uint32_t y, uint32_t bytesPerPixel,
                        uint32_t tileMode, uint32_t width, uint32_t height,
                        uint64_t& offset, std::string& error) {
    offset = 0;
    if (x >= width || y >= height) {
        error = "tiled element coordinate is outside the surface.";
        return false;
    }
    if (tileMode == 0) {
        offset = (static_cast<uint64_t>(y) * width + x) * bytesPerPixel;
        return true;
    }
    if (bytesPerPixel != 4) {
        error = "tiled textures currently require 32 bits per element.";
        return false;
    }
    if (tileMode == 5) {
        constexpr uint32_t kTile = 32;
        const uint32_t tilesPerRow = (width + kTile - 1) / kTile;
        const uint32_t tileX = x / kTile;
        const uint32_t tileY = y / kTile;
        const uint64_t tileIndex =
            static_cast<uint64_t>(tileY) * tilesPerRow + tileX;
        offset = tileIndex * 4096ull +
                 Standard4KB32Offset(x % kTile, y % kTile);
        return true;
    }
    if (tileMode == 9) {
        constexpr uint32_t kTile = 128;
        const uint32_t tilesPerRow = (width + kTile - 1) / kTile;
        const uint32_t tileX = x / kTile;
        const uint32_t tileY = y / kTile;
        const uint64_t tileIndex =
            static_cast<uint64_t>(tileY) * tilesPerRow + tileX;
        offset = tileIndex * 65536ull +
                 Standard64KB32Offset(x % kTile, y % kTile);
        return true;
    }
    error = "unsupported tile mode " + std::to_string(tileMode) + ".";
    return false;
}

bool DetileTexture(const uint8_t* source, size_t sourceSize, uint32_t width,
                   uint32_t height, uint32_t bytesPerPixel, uint32_t tileMode,
                   std::vector<uint8_t>& output, std::string& error) {
    output.clear();
    error.clear();
    if (source == nullptr || width == 0 || height == 0) {
        error = "detile requires a source, width and height.";
        return false;
    }
    if (bytesPerPixel == 0 || bytesPerPixel > 16) {
        error = "detile element size is unsupported.";
        return false;
    }
    if (tileMode != 0 && (bytesPerPixel != 4 || !IsPowerOfTwo(width) ||
                          !IsPowerOfTwo(height))) {
        error = "tiled detile requires 32-bpp power-of-two dimensions.";
        return false;
    }
    const uint64_t outputSize =
        static_cast<uint64_t>(width) * height * bytesPerPixel;
    if (outputSize > 256ull * 1024ull * 1024ull) {
        error = "detile output exceeds the 256 MiB limit.";
        return false;
    }
    output.assign(static_cast<size_t>(outputSize), 0);
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            uint64_t sourceOffset = 0;
            if (!TiledElementOffset(x, y, bytesPerPixel, tileMode, width,
                                    height, sourceOffset, error)) {
                return false;
            }
            if (sourceOffset > sourceSize ||
                sourceSize - sourceOffset < bytesPerPixel) {
                error = "tiled source span is shorter than the surface.";
                return false;
            }
            std::memcpy(output.data() +
                            (static_cast<uint64_t>(y) * width + x) * bytesPerPixel,
                        source + sourceOffset, bytesPerPixel);
        }
    }
    return true;
}

} // namespace Layra::Core::Gpu
