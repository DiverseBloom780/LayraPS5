// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Acceptance test for the first genuine guest graphics path. The command
// buffer, both shaders and the color target live in guest memory; the only
// host-provided object is the Vulkan device and render target plumbing.

#include "core/memory/virtual_memory.h"
#include "core/gpu/texture/texture_descriptor.h"
#include "core/gpu/vulkan/offscreen_target.h"
#include "core/gpu/vulkan/pipeline_cache.h"
#include "core/gpu/vulkan/texture_upload_cache.h"
#include "core/gpu/vulkan/vulkan_context.h"
#include "gpu/gpu_executor.h"
#include "gpu/gpu_service.h"
#include "gpu_test_encoding.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace Layra::Core::Gpu;
using namespace Layra::GpuTests;
using Layra::Core::Memory::NativeVirtualMemory;
using Layra::Core::Loader::ProgramHeaderFlags;

namespace {

constexpr uint64_t kCommandBuffer = 0x100000;
constexpr uint64_t kVertexShader = 0x110000;
constexpr uint64_t kPixelShader = 0x111000;
constexpr uint64_t kColorTarget = 0x120000;
constexpr uint64_t kIndexBuffer = 0x130000;
constexpr uint32_t kWidth = 64;
constexpr uint32_t kHeight = 64;

constexpr uint64_t kComputeCommand = 0x19A000;
constexpr uint64_t kComputeShader = 0x19B000;
constexpr uint64_t kStateCommand = 0x190000;
constexpr uint64_t kStateVertexShader = 0x140000;
constexpr uint64_t kStatePixelShader = 0x141000;
constexpr uint64_t kBufferTable = 0x142000;
constexpr uint64_t kAttributeTable = 0x143000;
constexpr uint64_t kVertexData = 0x144000;
constexpr uint64_t kInstanceData = 0x145000;
constexpr uint64_t kTextureData = 0x146000;
constexpr uint64_t kStateIndex = 0x147000;
constexpr uint64_t kUniformData = 0x148000;
constexpr uint64_t kStateColor = 0x1B0000;
constexpr uint64_t kStateColor1 = 0x1D0000;
constexpr uint64_t kStateDepth = 0x1C0000;

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

void WriteWords(NativeVirtualMemory& memory, uint64_t address,
                const std::vector<uint32_t>& words) {
    Require(memory.TryWrite(address, reinterpret_cast<const uint8_t*>(words.data()),
                            words.size() * sizeof(uint32_t)),
            "could not write guest words");
}

std::vector<uint32_t> BuildCommandBuffer(bool indexed = false) {
    std::vector<uint32_t> words;
    AppendRegister(words, kOpSetShaderRegister, 0x48,
                   static_cast<uint32_t>(kVertexShader));
    AppendRegister(words, kOpSetShaderRegister, 0x49, 0);
    AppendRegister(words, kOpSetShaderRegister, 0x08,
                   static_cast<uint32_t>(kPixelShader));
    AppendRegister(words, kOpSetShaderRegister, 0x09, 0);
    AppendRegister(words, kOpSetContextRegister, 0x318,
                   static_cast<uint32_t>(kColorTarget));
    AppendRegister(words, kOpSetContextRegister, 0x390, 0);
    AppendRegister(words, kOpSetContextRegister, 0x31B, 0);
    AppendRegister(words, kOpSetContextRegister, 0x31C, 0x28); // 8:8:8:8 UNORM
    AppendRegister(words, kOpSetContextRegister, 0x31D, 0);
    AppendRegister(words, kOpSetContextRegister, 0x3B0,
                   (kWidth << 14) | kHeight);
    if (indexed) {
        AppendIndexType(words, 2); // u8 indices, expanded after guest read
        AppendIndexedDraw(words, kIndexBuffer, 3);
    } else {
        AppendDraw(words, 3);
    }
    AppendEndOfPipe(words);
    return words;
}

void TestGuestTriangle(bool indexed = false) {
    NativeVirtualMemory memory;
    memory.Map(kCommandBuffer, 0x40000, 0, nullptr, 0,
               ProgramHeaderFlags::Read | ProgramHeaderFlags::Write);

    const auto commandWords = BuildCommandBuffer(indexed);
    const auto vertexWords = BuildVertexShader();
    const auto pixelWords = BuildPixelShader();
    WriteWords(memory, kCommandBuffer, commandWords);
    WriteWords(memory, kVertexShader, vertexWords);
    WriteWords(memory, kPixelShader, pixelWords);
    if (indexed) {
        const uint8_t indices[3] = {0, 1, 2};
        Require(memory.TryWrite(kIndexBuffer, indices, sizeof(indices)),
                "could not write the guest index buffer");
    }

    std::vector<uint8_t> initial(kWidth * kHeight * 4, 0xCD);
    Require(memory.TryWrite(kColorTarget, initial.data(), initial.size()),
            "could not initialize the guest color target");

    GpuExecutor executor;
    GpuExecutionResult result;
    std::string error;
    if (!executor.Execute(memory, kCommandBuffer, commandWords.size() * 4,
                          result, error)) {
        if (!result.vulkanAvailable) {
            std::cout << "SKIP: Vulkan device unavailable: " << error << '\n';
            std::exit(77);
        }
        throw std::runtime_error("guest triangle execution failed: " + error);
    }

    Require(result.rendered, "executor did not report a rendered frame");
    Require(result.vertexShaderAddress == kVertexShader, "reported VS address");
    Require(result.pixelShaderAddress == kPixelShader, "reported PS address");
    Require(result.width == kWidth && result.height == kHeight, "reported target extent");
    Require(result.vertexCount == 3, "reported vertex count");
    Require(result.indexed == indexed, "reported draw indexing mode");
    Require(result.indexCount == (indexed ? 3u : 0u), "reported index count");
    Require(!result.deviceName.empty(), "Vulkan device name was not recorded");
    Require(result.commandList.endOfPipe, "end-of-pipe event was not in the command list");

    std::vector<uint8_t> pixels(kWidth * kHeight * 4);
    Require(memory.TryRead(kColorTarget, pixels.data(), pixels.size()),
            "could not read the guest color target");

    auto pixel = [&](uint32_t x, uint32_t y) {
        return &pixels[(static_cast<size_t>(y) * kWidth + x) * 4];
    };
    const uint8_t* center = pixel(kWidth / 2, kHeight / 2);
    // Pixel shader computes 0.25 + 0.5 for red, 0.25 for green, 0.5 for blue.
    Require(center[0] == 191 && center[1] == 64 && center[2] == 127 &&
                center[3] == 255,
            "center pixel did not match the independently calculated shader result: got (" +
                std::to_string(center[0]) + "," + std::to_string(center[1]) + "," +
                std::to_string(center[2]) + "," + std::to_string(center[3]) + ")");
    const uint8_t* corner = pixel(1, 1);
    Require(corner[0] == 0 && corner[1] == 0 && corner[2] == 0 &&
                corner[3] == 255,
            "background pixel was not the render-pass clear color");
    const uint8_t* outside = pixel(kWidth - 1, kHeight - 1);
    Require(outside[0] == 0 && outside[1] == 0 && outside[2] == 0 &&
                outside[3] == 255,
            "bottom-right pixel was not outside the guest triangle");

    std::cout << "PASS: guest AGC/GFX10 " << (indexed ? "indexed " : "")
              << "triangle on " << result.deviceName
              << " VS=0x" << std::hex << result.vertexShaderAddress
              << " PS=0x" << result.pixelShaderAddress << std::dec
              << " center=(" << static_cast<int>(center[0]) << ','
              << static_cast<int>(center[1]) << ','
              << static_cast<int>(center[2]) << ','
              << static_cast<int>(center[3]) << ")\n";
}

struct GuestInstance {
    float offsetX = 0.0f;
    float offsetY = 0.0f;
    float scaleX = 1.0f;
    float scaleY = 1.0f;
    float uvOffsetX = 0.0f;
    float uvOffsetY = 0.0f;
    float z = 0.5f;
    uint32_t color = 0xFFFFFFFFu;
};
static_assert(sizeof(GuestInstance) == 32, "guest instance layout");

constexpr uint32_t kRed = 0xFF0000FFu;
constexpr uint32_t kGreen = 0xFF00FF00u;
constexpr uint32_t kWhite = 0xFFFFFFFFu;
constexpr uint32_t kWhiteHalfAlpha = 0x80FFFFFFu;

void WriteQuad(NativeVirtualMemory& memory, uint64_t address, bool fullScreen) {
    struct Vertex {
        float x, y, u, v;
        uint32_t color;
    };
    const float s = fullScreen ? 1.0f : 0.5f;
    const Vertex quad[4] = {
        {-s, s, 0.0f, 0.0f, kWhite},
        {s, s, 1.0f, 0.0f, kWhite},
        {s, -s, 1.0f, 1.0f, kWhite},
        {-s, -s, 0.0f, 1.0f, kWhite},
    };
    // Vulkan's triangle list consumes three vertices per primitive, so a
    // four-vertex draw would drop the second triangle. Emit six vertices for
    // the non-indexed path; the indexed path addresses the first four.
    const Vertex vertices[6] = {quad[0], quad[1], quad[2],
                                quad[0], quad[2], quad[3]};
    Require(memory.TryWrite(address, reinterpret_cast<const uint8_t*>(vertices),
                            sizeof(vertices)),
            "could not write the guest vertex buffer");
}

/// Two half-screen rectangles: the left is wound one way and the right the
/// opposite way, so one is front-facing and one is back-facing. Each half is
/// two triangles because a single triangle cannot fill a rectangle.
void WriteStencilFaces(NativeVirtualMemory& memory, uint64_t address) {
    struct Vertex {
        float x, y, u, v;
        uint32_t color;
    };
    const Vertex vertices[12] = {
        // Left rectangle: both triangles clockwise in guest clip space.
        {-1.0f, 1.0f, 0.0f, 0.0f, kWhite},
        {0.0f, 1.0f, 0.0f, 0.0f, kWhite},
        {0.0f, -1.0f, 0.0f, 0.0f, kWhite},
        {-1.0f, 1.0f, 0.0f, 0.0f, kWhite},
        {0.0f, -1.0f, 0.0f, 0.0f, kWhite},
        {-1.0f, -1.0f, 0.0f, 0.0f, kWhite},
        // Right rectangle: both triangles counter-clockwise.
        {0.0f, 1.0f, 0.0f, 0.0f, kWhite},
        {1.0f, -1.0f, 0.0f, 0.0f, kWhite},
        {1.0f, 1.0f, 0.0f, 0.0f, kWhite},
        {0.0f, 1.0f, 0.0f, 0.0f, kWhite},
        {0.0f, -1.0f, 0.0f, 0.0f, kWhite},
        {1.0f, -1.0f, 0.0f, 0.0f, kWhite},
    };
    Require(memory.TryWrite(address, reinterpret_cast<const uint8_t*>(vertices),
                            sizeof(vertices)),
            "could not write the guest stencil-face vertices");
}

void WriteInstances(NativeVirtualMemory& memory, uint64_t address,
                    const std::vector<GuestInstance>& instances) {
    Require(memory.TryWrite(address,
                            reinterpret_cast<const uint8_t*>(instances.data()),
                            instances.size() * sizeof(GuestInstance)),
            "could not write the guest instance buffer");
}

void WriteVertexTables(NativeVirtualMemory& memory, uint32_t vertexStride,
                       uint32_t vertexCount, uint32_t instanceCount) {
    uint32_t buffers[8] = {};
    auto writeDescriptor = [&](uint32_t slot, uint64_t base, uint32_t stride,
                               uint32_t count) {
        buffers[slot * 4 + 0] = static_cast<uint32_t>(base & 0xFFFFFFFFu);
        buffers[slot * 4 + 1] =
            static_cast<uint32_t>((base >> 32) & 0xFFFFu) | (stride << 16);
        buffers[slot * 4 + 2] = count;
        buffers[slot * 4 + 3] = 0;
    };
    writeDescriptor(0, kVertexData, vertexStride, vertexCount);
    writeDescriptor(1, kInstanceData, sizeof(GuestInstance), instanceCount);
    Require(memory.TryWrite(kBufferTable,
                            reinterpret_cast<const uint8_t*>(buffers),
                            sizeof(buffers)),
            "could not write the V# table");

    auto attribute = [](uint32_t buffer, uint32_t format, uint32_t offset,
                        uint32_t fetchRate) {
        return (buffer & 0x1Fu) | ((format & 0x1FFu) << 5) |
               ((offset & 0xFFFu) << 14) | ((fetchRate & 1u) << 26);
    };
    // Positions (vec2), UV (vec2), vertex color (RGBA8), then per-instance
    // offset (vec2), scale (vec2), UV offset (vec2), z (float), color (RGBA8).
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
    Require(memory.TryWrite(kAttributeTable,
                            reinterpret_cast<const uint8_t*>(attributes),
                            sizeof(attributes)),
            "could not write the attribute table");
}

std::vector<uint32_t> BuildStateVertexShader() {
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

std::vector<uint32_t> BuildStateColorPixelShader() {
    std::vector<uint32_t> out;
    // The vertex shader already multiplied the vertex colour into the
    // per-instance colour, so pass interpolant 1 through unchanged.
    for (uint32_t channel = 0; channel < 4; ++channel) {
        AppendVintrp(out, 0, channel, channel, 1, channel);
        AppendVintrp(out, 1, channel, channel, 1, channel);
    }
    AppendExp(out, 0, 0, 1, 2, 3);
    AppendEndProgram(out);
    return out;
}

std::vector<uint32_t> BuildMrtPixelShader() {
    std::vector<uint32_t> out;
    // COLOR0 = opaque red, COLOR1 = opaque green. Both are independent guest
    // exports in one fragment shader and one render pass.
    AppendVop1(out, 0x01, 0, kInlineOne);
    AppendVop1(out, 0x01, 1, kInline0);
    AppendVop1(out, 0x01, 2, kInline0);
    AppendVop1(out, 0x01, 3, kInlineOne);
    AppendExp(out, 0, 0, 1, 2, 3);
    AppendVop1(out, 0x01, 4, kInline0);
    AppendVop1(out, 0x01, 5, kInlineOne);
    AppendVop1(out, 0x01, 6, kInline0);
    AppendVop1(out, 0x01, 7, kInlineOne);
    AppendExp(out, 1, 4, 5, 6, 7);
    AppendEndProgram(out);
    return out;
}

std::vector<uint32_t> BuildConstantPixelShader() {
    std::vector<uint32_t> out;
    // A 50% grey source makes CONSTANT_COLOR, MIN and MAX results
    // distinguishable from a fully saturated source.
    AppendVop1(out, 0x01, 0, kInlineHalf);
    AppendVop1(out, 0x01, 1, kInlineHalf);
    AppendVop1(out, 0x01, 2, kInlineHalf);
    AppendVop1(out, 0x01, 3, kInlineHalf);
    AppendExp(out, 0, 0, 1, 2, 3);
    AppendEndProgram(out);
    return out;
}

std::vector<uint32_t> BuildScenePixelShader() {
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

struct StateCommandDesc {
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t colorAddress = kStateColor;
    uint64_t depthAddress = kStateDepth;
    bool indexed = false;
    uint32_t vertexCount = 6;
    uint32_t instanceCount = 1;
    float xScale = 0.0f;
    float xOffset = 0.0f;
    float yScale = 0.0f;
    float yOffset = 0.0f;
    int32_t scissorLeft = 0;
    int32_t scissorTop = 0;
    int32_t scissorRight = -1;
    int32_t scissorBottom = -1;
    bool depth = false;
    bool depthWrite = false;
    bool stencil = false;
    uint32_t stencilReference = 0;
    uint32_t stencilBackReference = 0;
    uint32_t stencilControl = 0; // raw DB_STENCIL_CONTROL six 4-bit ops
    bool stencilBackFaceCompare = false;
    bool blend = false;
    uint32_t targetMask = 0xFu;
    uint32_t blendSourceColor = 4; // SRC_ALPHA
    uint32_t blendDestinationColor = 5; // ONE_MINUS_SRC_ALPHA
    uint32_t blendColorOp = 0;
    uint32_t blendSourceAlpha = 1;
    uint32_t blendDestinationAlpha = 5;
    uint32_t blendAlphaOp = 0;
    float blendConstants[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    uint32_t colorLayout = 10; // GFX10 8_8_8_8 format
    uint32_t colorSwap = 0;    // 0=RGBA, 1=BGRA
    bool texture = false;
    uint32_t textureFormat = 56;
    bool textureBgra = false;
    bool uniform = false;
    bool uniformNull = false;
};

uint32_t FloatBits(float value) {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

std::vector<uint32_t> BuildStateCommand(const StateCommandDesc& desc) {
    std::vector<uint32_t> words;
    const uint64_t textureAddress = kTextureData;
    AppendRegister(words, kOpSetShaderRegister, 0x48,
                   static_cast<uint32_t>(kStateVertexShader));
    AppendRegister(words, kOpSetShaderRegister, 0x49, 0);
    AppendRegister(words, kOpSetShaderRegister, 0x08,
                   static_cast<uint32_t>(kStatePixelShader));
    AppendRegister(words, kOpSetShaderRegister, 0x09, 0);
    AppendRegister(words, kOpSetContextRegister, 0x318,
                   static_cast<uint32_t>(desc.colorAddress));
    AppendRegister(words, kOpSetContextRegister, 0x390, 0);
    AppendRegister(words, kOpSetContextRegister, 0x31B, 0);
    AppendRegister(words, kOpSetContextRegister, 0x31C,
                   (desc.colorLayout << 2) | (desc.colorSwap << 11));
    AppendRegister(words, kOpSetContextRegister, 0x31D, 0);
    AppendRegister(words, kOpSetContextRegister, 0x3B0,
                   (desc.width << 14) | desc.height);
    AppendRegister(words, kOpSetContextRegister, 0x10F, FloatBits(desc.xScale));
    AppendRegister(words, kOpSetContextRegister, 0x110, FloatBits(desc.xOffset));
    AppendRegister(words, kOpSetContextRegister, 0x111, FloatBits(desc.yScale));
    AppendRegister(words, kOpSetContextRegister, 0x112, FloatBits(desc.yOffset));
    AppendRegister(words, kOpSetContextRegister, 0x113, FloatBits(0.5f));
    AppendRegister(words, kOpSetContextRegister, 0x114, FloatBits(0.5f));
    AppendRegister(words, kOpSetContextRegister, 0x0B4, FloatBits(0.0f));
    AppendRegister(words, kOpSetContextRegister, 0x0B5, FloatBits(1.0f));
    const int32_t right = desc.scissorRight < 0
        ? static_cast<int32_t>(desc.width) : desc.scissorRight;
    const int32_t bottom = desc.scissorBottom < 0
        ? static_cast<int32_t>(desc.height) : desc.scissorBottom;
    AppendRegister(words, kOpSetContextRegister, 0x094,
                   static_cast<uint32_t>(desc.scissorLeft) |
                       (static_cast<uint32_t>(desc.scissorTop) << 16));
    AppendRegister(words, kOpSetContextRegister, 0x095,
                   static_cast<uint32_t>(right) |
                       (static_cast<uint32_t>(bottom) << 16));
    AppendRegister(words, kOpSetContextRegister, 0x242, 3);

    if (desc.depth || desc.stencil) {
        AppendRegister(words, kOpSetContextRegister, 0x010, 3); // Z32
        AppendRegister(words, kOpSetContextRegister, 0x007,
                       (desc.width - 1u) | ((desc.height - 1u) << 16));
        AppendRegister(words, kOpSetContextRegister, 0x012,
                       static_cast<uint32_t>(desc.depthAddress));
        AppendRegister(words, kOpSetContextRegister, 0x01A, 0);
        AppendRegister(words, kOpSetContextRegister, 0x014,
                       static_cast<uint32_t>(desc.depthAddress));
        AppendRegister(words, kOpSetContextRegister, 0x01C, 0);
        AppendRegister(words, kOpSetContextRegister, 0x00B, FloatBits(1.0f));
        AppendRegister(words, kOpSetContextRegister, 0x00A, 0);
        uint32_t control = 0;
        if (desc.depth) {
            control |= 0x2u; // depth test
            if (desc.depthWrite) control |= 0x4u;
            control |= 1u << 4; // LESS
        }
        if (desc.stencil) {
            control |= 0x1u;
            control |= (desc.stencilControl != 0 ? 7u : 2u) << 8;
            if (desc.stencilBackFaceCompare) {
                control |= 0x80u;
                control |= 7u << 20; // back-face compare ALWAYS
            }
        }
        AppendRegister(words, kOpSetContextRegister, 0x200, control);
        AppendRegister(words, kOpSetContextRegister, 0x10B,
                       desc.stencilControl);
        AppendRegister(words, kOpSetContextRegister, 0x10C,
                       (desc.stencilReference & 0xFFu) | (0xFFu << 8) |
                           (0xFFu << 16));
        AppendRegister(words, kOpSetContextRegister, 0x10D,
                       (desc.stencilBackReference & 0xFFu) | (0xFFu << 8) |
                           (0xFFu << 16));
    }
    if (desc.blend) {
        const uint32_t blendControl =
            1u | ((desc.blendSourceColor & 0x1Fu) << 1) |
            ((desc.blendColorOp & 0x7u) << 6) |
            ((desc.blendDestinationColor & 0x1Fu) << 9) |
            ((desc.blendSourceAlpha & 0x1Fu) << 14) |
            ((desc.blendAlphaOp & 0x7u) << 19) |
            ((desc.blendDestinationAlpha & 0x1Fu) << 22);
        AppendRegister(words, kOpSetContextRegister, 0x1E0, blendControl);
        for (uint32_t index = 0; index < 4; ++index) {
            AppendRegister(words, kOpSetContextRegister, 0x105 + index,
                           FloatBits(desc.blendConstants[index]));
        }
        AppendRegister(words, kOpSetContextRegister, 0x08E, desc.targetMask);
    } else if (desc.targetMask != 0xFu) {
        AppendRegister(words, kOpSetContextRegister, 0x08E, desc.targetMask);
    }

    AppendRegister(words, kOpSetShaderRegister, 0x54,
                   static_cast<uint32_t>(kBufferTable));
    AppendRegister(words, kOpSetShaderRegister, 0x55, 0);
    AppendRegister(words, kOpSetShaderRegister, 0x56,
                   static_cast<uint32_t>(kAttributeTable));
    AppendRegister(words, kOpSetShaderRegister, 0x57, 0);

    if (desc.uniform) {
        uint32_t descriptor[4] = {};
        if (!desc.uniformNull) {
            descriptor[0] = static_cast<uint32_t>(kUniformData);
            descriptor[2] = 16; // raw byte size when stride is zero
        }
        for (uint32_t index = 0; index < 4; ++index) {
            AppendRegister(words, kOpSetShaderRegister, 0x00C + index,
                           descriptor[index]);
        }
    }

    if (desc.texture) {
        uint32_t texture[8] = {};
        // T# base addresses are in 256-byte units; the low 32 address bits
        // live in word 0 and the remaining high byte in word 1.
        texture[0] = static_cast<uint32_t>(textureAddress >> 8);
        texture[1] = static_cast<uint32_t>((textureAddress >> 40) & 0xFFu) |
                     (desc.textureFormat << 20) | (2u << 30);
        texture[2] = 2u << 14;
        texture[3] = (desc.textureBgra ? 0xF2Eu : 0u) | (9u << 28);
        const uint32_t sampler[4] = {2u | (2u << 3), 0, 0, 0};
        for (uint32_t index = 0; index < 8; ++index) {
            AppendRegister(words, kOpSetShaderRegister, 0x0C + index,
                           texture[index]);
        }
        for (uint32_t index = 0; index < 4; ++index) {
            AppendRegister(words, kOpSetShaderRegister, 0x14 + index,
                           sampler[index]);
        }
    }

    AppendNumInstances(words, desc.instanceCount);
    if (desc.indexed) {
        AppendIndexType(words, 2); // 8-bit indices, expanded by the executor
        AppendIndexedDraw(words, kStateIndex, 6);
    } else {
        AppendDraw(words, desc.vertexCount);
    }
    AppendEndOfPipe(words);
    return words;
}

struct StateRun {
    std::vector<uint8_t> pixels;
    std::vector<uint32_t> depth;
    std::vector<uint8_t> stencil;
    GpuExecutionResult result;
};

StateRun RunStateFixture(NativeVirtualMemory& memory, const StateCommandDesc& desc,
                         const std::vector<uint32_t>& command) {
    WriteWords(memory, kStateCommand, command);
    const size_t colorBytes = static_cast<size_t>(desc.width) * desc.height * 4;
    std::vector<uint8_t> initial(colorBytes, 0xCD);
    Require(memory.TryWrite(desc.colorAddress, initial.data(), initial.size()),
            "could not initialize the guest color target");
    if (desc.depth || desc.stencil) {
        Require(memory.TryWrite(desc.depthAddress, initial.data(), initial.size()),
                "could not initialize the guest depth target");
    }
    GpuExecutor executor;
    StateRun run;
    std::string error;
    if (!executor.Execute(memory, kStateCommand, command.size() * 4, run.result,
                          error)) {
        if (!run.result.vulkanAvailable) {
            std::cout << "SKIP: Vulkan device unavailable: " << error << '\n';
            std::exit(77);
        }
        throw std::runtime_error("guest state execution failed: " + error);
    }
    run.pixels.resize(colorBytes);
    Require(memory.TryRead(desc.colorAddress, run.pixels.data(), run.pixels.size()),
            "could not read the guest color target");
    if (desc.depth || desc.stencil) {
        run.depth.resize(static_cast<size_t>(desc.width) * desc.height);
        Require(memory.TryRead(desc.depthAddress,
                               reinterpret_cast<uint8_t*>(run.depth.data()),
                               run.depth.size() * sizeof(uint32_t)),
                "could not read the guest depth target");
    }
    return run;
}

/// Prepared-path variant used when the test needs access to a target aspect
/// that is not written back to guest memory (stencil).
StateRun RunStateFixturePrepared(NativeVirtualMemory& memory,
                                 const StateCommandDesc& desc,
                                 const std::vector<uint32_t>& command) {
    WriteWords(memory, kStateCommand, command);
    const size_t colorBytes = static_cast<size_t>(desc.width) * desc.height * 4;
    std::vector<uint8_t> initial(colorBytes, 0xCD);
    Require(memory.TryWrite(desc.colorAddress, initial.data(), initial.size()),
            "could not initialize the prepared guest color target");
    if (desc.depth || desc.stencil) {
        Require(memory.TryWrite(desc.depthAddress, initial.data(), initial.size()),
                "could not initialize the prepared guest depth target");
    }
    std::string error;
    auto context = VulkanContext::Create(error);
    if (!context) {
        std::cout << "SKIP: Vulkan device unavailable: " << error << '\n';
        std::exit(77);
    }
    AgcCommandProcessor processor(memory);
    AgcCommandList commandList;
    Require(processor.Process(kStateCommand, command.size() * 4, commandList, error),
            "prepared command processing failed: " + error);
    AgcColorTarget colorTarget;
    Require(GpuExecutor::ValidateGraphicsCommand(commandList, colorTarget, error),
            "prepared validation failed: " + error);
    const VkFormat depthFormat = static_cast<VkFormat>(
        GpuExecutor::DepthFormat(commandList.state));
    const VkFormat colorFormat = static_cast<VkFormat>(
        GpuExecutor::ColorFormat(colorTarget));
    auto target = OffscreenTarget::Create(
        context->PhysicalDevice(), context->Device(), desc.width, desc.height,
        colorFormat, depthFormat, error);
    Require(target != nullptr, "prepared target creation failed: " + error);
    auto pipelines = PipelineCache::Create(
        context->Device(), target->RenderPass(), target->Extent(), depthFormat,
        error);
    Require(pipelines != nullptr, "prepared pipeline creation failed: " + error);
    auto textureCache = TextureUploadCache::Create(*context, 64, 128ull * 1024ull * 1024ull,
                                                  error);
    Require(textureCache != nullptr, "prepared texture-cache creation failed: " + error);
    StateRun run;
    GpuExecutor executor;
    Require(executor.ExecutePrepared(memory, commandList, *context, *target,
                                     *pipelines, run.result, error, {}, textureCache.get()),
            "prepared state execution failed: " + error);
    std::vector<uint8_t> stencilValues;
    const auto stencil = target->ReadStencil(*context, stencilValues);
    Require(stencil.Succeeded(), "prepared stencil readback failed: " + stencil.error);
    run.stencil = std::move(stencilValues);
    run.pixels.resize(colorBytes);
    Require(memory.TryRead(desc.colorAddress, run.pixels.data(), run.pixels.size()),
            "could not read the prepared guest color target");
    if (desc.depth) {
        run.depth.resize(static_cast<size_t>(desc.width) * desc.height);
        Require(memory.TryRead(desc.depthAddress,
                               reinterpret_cast<uint8_t*>(run.depth.data()),
                               run.depth.size() * sizeof(uint32_t)),
                "could not read the prepared guest depth target");
    }
    return run;
}

const uint8_t* PixelAt(const StateRun& run, uint32_t width, uint32_t x,
                       uint32_t y) {
    return &run.pixels[(static_cast<size_t>(y) * width + x) * 4];
}

void RequirePixel(const uint8_t* pixel, uint32_t r, uint32_t g, uint32_t b,
                  uint32_t a, const std::string& what) {
    Require(pixel[0] == r && pixel[1] == g && pixel[2] == b && pixel[3] == a,
            what + ": got (" + std::to_string(pixel[0]) + "," +
                std::to_string(pixel[1]) + "," + std::to_string(pixel[2]) +
                "," + std::to_string(pixel[3]) + ")");
}

uint32_t Crc32(const uint8_t* data, size_t size) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

void AppendPngU32(std::vector<uint8_t>& out, uint32_t value) {
    out.push_back(static_cast<uint8_t>(value >> 24));
    out.push_back(static_cast<uint8_t>(value >> 16));
    out.push_back(static_cast<uint8_t>(value >> 8));
    out.push_back(static_cast<uint8_t>(value));
}

void AppendPngChunk(std::vector<uint8_t>& png, const char type[4],
                    const std::vector<uint8_t>& data) {
    AppendPngU32(png, static_cast<uint32_t>(data.size()));
    const size_t typeStart = png.size();
    png.insert(png.end(), type, type + 4);
    png.insert(png.end(), data.begin(), data.end());
    AppendPngU32(png, Crc32(png.data() + typeStart, data.size() + 4));
}

void WritePng(const std::filesystem::path& path, uint32_t width,
              uint32_t height, const std::vector<uint8_t>& rgba) {
    Require(rgba.size() == static_cast<size_t>(width) * height * 4,
            "PNG source pixel count does not match its extent");
    std::vector<uint8_t> rows;
    rows.reserve(static_cast<size_t>(height) * (width * 4 + 1));
    for (uint32_t y = 0; y < height; ++y) {
        rows.push_back(0);
        const uint8_t* row = rgba.data() + static_cast<size_t>(y) * width * 4;
        rows.insert(rows.end(), row, row + width * 4);
    }
    std::vector<uint8_t> zlib = {0x78, 0x01};
    size_t offset = 0;
    while (offset < rows.size()) {
        const size_t block = std::min<size_t>(65535, rows.size() - offset);
        const bool final = offset + block == rows.size();
        zlib.push_back(final ? 1 : 0);
        zlib.push_back(static_cast<uint8_t>(block));
        zlib.push_back(static_cast<uint8_t>(block >> 8));
        const uint16_t nlen = static_cast<uint16_t>(~block);
        zlib.push_back(static_cast<uint8_t>(nlen));
        zlib.push_back(static_cast<uint8_t>(nlen >> 8));
        zlib.insert(zlib.end(), rows.begin() + static_cast<ptrdiff_t>(offset),
                    rows.begin() + static_cast<ptrdiff_t>(offset + block));
        offset += block;
    }
    uint32_t a = 1;
    uint32_t b = 0;
    for (const uint8_t byte : rows) {
        a = (a + byte) % 65521;
        b = (b + a) % 65521;
    }
    AppendPngU32(zlib, (b << 16) | a);
    std::vector<uint8_t> png = {0x89, 0x50, 0x4E, 0x47,
                                0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<uint8_t> ihdr;
    for (int shift = 24; shift >= 0; shift -= 8) {
        ihdr.push_back(static_cast<uint8_t>(width >> shift));
    }
    for (int shift = 24; shift >= 0; shift -= 8) {
        ihdr.push_back(static_cast<uint8_t>(height >> shift));
    }
    ihdr.insert(ihdr.end(), {8, 6, 0, 0, 0});
    AppendPngChunk(png, "IHDR", ihdr);
    AppendPngChunk(png, "IDAT", zlib);
    AppendPngChunk(png, "IEND", {});
    std::filesystem::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    Require(file.is_open(), "could not create PNG " + path.string());
    file.write(reinterpret_cast<const char*>(png.data()),
               static_cast<std::streamsize>(png.size()));
    Require(file.good(), "could not write PNG " + path.string());
}

void MapStateMemory(NativeVirtualMemory& memory) {
    memory.Map(0x100000, 0x200000, 0, nullptr, 0,
               ProgramHeaderFlags::Read | ProgramHeaderFlags::Write);
}

void TestGuestVertexFetch(bool indexed) {
    NativeVirtualMemory memory;
    MapStateMemory(memory);
    WriteWords(memory, kStateVertexShader, BuildStateVertexShader());
    WriteWords(memory, kStatePixelShader, BuildStateColorPixelShader());
    WriteQuad(memory, kVertexData, false);
    WriteInstances(memory, kInstanceData, {
        {-0.5f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.5f, kRed},
        {0.5f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.5f, kGreen},
    });
    WriteVertexTables(memory, 20, 6, 2);
    if (indexed) {
        const uint8_t indices[6] = {0, 1, 2, 0, 2, 3};
        Require(memory.TryWrite(kStateIndex, indices, sizeof(indices)),
                "could not write state indices");
    }
    StateCommandDesc desc;
    desc.width = 96;
    desc.height = 96;
    desc.xScale = 48.0f;
    desc.xOffset = 48.0f;
    desc.yScale = 48.0f;
    desc.yOffset = 48.0f;
    desc.instanceCount = 2;
    desc.indexed = indexed;
    const auto run = RunStateFixture(memory, desc, BuildStateCommand(desc));
    Require(run.result.instanceCount == 2, "instance count was not reported");
    RequirePixel(PixelAt(run, 96, 24, 48), 255, 0, 0, 255,
                 "left instanced quad");
    RequirePixel(PixelAt(run, 96, 72, 48), 0, 255, 0, 255,
                 "right instanced quad");
    RequirePixel(PixelAt(run, 96, 48, 88), 0, 0, 0, 255,
                 "outside both instanced quads");
    std::cout << "PASS: guest vertex fetch " << (indexed ? "indexed " : "")
              << "two-instance quads on " << run.result.deviceName << '\n';
}

void TestGuestViewportScissor() {
    NativeVirtualMemory memory;
    MapStateMemory(memory);
    WriteWords(memory, kStateVertexShader, BuildStateVertexShader());
    WriteWords(memory, kStatePixelShader, BuildStateColorPixelShader());
    WriteQuad(memory, kVertexData, true);
    WriteInstances(memory, kInstanceData,
                   {{0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.5f, kWhite}});
    WriteVertexTables(memory, 20, 6, 1);
    StateCommandDesc desc;
    desc.width = 96;
    desc.height = 96;
    desc.xScale = 24.0f;
    desc.xOffset = 24.0f;
    desc.yScale = 48.0f;
    desc.yOffset = 48.0f;
    desc.scissorLeft = 16;
    desc.scissorTop = 16;
    desc.scissorRight = 40;
    desc.scissorBottom = 40;
    const auto run = RunStateFixture(memory, desc, BuildStateCommand(desc));
    RequirePixel(PixelAt(run, 96, 24, 24), 255, 255, 255, 255,
                 "inside viewport and scissor");
    RequirePixel(PixelAt(run, 96, 44, 24), 0, 0, 0, 255,
                 "inside viewport but outside scissor");
    RequirePixel(PixelAt(run, 96, 60, 24), 0, 0, 0, 255,
                 "outside the guest viewport");
    RequirePixel(PixelAt(run, 96, 24, 44), 0, 0, 0, 255,
                 "below the guest scissor");
    std::cout << "PASS: guest viewport/scissor clipping on "
              << run.result.deviceName << '\n';
}

void TestGuestColorMask() {
    NativeVirtualMemory memory;
    MapStateMemory(memory);
    WriteWords(memory, kStateVertexShader, BuildStateVertexShader());
    WriteWords(memory, kStatePixelShader, BuildStateColorPixelShader());
    WriteQuad(memory, kVertexData, true);
    WriteInstances(memory, kInstanceData,
                   {{0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.5f, kWhite}});
    WriteVertexTables(memory, 20, 6, 1);
    StateCommandDesc desc;
    desc.width = 64;
    desc.height = 64;
    desc.xScale = 32.0f;
    desc.xOffset = 32.0f;
    desc.yScale = 32.0f;
    desc.yOffset = 32.0f;
    desc.targetMask = 0x5; // R and B only
    const auto run = RunStateFixture(memory, desc, BuildStateCommand(desc));
    RequirePixel(PixelAt(run, 64, 32, 32), 255, 0, 255, 255,
                 "CB_TARGET_MASK did not preserve the green channel");
    std::cout << "PASS: guest CB_TARGET_MASK write mask on "
              << run.result.deviceName << '\n';
}

void TestGuestDepthBlendScene() {
    NativeVirtualMemory memory;
    MapStateMemory(memory);
    WriteWords(memory, kStateVertexShader, BuildStateVertexShader());
    WriteWords(memory, kStatePixelShader, BuildScenePixelShader());
    WriteQuad(memory, kVertexData, true);
    WriteInstances(memory, kInstanceData, {
        {0.0f, 0.0f, 0.5f, 0.5f, 0.5f, 0.0f, 0.5f, kWhiteHalfAlpha},
        {0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.9f, kWhite},
    });
    WriteVertexTables(memory, 20, 6, 2);
    const uint8_t texture[16] = {
        255, 0, 0, 255,   0, 255, 0, 255,
        0, 0, 255, 255,   255, 255, 255, 255,
    };
    Require(memory.TryWrite(kTextureData, texture, sizeof(texture)),
            "could not write the guest texture");
    StateCommandDesc desc;
    desc.width = 128;
    desc.height = 128;
    desc.xScale = 64.0f;
    desc.xOffset = 64.0f;
    desc.yScale = 64.0f;
    desc.yOffset = 64.0f;
    desc.instanceCount = 2;
    desc.depth = true;
    desc.depthWrite = true;
    desc.blend = true;
    desc.texture = true;
    const auto run = RunStateFixture(memory, desc, BuildStateCommand(desc));
    Require(run.result.textureCount == 1, "the scene did not report its texture");
    Require(run.result.depthTested, "the scene did not report depth testing");
    Require(run.result.blended, "the scene did not report blending");
    RequirePixel(PixelAt(run, 128, 16, 16), 255, 0, 0, 255,
                 "far textured quad (red texel)");
    RequirePixel(PixelAt(run, 128, 112, 16), 0, 255, 0, 255,
                 "far textured quad (green texel)");
    // Near instance is drawn first at z=0.5 with 50% alpha; the far instance is
    // drawn second at z=0.9. The blended pixel also proves the far draw failed
    // the depth test: without depth it would have overwritten the near quad.
    // The near instance is drawn first (z=0.5, 50% alpha) and the far instance
    // second (z=0.9). At this pixel the near texel is white and the far texel
    // would be blue; 50% white over the black clear gives (128,128,128), so a
    // blue channel of 255 would prove the far draw incorrectly passed depth.
    RequirePixel(PixelAt(run, 128, 48, 80), 128, 128, 128, 255,
                 "near alpha-blended texel over the clear");
    const float nearDepth = [&]() {
        uint32_t bits = run.depth[static_cast<size_t>(64) * 128 + 64];
        float value = 0.0f;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    }();
    const float farDepth = [&]() {
        uint32_t bits = run.depth[static_cast<size_t>(16) * 128 + 16];
        float value = 0.0f;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    }();
    Require(nearDepth < farDepth - 0.1f,
            "guest depth readback did not order the near quad in front");
    // Reverse submission order: the far quad is drawn first and the near quad
    // second. The near pixel must still win, proving the result does not depend
    // on the fixture's original near-first ordering.
    WriteInstances(memory, kInstanceData, {
        {0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.9f, kWhite},
        {0.0f, 0.0f, 0.5f, 0.5f, 0.5f, 0.0f, 0.5f, kWhiteHalfAlpha},
    });
    const auto reversed = RunStateFixture(memory, desc, BuildStateCommand(desc));
    // The near quad blends 50% white over the far blue texel, so the blue
    // channel stays 255. A near quad that failed the depth test would leave
    // (0,0,255), and a near quad rejected by stencil would leave it too.
    RequirePixel(PixelAt(reversed, 128, 48, 80), 128, 128, 255, 255,
                 "near alpha-blended texel with far drawn first");
    RequirePixel(PixelAt(reversed, 128, 16, 16), 255, 0, 0, 255,
                 "far textured quad with far drawn first");

    const auto pngPath = std::filesystem::absolute(
        std::filesystem::path("artifacts") / "guest_scene_e2e.png");
    WritePng(pngPath, 128, 128, run.pixels);
    std::cout << "PASS: guest textured depth/blend scene on "
              << run.result.deviceName << " depth near=" << nearDepth
              << " far=" << farDepth << " png=" << pngPath.string() << '\n';
}

void TestGuestStencil() {
    NativeVirtualMemory memory;
    MapStateMemory(memory);
    WriteWords(memory, kStateVertexShader, BuildStateVertexShader());
    WriteWords(memory, kStatePixelShader, BuildStateColorPixelShader());
    WriteQuad(memory, kVertexData, true);
    WriteInstances(memory, kInstanceData,
                   {{0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.5f, kWhite}});
    WriteVertexTables(memory, 20, 6, 1);
    StateCommandDesc desc;
    desc.width = 64;
    desc.height = 64;
    desc.xScale = 32.0f;
    desc.xOffset = 32.0f;
    desc.yScale = 32.0f;
    desc.yOffset = 32.0f;
    desc.stencil = true;
    desc.stencilReference = 0;
    const auto pass = RunStateFixture(memory, desc, BuildStateCommand(desc));
    RequirePixel(PixelAt(pass, 64, 32, 32), 255, 255, 255, 255,
                 "stencil EQUAL reference 0 against clear 0");
    desc.stencilReference = 1;
    const auto fail = RunStateFixture(memory, desc, BuildStateCommand(desc));
    RequirePixel(PixelAt(fail, 64, 32, 32), 0, 0, 0, 255,
                 "stencil EQUAL reference 1 against clear 0");

    AgcDepthState z32;
    z32.valid = true;
    z32.information = 3;
    AgcStencilState combined;
    combined.enabled = true;
    Require(GpuExecutor::UsesCombinedDepthStencil(z32, combined),
            "Z32 depth with stencil did not select the combined D32S8 format");
    combined.enabled = false;
    Require(!GpuExecutor::UsesCombinedDepthStencil(z32, combined),
            "Z32 depth without stencil incorrectly selected D32S8");

    // Depth writeback to a combined target is rejected by name, not silently
    // written with packed depth/stencil bytes.
    StateCommandDesc rejected = desc;
    rejected.depth = true;
    rejected.depthWrite = true;
    const auto rejectedCommand = BuildStateCommand(rejected);
    WriteWords(memory, kStateCommand, rejectedCommand);
    GpuExecutor executor;
    GpuExecutionResult rejectedResult;
    std::string rejectedError;
    Require(!executor.Execute(memory, kStateCommand, rejectedCommand.size() * 4,
                              rejectedResult, rejectedError),
            "combined depth/stencil depth writeback was accepted");
    Require(rejectedError.find("combined depth/stencil") != std::string::npos,
            "combined depth/stencil rejection did not name the limitation: " +
                rejectedError);
    std::cout << "PASS: guest stencil compare accept/reject on "
              << pass.result.deviceName << '\n';
}

void TestGuestStencilFacesAndRegion() {
    NativeVirtualMemory memory;
    MapStateMemory(memory);
    WriteWords(memory, kStateVertexShader, BuildStateVertexShader());
    WriteWords(memory, kStatePixelShader, BuildStateColorPixelShader());
    WriteStencilFaces(memory, kVertexData);
    WriteInstances(memory, kInstanceData,
                   {{0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.5f, kWhite}});
    WriteVertexTables(memory, 20, 12, 1);

    StateCommandDesc desc;
    desc.width = 64;
    desc.height = 64;
    desc.xScale = 32.0f;
    desc.xOffset = 32.0f;
    desc.yScale = 32.0f;
    desc.yOffset = 32.0f;
    desc.vertexCount = 12;
    desc.stencil = true;
    desc.stencilControl = (2u << 4) | (2u << 16); // front/back PASS = REPLACE
    desc.stencilReference = 1;
    desc.stencilBackReference = 2;
    desc.stencilBackFaceCompare = true;
    const auto both = RunStateFixturePrepared(memory, desc, BuildStateCommand(desc));
    Require(both.stencil.size() == 64u * 64u, "stencil readback extent mismatch");
    const uint8_t left = both.stencil[static_cast<size_t>(32) * 64 + 8];
    const uint8_t right = both.stencil[static_cast<size_t>(32) * 64 + 56];
    Require((left == 1 && right == 2) || (left == 2 && right == 1),
            "front/back stencil operations did not write their distinct references (left=" +
                std::to_string(left) + " right=" + std::to_string(right) + ")");
    Require(left != right, "front and back stencil passes produced the same value");
    RequirePixel(PixelAt(both, 64, 8, 32), 255, 255, 255, 255,
                 "left half-screen stencil triangle");
    RequirePixel(PixelAt(both, 64, 56, 32), 255, 255, 255, 255,
                 "right half-screen stencil triangle");

    // The same front/back state with a half-screen scissor proves stencil writes
    // are confined to the rasterized region rather than the whole target.
    StateCommandDesc half = desc;
    half.scissorRight = 32;
    const auto clipped = RunStateFixturePrepared(memory, half, BuildStateCommand(half));
    Require(clipped.stencil[static_cast<size_t>(32) * 64 + 8] != 0,
            "half-screen stencil scissor did not write the left region");
    Require(clipped.stencil[static_cast<size_t>(32) * 64 + 56] == 0,
            "half-screen stencil scissor wrote outside its region");
    std::cout << "PASS: guest front/back stencil and half-screen region\n";
}

std::vector<uint32_t> BuildRgb32VertexShader() {
    std::vector<uint32_t> out;
    // Attribute 0 is R32G32B32_FLOAT: v0/v1 position, v2 unused Z.
    // Attribute 1 is R8G8B8A8_UNORM colour: v3..v6.
    AppendVop1(out, 0x01, 14, kInlineHalf);
    AppendVop1(out, 0x01, 19, kInlineOne);
    AppendExp(out, 32, 0, 1, 14, 19);
    AppendExp(out, 5, 3, 4, 5, 6);
    AppendEndProgram(out);
    return out;
}

void WriteRgb32VertexTables(NativeVirtualMemory& memory) {
    uint32_t buffers[8] = {};
    buffers[0] = static_cast<uint32_t>(kVertexData);
    buffers[1] = static_cast<uint32_t>((kVertexData >> 32) & 0xFFFFu) |
                 (16u << 16);
    buffers[2] = 6;
    Require(memory.TryWrite(kBufferTable, reinterpret_cast<const uint8_t*>(buffers),
                            sizeof(buffers)),
            "could not write the RGB32 V# table");
    auto attribute = [](uint32_t buffer, uint32_t format, uint32_t offset) {
        return (buffer & 0x1Fu) | ((format & 0x1FFu) << 5) |
               ((offset & 0xFFFu) << 14);
    };
    const uint32_t attributes[3] = {
        attribute(0, (74u << 2) | 2u, 0),  // R32G32B32_FLOAT, 3 components
        attribute(0, (56u << 2) | 3u, 12), // R8G8B8A8_UNORM, 4 components
        0x1Fu,
    };
    Require(memory.TryWrite(kAttributeTable,
                            reinterpret_cast<const uint8_t*>(attributes),
                            sizeof(attributes)),
            "could not write the RGB32 attribute table");
}

void WriteRgb32Quad(NativeVirtualMemory& memory, uint64_t address) {
    struct Vertex {
        float x, y, z;
        uint32_t color;
    };
    const Vertex quad[4] = {
        {-0.5f, 0.5f, 0.0f, kWhite},
        {0.5f, 0.5f, 0.0f, kWhite},
        {0.5f, -0.5f, 0.0f, kWhite},
        {-0.5f, -0.5f, 0.0f, kWhite},
    };
    const Vertex vertices[6] = {quad[0], quad[1], quad[2],
                                quad[0], quad[2], quad[3]};
    Require(memory.TryWrite(address, reinterpret_cast<const uint8_t*>(vertices),
                            sizeof(vertices)),
            "could not write the RGB32 vertex buffer");
}

void TestGuestRgb32VertexAttribute() {
    NativeVirtualMemory memory;
    MapStateMemory(memory);
    WriteWords(memory, kStateVertexShader, BuildRgb32VertexShader());
    WriteWords(memory, kStatePixelShader, BuildStateColorPixelShader());
    WriteRgb32Quad(memory, kVertexData);
    WriteRgb32VertexTables(memory);
    StateCommandDesc desc;
    desc.width = 64;
    desc.height = 64;
    desc.xScale = 32.0f;
    desc.xOffset = 32.0f;
    desc.yScale = 32.0f;
    desc.yOffset = 32.0f;
    desc.vertexCount = 6;
    const auto run = RunStateFixture(memory, desc, BuildStateCommand(desc));
    RequirePixel(PixelAt(run, 64, 32, 32), 255, 255, 255, 255,
                 "R32G32B32_FLOAT vertex attribute quad");
    RequirePixel(PixelAt(run, 64, 2, 2), 0, 0, 0, 255,
                 "R32G32B32_FLOAT background");
    std::cout << "PASS: guest R32G32B32_FLOAT vertex attribute on "
              << run.result.deviceName << '\n';
}

void TestGuestBgraTarget() {
    NativeVirtualMemory memory;
    MapStateMemory(memory);
    WriteWords(memory, kStateVertexShader, BuildStateVertexShader());
    WriteWords(memory, kStatePixelShader, BuildStateColorPixelShader());
    WriteQuad(memory, kVertexData, true);
    // Guest color bytes are R=10,G=20,B=30,A=255. A non-white colour is
    // required to distinguish BGRA byte order from RGBA.
    WriteInstances(memory, kInstanceData,
                   {{0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.5f, 0xFF1E140Au}});
    WriteVertexTables(memory, 20, 6, 1);
    StateCommandDesc desc;
    desc.width = 64;
    desc.height = 64;
    desc.xScale = 32.0f;
    desc.xOffset = 32.0f;
    desc.yScale = 32.0f;
    desc.yOffset = 32.0f;
    desc.colorSwap = 1; // GFX10 COMP_SWAP=SWAP_ALT (BGRA bytes)
    const auto run = RunStateFixture(memory, desc, BuildStateCommand(desc));
    Require(run.result.colorFormat == 44 /* VK_FORMAT_B8G8R8A8_UNORM */,
            "BGRA guest target did not select the BGRA Vulkan format");
    // The shader writes logical RGBA (10,20,30,255). A BGRA target stores those
    // bytes as B,G,R,A, which is the guest's declared layout.
    RequirePixel(PixelAt(run, 64, 32, 32), 30, 20, 10, 255,
                 "BGRA target byte order");
    StateCommandDesc bad = desc;
    bad.colorSwap = 2; // unsupported component swap
    const auto badCommand = BuildStateCommand(bad);
    WriteWords(memory, kStateCommand, badCommand);
    GpuExecutor rejectedExecutor;
    GpuExecutionResult rejected;
    std::string rejectedError;
    Require(!rejectedExecutor.Execute(memory, kStateCommand,
                                      badCommand.size() * 4, rejected,
                                      rejectedError) &&
                rejectedError.find("RGBA/BGRA") != std::string::npos,
            "unsupported color component swap was not rejected by name: " +
                rejectedError);
    std::cout << "PASS: guest BGRA8 color target on " << run.result.deviceName << '\n';
}

void TestGuestBgraTexture() {
    NativeVirtualMemory memory;
    MapStateMemory(memory);
    WriteWords(memory, kStateVertexShader, BuildStateVertexShader());
    WriteWords(memory, kStatePixelShader, BuildScenePixelShader());
    WriteQuad(memory, kVertexData, true);
    WriteInstances(memory, kInstanceData,
                   {{0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.5f, kWhite}});
    WriteVertexTables(memory, 20, 6, 1);
    const uint8_t bgra[16] = {
        10, 20, 30, 255,  10, 20, 30, 255,
        10, 20, 30, 255,  10, 20, 30, 255,
    };
    Require(memory.TryWrite(kTextureData, bgra, sizeof(bgra)),
            "could not write the BGRA texture");
    StateCommandDesc desc;
    desc.width = 64;
    desc.height = 64;
    desc.xScale = 32.0f;
    desc.xOffset = 32.0f;
    desc.yScale = 32.0f;
    desc.yOffset = 32.0f;
    desc.texture = true;
    desc.textureBgra = true;
    const auto run = RunStateFixture(memory, desc, BuildStateCommand(desc));
    // Guest bytes are B=10,G=20,R=30. The shader samples logical RGB, so its
    // output is R=30,G=20,B=10 in the RGBA colour target.
    RequirePixel(PixelAt(run, 64, 32, 32), 30, 20, 10, 255,
                 "BGRA8 texture sampling byte order");
    std::cout << "PASS: guest BGRA8 texture on " << run.result.deviceName << '\n';
}

void TestGuestBlendFactorsAndOps() {
    NativeVirtualMemory memory;
    MapStateMemory(memory);
    WriteWords(memory, kStateVertexShader, BuildStateVertexShader());
    WriteWords(memory, kStatePixelShader, BuildConstantPixelShader());
    WriteQuad(memory, kVertexData, true);
    WriteInstances(memory, kInstanceData,
                   {{0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.5f, kWhite}});
    WriteVertexTables(memory, 20, 6, 1);

    StateCommandDesc constant;
    constant.width = 64;
    constant.height = 64;
    constant.xScale = 32.0f;
    constant.xOffset = 32.0f;
    constant.yScale = 32.0f;
    constant.yOffset = 32.0f;
    constant.blend = true;
    constant.blendSourceColor = 11; // CONSTANT_COLOR
    constant.blendDestinationColor = 0;
    constant.blendSourceAlpha = 1;
    constant.blendDestinationAlpha = 0;
    constant.blendConstants[0] = 0.25f;
    constant.blendConstants[1] = 0.5f;
    constant.blendConstants[2] = 0.75f;
    constant.blendConstants[3] = 1.0f;
    const auto constantRun = RunStateFixture(memory, constant,
                                             BuildStateCommand(constant));
    const uint8_t* constantPixel = PixelAt(constantRun, 64, 32, 32);
    Require(std::abs(constantPixel[0] - 32) <= 1 &&
                std::abs(constantPixel[1] - 64) <= 1 &&
                std::abs(constantPixel[2] - 96) <= 1 &&
                std::abs(constantPixel[3] - 128) <= 1,
            "constant blend factor produced the wrong colour");

    StateCommandDesc maximum = constant;
    maximum.blendSourceColor = 1; // ONE
    maximum.blendDestinationColor = 1; // ONE
    maximum.blendSourceAlpha = 1;
    maximum.blendDestinationAlpha = 1;
    maximum.blendColorOp = 3; // MAX
    maximum.blendAlphaOp = 3;
    const auto maxRun = RunStateFixture(memory, maximum, BuildStateCommand(maximum));
    const uint8_t* maxPixel = PixelAt(maxRun, 64, 32, 32);
    // 0.5 UNORM may quantize to either 127 or 128 across drivers.
    Require(std::abs(maxPixel[0] - 128) <= 1 &&
                std::abs(maxPixel[1] - 128) <= 1 &&
                std::abs(maxPixel[2] - 128) <= 1 && maxPixel[3] == 255,
            "MAX blend operation");

    StateCommandDesc minimum = maximum;
    minimum.blendColorOp = 2; // MIN
    minimum.blendAlphaOp = 2;
    const auto minRun = RunStateFixture(memory, minimum, BuildStateCommand(minimum));
    const uint8_t* minPixel = PixelAt(minRun, 64, 32, 32);
    Require(minPixel[0] == 0 && minPixel[1] == 0 && minPixel[2] == 0 &&
                std::abs(minPixel[3] - 128) <= 1,
            "MIN blend operation");

    StateCommandDesc badFactor = constant;
    badFactor.blendSourceColor = 15; // dual-source SRC1 factor is not modelled
    const auto badFactorRun = [&]() {
        const auto badCommand = BuildStateCommand(badFactor);
        WriteWords(memory, kStateCommand, badCommand);
        GpuExecutor executor;
        GpuExecutionResult failedResult;
        std::string error;
        Require(!executor.Execute(memory, kStateCommand, badCommand.size() * 4,
                                  failedResult, error),
                "unsupported blend factor was accepted");
        return error;
    }();
    Require(badFactorRun.find("blend factor") != std::string::npos,
            "unsupported blend factor was not rejected by name: " + badFactorRun);

    StateCommandDesc badOp = constant;
    badOp.blendColorOp = 5;
    const auto badOpCommand = BuildStateCommand(badOp);
    WriteWords(memory, kStateCommand, badOpCommand);
    GpuExecutor executor;
    GpuExecutionResult badResult;
    std::string badError;
    Require(!executor.Execute(memory, kStateCommand, badOpCommand.size() * 4,
                              badResult, badError),
            "unsupported blend op was accepted");
    Require(badError.find("blend function") != std::string::npos,
            "unsupported blend op was not rejected by name: " + badError);
    std::cout << "PASS: guest blend factors/ops including constant/MIN/MAX\n";
}

void TestTextureUploadCache() {
    NativeVirtualMemory memory;
    MapStateMemory(memory);
    WriteWords(memory, kStateVertexShader, BuildStateVertexShader());
    WriteWords(memory, kStatePixelShader, BuildScenePixelShader());
    WriteQuad(memory, kVertexData, true);
    WriteInstances(memory, kInstanceData,
                   {{0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.5f, kWhite}});
    WriteVertexTables(memory, 20, 6, 1);
    const uint8_t texture[16] = {
        255, 0, 0, 255,   0, 255, 0, 255,
        0, 0, 255, 255,   255, 255, 255, 255,
    };
    Require(memory.TryWrite(kTextureData, texture, sizeof(texture)),
            "could not write the cache test texture");
    StateCommandDesc desc;
    desc.width = 64;
    desc.height = 64;
    desc.xScale = 32.0f;
    desc.xOffset = 32.0f;
    desc.yScale = 32.0f;
    desc.yOffset = 32.0f;
    desc.texture = true;
    const auto command = BuildStateCommand(desc);
    WriteWords(memory, kStateCommand, command);

    std::string error;
    auto context = VulkanContext::Create(error);
    if (!context) {
        std::cout << "SKIP: Vulkan device unavailable: " << error << '\n';
        std::exit(77);
    }
    AgcCommandProcessor processor(memory);
    AgcCommandList commandList;
    Require(processor.Process(kStateCommand, command.size() * 4, commandList, error),
            "cache test command processing failed: " + error);
    AgcColorTarget colorTarget;
    Require(GpuExecutor::ValidateGraphicsCommand(commandList, colorTarget, error),
            "cache test validation failed: " + error);
    auto target = OffscreenTarget::Create(
        context->PhysicalDevice(), context->Device(), desc.width, desc.height,
        VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_UNDEFINED, error);
    Require(target != nullptr, "cache test target creation failed: " + error);
    auto pipelines = PipelineCache::Create(context->Device(), target->RenderPass(),
                                           target->Extent(), error);
    Require(pipelines != nullptr, "cache test pipeline creation failed: " + error);
    auto cache = TextureUploadCache::Create(*context, 8, 16ull * 1024ull * 1024ull, error);
    Require(cache != nullptr, "cache test cache creation failed: " + error);
    GpuExecutor executor;
    GpuExecutionResult first;
    Require(executor.ExecutePrepared(memory, commandList, *context, *target,
                                     *pipelines, first, error, {}, cache.get()),
            "first cache test submission failed: " + error);
    Require(first.textureCacheMisses == 1 && first.textureCacheHits == 0,
            "first texture upload was not a cache miss");
    GpuExecutionResult second;
    Require(executor.ExecutePrepared(memory, commandList, *context, *target,
                                     *pipelines, second, error, {}, cache.get()),
            "second cache test submission failed: " + error);
    Require(second.textureCacheHits >= 1 && second.textureCacheMisses == 1,
            "unchanged guest texture did not hit the upload cache");
    const uint8_t mutation[16] = {
        1, 2, 3, 255,   4, 5, 6, 255,
        7, 8, 9, 255,   10, 11, 12, 255,
    };
    Require(memory.TryWrite(kTextureData, mutation, sizeof(mutation)),
            "could not mutate the cache test texture");
    GpuExecutionResult third;
    Require(executor.ExecutePrepared(memory, commandList, *context, *target,
                                     *pipelines, third, error, {}, cache.get()),
            "mutated cache test submission failed: " + error);
    Require(third.textureCacheMisses == 2,
            "guest texture mutation did not invalidate the content hash");
    const auto stats = cache->Stats();
    Require(stats.residentEntries == 1 && stats.uploads == 2,
            "texture cache upload accounting was incorrect");
    cache->Invalidate(kTextureData);
    Require(cache->Stats().residentEntries == 0,
            "texture cache descriptor invalidation did not release the entry");
    cache->Trim();
    cache->Clear();
    std::cout << "PASS: guest texture upload cache descriptor/content hash\n";
}

void TestGuestTextureFormats() {
    uint32_t words[8] = {};
    words[0] = static_cast<uint32_t>(kTextureData >> 8);
    words[1] = static_cast<uint32_t>((kTextureData >> 40) & 0xFFu) |
               (56u << 20) | (2u << 30);
    words[2] = 2u << 14;
    words[3] = 0xF2Eu | (9u << 28);
    AgcTextureDescriptor descriptor;
    std::string error;
    Require(DecodeTextureDescriptor(words, descriptor, error) &&
                descriptor.format == 56 && descriptor.width == 2 &&
                descriptor.height == 2 && descriptor.bgraSwap,
            "BGRA8 DST_SEL texture descriptor was not decoded: " + error);
    AgcTextureFormatInfo info;
    Require(LookupTextureFormat(56, info, error) &&
                std::string(info.name) == "R8G8B8A8_UNORM" &&
                info.bytesPerPixel == 4,
            "RGBA8 texture format was not named");
    Require(LookupTextureFormat(1, info, error) &&
                std::string(info.name) == "R8_UNORM",
            "R8 texture format was not named");
    Require(!LookupTextureFormat(999, info, error) &&
                error.find("999") != std::string::npos,
            "unsupported texture format was not rejected by name");
    // The T# format field is nine bits, so use the largest representable
    // unsupported value rather than a value the field would truncate.
    words[1] = static_cast<uint32_t>((kTextureData >> 40) & 0xFFu) |
               (500u << 20) | (2u << 30);
    Require(!DecodeTextureDescriptor(words, descriptor, error) &&
                error.find("500") != std::string::npos,
            "unsupported T# format was not rejected by name");
    std::cout << "PASS: guest texture format names/rejections\n";
}

void TestStandardTileDetile() {
    auto standard4 = [](uint32_t x, uint32_t y) {
        return ((y << 4) & 0x70u) ^ ((y << 5) & 0x100u) ^
               ((y << 6) & 0x400u) ^ ((x << 2) & 0x00Cu) ^
               ((x << 5) & 0x080u) ^ ((x << 6) & 0x200u) ^
               ((x << 7) & 0x800u);
    };
    auto standard64 = [](uint32_t x, uint32_t y) {
        const uint32_t xd =
            (((x << 2) & 0x0Cu) ^ ((x << 5) & 0x80u) ^ ((x << 6) & 0x200u) ^
             ((x << 7) & 0x800u) ^ ((x << 8) & 0x2000u) ^
             ((x << 9) & 0x8000u)) >> 2;
        const uint32_t yd =
            (((y << 4) & 0x70u) ^ ((y << 5) & 0x100u) ^ ((y << 6) & 0x400u) ^
             ((y << 7) & 0x1000u) ^ ((y << 8) & 0x4000u)) >> 2;
        return (xd + yd) * 4u;
    };

    constexpr uint32_t w4 = 32;
    std::vector<uint8_t> linear4(w4 * w4 * 4);
    for (uint32_t y = 0; y < w4; ++y) {
        for (uint32_t x = 0; x < w4; ++x) {
            uint8_t* pixel = &linear4[(static_cast<size_t>(y) * w4 + x) * 4];
            pixel[0] = static_cast<uint8_t>(x);
            pixel[1] = static_cast<uint8_t>(y);
            pixel[2] = static_cast<uint8_t>(x ^ y);
            pixel[3] = 255;
        }
    }
    std::vector<uint8_t> tiled4(linear4.size());
    for (uint32_t y = 0; y < w4; ++y) {
        for (uint32_t x = 0; x < w4; ++x) {
            std::memcpy(&tiled4[standard4(x, y)],
                        &linear4[(static_cast<size_t>(y) * w4 + x) * 4], 4);
        }
    }
    std::vector<uint8_t> out4;
    std::string error;
    Require(DetileTexture(tiled4.data(), tiled4.size(), w4, w4, 4, 5, out4,
                          error),
            "4KB detile failed: " + error);
    Require(out4 == linear4, "4KB detile did not reproduce the linear fixture");

    constexpr uint32_t w64 = 128;
    std::vector<uint8_t> linear64(w64 * w64 * 4);
    for (uint32_t y = 0; y < w64; ++y) {
        for (uint32_t x = 0; x < w64; ++x) {
            uint8_t* pixel = &linear64[(static_cast<size_t>(y) * w64 + x) * 4];
            pixel[0] = static_cast<uint8_t>(x);
            pixel[1] = static_cast<uint8_t>(y);
            pixel[2] = static_cast<uint8_t>(x ^ y);
            pixel[3] = 255;
        }
    }
    std::vector<uint8_t> tiled64(linear64.size());
    for (uint32_t y = 0; y < w64; ++y) {
        for (uint32_t x = 0; x < w64; ++x) {
            std::memcpy(&tiled64[standard64(x, y)],
                        &linear64[(static_cast<size_t>(y) * w64 + x) * 4], 4);
        }
    }
    std::vector<uint8_t> out64;
    Require(DetileTexture(tiled64.data(), tiled64.size(), w64, w64, 4, 9, out64,
                          error),
            "64KB detile failed: " + error);
    Require(out64 == linear64, "64KB detile did not reproduce the linear fixture");
    std::cout << "PASS: Standard4KB/Standard64KB 32-bpp detile fixtures\n";
}

void TestGuestUniformBuffer() {
    NativeVirtualMemory memory;
    MapStateMemory(memory);

    WriteWords(memory, kStateVertexShader, BuildVertexShader());
    WriteWords(memory, kStatePixelShader, BuildUniformPixelShader());
    WriteQuad(memory, kVertexData, false);
    WriteVertexTables(memory, 20, 3, 1);
    const float color[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    Require(memory.TryWrite(kUniformData,
                            reinterpret_cast<const uint8_t*>(color),
                            sizeof(color)),
            "could not write the guest uniform buffer");

    StateCommandDesc desc;
    desc.width = 64;
    desc.height = 64;
    desc.vertexCount = 3;
    desc.xScale = 32.0f;
    desc.xOffset = 32.0f;
    desc.yScale = 32.0f;
    desc.yOffset = 32.0f;
    desc.uniform = true;
    const auto run = RunStateFixture(memory, desc, BuildStateCommand(desc));
    const uint8_t* center = PixelAt(run, 64, 32, 32);
    Require(std::abs(center[0] - 64) <= 1 &&
                std::abs(center[1] - 128) <= 1 &&
                std::abs(center[2] - 191) <= 1 && center[3] == 255,
            "uniform-buffer pixel did not match the independent 0.25/0.5/0.75/1.0 result: got (" +
                std::to_string(center[0]) + "," + std::to_string(center[1]) +
                "," + std::to_string(center[2]) + "," +
                std::to_string(center[3]) + ")");

    desc.uniformNull = true;
    const auto nullCommand = BuildStateCommand(desc);
    WriteWords(memory, kStateCommand, nullCommand);
    GpuExecutor executor;
    GpuExecutionResult rejectedResult;
    std::string rejected;
    Require(!executor.Execute(memory, kStateCommand, nullCommand.size() * 4,
                              rejectedResult, rejected),
            "null uniform-buffer V# was not rejected");
    Require(rejected.find("null base address") != std::string::npos,
            "null uniform-buffer V# lost its named diagnostic: " + rejected);

    desc.uniformNull = false;
    StateCommandDesc shortDesc = desc;
    shortDesc.uniform = true;
    WriteWords(memory, kUniformData + 0x1000, {0x3F800000u});
    uint32_t shortSharp[4] = {static_cast<uint32_t>(kUniformData + 0x1000),
                              0, 4, 0};
    auto shortCommand = BuildStateCommand(shortDesc);
    // Replace the descriptor written by BuildStateCommand with a four-byte V#.
    const auto descriptorBase = std::find(shortCommand.begin(), shortCommand.end(),
                                          static_cast<uint32_t>(kUniformData));
    Require(descriptorBase != shortCommand.end(),
            "uniform descriptor packet was not found");
    const size_t descriptorWord = static_cast<size_t>(
        descriptorBase - shortCommand.begin());
    for (uint32_t index = 0; index < 4; ++index) {
        shortCommand[descriptorWord + index * 3u] = shortSharp[index];
    }
    WriteWords(memory, kStateCommand, shortCommand);
    Require(!executor.Execute(memory, kStateCommand, shortCommand.size() * 4,
                              rejectedResult, rejected),
            "undersized uniform-buffer V# was not rejected");
    Require(rejected.find("smaller than the shader") != std::string::npos,
            "undersized uniform-buffer V# lost its named diagnostic: " + rejected);

    std::cout << "PASS: guest uniform buffer V# with S_LOAD_DWORDX4 on "
              << run.result.deviceName << '\n';
}

void TestGuestMrt() {
    NativeVirtualMemory memory;
    MapStateMemory(memory);
    WriteWords(memory, kStateVertexShader, BuildVertexShader());
    WriteWords(memory, kStatePixelShader, BuildMrtPixelShader());
    WriteVertexTables(memory, 20, 3, 1);

    StateCommandDesc desc;
    desc.width = 64;
    desc.height = 64;
    desc.colorAddress = kStateColor;
    desc.vertexCount = 3;
    desc.xScale = 32.0f;
    desc.xOffset = 32.0f;
    desc.yScale = 32.0f;
    desc.yOffset = 32.0f;
    auto command = BuildStateCommand(desc);
    std::vector<uint32_t> color1;
    AppendRegister(color1, kOpSetContextRegister, 0x326,
                   static_cast<uint32_t>(kStateColor1));
    AppendRegister(color1, kOpSetContextRegister, 0x398, 0);
    AppendRegister(color1, kOpSetContextRegister, 0x32A, 0x28);
    AppendRegister(color1, kOpSetContextRegister, 0x3B8,
                   (64u << 14) | 64u);
    Require(command.size() >= 6, "state command is too short for MRT insertion");
    command.insert(command.end() - 6, color1.begin(), color1.end());
    WriteWords(memory, kStateCommand, command);
    std::vector<uint8_t> initial(64u * 64u * 4u, 0xCD);
    Require(memory.TryWrite(kStateColor, initial.data(), initial.size()),
            "could not initialize COLOR0");
    Require(memory.TryWrite(kStateColor1, initial.data(), initial.size()),
            "could not initialize COLOR1");

    GpuExecutor executor;
    GpuExecutionResult result;
    std::string error;
    if (!executor.Execute(memory, kStateCommand, command.size() * 4, result,
                          error)) {
        if (!result.vulkanAvailable) {
            std::cout << "SKIP: Vulkan device unavailable: " << error << '\n';
            std::exit(77);
        }
        throw std::runtime_error("guest MRT execution failed: " + error);
    }
    Require(result.commandList.ColorAttachmentCount() == 2,
            "guest MRT did not decode two active color targets");
    std::vector<uint8_t> pixels0(initial.size());
    std::vector<uint8_t> pixels1(initial.size());
    Require(memory.TryRead(kStateColor, pixels0.data(), pixels0.size()),
            "could not read COLOR0");
    Require(memory.TryRead(kStateColor1, pixels1.data(), pixels1.size()),
            "could not read COLOR1");
    const uint8_t* center0 = &pixels0[(32u * 64u + 32u) * 4u];
    const uint8_t* center1 = &pixels1[(32u * 64u + 32u) * 4u];
    Require(center0[0] == 255 && center0[1] == 0 && center0[2] == 0 &&
                center0[3] == 255,
            "MRT COLOR0 did not receive the red export");
    Require(center1[0] == 0 && center1[1] == 255 && center1[2] == 0 &&
                center1[3] == 255,
            "MRT COLOR1 did not receive the green export");
    // The runtime service is the production submission path. It must build a
    // two-attachment target itself and honor the per-attachment CB_TARGET_MASK.
    Require(memory.TryWrite(kStateColor, initial.data(), initial.size()),
            "could not reset COLOR0 for the service submission");
    Require(memory.TryWrite(kStateColor1, initial.data(), initial.size()),
            "could not reset COLOR1 for the service submission");
    desc.targetMask = 0x00F0; // COLOR0 disabled, COLOR1 RGBA
    auto serviceCommand = BuildStateCommand(desc);
    std::vector<uint32_t> serviceColor1;
    AppendRegister(serviceColor1, kOpSetContextRegister, 0x326,
                   static_cast<uint32_t>(kStateColor1));
    AppendRegister(serviceColor1, kOpSetContextRegister, 0x398, 0);
    AppendRegister(serviceColor1, kOpSetContextRegister, 0x32A, 0x28);
    AppendRegister(serviceColor1, kOpSetContextRegister, 0x3B8,
                   (64u << 14) | 64u);
    Require(serviceCommand.size() >= 6,
            "service state command is too short for MRT insertion");
    serviceCommand.insert(serviceCommand.end() - 6, serviceColor1.begin(),
                          serviceColor1.end());
    WriteWords(memory, kStateCommand, serviceCommand);
    GpuExecutionResult directMasked;
    std::string directMaskedError;
    Require(executor.Execute(memory, kStateCommand, serviceCommand.size() * 4,
                             directMasked, directMaskedError),
            "direct masked MRT execution failed: " + directMaskedError);
    Require(directMasked.commandList.state.blend.writeMasks[0] == 0x0u &&
                directMasked.commandList.state.blend.writeMasks[1] == 0xFu,
            "direct masked MRT lost the per-target mask");
    Require(memory.TryWrite(kStateColor, initial.data(), initial.size()) &&
                memory.TryWrite(kStateColor1, initial.data(), initial.size()),
            "could not reset MRT outputs after the direct mask check");
    GraphicsService service(memory);
    service.OnRunStart();
    GpuExecutionResult serviceResult;
    std::string serviceError;
    Require(service.Submit({{kStateCommand, serviceCommand.size() * 4}},
                           serviceResult, serviceError),
            "service MRT submission failed: " + serviceError);
    Require(serviceResult.commandList.ColorAttachmentCount() == 2,
            "service MRT submission lost its second attachment");
    Require(serviceResult.commandList.state.blend.writeMasks[0] == 0x0u &&
                serviceResult.commandList.state.blend.writeMasks[1] == 0xFu,
            "service MRT command did not preserve the per-target mask: " +
                std::to_string(serviceResult.commandList.state.blend.writeMasks[0]) +
                "/" +
                std::to_string(serviceResult.commandList.state.blend.writeMasks[1]));
    Require(memory.TryRead(kStateColor, pixels0.data(), pixels0.size()) &&
                memory.TryRead(kStateColor1, pixels1.data(), pixels1.size()),
            "could not read service MRT outputs");
    Require(pixels0[(32u * 64u + 32u) * 4u] == 0 &&
                pixels0[(32u * 64u + 32u) * 4u + 1] == 0 &&
                pixels0[(32u * 64u + 32u) * 4u + 2] == 0 &&
                pixels0[(32u * 64u + 32u) * 4u + 3] == 255,
            "service MRT did not leave masked COLOR0 at the clear color");
    Require(pixels1[(32u * 64u + 32u) * 4u] == 0 &&
                pixels1[(32u * 64u + 32u) * 4u + 1] == 255 &&
                pixels1[(32u * 64u + 32u) * 4u + 2] == 0 &&
                pixels1[(32u * 64u + 32u) * 4u + 3] == 255,
            "service MRT COLOR1 did not receive the green export: " +
                std::to_string(pixels1[(32u * 64u + 32u) * 4u]) + "," +
                std::to_string(pixels1[(32u * 64u + 32u) * 4u + 1]) + "," +
                std::to_string(pixels1[(32u * 64u + 32u) * 4u + 2]) + "," +
                std::to_string(pixels1[(32u * 64u + 32u) * 4u + 3]));
    const auto serviceStats = service.GetStats();
    Require(serviceStats.successfulSubmissions == 1 && !serviceStats.faulted,
            "service MRT was not counted as one successful submission");
    service.OnRunEnd();
    std::cout << "PASS: guest MRT two color attachments on " << result.deviceName
              << " (executor + service, per-target mask)\n";
}

std::vector<uint32_t> BuildSingleDwordComputeShader() {
    std::vector<uint32_t> out;
    AppendVop1Literal(out, 0x01, 1, 0x3E800000u); // v1 = 0.25
    AppendBufferStoreDword(out, 1, 0);
    AppendEndProgram(out);
    return out;
}

void TestGuestCompute() {
    NativeVirtualMemory memory;
    MapStateMemory(memory);

    WriteWords(memory, kComputeShader, BuildComputeShader());
    std::vector<uint8_t> zeroOutput(16, 0);
    Require(memory.TryWrite(kUniformData, zeroOutput.data(), zeroOutput.size()),
            "could not initialize the compute output buffer");
    const uint32_t vsharp[4] = {
        static_cast<uint32_t>(kUniformData), 0, 16, 0};
    auto buildCommand = [&](uint32_t x, uint32_t y, uint32_t z,
                            const uint32_t (&descriptor)[4]) {
        std::vector<uint32_t> command;
        AppendRegister(command, kOpSetShaderRegister, 0x00C,
                       static_cast<uint32_t>(kComputeShader));
        AppendRegister(command, kOpSetShaderRegister, 0x00D, 0);
        for (uint32_t index = 0; index < 4; ++index) {
            AppendRegister(command, kOpSetShaderRegister, 0x040 + index,
                           descriptor[index]);
        }
        AppendDispatch(command, x, y, z);
        AppendEndOfPipe(command);
        return command;
    };

    auto command = buildCommand(1, 1, 1, vsharp);
    WriteWords(memory, kComputeCommand, command);
    GpuExecutor executor;
    GpuExecutionResult result;
    std::string error;
    if (!executor.Execute(memory, kComputeCommand, command.size() * 4, result,
                          error)) {
        if (!result.vulkanAvailable) {
            std::cout << "SKIP: Vulkan device unavailable: " << error << '\n';
            std::exit(77);
        }
        throw std::runtime_error("guest compute execution failed: " + error);
    }
    Require(result.dispatched, "compute result did not report a dispatch");
    Require(result.computeShaderAddress == kComputeShader,
            "compute shader address was not reported");
    Require(result.dispatchGroups[0] == 1 && result.dispatchGroups[1] == 1 &&
                result.dispatchGroups[2] == 1,
            "compute dispatch dimensions were not reported");
    Require(result.storageBytes == 16, "compute storage size was not reported");
    uint32_t output[4]{};
    Require(memory.TryRead(kUniformData, reinterpret_cast<uint8_t*>(output),
                           sizeof(output)),
            "could not read the compute output buffer");
    Require(output[0] == 0x3E800000u && output[1] == 0x3F000000u &&
                output[2] == 0x3F400000u && output[3] == 0x3F800000u,
            "compute output did not match the independent 0.25/0.5/0.75/1.0 words");

    // Invalid dispatch dimensions are rejected before any Vulkan work.
    auto badDimensions = buildCommand(0, 1, 1, vsharp);
    WriteWords(memory, kComputeCommand, badDimensions);
    GpuExecutionResult rejectedResult;
    std::string rejected;
    Require(!executor.Execute(memory, kComputeCommand, badDimensions.size() * 4,
                              rejectedResult, rejected),
            "zero compute dispatch dimension was not rejected");
    Require(rejected.find("dispatch dimension") != std::string::npos,
            "zero compute dispatch dimension lost its diagnostic: " + rejected);

    // A typed V# is not a valid raw storage descriptor.
    uint32_t typedSharp[4] = {static_cast<uint32_t>(kUniformData), 0, 16,
                              1u << 12};
    auto typedCommand = buildCommand(1, 1, 1, typedSharp);
    WriteWords(memory, kComputeCommand, typedCommand);
    Require(!executor.Execute(memory, kComputeCommand, typedCommand.size() * 4,
                              rejectedResult, rejected),
            "typed compute storage V# was not rejected");
    Require(rejected.find("Compute storage buffer") != std::string::npos,
            "typed compute storage V# lost its named diagnostic: " + rejected);

    // An unmapped output range is rejected before dispatch.
    uint32_t unmappedSharp[4] = {0x500000, 0, 16, 0};
    auto unmappedCommand = buildCommand(1, 1, 1, unmappedSharp);
    WriteWords(memory, kComputeCommand, unmappedCommand);
    Require(!executor.Execute(memory, kComputeCommand, unmappedCommand.size() * 4,
                              rejectedResult, rejected),
            "unmapped compute storage buffer was not rejected");
    Require(rejected.find("not readable") != std::string::npos,
            "unmapped compute storage buffer lost its named diagnostic: " + rejected);

    // Unsupported shader words are rejected by the guest decoder.
    WriteWords(memory, kComputeShader, {0xC0C00000u});
    WriteWords(memory, kComputeCommand, command);
    Require(!executor.Execute(memory, kComputeCommand, command.size() * 4,
                              rejectedResult, rejected),
            "unsupported compute shader opcode was not rejected");
    Require(rejected.find("Unsupported GCN") != std::string::npos,
            "unsupported compute shader opcode lost its diagnostic: " + rejected);
    WriteWords(memory, kComputeShader, BuildComputeShader());

    // A shader that writes only dword 0 must not copy back the untouched tail
    // of its declared V# range.
    WriteWords(memory, kComputeShader, BuildSingleDwordComputeShader());
    std::vector<uint8_t> guardedOutput(16, 0xAA);
    Require(memory.TryWrite(kUniformData, guardedOutput.data(),
                            guardedOutput.size()),
            "could not initialize the compute guard bytes");
    GpuExecutionResult guardedResult;
    std::string guardedError;
    Require(executor.Execute(memory, kComputeCommand, command.size() * 4,
                              guardedResult, guardedError),
            "single-store compute execution failed: " + guardedError);
    uint32_t guardedWords[4]{};
    Require(memory.TryRead(kUniformData,
                            reinterpret_cast<uint8_t*>(guardedWords),
                            sizeof(guardedWords)),
            "could not read the guarded compute output");
    Require(guardedWords[0] == 0x3E800000u &&
                guardedWords[1] == 0xAAAAAAAAu &&
                guardedWords[2] == 0xAAAAAAAAu &&
                guardedWords[3] == 0xAAAAAAAAu,
            "compute writeback changed guest dwords the shader never stored");
    WriteWords(memory, kComputeShader, BuildComputeShader());

    // The runtime service must route a dispatch through the same device.
    Require(memory.TryWrite(kUniformData, zeroOutput.data(), zeroOutput.size()),
            "could not reset the compute output buffer");
    GraphicsService service(memory);
    service.OnRunStart();
    GpuExecutionResult serviceResult;
    std::string serviceError;
    Require(service.Submit({{kComputeCommand, command.size() * 4}},
                           serviceResult, serviceError),
            "service compute submission failed: " + serviceError);
    uint32_t serviceOutput[4]{};
    Require(memory.TryRead(kUniformData,
                           reinterpret_cast<uint8_t*>(serviceOutput),
                           sizeof(serviceOutput)),
            "could not read the service compute output buffer");
    Require(serviceOutput[0] == 0x3E800000u && serviceOutput[1] == 0x3F000000u &&
                serviceOutput[2] == 0x3F400000u &&
                serviceOutput[3] == 0x3F800000u,
            "service compute output did not match the independent shader result");
    const auto serviceStats = service.GetStats();
    Require(serviceStats.successfulSubmissions == 1 && !serviceStats.faulted,
            "service compute was not counted as one successful submission");
    service.OnRunEnd();

    // Graphics consumes the compute-written buffer as its UBO and saves a frame.
    WriteWords(memory, kStateVertexShader, BuildVertexShader());
    WriteWords(memory, kStatePixelShader, BuildUniformPixelShader());
    WriteQuad(memory, kVertexData, false);
    WriteVertexTables(memory, 20, 3, 1);
    StateCommandDesc desc;
    desc.width = 64;
    desc.height = 64;
    desc.vertexCount = 3;
    desc.xScale = 32.0f;
    desc.xOffset = 32.0f;
    desc.yScale = 32.0f;
    desc.yOffset = 32.0f;
    desc.uniform = true;
    const auto graphicsCommand = BuildStateCommand(desc);
    WriteWords(memory, kStateCommand, graphicsCommand);
    std::vector<uint8_t> initial(64u * 64u * 4u, 0xCD);
    Require(memory.TryWrite(kStateColor, initial.data(), initial.size()),
            "could not initialize the compute/graphics target");
    GpuExecutionResult graphicsResult;
    if (!executor.Execute(memory, kStateCommand, graphicsCommand.size() * 4,
                          graphicsResult, rejected)) {
        throw std::runtime_error("compute/graphics consumption failed: " + rejected);
    }
    std::vector<uint8_t> pixels(64u * 64u * 4u);
    Require(memory.TryRead(kStateColor, pixels.data(), pixels.size()),
            "could not read the compute/graphics target");
    const uint8_t* center = &pixels[(32u * 64u + 32u) * 4u];
    Require(center[0] == 64 && center[1] == 127 && center[2] == 191 &&
                center[3] == 255,
            "graphics did not consume the compute-written uniform words");
    const auto pngPath = std::filesystem::absolute(
        std::filesystem::path("artifacts") / "guest_compute_graphics.png");
    WritePng(pngPath, 64, 64, pixels);

    std::cout << "PASS: guest compute dispatch and graphics consumption on "
              << result.deviceName << " png=" << pngPath.string() << '\n';
}

void TestComputeDispatchRejected() {
    AgcCommandList commandList;
    commandList.dispatches.push_back({});
    AgcColorTarget colorTarget;
    std::string error;
    Require(!GpuExecutor::ValidateGraphicsCommand(commandList, colorTarget, error),
            "compute dispatch validation unexpectedly succeeded");
    Require(error == "AGC graphics submission contains a compute dispatch.",
            "compute dispatch rejection lost its named diagnostic: " + error);
    std::cout << "PASS: AGC graphics/compute separation rejected by name\n";
}

} // namespace

int main() {
    try {
        TestGuestTriangle(false);
        TestGuestTriangle(true);
        TestGuestVertexFetch(false);
        TestGuestVertexFetch(true);
        TestGuestViewportScissor();
        TestGuestColorMask();
        TestGuestDepthBlendScene();
        TestGuestStencil();
        TestGuestStencilFacesAndRegion();
        TestGuestRgb32VertexAttribute();
        TestGuestBgraTarget();
        TestGuestBgraTexture();
        TestGuestBlendFactorsAndOps();
        TestTextureUploadCache();
        TestGuestTextureFormats();
        TestStandardTileDetile();
        TestGuestUniformBuffer();
        TestGuestMrt();
        TestGuestCompute();
        TestComputeDispatchRejected();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: guest graphics acceptance: " << error.what() << '\n';
        return 1;
    }
}
