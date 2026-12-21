// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Additive AGC state for the guest-driven graphics path. Register offsets and
// field positions are from SharpEmu's register tables (GPL-2.0-or-later,
// Copyright (C) 2026 SharpEmu Emulator Project) and public AMD GFX10
// documentation. Absent registers leave the legacy full-target,
// one-triangle behavior untouched.

#pragma once

#include "agc_registers.h"
#include "core/memory/virtual_memory.h"
#include "core/gpu/vertex/vertex_input.h"

#include <array>
#include <cstdint>
#include <map>
#include <string>

namespace Layra::Core::Gpu {

struct AgcViewport {
    bool valid = false;
    float xScale = 0.0f;
    float xOffset = 0.0f;
    float yScale = 0.0f;
    float yOffset = 0.0f;
    float zScale = 0.0f;
    float zOffset = 0.0f;
    float zMin = 0.0f;
    float zMax = 1.0f;
    bool scissorValid = false;
    int32_t scissorLeft = 0;
    int32_t scissorTop = 0;
    int32_t scissorRight = 0;
    int32_t scissorBottom = 0;
};

enum class AgcCompareFunc : uint32_t {
    Never = 0,
    Less = 1,
    Equal = 2,
    LessEqual = 3,
    Greater = 4,
    NotEqual = 5,
    GreaterEqual = 6,
    Always = 7,
};

enum class AgcStencilOp : uint32_t {
    Keep = 0,
    Zero = 1,
    Replace = 2,
    IncrementClamp = 3,
    DecrementClamp = 4,
    Invert = 5,
    IncrementWrap = 6,
    DecrementWrap = 7,
};

struct AgcDepthState {
    bool valid = false;
    uint64_t baseAddress = 0;
    uint64_t writeAddress = 0;
    uint32_t information = 0;
    uint32_t sizeXy = 0;
    uint32_t control = 0;
    uint32_t stencilControl = 0;
    uint32_t stencilRefMask = 0;
    uint32_t stencilRefMaskBack = 0;
    uint32_t stencilClear = 0;
    float clearValue = 0.0f;

    uint32_t Width() const { return (sizeXy & 0x3FFFu) + 1u; }
    uint32_t Height() const { return ((sizeXy >> 16) & 0x3FFFu) + 1u; }
    bool TestEnabled() const { return (control & 0x2u) != 0; }
    bool WriteEnabled() const { return (control & 0x4u) != 0; }
    AgcCompareFunc Compare() const {
        return static_cast<AgcCompareFunc>((control >> 4) & 0x7u);
    }
    bool StencilTestEnabled() const { return (control & 0x1u) != 0; }
    bool BackFaceEnabled() const { return (control & 0x80u) != 0; }
    AgcCompareFunc StencilCompare() const {
        return static_cast<AgcCompareFunc>((control >> 8) & 0x7u);
    }
    AgcCompareFunc StencilCompareBack() const {
        return static_cast<AgcCompareFunc>((control >> 20) & 0x7u);
    }
    /// DB_Z_INFO format field: 1 = Z16, 3 = Z32. Z24 is not a GFX10 depth
    /// format; D24S8 lives in the stencil format field below.
    uint32_t Format() const { return information & 0x3u; }
    bool StencilFormatD24S8() const { return (stencilControl & 0x1u) != 0; }
};

struct AgcStencilFaceState {
    AgcStencilOp failOp = AgcStencilOp::Keep;
    AgcStencilOp passOp = AgcStencilOp::Keep;
    AgcStencilOp depthFailOp = AgcStencilOp::Keep;
    AgcCompareFunc compare = AgcCompareFunc::Always;
    uint32_t reference = 0;
    uint32_t compareMask = 0xFF;
    uint32_t writeMask = 0xFF;
};

struct AgcStencilState {
    bool enabled = false;
    AgcStencilFaceState front;
    AgcStencilFaceState back;
    bool HasOperations() const {
        return front.failOp != AgcStencilOp::Keep ||
               front.passOp != AgcStencilOp::Keep ||
               front.depthFailOp != AgcStencilOp::Keep ||
               back.failOp != AgcStencilOp::Keep ||
               back.passOp != AgcStencilOp::Keep ||
               back.depthFailOp != AgcStencilOp::Keep;
    }
};

/// One CB_BLENDn_CONTROL register. COLOR0 is the primary control used by the
/// legacy single-target path; MRT slots may carry independent parameters.
struct AgcBlendAttachmentState {
    bool valid = false;
    bool enable = false;
    uint32_t sourceColor = 1;
    uint32_t destinationColor = 0;
    uint32_t colorOp = 0;
    uint32_t sourceAlpha = 1;
    uint32_t destinationAlpha = 0;
    uint32_t alphaOp = 0;
};

struct AgcBlendState {
    bool valid = false;
    bool enable = false;
    uint32_t sourceColor = 1;   // VK_BLEND_FACTOR_ONE
    uint32_t destinationColor = 0;
    uint32_t colorOp = 0;       // VK_BLEND_OP_ADD
    uint32_t sourceAlpha = 1;
    uint32_t destinationAlpha = 0;
    uint32_t alphaOp = 0;
    /// CB_BLEND_RED/GREEN/BLUE/ALPHA, used by the constant blend factors.
    float constants[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    bool constantsValid = false;
    uint32_t writeMask = 0xFu;
    /// One CB_TARGET_MASK nibble per color attachment (COLOR0..COLOR7).
    uint32_t writeMasks[8] = {0xFu, 0xFu, 0xFu, 0xFu,
                              0xFu, 0xFu, 0xFu, 0xFu};
    // CB_COLOR_CONTROL mode 0 = disable, 1 = normal. Other modes (dual source
    // blending) are rejected because no shader exports a second source.
    uint32_t mode = 0;
    /// CB_BLEND0..7_CONTROL. Slots without a guest register inherit the
    /// primary fields above so existing single-target state is unchanged.
    AgcBlendAttachmentState attachments[8]{};
};

struct AgcShaderUserData {
    std::array<uint32_t, 32> words{};
    bool valid = false;
};

struct AgcState {
    AgcViewport viewport;
    AgcDepthState depth;
    AgcStencilState stencil;
    AgcBlendState blend;
    AgcVertexInput vertexInput;
    AgcShaderUserData vsUserData;
    AgcShaderUserData psUserData;
    uint32_t primitiveType = 3; // GFX10 VGT_PRIMITIVE_TYPE triangle list
    bool primitiveTypeValid = false;
};

enum class AgcPrimitiveTopology : uint32_t {
    PointList = 0,
    LineList = 1,
    LineStrip = 2,
    TriangleList = 3,
    TriangleStrip = 4,
    TriangleFan = 5,
    RectList = 6,
    LineLoop = 7,
    QuadList = 8,
    QuadStrip = 9,
};

/// Decodes the optional state registers. Every decode is all-or-nothing:
/// partial viewport, depth, stencil or blend state is a named error rather than
/// a silent default.
bool DecodeAgcState(const std::map<uint32_t, uint32_t>& contextRegisters,
                    const std::map<uint32_t, uint32_t>& shaderRegisters,
                    uint32_t targetWidth, uint32_t targetHeight,
                    const Memory::IVirtualMemory& memory, AgcState& state,
                    std::string& error);

} // namespace Layra::Core::Gpu
