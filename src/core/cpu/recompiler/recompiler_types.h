// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace Layra::Core::Cpu::Recompiler {

enum class GuestOpcode : uint8_t {
    Nop,
    Mov,
    Movzx,
    Movsx,
    Movbe,
    Bswap,
    Add,
    Adc,
    Sub,
    Sbb,
    Cmp,
    Test,
    Xor,
    And,
    Andn,
    Or,
    Imul,
    Mulx,
    Inc,
    Dec,
    Neg,
    Not,
    Shl,
    Shr,
    Sar,
    Shiftx,
    Bextr,
    Bzhi,
    Bls,
    Rotate,
    Rorx,
    Jmp,
    Je,
    Jne,
    Jcc,
    Setcc,
    Cmov,
    Movd,
    Movq,
    Movaps,
    Movups,
    Movdqa,
    Movdqu,
    Movntdq,
    Movntdqa,
    Movss,
    Movsd,
    Movhps,
    Movlps,
    Movlhps,
    Movhlps,
    VectorLogic,
    VectorAdd,
    VectorSub,
    VectorMul,
    VectorFma,
    VectorRcpSqrt,
    VectorShift,
    VectorDiv,
    VectorMin,
    VectorMax,
    VectorCompare,
    PackedAdd,
    PackedSub,
    PackedCompare,
    Cvtsi2ss,
    Cvtsi2sd,
    Cvttss2si,
    Cvttsd2si,
    Cvtss2si,
    Cvtsd2si,
    Cvtss2sd,
    Cvtsd2ss,
    Cvtdq2ps,
    Cvttps2dq,
    Cvtps2dq,
    Cvtps2pd,
    Cvtpd2ps,
    Ldmxcsr,
    Stmxcsr,
    BitScan,
    BitTest,
    Popcnt,
    Lzcnt,
    Tzcnt,
    StringMove,
    StringCompare,
    StringLoad,
    Cmpxchg,
    Cmpxchg8b,
    Xadd,
    Xchg,
    Fence,
    Cpuid,
    Rdtsc,
    Rdtscp,
    Xgetbv,
    Xsetbv,
    Xsave,
    Xrstor,
    Fxsave,
    Fxrstor,
    Cld,
    Std,
    Movddup,
    Lddqu,
    Pshufb,
    Pmulld,
    Pminsd,
    Pmaxsd,
    Ptest,
    Roundps,
    Roundpd,
    Roundss,
    Pshufd,
    VectorMisc,
    Broadcastss,
    ZeroUpper,
    ZeroAll,
    Mul,
    Imul1,
    Div,
    Idiv,
    Call,
    Ret,
    Push,
    Pop,
    Lea,
    Leave,
    Cdqe,
    Cwde,
    Cdq,
    Cwd,
    Cqo,
    Trap,
    Int,
    X87,
};

/// x87 operations handled by the checked X87 helper. Values live as host
/// doubles; 80-bit extended precision is approximated and converted only at
/// m80 load/store boundaries.
enum class X87Op : uint8_t {
    None,
    Fld,
    Fst,
    Fstp,
    Fild,
    Fist,
    Fistp,
    Fisttp,
    Fiadd,
    Fisub,
    Fimul,
    Fidiv,
    Ficom,
    Ficomp,
    Fadd,
    Fsub,
    Fsubr,
    Fmul,
    Fdiv,
    Fdivr,
    Fcom,
    Fcomp,
    Fcompp,
    Fucom,
    Fucomp,
    Fucompp,
    Fcomi,
    Fucomi,
    Fcomip,
    Fucomip,
    Fcmov,
    Fchs,
    Fabs,
    Fsqrt,
    Frndint,
    Fscale,
    Fprem,
    Fprem1,
    Fxch,
    Ffree,
    Fincstp,
    Fdecstp,
    FldConst,
    Fsin,
    Fcos,
    Fsincos,
    Fptan,
    Fpatan,
    Fyl2x,
    Fyl2xp1,
    F2xm1,
    Fxtract,
    Finit,
    Fclex,
    Fstcw,
    Fldcw,
    Fstsw,
    Fnstenv,
    Fldenv,
    Fnop,
    Fwait,
};

/// x86 condition encodings used by every Jcc alias. The values intentionally
/// follow the architectural `tttn` encoding so aliases collapse to one form.
enum class Condition : uint8_t {
    Overflow = 0x0,
    NoOverflow = 0x1,
    Below = 0x2,
    AboveOrEqual = 0x3,
    Equal = 0x4,
    NotEqual = 0x5,
    BelowOrEqual = 0x6,
    Above = 0x7,
    Sign = 0x8,
    NoSign = 0x9,
    Parity = 0xA,
    NoParity = 0xB,
    Less = 0xC,
    GreaterOrEqual = 0xD,
    LessOrEqual = 0xE,
    Greater = 0xF,
};

enum class OperandKind : uint8_t { None, Register, Immediate, Memory, Xmm, Ymm, X87 };
enum class Segment : uint8_t { Default, Fs, Gs };
enum class VectorLogicOp : uint8_t { Xor, And, Or, AndNot };
enum class BitOp : uint8_t { Test, Set, Reset, Complement };
enum class RepPrefix : uint8_t { None, Repe, Repne };

/// Curated SSE3/SSSE3/SSE4.1 and AVX2 operations whose lane semantics are
/// easier to express exactly than to map one-to-one onto host instructions.
/// Every unlisted mnemonic remains a named decoder rejection.
/// BMI1 lowest-set-bit operations. All three are two-operand instructions
/// with distinct flag rules.
enum class BlsOp : uint8_t { Isolate, Mask, Reset };

enum class VectorMiscOp : uint8_t {
    None,
    AddSub,
    HorizontalAdd,
    HorizontalSub,
    Shuf,
    MoveSldup,
    MoveShdup,
    Pabs,
    Palignr,
    PHorizontalAdd,
    PHorizontalSub,
    Pmaddubsw,
    Pmulhrsw,
    Psign,
    PackSigned,
    PackUnsigned,
    PunpackLow,
    PunpackHigh,
    PMin,
    PMax,
    PmovSignExtend,
    PmovZeroExtend,
    Blend,
    BlendVariable,
    DotProduct,
    Insertps,
    Extractps,
    Pextr,
    Pinsr,
    Pcmpeqq,
    Pcmpgtq,
    Pcmpistrm,
    Pcmpistri,
    Pcmpestri,
    Vbroadcast,
    Vbroadcast128,
    VpermD,
    VpermQ,
    VpermPs,
    Vpermil,
    VshiftVariable,
    Vpblendd,
    Vpblendw,
    Vcmpss,
    VinsertI128,
    VextractI128,
    Vperm2I128,
    Pmovmskb,
    Movmskpd,
    Movmskps,
};

struct GuestOperand {
    OperandKind kind = OperandKind::None;
    uint8_t reg = 0;
    uint8_t index = 0;
    uint8_t scale = 1;
    uint16_t width = 0;
    int64_t displacement = 0;
    uint64_t immediate = 0;
    Segment segment = Segment::Default;
    bool hasBase = false;
    bool hasIndex = false;
    bool ripRelative = false;
    /// 0x67 address-size override: the effective address is computed modulo
    /// 2^32 and then zero-extended to 64 bits.
    bool address32 = false;
    /// AH/BH/CH/DH select bits 15:8 of the mapped GPR.
    bool highByte = false;
};

struct DecodedInstruction {
    uint64_t address = 0;
    uint64_t nextAddress = 0;
    uint64_t branchTarget = 0;
    GuestOpcode opcode = GuestOpcode::Nop;
    Condition condition = Condition::Equal;
    // Vector instruction metadata. Element bits describe packed integer lanes;
    // scalar/double describe scalar SSE arithmetic and compare width.
    VectorLogicOp vectorLogic = VectorLogicOp::Xor;
    /// FMA3 operand order: 0 = 132, 1 = 213, 2 = 231. Subtract selects
    /// VFMSUB instead of VFMADD for the same order.
    uint8_t fmaOrder = 0;
    bool fmaSubtract = false;
    /// True for VFNMADD/VFNMSUB: the product is negated before the add/sub.
    bool fmaNegate = false;
    /// Selects reciprocal-square-root for VectorRcpSqrt (false = reciprocal).
    bool vectorRsqrt = false;
    /// Selects square-root for VectorRcpSqrt (VSQRTSS).
    bool vectorSqrt = false;
    bool vectorShiftLeft = false;
    bool vectorShiftArithmetic = false;
    /// Whole-register byte shift (VPSLLDQ/VPSRLDQ) instead of per-lane shift.
    bool vectorShiftBytes = false;
    uint8_t vectorElementBits = 32;
    bool vectorGreater = false;
    bool vectorScalar = false;
    bool vectorDouble = false;
    bool vectorOrdered = false;
    bool vex = false;
    uint16_t vectorWidth = 0;
    VectorMiscOp vectorMisc = VectorMiscOp::None;
    // x87 metadata. x87Pop is the number of stack pops after the operation;
    // x87Constant selects the FLD constant (0=1, 1=0, 2=pi, 3=log2e, 4=log2t,
    // 5=log10(2), 6=ln(2)).
    X87Op x87 = X87Op::None;
    uint8_t x87Pop = 0;
    uint8_t x87Constant = 0;
    // Source lane width for widening moves (PMOVSX/PMOVZX/PINSR); zero means
    // the operation has no separate source width.
    uint8_t vectorSourceBits = 0;
    bool vectorUnsigned = false;
    bool vectorHigh = false;
    // VSHIFT: 0=left, 1=logical right, 2=arithmetic right.
    uint8_t vectorShiftKind = 0;
    uint8_t shiftKind = 0;
    uint8_t rotateKind = 0;
    BlsOp blsOperation = BlsOp::Isolate;
    BitOp bitOperation = BitOp::Test;
    bool bitScanReverse = false;
    bool stringStore = false;
    bool stringAccumulatorSource = false; // SCAS reads RAX instead of [RSI]
    uint8_t stringElementBits = 8;
    // Fence: 0=MFENCE, 1=LFENCE, 2=SFENCE, 3=PAUSE.
    uint8_t fenceKind = 0;
    RepPrefix rep = RepPrefix::None;
    std::array<GuestOperand, 4> operands{};
    uint8_t operandCount = 0;
    uint8_t length = 0;
    std::array<uint8_t, 15> bytes{};
    bool controlFlow = false;
    bool locked = false;
    std::string text;
};

struct BasicBlock {
    uint64_t guestAddress = 0;
    uint64_t sequentialAddress = 0;
    std::vector<DecodedInstruction> instructions;
    std::vector<uint8_t> sourceBytes;
    bool endsAtControlFlow = false;
};

struct RecompilerCacheStats {
    uint64_t compiledBlocks = 0;
    uint64_t cacheHits = 0;
    uint64_t cacheLookups = 0;
    uint64_t invalidations = 0;
    uint64_t executions = 0;
    uint64_t verifiedBytes = 0;
    uint64_t generatedCodeBytes = 0;
};

} // namespace Layra::Core::Cpu::Recompiler
