// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "agc_state.h"

#include <cmath>
#include <cstring>

namespace Layra::Core::Gpu {
namespace {

bool ReadRegister(const std::map<uint32_t, uint32_t>& registers, uint32_t offset,
                  uint32_t& value) {
    const auto it = registers.find(offset);
    if (it == registers.end()) return false;
    value = it->second;
    return true;
}

float AsFloat(uint32_t bits) {
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

int32_t ScissorCoordinate(uint32_t value, uint32_t shift) {
    return static_cast<int32_t>((value >> shift) & 0x7FFFu);
}

bool CompareFuncValid(uint32_t value) { return value <= 7; }

bool StencilOpValid(uint32_t value) { return value <= 7; }

bool DecodeViewport(const std::map<uint32_t, uint32_t>& registers,
                    uint32_t width, uint32_t height, AgcViewport& viewport,
                    std::string& error) {
    viewport = {};
    uint32_t scaleX = 0, offsetX = 0, scaleY = 0, offsetY = 0, scaleZ = 0,
             offsetZ = 0;
    const bool any =
        ReadRegister(registers, AgcRegisters::PaClViewportXScale, scaleX) ||
        ReadRegister(registers, AgcRegisters::PaClViewportXOffset, offsetX) ||
        ReadRegister(registers, AgcRegisters::PaClViewportYScale, scaleY) ||
        ReadRegister(registers, AgcRegisters::PaClViewportYOffset, offsetY) ||
        ReadRegister(registers, AgcRegisters::PaClViewportZScale, scaleZ) ||
        ReadRegister(registers, AgcRegisters::PaClViewportZOffset, offsetZ);
    if (!any) {
        // Legacy behavior: the full target is the viewport.
        viewport.xScale = static_cast<float>(width) * 0.5f;
        viewport.xOffset = static_cast<float>(width) * 0.5f;
        viewport.yScale = static_cast<float>(height) * 0.5f;
        viewport.yOffset = static_cast<float>(height) * 0.5f;
        viewport.zScale = 0.5f;
        viewport.zOffset = 0.5f;
    } else {
        if (!ReadRegister(registers, AgcRegisters::PaClViewportXScale, scaleX) ||
            !ReadRegister(registers, AgcRegisters::PaClViewportXOffset, offsetX) ||
            !ReadRegister(registers, AgcRegisters::PaClViewportYScale, scaleY) ||
            !ReadRegister(registers, AgcRegisters::PaClViewportYOffset, offsetY) ||
            !ReadRegister(registers, AgcRegisters::PaClViewportZScale, scaleZ) ||
            !ReadRegister(registers, AgcRegisters::PaClViewportZOffset, offsetZ)) {
            error = "PA_CL viewport state is partially configured; all six "
                    "scale/offset registers are required.";
            return false;
        }
        viewport.xScale = AsFloat(scaleX);
        viewport.xOffset = AsFloat(offsetX);
        viewport.yScale = AsFloat(scaleY);
        viewport.yOffset = AsFloat(offsetY);
        viewport.zScale = AsFloat(scaleZ);
        viewport.zOffset = AsFloat(offsetZ);
        for (float value : {viewport.xScale, viewport.xOffset, viewport.yScale,
                            viewport.yOffset, viewport.zScale, viewport.zOffset}) {
            if (!std::isfinite(value)) {
                error = "PA_CL viewport contains a non-finite scale or offset.";
                return false;
            }
        }
        if (viewport.xScale <= 0.0f || viewport.yScale <= 0.0f) {
            error = "Negative or zero viewport scale (Y flip) is not modeled.";
            return false;
        }
    }
    uint32_t zMin = 0, zMax = 0;
    if (ReadRegister(registers, AgcRegisters::PaScViewportZMin0, zMin) ||
        ReadRegister(registers, AgcRegisters::PaScViewportZMax0, zMax)) {
        if (!ReadRegister(registers, AgcRegisters::PaScViewportZMin0, zMin) ||
            !ReadRegister(registers, AgcRegisters::PaScViewportZMax0, zMax)) {
            error = "PA_SC viewport Z range is partially configured.";
            return false;
        }
        viewport.zMin = AsFloat(zMin);
        viewport.zMax = AsFloat(zMax);
        if (!std::isfinite(viewport.zMin) || !std::isfinite(viewport.zMax) ||
            viewport.zMin < 0.0f || viewport.zMax > 1.0f ||
            viewport.zMin > viewport.zMax) {
            error = "PA_SC viewport Z range is not a finite [0,1] interval.";
            return false;
        }
    }

    uint32_t tl = 0, br = 0;
    bool scissor = false;
    if (ReadRegister(registers, AgcRegisters::PaScViewportScissor0Tl, tl) ||
        ReadRegister(registers, AgcRegisters::PaScViewportScissor0Br, br)) {
        if (!ReadRegister(registers, AgcRegisters::PaScViewportScissor0Tl, tl) ||
            !ReadRegister(registers, AgcRegisters::PaScViewportScissor0Br, br)) {
            error = "PA_SC_VIEWPORT_SCISSOR_0 is partially configured.";
            return false;
        }
        scissor = true;
    } else if (ReadRegister(registers, AgcRegisters::PaScScreenScissorTl, tl) ||
               ReadRegister(registers, AgcRegisters::PaScScreenScissorBr, br)) {
        if (!ReadRegister(registers, AgcRegisters::PaScScreenScissorTl, tl) ||
            !ReadRegister(registers, AgcRegisters::PaScScreenScissorBr, br)) {
            error = "PA_SC_SCREEN_SCISSOR is partially configured.";
            return false;
        }
        scissor = true;
    }
    if (scissor) {
        viewport.scissorLeft = ScissorCoordinate(tl, 0);
        viewport.scissorTop = ScissorCoordinate(tl, 16);
        viewport.scissorRight = ScissorCoordinate(br, 0);
        viewport.scissorBottom = ScissorCoordinate(br, 16);
        if (viewport.scissorLeft < 0 || viewport.scissorTop < 0 ||
            viewport.scissorRight < viewport.scissorLeft ||
            viewport.scissorBottom < viewport.scissorTop ||
            static_cast<uint32_t>(viewport.scissorRight) > width ||
            static_cast<uint32_t>(viewport.scissorBottom) > height) {
            error = "PA_SC scissor is outside the color target or has an "
                    "inverted rectangle.";
            return false;
        }
        viewport.scissorValid = true;
    } else {
        viewport.scissorLeft = 0;
        viewport.scissorTop = 0;
        viewport.scissorRight = static_cast<int32_t>(width);
        viewport.scissorBottom = static_cast<int32_t>(height);
    }
    viewport.valid = true;
    return true;
}

bool DecodeDepth(const std::map<uint32_t, uint32_t>& registers,
                 AgcDepthState& depth, std::string& error) {
    depth = {};
    uint32_t info = 0;
    const bool anyInfo = ReadRegister(registers, AgcRegisters::DbZInfo, info);
    if (!anyInfo) {
        // No depth attachment configured: legacy color-only behavior.
        return true;
    }
    uint32_t sizeXy = 0;
    if (!ReadRegister(registers, AgcRegisters::DbDepthSizeXy, sizeXy)) {
        error = "DB_Z_INFO is set but DB_DEPTH_SIZE_XY is missing.";
        return false;
    }
    uint32_t low = 0, high = 0;
    const bool hasLow = ReadRegister(registers, AgcRegisters::DbZReadBase, low);
    const bool hasHigh = ReadRegister(registers, AgcRegisters::DbZReadBaseHi, high);
    if (hasLow != hasHigh) {
        error = "The depth read base is only partially configured.";
        return false;
    }
    if (!hasLow) {
        // A depth format and extent without a base means the attachment is
        // unbound. Keep it disabled instead of rendering into address zero.
        return true;
    }
    depth.baseAddress = static_cast<uint64_t>(low) |
                        (static_cast<uint64_t>(high & 0xFFFFu) << 32);
    depth.baseAddress &= 0xFFFFFFFFFFFFull;
    depth.writeAddress = depth.baseAddress;
    uint32_t writeLow = 0, writeHigh = 0;
    const bool hasWriteLow =
        ReadRegister(registers, AgcRegisters::DbZWriteBase, writeLow);
    const bool hasWriteHigh =
        ReadRegister(registers, AgcRegisters::DbZWriteBaseHi, writeHigh);
    if (hasWriteLow != hasWriteHigh) {
        error = "The depth write base is only partially configured.";
        return false;
    }
    if (hasWriteLow) {
        depth.writeAddress = static_cast<uint64_t>(writeLow) |
                             (static_cast<uint64_t>(writeHigh & 0xFFFFu) << 32);
        depth.writeAddress &= 0xFFFFFFFFFFFFull;
    }
    depth.information = info;
    depth.sizeXy = sizeXy;
    depth.Width();
    if (depth.baseAddress == 0) {
        return true;
    }
    if (depth.Format() != 1 && depth.Format() != 3) {
        error = "Only Z16 and Z32 guest depth formats are supported.";
        return false;
    }
    uint32_t control = 0;
    if (ReadRegister(registers, AgcRegisters::DbDepthControl, control)) {
        if (!CompareFuncValid((control >> 4) & 0x7u) ||
            !CompareFuncValid((control >> 8) & 0x7u) ||
            !CompareFuncValid((control >> 20) & 0x7u)) {
            error = "DB_DEPTH_CONTROL contains an invalid compare function.";
            return false;
        }
        depth.control = control;
    }
    uint32_t stencilControl = 0;
    if (ReadRegister(registers, AgcRegisters::DbStencilControl, stencilControl)) {
        if (!StencilOpValid(stencilControl & 0xFu) ||
            !StencilOpValid((stencilControl >> 4) & 0xFu) ||
            !StencilOpValid((stencilControl >> 8) & 0xFu) ||
            !StencilOpValid((stencilControl >> 12) & 0xFu) ||
            !StencilOpValid((stencilControl >> 16) & 0xFu) ||
            !StencilOpValid((stencilControl >> 20) & 0xFu)) {
            error = "DB_STENCIL_CONTROL contains an invalid stencil operation.";
            return false;
        }
        depth.stencilControl = stencilControl;
    }
    ReadRegister(registers, AgcRegisters::DbStencilRefMask, depth.stencilRefMask);
    ReadRegister(registers, AgcRegisters::DbStencilRefMaskBack,
                 depth.stencilRefMaskBack);
    uint32_t stencilClear = 0;
    if (ReadRegister(registers, AgcRegisters::DbStencilClear, stencilClear)) {
        depth.stencilClear = stencilClear & 0xFFu;
    }
    uint32_t clear = 0;
    if (ReadRegister(registers, AgcRegisters::DbDepthClear, clear)) {
        depth.clearValue = AsFloat(clear);
        if (!std::isfinite(depth.clearValue)) {
            error = "DB_DEPTH_CLEAR is not a finite float.";
            return false;
        }
    }
    if (depth.Width() == 0 || depth.Height() == 0 ||
        depth.Width() > 4096 || depth.Height() > 4096) {
        error = "Guest depth extent is outside the 4096x4096 limit.";
        return false;
    }
    depth.valid = true;
    return true;
}

void DecodeStencil(const AgcDepthState& depth, AgcStencilState& stencil) {
    stencil = {};
    if (!depth.valid || !depth.StencilTestEnabled()) return;
    stencil.enabled = true;
    const uint32_t control = depth.stencilControl;
    // GFX10 DB_STENCIL_CONTROL: front fail, front pass, front depth-fail,
    // back fail, back pass, back depth-fail. Each four-bit field is an op.
    stencil.front.failOp = static_cast<AgcStencilOp>(control & 0xFu);
    stencil.front.passOp = static_cast<AgcStencilOp>((control >> 4) & 0xFu);
    stencil.front.depthFailOp = static_cast<AgcStencilOp>((control >> 8) & 0xFu);
    stencil.front.compare = depth.StencilCompare();
    stencil.front.reference = depth.stencilRefMask & 0xFFu;
    stencil.front.compareMask = (depth.stencilRefMask >> 8) & 0xFFu;
    stencil.front.writeMask = (depth.stencilRefMask >> 16) & 0xFFu;
    if (depth.BackFaceEnabled()) {
        stencil.back.failOp = static_cast<AgcStencilOp>((control >> 12) & 0xFu);
        stencil.back.passOp = static_cast<AgcStencilOp>((control >> 16) & 0xFu);
        stencil.back.depthFailOp = static_cast<AgcStencilOp>((control >> 20) & 0xFu);
        stencil.back.compare = depth.StencilCompareBack();
        stencil.back.reference = depth.stencilRefMaskBack & 0xFFu;
        stencil.back.compareMask = (depth.stencilRefMaskBack >> 8) & 0xFFu;
        stencil.back.writeMask = (depth.stencilRefMaskBack >> 16) & 0xFFu;
    } else {
        // GFX10 applies the front-face state to back-facing primitives unless
        // DB_DEPTH_CONTROL.BACKFACE_ENABLE is set. Mirroring here is required:
        // a separate defaulted back reference would silently let those
        // primitives bypass the guest's front-face compare.
        stencil.back = stencil.front;
    }
}

bool DecodeBlend(const std::map<uint32_t, uint32_t>& registers,
                 AgcBlendState& blend, std::string& error) {
    blend = {};
    uint32_t control = 0;
    uint32_t targetMask = 0;
    const bool hasControl =
        ReadRegister(registers, AgcRegisters::CbBlend0Control, control);
    const bool hasMask =
        ReadRegister(registers, AgcRegisters::CbTargetMask, targetMask);
    if (!hasControl && !hasMask) return true;
    if (hasMask) {
        blend.writeMask = targetMask & 0xFu;
        for (uint32_t index = 0; index < 8; ++index) {
            blend.writeMasks[index] = (targetMask >> (index * 4u)) & 0xFu;
        }
    }
    if (!hasControl) {
        // A mask without a blend control keeps blending disabled.
        blend.valid = true;
        return true;
    }
    blend.valid = true;
    blend.enable = (control & 1u) != 0;
    blend.sourceColor = (control >> 1) & 0x1Fu;
    blend.colorOp = (control >> 6) & 0x7u;
    blend.destinationColor = (control >> 9) & 0x1Fu;
    blend.sourceAlpha = (control >> 14) & 0x1Fu;
    blend.alphaOp = (control >> 19) & 0x7u;
    blend.destinationAlpha = (control >> 22) & 0x1Fu;
    uint32_t colorControl = 0;
    if (ReadRegister(registers, AgcRegisters::CbColorControl, colorControl)) {
        blend.mode = colorControl & 0x3u;
        if (blend.mode > 1) {
            error = "CB_COLOR_CONTROL uses a blend mode that is not modeled.";
            return false;
        }
    }
    if (blend.sourceColor > 18 || blend.destinationColor > 18 ||
        blend.sourceAlpha > 18 || blend.destinationAlpha > 18) {
        error = "CB_BLEND0_CONTROL selects an unsupported blend factor.";
        return false;
    }
    if (blend.colorOp > 4 || blend.alphaOp > 4) {
        error = "CB_BLEND0_CONTROL selects an unsupported blend function.";
        return false;
    }
    const uint32_t constantRegisters[4] = {
        AgcRegisters::CbBlendRed, AgcRegisters::CbBlendGreen,
        AgcRegisters::CbBlendBlue, AgcRegisters::CbBlendAlpha};
    bool anyConstant = false;
    for (uint32_t index = 0; index < 4; ++index) {
        uint32_t bits = 0;
        if (ReadRegister(registers, constantRegisters[index], bits)) {
            blend.constants[index] = AsFloat(bits);
            if (!std::isfinite(blend.constants[index])) {
                error = "CB_BLEND_RED/GREEN/BLUE/ALPHA contains a non-finite value.";
                return false;
            }
            anyConstant = true;
        }
    }
    blend.constantsValid = anyConstant;

    // CB_BLEND0_CONTROL..CB_BLEND7_CONTROL select independent per-MRT blend
    // parameters. COLOR0 reuses the already validated primary control; slots
    // whose register was not supplied remain invalid and inherit the primary
    // state when the pipeline is built.
    for (uint32_t index = 0; index < 8; ++index) {
        uint32_t attachmentControl = control;
        if (index != 0 &&
            !ReadRegister(registers, AgcRegisters::CbBlend0Control + index,
                          attachmentControl)) {
            continue;
        }
        AgcBlendAttachmentState& attachment = blend.attachments[index];
        attachment.valid = true;
        attachment.enable = (attachmentControl & 1u) != 0;
        attachment.sourceColor = (attachmentControl >> 1) & 0x1Fu;
        attachment.colorOp = (attachmentControl >> 6) & 0x7u;
        attachment.destinationColor = (attachmentControl >> 9) & 0x1Fu;
        attachment.sourceAlpha = (attachmentControl >> 14) & 0x1Fu;
        attachment.alphaOp = (attachmentControl >> 19) & 0x7u;
        attachment.destinationAlpha = (attachmentControl >> 22) & 0x1Fu;
        if (attachment.sourceColor > 18 || attachment.destinationColor > 18 ||
            attachment.sourceAlpha > 18 || attachment.destinationAlpha > 18 ||
            attachment.colorOp > 4 || attachment.alphaOp > 4) {
            error = "CB_BLEND" + std::to_string(index) +
                    "_CONTROL selects an unsupported blend factor or function.";
            return false;
        }
    }
    const bool usesConstantFactor =
        (blend.sourceColor == 11 || blend.sourceColor == 12 ||
         blend.sourceColor == 17 || blend.sourceColor == 18 ||
         blend.destinationColor == 11 || blend.destinationColor == 12 ||
         blend.destinationColor == 17 || blend.destinationColor == 18 ||
         blend.sourceAlpha == 11 || blend.sourceAlpha == 12 ||
         blend.sourceAlpha == 17 || blend.sourceAlpha == 18 ||
         blend.destinationAlpha == 11 || blend.destinationAlpha == 12 ||
         blend.destinationAlpha == 17 || blend.destinationAlpha == 18);
    if (usesConstantFactor && !anyConstant) {
        error = "CB_BLEND0_CONTROL selects a constant blend factor without "
                "CB_BLEND_RED/GREEN/BLUE/ALPHA being configured.";
        return false;
    }
    return true;
}

bool DecodeUserData(const std::map<uint32_t, uint32_t>& registers,
                    uint32_t base, AgcShaderUserData& data) {
    bool any = false;
    for (uint32_t index = 0; index < 32; ++index) {
        uint32_t value = 0;
        if (ReadRegister(registers, base + index, value)) {
            data.words[index] = value;
            any = true;
        }
    }
    data.valid = any;
    return any;
}

} // namespace

bool DecodeAgcState(const std::map<uint32_t, uint32_t>& contextRegisters,
                    const std::map<uint32_t, uint32_t>& shaderRegisters,
                    uint32_t targetWidth, uint32_t targetHeight,
                    const Memory::IVirtualMemory& memory, AgcState& state,
                    std::string& error) {
    state = {};
    error.clear();
    if (!DecodeViewport(contextRegisters, targetWidth, targetHeight,
                        state.viewport, error)) {
        return false;
    }
    if (!DecodeDepth(contextRegisters, state.depth, error)) return false;
    DecodeStencil(state.depth, state.stencil);
    if (!DecodeBlend(contextRegisters, state.blend, error)) return false;

    uint32_t primitive = 3;
    if (ReadRegister(contextRegisters, AgcRegisters::VgtPrimitiveType, primitive)) {
        if (primitive > 9) {
            error = "VGT_PRIMITIVE_TYPE selects an unsupported topology.";
            return false;
        }
        state.primitiveType = primitive;
        state.primitiveTypeValid = true;
    }
    DecodeUserData(shaderRegisters, AgcRegisters::SpiShaderUserDataVs0,
                   state.vsUserData);
    DecodeUserData(shaderRegisters, AgcRegisters::SpiShaderUserDataPs0,
                   state.psUserData);
    if (state.vsUserData.valid) {
        if (!DecodeVertexInput(memory, state.vsUserData.words,
                               state.vertexInput, error)) {
            return false;
        }
    }
    if (state.depth.valid) {
        if (state.depth.Width() != targetWidth ||
            state.depth.Height() != targetHeight) {
            error = "The guest depth extent does not match the color target.";
            return false;
        }
        const uint64_t depthBytes =
            static_cast<uint64_t>(state.depth.Width()) *
            state.depth.Height() * 4ull;
        if (state.depth.baseAddress > UINT64_MAX - depthBytes) {
            error = "The guest depth target range overflows.";
            return false;
        }
        uint8_t probe[4]{};
        if (!memory.TryRead(state.depth.baseAddress, probe, sizeof(probe))) {
            error = "The guest depth target is not readable at its base address.";
            return false;
        }
        if (!memory.TryRead(state.depth.writeAddress, probe, sizeof(probe))) {
            error = "The guest depth write target is not readable at its base address.";
            return false;
        }
    }
    return true;
}

} // namespace Layra::Core::Gpu
