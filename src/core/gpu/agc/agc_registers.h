// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Register offsets used by the first graphics slice. Values are taken from
// SharpEmu's register tables:
//   src/SharpEmu.Libs/Gpu/GpuCommands/Registers/RegisterOffsets.cs
//   src/SharpEmu.Libs/Gpu/Images/TargetRegisterWords.cs
// (Copyright (C) 2026 SharpEmu Emulator Project, GPL-2.0-or-later).

#pragma once

#include <cstdint>

namespace Layra::Core::Gpu::AgcRegisters {

// Context register bank.
constexpr uint32_t CbColor0Base = 0x318;
constexpr uint32_t CbColor0View = 0x31B;
constexpr uint32_t CbColor0Info = 0x31C;
constexpr uint32_t CbColor0Attrib = 0x31D;
constexpr uint32_t CbColor0BaseExt = 0x390;
constexpr uint32_t CbColor0Attrib2 = 0x3B0;
// GFX10 CB_COLORn register stride: the base/info block advances by 0x0E and
// the BASE_EXT/ATTRIB2 block by 0x08 per render target.
constexpr uint32_t CbColorBaseStride = 0x0E;
constexpr uint32_t CbColorExtStride = 0x08;
constexpr uint32_t CbColorAttrib2Stride = 0x08;
constexpr uint32_t CbTargetMask = 0x08E;
constexpr uint32_t CbColorControl = 0x202;
constexpr uint32_t CbBlend0Control = 0x1E0;
constexpr uint32_t CbBlendRed = 0x105;
constexpr uint32_t CbBlendGreen = 0x106;
constexpr uint32_t CbBlendBlue = 0x107;
constexpr uint32_t CbBlendAlpha = 0x108;

// Depth/stencil and viewport state (context register bank).
constexpr uint32_t DbZInfo = 0x010;
constexpr uint32_t DbStencilInfo = 0x011;
constexpr uint32_t DbZReadBase = 0x012;
constexpr uint32_t DbStencilReadBase = 0x013;
constexpr uint32_t DbZWriteBase = 0x014;
constexpr uint32_t DbStencilWriteBase = 0x015;
constexpr uint32_t DbZReadBaseHi = 0x01A;
constexpr uint32_t DbStencilReadBaseHi = 0x01B;
constexpr uint32_t DbZWriteBaseHi = 0x01C;
constexpr uint32_t DbStencilWriteBaseHi = 0x01D;
constexpr uint32_t DbDepthSizeXy = 0x007;
constexpr uint32_t DbDepthClear = 0x00B;
constexpr uint32_t DbStencilClear = 0x00A;
constexpr uint32_t DbDepthControl = 0x200;
constexpr uint32_t DbStencilControl = 0x10B;
constexpr uint32_t DbStencilRefMask = 0x10C;
constexpr uint32_t DbStencilRefMaskBack = 0x10D;
constexpr uint32_t PaScScreenScissorTl = 0x00C;
constexpr uint32_t PaScScreenScissorBr = 0x00D;
constexpr uint32_t PaScViewportScissor0Tl = 0x094;
constexpr uint32_t PaScViewportScissor0Br = 0x095;
constexpr uint32_t PaScViewportZMin0 = 0x0B4;
constexpr uint32_t PaScViewportZMax0 = 0x0B5;
constexpr uint32_t PaClViewportXScale = 0x10F;
constexpr uint32_t PaClViewportXOffset = 0x110;
constexpr uint32_t PaClViewportYScale = 0x111;
constexpr uint32_t PaClViewportYOffset = 0x112;
constexpr uint32_t PaClViewportZScale = 0x113;
constexpr uint32_t PaClViewportZOffset = 0x114;
constexpr uint32_t VgtPrimitiveType = 0x242;

// Shader register bank.
constexpr uint32_t SpiShaderPgmLoPs = 0x008;
constexpr uint32_t SpiShaderPgmHiPs = 0x009;
constexpr uint32_t SpiShaderPgmLoVs = 0x048;
constexpr uint32_t SpiShaderPgmHiVs = 0x049;
constexpr uint32_t SpiShaderPgmLoCs = 0x00C;
constexpr uint32_t SpiShaderPgmHiCs = 0x00D;
constexpr uint32_t SpiShaderUserDataPs0 = 0x00C;
constexpr uint32_t SpiShaderUserDataVs0 = 0x04C;
constexpr uint32_t SpiShaderUserDataCs0 = 0x040;

// CB_COLOR0_ATTRIB2 fields.
constexpr uint32_t ColorAttrib2HeightShift = 0;
constexpr uint32_t ColorAttrib2HeightMask = 0x3FFFu;
constexpr uint32_t ColorAttrib2WidthShift = 14;
constexpr uint32_t ColorAttrib2WidthMask = 0x3FFFu;

// CB_COLOR0_INFO fields.
constexpr uint32_t ColorInfoLayoutShift = 2;
constexpr uint32_t ColorInfoLayoutMask = 0x1Fu;
constexpr uint32_t ColorInfoNumberTypeShift = 8;
constexpr uint32_t ColorInfoNumberTypeMask = 0x7u;

// Guest colour layouts understood by the executor. GFX10 CB_COLOR0_INFO
// FORMAT 10 is 8_8_8_8; COMP_SWAP (bits 11:12) selects the byte order.
// SWAP_STD (0) is RGBA8 and SWAP_ALT (1) is BGRA8. Number type 0 is UNORM.
constexpr uint32_t ColorLayoutRgba8 = 10;
constexpr uint32_t ColorSwapShift = 11;
constexpr uint32_t ColorSwapMask = 0x3u;
constexpr uint32_t ColorSwapStd = 0;
constexpr uint32_t ColorSwapAlt = 1;
constexpr uint32_t ColorNumberTypeUnorm = 0;

inline uint32_t ColorWidth(uint32_t attrib2) {
    return (attrib2 >> ColorAttrib2WidthShift) & ColorAttrib2WidthMask;
}

inline uint32_t ColorHeight(uint32_t attrib2) {
    return (attrib2 >> ColorAttrib2HeightShift) & ColorAttrib2HeightMask;
}

inline uint32_t ColorLayout(uint32_t info) {
    return (info >> ColorInfoLayoutShift) & ColorInfoLayoutMask;
}

inline uint32_t ColorNumberType(uint32_t info) {
    return (info >> ColorInfoNumberTypeShift) & ColorInfoNumberTypeMask;
}

inline uint32_t ColorSwap(uint32_t info) {
    return (info >> ColorSwapShift) & ColorSwapMask;
}

} // namespace Layra::Core::Gpu::AgcRegisters
