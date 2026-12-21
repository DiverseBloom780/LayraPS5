// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Shared synthetic guest scene. The command packet, shaders, vertices and
// texture are all in guest memory; only the Vulkan device and VideoOut buffer
// are host provided. The geometry is intentionally simple (two full-screen
// quads) so presentation equality can be asserted without a retail asset.

#pragma once

#include "gpu_test_encoding.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <vector>

namespace Layra::GpuTests::GuestScene {

constexpr uint32_t kWidth = 128;
constexpr uint32_t kHeight = 128;

struct Vertex {
    float x;
    float y;
    float u;
    float v;
    uint32_t color;
};
static_assert(sizeof(Vertex) == 20, "guest scene vertex layout");

struct Instance {
    float offsetX;
    float offsetY;
    float scaleX;
    float scaleY;
    float uvOffsetX;
    float uvOffsetY;
    float z;
    uint32_t color;
};
static_assert(sizeof(Instance) == 32, "guest scene instance layout");

struct Addresses {
    uint64_t color = 0;
    uint64_t depth = 0;
    uint64_t vertexShader = 0;
    uint64_t pixelShader = 0;
    uint64_t bufferTable = 0;
    uint64_t attributeTable = 0;
    uint64_t vertexData = 0;
    uint64_t instanceData = 0;
    uint64_t texture = 0;
};

inline uint32_t FloatBits(float value) {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

inline std::vector<Vertex> BuildVertices() {
    return {
        {-1.0f, 1.0f, 0.0f, 0.0f, 0xFFFFFFFFu},
        {1.0f, 1.0f, 1.0f, 0.0f, 0xFFFFFFFFu},
        {1.0f, -1.0f, 1.0f, 1.0f, 0xFFFFFFFFu},
        {-1.0f, 1.0f, 0.0f, 0.0f, 0xFFFFFFFFu},
        {1.0f, -1.0f, 1.0f, 1.0f, 0xFFFFFFFFu},
        {-1.0f, -1.0f, 0.0f, 1.0f, 0xFFFFFFFFu},
    };
}

inline std::vector<Instance> BuildInstances() {
    return {
        {0.0f, 0.0f, 0.5f, 0.5f, 0.5f, 0.0f, 0.5f, 0x80FFFFFFu},
        {0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.9f, 0xFFFFFFFFu},
    };
}

inline std::vector<uint8_t> BuildTexture() {
    return {
        255, 0, 0, 255,   0, 255, 0, 255,
        0, 0, 255, 255,   255, 255, 255, 255,
    };
}

inline std::vector<uint32_t> BuildVertexShader() {
    std::vector<uint32_t> out;
    // v0,v1 = position; v2,v3 = UV; v4..v7 = vertex color; v8,v9 = instance
    // offset; v10,v11 = instance scale; v12,v13 = UV offset; v14 = z;
    // v15..v18 = instance color; v19 = 1.0; v20 = 0.0.
    AppendVop3(out, kOpVMulF32, 21, Vgpr(0), Vgpr(10));
    AppendVop3(out, kOpVAddF32, 0, Vgpr(21), Vgpr(8));
    AppendVop3(out, kOpVMulF32, 21, Vgpr(1), Vgpr(11));
    AppendVop3(out, kOpVAddF32, 1, Vgpr(21), Vgpr(9));
    AppendVop3(out, kOpVAddF32, 2, Vgpr(2), Vgpr(12));
    AppendVop3(out, kOpVAddF32, 3, Vgpr(3), Vgpr(13));
    for (uint32_t component = 0; component < 4; ++component) {
        AppendVop3(out, kOpVMulF32, 15 + component, Vgpr(15 + component),
                   Vgpr(4 + component));
    }
    AppendVop1(out, 0x01, 19, kInlineOne);
    AppendVop1(out, 0x01, 20, kInline0);
    AppendExp(out, 32, 0, 1, 14, 19);
    AppendExp(out, 4, 2, 3, 20, 19);
    AppendExp(out, 5, 15, 16, 17, 18);
    AppendEndProgram(out);
    return out;
}

inline std::vector<uint32_t> BuildPixelShader() {
    std::vector<uint32_t> out;
    for (uint32_t channel = 0; channel < 2; ++channel) {
        AppendVintrp(out, 0, channel, channel, 0, channel);
        AppendVintrp(out, 1, channel, channel, 0, channel);
    }
    for (uint32_t channel = 0; channel < 4; ++channel) {
        const uint32_t dest = 4 + channel;
        AppendVintrp(out, 0, dest, dest, 1, channel);
        AppendVintrp(out, 1, dest, dest, 1, channel);
    }
    AppendMimgSample(out, 0, 8, 0, 8);
    for (uint32_t component = 0; component < 4; ++component) {
        AppendVop3(out, kOpVMulF32, 8 + component, Vgpr(8 + component),
                   Vgpr(4 + component));
    }
    AppendExp(out, 0, 8, 9, 10, 11);
    AppendEndProgram(out);
    return out;
}

inline std::array<uint32_t, 32> BuildBufferTable(const Addresses& addresses,
                                                 uint32_t vertexCount,
                                                 uint32_t instanceCount) {
    std::array<uint32_t, 32> buffers{};
    auto descriptor = [&](uint32_t slot, uint64_t base, uint32_t stride,
                          uint32_t count) {
        buffers[slot * 4 + 0] = static_cast<uint32_t>(base & 0xFFFFFFFFu);
        buffers[slot * 4 + 1] =
            static_cast<uint32_t>((base >> 32) & 0xFFFFu) | (stride << 16);
        buffers[slot * 4 + 2] = count;
        buffers[slot * 4 + 3] = 0;
    };
    descriptor(0, addresses.vertexData, sizeof(Vertex), vertexCount);
    descriptor(1, addresses.instanceData, sizeof(Instance), instanceCount);
    return buffers;
}

inline std::array<uint32_t, 9> BuildAttributeTable() {
    auto attribute = [](uint32_t buffer, uint32_t format, uint32_t offset,
                        uint32_t fetchRate) {
        return (buffer & 0x1Fu) | ((format & 0x1FFu) << 5) |
               ((offset & 0xFFFu) << 14) | ((fetchRate & 1u) << 26);
    };
    const uint32_t attributes[9] = {
        attribute(0, (64u << 2) | 1u, 0, 0),
        attribute(0, (64u << 2) | 1u, 8, 0),
        attribute(0, (56u << 2) | 3u, 16, 0),
        attribute(1, (64u << 2) | 1u, 0, 1),
        attribute(1, (64u << 2) | 1u, 8, 1),
        attribute(1, (64u << 2) | 1u, 16, 1),
        attribute(1, (22u << 2) | 0u, 24, 1),
        attribute(1, (56u << 2) | 3u, 28, 1),
        0x1Fu,
    };
    std::array<uint32_t, 9> result{};
    std::copy(std::begin(attributes), std::end(attributes), result.begin());
    return result;
}

inline std::vector<uint32_t> BuildCommand(const Addresses& addresses) {
    constexpr uint32_t instanceCount = 2;
    constexpr uint32_t vertexCount = 6;
    std::vector<uint32_t> words;
    AppendRegister(words, kOpSetShaderRegister, 0x48,
                   static_cast<uint32_t>(addresses.vertexShader));
    AppendRegister(words, kOpSetShaderRegister, 0x49,
                   static_cast<uint32_t>(addresses.vertexShader >> 32));
    AppendRegister(words, kOpSetShaderRegister, 0x08,
                   static_cast<uint32_t>(addresses.pixelShader));
    AppendRegister(words, kOpSetShaderRegister, 0x09,
                   static_cast<uint32_t>(addresses.pixelShader >> 32));
    AppendRegister(words, kOpSetContextRegister, 0x318,
                   static_cast<uint32_t>(addresses.color));
    AppendRegister(words, kOpSetContextRegister, 0x390,
                   static_cast<uint32_t>(addresses.color >> 32));
    AppendRegister(words, kOpSetContextRegister, 0x31B, 0);
    AppendRegister(words, kOpSetContextRegister, 0x31C, (10u << 2) | (0u << 11));
    AppendRegister(words, kOpSetContextRegister, 0x31D, 0);
    AppendRegister(words, kOpSetContextRegister, 0x3B0,
                   (kWidth << 14) | kHeight);
    AppendRegister(words, kOpSetContextRegister, 0x10F, FloatBits(64.0f));
    AppendRegister(words, kOpSetContextRegister, 0x110, FloatBits(64.0f));
    AppendRegister(words, kOpSetContextRegister, 0x111, FloatBits(64.0f));
    AppendRegister(words, kOpSetContextRegister, 0x112, FloatBits(64.0f));
    AppendRegister(words, kOpSetContextRegister, 0x113, FloatBits(0.5f));
    AppendRegister(words, kOpSetContextRegister, 0x114, FloatBits(0.5f));
    AppendRegister(words, kOpSetContextRegister, 0x0B4, FloatBits(0.0f));
    AppendRegister(words, kOpSetContextRegister, 0x0B5, FloatBits(1.0f));
    AppendRegister(words, kOpSetContextRegister, 0x094, 0u);
    AppendRegister(words, kOpSetContextRegister, 0x095,
                   static_cast<uint32_t>(kWidth) | (static_cast<uint32_t>(kHeight) << 16));
    AppendRegister(words, kOpSetContextRegister, 0x242, 3);

    AppendRegister(words, kOpSetContextRegister, 0x010, 3); // Z32
    AppendRegister(words, kOpSetContextRegister, 0x007,
                   (kWidth - 1u) | ((kHeight - 1u) << 16));
    AppendRegister(words, kOpSetContextRegister, 0x012,
                   static_cast<uint32_t>(addresses.depth));
    AppendRegister(words, kOpSetContextRegister, 0x01A,
                   static_cast<uint32_t>(addresses.depth >> 32));
    AppendRegister(words, kOpSetContextRegister, 0x014,
                   static_cast<uint32_t>(addresses.depth));
    AppendRegister(words, kOpSetContextRegister, 0x01C,
                   static_cast<uint32_t>(addresses.depth >> 32));
    AppendRegister(words, kOpSetContextRegister, 0x00B, FloatBits(1.0f));
    AppendRegister(words, kOpSetContextRegister, 0x00A, 0);
    AppendRegister(words, kOpSetContextRegister, 0x200,
                   (1u << 1) | (1u << 2) | (1u << 4)); // depth test/write, LESS

    const uint32_t blendControl = 1u | (4u << 1) | (5u << 9) | (1u << 14) | (5u << 22);
    AppendRegister(words, kOpSetContextRegister, 0x1E0, blendControl);
    for (uint32_t index = 0; index < 4; ++index) {
        AppendRegister(words, kOpSetContextRegister, 0x105 + index, 0);
    }
    AppendRegister(words, kOpSetContextRegister, 0x08E, 0xFu);

    AppendRegister(words, kOpSetShaderRegister, 0x54,
                   static_cast<uint32_t>(addresses.bufferTable));
    AppendRegister(words, kOpSetShaderRegister, 0x55,
                   static_cast<uint32_t>(addresses.bufferTable >> 32));
    AppendRegister(words, kOpSetShaderRegister, 0x56,
                   static_cast<uint32_t>(addresses.attributeTable));
    AppendRegister(words, kOpSetShaderRegister, 0x57,
                   static_cast<uint32_t>(addresses.attributeTable >> 32));

    uint32_t texture[8] = {};
    texture[0] = static_cast<uint32_t>(addresses.texture >> 8);
    texture[1] = static_cast<uint32_t>((addresses.texture >> 40) & 0xFFu) |
                 (56u << 20) | (2u << 30);
    texture[2] = 2u << 14;
    texture[3] = 9u << 28;
    const uint32_t sampler[4] = {2u | (2u << 3), 0, 0, 0};
    for (uint32_t index = 0; index < 8; ++index) {
        AppendRegister(words, kOpSetShaderRegister, 0x0C + index, texture[index]);
    }
    for (uint32_t index = 0; index < 4; ++index) {
        AppendRegister(words, kOpSetShaderRegister, 0x14 + index, sampler[index]);
    }

    AppendNumInstances(words, instanceCount);
    AppendDraw(words, vertexCount);
    AppendEndOfPipe(words);
    return words;
}

} // namespace Layra::GpuTests::GuestScene
