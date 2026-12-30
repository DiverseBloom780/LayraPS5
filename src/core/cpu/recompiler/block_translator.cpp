// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "block_translator.h"

#include <iomanip>
#include <sstream>

namespace Layra::Core::Cpu::Recompiler {
namespace {
bool IsBinary(GuestOpcode op) {
    return op == GuestOpcode::Add || op == GuestOpcode::Adc ||
        op == GuestOpcode::Sub || op == GuestOpcode::Sbb || op == GuestOpcode::Cmp ||
        op == GuestOpcode::Test || op == GuestOpcode::Xor || op == GuestOpcode::And ||
        op == GuestOpcode::Or;
}
bool IsUnary(GuestOpcode op) {
    return op == GuestOpcode::Inc || op == GuestOpcode::Dec ||
        op == GuestOpcode::Neg || op == GuestOpcode::Not;
}
bool IsShift(GuestOpcode op) {
    return op == GuestOpcode::Shl || op == GuestOpcode::Shr || op == GuestOpcode::Sar;
}
bool IsRegister(const GuestOperand& op) { return op.kind == OperandKind::Register; }
bool IsXmm(const GuestOperand& op) { return op.kind == OperandKind::Xmm; }
bool IsYmm(const GuestOperand& op) { return op.kind == OperandKind::Ymm; }
bool IsVector(const GuestOperand& op) { return IsXmm(op) || IsYmm(op); }
bool IsVectorWidth(uint16_t width) { return width == 128 || width == 256; }
bool IsVectorReadable(const GuestOperand& op) {
    return IsVector(op) || (op.kind == OperandKind::Memory && op.width >= 32 && op.width <= 256);
}
bool IsImmediate(const GuestOperand& op) { return op.kind == OperandKind::Immediate; }
bool IsMemory(const GuestOperand& op) { return op.kind == OperandKind::Memory; }
bool IsWidth(uint16_t width) {
    return width == 8 || width == 16 || width == 32 || width == 64;
}
bool IsReadable(const GuestOperand& op) {
    return (IsRegister(op) || IsMemory(op)) && IsWidth(op.width);
}
bool IsWritable(const GuestOperand& op) {
    return (IsRegister(op) || IsMemory(op)) && IsWidth(op.width);
}

bool IsSupportedForm(const DecodedInstruction& ins, std::string& why) {
    if (ins.locked) {
        const bool readModifyWrite = ins.opcode == GuestOpcode::Add ||
            ins.opcode == GuestOpcode::Adc || ins.opcode == GuestOpcode::Sub ||
            ins.opcode == GuestOpcode::Sbb || ins.opcode == GuestOpcode::And ||
            ins.opcode == GuestOpcode::Or || ins.opcode == GuestOpcode::Xor ||
            ins.opcode == GuestOpcode::Inc || ins.opcode == GuestOpcode::Dec ||
            ins.opcode == GuestOpcode::Neg || ins.opcode == GuestOpcode::Not ||
            ins.opcode == GuestOpcode::Xadd || ins.opcode == GuestOpcode::Cmpxchg ||
            ins.opcode == GuestOpcode::Xchg;
        if (!readModifyWrite) {
            why = "LOCK is only valid on supported read-modify-write guest instructions";
            return false;
        }
        if (ins.operandCount < 1 || !IsMemory(ins.operands[0]) ||
            !IsWidth(ins.operands[0].width)) {
            why = "LOCK requires a writable 8/16/32/64-bit memory destination";
            return false;
        }
    }
    switch (ins.opcode) {
    // Multi-byte NOP encodings carry a decoded memory/register operand purely
    // as padding metadata; they never access memory and are architectural no-ops.
    case GuestOpcode::Nop: return true;
    case GuestOpcode::Ret: return ins.operandCount == 0;
    case GuestOpcode::Trap: return ins.operandCount == 0;
    case GuestOpcode::Int:
        // PS5 titles use `int 0x41` as a fatal guest assert. Model it as a
        // trap instead of silently skipping the assertion.
        return ins.operandCount == 1 && IsImmediate(ins.operands[0]) &&
            ins.operands[0].immediate == 0x41;
    case GuestOpcode::Leave:
    case GuestOpcode::Cdqe:
    case GuestOpcode::Cwde:
    case GuestOpcode::Cdq:
    case GuestOpcode::Cwd:
    case GuestOpcode::Cqo:
        if (ins.operandCount == 0) return true;
        why = "operand-less guest instruction reported operands"; return false;
    case GuestOpcode::Push:
        if (ins.operandCount == 1 && IsRegister(ins.operands[0]) && ins.operands[0].width == 64) return true;
        if (ins.operandCount == 1 && IsMemory(ins.operands[0]) && ins.operands[0].width == 64) return true;
        if (ins.operandCount == 1 && IsImmediate(ins.operands[0]) &&
            (ins.operands[0].width == 8 || ins.operands[0].width == 32)) return true;
        why = "PUSH supports 64-bit registers, 64-bit memory sources and sign-extended 8/32-bit immediates only";
        return false;
    case GuestOpcode::Pop:
        if (ins.operandCount == 1 && IsRegister(ins.operands[0]) && ins.operands[0].width == 64) return true;
        why = "POP supports 64-bit GPR destinations only";
        return false;
    case GuestOpcode::Lea:
        if (ins.operandCount == 2 && IsRegister(ins.operands[0]) &&
            (ins.operands[0].width == 32 || ins.operands[0].width == 64) &&
            IsMemory(ins.operands[1])) return true;
        why = "LEA supports a 32/64-bit GPR destination and effective-address source only";
        return false;
    case GuestOpcode::Rotate: {
        if (ins.operandCount == 2 && (IsRegister(ins.operands[0]) || IsMemory(ins.operands[0])) &&
            IsWidth(ins.operands[0].width)) {
            const auto& count = ins.operands[1];
            if (IsImmediate(count) && count.width == 8) return true;
            if (IsRegister(count) && count.width == 8 && count.reg == 1) return true;
        }
        why = "ROL/ROR/RCL/RCR take a writable GPR/memory destination and imm8 or CL";
        return false;
    }
    case GuestOpcode::Mulx: {
        if (ins.operandCount == 3 && IsRegister(ins.operands[0]) &&
            (ins.operands[0].width == 32 || ins.operands[0].width == 64) &&
            IsRegister(ins.operands[1]) &&
            ins.operands[1].width == ins.operands[0].width &&
            IsReadable(ins.operands[2]) &&
            ins.operands[2].width == ins.operands[0].width) return true;
        why = "MULX takes two same-width 32/64-bit GPR destinations and a register/memory source";
        return false;
    }
    case GuestOpcode::Rorx: {
        if (ins.vex && ins.operandCount == 3 && IsRegister(ins.operands[0]) &&
            (ins.operands[0].width == 32 || ins.operands[0].width == 64) &&
            IsReadable(ins.operands[1]) &&
            ins.operands[1].width == ins.operands[0].width &&
            IsImmediate(ins.operands[2]) && ins.operands[2].width == 8) return true;
        why = "RORX takes a VEX-encoded 32/64-bit GPR destination, register/memory source and imm8";
        return false;
    }
    case GuestOpcode::Shiftx: {
        if (ins.operandCount == 3 && IsRegister(ins.operands[0]) &&
            (ins.operands[0].width == 32 || ins.operands[0].width == 64) &&
            IsReadable(ins.operands[1]) &&
            ins.operands[1].width == ins.operands[0].width &&
            IsRegister(ins.operands[2]) &&
            ins.operands[2].width == ins.operands[0].width) return true;
        why = "SHLX/SHRX/SARX take three same-width 32/64-bit GPR operands";
        return false;
    }
    case GuestOpcode::Bextr: {
        if (ins.operandCount == 3 && IsRegister(ins.operands[0]) &&
            (ins.operands[0].width == 32 || ins.operands[0].width == 64) &&
            IsReadable(ins.operands[1]) &&
            ins.operands[1].width == ins.operands[0].width &&
            IsRegister(ins.operands[2]) &&
            ins.operands[2].width == ins.operands[0].width) return true;
        why = "BEXTR takes a 32/64-bit GPR destination, a register/memory source, and a GPR control";
        return false;
    }
    case GuestOpcode::Bzhi: {
        if (ins.vex && ins.operandCount == 3 && IsRegister(ins.operands[0]) &&
            (ins.operands[0].width == 32 || ins.operands[0].width == 64) &&
            IsReadable(ins.operands[1]) &&
            ins.operands[1].width == ins.operands[0].width &&
            IsRegister(ins.operands[2]) &&
            ins.operands[2].width == ins.operands[0].width) return true;
        why = "BZHI takes a VEX-encoded 32/64-bit GPR destination, a register/memory source, and a GPR index";
        return false;
    }
    case GuestOpcode::Bls:
        if (ins.operandCount == 2 && IsRegister(ins.operands[0]) &&
            (ins.operands[0].width == 32 || ins.operands[0].width == 64) &&
            IsReadable(ins.operands[1]) &&
            ins.operands[1].width == ins.operands[0].width) return true;
        why = "BLSI/BLSMSK/BLSR take a 32/64-bit GPR destination and a same-width register/memory source";
        return false;
    case GuestOpcode::Andn:
        if (ins.operandCount == 3 && IsRegister(ins.operands[0]) &&
            IsWidth(ins.operands[0].width) && ins.operands[0].width != 8 &&
            ins.operands[0].width != 16 && IsRegister(ins.operands[1]) &&
            ins.operands[1].width == ins.operands[0].width &&
            (IsRegister(ins.operands[2]) || IsMemory(ins.operands[2])) &&
            ins.operands[2].width == ins.operands[0].width) return true;
        why = "ANDN supports a 32/64-bit register destination, register first source, and register/memory second source";
        return false;
    case GuestOpcode::Jmp:
    case GuestOpcode::Call:
        if (ins.operandCount == 1 && IsImmediate(ins.operands[0])) return true;
        if (ins.operandCount == 1 && (IsRegister(ins.operands[0]) || IsMemory(ins.operands[0])) &&
            ins.operands[0].width == 64) return true;
        why = "direct relative branches and 64-bit indirect CALL/JMP targets are supported";
        return false;
    case GuestOpcode::Jcc:
        if (ins.operandCount == 1 && IsImmediate(ins.operands[0])) return true;
        why = "conditional branches support relative immediate targets only";
        return false;
    case GuestOpcode::Mov:
        if (ins.operandCount != 2 || !IsWidth(ins.operands[0].width)) break;
        if (ins.operands[0].width != ins.operands[1].width &&
            !IsImmediate(ins.operands[1])) break;
        if ((IsRegister(ins.operands[0]) || IsMemory(ins.operands[0])) &&
            (IsRegister(ins.operands[1]) || IsImmediate(ins.operands[1]) || IsMemory(ins.operands[1]))) {
            if (IsMemory(ins.operands[0]) && IsMemory(ins.operands[1])) break;
            return true;
        }
        why = "MOV supports GPR, immediate, and memory forms of one width"; return false;
    case GuestOpcode::Movzx:
    case GuestOpcode::Movsx: {
        if (ins.operandCount != 2) break;
        const auto& dst = ins.operands[0];
        const auto& src = ins.operands[1];
        if (IsRegister(dst) && (dst.width == 16 || dst.width == 32 || dst.width == 64) &&
            IsReadable(src) && (src.width == 8 || src.width == 16 || src.width == 32) &&
            src.width < dst.width) return true;
        why = "MOVZX/MOVSX extend an 8/16-bit register or memory source into a wider GPR";
        return false;
    }
    case GuestOpcode::Movbe: {
        if (ins.operandCount == 2) {
            const auto& dst = ins.operands[0];
            const auto& src = ins.operands[1];
            if ((dst.width == 16 || dst.width == 32 || dst.width == 64) &&
                dst.width == src.width &&
                ((IsRegister(dst) && IsMemory(src)) || (IsMemory(dst) && IsRegister(src))))
                return true;
        }
        why = "MOVBE takes one 16/32/64-bit register and one same-width memory operand";
        return false;
    }
    case GuestOpcode::Bswap:
        if (ins.operandCount == 1 && IsRegister(ins.operands[0]) &&
            (ins.operands[0].width == 32 || ins.operands[0].width == 64)) return true;
        why = "BSWAP takes a 32/64-bit GPR destination only";
        return false;
    case GuestOpcode::Imul: {
        if (ins.operandCount != 2 && ins.operandCount != 3) break;
        const auto& dst = ins.operands[0];
        if (!IsRegister(dst) || (dst.width != 16 && dst.width != 32 && dst.width != 64)) break;
        const auto& src = ins.operands[1];
        if (!IsReadable(src) || src.width != dst.width) break;
        if (ins.operandCount == 3 && !IsImmediate(ins.operands[2])) break;
        if (ins.operandCount == 2 && IsMemory(src) && IsMemory(dst)) break;
        return true;
    }
    case GuestOpcode::Movd:
    case GuestOpcode::Movq: {
        if (ins.operandCount != 2) break;
        const auto& dst = ins.operands[0];
        const auto& src = ins.operands[1];
        const uint16_t width = ins.opcode == GuestOpcode::Movd ? 32 : 64;
        if (IsXmm(dst) && IsXmm(src) && width == 64) return true;
        if (IsXmm(dst) && (IsRegister(src) || IsMemory(src)) && src.width == width) return true;
        if (IsRegister(dst) && dst.width == width && IsXmm(src)) return true;
        if (IsMemory(dst) && dst.width == width && IsXmm(src)) return true;
        why = "MOVD/MOVQ move between an XMM register and a same-width GPR or memory location";
        return false;
    }
    case GuestOpcode::Movaps:
    case GuestOpcode::Movups:
    case GuestOpcode::Movdqa:
    case GuestOpcode::Movdqu: {
        if (ins.operandCount != 2) break;
        const auto& dst = ins.operands[0];
        const auto& src = ins.operands[1];
        if (ins.vex) {
            if (!IsVectorWidth(ins.vectorWidth) || dst.width != ins.vectorWidth) break;
            if (IsVector(dst) && IsVector(src) && src.width == dst.width) return true;
            if (IsVector(dst) && IsMemory(src) && src.width == dst.width) return true;
            if (IsMemory(dst) && dst.width == ins.vectorWidth && IsVector(src)) return true;
            why = "VEX vector moves require matching XMM/YMM registers or one full-width memory operand";
            return false;
        }
        if (IsXmm(dst) && IsXmm(src)) return true;
        if (IsXmm(dst) && IsMemory(src) && src.width == 128) return true;
        if (IsMemory(dst) && dst.width == 128 && IsXmm(src)) return true;
        why = "128-bit aligned/unaligned moves support XMM registers and 16-byte memory operands";
        return false;
    }
    case GuestOpcode::Movntdq:
        if (ins.vex && ins.vectorWidth == 128 && ins.operandCount == 2 &&
            IsMemory(ins.operands[0]) && ins.operands[0].width == 128 &&
            IsXmm(ins.operands[1]) && ins.operands[1].width == 128) return true;
        why = "VMOVNTDQ requires a VEX.128 XMM source and a 128-bit memory destination";
        return false;
    case GuestOpcode::Movntdqa:
        if (ins.operandCount == 2 && IsXmm(ins.operands[0]) && ins.operands[0].width == 128 &&
            IsMemory(ins.operands[1]) && ins.operands[1].width == 128 &&
            (!ins.vex || ins.vectorWidth == 128)) return true;
        why = "MOVNTDQA/VMOVNTDQA requires a 128-bit memory source and an XMM destination";
        return false;
    case GuestOpcode::Movss:
    case GuestOpcode::Movsd: {
        const auto& dst = ins.operands[0];
        const uint16_t width = ins.opcode == GuestOpcode::Movss ? 32 : 64;
        if (ins.vex) {
            if (ins.operandCount == 2) {
                const auto& src = ins.operands[1];
                if (IsXmm(dst) && IsXmm(src)) return true;
                if (IsXmm(dst) && IsMemory(src) && src.width == width) return true;
                if (IsMemory(dst) && dst.width == width && IsXmm(src)) return true;
            } else if (ins.operandCount == 3) {
                const auto& src1 = ins.operands[1];
                const auto& src2 = ins.operands[2];
                if (IsXmm(dst) && IsXmm(src1) &&
                    (IsXmm(src2) || (IsMemory(src2) && src2.width == width))) return true;
            }
            why = "VEX scalar moves require XMM operands and an optional 32/64-bit memory lane";
            return false;
        }
        if (ins.operandCount != 2) break;
        const auto& src = ins.operands[1];
        if (IsXmm(dst) && IsXmm(src)) return true;
        if (IsXmm(dst) && IsMemory(src) && src.width == width) return true;
        if (IsMemory(dst) && dst.width == width && IsXmm(src)) return true;
        why = "scalar MOVSS/MOVSD move a single 32/64-bit lane through an XMM register";
        return false;
    }
    case GuestOpcode::Movlhps:
    case GuestOpcode::Movhlps:
        if (ins.vex && ins.operandCount == 3 && IsXmm(ins.operands[0]) &&
            IsXmm(ins.operands[1]) && IsXmm(ins.operands[2])) return true;
        if (!ins.vex && ins.operandCount == 2 && IsXmm(ins.operands[0]) &&
            IsXmm(ins.operands[1])) return true;
        why = "MOVLHPS/MOVHLPS move a 64-bit lane between XMM registers";
        return false;
    case GuestOpcode::Movhps:
    case GuestOpcode::Movlps: {
        const auto& dst = ins.operands[0];
        const auto& src = ins.operands[1];
        if (ins.vex && ins.operandCount == 3 && IsXmm(dst) && IsXmm(src) &&
            IsMemory(ins.operands[2]) && ins.operands[2].width == 64) return true;
        if (ins.vex && ins.operandCount == 2 && IsMemory(dst) &&
            dst.width == 64 && IsXmm(src)) return true;
        if (!ins.vex && ins.operandCount == 2) {
            if (IsXmm(dst) && IsMemory(src) && src.width == 64) return true;
            if (IsMemory(dst) && dst.width == 64 && IsXmm(src)) return true;
        }
        why = "MOVHPS/MOVLPS move a 64-bit lane through the high/low half of an XMM register";
        return false;
    }
    case GuestOpcode::VectorShift: {
        if (!ins.vex || ins.operandCount != 3) break;
        const auto& dst = ins.operands[0];
        const auto& src = ins.operands[1];
        if (ins.operands[2].kind != OperandKind::Immediate) break;
        if (ins.vectorShiftBytes) {
            // VPSLLDQ/VPSRLDQ are VEX.128 whole-register byte shifts with an
            // XMM register source.
            if (IsXmm(dst) && IsXmm(src)) return true;
            break;
        }
        if (!IsVector(dst) || !IsVector(src) || dst.width != src.width) break;
        return true;
    }
    case GuestOpcode::VectorRcpSqrt: {
        // Packed VRCpps/VRSQRTPS are two-operand VEX instructions; the scalar
        // forms keep their three-operand merge source.
        const auto& dst = ins.operands[0];
        const auto& src1 = ins.operands[1];
        if (ins.vex && ins.operandCount == 2 && IsVector(dst) &&
            IsVectorWidth(dst.width) &&
            (IsVector(src1) || (IsMemory(src1) && src1.width == dst.width)) &&
            (!IsVector(src1) || src1.width == dst.width)) return true;
        if (ins.vex && ins.operandCount == 3 && ins.vectorScalar && IsXmm(dst) &&
            IsXmm(src1) && (IsXmm(ins.operands[2]) ||
            (IsMemory(ins.operands[2]) && ins.operands[2].width == 32))) return true;
        why = "VEX reciprocal forms take a packed xmm/ymm source or a three-operand scalar XMM form";
        return false;
    }
    case GuestOpcode::VectorLogic:
    case GuestOpcode::VectorAdd:
    case GuestOpcode::VectorSub:
    case GuestOpcode::VectorMul:
    case GuestOpcode::VectorFma:
    case GuestOpcode::VectorDiv:
    case GuestOpcode::VectorMin:
    case GuestOpcode::VectorMax:
    case GuestOpcode::PackedAdd:
    case GuestOpcode::PackedSub:
    case GuestOpcode::PackedCompare: {
        if (ins.vex) {
            if (ins.operandCount != 3) break;
            const auto& dst = ins.operands[0];
            const auto& src1 = ins.operands[1];
            const auto& src2 = ins.operands[2];
            if (ins.vectorScalar) {
                if (IsXmm(dst) && IsXmm(src1) &&
                    (IsXmm(src2) || (IsMemory(src2) &&
                     src2.width == (ins.vectorDouble ? 64 : 32)))) return true;
                break;
            }
            if (!IsVector(dst) || !IsVector(src1) || dst.width != src1.width) break;
            if (!IsVectorWidth(dst.width)) break;
            if (IsVector(src2) && src2.width == dst.width) return true;
            if (IsMemory(src2)) {
                const uint16_t expected = ins.vectorScalar
                    ? uint16_t(ins.vectorDouble ? 64 : 32) : dst.width;
                if (src2.width == expected) return true;
            }
            why = "VEX vector instructions require matching vector registers and a full-width or scalar memory source";
            return false;
        }
        if (ins.operandCount != 2 || !IsXmm(ins.operands[0])) break;
        const auto& src = ins.operands[1];
        if (IsXmm(src)) return true;
        if (IsMemory(src)) {
            const bool scalar = ins.vectorScalar;
            const uint16_t expected = scalar ? uint16_t(ins.vectorDouble ? 64 : 32) : 128;
            if (src.width == expected) return true;
        }
        why = "vector instructions consume an XMM register or a full-width memory operand";
        return false;
    }
    case GuestOpcode::Cvtdq2ps:
    case GuestOpcode::Cvttps2dq:
    case GuestOpcode::Cvtps2dq:
        if (ins.operandCount == 2) {
            if (IsXmm(ins.operands[0]) &&
                (IsXmm(ins.operands[1]) ||
                 (IsMemory(ins.operands[1]) && ins.operands[1].width == 128))) return true;
            if (ins.vex && IsYmm(ins.operands[0]) &&
                (IsYmm(ins.operands[1]) ||
                 (IsMemory(ins.operands[1]) && ins.operands[1].width == 256))) return true;
        }
        why = "CVTDQ2PS/CVTTPS2DQ/CVTPS2DQ take an XMM/YMM register or a matching 128/256-bit memory source";
        return false;
    case GuestOpcode::Cvtps2pd: {
        if (ins.operandCount == 2) {
            if (IsXmm(ins.operands[0]) &&
                (IsXmm(ins.operands[1]) ||
                 (IsMemory(ins.operands[1]) && ins.operands[1].width == 64))) return true;
            if (ins.vex && IsYmm(ins.operands[0]) &&
                (IsXmm(ins.operands[1]) ||
                 (IsMemory(ins.operands[1]) && ins.operands[1].width == 128))) return true;
        }
        why = "CVTPS2PD/VCVTPS2PD take an XMM/YMM destination and a matching XMM or 64/128-bit memory source";
        return false;
    }
    case GuestOpcode::Cvtpd2ps: {
        if (ins.operandCount == 2 && IsXmm(ins.operands[0])) {
            if (IsXmm(ins.operands[1]) ||
                (IsMemory(ins.operands[1]) && ins.operands[1].width == 128)) return true;
            // VEX.256.66.0F 5A still writes XMM1; only the source is YMM/m256.
            if (ins.vex && (IsYmm(ins.operands[1]) ||
                (IsMemory(ins.operands[1]) && ins.operands[1].width == 256))) return true;
        }
        why = "CVTPD2PS/VCVTPD2PS take an XMM destination and an XMM/m128 or (VEX) YMM/m256 source";
        return false;
    }
    case GuestOpcode::VectorCompare:
        if (ins.operandCount == 2 && IsXmm(ins.operands[0]) &&
            (IsXmm(ins.operands[1]) || (IsMemory(ins.operands[1]) &&
             ins.operands[1].width == (ins.vectorDouble ? 64 : 32)))) return true;
        why = "scalar compares consume an XMM register or a 32/64-bit memory operand";
        return false;
    case GuestOpcode::Cvtsi2ss:
    case GuestOpcode::Cvtsi2sd:
        if (ins.operandCount == 3 && ins.vex && IsXmm(ins.operands[0]) &&
            IsXmm(ins.operands[1]) &&
            (IsRegister(ins.operands[2]) || IsMemory(ins.operands[2])) &&
            (ins.operands[2].width == 32 || ins.operands[2].width == 64)) return true;
        if (ins.operandCount == 2 && IsXmm(ins.operands[0]) &&
            (IsRegister(ins.operands[1]) || IsMemory(ins.operands[1])) &&
            (ins.operands[1].width == 32 || ins.operands[1].width == 64)) return true;
        why = "CVTSI2SS/CVTSI2SD take a 32/64-bit GPR or memory source";
        return false;
    case GuestOpcode::Cvttss2si:
    case GuestOpcode::Cvttsd2si:
    case GuestOpcode::Cvtss2si:
    case GuestOpcode::Cvtsd2si:
        if (ins.operandCount == 2 && IsRegister(ins.operands[0]) &&
            (ins.operands[0].width == 32 || ins.operands[0].width == 64) &&
            (IsXmm(ins.operands[1]) || (IsMemory(ins.operands[1]) &&
             ins.operands[1].width == ((ins.opcode == GuestOpcode::Cvttss2si ||
                 ins.opcode == GuestOpcode::Cvtss2si) ? 32 : 64)))) return true;
        why = "CVTTSS2SI/CVTTSD2SI/CVTSS2SI/CVTSD2SI take an XMM or memory source and a GPR destination";
        return false;
    case GuestOpcode::Cvtss2sd:
    case GuestOpcode::Cvtsd2ss: {
        const uint16_t scalarWidth = ins.opcode == GuestOpcode::Cvtss2sd ? 32 : 64;
        if (ins.vex) {
            if (ins.operandCount == 3 && IsXmm(ins.operands[0]) &&
                IsXmm(ins.operands[1]) &&
                (IsXmm(ins.operands[2]) || (IsMemory(ins.operands[2]) &&
                 ins.operands[2].width == scalarWidth))) return true;
            why = "VEX VCVTSS2SD/VCVTSD2SS need two XMM sources and an XMM or scalar memory source";
            return false;
        }
        if (ins.operandCount == 2 && IsXmm(ins.operands[0]) &&
            (IsXmm(ins.operands[1]) || (IsMemory(ins.operands[1]) &&
             ins.operands[1].width == scalarWidth))) return true;
        why = "CVTSS2SD/CVTSD2SS convert one scalar lane";
        return false;
    }
    case GuestOpcode::Ldmxcsr:
    case GuestOpcode::Stmxcsr:
        if (ins.operandCount == 1 && IsMemory(ins.operands[0]) && ins.operands[0].width == 32) return true;
        why = "LDMXCSR/STMXCSR operate on a 32-bit memory operand";
        return false;
    case GuestOpcode::Cmov:
        if (ins.operandCount == 2 && IsRegister(ins.operands[0]) &&
            (ins.operands[0].width == 16 || ins.operands[0].width == 32 || ins.operands[0].width == 64) &&
            IsReadable(ins.operands[1]) && ins.operands[1].width == ins.operands[0].width) return true;
        why = "CMOVcc moves a same-width register or memory source into a 16/32/64-bit GPR";
        return false;
    case GuestOpcode::Mul:
    case GuestOpcode::Imul1:
    case GuestOpcode::Div:
    case GuestOpcode::Idiv:
        if (ins.operandCount == 1 && IsReadable(ins.operands[0]) && IsWidth(ins.operands[0].width)) return true;
        why = "one-operand MUL/IMUL/DIV/IDIV expect a register or memory operand";
        return false;
    case GuestOpcode::Setcc:
        if (ins.operandCount == 1 && (IsRegister(ins.operands[0]) || IsMemory(ins.operands[0])) &&
            ins.operands[0].width == 8) return true;
        why = "SETcc supports an 8-bit register or memory destination only";
        return false;
    case GuestOpcode::BitScan:
        if (ins.operandCount == 2 && IsRegister(ins.operands[0]) &&
            (ins.operands[0].width == 16 || ins.operands[0].width == 32 || ins.operands[0].width == 64) &&
            IsReadable(ins.operands[1]) && ins.operands[1].width == ins.operands[0].width) return true;
        why = "BSF/BSR take a same-width 16/32/64-bit register or memory source";
        return false;
    case GuestOpcode::BitTest:
        if (ins.operandCount != 2 || !IsWidth(ins.operands[0].width) || ins.operands[0].width == 8) break;
        if (!IsRegister(ins.operands[0]) && !IsMemory(ins.operands[0])) break;
        if (IsRegister(ins.operands[1])) {
            if (ins.operands[1].width == ins.operands[0].width) return true;
        } else if (IsImmediate(ins.operands[1])) {
            return true;
        }
        why = "BT/BTS/BTR/BTC take a 16/32/64-bit destination and a same-width register or immediate bit offset";
        return false;
    case GuestOpcode::Popcnt:
    case GuestOpcode::Lzcnt:
    case GuestOpcode::Tzcnt:
        if (ins.operandCount == 2 && IsRegister(ins.operands[0]) &&
            (ins.operands[0].width == 16 || ins.operands[0].width == 32 || ins.operands[0].width == 64) &&
            IsReadable(ins.operands[1]) && ins.operands[1].width == ins.operands[0].width) return true;
        why = "POPCNT/LZCNT/TZCNT take a same-width 16/32/64-bit register or memory source";
        return false;
    case GuestOpcode::StringMove:
        if (ins.operandCount != 0) break;
        if (ins.rep == RepPrefix::Repne) {
            why = "REPNE is not valid for MOVS/STOS string operations";
            return false;
        }
        if (ins.stringElementBits == 8 || ins.stringElementBits == 16 ||
            ins.stringElementBits == 32 || ins.stringElementBits == 64) return true;
        why = "string element width is not supported";
        return false;
    case GuestOpcode::StringCompare:
    case GuestOpcode::StringLoad:
        if (ins.operandCount != 0) break;
        if (ins.opcode == GuestOpcode::StringLoad && ins.rep == RepPrefix::Repne) {
            why = "REPNE is not valid for LODS";
            return false;
        }
        if (ins.stringElementBits == 8 || ins.stringElementBits == 16 ||
            ins.stringElementBits == 32 || ins.stringElementBits == 64) return true;
        why = "string element width is not supported";
        return false;
    case GuestOpcode::Cmpxchg:
    case GuestOpcode::Xadd:
        if (ins.operandCount != 2 || !IsWidth(ins.operands[0].width) ||
            ins.operands[0].width != ins.operands[1].width) break;
        if (!(IsRegister(ins.operands[0]) || IsMemory(ins.operands[0])) ||
            !IsRegister(ins.operands[1])) break;
        if (IsMemory(ins.operands[0]) || IsRegister(ins.operands[0])) return true;
        break;
    case GuestOpcode::Cmpxchg8b:
        if (ins.operandCount == 1 && IsMemory(ins.operands[0]) &&
            (ins.operands[0].width == 64 || ins.operands[0].width == 128)) return true;
        why = "CMPXCHG8B/CMPXCHG16B require a 64/128-bit memory operand";
        return false;
    case GuestOpcode::Xchg:
        if (ins.operandCount == 2 && IsWidth(ins.operands[0].width) &&
            ins.operands[0].width == ins.operands[1].width &&
            (IsRegister(ins.operands[0]) || IsMemory(ins.operands[0])) &&
            (IsRegister(ins.operands[1]) || IsMemory(ins.operands[1]))) {
            if (!(IsMemory(ins.operands[0]) && IsMemory(ins.operands[1]))) return true;
        }
        why = "XCHG supports register/memory operands of one width";
        return false;
    case GuestOpcode::Fence:
        if (ins.operandCount == 0) return true;
        why = "fence and PAUSE instructions take no operands";
        return false;
    case GuestOpcode::Cpuid:
    case GuestOpcode::Rdtsc:
    case GuestOpcode::Rdtscp:
    case GuestOpcode::Xgetbv:
    case GuestOpcode::Xsetbv:
        if (ins.operandCount == 0) return true;
        why = "CPUID/RDTSC/RDTSCP/XGETBV/XSETBV take no explicit operands";
        return false;
    case GuestOpcode::Xsave:
    case GuestOpcode::Xrstor:
    case GuestOpcode::Fxsave:
    case GuestOpcode::Fxrstor:
        if (ins.operandCount == 1 && IsMemory(ins.operands[0])) return true;
        why = "XSAVE/XRSTOR/FXSAVE/FXRSTOR require a memory operand";
        return false;
    case GuestOpcode::Cld:
    case GuestOpcode::Std:
        if (ins.operandCount == 0) return true;
        why = "CLD/STD do not take operands";
        return false;
    case GuestOpcode::X87: {
        if (ins.x87 == X87Op::Fnstenv || ins.x87 == X87Op::Fldenv) {
            if (ins.operandCount == 1 && IsMemory(ins.operands[0]) &&
                ins.operands[0].width == 224) return true;
            why = "FNSTENV/FLDENV require one 28-byte memory operand";
            return false;
        }
        if (ins.operandCount > 2) break;
        for (uint8_t i = 0; i < ins.operandCount; ++i) {
            const auto& operand = ins.operands[i];
            if (operand.kind == OperandKind::X87) continue;
            if (IsMemory(operand) && (operand.width == 16 || operand.width == 32 ||
                operand.width == 64 || operand.width == 80)) continue;
            // FNSTSW AX/FSTSW AX is the only register form.
            if (ins.x87 == X87Op::Fstsw && IsRegister(operand) &&
                operand.reg == 0 && operand.width == 16) continue;
            why = "x87 operands must be ST(i), AX for FNSTSW, or a 16/32/64/80-bit memory location";
            return false;
        }
        return true;
    }
    case GuestOpcode::Movddup:
        if (ins.operandCount == 2 && IsXmm(ins.operands[0]) &&
            (IsXmm(ins.operands[1]) || (IsMemory(ins.operands[1]) && ins.operands[1].width == 64))) return true;
        why = "MOVDDUP takes an XMM register or 64-bit memory source";
        return false;
    case GuestOpcode::Lddqu:
        if (ins.operandCount == 2 && IsXmm(ins.operands[0]) &&
            IsMemory(ins.operands[1]) && ins.operands[1].width == 128) return true;
        why = "LDDQU requires a 128-bit memory source";
        return false;
    case GuestOpcode::Pshufb:
    case GuestOpcode::Pmulld:
    case GuestOpcode::Pminsd:
    case GuestOpcode::Pmaxsd:
    case GuestOpcode::Ptest:
        if (ins.vex && (ins.opcode == GuestOpcode::Pshufb || ins.opcode == GuestOpcode::Pmulld)) {
            if (ins.operandCount == 3 && IsVector(ins.operands[0]) &&
                IsVector(ins.operands[1]) && ins.operands[0].width == ins.operands[1].width &&
                IsVectorWidth(ins.operands[0].width) &&
                (IsVector(ins.operands[2]) || (IsMemory(ins.operands[2]) &&
                 ins.operands[2].width == ins.operands[0].width))) return true;
            why = "VEX PSHUFB/PMULLD take matching vector registers and a full-width memory source";
            return false;
        }
        if (ins.operandCount == 2 && IsXmm(ins.operands[0]) &&
            (IsXmm(ins.operands[1]) || (IsMemory(ins.operands[1]) && ins.operands[1].width == 128))) return true;
        why = "this packed SSE instruction takes an XMM register or 128-bit memory source";
        return false;
    case GuestOpcode::VectorMisc: {
        const auto& dst = ins.operands[0];
        const auto& src1 = ins.operands[1];
        switch (ins.vectorMisc) {
        case VectorMiscOp::Shuf:
            if (ins.vex) {
                if (ins.operandCount == 4 && IsVector(dst) && IsVectorWidth(dst.width) &&
                    IsVector(src1) && src1.width == dst.width &&
                    (IsVector(ins.operands[2]) || IsMemory(ins.operands[2])) &&
                    ins.operands[2].width == dst.width &&
                    IsImmediate(ins.operands[3]) && ins.operands[3].width == 8) return true;
                why = "VSHUFPS/VSHUFPD take matching XMM/YMM sources and imm8";
                return false;
            }
            if (ins.operandCount == 3 && IsXmm(dst) &&
                (IsXmm(src1) || (IsMemory(src1) && src1.width == 128)) &&
                IsImmediate(ins.operands[2]) && ins.operands[2].width == 8) return true;
            why = "SHUFPS/SHUFPD take an XMM destination, XMM/m128 source and imm8";
            return false;
        case VectorMiscOp::Insertps:
            // INSERTPS/VINSERTPS always write an XMM destination. The source
            // is an XMM register or a true 32-bit memory operand; the decoder
            // rejects EVEX before this check.
            if (ins.vex && ins.operandCount == 4 && IsXmm(dst) && IsXmm(src1) &&
                (IsXmm(ins.operands[2]) ||
                 (IsMemory(ins.operands[2]) && ins.operands[2].width == 32)) &&
                IsImmediate(ins.operands[3]) && ins.operands[3].width == 8) return true;
            if (!ins.vex && ins.operandCount == 3 && IsXmm(dst) &&
                (IsXmm(src1) || (IsMemory(src1) && src1.width == 32)) &&
                IsImmediate(ins.operands[2]) && ins.operands[2].width == 8) return true;
            why = "INSERTPS/VINSERTPS take XMM operands, an XMM or 32-bit memory source, and imm8";
            return false;
        case VectorMiscOp::Extractps:
        case VectorMiscOp::Pextr:
            if (ins.operandCount == 3 &&
                (IsRegister(dst) || IsMemory(dst)) && IsXmm(src1) &&
                IsImmediate(ins.operands[2]) && ins.operands[2].width == 8) return true;
            why = "EXTRACTPS/PEXTR take a GPR or memory destination, XMM source and imm8";
            return false;
        case VectorMiscOp::Pinsr:
            if (ins.vex && ins.operandCount == 4 && IsXmm(dst) && IsXmm(src1) &&
                (IsRegister(ins.operands[2]) || IsMemory(ins.operands[2])) &&
                IsImmediate(ins.operands[3]) && ins.operands[3].width == 8) return true;
            if (!ins.vex && ins.operandCount == 3 && IsXmm(dst) &&
                (IsRegister(src1) || IsMemory(src1)) && IsImmediate(ins.operands[2]) &&
                ins.operands[2].width == 8) return true;
            why = "PINSR takes an XMM destination, GPR/memory element and imm8; VEX PINSR also takes the merge source";
            return false;
        case VectorMiscOp::Pmovmskb:
            if (ins.operandCount == 2 && IsRegister(dst) && dst.width == 32 &&
                (IsXmm(src1) || (ins.vex && IsYmm(src1)))) return true;
            why = "PMOVMSKB/VPMOVMSKB take a 32-bit GPR destination and an XMM source, or a YMM source with VEX";
            return false;
        case VectorMiscOp::Movmskpd:
            if (ins.operandCount == 2 && IsRegister(dst) && dst.width == 32 &&
                (IsXmm(src1) || (ins.vex && IsYmm(src1)))) return true;
            why = "VMOVMSKPD/MOVMSKPD take a 32-bit GPR destination and an XMM source, or a YMM source with VEX";
            return false;
        case VectorMiscOp::Movmskps:
            if (ins.operandCount == 2 && IsRegister(dst) && dst.width == 32 &&
                (IsXmm(src1) || (ins.vex && IsYmm(src1)))) return true;
            why = "VMOVMSKPS/MOVMSKPS take a 32-bit GPR destination and an XMM source, or a YMM source with VEX";
            return false;
        case VectorMiscOp::Pcmpestri:
        case VectorMiscOp::Pcmpistrm:
        case VectorMiscOp::Pcmpistri:
            // VPCMPESTRI/VPCMPISTRM/VPCMPISTRI xmm1, xmm2/m128, imm8. Both
            // explicit operands are sources; VEX.L must be 128-bit.
            if (ins.vex && ins.operandCount == 3 && IsXmm(dst) &&
                (IsXmm(src1) || (IsMemory(src1) && src1.width == 128)) &&
                IsImmediate(ins.operands[2]) && ins.operands[2].width == 8) return true;
            why = "VPCMPESTRI/VPCMPISTRM/VPCMPISTRI take an XMM register, XMM/m128 source and imm8";
            return false;
        case VectorMiscOp::Vcmpss:
            if (ins.operandCount != 4 || !IsImmediate(ins.operands[3])) break;
            if (ins.vectorScalar) {
                const uint16_t width = ins.vectorDouble ? 64 : 32;
                if (IsXmm(dst) && IsXmm(src1) &&
                    (IsXmm(ins.operands[2]) ||
                     (IsMemory(ins.operands[2]) && ins.operands[2].width == width))) return true;
            } else if (IsVector(dst) && IsVectorWidth(dst.width) &&
                       IsVector(src1) && src1.width == dst.width &&
                       (IsVector(ins.operands[2]) && ins.operands[2].width == dst.width ||
                        (IsMemory(ins.operands[2]) && ins.operands[2].width == dst.width))) {
                return true;
            }
            why = "VCMPSD/VCMPSS take an XMM merge source; VCMPPS/VCMPPD take matching XMM/YMM operands and imm8";
            return false;
        case VectorMiscOp::VextractI128:
            if (ins.operandCount == 3 && (IsXmm(dst) || IsMemory(dst)) &&
                IsYmm(src1) && IsImmediate(ins.operands[2])) return true;
            why = "VEXTRACTI128 takes an XMM/m128 destination, YMM source and imm8";
            return false;
        case VectorMiscOp::VinsertI128:
            if (ins.operandCount == 4 && IsYmm(dst) && IsYmm(src1) &&
                (IsXmm(ins.operands[2]) || (IsMemory(ins.operands[2]) &&
                 ins.operands[2].width == 128)) && IsImmediate(ins.operands[3])) return true;
            why = "VINSERTI128/VINSERTF128 take YMM destination/source, XMM/m128 lane and imm8";
            return false;
        case VectorMiscOp::Vperm2I128:
            if (ins.operandCount == 4 && IsYmm(dst) && IsYmm(src1) &&
                (IsYmm(ins.operands[2]) || (IsMemory(ins.operands[2]) &&
                 ins.operands[2].width == 256)) && IsImmediate(ins.operands[3])) return true;
            why = "VPERM2I128/VPERM2F128 take two YMM sources and imm8";
            return false;
        case VectorMiscOp::Vbroadcast:
            // VEX.128 forms (for example vpbroadcastq xmm0, xmm0) replicate
            // the low scalar across the 128-bit destination; VEX.256 forms
            // replicate it across all lanes of the YMM destination.
            if (ins.operandCount == 2 && (IsYmm(dst) || IsXmm(dst)) &&
                (IsXmm(src1) || (IsMemory(src1) && src1.width == ins.vectorSourceBits))) return true;
            why = "VBROADCAST takes an XMM/YMM destination and an XMM or scalar memory source";
            return false;
        case VectorMiscOp::Vbroadcast128:
            if (ins.operandCount == 2 && IsYmm(dst) && IsMemory(src1) &&
                src1.width == 128) return true;
            why = "VBROADCASTF128 takes a YMM destination and a 128-bit memory source";
            return false;
        case VectorMiscOp::PmovSignExtend:
        case VectorMiscOp::PmovZeroExtend:
            if (ins.operandCount == 2 &&
                (IsXmm(dst) || (ins.vex && IsYmm(dst))) &&
                (IsXmm(src1) || IsMemory(src1))) return true;
            why = "PMOVSX/PMOVZX take an XMM/YMM destination and XMM/memory source";
            return false;
        case VectorMiscOp::VpermQ:
            if (ins.operandCount == 3 && IsYmm(dst) &&
                (IsYmm(src1) || (IsMemory(src1) && src1.width == 256)) &&
                IsImmediate(ins.operands[2]) && ins.operands[2].width == 8) return true;
            why = "VPERMQ takes a YMM destination, YMM/m256 source and imm8";
            return false;
        case VectorMiscOp::MoveSldup:
        case VectorMiscOp::MoveShdup:
            if (ins.operandCount != 2) break;
            if (ins.vex) {
                if (IsVector(dst) && IsVectorWidth(dst.width) &&
                    (IsVector(src1) && src1.width == dst.width ||
                     (IsMemory(src1) && src1.width == dst.width))) return true;
                why = "VMOVSLDUP/VMOVSHDUP take matching XMM/YMM registers or a full-width memory source";
                return false;
            }
            if (IsXmm(dst) &&
                (IsXmm(src1) || (IsMemory(src1) && src1.width == 128))) return true;
            why = "MOVSLDUP/MOVSHDUP take an XMM destination and XMM/m128 source";
            return false;
        case VectorMiscOp::Vpermil:
            // VPERMILPS/PD use the two-operand form when the selector is an
            // immediate (dst, xmm/mem, imm8), and the three-operand form when
            // it is a vector (dst, selector, source). The memory-control form
            // decodes as dst, mem, imm8, so the generic same-width rule that
            // requires a vector first source would reject legal code.
            if (ins.operandCount == 3 && IsVector(dst) &&
                (IsVector(src1) || (IsMemory(src1) && src1.width == dst.width)) &&
                (IsImmediate(ins.operands[2]) ||
                 (IsVector(ins.operands[2]) && ins.operands[2].width == dst.width))) return true;
            why = "VPERMILPS/PD takes a vector destination, xmm/memory source and imm8 or vector selector";
            return false;
        default: break;
        }
        if (IsVector(dst)) {
            if (ins.vex) {
                if (ins.operandCount < 3 || ins.operandCount > 4) break;
                if (!IsVector(src1) || src1.width != dst.width) break;
                const auto& src2 = ins.operands[2];
                if (ins.operandCount == 3) {
                    if ((IsVector(src2) && src2.width == dst.width) ||
                        (IsMemory(src2)) || IsImmediate(src2)) return true;
                } else if ((IsVector(src2) && src2.width == dst.width) ||
                           IsMemory(src2) || IsImmediate(src2)) {
                    const auto& src3 = ins.operands[3];
                    if (IsImmediate(src3) || IsVector(src3) || IsMemory(src3)) return true;
                }
            } else if (ins.operandCount == 2) {
                if (IsXmm(src1) || (IsMemory(src1) && src1.width == 128)) return true;
            } else if (ins.operandCount == 3) {
                if ((IsXmm(src1) || (IsMemory(src1) && src1.width == 128)) &&
                    (IsImmediate(ins.operands[2]) || IsXmm(ins.operands[2]))) return true;
            }
        }
        why = "this vector operation requires same-width vector operands and optional imm8";
        return false;
    }
    case GuestOpcode::Pshufd: {
        if (ins.operandCount == 3 && IsVector(ins.operands[0]) && IsImmediate(ins.operands[2]) &&
            ins.operands[2].width == 8 && IsVectorWidth(ins.operands[0].width) &&
            (IsVector(ins.operands[1]) || (IsMemory(ins.operands[1]) &&
             ins.operands[1].width == ins.operands[0].width))) return true;
        why = "VPSHUFD takes a vector destination, vector/memory source and an 8-bit immediate";
        return false;
    }
    case GuestOpcode::Broadcastss:
        if (ins.operandCount == 2 && IsVector(ins.operands[0]) &&
            IsVectorWidth(ins.operands[0].width) &&
            ((IsMemory(ins.operands[1]) && ins.operands[1].width == 32) ||
             IsXmm(ins.operands[1]))) return true;
        why = "VBROADCASTSS needs a 32-bit memory source or an XMM source";
        return false;
    case GuestOpcode::ZeroUpper:
    case GuestOpcode::ZeroAll:
        if (ins.operandCount == 0) return true;
        why = "VZEROUPPER/VZEROALL take no operands";
        return false;
    case GuestOpcode::Roundps:
    case GuestOpcode::Roundpd:
    case GuestOpcode::Roundss:
        if (ins.opcode == GuestOpcode::Roundss && ins.vex && ins.operandCount == 4 &&
            IsXmm(ins.operands[0]) && IsXmm(ins.operands[1]) &&
            (IsXmm(ins.operands[2]) || (IsMemory(ins.operands[2]) &&
             ins.operands[2].width == 32)) && IsImmediate(ins.operands[3]) &&
            ins.operands[3].width == 8) return true;
        if (ins.operandCount == 3 && IsVector(ins.operands[0]) && IsImmediate(ins.operands[2]) &&
            ins.operands[2].width == 8 &&
            (IsVector(ins.operands[1]) || (IsMemory(ins.operands[1]) &&
             ins.operands[1].width == ((ins.opcode == GuestOpcode::Roundps ||
                                        ins.opcode == GuestOpcode::Roundpd)
                 ? ins.operands[0].width : 32)))) return true;
        why = "ROUNDPS/ROUNDPD/ROUNDSS take a vector or memory source and an 8-bit immediate";
        return false;
    default:
        if (IsBinary(ins.opcode) && ins.operandCount == 2) {
            const auto& dst = ins.operands[0];
            const auto& src = ins.operands[1];
            if (!IsWritable(dst) || !IsWidth(dst.width)) break;
            if (IsImmediate(src)) return true;
            if (!IsReadable(src)) break;
            if (src.kind != OperandKind::Immediate && src.width != dst.width) break;
            if (IsMemory(dst) && IsMemory(src)) break;
            return true;
        }
        if (IsUnary(ins.opcode) && ins.operandCount == 1 && IsWritable(ins.operands[0])) return true;
        if (IsShift(ins.opcode) && ins.operandCount == 2 && IsWritable(ins.operands[0])) {
            const auto& count = ins.operands[1];
            if (IsImmediate(count) && count.width == 8) return true;
            if (IsRegister(count) && count.width == 8 && count.reg == 1) return true; // CL
        }
        break;
    }
    why = "unsupported operand count, width, or combination";
    return false;
}
} // namespace

bool BlockTranslator::Translate(const Memory::IVirtualMemory& memory, uint64_t address,
                                BasicBlock& block, std::string& error) const {
    if (!maxInstructions_) { error = "Basic-block instruction limit is zero."; return false; }
    block = {};
    block.guestAddress = address;
    uint64_t pc = address;
    const bool traceWindow = traceStart_ < traceEnd_;
    for (size_t i = 0; i < maxInstructions_; ++i) {
        // Keep the register-trace window instruction-exact without forcing
        // one-instruction blocks for the whole run: stop before entering the
        // window, then stop after each instruction inside it.
        if (traceWindow && !block.instructions.empty() &&
            pc >= traceStart_ && pc < traceEnd_) break;
        DecodedInstruction ins;
        if (!decoder_.DecodeOne(memory, pc, ins, error)) return false;
        std::string formError;
        if (!IsSupportedForm(ins, formError)) {
            std::ostringstream out;
            out << "Unsupported guest instruction at RIP 0x" << std::hex << ins.address
                << " bytes=";
            for (uint8_t index = 0; index < ins.length; ++index) {
                if (index) out << ' ';
                out << std::setw(2) << std::setfill('0') << unsigned(ins.bytes[index]);
            }
            out << " (" << ins.text << "): " << formError;
            error = out.str();
            return false;
        }
        block.sourceBytes.insert(block.sourceBytes.end(), ins.bytes.begin(), ins.bytes.begin() + ins.length);
        block.instructions.push_back(std::move(ins));
        pc = block.instructions.back().nextAddress;
        block.sequentialAddress = pc;
        if (block.instructions.back().controlFlow) {
            block.endsAtControlFlow = true;
            break;
        }
        if (traceWindow && pc >= traceStart_ && pc < traceEnd_) break;
    }
    return true;
}

} // namespace Layra::Core::Cpu::Recompiler
