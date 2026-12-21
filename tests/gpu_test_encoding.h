// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Test-side encoders for production-format AGC packets and GFX10 words. These
// are independent of the decoder implementation; a decoder bug cannot make a
// malformed packet or shader look valid.

#pragma once

#include <cstdint>
#include <vector>

namespace Layra::GpuTests {

constexpr uint32_t kAgcType3 = 0xC0000000u;
constexpr uint32_t kOpNop = 0x10;
constexpr uint32_t kOpDrawIndexAuto = 0x2D;
constexpr uint32_t kOpIndexType = 0x2A;
constexpr uint32_t kOpDrawIndex2 = 0x27;
constexpr uint32_t kOpIndexBase = 0x26;
constexpr uint32_t kOpIndexBufferSize = 0x13;
constexpr uint32_t kOpNumInstances = 0x2F;
constexpr uint32_t kOpIndirectBuffer = 0x3F;
constexpr uint32_t kOpDispatchDirect = 0x15;
constexpr uint32_t kOpEventWriteEndOfPipe = 0x47;
constexpr uint32_t kOpSetContextRegister = 0x69;
constexpr uint32_t kOpSetShaderRegister = 0x76;

inline uint32_t AgcHeader(uint32_t dwords, uint32_t opcode, uint32_t custom = 0) {
    return kAgcType3 | (((dwords - 2u) & 0x3FFFu) << 16) |
           ((opcode & 0xFFu) << 8) | ((custom & 0x3Fu) << 2);
}

inline void AppendNop(std::vector<uint32_t>& out, uint32_t dwords = 1) {
    if (dwords == 1) {
        out.push_back(0xFFFF1000u);
        return;
    }
    out.push_back(AgcHeader(dwords, kOpNop));
    for (uint32_t i = 1; i < dwords; ++i) out.push_back(0);
}

inline void AppendRegister(std::vector<uint32_t>& out, uint32_t opcode,
                           uint32_t offset, uint32_t value) {
    out.push_back(AgcHeader(3, opcode));
    out.push_back(offset);
    out.push_back(value);
}

inline void AppendDraw(std::vector<uint32_t>& out, uint32_t vertexCount,
                       uint32_t flags = 0) {
    out.push_back(AgcHeader(3, kOpDrawIndexAuto));
    out.push_back(vertexCount);
    out.push_back(flags);
}

inline void AppendIndexType(std::vector<uint32_t>& out, uint32_t indexSize) {
    out.push_back(AgcHeader(2, kOpIndexType));
    out.push_back(indexSize);
}

inline void AppendIndexBase(std::vector<uint32_t>& out, uint64_t address) {
    out.push_back(AgcHeader(3, kOpIndexBase));
    out.push_back(static_cast<uint32_t>(address));
    out.push_back(static_cast<uint32_t>((address >> 32) & 0xFFFFu));
}

inline void AppendIndexedDraw(std::vector<uint32_t>& out, uint64_t indexAddress,
                              uint32_t indexCount, uint32_t flags = 0,
                              uint32_t maximumCount = 0) {
    out.push_back(AgcHeader(6, kOpDrawIndex2));
    out.push_back(maximumCount == 0 ? indexCount : maximumCount);
    out.push_back(static_cast<uint32_t>(indexAddress));
    out.push_back(static_cast<uint32_t>((indexAddress >> 32) & 0xFFFFu));
    out.push_back(indexCount);
    out.push_back(flags);
}

inline void AppendEndOfPipe(std::vector<uint32_t>& out) {
    out.push_back(AgcHeader(6, kOpEventWriteEndOfPipe));
    for (int i = 0; i < 5; ++i) out.push_back(0);
}

inline void AppendDispatch(std::vector<uint32_t>& out, uint32_t x, uint32_t y,
                           uint32_t z, uint32_t control = 0) {
    out.push_back(AgcHeader(5, kOpDispatchDirect));
    out.push_back(x);
    out.push_back(y);
    out.push_back(z);
    out.push_back(control);
}

inline void AppendBufferStoreDword(std::vector<uint32_t>& out, uint32_t vdata,
                                   uint32_t byteOffset) {
    // GFX10 MUBUF BUFFER_STORE_DWORD, immediate-offset form. vaddr is off, the
    // V# is s[0:3], and soffset is zero; the storage-buffer path consumes it.
    out.push_back(0xE0700000u | (byteOffset & 0xFFFu));
    out.push_back((vdata & 0xFFu) << 8);
}

inline void AppendIndirect(std::vector<uint32_t>& out, uint64_t address,
                           uint32_t dwords) {
    out.push_back(AgcHeader(4, kOpIndirectBuffer));
    out.push_back(static_cast<uint32_t>(address));
    out.push_back(static_cast<uint32_t>((address >> 32) & 0xFFFFu));
    out.push_back(dwords & 0xFFFFFu);
}

// GFX10 VOP3 words. The opcode occupies bits 16-25; bits 8-15 are ABS,
// OP_SEL and CLAMP, so the helpers below keep them zero.
constexpr uint32_t kOpVMovB32 = 0x181;
constexpr uint32_t kOpVCmpEqU32 = 0xC2;
constexpr uint32_t kOpVCndmaskB32 = 0x101;
constexpr uint32_t kOpVAddF32 = 0x103;
constexpr uint32_t kOpVMulF32 = 0x108;
constexpr uint32_t kInline0 = 128;
constexpr uint32_t kInline1 = 129;
constexpr uint32_t kInline2 = 130;
constexpr uint32_t kInlineHalf = 240;      // 0.5
constexpr uint32_t kInlineNegHalf = 241;   // -0.5
constexpr uint32_t kInlineOne = 242;       // 1.0
constexpr uint32_t kLiteralSource = 255;
constexpr uint32_t kVcc = 106;

inline uint32_t Vgpr(uint32_t index) { return 256u + index; }

inline void AppendVop3(std::vector<uint32_t>& out, uint32_t opcode, uint32_t dst,
                       uint32_t src0, uint32_t src1 = 0, uint32_t src2 = 0) {
    out.push_back(0xD0000000u | ((opcode & 0x3FFu) << 16) | (dst & 0xFFu));
    out.push_back((src0 & 511u) | ((src1 & 511u) << 9) | ((src2 & 511u) << 18));
}

// Scalar-destination VOP3B form (major 0x35), used by V_CMP on GFX10.
inline void AppendVop3B(std::vector<uint32_t>& out, uint32_t opcode, uint32_t dst,
                        uint32_t src0, uint32_t src1, uint32_t src2 = 0) {
    out.push_back(0xD4000000u | ((opcode & 0x3FFu) << 16) | (dst & 0xFFu));
    out.push_back((src0 & 511u) | ((src1 & 511u) << 9) | ((src2 & 511u) << 18));
}

inline void AppendVop1(std::vector<uint32_t>& out, uint32_t opcode, uint32_t dst,
                       uint32_t src0) {
    out.push_back((63u << 25) | ((dst & 0xFFu) << 17) |
                  ((opcode & 0xFFu) << 9) | (src0 & 511u));
}

inline void AppendVop1Literal(std::vector<uint32_t>& out, uint32_t opcode,
                              uint32_t dst, uint32_t literal) {
    out.push_back((63u << 25) | ((dst & 0xFFu) << 17) |
                  ((opcode & 0xFFu) << 9) | kLiteralSource);
    out.push_back(literal);
}

inline void AppendVop2(std::vector<uint32_t>& out, uint32_t opcode, uint32_t dst,
                       uint32_t src0, uint32_t src1) {
    out.push_back(((opcode & 63u) << 25) | ((dst & 0xFFu) << 17) |
                  ((src1 & 255u) << 9) | (src0 & 511u));
}

inline void AppendVopc(std::vector<uint32_t>& out, uint32_t opcode,
                       uint32_t src0, uint32_t src1) {
    out.push_back((62u << 25) | ((opcode & 0xFFu) << 17) |
                  ((src1 & 255u) << 9) | (src0 & 511u));
}

inline void AppendExp(std::vector<uint32_t>& out, uint32_t target,
                      uint32_t v0, uint32_t v1, uint32_t v2, uint32_t v3) {
    out.push_back(0xF8000000u | ((target & 63u) << 4) | 0x0Fu);
    out.push_back((v0 & 0xFFu) | ((v1 & 0xFFu) << 8) |
                  ((v2 & 0xFFu) << 16) | ((v3 & 0xFFu) << 24));
}

inline void AppendNumInstances(std::vector<uint32_t>& out, uint32_t count) {
    out.push_back(AgcHeader(2, kOpNumInstances));
    out.push_back(count);
}

// VINTRP: opcode 0=P1, 1=P2; destination bits 18-25, source bits 0-7,
// attribute bits 10-15, channel bits 8-9.
inline void AppendVintrp(std::vector<uint32_t>& out, uint32_t opcode,
                         uint32_t destination, uint32_t source,
                         uint32_t attribute, uint32_t channel) {
    out.push_back((0x32u << 26) | ((opcode & 3u) << 16) |
                  ((destination & 0xFFu) << 18) |
                  ((attribute & 63u) << 10) | ((channel & 3u) << 8) |
                  (source & 0xFFu));
}

// MIMG IMAGE_SAMPLE: opcode 0x20, dmask must be 0xF. Descriptor SGPR indices
// are divided by four in the 5-bit fields.
// GFX10 SMRD S_LOAD_DWORD/X2/X4 with an immediate byte-offset field. The
// encoding is independent of the production decoder.
inline void AppendSmrdLoad(std::vector<uint32_t>& out, uint32_t opcode,
                           uint32_t destination, uint32_t baseSgpr,
                           uint32_t offsetDwords) {
    out.push_back(0xC0000000u | ((opcode & 7u) << 22) |
                  ((destination & 127u) << 15) |
                  ((baseSgpr / 2u & 63u) << 9) | 0x100u |
                  (offsetDwords & 0xFFu));
}

inline void AppendMimgSample(std::vector<uint32_t>& out, uint32_t vaddr,
                             uint32_t vdata, uint32_t srsrcSgpr,
                             uint32_t ssampSgpr) {
    out.push_back((0x3Cu << 26) | (0x20u << 18) | (0x0Fu << 8));
    out.push_back((vaddr & 0xFFu) | ((vdata & 0xFFu) << 8) |
                  (((srsrcSgpr / 4u) & 0x1Fu) << 16) |
                  (((ssampSgpr / 4u) & 0x1Fu) << 21));
}

inline void AppendEndProgram(std::vector<uint32_t>& out) {
    out.push_back(0xBF810000u); // S_ENDPGM
}

inline std::vector<uint32_t> BuildComputeShader() {
    std::vector<uint32_t> out;
    AppendVop1Literal(out, 0x01, 1, 0x3E800000u); // v1 = 0.25
    AppendBufferStoreDword(out, 1, 0);
    AppendVop1Literal(out, 0x01, 2, 0x3F000000u); // v2 = 0.5
    AppendBufferStoreDword(out, 2, 4);
    AppendVop1Literal(out, 0x01, 3, 0x3F400000u); // v3 = 0.75
    AppendBufferStoreDword(out, 3, 8);
    AppendVop1Literal(out, 0x01, 4, 0x3F800000u); // v4 = 1.0
    AppendBufferStoreDword(out, 4, 12);
    AppendEndProgram(out);
    return out;
}

inline std::vector<uint32_t> BuildVertexShader() {
    std::vector<uint32_t> out;
    // VOP2/VOPC canonical src1 is an 8-bit VGPR field. Comparisons use the
    // wide VOP3 form so inline integer constants are legal; selects use VOP2
    // with an inline src0 and a float constant in src1's VGPR.
    AppendVop1(out, 0x01, 4, 5);                              // v4 = s5 (vertex index)
    AppendVop1(out, 0x01, 6, kInlineHalf);                    // v6 = 0.5
    AppendVop1(out, 0x01, 7, kInlineNegHalf);                 // v7 = -0.5
    AppendVop3B(out, kOpVCmpEqU32, kVcc, Vgpr(4), kInline0);  // idx == 0
    AppendVop2(out, 0x01, 0, kInline0, Vgpr(7));              // v0 = -0.5 or 0
    AppendVop3B(out, kOpVCmpEqU32, kVcc, Vgpr(4), kInline1);  // idx == 1
    AppendVop2(out, 0x01, 0, Vgpr(0), Vgpr(6));               // v0 = 0.5 or v0
    AppendVop3B(out, kOpVCmpEqU32, kVcc, Vgpr(4), kInline2);  // idx == 2
    AppendVop2(out, 0x01, 1, Vgpr(7), Vgpr(6));               // v1 = 0.5 or -0.5
    AppendVop1(out, 0x01, 2, kInline0);
    AppendVop1(out, 0x01, 3, kInlineOne);
    AppendExp(out, 32, 0, 1, 2, 3);                           // POS0
    AppendEndProgram(out);
    return out;
}

inline std::vector<uint32_t> BuildUniformPixelShader() {
    std::vector<uint32_t> out;
    // s_load_dwordx4 s4, s[0:1], 0; the V# at s0..s3 is supplied by the
    // command's pixel user data. The four raw words become the color export.
    AppendSmrdLoad(out, 2, 4, 0, 0);
    AppendVop1(out, 0x01, 0, 4);
    AppendVop1(out, 0x01, 1, 5);
    AppendVop1(out, 0x01, 2, 6);
    AppendVop1(out, 0x01, 3, 7);
    AppendExp(out, 0, 0, 1, 2, 3);
    AppendEndProgram(out);
    return out;
}

inline std::vector<uint32_t> BuildPixelShader() {
    std::vector<uint32_t> out;
    AppendVop1Literal(out, 0x01, 0, 0x3E800000u);             // 0.25
    AppendVop1Literal(out, 0x01, 1, 0x3E800000u);             // 0.25
    AppendVop1(out, 0x01, 2, kInlineHalf);                    // 0.5
    AppendVop1(out, 0x01, 3, kInlineOne);                     // 1.0
    AppendVop1(out, 0x01, 4, kInlineHalf);                    // v4 = 0.5
    AppendVop2(out, 0x03, 0, Vgpr(0), Vgpr(4));               // 0.75
    AppendExp(out, 0, 0, 1, 2, 3);                             // MRT0
    AppendEndProgram(out);
    return out;
}

} // namespace Layra::GpuTests
