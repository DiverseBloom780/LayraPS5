// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "instruction_decoder.h"

#include <Zydis/Zydis.h>
#include <array>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <string>

namespace Layra::Core::Cpu::Recompiler {
namespace {

bool MapRegister(ZydisRegister reg, uint8_t& index) {
    // Every 8/16/32-bit view shares its 64-bit register index. High-byte
    // registers (AH/BH/CH/DH) are rejected explicitly: the guest register file
    // models only the architectural low bits of each GPR.
    switch (reg) {
    case ZYDIS_REGISTER_AL:
    case ZYDIS_REGISTER_AX:
    case ZYDIS_REGISTER_EAX:
    case ZYDIS_REGISTER_RAX: index = 0; return true;
    case ZYDIS_REGISTER_CL:
    case ZYDIS_REGISTER_CX:
    case ZYDIS_REGISTER_ECX:
    case ZYDIS_REGISTER_RCX: index = 1; return true;
    case ZYDIS_REGISTER_DL:
    case ZYDIS_REGISTER_DX:
    case ZYDIS_REGISTER_EDX:
    case ZYDIS_REGISTER_RDX: index = 2; return true;
    case ZYDIS_REGISTER_BL:
    case ZYDIS_REGISTER_BX:
    case ZYDIS_REGISTER_EBX:
    case ZYDIS_REGISTER_RBX: index = 3; return true;
    case ZYDIS_REGISTER_SPL:
    case ZYDIS_REGISTER_SP:
    case ZYDIS_REGISTER_ESP:
    case ZYDIS_REGISTER_RSP: index = 4; return true;
    case ZYDIS_REGISTER_BPL:
    case ZYDIS_REGISTER_BP:
    case ZYDIS_REGISTER_EBP:
    case ZYDIS_REGISTER_RBP: index = 5; return true;
    case ZYDIS_REGISTER_SIL:
    case ZYDIS_REGISTER_SI:
    case ZYDIS_REGISTER_ESI:
    case ZYDIS_REGISTER_RSI: index = 6; return true;
    case ZYDIS_REGISTER_DIL:
    case ZYDIS_REGISTER_DI:
    case ZYDIS_REGISTER_EDI:
    case ZYDIS_REGISTER_RDI: index = 7; return true;
    case ZYDIS_REGISTER_R8B:
    case ZYDIS_REGISTER_R8W:
    case ZYDIS_REGISTER_R8D:
    case ZYDIS_REGISTER_R8: index = 8; return true;
    case ZYDIS_REGISTER_R9B:
    case ZYDIS_REGISTER_R9W:
    case ZYDIS_REGISTER_R9D:
    case ZYDIS_REGISTER_R9: index = 9; return true;
    case ZYDIS_REGISTER_R10B:
    case ZYDIS_REGISTER_R10W:
    case ZYDIS_REGISTER_R10D:
    case ZYDIS_REGISTER_R10: index = 10; return true;
    case ZYDIS_REGISTER_R11B:
    case ZYDIS_REGISTER_R11W:
    case ZYDIS_REGISTER_R11D:
    case ZYDIS_REGISTER_R11: index = 11; return true;
    case ZYDIS_REGISTER_R12B:
    case ZYDIS_REGISTER_R12W:
    case ZYDIS_REGISTER_R12D:
    case ZYDIS_REGISTER_R12: index = 12; return true;
    case ZYDIS_REGISTER_R13B:
    case ZYDIS_REGISTER_R13W:
    case ZYDIS_REGISTER_R13D:
    case ZYDIS_REGISTER_R13: index = 13; return true;
    case ZYDIS_REGISTER_R14B:
    case ZYDIS_REGISTER_R14W:
    case ZYDIS_REGISTER_R14D:
    case ZYDIS_REGISTER_R14: index = 14; return true;
    case ZYDIS_REGISTER_R15B:
    case ZYDIS_REGISTER_R15W:
    case ZYDIS_REGISTER_R15D:
    case ZYDIS_REGISTER_R15: index = 15; return true;
    default: return false;
    }
}

/// Every Jcc alias collapses onto one conditional form plus its condition
/// code, so the translator and emitter never need alias-specific handling.
bool MapHighByteRegister(ZydisRegister reg, uint8_t& index) {
    switch (reg) {
    case ZYDIS_REGISTER_AH: index = 0; return true;
    case ZYDIS_REGISTER_CH: index = 1; return true;
    case ZYDIS_REGISTER_DH: index = 2; return true;
    case ZYDIS_REGISTER_BH: index = 3; return true;
    default: return false;
    }
}

bool MapXmmRegister(ZydisRegister reg, uint8_t& index) {
    switch (reg) {
    case ZYDIS_REGISTER_XMM0: index = 0; return true;
    case ZYDIS_REGISTER_XMM1: index = 1; return true;
    case ZYDIS_REGISTER_XMM2: index = 2; return true;
    case ZYDIS_REGISTER_XMM3: index = 3; return true;
    case ZYDIS_REGISTER_XMM4: index = 4; return true;
    case ZYDIS_REGISTER_XMM5: index = 5; return true;
    case ZYDIS_REGISTER_XMM6: index = 6; return true;
    case ZYDIS_REGISTER_XMM7: index = 7; return true;
    case ZYDIS_REGISTER_XMM8: index = 8; return true;
    case ZYDIS_REGISTER_XMM9: index = 9; return true;
    case ZYDIS_REGISTER_XMM10: index = 10; return true;
    case ZYDIS_REGISTER_XMM11: index = 11; return true;
    case ZYDIS_REGISTER_XMM12: index = 12; return true;
    case ZYDIS_REGISTER_XMM13: index = 13; return true;
    case ZYDIS_REGISTER_XMM14: index = 14; return true;
    case ZYDIS_REGISTER_XMM15: index = 15; return true;
    default: return false;
    }
}

bool MapYmmRegister(ZydisRegister reg, uint8_t& index) {
    switch (reg) {
    case ZYDIS_REGISTER_YMM0: index = 0; return true;
    case ZYDIS_REGISTER_YMM1: index = 1; return true;
    case ZYDIS_REGISTER_YMM2: index = 2; return true;
    case ZYDIS_REGISTER_YMM3: index = 3; return true;
    case ZYDIS_REGISTER_YMM4: index = 4; return true;
    case ZYDIS_REGISTER_YMM5: index = 5; return true;
    case ZYDIS_REGISTER_YMM6: index = 6; return true;
    case ZYDIS_REGISTER_YMM7: index = 7; return true;
    case ZYDIS_REGISTER_YMM8: index = 8; return true;
    case ZYDIS_REGISTER_YMM9: index = 9; return true;
    case ZYDIS_REGISTER_YMM10: index = 10; return true;
    case ZYDIS_REGISTER_YMM11: index = 11; return true;
    case ZYDIS_REGISTER_YMM12: index = 12; return true;
    case ZYDIS_REGISTER_YMM13: index = 13; return true;
    case ZYDIS_REGISTER_YMM14: index = 14; return true;
    case ZYDIS_REGISTER_YMM15: index = 15; return true;
    default: return false;
    }
}

bool MapX87Register(ZydisRegister reg, uint8_t& index) {
    switch (reg) {
    case ZYDIS_REGISTER_ST0: index = 0; return true;
    case ZYDIS_REGISTER_ST1: index = 1; return true;
    case ZYDIS_REGISTER_ST2: index = 2; return true;
    case ZYDIS_REGISTER_ST3: index = 3; return true;
    case ZYDIS_REGISTER_ST4: index = 4; return true;
    case ZYDIS_REGISTER_ST5: index = 5; return true;
    case ZYDIS_REGISTER_ST6: index = 6; return true;
    case ZYDIS_REGISTER_ST7: index = 7; return true;
    default: return false;
    }
}

bool MapCondition(ZydisMnemonic mnemonic, Condition& condition) {
    switch (mnemonic) {
    case ZYDIS_MNEMONIC_JO: condition = Condition::Overflow; return true;
    case ZYDIS_MNEMONIC_JNO: condition = Condition::NoOverflow; return true;
    // Zydis canonicalizes aliases (JE->JZ, JAE->JNB, ...), so only its
    // canonical mnemonic table needs to be mapped here.
    case ZYDIS_MNEMONIC_JB: condition = Condition::Below; return true;
    case ZYDIS_MNEMONIC_JNB: condition = Condition::AboveOrEqual; return true;
    case ZYDIS_MNEMONIC_JZ: condition = Condition::Equal; return true;
    case ZYDIS_MNEMONIC_JNZ: condition = Condition::NotEqual; return true;
    case ZYDIS_MNEMONIC_JBE: condition = Condition::BelowOrEqual; return true;
    case ZYDIS_MNEMONIC_JNBE: condition = Condition::Above; return true;
    case ZYDIS_MNEMONIC_JS: condition = Condition::Sign; return true;
    case ZYDIS_MNEMONIC_JNS: condition = Condition::NoSign; return true;
    case ZYDIS_MNEMONIC_JP: condition = Condition::Parity; return true;
    case ZYDIS_MNEMONIC_JNP: condition = Condition::NoParity; return true;
    case ZYDIS_MNEMONIC_JL: condition = Condition::Less; return true;
    case ZYDIS_MNEMONIC_JNL: condition = Condition::GreaterOrEqual; return true;
    case ZYDIS_MNEMONIC_JLE: condition = Condition::LessOrEqual; return true;
    case ZYDIS_MNEMONIC_JNLE: condition = Condition::Greater; return true;
    default: return false;
    }
}

bool MapOpcode(ZydisMnemonic mnemonic, GuestOpcode& opcode, Condition& condition) {
    // Zydis exposes the complete FMA3 family, including the negated VFNMADD
    // and VFNMSUB forms. Parsing the mnemonic name keeps one metadata path for
    // all 48 combinations instead of enumerating each enum constant twice.
    if (const char* text = ZydisMnemonicGetString(mnemonic)) {
        if (std::strncmp(text, "vfmadd", 6) == 0 ||
            std::strncmp(text, "vfmsub", 6) == 0 ||
            std::strncmp(text, "vfnmadd", 7) == 0 ||
            std::strncmp(text, "vfnmsub", 7) == 0) {
            opcode = GuestOpcode::VectorFma;
            return true;
        }
    }
    switch (mnemonic) {
    case ZYDIS_MNEMONIC_NOP:
    // Cache-hint and cache-maintenance instructions are architectural no-ops
    // with no memory access, fault, or register effect. Map them to Nop so the
    // translator accepts any decoded address without validating the operand.
    case ZYDIS_MNEMONIC_PREFETCH:
    case ZYDIS_MNEMONIC_PREFETCHNTA:
    case ZYDIS_MNEMONIC_PREFETCHT0:
    case ZYDIS_MNEMONIC_PREFETCHT1:
    case ZYDIS_MNEMONIC_PREFETCHT2:
    case ZYDIS_MNEMONIC_PREFETCHW:
    case ZYDIS_MNEMONIC_CLFLUSH:
    case ZYDIS_MNEMONIC_CLFLUSHOPT:
    case ZYDIS_MNEMONIC_CLWB:
        opcode = GuestOpcode::Nop; return true;
    case ZYDIS_MNEMONIC_MOV: opcode = GuestOpcode::Mov; return true;
    case ZYDIS_MNEMONIC_MOVZX: opcode = GuestOpcode::Movzx; return true;
    case ZYDIS_MNEMONIC_MOVSX:
    case ZYDIS_MNEMONIC_MOVSXD: opcode = GuestOpcode::Movsx; return true;
    case ZYDIS_MNEMONIC_MOVBE: opcode = GuestOpcode::Movbe; return true;
    case ZYDIS_MNEMONIC_BSWAP: opcode = GuestOpcode::Bswap; return true;
    case ZYDIS_MNEMONIC_ADD: opcode = GuestOpcode::Add; return true;
    case ZYDIS_MNEMONIC_ADC: opcode = GuestOpcode::Adc; return true;
    case ZYDIS_MNEMONIC_SHLX: opcode = GuestOpcode::Shiftx; return true;
    case ZYDIS_MNEMONIC_SHRX: opcode = GuestOpcode::Shiftx; return true;
    case ZYDIS_MNEMONIC_SARX: opcode = GuestOpcode::Shiftx; return true;
    case ZYDIS_MNEMONIC_BEXTR: opcode = GuestOpcode::Bextr; return true;
    case ZYDIS_MNEMONIC_BZHI: opcode = GuestOpcode::Bzhi; return true;
    case ZYDIS_MNEMONIC_BLSI: opcode = GuestOpcode::Bls; return true;
    case ZYDIS_MNEMONIC_BLSMSK: opcode = GuestOpcode::Bls; return true;
    case ZYDIS_MNEMONIC_BLSR: opcode = GuestOpcode::Bls; return true;
    case ZYDIS_MNEMONIC_MULX: opcode = GuestOpcode::Mulx; return true;
    case ZYDIS_MNEMONIC_RORX: opcode = GuestOpcode::Rorx; return true;
    case ZYDIS_MNEMONIC_ROL: opcode = GuestOpcode::Rotate; return true;
    case ZYDIS_MNEMONIC_ROR: opcode = GuestOpcode::Rotate; return true;
    case ZYDIS_MNEMONIC_RCL: opcode = GuestOpcode::Rotate; return true;
    case ZYDIS_MNEMONIC_RCR: opcode = GuestOpcode::Rotate; return true;
    case ZYDIS_MNEMONIC_SUB: opcode = GuestOpcode::Sub; return true;
    case ZYDIS_MNEMONIC_SBB: opcode = GuestOpcode::Sbb; return true;
    case ZYDIS_MNEMONIC_CMP: opcode = GuestOpcode::Cmp; return true;
    case ZYDIS_MNEMONIC_TEST: opcode = GuestOpcode::Test; return true;
    case ZYDIS_MNEMONIC_XOR: opcode = GuestOpcode::Xor; return true;
    case ZYDIS_MNEMONIC_AND: opcode = GuestOpcode::And; return true;
    case ZYDIS_MNEMONIC_ANDN: opcode = GuestOpcode::Andn; return true;
    case ZYDIS_MNEMONIC_OR: opcode = GuestOpcode::Or; return true;
    case ZYDIS_MNEMONIC_IMUL: opcode = GuestOpcode::Imul; return true;
    case ZYDIS_MNEMONIC_INC: opcode = GuestOpcode::Inc; return true;
    case ZYDIS_MNEMONIC_DEC: opcode = GuestOpcode::Dec; return true;
    case ZYDIS_MNEMONIC_NEG: opcode = GuestOpcode::Neg; return true;
    case ZYDIS_MNEMONIC_NOT: opcode = GuestOpcode::Not; return true;
    case ZYDIS_MNEMONIC_SHL: opcode = GuestOpcode::Shl; return true;
    case ZYDIS_MNEMONIC_SHR: opcode = GuestOpcode::Shr; return true;
    case ZYDIS_MNEMONIC_SAR: opcode = GuestOpcode::Sar; return true;
    case ZYDIS_MNEMONIC_JMP: opcode = GuestOpcode::Jmp; return true;
    case ZYDIS_MNEMONIC_CALL: opcode = GuestOpcode::Call; return true;
    case ZYDIS_MNEMONIC_RET: opcode = GuestOpcode::Ret; return true;
    case ZYDIS_MNEMONIC_PUSH: opcode = GuestOpcode::Push; return true;
    case ZYDIS_MNEMONIC_POP: opcode = GuestOpcode::Pop; return true;
    case ZYDIS_MNEMONIC_LEA: opcode = GuestOpcode::Lea; return true;
    case ZYDIS_MNEMONIC_LEAVE: opcode = GuestOpcode::Leave; return true;
    case ZYDIS_MNEMONIC_CDQE: opcode = GuestOpcode::Cdqe; return true;
    case ZYDIS_MNEMONIC_CWDE: opcode = GuestOpcode::Cwde; return true;
    case ZYDIS_MNEMONIC_CDQ: opcode = GuestOpcode::Cdq; return true;
    case ZYDIS_MNEMONIC_CWD: opcode = GuestOpcode::Cwd; return true;
    case ZYDIS_MNEMONIC_CQO: opcode = GuestOpcode::Cqo; return true;
    case ZYDIS_MNEMONIC_SETO: opcode = GuestOpcode::Setcc; condition = Condition::Overflow; return true;
    case ZYDIS_MNEMONIC_SETNO: opcode = GuestOpcode::Setcc; condition = Condition::NoOverflow; return true;
    case ZYDIS_MNEMONIC_SETB: opcode = GuestOpcode::Setcc; condition = Condition::Below; return true;
    case ZYDIS_MNEMONIC_SETNB: opcode = GuestOpcode::Setcc; condition = Condition::AboveOrEqual; return true;
    case ZYDIS_MNEMONIC_SETZ: opcode = GuestOpcode::Setcc; condition = Condition::Equal; return true;
    case ZYDIS_MNEMONIC_SETNZ: opcode = GuestOpcode::Setcc; condition = Condition::NotEqual; return true;
    case ZYDIS_MNEMONIC_SETBE: opcode = GuestOpcode::Setcc; condition = Condition::BelowOrEqual; return true;
    case ZYDIS_MNEMONIC_SETNBE: opcode = GuestOpcode::Setcc; condition = Condition::Above; return true;
    case ZYDIS_MNEMONIC_SETS: opcode = GuestOpcode::Setcc; condition = Condition::Sign; return true;
    case ZYDIS_MNEMONIC_SETNS: opcode = GuestOpcode::Setcc; condition = Condition::NoSign; return true;
    case ZYDIS_MNEMONIC_SETP: opcode = GuestOpcode::Setcc; condition = Condition::Parity; return true;
    case ZYDIS_MNEMONIC_SETNP: opcode = GuestOpcode::Setcc; condition = Condition::NoParity; return true;
    case ZYDIS_MNEMONIC_SETL: opcode = GuestOpcode::Setcc; condition = Condition::Less; return true;
    case ZYDIS_MNEMONIC_SETNL: opcode = GuestOpcode::Setcc; condition = Condition::GreaterOrEqual; return true;
    case ZYDIS_MNEMONIC_SETLE: opcode = GuestOpcode::Setcc; condition = Condition::LessOrEqual; return true;
    case ZYDIS_MNEMONIC_SETNLE: opcode = GuestOpcode::Setcc; condition = Condition::Greater; return true;
    case ZYDIS_MNEMONIC_UD2: opcode = GuestOpcode::Trap; return true;
    case ZYDIS_MNEMONIC_INT: opcode = GuestOpcode::Int; return true;
    case ZYDIS_MNEMONIC_FCMOVB: opcode = GuestOpcode::X87; condition = Condition::Below; return true;
    case ZYDIS_MNEMONIC_FCMOVE: opcode = GuestOpcode::X87; condition = Condition::Equal; return true;
    case ZYDIS_MNEMONIC_FCMOVBE: opcode = GuestOpcode::X87; condition = Condition::BelowOrEqual; return true;
    case ZYDIS_MNEMONIC_FCMOVU: opcode = GuestOpcode::X87; condition = Condition::Parity; return true;
    case ZYDIS_MNEMONIC_FCMOVNB: opcode = GuestOpcode::X87; condition = Condition::AboveOrEqual; return true;
    case ZYDIS_MNEMONIC_FCMOVNE: opcode = GuestOpcode::X87; condition = Condition::NotEqual; return true;
    case ZYDIS_MNEMONIC_FCMOVNBE: opcode = GuestOpcode::X87; condition = Condition::Above; return true;
    case ZYDIS_MNEMONIC_FCMOVNU: opcode = GuestOpcode::X87; condition = Condition::NoParity; return true;
    case ZYDIS_MNEMONIC_FLD:
    case ZYDIS_MNEMONIC_FST:
    case ZYDIS_MNEMONIC_FSTP:
    case ZYDIS_MNEMONIC_FILD:
    case ZYDIS_MNEMONIC_FIST:
    case ZYDIS_MNEMONIC_FISTP:
    case ZYDIS_MNEMONIC_FISTTP:
    case ZYDIS_MNEMONIC_FIADD:
    case ZYDIS_MNEMONIC_FISUB:
    case ZYDIS_MNEMONIC_FIMUL:
    case ZYDIS_MNEMONIC_FIDIV:
    case ZYDIS_MNEMONIC_FICOM:
    case ZYDIS_MNEMONIC_FICOMP:
    case ZYDIS_MNEMONIC_FADD:
    case ZYDIS_MNEMONIC_FADDP:
    case ZYDIS_MNEMONIC_FSUB:
    case ZYDIS_MNEMONIC_FSUBP:
    case ZYDIS_MNEMONIC_FSUBR:
    case ZYDIS_MNEMONIC_FSUBRP:
    case ZYDIS_MNEMONIC_FMUL:
    case ZYDIS_MNEMONIC_FMULP:
    case ZYDIS_MNEMONIC_FDIV:
    case ZYDIS_MNEMONIC_FDIVP:
    case ZYDIS_MNEMONIC_FDIVR:
    case ZYDIS_MNEMONIC_FDIVRP:
    case ZYDIS_MNEMONIC_FCOM:
    case ZYDIS_MNEMONIC_FCOMP:
    case ZYDIS_MNEMONIC_FCOMPP:
    case ZYDIS_MNEMONIC_FUCOM:
    case ZYDIS_MNEMONIC_FUCOMP:
    case ZYDIS_MNEMONIC_FUCOMPP:
    case ZYDIS_MNEMONIC_FCOMI:
    case ZYDIS_MNEMONIC_FUCOMI:
    case ZYDIS_MNEMONIC_FCOMIP:
    case ZYDIS_MNEMONIC_FUCOMIP:
    case ZYDIS_MNEMONIC_FCHS:
    case ZYDIS_MNEMONIC_FABS:
    case ZYDIS_MNEMONIC_FSQRT:
    case ZYDIS_MNEMONIC_FRNDINT:
    case ZYDIS_MNEMONIC_FSCALE:
    case ZYDIS_MNEMONIC_FPREM:
    case ZYDIS_MNEMONIC_FPREM1:
    case ZYDIS_MNEMONIC_FXCH:
    case ZYDIS_MNEMONIC_FFREE:
    case ZYDIS_MNEMONIC_FINCSTP:
    case ZYDIS_MNEMONIC_FDECSTP:
    case ZYDIS_MNEMONIC_FLD1:
    case ZYDIS_MNEMONIC_FLDZ:
    case ZYDIS_MNEMONIC_FLDPI:
    case ZYDIS_MNEMONIC_FLDL2E:
    case ZYDIS_MNEMONIC_FLDL2T:
    case ZYDIS_MNEMONIC_FLDLG2:
    case ZYDIS_MNEMONIC_FLDLN2:
    case ZYDIS_MNEMONIC_FSIN:
    case ZYDIS_MNEMONIC_FCOS:
    case ZYDIS_MNEMONIC_FSINCOS:
    case ZYDIS_MNEMONIC_FPTAN:
    case ZYDIS_MNEMONIC_FPATAN:
    case ZYDIS_MNEMONIC_FYL2X:
    case ZYDIS_MNEMONIC_FYL2XP1:
    case ZYDIS_MNEMONIC_F2XM1:
    case ZYDIS_MNEMONIC_FXTRACT:
    case ZYDIS_MNEMONIC_FNINIT:
    case ZYDIS_MNEMONIC_FNCLEX:
    case ZYDIS_MNEMONIC_FNSTCW:
    case ZYDIS_MNEMONIC_FLDCW:
    case ZYDIS_MNEMONIC_FNSTSW:
    case ZYDIS_MNEMONIC_FNSTENV:
    case ZYDIS_MNEMONIC_FLDENV:
    case ZYDIS_MNEMONIC_FNOP:
    case ZYDIS_MNEMONIC_FWAIT:
        opcode = GuestOpcode::X87; return true;
    case ZYDIS_MNEMONIC_MOVD:
    case ZYDIS_MNEMONIC_VMOVD: opcode = GuestOpcode::Movd; return true;
    case ZYDIS_MNEMONIC_MOVQ:
    case ZYDIS_MNEMONIC_VMOVQ: opcode = GuestOpcode::Movq; return true;
    case ZYDIS_MNEMONIC_MOVAPS:
    case ZYDIS_MNEMONIC_VMOVAPS: opcode = GuestOpcode::Movaps; return true;
    case ZYDIS_MNEMONIC_MOVAPD:
    case ZYDIS_MNEMONIC_VMOVAPD: opcode = GuestOpcode::Movaps; return true;
    case ZYDIS_MNEMONIC_MOVUPS:
    case ZYDIS_MNEMONIC_VMOVUPS: opcode = GuestOpcode::Movups; return true;
    case ZYDIS_MNEMONIC_MOVUPD:
    case ZYDIS_MNEMONIC_VMOVUPD: opcode = GuestOpcode::Movups; return true;
    case ZYDIS_MNEMONIC_MOVDQA:
    case ZYDIS_MNEMONIC_VMOVDQA: opcode = GuestOpcode::Movdqa; return true;
    case ZYDIS_MNEMONIC_MOVDQU:
    case ZYDIS_MNEMONIC_VMOVDQU: opcode = GuestOpcode::Movdqu; return true;
    case ZYDIS_MNEMONIC_VMOVNTDQ: opcode = GuestOpcode::Movntdq; return true;
    case ZYDIS_MNEMONIC_MOVNTDQA:
    case ZYDIS_MNEMONIC_VMOVNTDQA: opcode = GuestOpcode::Movntdqa; return true;
    case ZYDIS_MNEMONIC_MOVSS:
    case ZYDIS_MNEMONIC_VMOVSS: opcode = GuestOpcode::Movss; return true;
    case ZYDIS_MNEMONIC_MOVSD:
    case ZYDIS_MNEMONIC_VMOVSD: opcode = GuestOpcode::Movsd; return true;
    case ZYDIS_MNEMONIC_MOVHPS:
    case ZYDIS_MNEMONIC_VMOVHPS: opcode = GuestOpcode::Movhps; return true;
    case ZYDIS_MNEMONIC_MOVLPS:
    case ZYDIS_MNEMONIC_VMOVLPS: opcode = GuestOpcode::Movlps; return true;
    case ZYDIS_MNEMONIC_MOVLHPS:
    case ZYDIS_MNEMONIC_VMOVLHPS: opcode = GuestOpcode::Movlhps; return true;
    case ZYDIS_MNEMONIC_MOVHLPS:
    case ZYDIS_MNEMONIC_VMOVHLPS: opcode = GuestOpcode::Movhlps; return true;
    case ZYDIS_MNEMONIC_XORPS:
    case ZYDIS_MNEMONIC_XORPD:
    case ZYDIS_MNEMONIC_PXOR:
    case ZYDIS_MNEMONIC_VXORPS:
    case ZYDIS_MNEMONIC_VXORPD:
    case ZYDIS_MNEMONIC_VPXOR: opcode = GuestOpcode::VectorLogic; return true;
    case ZYDIS_MNEMONIC_ANDPS:
    case ZYDIS_MNEMONIC_ANDPD:
    case ZYDIS_MNEMONIC_PAND:
    case ZYDIS_MNEMONIC_VANDPS:
    case ZYDIS_MNEMONIC_VANDPD:
    case ZYDIS_MNEMONIC_VPAND: opcode = GuestOpcode::VectorLogic; return true;
    case ZYDIS_MNEMONIC_ORPS:
    case ZYDIS_MNEMONIC_ORPD:
    case ZYDIS_MNEMONIC_POR:
    case ZYDIS_MNEMONIC_VORPS:
    case ZYDIS_MNEMONIC_VORPD:
    case ZYDIS_MNEMONIC_VPOR: opcode = GuestOpcode::VectorLogic; return true;
    case ZYDIS_MNEMONIC_ANDNPS:
    case ZYDIS_MNEMONIC_ANDNPD:
    case ZYDIS_MNEMONIC_PANDN:
    case ZYDIS_MNEMONIC_VANDNPS:
    case ZYDIS_MNEMONIC_VANDNPD:
    case ZYDIS_MNEMONIC_VPANDN: opcode = GuestOpcode::VectorLogic; return true;
    case ZYDIS_MNEMONIC_ADDPS:
    case ZYDIS_MNEMONIC_ADDPD:
    case ZYDIS_MNEMONIC_ADDSS:
    case ZYDIS_MNEMONIC_ADDSD:
    case ZYDIS_MNEMONIC_VADDPS:
    case ZYDIS_MNEMONIC_VADDPD:
    case ZYDIS_MNEMONIC_VADDSS:
    case ZYDIS_MNEMONIC_VADDSD: opcode = GuestOpcode::VectorAdd; return true;
    case ZYDIS_MNEMONIC_SUBPS:
    case ZYDIS_MNEMONIC_SUBPD:
    case ZYDIS_MNEMONIC_SUBSS:
    case ZYDIS_MNEMONIC_SUBSD:
    case ZYDIS_MNEMONIC_VSUBPS:
    case ZYDIS_MNEMONIC_VSUBPD:
    case ZYDIS_MNEMONIC_VSUBSS:
    case ZYDIS_MNEMONIC_VSUBSD: opcode = GuestOpcode::VectorSub; return true;
    case ZYDIS_MNEMONIC_MULPS:
    case ZYDIS_MNEMONIC_MULPD:
    case ZYDIS_MNEMONIC_MULSS:
    case ZYDIS_MNEMONIC_MULSD:
    case ZYDIS_MNEMONIC_VMULPS:
    case ZYDIS_MNEMONIC_VMULPD:
    case ZYDIS_MNEMONIC_VMULSS:
    case ZYDIS_MNEMONIC_VMULSD: opcode = GuestOpcode::VectorMul; return true;
    case ZYDIS_MNEMONIC_VFMADD132PS:
    case ZYDIS_MNEMONIC_VFMADD132PD:
    case ZYDIS_MNEMONIC_VFMADD132SS:
    case ZYDIS_MNEMONIC_VFMADD132SD:
    case ZYDIS_MNEMONIC_VFMADD213PS:
    case ZYDIS_MNEMONIC_VFMADD213PD:
    case ZYDIS_MNEMONIC_VFMADD213SS:
    case ZYDIS_MNEMONIC_VFMADD213SD:
    case ZYDIS_MNEMONIC_VFMADD231PS:
    case ZYDIS_MNEMONIC_VFMADD231PD:
    case ZYDIS_MNEMONIC_VFMADD231SS:
    case ZYDIS_MNEMONIC_VFMADD231SD:
    case ZYDIS_MNEMONIC_VFMSUB132PS:
    case ZYDIS_MNEMONIC_VFMSUB132PD:
    case ZYDIS_MNEMONIC_VFMSUB132SS:
    case ZYDIS_MNEMONIC_VFMSUB132SD:
    case ZYDIS_MNEMONIC_VFMSUB213PS:
    case ZYDIS_MNEMONIC_VFMSUB213PD:
    case ZYDIS_MNEMONIC_VFMSUB213SS:
    case ZYDIS_MNEMONIC_VFMSUB213SD:
    case ZYDIS_MNEMONIC_VFMSUB231PS:
    case ZYDIS_MNEMONIC_VFMSUB231PD:
    case ZYDIS_MNEMONIC_VFMSUB231SS:
    case ZYDIS_MNEMONIC_VFMSUB231SD:
        opcode = GuestOpcode::VectorFma; return true;
    case ZYDIS_MNEMONIC_VSQRTSS:
    case ZYDIS_MNEMONIC_VRSQRTSS:
    case ZYDIS_MNEMONIC_VRCPSS:
    case ZYDIS_MNEMONIC_VRSQRTPS:
    case ZYDIS_MNEMONIC_VRCPPS:
        opcode = GuestOpcode::VectorRcpSqrt; return true;
    case ZYDIS_MNEMONIC_VPSLLW:
    case ZYDIS_MNEMONIC_VPSLLD:
    case ZYDIS_MNEMONIC_VPSLLQ:
    case ZYDIS_MNEMONIC_VPSLLDQ:
        opcode = GuestOpcode::VectorShift;
        return true;
    case ZYDIS_MNEMONIC_VPSRLW:
    case ZYDIS_MNEMONIC_VPSRLD:
    case ZYDIS_MNEMONIC_VPSRLQ:
    case ZYDIS_MNEMONIC_VPSRLDQ:
        opcode = GuestOpcode::VectorShift;
        return true;
    case ZYDIS_MNEMONIC_VPSRAW:
    case ZYDIS_MNEMONIC_VPSRAD:
        opcode = GuestOpcode::VectorShift;
        return true;
    case ZYDIS_MNEMONIC_DIVPS:
    case ZYDIS_MNEMONIC_DIVPD:
    case ZYDIS_MNEMONIC_DIVSS:
    case ZYDIS_MNEMONIC_DIVSD:
    case ZYDIS_MNEMONIC_VDIVPS:
    case ZYDIS_MNEMONIC_VDIVPD:
    case ZYDIS_MNEMONIC_VDIVSS:
    case ZYDIS_MNEMONIC_VDIVSD: opcode = GuestOpcode::VectorDiv; return true;
    case ZYDIS_MNEMONIC_MINPS:
    case ZYDIS_MNEMONIC_MINPD:
    case ZYDIS_MNEMONIC_MINSS:
    case ZYDIS_MNEMONIC_MINSD:
    case ZYDIS_MNEMONIC_VMINPS:
    case ZYDIS_MNEMONIC_VMINPD:
    case ZYDIS_MNEMONIC_VMINSS:
    case ZYDIS_MNEMONIC_VMINSD: opcode = GuestOpcode::VectorMin; return true;
    case ZYDIS_MNEMONIC_MAXPS:
    case ZYDIS_MNEMONIC_MAXPD:
    case ZYDIS_MNEMONIC_MAXSS:
    case ZYDIS_MNEMONIC_MAXSD:
    case ZYDIS_MNEMONIC_VMAXPS:
    case ZYDIS_MNEMONIC_VMAXPD:
    case ZYDIS_MNEMONIC_VMAXSS:
    case ZYDIS_MNEMONIC_VMAXSD: opcode = GuestOpcode::VectorMax; return true;
    case ZYDIS_MNEMONIC_COMISS:
    case ZYDIS_MNEMONIC_COMISD:
    case ZYDIS_MNEMONIC_UCOMISS:
    case ZYDIS_MNEMONIC_UCOMISD:
    case ZYDIS_MNEMONIC_VCOMISS:
    case ZYDIS_MNEMONIC_VCOMISD:
    case ZYDIS_MNEMONIC_VUCOMISS:
    case ZYDIS_MNEMONIC_VUCOMISD: opcode = GuestOpcode::VectorCompare; return true;
    case ZYDIS_MNEMONIC_PADDB:
    case ZYDIS_MNEMONIC_PADDW:
    case ZYDIS_MNEMONIC_PADDD:
    case ZYDIS_MNEMONIC_PADDQ:
    case ZYDIS_MNEMONIC_VPADDB:
    case ZYDIS_MNEMONIC_VPADDW:
    case ZYDIS_MNEMONIC_VPADDD:
    case ZYDIS_MNEMONIC_VPADDQ: opcode = GuestOpcode::PackedAdd; return true;
    case ZYDIS_MNEMONIC_PSUBB:
    case ZYDIS_MNEMONIC_PSUBW:
    case ZYDIS_MNEMONIC_PSUBD:
    case ZYDIS_MNEMONIC_PSUBQ:
    case ZYDIS_MNEMONIC_VPSUBB:
    case ZYDIS_MNEMONIC_VPSUBW:
    case ZYDIS_MNEMONIC_VPSUBD:
    case ZYDIS_MNEMONIC_VPSUBQ: opcode = GuestOpcode::PackedSub; return true;
    case ZYDIS_MNEMONIC_CVTSI2SS:
    case ZYDIS_MNEMONIC_VCVTSI2SS: opcode = GuestOpcode::Cvtsi2ss; return true;
    case ZYDIS_MNEMONIC_CVTSI2SD:
    case ZYDIS_MNEMONIC_VCVTSI2SD: opcode = GuestOpcode::Cvtsi2sd; return true;
    case ZYDIS_MNEMONIC_CVTTSS2SI:
    case ZYDIS_MNEMONIC_VCVTTSS2SI: opcode = GuestOpcode::Cvttss2si; return true;
    case ZYDIS_MNEMONIC_CVTTSD2SI:
    case ZYDIS_MNEMONIC_VCVTTSD2SI: opcode = GuestOpcode::Cvttsd2si; return true;
    case ZYDIS_MNEMONIC_CVTSS2SI:
    case ZYDIS_MNEMONIC_VCVTSS2SI: opcode = GuestOpcode::Cvtss2si; return true;
    case ZYDIS_MNEMONIC_CVTSD2SI:
    case ZYDIS_MNEMONIC_VCVTSD2SI: opcode = GuestOpcode::Cvtsd2si; return true;
    case ZYDIS_MNEMONIC_CVTSS2SD:
    case ZYDIS_MNEMONIC_VCVTSS2SD: opcode = GuestOpcode::Cvtss2sd; return true;
    case ZYDIS_MNEMONIC_CVTSD2SS:
    case ZYDIS_MNEMONIC_VCVTSD2SS: opcode = GuestOpcode::Cvtsd2ss; return true;
    case ZYDIS_MNEMONIC_CVTDQ2PS:
    case ZYDIS_MNEMONIC_VCVTDQ2PS: opcode = GuestOpcode::Cvtdq2ps; return true;
    case ZYDIS_MNEMONIC_CVTTPS2DQ:
    case ZYDIS_MNEMONIC_VCVTTPS2DQ: opcode = GuestOpcode::Cvttps2dq; return true;
    case ZYDIS_MNEMONIC_CVTPS2DQ:
    case ZYDIS_MNEMONIC_VCVTPS2DQ: opcode = GuestOpcode::Cvtps2dq; return true;
    case ZYDIS_MNEMONIC_CVTPS2PD:
    case ZYDIS_MNEMONIC_VCVTPS2PD: opcode = GuestOpcode::Cvtps2pd; return true;
    case ZYDIS_MNEMONIC_CVTPD2PS:
    case ZYDIS_MNEMONIC_VCVTPD2PS: opcode = GuestOpcode::Cvtpd2ps; return true;
    case ZYDIS_MNEMONIC_LDMXCSR:
    case ZYDIS_MNEMONIC_VLDMXCSR: opcode = GuestOpcode::Ldmxcsr; return true;
    case ZYDIS_MNEMONIC_STMXCSR:
    case ZYDIS_MNEMONIC_VSTMXCSR: opcode = GuestOpcode::Stmxcsr; return true;
    case ZYDIS_MNEMONIC_MUL: opcode = GuestOpcode::Mul; return true;
    case ZYDIS_MNEMONIC_DIV: opcode = GuestOpcode::Div; return true;
    case ZYDIS_MNEMONIC_IDIV: opcode = GuestOpcode::Idiv; return true;
    case ZYDIS_MNEMONIC_CMOVB: opcode = GuestOpcode::Cmov; condition = Condition::Below; return true;
    case ZYDIS_MNEMONIC_CMOVNB: opcode = GuestOpcode::Cmov; condition = Condition::AboveOrEqual; return true;
    case ZYDIS_MNEMONIC_CMOVZ: opcode = GuestOpcode::Cmov; condition = Condition::Equal; return true;
    case ZYDIS_MNEMONIC_CMOVNZ: opcode = GuestOpcode::Cmov; condition = Condition::NotEqual; return true;
    case ZYDIS_MNEMONIC_CMOVBE: opcode = GuestOpcode::Cmov; condition = Condition::BelowOrEqual; return true;
    case ZYDIS_MNEMONIC_CMOVNBE: opcode = GuestOpcode::Cmov; condition = Condition::Above; return true;
    case ZYDIS_MNEMONIC_CMOVS: opcode = GuestOpcode::Cmov; condition = Condition::Sign; return true;
    case ZYDIS_MNEMONIC_CMOVNS: opcode = GuestOpcode::Cmov; condition = Condition::NoSign; return true;
    case ZYDIS_MNEMONIC_CMOVP: opcode = GuestOpcode::Cmov; condition = Condition::Parity; return true;
    case ZYDIS_MNEMONIC_CMOVNP: opcode = GuestOpcode::Cmov; condition = Condition::NoParity; return true;
    case ZYDIS_MNEMONIC_CMOVL: opcode = GuestOpcode::Cmov; condition = Condition::Less; return true;
    case ZYDIS_MNEMONIC_CMOVNL: opcode = GuestOpcode::Cmov; condition = Condition::GreaterOrEqual; return true;
    case ZYDIS_MNEMONIC_CMOVLE: opcode = GuestOpcode::Cmov; condition = Condition::LessOrEqual; return true;
    case ZYDIS_MNEMONIC_CMOVNLE: opcode = GuestOpcode::Cmov; condition = Condition::Greater; return true;
    case ZYDIS_MNEMONIC_CMOVO: opcode = GuestOpcode::Cmov; condition = Condition::Overflow; return true;
    case ZYDIS_MNEMONIC_CMOVNO: opcode = GuestOpcode::Cmov; condition = Condition::NoOverflow; return true;
    case ZYDIS_MNEMONIC_BSF: opcode = GuestOpcode::BitScan; return true;
    case ZYDIS_MNEMONIC_BSR: opcode = GuestOpcode::BitScan; return true;
    case ZYDIS_MNEMONIC_BT: opcode = GuestOpcode::BitTest; return true;
    case ZYDIS_MNEMONIC_BTS: opcode = GuestOpcode::BitTest; return true;
    case ZYDIS_MNEMONIC_BTR: opcode = GuestOpcode::BitTest; return true;
    case ZYDIS_MNEMONIC_BTC: opcode = GuestOpcode::BitTest; return true;
    case ZYDIS_MNEMONIC_POPCNT: opcode = GuestOpcode::Popcnt; return true;
    case ZYDIS_MNEMONIC_LZCNT: opcode = GuestOpcode::Lzcnt; return true;
    case ZYDIS_MNEMONIC_TZCNT: opcode = GuestOpcode::Tzcnt; return true;
    case ZYDIS_MNEMONIC_MOVSB:
    case ZYDIS_MNEMONIC_MOVSW:
    case ZYDIS_MNEMONIC_MOVSQ:
    case ZYDIS_MNEMONIC_STOSB:
    case ZYDIS_MNEMONIC_STOSW:
    case ZYDIS_MNEMONIC_STOSD:
    case ZYDIS_MNEMONIC_STOSQ: opcode = GuestOpcode::StringMove; return true;
    case ZYDIS_MNEMONIC_SCASB:
    case ZYDIS_MNEMONIC_SCASW:
    case ZYDIS_MNEMONIC_SCASD:
    case ZYDIS_MNEMONIC_SCASQ:
    case ZYDIS_MNEMONIC_CMPSB:
    case ZYDIS_MNEMONIC_CMPSW:
    case ZYDIS_MNEMONIC_CMPSD:
    case ZYDIS_MNEMONIC_CMPSQ: opcode = GuestOpcode::StringCompare; return true;
    case ZYDIS_MNEMONIC_LODSB:
    case ZYDIS_MNEMONIC_LODSW:
    case ZYDIS_MNEMONIC_LODSD:
    case ZYDIS_MNEMONIC_LODSQ: opcode = GuestOpcode::StringLoad; return true;
    case ZYDIS_MNEMONIC_CMPXCHG: opcode = GuestOpcode::Cmpxchg; return true;
    case ZYDIS_MNEMONIC_CMPXCHG8B:
    case ZYDIS_MNEMONIC_CMPXCHG16B: opcode = GuestOpcode::Cmpxchg8b; return true;
    case ZYDIS_MNEMONIC_XADD: opcode = GuestOpcode::Xadd; return true;
    case ZYDIS_MNEMONIC_XCHG: opcode = GuestOpcode::Xchg; return true;
    case ZYDIS_MNEMONIC_MFENCE:
    case ZYDIS_MNEMONIC_LFENCE:
    case ZYDIS_MNEMONIC_SFENCE:
    case ZYDIS_MNEMONIC_PAUSE: opcode = GuestOpcode::Fence; return true;
    case ZYDIS_MNEMONIC_CPUID: opcode = GuestOpcode::Cpuid; return true;
    case ZYDIS_MNEMONIC_RDTSC: opcode = GuestOpcode::Rdtsc; return true;
    case ZYDIS_MNEMONIC_RDTSCP: opcode = GuestOpcode::Rdtscp; return true;
    case ZYDIS_MNEMONIC_XGETBV: opcode = GuestOpcode::Xgetbv; return true;
    case ZYDIS_MNEMONIC_XSETBV: opcode = GuestOpcode::Xsetbv; return true;
    case ZYDIS_MNEMONIC_XSAVE:
    case ZYDIS_MNEMONIC_XSAVE64: opcode = GuestOpcode::Xsave; return true;
    case ZYDIS_MNEMONIC_XRSTOR:
    case ZYDIS_MNEMONIC_XRSTOR64: opcode = GuestOpcode::Xrstor; return true;
    case ZYDIS_MNEMONIC_FXSAVE:
    case ZYDIS_MNEMONIC_FXSAVE64: opcode = GuestOpcode::Fxsave; return true;
    case ZYDIS_MNEMONIC_FXRSTOR:
    case ZYDIS_MNEMONIC_FXRSTOR64: opcode = GuestOpcode::Fxrstor; return true;
    case ZYDIS_MNEMONIC_CLD: opcode = GuestOpcode::Cld; return true;
    case ZYDIS_MNEMONIC_STD: opcode = GuestOpcode::Std; return true;
    case ZYDIS_MNEMONIC_MOVDDUP:
    case ZYDIS_MNEMONIC_VMOVDDUP: opcode = GuestOpcode::Movddup; return true;
    case ZYDIS_MNEMONIC_LDDQU: opcode = GuestOpcode::Lddqu; return true;
    case ZYDIS_MNEMONIC_PSHUFB:
    case ZYDIS_MNEMONIC_VPSHUFB: opcode = GuestOpcode::Pshufb; return true;
    case ZYDIS_MNEMONIC_PMULLD:
    case ZYDIS_MNEMONIC_VPMULLD: opcode = GuestOpcode::Pmulld; return true;
    case ZYDIS_MNEMONIC_VPSHUFD: opcode = GuestOpcode::Pshufd; return true;
    case ZYDIS_MNEMONIC_VBROADCASTSS: opcode = GuestOpcode::Broadcastss; return true;
    case ZYDIS_MNEMONIC_VZEROUPPER: opcode = GuestOpcode::ZeroUpper; return true;
    case ZYDIS_MNEMONIC_VZEROALL: opcode = GuestOpcode::ZeroAll; return true;
    case ZYDIS_MNEMONIC_PMINSD: opcode = GuestOpcode::Pminsd; return true;
    case ZYDIS_MNEMONIC_PMAXSD: opcode = GuestOpcode::Pmaxsd; return true;
    case ZYDIS_MNEMONIC_PTEST:
    case ZYDIS_MNEMONIC_VPTEST: opcode = GuestOpcode::Ptest; return true;
    case ZYDIS_MNEMONIC_VPCMPESTRI:
    case ZYDIS_MNEMONIC_VPCMPISTRM:
    case ZYDIS_MNEMONIC_VPCMPISTRI: opcode = GuestOpcode::VectorMisc; return true;
    case ZYDIS_MNEMONIC_ROUNDPS:
    case ZYDIS_MNEMONIC_VROUNDPS: opcode = GuestOpcode::Roundps; return true;
    case ZYDIS_MNEMONIC_ROUNDPD:
    case ZYDIS_MNEMONIC_VROUNDPD: opcode = GuestOpcode::Roundpd; return true;
    case ZYDIS_MNEMONIC_ROUNDSS:
    case ZYDIS_MNEMONIC_VROUNDSS: opcode = GuestOpcode::Roundss; return true;
    case ZYDIS_MNEMONIC_ADDSUBPS:
    case ZYDIS_MNEMONIC_ADDSUBPD:
    case ZYDIS_MNEMONIC_HADDPS:
    case ZYDIS_MNEMONIC_HADDPD:
    case ZYDIS_MNEMONIC_VHADDPD:
    case ZYDIS_MNEMONIC_HSUBPS:
    case ZYDIS_MNEMONIC_HSUBPD:
    case ZYDIS_MNEMONIC_MOVSLDUP:
    case ZYDIS_MNEMONIC_MOVSHDUP:
    case ZYDIS_MNEMONIC_VMOVSLDUP:
    case ZYDIS_MNEMONIC_VMOVSHDUP:
    case ZYDIS_MNEMONIC_PABSB:
    case ZYDIS_MNEMONIC_PABSW:
    case ZYDIS_MNEMONIC_PABSD:
    case ZYDIS_MNEMONIC_PALIGNR:
    case ZYDIS_MNEMONIC_PHADDW:
    case ZYDIS_MNEMONIC_PHADDD:
    case ZYDIS_MNEMONIC_PHSUBW:
    case ZYDIS_MNEMONIC_PHSUBD:
    case ZYDIS_MNEMONIC_PMADDUBSW:
    case ZYDIS_MNEMONIC_PMULHRSW:
    case ZYDIS_MNEMONIC_PSIGNB:
    case ZYDIS_MNEMONIC_PSIGNW:
    case ZYDIS_MNEMONIC_PSIGND:
    case ZYDIS_MNEMONIC_PACKSSWB:
    case ZYDIS_MNEMONIC_PACKSSDW:
    case ZYDIS_MNEMONIC_PACKUSWB:
    case ZYDIS_MNEMONIC_PACKUSDW:
    case ZYDIS_MNEMONIC_VPACKSSWB:
    case ZYDIS_MNEMONIC_VPACKSSDW:
    case ZYDIS_MNEMONIC_VPACKUSWB:
    case ZYDIS_MNEMONIC_VPACKUSDW:
    case ZYDIS_MNEMONIC_PUNPCKLBW:
    case ZYDIS_MNEMONIC_PUNPCKLWD:
    case ZYDIS_MNEMONIC_PUNPCKLDQ:
    case ZYDIS_MNEMONIC_PUNPCKLQDQ:
    case ZYDIS_MNEMONIC_PUNPCKHBW:
    case ZYDIS_MNEMONIC_PUNPCKHWD:
    case ZYDIS_MNEMONIC_PUNPCKHDQ:
    case ZYDIS_MNEMONIC_PUNPCKHQDQ:
    case ZYDIS_MNEMONIC_VPUNPCKLBW:
    case ZYDIS_MNEMONIC_VPUNPCKLWD:
    case ZYDIS_MNEMONIC_VPUNPCKLDQ:
    case ZYDIS_MNEMONIC_VPUNPCKLQDQ:
    case ZYDIS_MNEMONIC_VPUNPCKHBW:
    case ZYDIS_MNEMONIC_VPUNPCKHWD:
    case ZYDIS_MNEMONIC_VPUNPCKHDQ:
    case ZYDIS_MNEMONIC_VPUNPCKHQDQ:
    case ZYDIS_MNEMONIC_UNPCKLPS:
    case ZYDIS_MNEMONIC_UNPCKHPS:
    case ZYDIS_MNEMONIC_VUNPCKLPS:
    case ZYDIS_MNEMONIC_VUNPCKHPS:
    case ZYDIS_MNEMONIC_UNPCKLPD:
    case ZYDIS_MNEMONIC_UNPCKHPD:
    case ZYDIS_MNEMONIC_VUNPCKLPD:
    case ZYDIS_MNEMONIC_VUNPCKHPD:
    case ZYDIS_MNEMONIC_PMINSB:
    case ZYDIS_MNEMONIC_VPMINSB:
    case ZYDIS_MNEMONIC_PMINSW:
    case ZYDIS_MNEMONIC_VPMINSW:
    case ZYDIS_MNEMONIC_VPMINSD:
    case ZYDIS_MNEMONIC_PMINUB:
    case ZYDIS_MNEMONIC_VPMINUB:
    case ZYDIS_MNEMONIC_PMINUW:
    case ZYDIS_MNEMONIC_VPMINUW:
    case ZYDIS_MNEMONIC_PMINUD:
    case ZYDIS_MNEMONIC_VPMINUD:
    case ZYDIS_MNEMONIC_PMAXSB:
    case ZYDIS_MNEMONIC_VPMAXSB:
    case ZYDIS_MNEMONIC_PMAXSW:
    case ZYDIS_MNEMONIC_VPMAXSW:
    case ZYDIS_MNEMONIC_VPMAXSD:
    case ZYDIS_MNEMONIC_PMAXUB:
    case ZYDIS_MNEMONIC_VPMAXUB:
    case ZYDIS_MNEMONIC_PMAXUW:
    case ZYDIS_MNEMONIC_VPMAXUW:
    case ZYDIS_MNEMONIC_PMAXUD:
    case ZYDIS_MNEMONIC_VPMAXUD:
    case ZYDIS_MNEMONIC_PMOVSXBW:
    case ZYDIS_MNEMONIC_VPMOVSXBW:
    case ZYDIS_MNEMONIC_PMOVSXBD:
    case ZYDIS_MNEMONIC_VPMOVSXBD:
    case ZYDIS_MNEMONIC_PMOVSXBQ:
    case ZYDIS_MNEMONIC_VPMOVSXBQ:
    case ZYDIS_MNEMONIC_PMOVSXWD:
    case ZYDIS_MNEMONIC_VPMOVSXWD:
    case ZYDIS_MNEMONIC_PMOVSXWQ:
    case ZYDIS_MNEMONIC_VPMOVSXWQ:
    case ZYDIS_MNEMONIC_PMOVSXDQ:
    case ZYDIS_MNEMONIC_VPMOVSXDQ:
    case ZYDIS_MNEMONIC_PMOVZXBW:
    case ZYDIS_MNEMONIC_VPMOVZXBW:
    case ZYDIS_MNEMONIC_PMOVZXBD:
    case ZYDIS_MNEMONIC_VPMOVZXBD:
    case ZYDIS_MNEMONIC_PMOVZXBQ:
    case ZYDIS_MNEMONIC_VPMOVZXBQ:
    case ZYDIS_MNEMONIC_PMOVZXWD:
    case ZYDIS_MNEMONIC_VPMOVZXWD:
    case ZYDIS_MNEMONIC_PMOVZXWQ:
    case ZYDIS_MNEMONIC_VPMOVZXWQ:
    case ZYDIS_MNEMONIC_PMOVZXDQ:
    case ZYDIS_MNEMONIC_VPMOVZXDQ:
    case ZYDIS_MNEMONIC_BLENDPS:
    case ZYDIS_MNEMONIC_VBLENDPS:
    case ZYDIS_MNEMONIC_BLENDPD:
    case ZYDIS_MNEMONIC_VBLENDPD:
    case ZYDIS_MNEMONIC_BLENDVPS:
    case ZYDIS_MNEMONIC_VBLENDVPS:
    case ZYDIS_MNEMONIC_BLENDVPD:
    case ZYDIS_MNEMONIC_PBLENDW:
    case ZYDIS_MNEMONIC_PBLENDVB:
    case ZYDIS_MNEMONIC_DPPS:
    case ZYDIS_MNEMONIC_DPPD:
    case ZYDIS_MNEMONIC_INSERTPS:
    case ZYDIS_MNEMONIC_VINSERTPS:
    case ZYDIS_MNEMONIC_SHUFPS:
    case ZYDIS_MNEMONIC_SHUFPD:
    case ZYDIS_MNEMONIC_VSHUFPS:
    case ZYDIS_MNEMONIC_VSHUFPD:
    case ZYDIS_MNEMONIC_EXTRACTPS:
    case ZYDIS_MNEMONIC_VEXTRACTPS:
    case ZYDIS_MNEMONIC_PEXTRB:
    case ZYDIS_MNEMONIC_PEXTRW:
    case ZYDIS_MNEMONIC_PEXTRD:
    case ZYDIS_MNEMONIC_PEXTRQ:
    case ZYDIS_MNEMONIC_VPEXTRB:
    case ZYDIS_MNEMONIC_VPEXTRW:
    case ZYDIS_MNEMONIC_VPEXTRD:
    case ZYDIS_MNEMONIC_VPEXTRQ:
    case ZYDIS_MNEMONIC_PINSRB:
    case ZYDIS_MNEMONIC_PINSRW:
    case ZYDIS_MNEMONIC_PINSRD:
    case ZYDIS_MNEMONIC_PINSRQ:
    case ZYDIS_MNEMONIC_VPINSRB:
    case ZYDIS_MNEMONIC_VPINSRW:
    case ZYDIS_MNEMONIC_VPINSRD:
    case ZYDIS_MNEMONIC_VPINSRQ:
    case ZYDIS_MNEMONIC_PCMPEQB:
    case ZYDIS_MNEMONIC_PCMPEQW:
    case ZYDIS_MNEMONIC_PCMPEQD:
    case ZYDIS_MNEMONIC_PCMPGTB:
    case ZYDIS_MNEMONIC_PCMPGTW:
    case ZYDIS_MNEMONIC_PCMPGTD:
    case ZYDIS_MNEMONIC_VPCMPEQB:
    case ZYDIS_MNEMONIC_VPCMPEQW:
    case ZYDIS_MNEMONIC_VPCMPEQD:
    case ZYDIS_MNEMONIC_VPCMPGTB:
    case ZYDIS_MNEMONIC_VPCMPGTW:
    case ZYDIS_MNEMONIC_VPCMPGTD:
        opcode = GuestOpcode::PackedCompare; return true;
    case ZYDIS_MNEMONIC_PCMPEQQ:
    case ZYDIS_MNEMONIC_PCMPGTQ:
    case ZYDIS_MNEMONIC_PMOVMSKB:
    case ZYDIS_MNEMONIC_VPMOVMSKB:
    case ZYDIS_MNEMONIC_MOVMSKPD:
    case ZYDIS_MNEMONIC_VMOVMSKPD:
    case ZYDIS_MNEMONIC_MOVMSKPS:
    case ZYDIS_MNEMONIC_VMOVMSKPS:
    case ZYDIS_MNEMONIC_VBROADCASTF128:
    case ZYDIS_MNEMONIC_VBROADCASTSD:
    case ZYDIS_MNEMONIC_VPBROADCASTB:
    case ZYDIS_MNEMONIC_VPBROADCASTW:
    case ZYDIS_MNEMONIC_VPBROADCASTD:
    case ZYDIS_MNEMONIC_VPBROADCASTQ:
    case ZYDIS_MNEMONIC_VPERMD:
    case ZYDIS_MNEMONIC_VPERMQ:
    case ZYDIS_MNEMONIC_VPERMPD:
    case ZYDIS_MNEMONIC_VPERMPS:
    case ZYDIS_MNEMONIC_VPERMILPS:
    case ZYDIS_MNEMONIC_VPERMILPD:
    case ZYDIS_MNEMONIC_VPSLLVD:
    case ZYDIS_MNEMONIC_VPSRLVD:
    case ZYDIS_MNEMONIC_VPSRAVD:
    case ZYDIS_MNEMONIC_VPSLLVQ:
    case ZYDIS_MNEMONIC_VPSRLVQ:
    case ZYDIS_MNEMONIC_VPBLENDD:
    case ZYDIS_MNEMONIC_VPBLENDW:
    case ZYDIS_MNEMONIC_VCMPSS:
    case ZYDIS_MNEMONIC_VCMPSD:
    case ZYDIS_MNEMONIC_VCMPPS:
    case ZYDIS_MNEMONIC_VCMPPD:
    case ZYDIS_MNEMONIC_VINSERTI128:
    case ZYDIS_MNEMONIC_VINSERTF128:
    case ZYDIS_MNEMONIC_VEXTRACTI128:
    case ZYDIS_MNEMONIC_VPERM2I128:
    case ZYDIS_MNEMONIC_VPERM2F128:
        opcode = GuestOpcode::VectorMisc;
        return true;
    default: break;
    }
    if (!MapCondition(mnemonic, condition)) return false;
    opcode = GuestOpcode::Jcc;
    return true;
}

void ApplyFmaMetadata(ZydisMnemonic mnemonic, DecodedInstruction& decoded) {
    const char* raw = ZydisMnemonicGetString(mnemonic);
    if (raw == nullptr) return;
    const std::string text(raw);
    const bool add = text.rfind("vfmadd", 0) == 0 || text.rfind("vfnmadd", 0) == 0;
    const bool sub = text.rfind("vfmsub", 0) == 0 || text.rfind("vfnmsub", 0) == 0;
    if (!add && !sub) return;
    decoded.fmaOrder = text.find("213") != std::string::npos ? 1 :
        (text.find("231") != std::string::npos ? 2 : 0);
    decoded.fmaSubtract = sub;
    decoded.fmaNegate = text.rfind("vfnm", 0) == 0;
    const bool scalarSuffix = text.size() >= 2 &&
        (text.compare(text.size() - 2, 2, "ss") == 0 ||
         text.compare(text.size() - 2, 2, "sd") == 0);
    const bool doubleSuffix = text.size() >= 2 &&
        (text.compare(text.size() - 2, 2, "sd") == 0 ||
         text.compare(text.size() - 2, 2, "pd") == 0);
    decoded.vectorScalar = scalarSuffix;
    decoded.vectorDouble = doubleSuffix;
}

void ApplyVectorMetadata(ZydisMnemonic mnemonic, DecodedInstruction& decoded) {
    ApplyFmaMetadata(mnemonic, decoded);
    // Scalar double mnemonics end in "sd"; packed double mnemonics end in
    // "pd". The switch below marks the double width, but scalar lane handling
    // also needs the scalar flag for VDIVSD/VADDSD/... forms.
    if (const char* text = ZydisMnemonicGetString(mnemonic)) {
        const size_t length = std::strlen(text);
        if (length >= 2 && text[length - 2] == 's' && text[length - 1] == 'd') {
            decoded.vectorScalar = true;
            decoded.vectorDouble = true;
        }
    }
    switch (mnemonic) {
    case ZYDIS_MNEMONIC_XORPS:
    case ZYDIS_MNEMONIC_XORPD:
    case ZYDIS_MNEMONIC_PXOR: decoded.vectorLogic = VectorLogicOp::Xor; break;
    case ZYDIS_MNEMONIC_ANDPS:
    case ZYDIS_MNEMONIC_ANDPD:
    case ZYDIS_MNEMONIC_PAND: decoded.vectorLogic = VectorLogicOp::And; break;
    case ZYDIS_MNEMONIC_ORPS:
    case ZYDIS_MNEMONIC_ORPD:
    case ZYDIS_MNEMONIC_POR: decoded.vectorLogic = VectorLogicOp::Or; break;
    case ZYDIS_MNEMONIC_ANDNPS:
    case ZYDIS_MNEMONIC_ANDNPD:
    case ZYDIS_MNEMONIC_PANDN: decoded.vectorLogic = VectorLogicOp::AndNot; break;
    case ZYDIS_MNEMONIC_ADDSS:
    case ZYDIS_MNEMONIC_SUBSS:
    case ZYDIS_MNEMONIC_MULSS:
    case ZYDIS_MNEMONIC_DIVSS:
    case ZYDIS_MNEMONIC_MINSS:
    case ZYDIS_MNEMONIC_MAXSS:
    case ZYDIS_MNEMONIC_VMINSS:
    case ZYDIS_MNEMONIC_VMAXSS:
    case ZYDIS_MNEMONIC_MOVSS:
    case ZYDIS_MNEMONIC_UCOMISS:
    case ZYDIS_MNEMONIC_COMISS:
    case ZYDIS_MNEMONIC_VADDSS:
    case ZYDIS_MNEMONIC_VSUBSS:
    case ZYDIS_MNEMONIC_VMULSS:
    case ZYDIS_MNEMONIC_VDIVSS:
    case ZYDIS_MNEMONIC_VMOVSS:
    case ZYDIS_MNEMONIC_VUCOMISS:
    case ZYDIS_MNEMONIC_VCOMISS:
    case ZYDIS_MNEMONIC_VRCPSS: decoded.vectorScalar = true; break;
    case ZYDIS_MNEMONIC_VSQRTSS:
        decoded.vectorScalar = true;
        decoded.vectorSqrt = true;
        break;
    case ZYDIS_MNEMONIC_VRSQRTSS:
        decoded.vectorScalar = true;
        decoded.vectorRsqrt = true;
        break;
    case ZYDIS_MNEMONIC_VRSQRTPS: decoded.vectorRsqrt = true; break;
    case ZYDIS_MNEMONIC_ADDSD:
    case ZYDIS_MNEMONIC_SUBSD:
    case ZYDIS_MNEMONIC_MULSD:
    case ZYDIS_MNEMONIC_DIVSD:
    case ZYDIS_MNEMONIC_MINSD:
    case ZYDIS_MNEMONIC_MAXSD:
    case ZYDIS_MNEMONIC_VMINSD:
    case ZYDIS_MNEMONIC_VMAXSD:
    case ZYDIS_MNEMONIC_MOVSD:
    case ZYDIS_MNEMONIC_UCOMISD:
    case ZYDIS_MNEMONIC_COMISD:
    case ZYDIS_MNEMONIC_VADDSD:
    case ZYDIS_MNEMONIC_VSUBSD:
    case ZYDIS_MNEMONIC_VMULSD:
    case ZYDIS_MNEMONIC_VDIVSD:
    case ZYDIS_MNEMONIC_VMOVSD:
    case ZYDIS_MNEMONIC_VUCOMISD:
    case ZYDIS_MNEMONIC_VCOMISD:
    case ZYDIS_MNEMONIC_ADDPD:
    case ZYDIS_MNEMONIC_SUBPD:
    case ZYDIS_MNEMONIC_MULPD:
    case ZYDIS_MNEMONIC_DIVPD:
    case ZYDIS_MNEMONIC_MINPD:
    case ZYDIS_MNEMONIC_MAXPD:
    case ZYDIS_MNEMONIC_VMINPD:
    case ZYDIS_MNEMONIC_VMAXPD:
    case ZYDIS_MNEMONIC_VADDPD:
    case ZYDIS_MNEMONIC_VSUBPD:
    case ZYDIS_MNEMONIC_VMULPD:
    case ZYDIS_MNEMONIC_VDIVPD: decoded.vectorDouble = true; break;
    case ZYDIS_MNEMONIC_PADDB:
    case ZYDIS_MNEMONIC_PSUBB:
    case ZYDIS_MNEMONIC_VPADDB:
    case ZYDIS_MNEMONIC_VPSUBB: decoded.vectorElementBits = 8; break;
    case ZYDIS_MNEMONIC_PADDW:
    case ZYDIS_MNEMONIC_PSUBW:
    case ZYDIS_MNEMONIC_VPADDW:
    case ZYDIS_MNEMONIC_VPSUBW: decoded.vectorElementBits = 16; break;
    case ZYDIS_MNEMONIC_PADDD:
    case ZYDIS_MNEMONIC_PSUBD:
    case ZYDIS_MNEMONIC_VPADDD:
    case ZYDIS_MNEMONIC_VPSUBD: decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_PADDQ:
    case ZYDIS_MNEMONIC_PSUBQ:
    case ZYDIS_MNEMONIC_VPADDQ:
    case ZYDIS_MNEMONIC_VPSUBQ: decoded.vectorElementBits = 64; break;
    case ZYDIS_MNEMONIC_VPSLLW:
        decoded.vectorElementBits = 16; decoded.vectorShiftLeft = true; break;
    case ZYDIS_MNEMONIC_VPSLLD:
        decoded.vectorElementBits = 32; decoded.vectorShiftLeft = true; break;
    case ZYDIS_MNEMONIC_VPSLLQ:
        decoded.vectorElementBits = 64; decoded.vectorShiftLeft = true; break;
    case ZYDIS_MNEMONIC_VPSRLW:
        decoded.vectorElementBits = 16; break;
    case ZYDIS_MNEMONIC_VPSRLD:
        decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_VPSRLQ:
        decoded.vectorElementBits = 64; break;
    case ZYDIS_MNEMONIC_VPSRAW:
        decoded.vectorElementBits = 16; decoded.vectorShiftArithmetic = true; break;
    case ZYDIS_MNEMONIC_VPSRAD:
        decoded.vectorElementBits = 32; decoded.vectorShiftArithmetic = true; break;
    case ZYDIS_MNEMONIC_VPSLLDQ:
        decoded.vectorShiftBytes = true; decoded.vectorShiftLeft = true; break;
    case ZYDIS_MNEMONIC_VPSRLDQ:
        decoded.vectorShiftBytes = true; break;
    case ZYDIS_MNEMONIC_ADDSUBPS: decoded.vectorMisc = VectorMiscOp::AddSub; break;
    case ZYDIS_MNEMONIC_ADDSUBPD:
        decoded.vectorMisc = VectorMiscOp::AddSub; decoded.vectorDouble = true; break;
    case ZYDIS_MNEMONIC_HADDPS: decoded.vectorMisc = VectorMiscOp::HorizontalAdd; break;
    case ZYDIS_MNEMONIC_HADDPD:
    case ZYDIS_MNEMONIC_VHADDPD:
        decoded.vectorMisc = VectorMiscOp::HorizontalAdd; decoded.vectorDouble = true; break;
    case ZYDIS_MNEMONIC_HSUBPS: decoded.vectorMisc = VectorMiscOp::HorizontalSub; break;
    case ZYDIS_MNEMONIC_HSUBPD:
        decoded.vectorMisc = VectorMiscOp::HorizontalSub; decoded.vectorDouble = true; break;
    case ZYDIS_MNEMONIC_SHUFPS:
    case ZYDIS_MNEMONIC_VSHUFPS: decoded.vectorMisc = VectorMiscOp::Shuf; break;
    case ZYDIS_MNEMONIC_SHUFPD:
    case ZYDIS_MNEMONIC_VSHUFPD:
        decoded.vectorMisc = VectorMiscOp::Shuf; decoded.vectorDouble = true; break;
    case ZYDIS_MNEMONIC_MOVSLDUP:
    case ZYDIS_MNEMONIC_VMOVSLDUP: decoded.vectorMisc = VectorMiscOp::MoveSldup; break;
    case ZYDIS_MNEMONIC_MOVSHDUP:
    case ZYDIS_MNEMONIC_VMOVSHDUP: decoded.vectorMisc = VectorMiscOp::MoveShdup; break;
    case ZYDIS_MNEMONIC_PABSB:
        decoded.vectorMisc = VectorMiscOp::Pabs; decoded.vectorElementBits = 8; break;
    case ZYDIS_MNEMONIC_PABSW:
        decoded.vectorMisc = VectorMiscOp::Pabs; decoded.vectorElementBits = 16; break;
    case ZYDIS_MNEMONIC_PABSD:
        decoded.vectorMisc = VectorMiscOp::Pabs; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_PALIGNR: decoded.vectorMisc = VectorMiscOp::Palignr; break;
    case ZYDIS_MNEMONIC_PHADDW:
        decoded.vectorMisc = VectorMiscOp::PHorizontalAdd; decoded.vectorElementBits = 16; break;
    case ZYDIS_MNEMONIC_PHADDD:
        decoded.vectorMisc = VectorMiscOp::PHorizontalAdd; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_PHSUBW:
        decoded.vectorMisc = VectorMiscOp::PHorizontalSub; decoded.vectorElementBits = 16; break;
    case ZYDIS_MNEMONIC_PHSUBD:
        decoded.vectorMisc = VectorMiscOp::PHorizontalSub; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_PMADDUBSW: decoded.vectorMisc = VectorMiscOp::Pmaddubsw; break;
    case ZYDIS_MNEMONIC_PMULHRSW: decoded.vectorMisc = VectorMiscOp::Pmulhrsw; break;
    case ZYDIS_MNEMONIC_PSIGNB:
        decoded.vectorMisc = VectorMiscOp::Psign; decoded.vectorElementBits = 8; break;
    case ZYDIS_MNEMONIC_PSIGNW:
        decoded.vectorMisc = VectorMiscOp::Psign; decoded.vectorElementBits = 16; break;
    case ZYDIS_MNEMONIC_PSIGND:
        decoded.vectorMisc = VectorMiscOp::Psign; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_PACKSSWB:
    case ZYDIS_MNEMONIC_VPACKSSWB:
        decoded.vectorMisc = VectorMiscOp::PackSigned; decoded.vectorElementBits = 16; break;
    case ZYDIS_MNEMONIC_PACKSSDW:
    case ZYDIS_MNEMONIC_VPACKSSDW:
        decoded.vectorMisc = VectorMiscOp::PackSigned; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_PACKUSWB:
    case ZYDIS_MNEMONIC_VPACKUSWB:
        decoded.vectorMisc = VectorMiscOp::PackUnsigned; decoded.vectorElementBits = 16; break;
    case ZYDIS_MNEMONIC_PACKUSDW:
    case ZYDIS_MNEMONIC_VPACKUSDW:
        decoded.vectorMisc = VectorMiscOp::PackUnsigned; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_PUNPCKLBW:
    case ZYDIS_MNEMONIC_VPUNPCKLBW:
        decoded.vectorMisc = VectorMiscOp::PunpackLow; decoded.vectorElementBits = 8; break;
    case ZYDIS_MNEMONIC_PUNPCKLWD:
    case ZYDIS_MNEMONIC_VPUNPCKLWD:
        decoded.vectorMisc = VectorMiscOp::PunpackLow; decoded.vectorElementBits = 16; break;
    case ZYDIS_MNEMONIC_PUNPCKLDQ:
    case ZYDIS_MNEMONIC_VPUNPCKLDQ:
        decoded.vectorMisc = VectorMiscOp::PunpackLow; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_PUNPCKLQDQ:
    case ZYDIS_MNEMONIC_VPUNPCKLQDQ:
        decoded.vectorMisc = VectorMiscOp::PunpackLow; decoded.vectorElementBits = 64; break;
    case ZYDIS_MNEMONIC_PUNPCKHBW:
    case ZYDIS_MNEMONIC_VPUNPCKHBW:
        decoded.vectorMisc = VectorMiscOp::PunpackHigh; decoded.vectorElementBits = 8; break;
    case ZYDIS_MNEMONIC_PUNPCKHWD:
    case ZYDIS_MNEMONIC_VPUNPCKHWD:
        decoded.vectorMisc = VectorMiscOp::PunpackHigh; decoded.vectorElementBits = 16; break;
    case ZYDIS_MNEMONIC_PUNPCKHDQ:
    case ZYDIS_MNEMONIC_VPUNPCKHDQ:
        decoded.vectorMisc = VectorMiscOp::PunpackHigh; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_PUNPCKHQDQ:
    case ZYDIS_MNEMONIC_VPUNPCKHQDQ:
        decoded.vectorMisc = VectorMiscOp::PunpackHigh; decoded.vectorElementBits = 64; break;
    case ZYDIS_MNEMONIC_UNPCKLPS:
    case ZYDIS_MNEMONIC_VUNPCKLPS:
        decoded.vectorMisc = VectorMiscOp::PunpackLow; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_UNPCKHPS:
    case ZYDIS_MNEMONIC_VUNPCKHPS:
        decoded.vectorMisc = VectorMiscOp::PunpackHigh; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_UNPCKLPD:
    case ZYDIS_MNEMONIC_VUNPCKLPD:
        decoded.vectorMisc = VectorMiscOp::PunpackLow; decoded.vectorElementBits = 64; break;
    case ZYDIS_MNEMONIC_UNPCKHPD:
    case ZYDIS_MNEMONIC_VUNPCKHPD:
        decoded.vectorMisc = VectorMiscOp::PunpackHigh; decoded.vectorElementBits = 64; break;
    case ZYDIS_MNEMONIC_PMINSB:
    case ZYDIS_MNEMONIC_VPMINSB:
        decoded.vectorMisc = VectorMiscOp::PMin; decoded.vectorElementBits = 8; break;
    case ZYDIS_MNEMONIC_PMINSW:
    case ZYDIS_MNEMONIC_VPMINSW:
        decoded.vectorMisc = VectorMiscOp::PMin; decoded.vectorElementBits = 16; break;
    case ZYDIS_MNEMONIC_VPMINSD:
        decoded.vectorMisc = VectorMiscOp::PMin; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_PMINUB:
    case ZYDIS_MNEMONIC_VPMINUB:
        decoded.vectorMisc = VectorMiscOp::PMin; decoded.vectorElementBits = 8;
        decoded.vectorUnsigned = true; break;
    case ZYDIS_MNEMONIC_PMINUW:
    case ZYDIS_MNEMONIC_VPMINUW:
        decoded.vectorMisc = VectorMiscOp::PMin; decoded.vectorElementBits = 16;
        decoded.vectorUnsigned = true; break;
    case ZYDIS_MNEMONIC_PMINUD:
    case ZYDIS_MNEMONIC_VPMINUD:
        decoded.vectorMisc = VectorMiscOp::PMin; decoded.vectorElementBits = 32;
        decoded.vectorUnsigned = true; break;
    case ZYDIS_MNEMONIC_PMAXSB:
    case ZYDIS_MNEMONIC_VPMAXSB:
        decoded.vectorMisc = VectorMiscOp::PMax; decoded.vectorElementBits = 8; break;
    case ZYDIS_MNEMONIC_PMAXSW:
    case ZYDIS_MNEMONIC_VPMAXSW:
        decoded.vectorMisc = VectorMiscOp::PMax; decoded.vectorElementBits = 16; break;
    case ZYDIS_MNEMONIC_VPMAXSD:
        decoded.vectorMisc = VectorMiscOp::PMax; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_PMAXUB:
    case ZYDIS_MNEMONIC_VPMAXUB:
        decoded.vectorMisc = VectorMiscOp::PMax; decoded.vectorElementBits = 8;
        decoded.vectorUnsigned = true; break;
    case ZYDIS_MNEMONIC_PMAXUW:
    case ZYDIS_MNEMONIC_VPMAXUW:
        decoded.vectorMisc = VectorMiscOp::PMax; decoded.vectorElementBits = 16;
        decoded.vectorUnsigned = true; break;
    case ZYDIS_MNEMONIC_PMAXUD:
    case ZYDIS_MNEMONIC_VPMAXUD:
        decoded.vectorMisc = VectorMiscOp::PMax; decoded.vectorElementBits = 32;
        decoded.vectorUnsigned = true; break;
    case ZYDIS_MNEMONIC_PMOVSXBW:
    case ZYDIS_MNEMONIC_VPMOVSXBW:
        decoded.vectorMisc = VectorMiscOp::PmovSignExtend;
        decoded.vectorSourceBits = 8; decoded.vectorElementBits = 16; break;
    case ZYDIS_MNEMONIC_PMOVSXBD:
    case ZYDIS_MNEMONIC_VPMOVSXBD:
        decoded.vectorMisc = VectorMiscOp::PmovSignExtend;
        decoded.vectorSourceBits = 8; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_PMOVSXBQ:
    case ZYDIS_MNEMONIC_VPMOVSXBQ:
        decoded.vectorMisc = VectorMiscOp::PmovSignExtend;
        decoded.vectorSourceBits = 8; decoded.vectorElementBits = 64; break;
    case ZYDIS_MNEMONIC_PMOVSXWD:
    case ZYDIS_MNEMONIC_VPMOVSXWD:
        decoded.vectorMisc = VectorMiscOp::PmovSignExtend;
        decoded.vectorSourceBits = 16; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_PMOVSXWQ:
    case ZYDIS_MNEMONIC_VPMOVSXWQ:
        decoded.vectorMisc = VectorMiscOp::PmovSignExtend;
        decoded.vectorSourceBits = 16; decoded.vectorElementBits = 64; break;
    case ZYDIS_MNEMONIC_PMOVSXDQ:
    case ZYDIS_MNEMONIC_VPMOVSXDQ:
        decoded.vectorMisc = VectorMiscOp::PmovSignExtend;
        decoded.vectorSourceBits = 32; decoded.vectorElementBits = 64; break;
    case ZYDIS_MNEMONIC_PMOVZXBW:
    case ZYDIS_MNEMONIC_VPMOVZXBW:
        decoded.vectorMisc = VectorMiscOp::PmovZeroExtend;
        decoded.vectorSourceBits = 8; decoded.vectorElementBits = 16; break;
    case ZYDIS_MNEMONIC_PMOVZXBD:
    case ZYDIS_MNEMONIC_VPMOVZXBD:
        decoded.vectorMisc = VectorMiscOp::PmovZeroExtend;
        decoded.vectorSourceBits = 8; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_PMOVZXBQ:
    case ZYDIS_MNEMONIC_VPMOVZXBQ:
        decoded.vectorMisc = VectorMiscOp::PmovZeroExtend;
        decoded.vectorSourceBits = 8; decoded.vectorElementBits = 64; break;
    case ZYDIS_MNEMONIC_PMOVZXWD:
    case ZYDIS_MNEMONIC_VPMOVZXWD:
        decoded.vectorMisc = VectorMiscOp::PmovZeroExtend;
        decoded.vectorSourceBits = 16; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_PMOVZXWQ:
    case ZYDIS_MNEMONIC_VPMOVZXWQ:
        decoded.vectorMisc = VectorMiscOp::PmovZeroExtend;
        decoded.vectorSourceBits = 16; decoded.vectorElementBits = 64; break;
    case ZYDIS_MNEMONIC_PMOVZXDQ:
    case ZYDIS_MNEMONIC_VPMOVZXDQ:
        decoded.vectorMisc = VectorMiscOp::PmovZeroExtend;
        decoded.vectorSourceBits = 32; decoded.vectorElementBits = 64; break;
    case ZYDIS_MNEMONIC_BLENDPS:
    case ZYDIS_MNEMONIC_VBLENDPS:
        decoded.vectorMisc = VectorMiscOp::Blend; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_BLENDPD:
    case ZYDIS_MNEMONIC_VBLENDPD:
        decoded.vectorMisc = VectorMiscOp::Blend;
        decoded.vectorElementBits = 64;
        break;
    case ZYDIS_MNEMONIC_PBLENDW:
        decoded.vectorMisc = VectorMiscOp::Blend; decoded.vectorElementBits = 16; break;
    case ZYDIS_MNEMONIC_BLENDVPS:
    case ZYDIS_MNEMONIC_VBLENDVPS:
        decoded.vectorMisc = VectorMiscOp::BlendVariable; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_BLENDVPD:
        decoded.vectorMisc = VectorMiscOp::BlendVariable; decoded.vectorElementBits = 64; break;
    case ZYDIS_MNEMONIC_PBLENDVB:
        decoded.vectorMisc = VectorMiscOp::BlendVariable; decoded.vectorElementBits = 8; break;
    case ZYDIS_MNEMONIC_DPPS:
        decoded.vectorMisc = VectorMiscOp::DotProduct; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_DPPD:
        decoded.vectorMisc = VectorMiscOp::DotProduct; decoded.vectorElementBits = 64; break;
    case ZYDIS_MNEMONIC_INSERTPS:
    case ZYDIS_MNEMONIC_VINSERTPS: decoded.vectorMisc = VectorMiscOp::Insertps; break;
    case ZYDIS_MNEMONIC_EXTRACTPS:
    case ZYDIS_MNEMONIC_VEXTRACTPS: decoded.vectorMisc = VectorMiscOp::Extractps; break;
    case ZYDIS_MNEMONIC_PEXTRB:
    case ZYDIS_MNEMONIC_VPEXTRB:
        decoded.vectorMisc = VectorMiscOp::Pextr; decoded.vectorSourceBits = 8; break;
    case ZYDIS_MNEMONIC_PEXTRW:
    case ZYDIS_MNEMONIC_VPEXTRW:
        decoded.vectorMisc = VectorMiscOp::Pextr; decoded.vectorSourceBits = 16; break;
    case ZYDIS_MNEMONIC_PEXTRD:
    case ZYDIS_MNEMONIC_VPEXTRD:
        decoded.vectorMisc = VectorMiscOp::Pextr; decoded.vectorSourceBits = 32; break;
    case ZYDIS_MNEMONIC_PEXTRQ:
    case ZYDIS_MNEMONIC_VPEXTRQ:
        decoded.vectorMisc = VectorMiscOp::Pextr; decoded.vectorSourceBits = 64; break;
    case ZYDIS_MNEMONIC_PINSRB:
    case ZYDIS_MNEMONIC_VPINSRB:
        decoded.vectorMisc = VectorMiscOp::Pinsr; decoded.vectorSourceBits = 8; break;
    case ZYDIS_MNEMONIC_PINSRW:
    case ZYDIS_MNEMONIC_VPINSRW:
        decoded.vectorMisc = VectorMiscOp::Pinsr; decoded.vectorSourceBits = 16; break;
    case ZYDIS_MNEMONIC_PINSRD:
    case ZYDIS_MNEMONIC_VPINSRD:
        decoded.vectorMisc = VectorMiscOp::Pinsr; decoded.vectorSourceBits = 32; break;
    case ZYDIS_MNEMONIC_PINSRQ:
    case ZYDIS_MNEMONIC_VPINSRQ:
        decoded.vectorMisc = VectorMiscOp::Pinsr; decoded.vectorSourceBits = 64; break;
    case ZYDIS_MNEMONIC_PCMPEQB:
    case ZYDIS_MNEMONIC_VPCMPEQB:
        decoded.vectorElementBits = 8; break;
    case ZYDIS_MNEMONIC_PCMPEQW:
    case ZYDIS_MNEMONIC_VPCMPEQW:
        decoded.vectorElementBits = 16; break;
    case ZYDIS_MNEMONIC_PCMPEQD:
    case ZYDIS_MNEMONIC_VPCMPEQD:
        decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_PCMPGTB:
    case ZYDIS_MNEMONIC_VPCMPGTB:
        decoded.vectorGreater = true; decoded.vectorElementBits = 8; break;
    case ZYDIS_MNEMONIC_PCMPGTW:
    case ZYDIS_MNEMONIC_VPCMPGTW:
        decoded.vectorGreater = true; decoded.vectorElementBits = 16; break;
    case ZYDIS_MNEMONIC_PCMPGTD:
    case ZYDIS_MNEMONIC_VPCMPGTD:
        decoded.vectorGreater = true; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_PCMPEQQ:
        decoded.vectorMisc = VectorMiscOp::Pcmpeqq; decoded.vectorElementBits = 64; break;
    case ZYDIS_MNEMONIC_PCMPGTQ:
        decoded.vectorMisc = VectorMiscOp::Pcmpgtq; decoded.vectorElementBits = 64; break;
    case ZYDIS_MNEMONIC_PMOVMSKB:
    case ZYDIS_MNEMONIC_VPMOVMSKB:
        decoded.vectorMisc = VectorMiscOp::Pmovmskb; break;
    case ZYDIS_MNEMONIC_MOVMSKPD:
    case ZYDIS_MNEMONIC_VMOVMSKPD:
        decoded.vectorMisc = VectorMiscOp::Movmskpd; break;
    case ZYDIS_MNEMONIC_MOVMSKPS:
    case ZYDIS_MNEMONIC_VMOVMSKPS:
        decoded.vectorMisc = VectorMiscOp::Movmskps; break;
    case ZYDIS_MNEMONIC_VPCMPISTRM:
        decoded.vectorMisc = VectorMiscOp::Pcmpistrm; break;
    case ZYDIS_MNEMONIC_VPCMPISTRI:
        decoded.vectorMisc = VectorMiscOp::Pcmpistri; break;
    case ZYDIS_MNEMONIC_VPCMPESTRI:
        decoded.vectorMisc = VectorMiscOp::Pcmpestri; break;
    case ZYDIS_MNEMONIC_VBROADCASTF128:
        decoded.vectorMisc = VectorMiscOp::Vbroadcast128; break;
    case ZYDIS_MNEMONIC_VBROADCASTSD:
    case ZYDIS_MNEMONIC_VPBROADCASTQ:
        decoded.vectorMisc = VectorMiscOp::Vbroadcast; decoded.vectorSourceBits = 64; break;
    case ZYDIS_MNEMONIC_VPBROADCASTD:
        decoded.vectorMisc = VectorMiscOp::Vbroadcast; decoded.vectorSourceBits = 32; break;
    case ZYDIS_MNEMONIC_VPBROADCASTW:
        decoded.vectorMisc = VectorMiscOp::Vbroadcast; decoded.vectorSourceBits = 16; break;
    case ZYDIS_MNEMONIC_VPBROADCASTB:
        decoded.vectorMisc = VectorMiscOp::Vbroadcast; decoded.vectorSourceBits = 8; break;
    case ZYDIS_MNEMONIC_VPERMD:
    case ZYDIS_MNEMONIC_VPERMPS:
        decoded.vectorMisc = VectorMiscOp::VpermD; break;
    case ZYDIS_MNEMONIC_VPERMQ:
    case ZYDIS_MNEMONIC_VPERMPD:
        decoded.vectorMisc = VectorMiscOp::VpermQ;
        decoded.vectorElementBits = 64; break;
    case ZYDIS_MNEMONIC_VPERMILPS:
        decoded.vectorMisc = VectorMiscOp::Vpermil; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_VPERMILPD:
        decoded.vectorMisc = VectorMiscOp::Vpermil; decoded.vectorElementBits = 64; break;
    case ZYDIS_MNEMONIC_VPSLLVD:
        decoded.vectorMisc = VectorMiscOp::VshiftVariable;
        decoded.vectorShiftKind = 0; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_VPSRLVD:
        decoded.vectorMisc = VectorMiscOp::VshiftVariable;
        decoded.vectorShiftKind = 1; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_VPSRAVD:
        decoded.vectorMisc = VectorMiscOp::VshiftVariable;
        decoded.vectorShiftKind = 2; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_SHLX:
        decoded.shiftKind = 0; break;
    case ZYDIS_MNEMONIC_SHRX:
        decoded.shiftKind = 1; break;
    case ZYDIS_MNEMONIC_SARX:
        decoded.shiftKind = 2; break;
    case ZYDIS_MNEMONIC_ROL:
        decoded.rotateKind = 0; break;
    case ZYDIS_MNEMONIC_ROR:
        decoded.rotateKind = 1; break;
    case ZYDIS_MNEMONIC_RCL:
        decoded.rotateKind = 2; break;
    case ZYDIS_MNEMONIC_RCR:
        decoded.rotateKind = 3; break;
    case ZYDIS_MNEMONIC_VPSLLVQ:
        decoded.vectorMisc = VectorMiscOp::VshiftVariable;
        decoded.vectorShiftKind = 0; decoded.vectorElementBits = 64; break;
    case ZYDIS_MNEMONIC_VPSRLVQ:
        decoded.vectorMisc = VectorMiscOp::VshiftVariable;
        decoded.vectorShiftKind = 1; decoded.vectorElementBits = 64; break;
    case ZYDIS_MNEMONIC_VPBLENDD:
        decoded.vectorMisc = VectorMiscOp::Vpblendd; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_VPBLENDW:
        decoded.vectorMisc = VectorMiscOp::Vpblendw; decoded.vectorElementBits = 16; break;
    case ZYDIS_MNEMONIC_VCMPSS:
        decoded.vectorMisc = VectorMiscOp::Vcmpss;
        decoded.vectorElementBits = 32;
        decoded.vectorScalar = true;
        break;
    case ZYDIS_MNEMONIC_VCMPSD:
        decoded.vectorMisc = VectorMiscOp::Vcmpss;
        decoded.vectorElementBits = 64;
        decoded.vectorScalar = true;
        decoded.vectorDouble = true;
        break;
    case ZYDIS_MNEMONIC_VCMPPS:
        decoded.vectorMisc = VectorMiscOp::Vcmpss; decoded.vectorElementBits = 32; break;
    case ZYDIS_MNEMONIC_VCMPPD:
        decoded.vectorMisc = VectorMiscOp::Vcmpss;
        decoded.vectorElementBits = 64;
        decoded.vectorDouble = true;
        break;
    case ZYDIS_MNEMONIC_VINSERTI128:
    case ZYDIS_MNEMONIC_VINSERTF128: decoded.vectorMisc = VectorMiscOp::VinsertI128; break;
    case ZYDIS_MNEMONIC_VEXTRACTI128: decoded.vectorMisc = VectorMiscOp::VextractI128; break;
    case ZYDIS_MNEMONIC_VPERM2I128:
    case ZYDIS_MNEMONIC_VPERM2F128: decoded.vectorMisc = VectorMiscOp::Vperm2I128; break;
    default: break;
    }
    if (mnemonic == ZYDIS_MNEMONIC_COMISS || mnemonic == ZYDIS_MNEMONIC_COMISD)
        decoded.vectorOrdered = true;
}

void ApplyX87Metadata(ZydisMnemonic mnemonic, DecodedInstruction& decoded) {
    switch (mnemonic) {
    case ZYDIS_MNEMONIC_FLD: decoded.x87 = X87Op::Fld; break;
    case ZYDIS_MNEMONIC_FST: decoded.x87 = X87Op::Fst; break;
    case ZYDIS_MNEMONIC_FSTP: decoded.x87 = X87Op::Fstp; decoded.x87Pop = 1; break;
    case ZYDIS_MNEMONIC_FILD: decoded.x87 = X87Op::Fild; break;
    case ZYDIS_MNEMONIC_FIST: decoded.x87 = X87Op::Fist; break;
    case ZYDIS_MNEMONIC_FISTP: decoded.x87 = X87Op::Fistp; decoded.x87Pop = 1; break;
    case ZYDIS_MNEMONIC_FISTTP: decoded.x87 = X87Op::Fisttp; decoded.x87Pop = 1; break;
    case ZYDIS_MNEMONIC_FIADD: decoded.x87 = X87Op::Fiadd; break;
    case ZYDIS_MNEMONIC_FISUB: decoded.x87 = X87Op::Fisub; break;
    case ZYDIS_MNEMONIC_FIMUL: decoded.x87 = X87Op::Fimul; break;
    case ZYDIS_MNEMONIC_FIDIV: decoded.x87 = X87Op::Fidiv; break;
    case ZYDIS_MNEMONIC_FICOM: decoded.x87 = X87Op::Ficom; break;
    case ZYDIS_MNEMONIC_FICOMP: decoded.x87 = X87Op::Ficom; decoded.x87Pop = 1; break;
    case ZYDIS_MNEMONIC_FADD: decoded.x87 = X87Op::Fadd; break;
    case ZYDIS_MNEMONIC_FADDP: decoded.x87 = X87Op::Fadd; decoded.x87Pop = 1; break;
    case ZYDIS_MNEMONIC_FSUB: decoded.x87 = X87Op::Fsub; break;
    case ZYDIS_MNEMONIC_FSUBP: decoded.x87 = X87Op::Fsub; decoded.x87Pop = 1; break;
    case ZYDIS_MNEMONIC_FSUBR: decoded.x87 = X87Op::Fsubr; break;
    case ZYDIS_MNEMONIC_FSUBRP: decoded.x87 = X87Op::Fsubr; decoded.x87Pop = 1; break;
    case ZYDIS_MNEMONIC_FMUL: decoded.x87 = X87Op::Fmul; break;
    case ZYDIS_MNEMONIC_FMULP: decoded.x87 = X87Op::Fmul; decoded.x87Pop = 1; break;
    case ZYDIS_MNEMONIC_FDIV: decoded.x87 = X87Op::Fdiv; break;
    case ZYDIS_MNEMONIC_FDIVP: decoded.x87 = X87Op::Fdiv; decoded.x87Pop = 1; break;
    case ZYDIS_MNEMONIC_FDIVR: decoded.x87 = X87Op::Fdivr; break;
    case ZYDIS_MNEMONIC_FDIVRP: decoded.x87 = X87Op::Fdivr; decoded.x87Pop = 1; break;
    case ZYDIS_MNEMONIC_FCOM: decoded.x87 = X87Op::Fcom; break;
    case ZYDIS_MNEMONIC_FCOMP: decoded.x87 = X87Op::Fcom; decoded.x87Pop = 1; break;
    case ZYDIS_MNEMONIC_FCOMPP: decoded.x87 = X87Op::Fcom; decoded.x87Pop = 2; break;
    case ZYDIS_MNEMONIC_FUCOM: decoded.x87 = X87Op::Fucom; break;
    case ZYDIS_MNEMONIC_FUCOMP: decoded.x87 = X87Op::Fucom; decoded.x87Pop = 1; break;
    case ZYDIS_MNEMONIC_FUCOMPP: decoded.x87 = X87Op::Fucom; decoded.x87Pop = 2; break;
    case ZYDIS_MNEMONIC_FCOMI: decoded.x87 = X87Op::Fcomi; break;
    case ZYDIS_MNEMONIC_FUCOMI: decoded.x87 = X87Op::Fucomi; break;
    case ZYDIS_MNEMONIC_FCOMIP: decoded.x87 = X87Op::Fcomi; decoded.x87Pop = 1; break;
    case ZYDIS_MNEMONIC_FUCOMIP: decoded.x87 = X87Op::Fucomi; decoded.x87Pop = 1; break;
    case ZYDIS_MNEMONIC_FCMOVB:
    case ZYDIS_MNEMONIC_FCMOVBE:
    case ZYDIS_MNEMONIC_FCMOVE:
    case ZYDIS_MNEMONIC_FCMOVNB:
    case ZYDIS_MNEMONIC_FCMOVNBE:
    case ZYDIS_MNEMONIC_FCMOVNE:
    case ZYDIS_MNEMONIC_FCMOVNU:
    case ZYDIS_MNEMONIC_FCMOVU: decoded.x87 = X87Op::Fcmov; break;
    case ZYDIS_MNEMONIC_FCHS: decoded.x87 = X87Op::Fchs; break;
    case ZYDIS_MNEMONIC_FABS: decoded.x87 = X87Op::Fabs; break;
    case ZYDIS_MNEMONIC_FSQRT: decoded.x87 = X87Op::Fsqrt; break;
    case ZYDIS_MNEMONIC_FRNDINT: decoded.x87 = X87Op::Frndint; break;
    case ZYDIS_MNEMONIC_FSCALE: decoded.x87 = X87Op::Fscale; break;
    case ZYDIS_MNEMONIC_FPREM: decoded.x87 = X87Op::Fprem; break;
    case ZYDIS_MNEMONIC_FPREM1: decoded.x87 = X87Op::Fprem1; break;
    case ZYDIS_MNEMONIC_FXCH: decoded.x87 = X87Op::Fxch; break;
    case ZYDIS_MNEMONIC_FFREE: decoded.x87 = X87Op::Ffree; break;
    case ZYDIS_MNEMONIC_FINCSTP: decoded.x87 = X87Op::Fincstp; break;
    case ZYDIS_MNEMONIC_FDECSTP: decoded.x87 = X87Op::Fdecstp; break;
    case ZYDIS_MNEMONIC_FLD1: decoded.x87 = X87Op::FldConst; decoded.x87Constant = 0; break;
    case ZYDIS_MNEMONIC_FLDZ: decoded.x87 = X87Op::FldConst; decoded.x87Constant = 1; break;
    case ZYDIS_MNEMONIC_FLDPI: decoded.x87 = X87Op::FldConst; decoded.x87Constant = 2; break;
    case ZYDIS_MNEMONIC_FLDL2E: decoded.x87 = X87Op::FldConst; decoded.x87Constant = 3; break;
    case ZYDIS_MNEMONIC_FLDL2T: decoded.x87 = X87Op::FldConst; decoded.x87Constant = 4; break;
    case ZYDIS_MNEMONIC_FLDLG2: decoded.x87 = X87Op::FldConst; decoded.x87Constant = 5; break;
    case ZYDIS_MNEMONIC_FLDLN2: decoded.x87 = X87Op::FldConst; decoded.x87Constant = 6; break;
    case ZYDIS_MNEMONIC_FSIN: decoded.x87 = X87Op::Fsin; break;
    case ZYDIS_MNEMONIC_FCOS: decoded.x87 = X87Op::Fcos; break;
    case ZYDIS_MNEMONIC_FSINCOS: decoded.x87 = X87Op::Fsincos; break;
    case ZYDIS_MNEMONIC_FPTAN: decoded.x87 = X87Op::Fptan; break;
    case ZYDIS_MNEMONIC_FPATAN: decoded.x87 = X87Op::Fpatan; break;
    case ZYDIS_MNEMONIC_FYL2X: decoded.x87 = X87Op::Fyl2x; break;
    case ZYDIS_MNEMONIC_FYL2XP1: decoded.x87 = X87Op::Fyl2xp1; break;
    case ZYDIS_MNEMONIC_F2XM1: decoded.x87 = X87Op::F2xm1; break;
    case ZYDIS_MNEMONIC_FXTRACT: decoded.x87 = X87Op::Fxtract; break;
    case ZYDIS_MNEMONIC_FNINIT: decoded.x87 = X87Op::Finit; break;
    case ZYDIS_MNEMONIC_FNCLEX: decoded.x87 = X87Op::Fclex; break;
    case ZYDIS_MNEMONIC_FNSTCW: decoded.x87 = X87Op::Fstcw; break;
    case ZYDIS_MNEMONIC_FLDCW: decoded.x87 = X87Op::Fldcw; break;
    case ZYDIS_MNEMONIC_FNSTSW: decoded.x87 = X87Op::Fstsw; break;
    case ZYDIS_MNEMONIC_FNSTENV: decoded.x87 = X87Op::Fnstenv; break;
    case ZYDIS_MNEMONIC_FLDENV: decoded.x87 = X87Op::Fldenv; break;
    case ZYDIS_MNEMONIC_FNOP: decoded.x87 = X87Op::Fnop; break;
    case ZYDIS_MNEMONIC_FWAIT: decoded.x87 = X87Op::Fwait; break;
    default: break;
    }
}

std::string FormatInstruction(const ZydisDecodedInstruction& ins,
                              const ZydisDecodedOperand* operands,
                              uint64_t address) {
    ZydisFormatter formatter{};
    char buffer[256]{};
    if (ZYAN_SUCCESS(ZydisFormatterInit(&formatter, ZYDIS_FORMATTER_STYLE_INTEL)) &&
        ZYAN_SUCCESS(ZydisFormatterFormatInstruction(&formatter, &ins, operands,
            ins.operand_count_visible, buffer, sizeof(buffer), address, nullptr))) {
        return buffer;
    }
    return "<unformatted instruction>";
}

std::string BytesText(const uint8_t* bytes, size_t size) {
    std::ostringstream out;
    for (size_t i = 0; i < size; ++i) {
        if (i) out << ' ';
        out << std::hex << std::setw(2) << std::setfill('0') << unsigned(bytes[i]);
    }
    return out.str();
}

bool ConvertOperand(const ZydisDecodedInstruction& ins,
                    const ZydisDecodedOperand& source,
                    uint64_t address,
                    GuestOperand& target,
                    uint64_t& relativeTarget,
                    std::string& error) {
    target.width = source.size;
    switch (source.type) {
    case ZYDIS_OPERAND_TYPE_REGISTER:
        if (MapHighByteRegister(source.reg.value, target.reg)) {
            target.kind = OperandKind::Register;
            target.highByte = true;
            return true;
        }
        if (MapRegister(source.reg.value, target.reg)) {
            target.kind = OperandKind::Register;
            return true;
        }
        if (MapXmmRegister(source.reg.value, target.reg)) {
            target.kind = OperandKind::Xmm;
            return true;
        }
        if (MapYmmRegister(source.reg.value, target.reg)) {
            target.kind = OperandKind::Ymm;
            return true;
        }
        if (MapX87Register(source.reg.value, target.reg)) {
            target.kind = OperandKind::X87;
            return true;
        }
        error = "Unsupported register operand.";
        return false;
    case ZYDIS_OPERAND_TYPE_IMMEDIATE:
        target.kind = OperandKind::Immediate;
        target.immediate = source.imm.is_signed
            ? static_cast<uint64_t>(source.imm.value.s) : source.imm.value.u;
        if (source.imm.is_relative && !ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(
                &ins, &source, address, &relativeTarget))) {
            error = "Could not calculate relative branch destination.";
            return false;
        }
        return true;
    case ZYDIS_OPERAND_TYPE_MEMORY: {
        target.kind = OperandKind::Memory;
        if (ins.address_width != 64 && ins.address_width != 32) {
            error = "Only 32-bit and 64-bit guest memory addressing is supported.";
            return false;
        }
        target.address32 = ins.address_width == 32;
        target.displacement = source.mem.disp.has_displacement ? source.mem.disp.value : 0;
        target.scale = source.mem.scale ? source.mem.scale : 1;
        if (target.scale != 1 && target.scale != 2 && target.scale != 4 && target.scale != 8) {
            error = "Unsupported guest memory index scale.";
            return false;
        }
        if (source.mem.base != ZYDIS_REGISTER_NONE) {
            target.hasBase = true;
            if (!MapRegister(source.mem.base, target.reg)) {
                if (source.mem.base == ZYDIS_REGISTER_RIP) {
                    target.hasBase = false;
                    target.ripRelative = true;
                } else {
                    error = "Unsupported memory base register.";
                    return false;
                }
            }
        }
        if (source.mem.index != ZYDIS_REGISTER_NONE) {
            target.hasIndex = true;
            if (!MapRegister(source.mem.index, target.index)) {
                error = "Unsupported memory index register.";
                return false;
            }
        }
        if (source.mem.segment == ZYDIS_REGISTER_FS) target.segment = Segment::Fs;
        else if (source.mem.segment == ZYDIS_REGISTER_GS) target.segment = Segment::Gs;
        else if (source.mem.segment != ZYDIS_REGISTER_NONE &&
                 source.mem.segment != ZYDIS_REGISTER_DS &&
                 source.mem.segment != ZYDIS_REGISTER_SS &&
                 source.mem.segment != ZYDIS_REGISTER_CS &&
                 source.mem.segment != ZYDIS_REGISTER_ES) {
            error = "Unsupported segment override.";
            return false;
        }
        if ((ins.attributes & ZYDIS_ATTRIB_HAS_SEGMENT) &&
            !(ins.attributes & (ZYDIS_ATTRIB_HAS_SEGMENT_FS | ZYDIS_ATTRIB_HAS_SEGMENT_GS))) {
            error = "Explicit CS/DS/ES/SS segment overrides are unsupported.";
            return false;
        }
        return true;
    }
    default:
        error = "Unsupported operand kind.";
        return false;
    }
}

} // namespace

bool InstructionDecoder::DecodeOne(const Memory::IVirtualMemory& memory, uint64_t address,
                                   DecodedInstruction& decoded, std::string& error) const {
    std::array<uint8_t, 15> bytes{};
    size_t available = 0;
    // A block is translated once and then reused, but the old loop performed
    // up to fifteen checked one-byte reads per instruction. Fetch the whole
    // architectural window in one checked read and fall back only when the
    // window crosses a mapped boundary.
    if (address <= UINT64_MAX - bytes.size() &&
        memory.TryRead(address, bytes.data(), bytes.size())) {
        available = bytes.size();
    } else {
        for (; available < bytes.size(); ++available) {
            if (address > UINT64_MAX - available) break;
            if (!memory.TryRead(address + available, &bytes[available], 1)) break;
        }
    }
    size_t reportedLength = available;
    auto fail = [&](const std::string& reason) {
        std::ostringstream out;
        out << "Decode failure at RIP 0x" << std::hex << address << " bytes=";
        if (reportedLength == 0) out << "<unavailable>";
        else out << BytesText(bytes.data(), reportedLength);
        out << " reason=" << reason;
        error = out.str();
        return false;
    };
    if (!available) return fail("Guest instruction fetch failed");

    static thread_local ZydisDecoder decoder{};
    static thread_local bool decoderReady = false;
    if (!decoderReady) {
        if (!ZYAN_SUCCESS(ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64,
                                          ZYDIS_STACK_WIDTH_64))) {
            return fail("Zydis decoder initialization failed");
        }
        decoderReady = true;
    }
    ZydisDecodedInstruction ins{};
    std::array<ZydisDecodedOperand, ZYDIS_MAX_OPERAND_COUNT> operands{};
    if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, bytes.data(), available,
                                            &ins, operands.data()))) {
        return fail(bytes[0] == 0xF0
            ? "Invalid LOCK-prefixed guest instruction"
            : "Invalid or truncated guest instruction");
    }
    reportedLength = ins.length;

    if (ins.attributes & (ZYDIS_ATTRIB_HAS_EVEX | ZYDIS_ATTRIB_HAS_MVEX)) {
        return fail("EVEX/MVEX guest instructions are not implemented");
    }

    GuestOpcode opcode{};
    Condition condition = Condition::Equal;
    if (!MapOpcode(ins.mnemonic, opcode, condition)) {
        std::ostringstream reason;
        reason << "Unsupported guest opcode mnemonic="
               << (ZydisMnemonicGetString(ins.mnemonic)
                   ? ZydisMnemonicGetString(ins.mnemonic) : "<unknown>");
        return fail(reason.str());
    }
    if (ins.operand_count_visible > 4) {
        return fail("Guest instructions with more than four operands are unsupported");
    }

    decoded = {};
    decoded.vex = (ins.attributes & ZYDIS_ATTRIB_HAS_VEX) != 0;
    if (ins.operand_count_visible > 0 &&
        (operands[0].size == 128 || operands[0].size == 256)) {
        decoded.vectorWidth = operands[0].size;
    }
    // MOVSD is overloaded: the SSE scalar move has visible operands, while
    // the no-operand form is the 32-bit string move. Zydis reports the string
    // form with zero visible operands.
    if (ins.mnemonic == ZYDIS_MNEMONIC_MOVSD && ins.operand_count_visible == 0)
        opcode = GuestOpcode::StringMove;
    // CMPSD is overloaded between the SSE scalar compare and the string
    // compare form. Only the zero-operand encoding is the string instruction.
    if (ins.mnemonic == ZYDIS_MNEMONIC_CMPSD && ins.operand_count_visible != 0)
        opcode = GuestOpcode::VectorCompare;
    if (ins.mnemonic == ZYDIS_MNEMONIC_BSR) decoded.bitScanReverse = true;
    if (ins.mnemonic == ZYDIS_MNEMONIC_BLSI) decoded.blsOperation = BlsOp::Isolate;
    else if (ins.mnemonic == ZYDIS_MNEMONIC_BLSMSK) decoded.blsOperation = BlsOp::Mask;
    else if (ins.mnemonic == ZYDIS_MNEMONIC_BLSR) decoded.blsOperation = BlsOp::Reset;
    if (ins.mnemonic == ZYDIS_MNEMONIC_BTS) decoded.bitOperation = BitOp::Set;
    else if (ins.mnemonic == ZYDIS_MNEMONIC_BTR) decoded.bitOperation = BitOp::Reset;
    else if (ins.mnemonic == ZYDIS_MNEMONIC_BTC) decoded.bitOperation = BitOp::Complement;
    if (opcode == GuestOpcode::StringMove || opcode == GuestOpcode::StringCompare ||
        opcode == GuestOpcode::StringLoad) {
        switch (ins.mnemonic) {
        case ZYDIS_MNEMONIC_MOVSB:
        case ZYDIS_MNEMONIC_STOSB:
        case ZYDIS_MNEMONIC_SCASB:
        case ZYDIS_MNEMONIC_CMPSB:
        case ZYDIS_MNEMONIC_LODSB: decoded.stringElementBits = 8; break;
        case ZYDIS_MNEMONIC_MOVSW:
        case ZYDIS_MNEMONIC_STOSW:
        case ZYDIS_MNEMONIC_SCASW:
        case ZYDIS_MNEMONIC_CMPSW:
        case ZYDIS_MNEMONIC_LODSW: decoded.stringElementBits = 16; break;
        case ZYDIS_MNEMONIC_MOVSD:
        case ZYDIS_MNEMONIC_STOSD:
        case ZYDIS_MNEMONIC_SCASD:
        case ZYDIS_MNEMONIC_CMPSD:
        case ZYDIS_MNEMONIC_LODSD: decoded.stringElementBits = 32; break;
        default: decoded.stringElementBits = 64; break;
        }
        decoded.stringStore = ins.mnemonic == ZYDIS_MNEMONIC_STOSB ||
            ins.mnemonic == ZYDIS_MNEMONIC_STOSW ||
            ins.mnemonic == ZYDIS_MNEMONIC_STOSD ||
            ins.mnemonic == ZYDIS_MNEMONIC_STOSQ;
        decoded.stringAccumulatorSource = ins.mnemonic == ZYDIS_MNEMONIC_SCASB ||
            ins.mnemonic == ZYDIS_MNEMONIC_SCASW ||
            ins.mnemonic == ZYDIS_MNEMONIC_SCASD ||
            ins.mnemonic == ZYDIS_MNEMONIC_SCASQ;
        if (ins.attributes & ZYDIS_ATTRIB_HAS_REPNE) decoded.rep = RepPrefix::Repne;
        else if (ins.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE))
            decoded.rep = RepPrefix::Repe;
    }
    if (opcode == GuestOpcode::Fence) {
        if (ins.mnemonic == ZYDIS_MNEMONIC_LFENCE) decoded.fenceKind = 1;
        else if (ins.mnemonic == ZYDIS_MNEMONIC_SFENCE) decoded.fenceKind = 2;
        else if (ins.mnemonic == ZYDIS_MNEMONIC_PAUSE) decoded.fenceKind = 3;
        else decoded.fenceKind = 0;
    }
    if (address > UINT64_MAX - ins.length) {
        return fail("Guest instruction address overflows the address space");
    }
    decoded.address = address;
    decoded.length = ins.length;
    decoded.nextAddress = address + ins.length;
    // One-operand IMUL is the implicit RDX:RAX form, distinct from the two- and
    // three-operand register/memory forms.
    if (opcode == GuestOpcode::Imul && ins.operand_count_visible == 1)
        opcode = GuestOpcode::Imul1;
    ApplyVectorMetadata(ins.mnemonic, decoded);
    if (opcode == GuestOpcode::X87) ApplyX87Metadata(ins.mnemonic, decoded);
    decoded.opcode = opcode;
    // The lane helpers in VectorMisc cover instructions whose Zydis mnemonics
    // share the map table group with PackedCompare. Their metadata selects
    // the helper, so their opcode must agree with that metadata rather than
    // with the group fallthrough label.
    if (decoded.vectorMisc != VectorMiscOp::None) decoded.opcode = GuestOpcode::VectorMisc;
    decoded.condition = condition;
    decoded.operandCount = ins.operand_count_visible;
    decoded.locked = (ins.attributes & ZYDIS_ATTRIB_HAS_LOCK) != 0;
    // Zydis reports an architecturally invalid LOCK prefix on a register-only
    // form as an ignored prefix rather than a decoded LOCK attribute. Keep the
    // raw prefix visible so the translator can reject it explicitly instead of
    // silently executing a non-atomic instruction.
    for (ZyanU8 i = 0; i < ins.raw.prefix_count; ++i) {
        if (ins.raw.prefixes[i].value == 0xF0) {
            decoded.locked = true;
            break;
        }
    }
    // Some invalid LOCK placements are reported by Zydis as decoded without
    // the prefix. The byte itself is unambiguous, so retain it as well.
    if (available != 0 && bytes[0] == 0xF0) decoded.locked = true;
    decoded.text = FormatInstruction(ins, operands.data(), address);
    std::copy_n(bytes.data(), ins.length, decoded.bytes.data());
    if (opcode == GuestOpcode::Jmp || opcode == GuestOpcode::Jcc ||
        opcode == GuestOpcode::Call) {
        decoded.controlFlow = true;
        if (opcode == GuestOpcode::Call || opcode == GuestOpcode::Jmp) {
            if (ins.operand_count_visible != 1) {
                return fail("CALL/JMP must have exactly one target operand");
            }
            const ZydisDecodedOperand& target = operands[0];
            if (target.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                if (!target.imm.is_relative) {
                    return fail("Only relative immediate CALL/JMP targets are supported");
                }
            } else if (target.type != ZYDIS_OPERAND_TYPE_REGISTER &&
                       target.type != ZYDIS_OPERAND_TYPE_MEMORY) {
                return fail("CALL/JMP supports relative, register, or memory targets only");
            }
        } else if (ins.operand_count_visible != 1 ||
                   operands[0].type != ZYDIS_OPERAND_TYPE_IMMEDIATE ||
                   !operands[0].imm.is_relative) {
            return fail("Conditional branches support relative immediate targets only");
        }
    } else if (opcode == GuestOpcode::Ret) {
        decoded.controlFlow = true;
        if (decoded.operandCount != 0) {
            return fail("RET with an immediate stack adjustment is unsupported");
        }
    } else if (opcode == GuestOpcode::Trap) {
        decoded.controlFlow = true;
        if (decoded.operandCount != 0) {
            return fail("UD2 unexpectedly reported operands");
        }
    } else if (opcode == GuestOpcode::Movntdq) {
        if ((ins.attributes & ZYDIS_ATTRIB_HAS_VEX) == 0 ||
            ins.operand_count_visible != 2 ||
            operands[0].type != ZYDIS_OPERAND_TYPE_MEMORY || operands[0].size != 128 ||
            operands[1].type != ZYDIS_OPERAND_TYPE_REGISTER || operands[1].size != 128) {
            return fail("VMOVNTDQ requires a VEX.128 XMM source and a 128-bit memory destination");
        }
    } else if (opcode == GuestOpcode::Movntdqa) {
        if (ins.operand_count_visible != 2 ||
            operands[0].type != ZYDIS_OPERAND_TYPE_REGISTER || operands[0].size != 128 ||
            operands[1].type != ZYDIS_OPERAND_TYPE_MEMORY || operands[1].size != 128 ||
            ((ins.attributes & ZYDIS_ATTRIB_HAS_VEX) != 0 && ins.raw.vex.L != 0)) {
            return fail("MOVNTDQA/VMOVNTDQA requires a 128-bit memory load into an XMM register");
        }
    } else if (opcode == GuestOpcode::Cvtss2sd || opcode == GuestOpcode::Cvtsd2ss) {
        if ((ins.attributes & ZYDIS_ATTRIB_HAS_VEX) != 0 &&
            (ins.raw.vex.L != 0 || ins.operand_count_visible != 3)) {
            return fail("VCVTSS2SD/VCVTSD2SS require a VEX.128 encoding with three operands");
        }
    } else if (ins.mnemonic == ZYDIS_MNEMONIC_VSQRTSS) {
        if ((ins.attributes & ZYDIS_ATTRIB_HAS_VEX) == 0 ||
            ins.raw.vex.L != 0 || ins.operand_count_visible != 3) {
            return fail("VSQRTSS requires a VEX.128 encoding with three operands");
        }
    }
    for (uint8_t i = 0; i < decoded.operandCount; ++i) {
        uint64_t branchTarget = 0;
        if (!ConvertOperand(ins, operands[i], address, decoded.operands[i], branchTarget, error)) {
            std::ostringstream reason;
            reason << error << " (" << decoded.text << ")";
            return fail(reason.str());
        }
        if (operands[i].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && operands[i].imm.is_relative)
            decoded.branchTarget = branchTarget;
    }
    return true;
}

} // namespace Layra::Core::Cpu::Recompiler
