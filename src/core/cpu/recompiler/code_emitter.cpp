// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "code_emitter.h"

#include <Zydis/Zydis.h>
#include <atomic>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <limits>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>
#include "../guest_cpuid.h"
#include "../../diagnostics/mb3_canary_diag.h"
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(__GNUC__)
#include <cpuid.h>
#include <x86intrin.h>
#endif

namespace Layra::Core::Cpu::Recompiler {
namespace {
using namespace asmjit;
using namespace asmjit::x86;

// x86-64 architectural flag bits that guest conditional branches observe.
constexpr uint64_t kFlagCF = 1ULL << 0;
constexpr uint64_t kFlagPF = 1ULL << 2;
constexpr uint64_t kFlagAF = 1ULL << 4;
constexpr uint64_t kFlagZF = 1ULL << 6;
constexpr uint64_t kFlagSF = 1ULL << 7;
constexpr uint64_t kFlagOF = 1ULL << 11;
constexpr uint64_t kArithmeticFlags = kFlagCF | kFlagPF | kFlagAF | kFlagZF | kFlagSF | kFlagOF;
constexpr uint64_t kLogicalFlags = kFlagCF | kFlagPF | kFlagZF | kFlagSF | kFlagOF;

int32_t GprOffset(uint8_t reg) {
    return static_cast<int32_t>(offsetof(ExecutionState, gpr) + reg * sizeof(uint64_t));
}
int32_t FlagsOffset() { return static_cast<int32_t>(offsetof(ExecutionState, flags)); }
int32_t RipOffset() { return static_cast<int32_t>(offsetof(ExecutionState, rip)); }
int32_t ScratchOffset() { return static_cast<int32_t>(offsetof(ExecutionState, scratch)); }
int32_t InstructionIndexOffset() {
    return static_cast<int32_t>(offsetof(ExecutionState, instructionIndex));
}
int32_t XmmOffset(uint8_t reg) {
    return static_cast<int32_t>(offsetof(ExecutionState, ymm) + reg * 32);
}
int32_t YmmUpperOffset(uint8_t reg) {
    return static_cast<int32_t>(offsetof(ExecutionState, ymm) + reg * 32 + 16);
}
int32_t MxcsrOffset() { return static_cast<int32_t>(offsetof(ExecutionState, mxcsr)); }
int32_t HostMxcsrOffset() { return static_cast<int32_t>(offsetof(ExecutionState, hostMxcsr)); }
int32_t ActiveMxcsrOffset() { return static_cast<int32_t>(offsetof(ExecutionState, activeMxcsr)); }
int32_t VectorScratchOffset() {
    return static_cast<int32_t>(offsetof(ExecutionState, vectorScratch));
}
int32_t TrapOffset() { return static_cast<int32_t>(offsetof(ExecutionState, trap)); }
int32_t ContextOffset() { return static_cast<int32_t>(offsetof(ExecutionState, context)); }
int32_t FsBaseOffset() { return static_cast<int32_t>(offsetof(HLE::CpuContext, fsBase)); }
int32_t GsBaseOffset() { return static_cast<int32_t>(offsetof(HLE::CpuContext, gsBase)); }

/// Restores the host MXCSR before returning to emulator code; guest rounding
/// and exception masks must never leak into HLE handlers on the same thread.
void EmitEpilogue(Assembler& a) {
    // Merge the host MXCSR exception-status bits produced by this block into
    // the guest control word. The host copy was loaded with all exceptions
    // masked, so these bits are observable without faulting the host. Control
    // bits (rounding, FTZ/DAZ, masks) remain exactly what the guest set.
    a.stmxcsr(ptr(r12, ActiveMxcsrOffset()));
    a.mov(eax, ptr(r12, ActiveMxcsrOffset()));
    a.and_(eax, imm(0x3F));
    a.or_(eax, ptr(r12, MxcsrOffset()));
    a.mov(ptr(r12, MxcsrOffset()), eax);
    a.ldmxcsr(ptr(r12, HostMxcsrOffset()));
    a.add(rsp, 32);
    a.pop(r14);
    a.pop(r13);
    a.pop(r12);
    a.ret();
}

/// Loads the guest MXCSR with all exceptions masked so guest rounding/FTZ
/// applies while unmasked guest exception state cannot fault the host.
void EmitLoadActiveMxcsr(Assembler& a) {
    a.mov(eax, ptr(r12, MxcsrOffset()));
    a.or_(eax, imm(0x1F80));
    a.mov(ptr(r12, ActiveMxcsrOffset()), eax);
    a.ldmxcsr(ptr(r12, ActiveMxcsrOffset()));
}

#if defined(_WIN32)
const Gp& Arg0() { return rcx; }
const Gp& Arg1() { return rdx; }
const Gp& Arg2() { return r8; }
const Gp& Arg3() { return r9; }
#else
const Gp& Arg0() { return rdi; }
const Gp& Arg1() { return rsi; }
const Gp& Arg2() { return rdx; }
const Gp& Arg3() { return rcx; }
#endif

Gp WidthReg(const Gp& reg, unsigned bits) {
    switch (bits) {
    case 64: return reg;
    case 32: return reg.r32();
    case 16: return reg.r16();
    default: return reg.r8();
    }
}

uint64_t CalculateEffectiveAddress(const ExecutionState* state, const DecodedInstruction* ins,
                                   const GuestOperand& mem, bool applySegment) {
    // x86-64 effective-address arithmetic wraps modulo 2^64; a 0x67
    // address-size override computes in 32 bits and zero-extends the result.
    // Unsigned arithmetic gives that behavior without signed-overflow UB.
    uint64_t address = 0;
    if (mem.address32) {
        uint32_t narrow = mem.ripRelative
            ? static_cast<uint32_t>(ins->nextAddress)
            : (mem.hasBase ? static_cast<uint32_t>(state->gpr[mem.reg]) : 0u);
        if (mem.hasIndex) {
            narrow += static_cast<uint32_t>(state->gpr[mem.index]) *
                static_cast<uint32_t>(mem.scale);
        }
        narrow += static_cast<uint32_t>(mem.displacement);
        address = narrow;
    } else {
        address = mem.ripRelative ? ins->nextAddress :
            (mem.hasBase ? state->gpr[mem.reg] : 0);
        if (mem.hasIndex) address += state->gpr[mem.index] * static_cast<uint64_t>(mem.scale);
        address += static_cast<uint64_t>(mem.displacement);
    }
    if (applySegment && mem.segment == Segment::Fs) address += state->context->fsBase;
    if (applySegment && mem.segment == Segment::Gs) address += state->context->gsBase;
    return address;
}

void NotifyMemory(ExecutionState* state, uint64_t address, uint32_t bits, bool write,
                  const uint8_t* before, const uint8_t* after, size_t bytes,
                  bool beforeValid) {
    if (!state->observer) return;
    Diagnostics::GuestMemoryObservation observation;
    observation.rip = state->rip;
    observation.address = address;
    observation.bits = bits;
    observation.write = write;
    observation.before = before;
    observation.after = after;
    observation.bytes = bytes;
    observation.beforeValid = beforeValid;
    observation.threadId = state->guestThreadId;
    observation.gpr = state->gpr;
            observation.rsp = state->gpr[4];
        observation.rbp = state->gpr[5];
        observation.instructionIndex = state->instructionIndex;
        state->observer->OnMemoryAccess(observation);
}

/// Checked guest memory access used by every emitted memory operand. Keeping
/// the width here (instead of writing host words directly) means an unmapped
/// guest address produces a guest fault instead of a host access violation.
bool LoadGuestValue(ExecutionState* state, uint64_t address, uint32_t bits) {
    ::Layra::Core::Diagnostics::Mb3Canary::SetCurrentGuestPc(state->rip);
    state->faultAddress = address;
    state->faultBits = bits;
    state->faultWrite = false;
    HLE::CpuContext& context = *state->context;
    uint64_t value = 0;
    bool ok = false;
    switch (bits) {
    case 64: ok = context.TryReadUInt64(address, value); break;
    case 32: {
        uint32_t narrow = 0;
        ok = context.Memory().TryRead(address, reinterpret_cast<uint8_t*>(&narrow), sizeof(narrow));
        value = narrow;
        break;
    }
    case 16: {
        uint16_t narrow = 0;
        ok = context.Memory().TryRead(address, reinterpret_cast<uint8_t*>(&narrow), sizeof(narrow));
        value = narrow;
        break;
    }
    case 8: {
        uint8_t narrow = 0;
        ok = context.Memory().TryRead(address, &narrow, sizeof(narrow));
        value = narrow;
        break;
    }
    default:
        state->memoryFault = true;
        return false;
    }
    if (!ok) {
        state->memoryFault = true;
        return false;
    }
    state->scratch = value;
    if (state->observer) {
        uint8_t bytes[8]{};
        std::memcpy(bytes, &value, bits / 8);
        NotifyMemory(state, address, bits, false, bytes, bytes, bits / 8, true);
    }
    return true;
}

bool StoreGuestValue(ExecutionState* state, uint64_t address, uint32_t bits, uint64_t value) {
    ::Layra::Core::Diagnostics::Mb3Canary::SetCurrentGuestPc(state->rip);
    state->faultAddress = address;
    state->faultBits = bits;
    state->faultWrite = true;
    state->faultAddress = address;
    HLE::CpuContext& context = *state->context;
    uint8_t before[8]{};
    const bool beforeValid = state->observer && bits <= 64 &&
        context.Memory().TryRead(address, before, bits / 8);
    bool ok = false;
    switch (bits) {
    case 64: ok = context.TryWriteUInt64(address, value); break;
    case 32: {
        const uint32_t narrow = static_cast<uint32_t>(value);
        ok = context.Memory().TryWrite(address, reinterpret_cast<const uint8_t*>(&narrow), sizeof(narrow));
        break;
    }
    case 16: {
        const uint16_t narrow = static_cast<uint16_t>(value);
        ok = context.Memory().TryWrite(address, reinterpret_cast<const uint8_t*>(&narrow), sizeof(narrow));
        break;
    }
    case 8: {
        const uint8_t narrow = static_cast<uint8_t>(value);
        ok = context.Memory().TryWrite(address, &narrow, sizeof(narrow));
        break;
    }
    default:
        state->memoryFault = true;
        return false;
    }
    if (!ok) state->memoryFault = true;
    if (ok && state->observer) {
        uint8_t after[8]{};
        std::memcpy(after, &value, bits / 8);
        NotifyMemory(state, address, bits, true, before, after, bits / 8, beforeValid);
    }
    return ok;
}

/// Checked 16-byte guest reads/writes stage through ExecutionState so the
/// emitted block never dereferences a guest address directly.
bool LoadGuestVector(ExecutionState* state, uint64_t address) {
    ::Layra::Core::Diagnostics::Mb3Canary::SetCurrentGuestPc(state->rip);
    state->faultAddress = address;
    state->faultBits = 128;
    state->faultWrite = false;
    if (!state->context->Memory().TryRead(address, state->vectorScratch, 16)) {
        state->memoryFault = true;
        return false;
    }
    if (state->observer) {
        NotifyMemory(state, address, 128, false, state->vectorScratch,
                     state->vectorScratch, 16, true);
    }
    return true;
}

bool LoadGuestVector256(ExecutionState* state, uint64_t address) {
    ::Layra::Core::Diagnostics::Mb3Canary::SetCurrentGuestPc(state->rip);
    state->faultAddress = address;
    state->faultBits = 256;
    state->faultWrite = false;
    if (!state->context->Memory().TryRead(address, state->vectorScratch, 32)) {
        state->memoryFault = true;
        return false;
    }
    if (state->observer) {
        NotifyMemory(state, address, 256, false, state->vectorScratch,
                     state->vectorScratch, 32, true);
    }
    return true;
}

bool CheckVectorAlignment(ExecutionState* state, uint64_t address, uint64_t mask) {
    state->faultAddress = address;
    if (address & mask) {
        state->memoryFault = true;
        return false;
    }
    return true;
}

bool StoreGuestVector(ExecutionState* state, uint64_t address) {
    ::Layra::Core::Diagnostics::Mb3Canary::SetCurrentGuestPc(state->rip);
    state->faultAddress = address;
    state->faultBits = 128;
    state->faultWrite = true;
    uint8_t before[16]{};
    const bool beforeValid = state->observer &&
        state->context->Memory().TryRead(address, before, sizeof(before));
    if (!state->context->Memory().TryWrite(address, state->vectorScratch, 16)) {
        state->memoryFault = true;
        return false;
    }
    if (state->observer) {
        NotifyMemory(state, address, 128, true, before, state->vectorScratch, 16, beforeValid);
    }
    return true;
}

bool StoreGuestVector256(ExecutionState* state, uint64_t address) {
    ::Layra::Core::Diagnostics::Mb3Canary::SetCurrentGuestPc(state->rip);
    state->faultAddress = address;
    state->faultBits = 256;
    state->faultWrite = true;
    uint8_t before[32]{};
    const bool beforeValid = state->observer &&
        state->context->Memory().TryRead(address, before, sizeof(before));
    if (!state->context->Memory().TryWrite(address, state->vectorScratch, 32)) {
        state->memoryFault = true;
        return false;
    }
    if (state->observer) {
        NotifyMemory(state, address, 256, true, before, state->vectorScratch, 32, beforeValid);
    }
    return true;
}

int64_t SignExtend(uint64_t value, unsigned bits) {
    const uint64_t sign = 1ULL << (bits - 1);
    return static_cast<int64_t>((value ^ sign) - sign);
}

uint64_t WidthMask(unsigned bits) {
    return bits >= 64 ? UINT64_MAX : ((1ULL << bits) - 1);
}

/// Shared native helper flag update for atomics and string compares. The
/// generated code keeps its own flags mask, but the semantics are identical.
void StoreArithmeticFlags(ExecutionState* state, uint64_t left, uint64_t right,
                          uint64_t result, unsigned bits, bool subtract,
                          bool preserveCarry) {
    const uint64_t mask = WidthMask(bits);
    result &= mask;
    left &= mask;
    right &= mask;
    const uint64_t signBit = 1ULL << (bits - 1);
    uint64_t flags = state->flags & ~kArithmeticFlags;
    if (preserveCarry) flags |= state->flags & kFlagCF;
    else if (subtract ? left < right : result < left) flags |= kFlagCF;
    if (((left ^ right ^ result) >> 4) & 1) flags |= kFlagAF;
    if ((std::popcount(static_cast<uint8_t>(result)) & 1) == 0) flags |= kFlagPF;
    if (result == 0) flags |= kFlagZF;
    if (result & signBit) flags |= kFlagSF;
    const bool overflow = subtract
        ? ((left ^ right) & (left ^ result) & signBit) != 0
        : (~(left ^ right) & (left ^ result) & signBit) != 0;
    if (overflow) flags |= kFlagOF;
    state->flags = flags;
}

void StoreLogicalFlags(ExecutionState* state, uint64_t result, unsigned bits) {
    const uint64_t mask = WidthMask(bits);
    result &= mask;
    state->flags &= ~(kFlagCF | kFlagPF | kFlagZF | kFlagSF | kFlagOF);
    if ((std::popcount(static_cast<uint8_t>(result)) & 1) == 0) state->flags |= kFlagPF;
    if (result == 0) state->flags |= kFlagZF;
    if (result & (1ULL << (bits - 1))) state->flags |= kFlagSF;
}

bool HostHasFeature(unsigned leaf, unsigned subleaf, unsigned reg, unsigned bit) {
#if defined(_MSC_VER)
    int values[4]{};
    __cpuidex(values, static_cast<int>(leaf), static_cast<int>(subleaf));
    return (static_cast<unsigned>(values[reg]) & (1u << bit)) != 0;
#elif defined(__GNUC__)
    unsigned values[4]{};
    if (!__get_cpuid_count(leaf, subleaf, &values[0], &values[1], &values[2], &values[3]))
        return false;
    return (values[reg] & (1u << bit)) != 0;
#else
    (void)leaf; (void)subleaf; (void)reg; (void)bit;
    return false;
#endif
}

bool HostHasPopcnt() { return HostHasFeature(1, 0, 2, 23); }
bool HostHasLzcnt() { return HostHasFeature(0x80000001u, 0, 2, 5); }
bool HostHasBmi1() { return HostHasFeature(7, 0, 1, 3); }
bool HostHasSsse3() { return HostHasFeature(1, 0, 2, 9); }
bool HostHasSse41() { return HostHasFeature(1, 0, 2, 19); }
bool HostHasAvx() {
    return CpuInfo::host().has_feature(CpuFeatures::X86::kAVX);
}
bool HostHasAvx2() {
    return CpuInfo::host().has_feature(CpuFeatures::X86::kAVX2);
}
bool HostHasFma() { return HostHasFeature(1, 0, 2, 12); }

// Expands one FMA3 base mnemonic into its SS/SD/PS/PD forms. The destination
// is also the third source for the 132/213/231 encodings.
#define LAYRA_EMIT_FMA(OP) \
    do { \
        if (ins.vectorScalar) { \
            if (ins.vectorDouble) a.OP##sd(v2, v0, v1); \
            else a.OP##ss(v2, v0, v1); \
        } else if (ins.vectorDouble) a.OP##pd(v2, v0, v1); \
        else a.OP##ps(v2, v0, v1); \
    } while (0)

/// 128-bit unsigned division. MSVC exposes the architectural 128/64 divide
/// intrinsic; the quotient is only evaluated after the caller proves it fits
/// in 64 bits, so the host instruction cannot raise #DE.
bool DivideUnsigned128(uint64_t high, uint64_t low, uint64_t divisor,
                       uint64_t& quotient, uint64_t& remainder) {
    if (divisor == 0 || high >= divisor) return false;
#if defined(_MSC_VER)
    quotient = _udiv128(high, low, divisor, &remainder);
    return true;
#elif defined(__SIZEOF_INT128__)
    const unsigned __int128 dividend = (static_cast<unsigned __int128>(high) << 64) | low;
    const unsigned __int128 q = dividend / divisor;
    if (q > UINT64_MAX) return false;
    quotient = static_cast<uint64_t>(q);
    remainder = static_cast<uint64_t>(dividend % divisor);
    return true;
#else
    (void)high; (void)low; (void)divisor; (void)quotient; (void)remainder;
    return false;
#endif
}

void Negate128(uint64_t& high, uint64_t& low) {
    low = ~low + 1;
    high = ~high + (low == 0 ? 1 : 0);
}

/// Complete 8/16/32/64-bit DIV/IDIV helper. A zero divisor or a quotient
/// outside the destination width raises the guest divide error, which the
/// backend reports as a CPU trap instead of faulting the host.
bool ExecuteDivide(ExecutionState* state, const DecodedInstruction* ins) {
    const auto& op = ins->operands[0];
    const unsigned bits = op.width;
    uint64_t divisor = 0;
    if (op.kind == OperandKind::Register) {
        divisor = state->gpr[op.reg];
    } else {
        const uint64_t address = CalculateEffectiveAddress(state, ins, op, true);
        if (!LoadGuestValue(state, address, bits)) return false;
        divisor = state->scratch;
    }
    const uint64_t mask = WidthMask(bits);
    divisor &= mask;
    uint64_t quotient = 0;
    uint64_t remainder = 0;

    if (bits == 64) {
        const uint64_t high = state->gpr[2];
        const uint64_t low = state->gpr[0];
        if (divisor == 0) {
            state->divideError = true;
            return false;
        }
        if (ins->opcode == GuestOpcode::Div) {
            if (!DivideUnsigned128(high, low, divisor, quotient, remainder)) {
                state->divideError = true;
                return false;
            }
        } else {
            const bool dividendNegative = (high >> 63) != 0;
            const bool divisorNegative = (divisor >> 63) != 0;
            uint64_t absHigh = high, absLow = low;
            if (dividendNegative) Negate128(absHigh, absLow);
            const uint64_t absDivisor = divisorNegative ? (0ULL - divisor) : divisor;
            uint64_t absQuotient = 0, absRemainder = 0;
            if (!DivideUnsigned128(absHigh, absLow, absDivisor, absQuotient, absRemainder)) {
                state->divideError = true;
                return false;
            }
            const bool quotientNegative = dividendNegative != divisorNegative;
            const uint64_t limit = quotientNegative ? (1ULL << 63) : (UINT64_MAX >> 1);
            if (absQuotient > limit) {
                state->divideError = true;
                return false;
            }
            quotient = quotientNegative ? (0ULL - absQuotient) : absQuotient;
            remainder = dividendNegative ? (0ULL - absRemainder) : absRemainder;
        }
    } else {
        const unsigned dividendBits = bits * 2;
        // The 8-bit form divides AX, not DX:AX; wider forms use DX:AX,
        // EDX:EAX, or RDX:RAX with the destination width doubled.
        const uint64_t dividend = bits == 8
            ? (state->gpr[0] & 0xFFFFULL)
            : (((state->gpr[2] & mask) << bits) | (state->gpr[0] & mask));
        if (divisor == 0) {
            state->divideError = true;
            return false;
        }
        if (ins->opcode == GuestOpcode::Div) {
            quotient = dividend / divisor;
            remainder = dividend % divisor;
            if (quotient > mask) {
                state->divideError = true;
                return false;
            }
        } else {
            const int64_t signedDividend = SignExtend(dividend, dividendBits);
            const int64_t signedDivisor = SignExtend(divisor, bits);
            if (signedDivisor == 0) {
                state->divideError = true;
                return false;
            }
            const int64_t signedQuotient = signedDividend / signedDivisor;
            const int64_t signedRemainder = signedDividend % signedDivisor;
            const int64_t minQuotient = -static_cast<int64_t>(1ULL << (bits - 1));
            const int64_t maxQuotient = static_cast<int64_t>((1ULL << (bits - 1)) - 1);
            if (signedQuotient < minQuotient || signedQuotient > maxQuotient) {
                state->divideError = true;
                return false;
            }
            quotient = static_cast<uint64_t>(signedQuotient) & mask;
            remainder = static_cast<uint64_t>(signedRemainder) & mask;
        }
    }

    if (bits == 8) {
        state->gpr[0] = (state->gpr[0] & ~0xFFFFULL) | ((remainder & 0xFF) << 8) | (quotient & 0xFF);
    } else if (bits == 32) {
        // 32-bit destination writes zero-extend into the 64-bit GPRs.
        state->gpr[0] = quotient;
        state->gpr[2] = remainder;
    } else {
        state->gpr[0] = (state->gpr[0] & ~mask) | (quotient & mask);
        state->gpr[2] = (state->gpr[2] & ~mask) | (remainder & mask);
    }
    state->rip = ins->nextAddress;
    return true;
}

/// BMI2 unsigned multiply. RDX is the implicit multiplicand, and the two
/// explicit destinations receive the low and high halves. No flags change.
bool ExecuteMulx(ExecutionState* state, const DecodedInstruction* ins) {
    const auto& lowDestination = ins->operands[0];
    const auto& highDestination = ins->operands[1];
    const auto& source = ins->operands[2];
    const unsigned bits = lowDestination.width;
    const uint64_t mask = WidthMask(bits);
    uint64_t value = 0;
    if (source.kind == OperandKind::Memory) {
        const uint64_t address = CalculateEffectiveAddress(state, ins, source, true);
        if (!LoadGuestValue(state, address, bits)) return false;
        value = state->scratch & mask;
    } else {
        value = state->gpr[source.reg] & mask;
    }
    const uint64_t multiplicand = state->gpr[2] & mask;
    uint64_t low = 0, high = 0;
    if (bits == 64) {
#if defined(_MSC_VER)
        low = _umul128(multiplicand, value, &high);
#elif defined(__SIZEOF_INT128__)
        const unsigned __int128 product =
            static_cast<unsigned __int128>(multiplicand) * value;
        low = static_cast<uint64_t>(product);
        high = static_cast<uint64_t>(product >> 64);
#else
        return false;
#endif
    } else {
        const uint64_t product = multiplicand * value;
        low = product & 0xFFFFFFFFULL;
        high = (product >> 32) & 0xFFFFFFFFULL;
    }
    state->gpr[lowDestination.reg] = low;
    state->gpr[highDestination.reg] = high;
    state->rip = ins->nextAddress;
    return true;
}

/// BMI2 variable shifts. These are register-only forms and, unlike the legacy
/// SHL/SHR/SAR family, they leave every arithmetic flag unchanged.
bool ExecuteShiftx(ExecutionState* state, const DecodedInstruction* ins) {
    const auto& dst = ins->operands[0];
    const auto& src = ins->operands[1];
    const auto& countOperand = ins->operands[2];
    const unsigned bits = dst.width;
    const uint64_t mask = WidthMask(bits);
    const uint64_t count = state->gpr[countOperand.reg] & (bits - 1);
    uint64_t value = 0;
    if (src.kind == OperandKind::Memory) {
        const uint64_t address = CalculateEffectiveAddress(state, ins, src, true);
        if (!LoadGuestValue(state, address, bits)) return false;
        value = state->scratch & mask;
    } else {
        value = state->gpr[src.reg] & mask;
    }
    uint64_t result = 0;
    if (ins->shiftKind == 0) result = value << count;
    else if (ins->shiftKind == 1) result = value >> count;
    else result = static_cast<uint64_t>(
        static_cast<int64_t>(SignExtend(value, bits)) >> count);
    if (bits == 32) state->gpr[dst.reg] = result & 0xFFFFFFFFULL;
    else state->gpr[dst.reg] = (state->gpr[dst.reg] & ~mask) | (result & mask);
    state->rip = ins->nextAddress;
    return true;
}

/// BMI1 BEXTR. The control operand supplies START in bits 7:0 and LEN in bits
/// 15:8. CF is set when the requested field does not fit, and only CF/ZF are
/// defined; the other arithmetic flags keep their previous values.
bool ExecuteBextr(ExecutionState* state, const DecodedInstruction* ins) {
    const auto& dst = ins->operands[0];
    const auto& src = ins->operands[1];
    const uint64_t control = state->gpr[ins->operands[2].reg];
    const unsigned bits = dst.width;
    const uint64_t mask = WidthMask(bits);
    uint64_t value = 0;
    if (src.kind == OperandKind::Memory) {
        const uint64_t address = CalculateEffectiveAddress(state, ins, src, true);
        if (!LoadGuestValue(state, address, bits)) return false;
        value = state->scratch & mask;
    } else {
        value = state->gpr[src.reg] & mask;
    }
    const unsigned start = static_cast<unsigned>(control & 0xFF);
    const unsigned length = static_cast<unsigned>((control >> 8) & 0xFF);
    uint64_t result = 0;
    bool carry = true;
    if (length != 0 && start < bits) {
        const unsigned available = bits - start;
        const unsigned take = length < available ? length : available;
        result = (value >> start) &
            (take == 64 ? UINT64_MAX : ((uint64_t(1) << take) - 1));
        // Hardware clears CF whenever START is in range and LEN is nonzero,
        // even when the requested field is truncated at the operand size.
        carry = false;
    }
    state->flags &= ~(kFlagCF | kFlagZF);
    if (carry) state->flags |= kFlagCF;
    if (result == 0) state->flags |= kFlagZF;
    state->gpr[dst.reg] = bits == 32 ? (result & 0xFFFFFFFFULL) : (result & mask);
    state->rip = ins->nextAddress;
    return true;
}

/// BMI2 BZHI. The low byte of the VEX.vvvv index operand supplies the number
/// of low source bits to keep. CF is set when the index is at least the
/// operand size (the source is copied unchanged); ZF and SF describe the
/// result, and OF is cleared. AF/PF are undefined and preserved.
bool ExecuteBzhi(ExecutionState* state, const DecodedInstruction* ins) {
    const auto& dst = ins->operands[0];
    const auto& src = ins->operands[1];
    const unsigned bits = dst.width;
    const uint64_t mask = WidthMask(bits);
    uint64_t value = 0;
    if (src.kind == OperandKind::Memory) {
        const uint64_t address = CalculateEffectiveAddress(state, ins, src, true);
        if (!LoadGuestValue(state, address, bits)) return false;
        value = state->scratch & mask;
    } else {
        value = state->gpr[src.reg] & mask;
    }
    const unsigned index = static_cast<unsigned>(
        state->gpr[ins->operands[2].reg] & 0xFF);
    uint64_t result = value;
    bool carry = true;
    if (index < bits) {
        result = value & (index == 0 ? uint64_t{0} : ((uint64_t{1} << index) - 1));
        carry = false;
    }
    state->flags &= ~(kFlagCF | kFlagZF | kFlagSF | kFlagOF);
    if (carry) state->flags |= kFlagCF;
    if (result == 0) state->flags |= kFlagZF;
    if (result & (1ULL << (bits - 1))) state->flags |= kFlagSF;
    state->gpr[dst.reg] = bits == 32 ? (result & 0xFFFFFFFFULL) : result;
    state->rip = ins->nextAddress;
    return true;
}

/// BMI1 BLSI/BLSMSK/BLSR. CF reports whether the source was zero; ZF and SF
/// describe the result, and OF is cleared. AF/PF are undefined and preserved.
bool ExecuteBls(ExecutionState* state, const DecodedInstruction* ins) {
    const auto& dst = ins->operands[0];
    const auto& src = ins->operands[1];
    const unsigned bits = dst.width;
    const uint64_t mask = WidthMask(bits);
    uint64_t value = 0;
    if (src.kind == OperandKind::Memory) {
        const uint64_t address = CalculateEffectiveAddress(state, ins, src, true);
        if (!LoadGuestValue(state, address, bits)) return false;
        value = state->scratch & mask;
    } else {
        value = state->gpr[src.reg] & mask;
    }
    uint64_t result = 0;
    switch (ins->blsOperation) {
    case BlsOp::Isolate: result = value & (0 - value); break;
    case BlsOp::Mask: result = value ^ (value - 1); break;
    case BlsOp::Reset: result = value & (value - 1); break;
    }
    result &= mask;
    state->flags &= ~(kFlagCF | kFlagZF | kFlagSF | kFlagOF);
    if (value == 0) state->flags |= kFlagCF;
    if (result == 0) state->flags |= kFlagZF;
    if (result & (1ULL << (bits - 1))) state->flags |= kFlagSF;
    state->gpr[dst.reg] = bits == 32 ? (result & 0xFFFFFFFFULL) : result;
    state->rip = ins->nextAddress;
    return true;
}

/// ROL/ROR/RCL/RCR with an immediate or CL count. Rotates only define CF and
/// OF; the other arithmetic flags stay untouched, matching x86.
bool ExecuteRotate(ExecutionState* state, const DecodedInstruction* ins) {
    const auto& dst = ins->operands[0];
    const auto& countOperand = ins->operands[1];
    const unsigned bits = dst.width;
    const uint64_t mask = WidthMask(bits);
    uint64_t count = countOperand.kind == OperandKind::Immediate
        ? countOperand.immediate : state->gpr[countOperand.reg];
    count &= (bits - 1);
    uint64_t address = 0;
    uint64_t value = 0;
    if (dst.kind == OperandKind::Register) {
        value = state->gpr[dst.reg] & mask;
    } else {
        address = CalculateEffectiveAddress(state, ins, dst, true);
        if (!LoadGuestValue(state, address, bits)) return false;
        value = state->scratch & mask;
    }
    uint64_t result = value;
    bool carry = (state->flags & kFlagCF) != 0;
    if (count != 0) {
        const unsigned amount = static_cast<unsigned>(count);
        if (ins->rotateKind == 0) {
            result = ((value << amount) | (value >> (bits - amount))) & mask;
            carry = (result & 1) != 0;
        } else if (ins->rotateKind == 1) {
            result = ((value >> amount) | (value << (bits - amount))) & mask;
            carry = ((result >> (bits - 1)) & 1) != 0;
        } else if (ins->rotateKind == 2) {
            for (unsigned step = 0; step < amount; ++step) {
                const bool next = ((value >> (bits - 1)) & 1) != 0;
                value = ((value << 1) | (carry ? 1 : 0)) & mask;
                carry = next;
            }
            result = value;
        } else {
            for (unsigned step = 0; step < amount; ++step) {
                const bool next = (value & 1) != 0;
                value = (value >> 1) | (carry ? (1ULL << (bits - 1)) : 0);
                carry = next;
            }
            result = value;
        }
    }
    if (dst.kind == OperandKind::Register) {
        if (bits == 32) state->gpr[dst.reg] = result & 0xFFFFFFFFULL;
        else state->gpr[dst.reg] = (state->gpr[dst.reg] & ~mask) | (result & mask);
    } else if (!StoreGuestValue(state, address, bits, result & mask)) {
        return false;
    }
    state->flags = (state->flags & ~kFlagCF) | (carry ? kFlagCF : 0);
    if (count != 0) {
        const bool msb = ((result >> (bits - 1)) & 1) != 0;
        bool overflow = false;
        if (ins->rotateKind == 0) overflow = msb != carry;
        else if (ins->rotateKind == 1) overflow = msb != (((result >> (bits - 2)) & 1) != 0);
        if (overflow) state->flags |= kFlagOF;
        else state->flags &= ~kFlagOF;
    }
    state->rip = ins->nextAddress;
    return true;
}

/// BMI2 RORX: rotate the register/memory source right by imm8. RORX never
/// changes flags and writes a 32-bit result zero-extended into the 64-bit
/// destination register.
bool ExecuteRorx(ExecutionState* state, const DecodedInstruction* ins) {
    const auto& dst = ins->operands[0];
    const auto& src = ins->operands[1];
    const unsigned bits = dst.width;
    const uint64_t mask = WidthMask(bits);
    uint64_t value = 0;
    if (src.kind == OperandKind::Memory) {
        const uint64_t address = CalculateEffectiveAddress(state, ins, src, true);
        if (!LoadGuestValue(state, address, bits)) return false;
        value = state->scratch & mask;
    } else {
        value = state->gpr[src.reg] & mask;
    }
    const unsigned count = static_cast<unsigned>(ins->operands[2].immediate & 0xFFu) &
        (bits - 1);
    const uint64_t result = count == 0 ? value
        : (((value >> count) | (value << (bits - count))) & mask);
    state->gpr[dst.reg] = bits == 32 ? (result & 0xFFFFFFFFULL) : result;
    state->rip = ins->nextAddress;
    return true;
}

bool ExecuteMovbe(ExecutionState* state, const DecodedInstruction* ins) {
    const auto& dst = ins->operands[0];
    const auto& src = ins->operands[1];
    const unsigned bits = dst.width;
    const uint64_t mask = WidthMask(bits);
    const auto byteSwap = [&](uint64_t value) {
        uint64_t swapped = 0;
        for (unsigned byte = 0; byte < bits / 8; ++byte) {
            swapped = (swapped << 8) | ((value >> (byte * 8)) & 0xFF);
        }
        return swapped & mask;
    };
    if (dst.kind == OperandKind::Register && src.kind == OperandKind::Memory) {
        const uint64_t address = CalculateEffectiveAddress(state, ins, src, true);
        if (!LoadGuestValue(state, address, bits)) return false;
        const uint64_t result = byteSwap(state->scratch);
        if (bits == 32) state->gpr[dst.reg] = result;
        else state->gpr[dst.reg] = (state->gpr[dst.reg] & ~mask) | result;
    } else if (dst.kind == OperandKind::Memory && src.kind == OperandKind::Register) {
        const uint64_t result = byteSwap(state->gpr[src.reg] & mask);
        const uint64_t address = CalculateEffectiveAddress(state, ins, dst, true);
        if (!StoreGuestValue(state, address, bits, result)) return false;
    } else {
        return false;
    }
    state->rip = ins->nextAddress;
    return true;
}

/// BSWAP reverses the bytes of a 32/64-bit GPR. A 32-bit write zero-extends
/// into the 64-bit register. Flags are unaffected.
bool ExecuteBswap(ExecutionState* state, const DecodedInstruction* ins) {
    const auto& dst = ins->operands[0];
    const unsigned bits = dst.width;
    const uint64_t mask = WidthMask(bits);
    const uint64_t value = state->gpr[dst.reg] & mask;
    uint64_t result = 0;
    for (unsigned byte = 0; byte < bits / 8; ++byte) {
        result = (result << 8) | ((value >> (byte * 8)) & 0xFFu);
    }
    state->gpr[dst.reg] = result & mask;
    state->rip = ins->nextAddress;
    return true;
}

bool ExecuteBitScan(ExecutionState* state, const DecodedInstruction* ins) {
    const auto& dst = ins->operands[0];
    const auto& src = ins->operands[1];
    uint64_t value = 0;
    if (src.kind == OperandKind::Memory) {
        const uint64_t address = CalculateEffectiveAddress(state, ins, src, true);
        if (!LoadGuestValue(state, address, src.width)) return false;
        value = state->scratch;
    } else {
        value = state->gpr[src.reg];
    }
    const uint64_t mask = WidthMask(dst.width);
    value &= mask;
    if (value == 0) {
        state->flags = (state->flags & ~kFlagZF) | kFlagZF;
    } else {
        const unsigned index = ins->bitScanReverse
            ? static_cast<unsigned>(63 - std::countl_zero(value))
            : static_cast<unsigned>(std::countr_zero(value));
        state->gpr[dst.reg] = (state->gpr[dst.reg] & ~mask) | index;
        state->flags &= ~kFlagZF;
    }
    state->rip = ins->nextAddress;
    return true;
}

bool ExecuteBitTest(ExecutionState* state, const DecodedInstruction* ins) {
    const auto& dst = ins->operands[0];
    const auto& offsetOperand = ins->operands[1];
    int64_t offset = 0;
    if (offsetOperand.kind == OperandKind::Immediate) {
        offset = static_cast<int64_t>(offsetOperand.immediate);
    } else {
        offset = SignExtend(state->gpr[offsetOperand.reg], offsetOperand.width);
    }
    const unsigned bits = dst.width;
    const uint64_t mask = WidthMask(bits);
    uint64_t address = 0;
    unsigned bit = 0;
    if (dst.kind == OperandKind::Register) {
        bit = static_cast<unsigned>(static_cast<uint64_t>(offset) & (bits - 1));
    } else {
        int64_t unit = offset / static_cast<int64_t>(bits);
        int64_t bitIndex = offset % static_cast<int64_t>(bits);
        if (bitIndex < 0) { bitIndex += bits; --unit; }
        bit = static_cast<unsigned>(bitIndex);
        const uint64_t bytesPerElement = bits / 8;
        const bool negative = unit < 0;
        const uint64_t magnitude = negative ? 0ULL - static_cast<uint64_t>(unit)
                                            : static_cast<uint64_t>(unit);
        if (magnitude > UINT64_MAX / bytesPerElement) {
            state->memoryFault = true;
            return false;
        }
        const uint64_t delta = magnitude * bytesPerElement;
        address = CalculateEffectiveAddress(state, ins, dst, true);
        if (negative) {
            if (address < delta) { state->memoryFault = true; return false; }
            address -= delta;
        } else {
            if (address > UINT64_MAX - delta) { state->memoryFault = true; return false; }
            address += delta;
        }
    }
    uint64_t value = 0;
    if (dst.kind == OperandKind::Register) value = state->gpr[dst.reg] & mask;
    else if (!LoadGuestValue(state, address, bits)) return false;
    else value = state->scratch;
    const bool carry = ((value >> bit) & 1) != 0;
    state->flags = (state->flags & ~kFlagCF) | (carry ? kFlagCF : 0);
    if (ins->bitOperation != BitOp::Test) {
        uint64_t updated = value;
        if (ins->bitOperation == BitOp::Set) updated |= (1ULL << bit);
        else if (ins->bitOperation == BitOp::Reset) updated &= ~(1ULL << bit);
        else updated ^= (1ULL << bit);
        if (dst.kind == OperandKind::Register)
            state->gpr[dst.reg] = (state->gpr[dst.reg] & ~mask) | (updated & mask);
        else if (!StoreGuestValue(state, address, bits, updated)) return false;
    }
    state->rip = ins->nextAddress;
    return true;
}

/// Repeated MOVS/STOS implementation. Every element goes through the checked
/// guest-memory helpers, cancellation is observed between elements, and the
/// architectural RSI/RDI/RCX updates are committed after each completed
/// element so a fault reports the exact partial progress.
bool ExecuteString(ExecutionState* state, const DecodedInstruction* ins) {
    const unsigned bits = ins->stringElementBits;
    const uint64_t mask = WidthMask(bits);
    const uint64_t step = bits / 8;
    uint64_t count = ins->rep != RepPrefix::None ? state->gpr[1] : 1;
    const bool directionDown = (state->flags & (1ULL << 10)) != 0;
    while (count != 0) {
        if (state->context->IsCancellationRequested() ||
            (state->cancellationToken &&
             state->cancellationToken->load(std::memory_order_acquire))) {
            state->cancellationRequested = true;
            return false;
        }
        const uint64_t source = state->gpr[6];
        const uint64_t destination = state->gpr[7];
        uint64_t value = state->gpr[0] & mask;
        if (!ins->stringStore) {
            if (!LoadGuestValue(state, source, bits)) return false;
            value = state->scratch;
        }
        if (!StoreGuestValue(state, destination, bits, value)) return false;
        if (directionDown) {
            if ((!ins->stringStore && source < step) || destination < step) {
                state->memoryFault = true;
                return false;
            }
            if (!ins->stringStore) state->gpr[6] = source - step;
            state->gpr[7] = destination - step;
        } else {
            if ((!ins->stringStore && source > UINT64_MAX - step) ||
                destination > UINT64_MAX - step) {
                state->memoryFault = true;
                return false;
            }
            if (!ins->stringStore) state->gpr[6] = source + step;
            state->gpr[7] = destination + step;
        }
        if (ins->rep != RepPrefix::None) state->gpr[1] = --count;
        else count = 0;
    }
    state->rip = ins->nextAddress;
    return true;
}

/// String comparison/scan implementation. CMPS compares [RSI] with [RDI];
/// SCAS compares RAX with [RDI]. The architectural RCX/RSI/RDI updates are
/// committed after each completed element so a fault reports partial progress.
bool ExecuteStringCompare(ExecutionState* state, const DecodedInstruction* ins) {
    const unsigned bits = ins->stringElementBits;
    const uint64_t mask = WidthMask(bits);
    const uint64_t step = bits / 8;
    uint64_t count = ins->rep != RepPrefix::None ? state->gpr[1] : 1;
    const bool directionDown = (state->flags & (1ULL << 10)) != 0;
    while (count != 0) {
        if (state->context->IsCancellationRequested() ||
            (state->cancellationToken && state->cancellationToken->load(std::memory_order_acquire))) {
            state->cancellationRequested = true;
            return false;
        }
        const uint64_t destination = state->gpr[7];
        uint64_t left = 0;
        if (ins->stringAccumulatorSource) {
            left = state->gpr[0] & mask;
        } else if (!LoadGuestValue(state, state->gpr[6], bits)) {
            return false;
        } else {
            left = state->scratch;
        }
        if (!LoadGuestValue(state, destination, bits)) return false;
        const uint64_t right = state->scratch;
        StoreArithmeticFlags(state, left, right, (left - right) & mask, bits, true, false);

        if (directionDown) {
            if ((!ins->stringAccumulatorSource && state->gpr[6] < step) || destination < step) {
                state->memoryFault = true;
                return false;
            }
            if (!ins->stringAccumulatorSource) state->gpr[6] -= step;
            state->gpr[7] -= step;
        } else {
            if ((!ins->stringAccumulatorSource && state->gpr[6] > UINT64_MAX - step) ||
                destination > UINT64_MAX - step) {
                state->memoryFault = true;
                return false;
            }
            if (!ins->stringAccumulatorSource) state->gpr[6] += step;
            state->gpr[7] += step;
        }
        if (ins->rep != RepPrefix::None) {
            state->gpr[1] = --count;
            const bool equal = (state->flags & kFlagZF) != 0;
            if (ins->rep == RepPrefix::Repe && !equal) break;
            if (ins->rep == RepPrefix::Repne && equal) break;
        } else {
            count = 0;
        }
    }
    state->rip = ins->nextAddress;
    return true;
}

bool ExecuteStringLoad(ExecutionState* state, const DecodedInstruction* ins) {
    const unsigned bits = ins->stringElementBits;
    const uint64_t mask = WidthMask(bits);
    const uint64_t step = bits / 8;
    uint64_t count = ins->rep != RepPrefix::None ? state->gpr[1] : 1;
    const bool directionDown = (state->flags & (1ULL << 10)) != 0;
    while (count != 0) {
        if (state->context->IsCancellationRequested() ||
            (state->cancellationToken && state->cancellationToken->load(std::memory_order_acquire))) {
            state->cancellationRequested = true;
            return false;
        }
        const uint64_t source = state->gpr[6];
        if (!LoadGuestValue(state, source, bits)) return false;
        const uint64_t value = state->scratch & mask;
        if (bits == 64) state->gpr[0] = value;
        else if (bits == 32) state->gpr[0] = value; // 32-bit writes clear the upper half
        else state->gpr[0] = (state->gpr[0] & ~mask) | value;
        if (directionDown) {
            if (source < step) { state->memoryFault = true; return false; }
            state->gpr[6] = source - step;
        } else {
            if (source > UINT64_MAX - step) { state->memoryFault = true; return false; }
            state->gpr[6] = source + step;
        }
        if (ins->rep != RepPrefix::None) state->gpr[1] = --count;
        else count = 0;
    }
    state->rip = ins->nextAddress;
    return true;
}

enum class AtomicOperation : uint8_t { Add, Sub, And, Or, Xor, Negate, Exchange, CompareExchange };

std::array<std::mutex, 256> g_atomicFallbackLocks;

std::mutex& AtomicLock(uint64_t address) {
    return g_atomicFallbackLocks[(address >> 3) & 0xFF];
}

template <typename T>
T ApplyAtomic(T oldValue, T operand, AtomicOperation operation) {
    switch (operation) {
    case AtomicOperation::Add: return static_cast<T>(oldValue + operand);
    case AtomicOperation::Sub: return static_cast<T>(oldValue - operand);
    case AtomicOperation::And: return static_cast<T>(oldValue & operand);
    case AtomicOperation::Or: return static_cast<T>(oldValue | operand);
    case AtomicOperation::Xor: return static_cast<T>(oldValue ^ operand);
    case AtomicOperation::Negate: return static_cast<T>(0 - oldValue);
    case AtomicOperation::Exchange: return operand;
    case AtomicOperation::CompareExchange: return operand;
    }
    return oldValue;
}

template <typename T>
bool HostAtomicRmw(uint8_t* pointer, T operand, AtomicOperation operation, T& oldValue) {
    std::atomic_ref<T> ref(*reinterpret_cast<T*>(pointer));
    if (operation == AtomicOperation::Exchange) {
        oldValue = ref.exchange(operand, std::memory_order_seq_cst);
        return true;
    }
    if (operation == AtomicOperation::CompareExchange) {
        T expected = oldValue;
        const bool exchanged = ref.compare_exchange_strong(expected, operand,
            std::memory_order_seq_cst, std::memory_order_seq_cst);
        oldValue = expected;
        return exchanged;
    }
    T expected = ref.load(std::memory_order_seq_cst);
    for (;;) {
        const T desired = ApplyAtomic(expected, operand, operation);
        if (ref.compare_exchange_weak(expected, desired,
                std::memory_order_seq_cst, std::memory_order_seq_cst)) {
            oldValue = expected;
            return true;
        }
    }
}

bool AtomicRmw(ExecutionState* state, uint64_t address, unsigned bits, uint64_t operand,
               AtomicOperation operation, uint64_t& oldValue) {
    const size_t bytes = bits / 8;
    uint8_t* host = nullptr;
    const bool aligned = bytes != 0 && (address % bytes) == 0;
    if (!::Layra::Core::Diagnostics::Mb3Canary::Enabled() && aligned &&
        state->context->Memory().TryGetHostPointer(address, bytes, true, host)) {
        switch (bits) {
        case 8: { uint8_t old = 0; if (!HostAtomicRmw(host, static_cast<uint8_t>(operand), operation, old)) return false; oldValue = old; return true; }
        case 16: { uint16_t old = 0; if (!HostAtomicRmw(host, static_cast<uint16_t>(operand), operation, old)) return false; oldValue = old; return true; }
        case 32: { uint32_t old = 0; if (!HostAtomicRmw(host, static_cast<uint32_t>(operand), operation, old)) return false; oldValue = old; return true; }
        case 64: { uint64_t old = 0; if (!HostAtomicRmw(host, operand, operation, old)) return false; oldValue = old; return true; }
        default: break;
        }
    }

    std::lock_guard<std::mutex> lock(AtomicLock(address));
    if (!LoadGuestValue(state, address, bits)) return false;
    const uint64_t old = state->scratch;
    const uint64_t mask = WidthMask(bits);
    uint64_t desired = 0;
    bool success = true;
    switch (operation) {
    case AtomicOperation::Add: desired = old + operand; break;
    case AtomicOperation::Sub: desired = old - operand; break;
    case AtomicOperation::And: desired = old & operand; break;
    case AtomicOperation::Or: desired = old | operand; break;
    case AtomicOperation::Xor: desired = old ^ operand; break;
    case AtomicOperation::Negate: desired = 0 - old; break;
    case AtomicOperation::Exchange: desired = operand; break;
    case AtomicOperation::CompareExchange: success = (old == (operand & mask)); desired = success ? (operand & mask) : old; break;
    }
    if (operation != AtomicOperation::CompareExchange || success) {
        if (!StoreGuestValue(state, address, bits, desired & mask)) return false;
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    oldValue = old;
    return success;
}

bool ExecuteAtomic(ExecutionState* state, const DecodedInstruction* ins) {
    const GuestOperand& dst = ins->operands[0];
    if (dst.kind != OperandKind::Memory) return false;
    const uint64_t address = CalculateEffectiveAddress(state, ins, dst, true);
    const unsigned bits = dst.width;
    const uint64_t mask = WidthMask(bits);
    uint64_t operand = 0;
    if (ins->operandCount == 2) {
        const GuestOperand& src = ins->operands[1];
        if (src.kind == OperandKind::Register) operand = state->gpr[src.reg] & mask;
        else if (src.kind == OperandKind::Immediate) operand = src.immediate & mask;
        else if (src.kind == OperandKind::Memory) {
            const uint64_t sourceAddress = CalculateEffectiveAddress(state, ins, src, true);
            if (!LoadGuestValue(state, sourceAddress, bits)) return false;
            operand = state->scratch & mask;
        } else return false;
    } else if (ins->opcode == GuestOpcode::Inc) {
        operand = 1;
    } else if (ins->opcode == GuestOpcode::Dec) {
        operand = 1;
    }

    AtomicOperation operation = AtomicOperation::Add;
    if (ins->opcode == GuestOpcode::Add || ins->opcode == GuestOpcode::Inc) operation = AtomicOperation::Add;
    else if (ins->opcode == GuestOpcode::Sub || ins->opcode == GuestOpcode::Dec)
        operation = AtomicOperation::Sub;
    else if (ins->opcode == GuestOpcode::Neg) operation = AtomicOperation::Negate;
    else if (ins->opcode == GuestOpcode::And) operation = AtomicOperation::And;
    else if (ins->opcode == GuestOpcode::Or) operation = AtomicOperation::Or;
    else if (ins->opcode == GuestOpcode::Xor) operation = AtomicOperation::Xor;
    else if (ins->opcode == GuestOpcode::Not) operation = AtomicOperation::Xor;
    else return false;

    uint64_t old = 0;
    if (ins->opcode == GuestOpcode::Not) {
        // NOT does not affect flags, so use a plain atomic exchange after
        // reading the old value.
        if (!AtomicRmw(state, address, bits, ~operand, AtomicOperation::Xor, old)) return false;
    } else if (ins->opcode == GuestOpcode::Neg) {
        if (!AtomicRmw(state, address, bits, 0, AtomicOperation::Negate, old)) return false;
    } else {
        if (!AtomicRmw(state, address, bits, operand, operation, old)) return false;
    }

    const uint64_t result = (ins->opcode == GuestOpcode::Not) ? ~old
        : (ins->opcode == GuestOpcode::Neg) ? (0 - old)
        : (ins->opcode == GuestOpcode::Add || ins->opcode == GuestOpcode::Inc) ? old + operand
        : (ins->opcode == GuestOpcode::Sub || ins->opcode == GuestOpcode::Dec) ? old - operand
        : (ins->opcode == GuestOpcode::And) ? old & operand
        : (ins->opcode == GuestOpcode::Or) ? old | operand
        : old ^ operand;
    if (ins->opcode == GuestOpcode::Inc || ins->opcode == GuestOpcode::Dec)
        StoreArithmeticFlags(state, old, operand, result, bits, ins->opcode == GuestOpcode::Dec, true);
    else if (ins->opcode == GuestOpcode::Add || ins->opcode == GuestOpcode::Sub ||
             ins->opcode == GuestOpcode::Neg)
        StoreArithmeticFlags(state, (ins->opcode == GuestOpcode::Neg ? 0 : old), operand, result, bits,
            ins->opcode == GuestOpcode::Sub || ins->opcode == GuestOpcode::Neg, false);
    else if (ins->opcode != GuestOpcode::Not)
        StoreLogicalFlags(state, result, bits);
    state->rip = ins->nextAddress;
    return true;
}

bool ExecuteCmpxchg(ExecutionState* state, const DecodedInstruction* ins) {
    const GuestOperand& dst = ins->operands[0];
    const GuestOperand& src = ins->operands[1];
    const unsigned bits = dst.width;
    const uint64_t mask = WidthMask(bits);
    const uint64_t desired = state->gpr[src.reg] & mask;
    const uint64_t accumulator = state->gpr[0] & mask;
    uint64_t old = 0;
    bool equal = false;
    if (dst.kind == OperandKind::Register) {
        old = state->gpr[dst.reg] & mask;
        equal = old == accumulator;
        if (equal) state->gpr[dst.reg] = (state->gpr[dst.reg] & ~mask) | desired;
    } else {
        const uint64_t address = CalculateEffectiveAddress(state, ins, dst, true);
        uint64_t compareAndSwap = accumulator;
        const bool hostAccess = (bits == 8 || bits == 16 || bits == 32 || bits == 64) &&
            (address % (bits / 8) == 0);
        uint8_t* host = nullptr;
        if (!::Layra::Core::Diagnostics::Mb3Canary::Enabled() && hostAccess &&
            state->context->Memory().TryGetHostPointer(address, bits / 8, true, host)) {
            switch (bits) {
            case 8: { uint8_t expected = static_cast<uint8_t>(compareAndSwap), value = static_cast<uint8_t>(desired);
                equal = HostAtomicRmw(host, value, AtomicOperation::CompareExchange, expected);
                compareAndSwap = expected; break; }
            case 16: { uint16_t expected = static_cast<uint16_t>(compareAndSwap), value = static_cast<uint16_t>(desired);
                equal = HostAtomicRmw(host, value, AtomicOperation::CompareExchange, expected);
                compareAndSwap = expected; break; }
            case 32: { uint32_t expected = static_cast<uint32_t>(compareAndSwap), value = static_cast<uint32_t>(desired);
                equal = HostAtomicRmw(host, value, AtomicOperation::CompareExchange, expected);
                compareAndSwap = expected; break; }
            default: { uint64_t expected = compareAndSwap;
                equal = HostAtomicRmw(host, desired, AtomicOperation::CompareExchange, expected);
                compareAndSwap = expected; break; }
            }
            old = compareAndSwap & mask;
        } else {
            std::lock_guard<std::mutex> lock(AtomicLock(address));
            if (!LoadGuestValue(state, address, bits)) return false;
            old = state->scratch & mask;
            equal = old == accumulator;
            if (equal && !StoreGuestValue(state, address, bits, desired)) return false;
        }
    }
    StoreArithmeticFlags(state, old, accumulator, old - accumulator, bits, true, false);
    if (!equal) state->gpr[0] = (state->gpr[0] & ~mask) | old;
    state->rip = ins->nextAddress;
    return true;
}

bool ExecuteCmpxchg8b(ExecutionState* state, const DecodedInstruction* ins) {
    const GuestOperand& dst = ins->operands[0];
    const unsigned bytes = dst.width == 128 ? 16 : 8;
    const uint64_t address = CalculateEffectiveAddress(state, ins, dst, true);
    if (address % bytes != 0) {
        state->generalProtection = true;
        return false;
    }
    std::lock_guard<std::mutex> lock(AtomicLock(address));
    uint64_t low = 0, high = 0;
    if (!state->context->TryReadUInt64(address, low) ||
        (bytes == 16 && !state->context->TryReadUInt64(address + 8, high))) {
        state->memoryFault = true;
        return false;
    }
    if (bytes == 8) {
        // CMPXCHG8B compares the complete 64-bit memory operand against
        // EDX:EAX; it is not two independent 64-bit lanes.
        const uint64_t expected = ((state->gpr[2] & 0xFFFFFFFFULL) << 32) |
                                  (state->gpr[0] & 0xFFFFFFFFULL);
        const bool equal = low == expected;
        if (equal) {
            const uint64_t desired = ((state->gpr[1] & 0xFFFFFFFFULL) << 32) |
                                     (state->gpr[3] & 0xFFFFFFFFULL);
            if (!state->context->TryWriteUInt64(address, desired)) {
                state->memoryFault = true;
                return false;
            }
            state->flags |= kFlagZF;
        } else {
            state->gpr[0] = low & 0xFFFFFFFFULL;
            state->gpr[2] = (low >> 32) & 0xFFFFFFFFULL;
            state->flags &= ~kFlagZF;
        }
    } else {
        const uint64_t expectedLow = state->gpr[0];
        const uint64_t expectedHigh = state->gpr[2];
        const bool equal = low == expectedLow && high == expectedHigh;
        if (equal) {
            if (!state->context->TryWriteUInt64(address, state->gpr[3]) ||
                !state->context->TryWriteUInt64(address + 8, state->gpr[1])) {
                state->memoryFault = true;
                return false;
            }
            state->flags |= kFlagZF;
        } else {
            state->gpr[0] = low;
            state->gpr[2] = high;
            state->flags &= ~kFlagZF;
        }
    }
    state->rip = ins->nextAddress;
    return true;
}

bool ExecuteXadd(ExecutionState* state, const DecodedInstruction* ins) {
    const GuestOperand& dst = ins->operands[0];
    const GuestOperand& src = ins->operands[1];
    const unsigned bits = dst.width;
    const uint64_t mask = WidthMask(bits);
    const uint64_t operand = state->gpr[src.reg] & mask;
    uint64_t old = 0;
    if (dst.kind == OperandKind::Register) {
        old = state->gpr[dst.reg] & mask;
        const uint64_t result = (old + operand) & mask;
        state->gpr[dst.reg] = (state->gpr[dst.reg] & ~mask) | result;
    } else {
        const uint64_t address = CalculateEffectiveAddress(state, ins, dst, true);
        if (!AtomicRmw(state, address, bits, operand, AtomicOperation::Add, old)) return false;
    }
    state->gpr[src.reg] = (state->gpr[src.reg] & ~mask) | old;
    StoreArithmeticFlags(state, old, operand, old + operand, bits, false, false);
    state->rip = ins->nextAddress;
    return true;
}

bool ExecuteXchg(ExecutionState* state, const DecodedInstruction* ins) {
    const GuestOperand& first = ins->operands[0];
    const GuestOperand& second = ins->operands[1];
    const unsigned bits = first.width;
    const uint64_t mask = WidthMask(bits);
    if (first.kind == OperandKind::Register && second.kind == OperandKind::Register) {
        const uint64_t a = state->gpr[first.reg];
        const uint64_t b = state->gpr[second.reg];
        state->gpr[first.reg] = (a & ~mask) | (b & mask);
        state->gpr[second.reg] = (b & ~mask) | (a & mask);
    } else if (first.kind == OperandKind::Memory && second.kind == OperandKind::Register) {
        const uint64_t address = CalculateEffectiveAddress(state, ins, first, true);
        uint64_t old = 0;
        if (!AtomicRmw(state, address, bits, state->gpr[second.reg] & mask,
                       AtomicOperation::Exchange, old)) return false;
        state->gpr[second.reg] = (state->gpr[second.reg] & ~mask) | old;
    } else if (first.kind == OperandKind::Register && second.kind == OperandKind::Memory) {
        const uint64_t address = CalculateEffectiveAddress(state, ins, second, true);
        uint64_t old = 0;
        if (!AtomicRmw(state, address, bits, state->gpr[first.reg] & mask,
                       AtomicOperation::Exchange, old)) return false;
        state->gpr[first.reg] = (state->gpr[first.reg] & ~mask) | old;
    } else {
        return false;
    }
    state->rip = ins->nextAddress;
    return true;
}

bool ExecuteFence(ExecutionState* state, const DecodedInstruction* ins) {
    if (ins->fenceKind == 3) {
        std::this_thread::yield();
    } else {
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }
    state->rip = ins->nextAddress;
    return true;
}

bool ExecuteRdtsc(ExecutionState* state, const DecodedInstruction* ins) {
    const uint64_t timestamp = __rdtsc();
    state->gpr[0] = timestamp & 0xFFFFFFFFULL;
    state->gpr[2] = timestamp >> 32;
    state->rip = ins->nextAddress;
    return true;
}

bool ExecuteRdtscp(ExecutionState* state, const DecodedInstruction* ins) {
    unsigned int auxiliary = 0;
#if defined(_MSC_VER)
    const uint64_t timestamp = __rdtscp(&auxiliary);
#else
    const uint64_t timestamp = __builtin_ia32_rdtscp(&auxiliary);
#endif
    // RDTSCP writes EAX, EDX and ECX; 32-bit GPR writes zero-extend.
    state->gpr[0] = timestamp & 0xFFFFFFFFULL;
    state->gpr[2] = timestamp >> 32;
    state->gpr[1] = auxiliary;
    state->rip = ins->nextAddress;
    return true;
}

bool ExecuteCpuid(ExecutionState* state, const DecodedInstruction* ins) {
    static const Cpu::GuestCpuFeatures features = Cpu::DetectGuestCpuFeatures();
    uint32_t output[4]{};
    Cpu::QueryGuestCpuid(features, static_cast<uint32_t>(state->gpr[0]),
                         static_cast<uint32_t>(state->gpr[1]), output);
    state->gpr[0] = output[0];
    state->gpr[3] = output[1];
    state->gpr[1] = output[2];
    state->gpr[2] = output[3];
    state->rip = ins->nextAddress;
    return true;
}

bool ExecuteXgetbv(ExecutionState* state, const DecodedInstruction* ins) {
    if ((state->gpr[1] & 0xFFFFFFFFULL) != 0) {
        state->generalProtection = true;
        return false;
    }
    state->gpr[0] = state->xcr0 & 0xFFFFFFFFULL;
    state->gpr[2] = state->xcr0 >> 32;
    state->rip = ins->nextAddress;
    return true;
}

bool ExecuteXsetbv(ExecutionState* state, const DecodedInstruction* ins) {
    const uint64_t value = (state->gpr[2] << 32) | (state->gpr[0] & 0xFFFFFFFFULL);
    if ((state->gpr[1] & 0xFFFFFFFFULL) != 0 || (value & 0x1) == 0 ||
        (value & ~Cpu::DetectGuestCpuFeatures().supportedXcr0) != 0) {
        state->generalProtection = true;
        return false;
    }
    state->xcr0 = value;
    state->rip = ins->nextAddress;
    return true;
}

constexpr size_t kXsaveAvxSize = 832;
constexpr size_t kXsaveLegacySize = 576;
constexpr uint32_t kMxcsrValidMask = 0xFFFFu;
constexpr uint16_t kInitialFpuControlWord = 0x037F;
constexpr uint32_t kInitialMxcsr = 0x1F80;

void SaveLegacyFxsaveArea(uint8_t* area, const ExecutionState& state) {
    // FXSAVE/XSAVE share the 512-byte legacy layout. x87 data registers are
    // not modeled; the abridged tag word marks all eight entries empty rather
    // than leaving zeroed entries that would look like valid zero values.
    std::memset(area, 0, 512);
    const uint16_t fcw = state.x87ControlWord;
    std::memcpy(area, &fcw, sizeof(fcw));
    area[4] = 0xFF; // abridged FTW: one empty bit per x87 register
    std::memcpy(area + 24, &state.mxcsr, sizeof(state.mxcsr));
    const uint32_t mxcsrMask = kMxcsrValidMask;
    std::memcpy(area + 28, &mxcsrMask, sizeof(mxcsrMask));
}

void SaveXmmRegisters(uint8_t* area, const ExecutionState& state) {
    for (unsigned i = 0; i < 16; ++i)
        std::memcpy(area + 160 + i * 16, &state.ymm[i * 4], 16);
}

bool ValidMxcsr(uint32_t value) { return (value & ~kMxcsrValidMask) == 0; }

bool ExecuteXsave(ExecutionState* state, const DecodedInstruction* ins) {
    const uint64_t address = CalculateEffectiveAddress(state, ins, ins->operands[0], true);
    if (address % 64 != 0) {
        state->generalProtection = true;
        return false;
    }
    // XSAVE transfers the 576-byte architectural area plus the YMM_Hi128
    // extension when XCR0.YMM is enabled. The legacy 512 bytes are always
    // present; an x87/SSE-only XCR0 must not write past byte 576.
    const size_t areaSize = (state->xcr0 & 0x4) ? kXsaveAvxSize : kXsaveLegacySize;
    std::array<uint8_t, kXsaveAvxSize> area{};
    SaveLegacyFxsaveArea(area.data(), *state);
    if (state->xcr0 & 0x2) SaveXmmRegisters(area.data(), *state);
    if (state->xcr0 & 0x4) {
        for (unsigned i = 0; i < 16; ++i)
            std::memcpy(area.data() + 576 + i * 16, &state->ymm[i * 4 + 2], 16);
    }
    const uint64_t xstateBv = state->xcr0 & 0x7;
    std::memcpy(area.data() + 512, &xstateBv, sizeof(xstateBv));
    // XCOMP_BV is zero: this is the standard (non-compacted) format and no
    // XSAVEC/XSAVES state is advertised by CPUID.
    if (!state->context->Memory().TryWrite(address, area.data(), areaSize)) {
        state->faultAddress = address;
        state->memoryFault = true;
        return false;
    }
    state->rip = ins->nextAddress;
    return true;
}

bool ExecuteXrstor(ExecutionState* state, const DecodedInstruction* ins) {
    const uint64_t address = CalculateEffectiveAddress(state, ins, ins->operands[0], true);
    if (address % 64 != 0) {
        state->generalProtection = true;
        return false;
    }
    const size_t areaSize = (state->xcr0 & 0x4) ? kXsaveAvxSize : kXsaveLegacySize;
    std::array<uint8_t, kXsaveAvxSize> area{};
    if (!state->context->Memory().TryRead(address, area.data(), areaSize)) {
        state->faultAddress = address;
        state->memoryFault = true;
        return false;
    }
    uint64_t xstateBv = 0;
    uint64_t xcompBv = 0;
    std::memcpy(&xstateBv, area.data() + 512, sizeof(xstateBv));
    std::memcpy(&xcompBv, area.data() + 520, sizeof(xcompBv));
    if ((xstateBv & ~state->xcr0) != 0 || xcompBv != 0) {
        state->generalProtection = true;
        return false;
    }
    uint32_t incomingMxcsr = 0;
    std::memcpy(&incomingMxcsr, area.data() + 24, sizeof(incomingMxcsr));
    if ((xstateBv & 0x2) != 0 && !ValidMxcsr(incomingMxcsr)) {
        state->generalProtection = true;
        return false;
    }

    // Components whose XSTATE_BV bit is clear are restored to their initial
    // architectural state rather than silently retaining the old value.
    if (xstateBv & 0x1) {
        uint16_t fcw = 0;
        std::memcpy(&fcw, area.data(), sizeof(fcw));
        state->x87ControlWord = fcw;
    } else {
        state->x87ControlWord = kInitialFpuControlWord;
    }
    if (xstateBv & 0x2) {
        state->mxcsr = incomingMxcsr;
        for (unsigned i = 0; i < 16; ++i)
            std::memcpy(&state->ymm[i * 4], area.data() + 160 + i * 16, 16);
    } else {
        state->mxcsr = kInitialMxcsr;
        for (unsigned i = 0; i < 16; ++i) {
            state->ymm[i * 4] = 0;
            state->ymm[i * 4 + 1] = 0;
        }
    }
    if (xstateBv & 0x4) {
        for (unsigned i = 0; i < 16; ++i)
            std::memcpy(&state->ymm[i * 4 + 2], area.data() + 576 + i * 16, 16);
    } else {
        for (unsigned i = 0; i < 16; ++i) {
            state->ymm[i * 4 + 2] = 0;
            state->ymm[i * 4 + 3] = 0;
        }
    }
    state->rip = ins->nextAddress;
    return true;
}

bool ExecuteFxsave(ExecutionState* state, const DecodedInstruction* ins) {
    const uint64_t address = CalculateEffectiveAddress(state, ins, ins->operands[0], true);
    if (address % 16 != 0) {
        state->generalProtection = true;
        return false;
    }
    std::array<uint8_t, 512> area{};
    SaveLegacyFxsaveArea(area.data(), *state);
    SaveXmmRegisters(area.data(), *state);
    if (!state->context->Memory().TryWrite(address, area.data(), area.size())) {
        state->faultAddress = address;
        state->memoryFault = true;
        return false;
    }
    state->rip = ins->nextAddress;
    return true;
}

bool ExecuteFxrstor(ExecutionState* state, const DecodedInstruction* ins) {
    const uint64_t address = CalculateEffectiveAddress(state, ins, ins->operands[0], true);
    if (address % 16 != 0) {
        state->generalProtection = true;
        return false;
    }
    std::array<uint8_t, 512> area{};
    if (!state->context->Memory().TryRead(address, area.data(), area.size())) {
        state->faultAddress = address;
        state->memoryFault = true;
        return false;
    }
    uint32_t incomingMxcsr = 0;
    std::memcpy(&incomingMxcsr, area.data() + 24, sizeof(incomingMxcsr));
    if (!ValidMxcsr(incomingMxcsr)) {
        state->generalProtection = true;
        return false;
    }
    uint16_t fcw = 0;
    std::memcpy(&fcw, area.data(), sizeof(fcw));
    state->x87ControlWord = fcw;
    state->mxcsr = incomingMxcsr;
    for (unsigned i = 0; i < 16; ++i)
        std::memcpy(&state->ymm[i * 4], area.data() + 160 + i * 16, 16);
    state->rip = ins->nextAddress;
    return true;
}

// --- x87 core -------------------------------------------------------------
// The x87 stack stores host doubles. This approximates x87 80-bit extended
// precision; FLD/FSTP m80 convert through the architectural 80-bit layout,
// and unit-in-the-last-place differences from extended-only intermediates are
// accepted. Control word, status word, tag word and TOP model the stack.
constexpr uint16_t kX87IE = 1u << 0;
constexpr uint16_t kX87ZE = 1u << 2;
constexpr uint16_t kX87OE = 1u << 3;
constexpr uint16_t kX87SF = 1u << 6;
constexpr uint16_t kX87C0 = 1u << 8;
constexpr uint16_t kX87C1 = 1u << 9;
constexpr uint16_t kX87C2 = 1u << 10;
constexpr uint16_t kX87C3 = 1u << 14;
constexpr uint16_t kX87ClearOnClex = 0x80FF; // exception flags, SF, ES and B

double X87Indefinite() {
    return -std::numeric_limits<double>::quiet_NaN();
}

uint64_t X87DoubleBits(double value) {
    uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

double X87BitsDouble(uint64_t bits) {
    double value = 0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

bool X87IsNaN(double value) { return std::isnan(value); }

bool X87IsSNaN(double value) {
    const uint64_t bits = X87DoubleBits(value);
    return (bits & 0x7FF0000000000000ULL) == 0x7FF0000000000000ULL &&
        (bits & 0x000FFFFFFFFFFFFFULL) != 0 &&
        (bits & 0x0008000000000000ULL) == 0;
}

double X87QuietNaN(double value) {
    return X87BitsDouble(X87DoubleBits(value) | 0x0008000000000000ULL);
}

unsigned X87Tag(const ExecutionState* state, unsigned physical) {
    return (state->x87TagWord >> (physical * 2)) & 3u;
}

void X87SetTag(ExecutionState* state, unsigned physical, unsigned tag) {
    const unsigned shift = physical * 2;
    state->x87TagWord = static_cast<uint16_t>(
        (state->x87TagWord & ~(3u << shift)) | ((tag & 3u) << shift));
}

uint16_t X87Classify(double value) {
    if (X87IsNaN(value)) return 2; // special
    if (value == 0.0) return 1;   // zero
    return 0;                     // valid
}

void X87SetPhysical(ExecutionState* state, unsigned physical, double value) {
    state->x87Stack[physical] = value;
    X87SetTag(state, physical, X87Classify(value));
}

double X87GetST(const ExecutionState* state, unsigned index) {
    return state->x87Stack[(state->x87Top + index) & 7u];
}

void X87SetST(ExecutionState* state, unsigned index, double value) {
    X87SetPhysical(state, (state->x87Top + index) & 7u, value);
}

void X87SetTop(ExecutionState* state, unsigned top) {
    state->x87Top = static_cast<uint8_t>(top & 7u);
    state->x87StatusWord = static_cast<uint16_t>(
        (state->x87StatusWord & ~(7u << 11)) | (state->x87Top << 11));
}

void X87SetInvalid(ExecutionState* state) {
    state->x87StatusWord = static_cast<uint16_t>(
        (state->x87StatusWord | kX87IE) & ~kX87C1);
}

void X87Push(ExecutionState* state, double value) {
    const unsigned newTop = (state->x87Top - 1u) & 7u;
    if (X87Tag(state, newTop) != 3u) {
        // Stack overflow: masked response pushes the indefinite QNaN.
        state->x87StatusWord = static_cast<uint16_t>(
            (state->x87StatusWord | kX87IE | kX87SF) & ~kX87C1);
        value = X87Indefinite();
    }
    X87SetTop(state, newTop);
    X87SetPhysical(state, newTop, value);
}

void X87Pop(ExecutionState* state) {
    const unsigned top = state->x87Top;
    if (X87Tag(state, top) == 3u) {
        // Stack underflow: masked response marks the register empty and sets IE/SF.
        state->x87StatusWord = static_cast<uint16_t>(
            (state->x87StatusWord | kX87IE | kX87SF) & ~kX87C1);
    }
    X87SetTag(state, top, 3u);
    X87SetTop(state, (top + 1u) & 7u);
}

unsigned X87RoundingControl(const ExecutionState* state) {
    return (state->x87ControlWord >> 10) & 3u;
}

/// Rounds to an integral double with the x87 control-word mode:
/// 0 = nearest-even, 1 = down (-inf), 2 = up (+inf), 3 = truncate toward zero.
double X87RoundIntegral(double value, unsigned mode) {
    if (!std::isfinite(value) || std::fabs(value) >= 4503599627370496.0)
        return value;
    switch (mode) {
    case 0: {
        const double lower = std::floor(value);
        const double upper = std::ceil(value);
        const double lowerDistance = value - lower;
        const double upperDistance = upper - value;
        if (lowerDistance < upperDistance) return lower;
        if (upperDistance < lowerDistance) return upper;
        return std::fmod(lower, 2.0) == 0.0 ? lower : upper;
    }
    case 1: return std::floor(value);
    case 2: return std::ceil(value);
    default: return std::trunc(value);
    }
}

double X87Binary(ExecutionState* state, X87Op op, double a, double b) {
    if (X87IsNaN(a) || X87IsNaN(b)) {
        if (X87IsSNaN(a) || X87IsSNaN(b)) state->x87StatusWord |= kX87IE;
        return X87QuietNaN(X87IsNaN(a) ? a : b);
    }
    double result = 0;
    switch (op) {
    case X87Op::Fadd:
        if (std::isinf(a) && std::isinf(b) &&
            std::signbit(a) != std::signbit(b)) {
            X87SetInvalid(state);
            return X87Indefinite();
        }
        result = a + b;
        break;
    case X87Op::Fsub:
        if (std::isinf(a) && std::isinf(b) &&
            std::signbit(a) == std::signbit(b)) {
            X87SetInvalid(state);
            return X87Indefinite();
        }
        result = a - b;
        break;
    case X87Op::Fmul:
        if ((a == 0.0 && std::isinf(b)) || (b == 0.0 && std::isinf(a))) {
            X87SetInvalid(state);
            return X87Indefinite();
        }
        result = a * b;
        break;
    case X87Op::Fdiv:
        if (std::isinf(a) && std::isinf(b)) {
            X87SetInvalid(state);
            return X87Indefinite();
        }
        if (b == 0.0) {
            if (a == 0.0 || X87IsNaN(a)) {
                X87SetInvalid(state);
                return X87Indefinite();
            }
            state->x87StatusWord |= kX87ZE;
            result = a / b;
            return result;
        }
        result = a / b;
        break;
    default:
        return X87Indefinite();
    }
    if (std::isfinite(a) && std::isfinite(b) && std::isinf(result))
        state->x87StatusWord |= kX87OE;
    return result;
}

void X87StoreCompareFlags(ExecutionState* state, int result) {
    // result: -1 less, 0 equal, 1 greater, 2 unordered.
    state->x87StatusWord = static_cast<uint16_t>(
        state->x87StatusWord & ~(kX87C0 | kX87C1 | kX87C2 | kX87C3));
    if (result < 0) state->x87StatusWord |= kX87C0;
    else if (result == 0) state->x87StatusWord |= kX87C3;
    else if (result > 1) state->x87StatusWord |= kX87C0 | kX87C2 | kX87C3;
}

int X87Compare(ExecutionState* state, double a, double b, bool unorderedOnly) {
    if (X87IsNaN(a) || X87IsNaN(b)) {
        if (!unorderedOnly || X87IsSNaN(a) || X87IsSNaN(b)) X87SetInvalid(state);
        return 2;
    }
    if (a > b) return 1;
    if (a < b) return -1;
    return 0;
}

void X87StoreEflagsCompare(ExecutionState* state, int result) {
    state->flags &= ~(kFlagCF | kFlagPF | kFlagZF | kFlagOF | kFlagSF | kFlagAF);
    if (result < 0) state->flags |= kFlagCF;
    else if (result == 0) state->flags |= kFlagZF;
    else if (result > 1) state->flags |= kFlagCF | kFlagPF | kFlagZF;
    state->x87StatusWord &= ~kX87C1;
}

void X87DoubleToExtended80(double value, uint8_t out[10]) {
    const uint64_t bits = X87DoubleBits(value);
    const bool negative = (bits >> 63) != 0;
    const uint64_t exponent = (bits >> 52) & 0x7FFULL;
    const uint64_t mantissa = bits & 0xFFFFFFFFFFFFFULL;
    uint16_t extendedExponent = 0;
    uint64_t significand = 0;
    if (exponent == 0x7FFULL) {
        extendedExponent = 0x7FFF;
        if (mantissa == 0) {
            significand = 0x8000000000000000ULL; // infinity
        } else {
            significand = 0x8000000000000000ULL | 0x4000000000000000ULL |
                (mantissa << 11); // quiet NaN, payload approximated
        }
    } else if (exponent == 0 && mantissa == 0) {
        extendedExponent = 0;
        significand = 0;
    } else if (exponent == 0) {
        // Normalize double subnormals; every double subnormal is a normal
        // extended-precision value.
        unsigned shift = 0;
        uint64_t normalized = mantissa;
        while ((normalized & 0x0010000000000000ULL) == 0) {
            normalized <<= 1;
            ++shift;
        }
        extendedExponent = static_cast<uint16_t>(15361 - shift);
        significand = normalized << 11;
    } else {
        const uint64_t biased = exponent + 15360ULL;
        if (biased >= 0x7FFFULL) {
            extendedExponent = 0x7FFF;
            significand = 0x8000000000000000ULL;
        } else {
            extendedExponent = static_cast<uint16_t>(biased);
            significand = 0x8000000000000000ULL | (mantissa << 11);
        }
    }
    for (unsigned i = 0; i < 8; ++i)
        out[i] = static_cast<uint8_t>((significand >> (i * 8)) & 0xFF);
    out[8] = static_cast<uint8_t>(extendedExponent & 0xFF);
    out[9] = static_cast<uint8_t>((extendedExponent >> 8) |
        (negative ? 0x80 : 0x00));
}

double X87Extended80ToDouble(const uint8_t in[10]) {
    uint64_t significand = 0;
    for (unsigned i = 0; i < 8; ++i)
        significand |= static_cast<uint64_t>(in[i]) << (i * 8);
    const uint16_t exponentSign = static_cast<uint16_t>(in[8] | (in[9] << 8));
    const bool negative = (exponentSign & 0x8000) != 0;
    const uint16_t exponent = exponentSign & 0x7FFF;
    const uint64_t signBit = negative ? 0x8000000000000000ULL : 0;
    if (exponent == 0 && significand == 0)
        return X87BitsDouble(signBit);
    if (exponent == 0x7FFF) {
        if ((significand & 0x7FFFFFFFFFFFFFFFULL) == 0)
            return X87BitsDouble(signBit | 0x7FF0000000000000ULL);
        const uint64_t payload = (significand >> 11) & 0xFFFFFFFFFFFFFULL;
        return X87BitsDouble(signBit | 0x7FF0000000000000ULL |
            0x0008000000000000ULL | payload);
    }
    const int shift = exponent == 0
        ? 1 - 16383 - 63
        : static_cast<int>(exponent) - 16383 - 63;
    double value = std::ldexp(static_cast<double>(significand), shift);
    if (negative) value = -value;
    return value;
}

bool X87LoadMemoryBytes(ExecutionState* state, uint64_t address, uint8_t* out,
                        size_t bytes) {
    ::Layra::Core::Diagnostics::Mb3Canary::SetCurrentGuestPc(state->rip);
    state->faultAddress = address;
    state->faultBits = static_cast<uint32_t>(bytes * 8);
    state->faultWrite = false;
    if (!state->context->Memory().TryRead(address, out, bytes)) {
        state->memoryFault = true;
        return false;
    }
    if (state->observer)
        NotifyMemory(state, address, static_cast<uint32_t>(bytes * 8), false,
                     out, out, bytes, true);
    return true;
}

bool X87StoreMemoryBytes(ExecutionState* state, uint64_t address, const uint8_t* in,
                         size_t bytes) {
    ::Layra::Core::Diagnostics::Mb3Canary::SetCurrentGuestPc(state->rip);
    state->faultAddress = address;
    state->faultBits = static_cast<uint32_t>(bytes * 8);
    state->faultWrite = true;
    uint8_t before[16]{};
    const bool beforeValid = state->observer &&
        state->context->Memory().TryRead(address, before, bytes);
    if (!state->context->Memory().TryWrite(address, in, bytes)) {
        state->memoryFault = true;
        return false;
    }
    if (state->observer)
        NotifyMemory(state, address, static_cast<uint32_t>(bytes * 8), true,
                     before, in, bytes, beforeValid);
    return true;
}

bool X87LoadReal(ExecutionState* state, const DecodedInstruction* ins,
                 const GuestOperand& operand, double& value) {
    if (operand.kind == OperandKind::X87) {
        value = X87GetST(state, operand.reg);
        return true;
    }
    if (operand.kind != OperandKind::Memory) return false;
    const uint64_t address = CalculateEffectiveAddress(state, ins, operand, true);
    if (operand.width == 32) {
        if (!LoadGuestValue(state, address, 32)) return false;
        const uint32_t bits = static_cast<uint32_t>(state->scratch);
        float single = 0;
        std::memcpy(&single, &bits, sizeof(single));
        value = static_cast<double>(single);
        return true;
    }
    if (operand.width == 64) {
        if (!LoadGuestValue(state, address, 64)) return false;
        value = X87BitsDouble(state->scratch);
        return true;
    }
    if (operand.width == 80) {
        uint8_t bytes[10]{};
        if (!X87LoadMemoryBytes(state, address, bytes, sizeof(bytes))) return false;
        value = X87Extended80ToDouble(bytes);
        return true;
    }
    return false;
}

bool X87LoadInteger(ExecutionState* state, const DecodedInstruction* ins,
                    const GuestOperand& operand, double& value) {
    if (operand.kind != OperandKind::Memory) return false;
    const uint64_t address = CalculateEffectiveAddress(state, ins, operand, true);
    if (operand.width != 16 && operand.width != 32 && operand.width != 64) return false;
    if (!LoadGuestValue(state, address, operand.width)) return false;
    value = static_cast<double>(SignExtend(state->scratch, operand.width));
    return true;
}

bool X87StoreReal(ExecutionState* state, const DecodedInstruction* ins,
                  const GuestOperand& operand, double value) {
    if (operand.kind == OperandKind::X87) {
        X87SetST(state, operand.reg, value);
        return true;
    }
    if (operand.kind != OperandKind::Memory) return false;
    const uint64_t address = CalculateEffectiveAddress(state, ins, operand, true);
    if (operand.width == 32) {
        const float single = static_cast<float>(value);
        uint32_t bits = 0;
        std::memcpy(&bits, &single, sizeof(bits));
        return StoreGuestValue(state, address, 32, bits);
    }
    if (operand.width == 64)
        return StoreGuestValue(state, address, 64, X87DoubleBits(value));
    if (operand.width == 80) {
        uint8_t bytes[10]{};
        X87DoubleToExtended80(value, bytes);
        return X87StoreMemoryBytes(state, address, bytes, sizeof(bytes));
    }
    return false;
}

bool X87StoreInteger(ExecutionState* state, const DecodedInstruction* ins,
                     const GuestOperand& operand, double value,
                     int forcedRoundingMode = -1) {
    if (operand.kind != OperandKind::Memory) return false;
    const unsigned generation = operand.width;
    if (generation != 16 && generation != 32 && generation != 64) return false;
    const unsigned roundingMode = forcedRoundingMode < 0
        ? X87RoundingControl(state) : static_cast<unsigned>(forcedRoundingMode);
    const double rounded = X87RoundIntegral(value, roundingMode);
    bool invalid = X87IsNaN(value) || std::isinf(value);
    int64_t converted = 0;
    if (!invalid) {
        switch (generation) {
        case 16:
            if (rounded < -32768.0 || rounded > 32767.0) invalid = true;
            else converted = static_cast<int64_t>(rounded);
            break;
        case 32:
            if (rounded < -2147483648.0 || rounded > 2147483647.0) invalid = true;
            else converted = static_cast<int64_t>(rounded);
            break;
        default:
            if (rounded >= 9223372036854775808.0 ||
                rounded < -9223372036854775808.0) invalid = true;
            else converted = static_cast<int64_t>(rounded);
            break;
        }
    }
    uint64_t result = 0;
    if (invalid) {
        state->x87StatusWord = static_cast<uint16_t>(
            (state->x87StatusWord | kX87IE) & ~kX87C1);
        result = generation == 16 ? 0x8000ULL :
            (generation == 32 ? 0x80000000ULL : 0x8000000000000000ULL);
    } else {
        result = static_cast<uint64_t>(converted) & WidthMask(generation);
    }
    const uint64_t address = CalculateEffectiveAddress(state, ins, operand, true);
    return StoreGuestValue(state, address, generation, result);
}

unsigned X87OperandIndex(const DecodedInstruction* ins, unsigned slot) {
    if (slot >= ins->operandCount) return 0;
    return ins->operands[slot].kind == OperandKind::X87
        ? (ins->operands[slot].reg & 7u) : 0u;
}

bool X87TestCondition(uint64_t flags, Condition condition) {
    const bool cf = (flags & kFlagCF) != 0;
    const bool pf = (flags & kFlagPF) != 0;
    const bool zf = (flags & kFlagZF) != 0;
    switch (condition) {
    case Condition::Below: return cf;
    case Condition::AboveOrEqual: return !cf;
    case Condition::Equal: return zf;
    case Condition::NotEqual: return !zf;
    case Condition::BelowOrEqual: return cf || zf;
    case Condition::Above: return !cf && !zf;
    case Condition::Parity: return pf;
    case Condition::NoParity: return !pf;
    default: return false;
    }
}

bool ExecuteX87(ExecutionState* state, const DecodedInstruction* ins) {
    auto advance = [&]() {
        state->rip = ins->nextAddress;
        return true;
    };
    const auto& op0 = ins->operands[0];
    const unsigned count = ins->operandCount;
    auto popMany = [&]() { for (unsigned i = 0; i < ins->x87Pop; ++i) X87Pop(state); };

    switch (ins->x87) {
    case X87Op::Fld: {
        if (count < 1) return false;
        double value = 0;
        if (!X87LoadReal(state, ins, op0, value)) return false;
        X87Push(state, value);
        break;
    }
    case X87Op::Fst:
    case X87Op::Fstp: {
        if (count < 1) return false;
        if (!X87StoreReal(state, ins, op0, X87GetST(state, 0))) return false;
        if (ins->x87Pop) popMany();
        break;
    }
    case X87Op::Fild: {
        if (count < 1) return false;
        double value = 0;
        if (!X87LoadInteger(state, ins, op0, value)) return false;
        X87Push(state, value);
        break;
    }
    case X87Op::Fist:
    case X87Op::Fistp: {
        if (count < 1) return false;
        if (!X87StoreInteger(state, ins, op0, X87GetST(state, 0))) return false;
        if (ins->x87Pop) popMany();
        break;
    }
    case X87Op::Fisttp: {
        if (count < 1) return false;
        // FISTTP truncates toward zero regardless of the control-word mode.
        if (!X87StoreInteger(state, ins, op0, X87GetST(state, 0), 3)) return false;
        popMany();
        break;
    }
    case X87Op::Fiadd:
    case X87Op::Fisub:
    case X87Op::Fimul:
    case X87Op::Fidiv: {
        if (count < 1) return false;
        double value = 0;
        if (!X87LoadInteger(state, ins, op0, value)) return false;
        X87Op op = ins->x87 == X87Op::Fiadd ? X87Op::Fadd :
            ins->x87 == X87Op::Fisub ? X87Op::Fsub :
            ins->x87 == X87Op::Fimul ? X87Op::Fmul : X87Op::Fdiv;
        X87SetST(state, 0, X87Binary(state, op, X87GetST(state, 0), value));
        break;
    }
    case X87Op::Ficom: {
        if (count < 1) return false;
        double value = 0;
        if (!X87LoadInteger(state, ins, op0, value)) return false;
        X87StoreCompareFlags(state, X87Compare(state, X87GetST(state, 0), value, false));
        if (ins->x87Pop) popMany();
        break;
    }
    case X87Op::Fadd:
    case X87Op::Fsub:
    case X87Op::Fsubr:
    case X87Op::Fmul:
    case X87Op::Fdiv:
    case X87Op::Fdivr: {
        if (count == 1 && op0.kind == OperandKind::Memory) {
            double value = 0;
            if (!X87LoadReal(state, ins, op0, value)) return false;
            const double lhs = X87GetST(state, 0);
            double result = 0;
            switch (ins->x87) {
            case X87Op::Fadd: result = X87Binary(state, X87Op::Fadd, lhs, value); break;
            case X87Op::Fsub: result = X87Binary(state, X87Op::Fsub, lhs, value); break;
            case X87Op::Fsubr: result = X87Binary(state, X87Op::Fsub, value, lhs); break;
            case X87Op::Fmul: result = X87Binary(state, X87Op::Fmul, lhs, value); break;
            case X87Op::Fdiv: result = X87Binary(state, X87Op::Fdiv, lhs, value); break;
            default: result = X87Binary(state, X87Op::Fdiv, value, lhs); break;
            }
            X87SetST(state, 0, result);
            break;
        }
        unsigned dstIndex = 0;
        unsigned srcIndex = 1;
        if (count == 2) {
            dstIndex = X87OperandIndex(ins, 0);
            srcIndex = X87OperandIndex(ins, 1);
        } else if (count == 1) {
            dstIndex = 0;
            srcIndex = X87OperandIndex(ins, 0);
        } else {
            dstIndex = 1;
            srcIndex = 0;
        }
        const double lhs = X87GetST(state, dstIndex);
        const double rhs = X87GetST(state, srcIndex);
        double result = 0;
        switch (ins->x87) {
        case X87Op::Fadd: result = X87Binary(state, X87Op::Fadd, lhs, rhs); break;
        case X87Op::Fsub: result = X87Binary(state, X87Op::Fsub, lhs, rhs); break;
        case X87Op::Fsubr: result = X87Binary(state, X87Op::Fsub, rhs, lhs); break;
        case X87Op::Fmul: result = X87Binary(state, X87Op::Fmul, lhs, rhs); break;
        case X87Op::Fdiv: result = X87Binary(state, X87Op::Fdiv, lhs, rhs); break;
        default: result = X87Binary(state, X87Op::Fdiv, rhs, lhs); break;
        }
        X87SetST(state, dstIndex, result);
        if (ins->x87Pop) popMany();
        break;
    }
    case X87Op::Fcom:
    case X87Op::Fucom:
    case X87Op::Fcomi:
    case X87Op::Fucomi: {
        double rhs = 0;
        unsigned lhsIndex = 0;
        if (count == 1 && op0.kind == OperandKind::Memory) {
            if (!X87LoadReal(state, ins, op0, rhs)) return false;
        } else {
            if (count == 2) {
                lhsIndex = X87OperandIndex(ins, 0);
                rhs = X87GetST(state, X87OperandIndex(ins, 1));
            } else if (count == 1) {
                rhs = X87GetST(state, X87OperandIndex(ins, 0));
            } else {
                rhs = X87GetST(state, 1);
            }
        }
        // FUCOM/FUCOMI accept QNaN operands without raising invalid; FCOM/FCOMI
        // signal invalid for every NaN operand.
        const bool quietUnordered = ins->x87 == X87Op::Fucom || ins->x87 == X87Op::Fucomi;
        const int result = X87Compare(state, X87GetST(state, lhsIndex), rhs, quietUnordered);
        if (ins->x87 == X87Op::Fcomi || ins->x87 == X87Op::Fucomi)
            X87StoreEflagsCompare(state, result);
        else
            X87StoreCompareFlags(state, result);
        if (ins->x87Pop) popMany();
        break;
    }
    case X87Op::Fcmov: {
        unsigned srcIndex = 1;
        if (count == 1) srcIndex = X87OperandIndex(ins, 0);
        else if (count == 2) srcIndex = X87OperandIndex(ins, 1);
        if (X87TestCondition(state->flags, ins->condition))
            X87SetST(state, 0, X87GetST(state, srcIndex));
        break;
    }
    case X87Op::Fchs: {
        double value = X87GetST(state, 0);
        if (X87IsNaN(value)) {
            if (X87IsSNaN(value)) state->x87StatusWord |= kX87IE;
            value = X87QuietNaN(value);
        }
        X87SetST(state, 0, -value);
        break;
    }
    case X87Op::Fabs: {
        double value = X87GetST(state, 0);
        if (X87IsNaN(value)) {
            if (X87IsSNaN(value)) state->x87StatusWord |= kX87IE;
            value = X87QuietNaN(value);
        }
        X87SetST(state, 0, std::fabs(value));
        break;
    }
    case X87Op::Fsqrt: {
        const double value = X87GetST(state, 0);
        double result = 0;
        if (X87IsNaN(value)) {
            if (X87IsSNaN(value)) state->x87StatusWord |= kX87IE;
            result = X87QuietNaN(value);
        } else if (value == 0.0) {
            result = value; // preserves the sign of -0.0
        } else if (value < 0.0) {
            X87SetInvalid(state);
            result = X87Indefinite();
        } else {
            result = std::sqrt(value);
        }
        X87SetST(state, 0, result);
        break;
    }
    case X87Op::Frndint:
        X87SetST(state, 0, X87RoundIntegral(X87GetST(state, 0), X87RoundingControl(state)));
        break;
    case X87Op::Fscale: {
        const double value = X87GetST(state, 0);
        const double scale = X87GetST(state, 1);
        double result = 0;
        if (X87IsNaN(value) || X87IsNaN(scale)) {
            if (X87IsSNaN(value) || X87IsSNaN(scale)) state->x87StatusWord |= kX87IE;
            result = X87QuietNaN(X87IsNaN(value) ? value : scale);
        } else if (std::isinf(scale)) {
            if (value == 0.0) result = 0.0;
            else if (std::signbit(scale) == std::signbit(value)) result = std::copysign(INFINITY, value);
            else result = std::copysign(0.0, value);
        } else {
            double truncated = std::trunc(scale);
            if (truncated > 100000.0) truncated = 100000.0;
            if (truncated < -100000.0) truncated = -100000.0;
            result = std::ldexp(value, static_cast<int>(truncated));
        }
        X87SetST(state, 0, result);
        break;
    }
    case X87Op::Fprem:
    case X87Op::Fprem1: {
        const double dividend = X87GetST(state, 0);
        const double divisor = X87GetST(state, 1);
        state->x87StatusWord &= ~(kX87C0 | kX87C1 | kX87C2 | kX87C3);
        if (X87IsNaN(dividend) || X87IsNaN(divisor)) {
            if (X87IsSNaN(dividend) || X87IsSNaN(divisor)) state->x87StatusWord |= kX87IE;
            X87SetST(state, 0, X87QuietNaN(X87IsNaN(dividend) ? dividend : divisor));
        } else if (!std::isfinite(dividend) || !std::isfinite(divisor) || divisor == 0.0) {
            X87SetInvalid(state);
            X87SetST(state, 0, X87Indefinite());
        } else {
            const double remainder = ins->x87 == X87Op::Fprem
                ? std::fmod(dividend, divisor) : std::remainder(dividend, divisor);
            const double quotient = (dividend - remainder) / divisor;
            double qmod = std::fmod(quotient, 8.0);
            if (qmod < 0) qmod += 8.0;
            const unsigned q = static_cast<unsigned>(qmod) & 7u;
            if (q & 4u) state->x87StatusWord |= kX87C0;
            if (q & 2u) state->x87StatusWord |= kX87C1;
            if (q & 1u) state->x87StatusWord |= kX87C3;
            X87SetST(state, 0, remainder);
        }
        break;
    }
    case X87Op::Fxch: {
        unsigned index = 1;
        if (count >= 1) index = X87OperandIndex(ins, 0);
        const unsigned topPhysical = state->x87Top;
        const unsigned otherPhysical = (state->x87Top + index) & 7u;
        std::swap(state->x87Stack[topPhysical], state->x87Stack[otherPhysical]);
        const unsigned topTag = X87Tag(state, topPhysical);
        X87SetTag(state, topPhysical, X87Tag(state, otherPhysical));
        X87SetTag(state, otherPhysical, topTag);
        break;
    }
    case X87Op::Ffree: {
        const unsigned index = count >= 1 ? X87OperandIndex(ins, 0) : 0u;
        X87SetTag(state, (state->x87Top + index) & 7u, 3u);
        break;
    }
    case X87Op::Fincstp:
        X87SetTop(state, (state->x87Top + 1u) & 7u);
        break;
    case X87Op::Fdecstp:
        X87SetTop(state, (state->x87Top + 7u) & 7u);
        break;
    case X87Op::FldConst: {
        static constexpr double kConstants[7] = {
            1.0, 0.0, 3.14159265358979323846, 1.44269504088896340736,
            3.32192809488736234787, 0.30102999566398119521,
            0.69314718055994530942,
        };
        X87Push(state, kConstants[ins->x87Constant < 7 ? ins->x87Constant : 0]);
        break;
    }
    case X87Op::Fsin:
    case X87Op::Fcos: {
        const double argument = X87GetST(state, 0);
        if (X87IsNaN(argument) || std::isinf(argument)) {
            if (X87IsSNaN(argument) || std::isinf(argument)) state->x87StatusWord |= kX87IE;
            state->x87StatusWord &= ~kX87C2;
            X87SetST(state, 0, X87IsNaN(argument) ? X87QuietNaN(argument) : X87Indefinite());
        } else if (std::fabs(argument) >= 9223372036854775808.0) {
            state->x87StatusWord |= kX87C2; // argument reduction incomplete; ST0 unchanged
        } else {
            state->x87StatusWord &= ~kX87C2;
            X87SetST(state, 0, ins->x87 == X87Op::Fsin
                ? std::sin(argument) : std::cos(argument));
        }
        break;
    }
    case X87Op::Fsincos: {
        const double argument = X87GetST(state, 0);
        if (X87IsNaN(argument) || std::isinf(argument)) {
            if (X87IsSNaN(argument) || std::isinf(argument)) state->x87StatusWord |= kX87IE;
            state->x87StatusWord &= ~kX87C2;
            X87SetST(state, 0, X87IsNaN(argument) ? X87QuietNaN(argument) : X87Indefinite());
        } else if (std::fabs(argument) >= 9223372036854775808.0) {
            state->x87StatusWord |= kX87C2;
        } else {
            state->x87StatusWord &= ~kX87C2;
            const double sine = std::sin(argument);
            const double cosine = std::cos(argument);
            X87SetST(state, 0, sine);
            X87Push(state, cosine);
        }
        break;
    }
    case X87Op::Fptan: {
        const double argument = X87GetST(state, 0);
        if (X87IsNaN(argument) || std::isinf(argument)) {
            if (X87IsSNaN(argument) || std::isinf(argument)) state->x87StatusWord |= kX87IE;
            state->x87StatusWord &= ~kX87C2;
            X87SetST(state, 0, X87IsNaN(argument) ? X87QuietNaN(argument) : X87Indefinite());
        } else if (std::fabs(argument) >= 9223372036854775808.0) {
            state->x87StatusWord |= kX87C2;
        } else {
            state->x87StatusWord &= ~kX87C2;
            X87SetST(state, 0, std::tan(argument));
            X87Push(state, 1.0);
        }
        break;
    }
    case X87Op::Fpatan: {
        const double y = X87GetST(state, 1);
        const double x = X87GetST(state, 0);
        double result = 0;
        if (X87IsNaN(x) || X87IsNaN(y)) {
            if (X87IsSNaN(x) || X87IsSNaN(y)) state->x87StatusWord |= kX87IE;
            result = X87QuietNaN(X87IsNaN(y) ? y : x);
        } else {
            result = std::atan2(y, x);
        }
        X87SetST(state, 1, result);
        X87Pop(state);
        break;
    }
    case X87Op::Fyl2x:
    case X87Op::Fyl2xp1: {
        const double multiplier = X87GetST(state, 1);
        const double argument = X87GetST(state, 0);
        double result = 0;
        if (X87IsNaN(argument) || X87IsNaN(multiplier)) {
            if (X87IsSNaN(argument) || X87IsSNaN(multiplier)) state->x87StatusWord |= kX87IE;
            result = X87QuietNaN(X87IsNaN(multiplier) ? multiplier : argument);
        } else if (ins->x87 == X87Op::Fyl2x) {
            if (argument < 0.0) {
                X87SetInvalid(state);
                result = X87Indefinite();
            } else if (argument == 0.0) {
                state->x87StatusWord |= kX87ZE;
                result = std::copysign(INFINITY, -multiplier);
            } else if (std::isinf(argument) && multiplier == 0.0) {
                X87SetInvalid(state);
                result = X87Indefinite();
            } else {
                result = multiplier * std::log2(argument);
            }
        } else {
            if (argument <= -1.0) {
                X87SetInvalid(state);
                result = X87Indefinite();
            } else {
                result = multiplier * std::log2(argument + 1.0);
            }
        }
        X87SetST(state, 1, result);
        X87Pop(state);
        break;
    }
    case X87Op::F2xm1: {
        const double value = X87GetST(state, 0);
        double result = 0;
        if (X87IsNaN(value)) {
            if (X87IsSNaN(value)) state->x87StatusWord |= kX87IE;
            result = X87QuietNaN(value);
        } else if (value < -1.0 || value > 1.0) {
            X87SetInvalid(state);
            result = X87Indefinite();
        } else {
            result = std::exp2(value) - 1.0;
        }
        X87SetST(state, 0, result);
        break;
    }
    case X87Op::Fxtract: {
        const double value = X87GetST(state, 0);
        double exponent = 0;
        double significand = 0;
        if (X87IsNaN(value)) {
            if (X87IsSNaN(value)) state->x87StatusWord |= kX87IE;
            exponent = X87QuietNaN(value);
            significand = exponent;
        } else if (std::isinf(value)) {
            exponent = value > 0 ? INFINITY : -INFINITY;
            significand = X87Indefinite();
        } else if (value == 0.0) {
            exponent = -INFINITY;
            significand = value;
        } else {
            int binaryExponent = 0;
            const double fraction = std::frexp(std::fabs(value), &binaryExponent);
            significand = std::copysign(fraction * 2.0, value);
            exponent = static_cast<double>(binaryExponent - 1);
        }
        X87SetST(state, 0, exponent);
        X87Push(state, significand);
        break;
    }
    case X87Op::Finit:
        state->x87ControlWord = 0x037F;
        state->x87StatusWord = 0;
        state->x87TagWord = 0xFFFF;
        state->x87Top = 0;
        for (double& value : state->x87Stack) value = 0.0;
        break;
    case X87Op::Fclex:
        state->x87StatusWord = static_cast<uint16_t>(
            state->x87StatusWord & ~kX87ClearOnClex);
        break;
    case X87Op::Fstcw: {
        if (count < 1 || op0.kind != OperandKind::Memory || op0.width != 16) return false;
        const uint64_t address = CalculateEffectiveAddress(state, ins, op0, true);
        if (!StoreGuestValue(state, address, 16, state->x87ControlWord)) return false;
        break;
    }
    case X87Op::Fldcw: {
        if (count < 1 || op0.kind != OperandKind::Memory || op0.width != 16) return false;
        const uint64_t address = CalculateEffectiveAddress(state, ins, op0, true);
        if (!LoadGuestValue(state, address, 16)) return false;
        state->x87ControlWord = static_cast<uint16_t>(state->scratch);
        break;
    }
    case X87Op::Fstsw: {
        if (count < 1) return false;
        if (op0.kind == OperandKind::Register) {
            state->gpr[0] = (state->gpr[0] & ~0xFFFFULL) | state->x87StatusWord;
        } else if (op0.kind == OperandKind::Memory && op0.width == 16) {
            const uint64_t address = CalculateEffectiveAddress(state, ins, op0, true);
            if (!StoreGuestValue(state, address, 16, state->x87StatusWord)) return false;
        } else {
            return false;
        }
        break;
    }
    case X87Op::Fnstenv: {
        // FNSTENV m28byte stores the 64-bit-mode x87 environment: control,
        // status and tag words at 0/4/8 with 0xFFFF reserved words at
        // 2/6/10/26. The x87 pointer fields are not tracked by this model,
        // so FIP/FDP stay zero; FCS/FOP/FDS are also zero in 64-bit mode.
        if (count < 1 || op0.kind != OperandKind::Memory || op0.width != 224) return false;
        const uint64_t address = CalculateEffectiveAddress(state, ins, op0, true);
        uint8_t environment[28]{};
        auto write16 = [&](size_t offset, uint16_t value) {
            environment[offset] = static_cast<uint8_t>(value & 0xFF);
            environment[offset + 1] = static_cast<uint8_t>(value >> 8);
        };
        write16(0, state->x87ControlWord);
        write16(2, 0xFFFF);
        write16(4, state->x87StatusWord);
        write16(6, 0xFFFF);
        write16(8, state->x87TagWord);
        write16(10, 0xFFFF);
        write16(26, 0xFFFF);
        if (!X87StoreMemoryBytes(state, address, environment, sizeof(environment))) return false;
        break;
    }
    case X87Op::Fldenv: {
        // FLDENV m28byte loads the 64-bit-mode x87 environment from the
        // control/status/tag words at 0/4/8. Hardware masks the control word
        // (bit 6 reads as one) and derives ES/B from unmasked exception flags.
        if (count < 1 || op0.kind != OperandKind::Memory || op0.width != 224) return false;
        const uint64_t address = CalculateEffectiveAddress(state, ins, op0, true);
        uint8_t environment[28]{};
        if (!X87LoadMemoryBytes(state, address, environment, sizeof(environment))) return false;
        auto read16 = [&](size_t offset) {
            return static_cast<uint16_t>(environment[offset] |
                (static_cast<uint16_t>(environment[offset + 1]) << 8));
        };
        const uint16_t controlWord = static_cast<uint16_t>((read16(0) & 0x1F3F) | 0x0040);
        const uint16_t status = read16(4);
        uint16_t statusWord = static_cast<uint16_t>(status & 0x7F7F);
        if ((status & ~controlWord & 0x3F) != 0) statusWord |= 0x8080;
        state->x87ControlWord = controlWord;
        state->x87StatusWord = statusWord;
        state->x87TagWord = read16(8);
        state->x87Top = static_cast<uint8_t>((statusWord >> 11) & 7u);
        break;
    }
    case X87Op::Fnop:
    case X87Op::Fwait:
        break;
    default:
        return false;
    }
    return advance();
}

bool ExecuteStack(ExecutionState* state, const DecodedInstruction* ins) {
    const auto& operand = ins->operands[0];
    const auto rspIndex = static_cast<unsigned>(HLE::CpuRegister::Rsp);
    const uint64_t oldRsp = state->gpr[rspIndex];
    if (ins->opcode == GuestOpcode::Push) {
        uint64_t value = 0;
        if (operand.kind == OperandKind::Register) {
            value = state->gpr[operand.reg];
        } else if (operand.kind == OperandKind::Memory) {
            const uint64_t address = CalculateEffectiveAddress(state, ins, operand, true);
            if (!LoadGuestValue(state, address, 64)) return false;
            value = state->scratch;
        } else {
            value = operand.immediate;
        }
        if (oldRsp < sizeof(uint64_t)) {
            state->faultAddress = oldRsp;
            state->memoryFault = true;
            return false;
        }
        const uint64_t newRsp = oldRsp - sizeof(uint64_t);
        if (!state->context->TryWriteUInt64(newRsp, value)) {
            state->faultAddress = newRsp;
            state->memoryFault = true;
            return false;
        }
        state->gpr[rspIndex] = newRsp;
    } else {
        uint64_t value = 0;
        if (oldRsp > UINT64_MAX - sizeof(uint64_t) ||
            !state->context->TryReadUInt64(oldRsp, value)) {
            state->faultAddress = oldRsp;
            state->memoryFault = true;
            return false;
        }
        // POP RSP has the architectural final value of the popped operand.
        state->gpr[rspIndex] = oldRsp + sizeof(uint64_t);
        state->gpr[operand.reg] = value;
    }
    state->rip = ins->nextAddress;
    return true;
}

bool ExecuteLea(ExecutionState* state, const DecodedInstruction* ins) {
    const uint64_t address =
        CalculateEffectiveAddress(state, ins, ins->operands[1], false);
    // LEA with a 32-bit destination truncates the 64-bit effective address and
    // zero-extends it, exactly like any other 32-bit GPR write.
    state->gpr[ins->operands[0].reg] = ins->operands[0].width == 32
        ? static_cast<uint32_t>(address) : address;
    state->rip = ins->nextAddress;
    return true;
}

bool ExecuteReturn(ExecutionState* state) {
    uint64_t target = 0;
    const uint64_t stackPointer = state->gpr[static_cast<unsigned>(HLE::CpuRegister::Rsp)];
    if (stackPointer > UINT64_MAX - sizeof(uint64_t) ||
        !state->context->TryReadUInt64(stackPointer, target)) {
        state->faultAddress = stackPointer;
        state->memoryFault = true; return false;
    }
    state->gpr[static_cast<unsigned>(HLE::CpuRegister::Rsp)] = stackPointer + sizeof(uint64_t);
    state->rip = target;
    state->returned = true;
    return true;
}

bool ExecuteLeave(ExecutionState* state, const DecodedInstruction* ins) {
    const auto rspIndex = static_cast<unsigned>(HLE::CpuRegister::Rsp);
    const auto rbpIndex = static_cast<unsigned>(HLE::CpuRegister::Rbp);
    const uint64_t frame = state->gpr[rbpIndex];
    uint64_t savedFrame = 0;
    if (frame > UINT64_MAX - sizeof(uint64_t) ||
        !state->context->TryReadUInt64(frame, savedFrame)) {
        state->faultAddress = frame;
        state->memoryFault = true;
        return false;
    }
    state->gpr[rspIndex] = frame + sizeof(uint64_t);
    state->gpr[rbpIndex] = savedFrame;
    state->rip = ins->nextAddress;
    return true;
}

bool ExecuteIndirectBranch(ExecutionState* state, const DecodedInstruction* ins) {
    const GuestOperand& operand = ins->operands[0];
    uint64_t target = 0;
    if (operand.kind == OperandKind::Register) {
        target = state->gpr[operand.reg];
    } else if (operand.kind == OperandKind::Memory) {
        const uint64_t address = CalculateEffectiveAddress(state, ins, operand, true);
        if (!state->context->TryReadUInt64(address, target)) {
            state->faultAddress = address;
            state->memoryFault = true;
            return false;
        }
    } else {
        state->memoryFault = true;
        return false;
    }

    if (ins->opcode == GuestOpcode::Call) {
        const auto rspIndex = static_cast<unsigned>(HLE::CpuRegister::Rsp);
        const uint64_t oldRsp = state->gpr[rspIndex];
        if (oldRsp < sizeof(uint64_t)) {
            state->faultAddress = oldRsp;
            state->memoryFault = true;
            return false;
        }
        const uint64_t newRsp = oldRsp - sizeof(uint64_t);
        if (!state->context->TryWriteUInt64(newRsp, ins->nextAddress)) {
            state->faultAddress = newRsp;
            state->memoryFault = true;
            return false;
        }
        state->gpr[rspIndex] = newRsp;
    }
    state->rip = target;
    return true;
}

bool ExecuteCall(ExecutionState* state, const DecodedInstruction* ins) {
    const auto rspIndex = static_cast<unsigned>(HLE::CpuRegister::Rsp);
    const uint64_t oldRsp = state->gpr[rspIndex];
    if (oldRsp < sizeof(uint64_t)) {
        state->faultAddress = oldRsp;
        state->memoryFault = true;
        return false;
    }
    const uint64_t newRsp = oldRsp - sizeof(uint64_t);
    // Commit architectural state only after the full checked write succeeds.
    if (!state->context->TryWriteUInt64(newRsp, ins->nextAddress)) {
        state->faultAddress = newRsp;
        state->memoryFault = true;
        return false;
    }
    state->gpr[rspIndex] = newRsp;
    state->rip = ins->branchTarget;
    return true;
}

/// Replaces the managed flag bits instead of merging them. SSE compares define
/// CF/ZF/PF and clear OF/SF/AF, so old guest bits must not survive.
void ReplaceFlags(Assembler& a, uint64_t mask) {
    a.pushfq();
    a.pop(rdx);
    a.and_(rdx, static_cast<int32_t>(mask));
    a.mov(r8, ptr(r12, FlagsOffset()));
    a.and_(r8, static_cast<int32_t>((~mask) & 0xFFF));
    a.or_(r8, rdx);
    a.mov(ptr(r12, FlagsOffset()), r8);
}

void SaveFlags(Assembler& a, uint64_t mask) {
    a.pushfq();
    a.pop(rdx);
    a.and_(rdx, static_cast<int32_t>(mask));
    a.mov(r8, ptr(r12, FlagsOffset()));
    // Preserve guest flags outside the managed set (IF, DF, TF, reserved bit 1).
    a.and_(r8, static_cast<int32_t>((~mask) & 0xFFF));
    a.or_(r8, rdx);
    a.mov(ptr(r12, FlagsOffset()), r8);
}

/// Computes a guest effective address into `destination` using only the guest
/// register file, the current RIP-relative displacement, and the active guest
/// FS/GS bases. `scratch` must differ from `destination`.
void EmitEffectiveAddress(Assembler& a, const DecodedInstruction& ins,
                          const GuestOperand& mem, const Gp& destination, const Gp& scratch) {
    const bool address32 = mem.address32;
    if (mem.ripRelative) {
        a.mov(destination, imm(ins.nextAddress));
    } else if (mem.hasBase) {
        if (address32) a.mov(destination.r32(), ptr(r12, GprOffset(mem.reg)));
        else a.mov(destination, ptr(r12, GprOffset(mem.reg)));
    } else {
        a.xor_(destination.r32(), destination.r32()); // 32-bit form zero-extends
    }
    if (mem.hasIndex) {
        if (address32) {
            a.mov(scratch.r32(), ptr(r12, GprOffset(mem.index)));
            if (mem.scale != 1) {
                a.imul(scratch.r32(), scratch.r32(), imm(static_cast<int32_t>(mem.scale)));
            }
            a.add(destination.r32(), scratch.r32());
        } else {
            a.mov(scratch, ptr(r12, GprOffset(mem.index)));
            if (mem.scale == 1) {
                a.add(destination, scratch);
            } else {
                a.imul(scratch, scratch, imm(static_cast<int32_t>(mem.scale)));
                a.add(destination, scratch);
            }
        }
    }
    if (mem.displacement != 0) {
        if (address32) {
            // 32-bit effective-address arithmetic wraps modulo 2^32.
            a.add(destination.r32(), imm(static_cast<int32_t>(
                static_cast<uint32_t>(mem.displacement))));
        } else if (mem.displacement >= INT32_MIN && mem.displacement <= INT32_MAX) {
            a.add(destination, imm(static_cast<int32_t>(mem.displacement)));
        } else {
            a.mov(scratch, imm(static_cast<uint64_t>(mem.displacement)));
            a.add(destination, scratch);
        }
    }
    if (mem.segment != Segment::Default) {
        a.mov(scratch, ptr(r12, ContextOffset()));
        a.mov(scratch, ptr(scratch,
            mem.segment == Segment::Fs ? FsBaseOffset() : GsBaseOffset()));
        a.add(destination, scratch);
    }
}

/// Ends the current host block when the previous helper reported a guest
/// memory fault. The backend observes `memoryFault` after the block returns.
void EmitFaultGuard(Assembler& a) {
    // Boolean helper results are returned in AL. The upper bits of EAX are
    // unspecified by the ABI, so testing EAX can misclassify a false result as
    // success and continue into the instruction after a fault.
    a.test(al, al);
    Label ok = a.new_label();
    a.jnz(ok);
    EmitEpilogue(a);
    a.bind(ok);
}

/// Host ABI rule for every emitter: the checked helpers below are C++ calls
/// and may clobber all caller-saved registers (RAX, RCX, RDX, R8-R11 and
/// XMM0-XMM5). Keep a guest operand in the guest register file or in a
/// callee-saved host register (R13-R15) until the helper returns; never hold a
/// guest value in RAX or XMM0 across a helper call.
void EmitCheckedLoad(Assembler& a, const Gp& address, unsigned bits, const Gp& destination) {
    a.mov(Arg0(), r12);
    a.mov(Arg1(), address);
    a.mov(Arg2(), imm(static_cast<int32_t>(bits)));
    a.mov(rax, imm(reinterpret_cast<uint64_t>(&LoadGuestValue)));
    a.call(rax);
    EmitFaultGuard(a);
    a.mov(destination, ptr(r12, ScratchOffset()));
}

void EmitCheckedVectorLoad(Assembler& a, const Gp& address) {
    a.mov(Arg0(), r12);
    a.mov(Arg1(), address);
    a.mov(rax, imm(reinterpret_cast<uint64_t>(&LoadGuestVector)));
    a.call(rax);
    EmitFaultGuard(a);
}

void EmitAlignmentCheck(Assembler& a, const Gp& address, uint64_t mask = 0xF) {
    a.mov(Arg0(), r12);
    a.mov(Arg1(), address);
    a.mov(Arg2(), imm(static_cast<int32_t>(mask)));
    a.mov(rax, imm(reinterpret_cast<uint64_t>(&CheckVectorAlignment)));
    a.call(rax);
    EmitFaultGuard(a);
}

void EmitCheckedVectorLoad256(Assembler& a, const Gp& address) {
    a.mov(Arg0(), r12);
    a.mov(Arg1(), address);
    a.mov(rax, imm(reinterpret_cast<uint64_t>(&LoadGuestVector256)));
    a.call(rax);
    EmitFaultGuard(a);
}

void EmitCheckedVectorStore(Assembler& a, const Gp& address) {
    a.movups(ptr(r12, VectorScratchOffset()), xmm0);
    a.mov(Arg0(), r12);
    a.mov(Arg1(), address);
    a.mov(rax, imm(reinterpret_cast<uint64_t>(&StoreGuestVector)));
    a.call(rax);
    EmitFaultGuard(a);
}

void EmitCheckedVectorStore256(Assembler& a, const Gp& address) {
    a.vmovups(ptr(r12, VectorScratchOffset()), ymm0);
    a.mov(Arg0(), r12);
    a.mov(Arg1(), address);
    a.mov(rax, imm(reinterpret_cast<uint64_t>(&StoreGuestVector256)));
    a.call(rax);
    EmitFaultGuard(a);
}

void EmitCheckedStore(Assembler& a, const Gp& address, unsigned bits, const Gp& value) {
    a.mov(Arg0(), r12);
    a.mov(Arg1(), address);
    a.mov(Arg2(), imm(static_cast<int32_t>(bits)));
    a.mov(Arg3(), value);
    a.mov(rax, imm(reinterpret_cast<uint64_t>(&StoreGuestValue)));
    a.call(rax);
    EmitFaultGuard(a);
}

void EmitReadGuestReg(Assembler& a, uint8_t reg, const Gp& destination,
                      bool highByte = false) {
    a.mov(destination, ptr(r12, GprOffset(reg)));
    if (highByte) {
        a.shr(destination, imm(8));
        a.and_(destination, imm(0xFF));
    }
}

/// Writes a result into the guest register file with architectural width
/// semantics: 32-bit writes zero-extend, 8/16-bit writes preserve the upper
/// bits, and 64-bit writes replace the whole register.
void EmitWriteGuestReg(Assembler& a, uint8_t reg, unsigned bits, const Gp& value,
                       bool highByte = false) {
    if (highByte) {
        a.mov(r11, ptr(r12, GprOffset(reg)));
        a.mov(r10, imm(0xFFFFFFFFFFFF00FFULL));
        a.and_(r11, r10);
        a.and_(value, imm(0xFF));
        a.shl(value, imm(8));
        a.or_(r11, value);
        a.mov(ptr(r12, GprOffset(reg)), r11);
        return;
    }
    if (bits == 64 || bits == 32) {
        if (bits == 32) a.mov(value.r32(), value.r32());
        a.mov(ptr(r12, GprOffset(reg)), value);
        return;
    }
    a.mov(r11, ptr(r12, GprOffset(reg)));
    if (bits == 16) a.mov(r11.r16(), value.r16());
    else a.mov(r11.r8(), value.r8());
    a.mov(ptr(r12, GprOffset(reg)), r11);
}

void EmitCheckedHelper(Assembler& a, bool (*helper)(ExecutionState*, const DecodedInstruction*),
                       const DecodedInstruction& ins) {
    a.mov(Arg0(), r12);
    a.mov(Arg1(), imm(reinterpret_cast<uint64_t>(&ins)));
    a.mov(rax, imm(reinterpret_cast<uint64_t>(helper)));
    a.call(rax);
    EmitFaultGuard(a);
}

/// Materializes an x86 condition into AL. Clobbers RAX/RDX/R11 host registers
/// only; guest architectural state lives in the ExecutionState register file.
void EmitCondition(Assembler& a, Condition condition) {
    a.mov(r11, ptr(r12, FlagsOffset()));
    switch (condition) {
    case Condition::Overflow:
        a.test(r11, imm(static_cast<int32_t>(kFlagOF))); a.setnz(al); break;
    case Condition::NoOverflow:
        a.test(r11, imm(static_cast<int32_t>(kFlagOF))); a.setz(al); break;
    case Condition::Below:
        a.test(r11, imm(static_cast<int32_t>(kFlagCF))); a.setnz(al); break;
    case Condition::AboveOrEqual:
        a.test(r11, imm(static_cast<int32_t>(kFlagCF))); a.setz(al); break;
    case Condition::Equal:
        a.test(r11, imm(static_cast<int32_t>(kFlagZF))); a.setnz(al); break;
    case Condition::NotEqual:
        a.test(r11, imm(static_cast<int32_t>(kFlagZF))); a.setz(al); break;
    case Condition::BelowOrEqual:
        a.mov(eax, r11.r32());
        a.and_(eax, imm(static_cast<int32_t>(kFlagCF | kFlagZF)));
        a.test(eax, eax);
        a.setnz(al);
        break;
    case Condition::Above:
        a.mov(eax, r11.r32());
        a.and_(eax, imm(static_cast<int32_t>(kFlagCF | kFlagZF)));
        a.test(eax, eax);
        a.setz(al);
        break;
    case Condition::Sign:
        a.test(r11, imm(static_cast<int32_t>(kFlagSF))); a.setnz(al); break;
    case Condition::NoSign:
        a.test(r11, imm(static_cast<int32_t>(kFlagSF))); a.setz(al); break;
    case Condition::Parity:
        a.test(r11, imm(static_cast<int32_t>(kFlagPF))); a.setnz(al); break;
    case Condition::NoParity:
        a.test(r11, imm(static_cast<int32_t>(kFlagPF))); a.setz(al); break;
    case Condition::Less:
    case Condition::GreaterOrEqual:
        a.mov(eax, r11.r32());
        a.mov(edx, r11.r32());
        a.shr(eax, imm(7));
        a.shr(edx, imm(11));
        a.xor_(eax, edx);
        a.and_(eax, imm(1));
        a.test(eax, eax);
        if (condition == Condition::Less) a.setnz(al); else a.setz(al);
        break;
    case Condition::LessOrEqual:
    case Condition::Greater:
        a.mov(eax, r11.r32());
        a.mov(edx, r11.r32());
        a.shr(eax, imm(7));
        a.shr(edx, imm(11));
        a.xor_(eax, edx);
        // Isolate SF^OF before OR-ing ZF. The flags word also holds IF and
        // other non-condition bits, so an unmasked shift result would make
        // every signed LE/Greater test nonzero.
        a.and_(eax, imm(1));
        a.mov(edx, r11.r32());
        a.shr(edx, imm(6));
        a.and_(edx, imm(1));
        a.or_(eax, edx);
        a.test(eax, eax);
        if (condition == Condition::LessOrEqual) a.setnz(al); else a.setz(al);
        break;
    }
}

bool EmitMov(Assembler& a, const DecodedInstruction& ins) {
    const auto& dst = ins.operands[0];
    const auto& src = ins.operands[1];
    const unsigned bits = dst.width;
    if (dst.kind == OperandKind::Register) {
        if (src.kind == OperandKind::Immediate) {
            if (bits == 64) a.mov(rax, imm(src.immediate));
            else if (bits == 32) a.mov(rax.r32(), imm(static_cast<uint32_t>(src.immediate)));
            else a.mov(rax, imm(src.immediate & (bits == 16 ? 0xFFFFULL : 0xFFULL)));
        } else if (src.kind == OperandKind::Register) {
            EmitReadGuestReg(a, src.reg, rax, src.highByte);
        } else {
            EmitEffectiveAddress(a, ins, src, r10, r11);
            EmitCheckedLoad(a, r10, bits, rax);
        }
        EmitWriteGuestReg(a, dst.reg, bits, rax, dst.highByte);
        return true;
    }
    EmitEffectiveAddress(a, ins, dst, r10, r11);
    if (src.kind == OperandKind::Immediate) a.mov(rax, imm(src.immediate));
    else EmitReadGuestReg(a, src.reg, rax, src.highByte);
    EmitCheckedStore(a, r10, bits, rax);
    return true;
}

bool EmitAndn(Assembler& a, const DecodedInstruction& ins) {
    const auto& dst = ins.operands[0];
    const auto& first = ins.operands[1];
    const auto& second = ins.operands[2];
    const unsigned bits = dst.width;
    // ANDN is BMI1's destructive three-operand form: DEST = ~SRC1 & SRC2.
    // Materialize a memory SRC2 before any checked-load helper can clobber the
    // first source, matching the same rule used by EmitBinary.
    if (second.kind == OperandKind::Memory) {
        EmitEffectiveAddress(a, ins, second, r10, r11);
        EmitCheckedLoad(a, r10, bits, r13);
    } else {
        EmitReadGuestReg(a, second.reg, r13);
    }
    EmitReadGuestReg(a, first.reg, rax);
    a.not_(WidthReg(rax, bits));
    a.and_(WidthReg(rax, bits), WidthReg(r13, bits));
    // ANDN clears CF/OF and updates SF/ZF; PF/AF are architecturally undefined.
    SaveFlags(a, kLogicalFlags);
    EmitWriteGuestReg(a, dst.reg, bits, rax);
    return true;
}

bool EmitBinary(Assembler& a, const DecodedInstruction& ins) {
    const auto& dst = ins.operands[0];
    const auto& src = ins.operands[1];
    const unsigned bits = dst.width;
    const bool memoryDestination = dst.kind == OperandKind::Memory;

    // Checked loads run through a C++ helper that clobbers the host
    // caller-saved registers (including RAX). Materialize any memory source
    // first in the host callee-saved R13, then read the destination, so the
    // left operand cannot be replaced by the helper's return address before
    // CMP/ADD/SUB observes it. This is the exact pattern emitted for a stack
    // canary check (cmp rax, [rbp - 0x20]).
    bool sourceInR13 = false;
    if (src.kind == OperandKind::Memory) {
        EmitEffectiveAddress(a, ins, src, r10, r11);
        EmitCheckedLoad(a, r10, bits, r13);
        sourceInR13 = true;
    }

    if (memoryDestination) {
        EmitEffectiveAddress(a, ins, dst, r10, r11);
        EmitCheckedLoad(a, r10, bits, rax);
    } else {
        EmitReadGuestReg(a, dst.reg, rax, dst.highByte);
    }

    if (sourceInR13) {
        a.mov(rdx, r13);
    } else if (src.kind == OperandKind::Register) {
        EmitReadGuestReg(a, src.reg, rdx, src.highByte);
    } else {
        a.mov(rdx, imm(src.immediate));
    }

    const Gp lhs = WidthReg(rax, bits);
    const Gp rhs = WidthReg(rdx, bits);
    uint64_t flagMask = kArithmeticFlags;
    bool writes = true;
    switch (ins.opcode) {
    case GuestOpcode::Add: a.add(lhs, rhs); break;
    case GuestOpcode::Adc:
    case GuestOpcode::Sbb:
        // ADC/SBB consume the incoming guest carry. The host flags register is
        // not live between guest instructions, so restore CF from the managed
        // guest flag word before performing the arithmetic.
        a.mov(r8, ptr(r12, FlagsOffset()));
        a.bt(r8, imm(0));
        if (ins.opcode == GuestOpcode::Adc) a.adc(lhs, rhs);
        else a.sbb(lhs, rhs);
        break;
    case GuestOpcode::Sub: a.sub(lhs, rhs); break;
    case GuestOpcode::Cmp: a.cmp(lhs, rhs); writes = false; break;
    case GuestOpcode::Test: a.test(lhs, rhs); writes = false; flagMask = kLogicalFlags; break;
    case GuestOpcode::Xor: a.xor_(lhs, rhs); flagMask = kLogicalFlags; break;
    case GuestOpcode::And: a.and_(lhs, rhs); flagMask = kLogicalFlags; break;
    case GuestOpcode::Or: a.or_(lhs, rhs); flagMask = kLogicalFlags; break;
    default: return false;
    }
    // Guest flags are captured before any checked store, because the store
    // helper call clobbers host flags.
    SaveFlags(a, flagMask);
    if (!writes) return true;
    if (memoryDestination) {
        EmitEffectiveAddress(a, ins, dst, r10, r11);
        EmitCheckedStore(a, r10, bits, rax);
    } else {
        EmitWriteGuestReg(a, dst.reg, bits, rax, dst.highByte);
    }
    return true;
}

bool EmitImul(Assembler& a, const DecodedInstruction& ins) {
    const auto& dst = ins.operands[0];
    const unsigned bits = dst.width;
    if (ins.operandCount == 3) {
        const auto& src = ins.operands[1];
        if (src.kind == OperandKind::Memory) {
            EmitEffectiveAddress(a, ins, src, r10, r11);
            EmitCheckedLoad(a, r10, bits, rax);
        } else {
            EmitReadGuestReg(a, src.reg, rax);
        }
        // IMUL immediate forms encode imm8/imm32; truncating the decoded
        // value preserves the architectural bit pattern at every width.
        a.imul(WidthReg(rax, bits), WidthReg(rax, bits),
               imm(static_cast<int32_t>(ins.operands[2].immediate)));
    } else {
        const auto& src = ins.operands[1];
        bool sourceInR13 = false;
        if (src.kind == OperandKind::Memory) {
            EmitEffectiveAddress(a, ins, src, r10, r11);
            EmitCheckedLoad(a, r10, bits, r13);
            sourceInR13 = true;
        }
        EmitReadGuestReg(a, dst.reg, rax);
        if (sourceInR13) {
            a.mov(rdx, r13);
        } else if (src.kind == OperandKind::Register) {
            EmitReadGuestReg(a, src.reg, rdx);
        } else {
            a.mov(rdx, imm(src.immediate));
        }
        a.imul(WidthReg(rax, bits), WidthReg(rdx, bits));
    }
    EmitWriteGuestReg(a, dst.reg, bits, rax);
    SaveFlags(a, kFlagCF | kFlagOF);
    return true;
}

bool EmitUnary(Assembler& a, const DecodedInstruction& ins) {
    const auto& dst = ins.operands[0];
    const unsigned bits = dst.width;
    const bool memoryDestination = dst.kind == OperandKind::Memory;
    if (memoryDestination) {
        EmitEffectiveAddress(a, ins, dst, r10, r11);
        EmitCheckedLoad(a, r10, bits, rax);
    } else {
        EmitReadGuestReg(a, dst.reg, rax, dst.highByte);
    }
    const Gp value = WidthReg(rax, bits);
    switch (ins.opcode) {
    case GuestOpcode::Inc: a.inc(value); break;
    case GuestOpcode::Dec: a.dec(value); break;
    case GuestOpcode::Neg: a.neg(value); break;
    case GuestOpcode::Not: a.not_(value); break;
    default: return false;
    }
    if (ins.opcode == GuestOpcode::Not) {
        if (memoryDestination) {
            EmitEffectiveAddress(a, ins, dst, r10, r11);
            EmitCheckedStore(a, r10, bits, rax);
        } else {
            EmitWriteGuestReg(a, dst.reg, bits, rax, dst.highByte);
        }
        return true;
    }
    // INC/DEC preserve CF, matching the architectural flag contract.
    const uint64_t mask = ins.opcode == GuestOpcode::Inc || ins.opcode == GuestOpcode::Dec
        ? kArithmeticFlags & ~kFlagCF : kArithmeticFlags;
    SaveFlags(a, mask);
    if (memoryDestination) {
        EmitEffectiveAddress(a, ins, dst, r10, r11);
        EmitCheckedStore(a, r10, bits, rax);
    } else {
        EmitWriteGuestReg(a, dst.reg, bits, rax, dst.highByte);
    }
    return true;
}

bool EmitShift(Assembler& a, const DecodedInstruction& ins) {
    const auto& dst = ins.operands[0];
    const auto& count = ins.operands[1];
    const unsigned bits = dst.width;
    const bool memoryDestination = dst.kind == OperandKind::Memory;
    if (memoryDestination) {
        EmitEffectiveAddress(a, ins, dst, r10, r11);
        EmitCheckedLoad(a, r10, bits, rax);
    } else {
        EmitReadGuestReg(a, dst.reg, rax, dst.highByte);
    }
    const Gp value = WidthReg(rax, bits);
    if (count.kind == OperandKind::Immediate) {
        const unsigned amount = static_cast<unsigned>(count.immediate & 0xFF);
        if (ins.opcode == GuestOpcode::Shl) a.shl(value, imm(static_cast<int32_t>(amount)));
        else if (ins.opcode == GuestOpcode::Shr) a.shr(value, imm(static_cast<int32_t>(amount)));
        else a.sar(value, imm(static_cast<int32_t>(amount)));
    } else {
        EmitReadGuestReg(a, count.reg, rcx);
        if (ins.opcode == GuestOpcode::Shl) a.shl(value, cl);
        else if (ins.opcode == GuestOpcode::Shr) a.shr(value, cl);
        else a.sar(value, cl);
    }
    SaveFlags(a, kArithmeticFlags);
    if (memoryDestination) {
        EmitEffectiveAddress(a, ins, dst, r10, r11);
        EmitCheckedStore(a, r10, bits, rax);
    } else {
        EmitWriteGuestReg(a, dst.reg, bits, rax, dst.highByte);
    }
    return true;
}

void EmitLoadVectorSource(Assembler& a, const DecodedInstruction& ins,
                          const GuestOperand& src, unsigned memBits) {
    if (src.kind == OperandKind::Xmm) {
        a.movups(xmm1, ptr(r12, XmmOffset(src.reg)));
        return;
    }
    EmitEffectiveAddress(a, ins, src, r10, r11);
    if (memBits == 128) {
        EmitCheckedVectorLoad(a, r10);
        a.movups(xmm1, ptr(r12, VectorScratchOffset()));
    } else if (memBits == 64) {
        EmitCheckedLoad(a, r10, 64, rax);
        a.movq(xmm1, rax);
    } else {
        EmitCheckedLoad(a, r10, 32, rax);
        a.movd(xmm1, eax);
    }
}

bool EmitVectorMove(Assembler& a, const DecodedInstruction& ins) {
    const auto& dst = ins.operands[0];
    const auto& src = ins.operands[1];
    const bool wide = ins.opcode == GuestOpcode::Movaps || ins.opcode == GuestOpcode::Movups ||
        ins.opcode == GuestOpcode::Movdqa || ins.opcode == GuestOpcode::Movdqu ||
        ins.opcode == GuestOpcode::Movntdq || ins.opcode == GuestOpcode::Movntdqa;
    const bool aligned = ins.opcode == GuestOpcode::Movaps || ins.opcode == GuestOpcode::Movdqa ||
        ins.opcode == GuestOpcode::Movntdqa;
    const unsigned scalarBits = ins.opcode == GuestOpcode::Movss ||
        ins.opcode == GuestOpcode::Movd ? 32 : 64;
    if (dst.kind == OperandKind::Xmm) {
        if (src.kind == OperandKind::Xmm) {
            if (wide) {
                if (ins.opcode == GuestOpcode::Movaps || ins.opcode == GuestOpcode::Movdqa)
                    a.movaps(xmm0, xmm1);
                else
                    a.movups(xmm0, xmm1);
            } else if (ins.opcode == GuestOpcode::Movss) {
                a.movss(xmm0, xmm1);
            } else if (ins.opcode == GuestOpcode::Movsd) {
                a.movsd(xmm0, xmm1);
            } else {
                // MOVQ xmm, xmm reads the low 64 bits and zeroes the upper half.
                a.movq(xmm0, xmm1);
            }
        } else if (src.kind == OperandKind::Register) {
            EmitReadGuestReg(a, src.reg, rdx);
            if (src.width == 32) a.movd(xmm0, edx);
            else a.movq(xmm0, rdx);
        } else {
            EmitEffectiveAddress(a, ins, src, r10, r11);
            if (wide) {
                if (aligned) EmitAlignmentCheck(a, r10);
                EmitCheckedVectorLoad(a, r10);
                a.movups(xmm0, ptr(r12, VectorScratchOffset()));
            } else if (scalarBits == 32) {
                // Memory forms zero the upper lanes; MOVD-from-memory has the
                // same architectural result for a 32-bit scalar load.
                EmitCheckedLoad(a, r10, 32, rax);
                a.movd(xmm0, eax);
            } else {
                EmitCheckedLoad(a, r10, 64, rax);
                a.movq(xmm0, rax);
            }
        }
        a.movups(ptr(r12, XmmOffset(dst.reg)), xmm0);
        return true;
    }
    if (dst.kind == OperandKind::Register) {
        a.movups(xmm0, ptr(r12, XmmOffset(src.reg)));
        if (dst.width == 32) a.movd(edx, xmm0);
        else a.movq(rdx, xmm0);
        EmitWriteGuestReg(a, dst.reg, dst.width, rdx);
        return true;
    }
    // The alignment helper is a C++ call and may clobber XMM0. Check the
    // destination before loading the value, then recompute the address.
    if (wide && aligned) {
        EmitEffectiveAddress(a, ins, dst, r10, r11);
        EmitAlignmentCheck(a, r10);
    }
    EmitEffectiveAddress(a, ins, dst, r10, r11);
    a.movups(xmm0, ptr(r12, XmmOffset(src.reg)));
    if (wide) {
        EmitCheckedVectorStore(a, r10);
    } else if (scalarBits == 32) {
        a.movd(eax, xmm0);
        EmitCheckedStore(a, r10, 32, rax);
    } else {
        a.movq(rax, xmm0);
        EmitCheckedStore(a, r10, 64, rax);
    }
    return true;
}

/// Zeroes the architectural upper YMM state. VZEROUPPER preserves the low
/// 128 bits of each register; VZEROALL clears the complete vector file.
bool ExecuteVexZero(ExecutionState* state, const DecodedInstruction* ins) {
    if (ins->opcode == GuestOpcode::ZeroAll) {
        std::memset(state->ymm, 0, sizeof(state->ymm));
    } else {
        for (int i = 0; i < 16; ++i)
            std::memset(&state->ymm[i * 4 + 2], 0, 16);
    }
    state->rip += ins->length;
    return true;
}

void EmitVexLoadTo(Assembler& a, const DecodedInstruction& ins,
                   const GuestOperand& src, unsigned bits,
                   const Vec& xmmDst, const Vec& ymmDst, bool aligned = false) {
    if (src.kind == OperandKind::Xmm) {
        if (bits == 32) a.vmovss(xmmDst, ptr(r12, XmmOffset(src.reg)));
        else if (bits == 64) a.vmovsd(xmmDst, ptr(r12, XmmOffset(src.reg)));
        else a.vmovups(xmmDst, ptr(r12, XmmOffset(src.reg)));
        return;
    }
    if (src.kind == OperandKind::Ymm) {
        a.vmovups(ymmDst, ptr(r12, XmmOffset(src.reg)));
        return;
    }
    EmitEffectiveAddress(a, ins, src, r10, r11);
    if (aligned) EmitAlignmentCheck(a, r10, bits == 256 ? 0x1F : 0xF);
    if (bits == 256) {
        EmitCheckedVectorLoad256(a, r10);
        a.vmovups(ymmDst, ptr(r12, VectorScratchOffset()));
    } else if (bits == 128) {
        EmitCheckedVectorLoad(a, r10);
        a.vmovups(xmmDst, ptr(r12, VectorScratchOffset()));
    } else {
        EmitCheckedLoad(a, r10, bits, rax);
        if (bits == 64) a.vmovsd(xmmDst, ptr(r12, ScratchOffset()));
        else a.vmovss(xmmDst, ptr(r12, ScratchOffset()));
    }
}

/// Stores XMM0/YMM0 into the architectural vector register. VEX.128 writes
/// always clear the upper 128 bits; legacy SSE code never calls this path.
void EmitVexStoreVector(Assembler& a, uint8_t reg, uint16_t width) {
    if (width == 256) {
        a.vmovups(ptr(r12, XmmOffset(reg)), ymm0);
        return;
    }
    a.vmovups(ptr(r12, XmmOffset(reg)), xmm0);
    a.vpxor(xmm1, xmm1, xmm1);
    a.vmovups(ptr(r12, YmmUpperOffset(reg)), xmm1);
}

bool EmitVexMove(Assembler& a, const DecodedInstruction& ins, std::string& error) {
    if (!HostHasAvx()) {
        error = "VEX/AVX instructions require AVX on the host CPU";
        return false;
    }
    const auto& dst = ins.operands[0];
    const auto& src = ins.operands[1];
    const bool scalar = ins.opcode == GuestOpcode::Movss || ins.opcode == GuestOpcode::Movsd;
    const bool aligned = ins.opcode == GuestOpcode::Movaps || ins.opcode == GuestOpcode::Movdqa ||
        ins.opcode == GuestOpcode::Movntdqa;
    if (scalar) {
        const unsigned bits = ins.opcode == GuestOpcode::Movss ? 32u : 64u;
        if (dst.kind == OperandKind::Xmm) {
            if (ins.operandCount == 3) {
                const auto& src1 = ins.operands[1];
                const auto& src2 = ins.operands[2];
                if (src2.kind == OperandKind::Memory) {
                    // The checked load helper may clobber XMM0, so load the
                    // memory operand before the register operand.
                    EmitVexLoadTo(a, ins, src2, bits, xmm1, ymm1);
                    a.vmovups(xmm0, ptr(r12, XmmOffset(src1.reg)));
                } else {
                    a.vmovups(xmm0, ptr(r12, XmmOffset(src1.reg)));
                    EmitVexLoadTo(a, ins, src2, bits, xmm1, ymm1);
                }
                if (bits == 32) a.vmovss(xmm0, xmm0, xmm1);
                else a.vmovsd(xmm0, xmm0, xmm1);
            } else if (src.kind == OperandKind::Xmm) {
                if (bits == 32) a.vmovss(xmm0, ptr(r12, XmmOffset(src.reg)));
                else a.vmovsd(xmm0, ptr(r12, XmmOffset(src.reg)));
            } else {
                EmitVexLoadTo(a, ins, src, bits, xmm0, ymm0);
            }
            EmitVexStoreVector(a, dst.reg, 128);
            return true;
        }
        a.vmovups(xmm0, ptr(r12, XmmOffset(src.reg)));
        EmitEffectiveAddress(a, ins, dst, r10, r11);
        if (bits == 32) {
            a.vmovd(eax, xmm0);
            EmitCheckedStore(a, r10, 32, rax);
        } else {
            a.vmovq(rax, xmm0);
            EmitCheckedStore(a, r10, 64, rax);
        }
        return true;
    }
    if (dst.kind == OperandKind::Xmm || dst.kind == OperandKind::Ymm) {
        const uint16_t width = dst.width;
        EmitVexLoadTo(a, ins, src, width, xmm0, ymm0, aligned);
        EmitVexStoreVector(a, dst.reg, width);
        return true;
    }
    const uint16_t width = ins.vectorWidth;
    // The alignment helper is a C++ call and may clobber XMM0/YMM0. Check the
    // destination before loading the value, then recompute the address for the
    // store because a memory source load also uses R10/R11.
    if (aligned) {
        EmitEffectiveAddress(a, ins, dst, r10, r11);
        EmitAlignmentCheck(a, r10, width == 256 ? 0x1F : 0xF);
    }
    EmitVexLoadTo(a, ins, src, width, xmm0, ymm0);
    EmitEffectiveAddress(a, ins, dst, r10, r11);
    if (width == 256) EmitCheckedVectorStore256(a, r10);
    else EmitCheckedVectorStore(a, r10);
    return true;
}

bool EmitVexAlu(Assembler& a, const DecodedInstruction& ins, std::string& error) {
    if (!HostHasAvx()) {
        error = "VEX/AVX instructions require AVX on the host CPU";
        return false;
    }
    const auto& dst = ins.operands[0];
    const auto& src1 = ins.operands[1];
    const auto& src2 = ins.operands[2];
    // Zydis reports the scalar element width for some VEX scalar register
    // forms; the register file operation itself still touches the low XMM.
    const uint16_t width = ins.vectorScalar && dst.width != 128 && dst.width != 256
        ? 128 : dst.width;
    const unsigned memBits = ins.vectorScalar
        ? (ins.vectorDouble ? 64u : 32u) : width;
    const bool integer = ins.opcode == GuestOpcode::VectorLogic ||
        ins.opcode == GuestOpcode::PackedAdd || ins.opcode == GuestOpcode::PackedSub ||
        ins.opcode == GuestOpcode::Pmulld || ins.opcode == GuestOpcode::Pshufb ||
        ins.opcode == GuestOpcode::Pshufd;
    if (width == 256 && integer && !HostHasAvx2()) {
        error = "256-bit VEX integer instructions require AVX2 on the host CPU";
        return false;
    }
    if ((ins.opcode == GuestOpcode::Pmulld || ins.opcode == GuestOpcode::Pshufb) &&
        !HostHasSse41()) {
        error = "PSHUFB/PMULLD require SSE4.1/SSSE3 on the host CPU";
        return false;
    }
    const Vec v0 = width == 256 ? Vec::make_ymm(0) : Vec::make_xmm(0);
    const Vec v1 = width == 256 ? Vec::make_ymm(1) : Vec::make_xmm(1);
    if (ins.opcode == GuestOpcode::Roundps || ins.opcode == GuestOpcode::Roundpd) {
        EmitVexLoadTo(a, ins, src1, width, xmm0, ymm0);
        const int32_t control = static_cast<int32_t>(ins.operands[2].immediate & 0xFF);
        if (ins.opcode == GuestOpcode::Roundps) a.vroundps(v0, v0, imm(control));
        else a.vroundpd(v0, v0, imm(control));
        EmitVexStoreVector(a, dst.reg, width);
        return true;
    }
    if (ins.opcode == GuestOpcode::VectorShift) {
        if (width == 256 && !HostHasAvx2()) {
            error = "256-bit packed shifts require AVX2 on the host CPU";
            return false;
        }
        EmitVexLoadTo(a, ins, src1, width, xmm0, ymm0);
        const uint8_t count = static_cast<uint8_t>(ins.operands[2].immediate & 0xFF);
        if (ins.vectorShiftBytes) {
            if (width != 128) {
                error = "VPSLLDQ/VPSRLDQ require a VEX.128 XMM destination";
                return false;
            }
            if (ins.vectorShiftLeft) a.vpslldq(v0, v0, imm(count));
            else a.vpsrldq(v0, v0, imm(count));
        } else if (ins.vectorShiftLeft) {
            if (ins.vectorElementBits == 16) a.vpsllw(v0, v0, imm(count));
            else if (ins.vectorElementBits == 32) a.vpslld(v0, v0, imm(count));
            else a.vpsllq(v0, v0, imm(count));
        } else if (ins.vectorShiftArithmetic) {
            if (ins.vectorElementBits == 16) a.vpsraw(v0, v0, imm(count));
            else a.vpsrad(v0, v0, imm(count));
        } else {
            if (ins.vectorElementBits == 16) a.vpsrlw(v0, v0, imm(count));
            else if (ins.vectorElementBits == 32) a.vpsrld(v0, v0, imm(count));
            else a.vpsrlq(v0, v0, imm(count));
        }
        EmitVexStoreVector(a, dst.reg, width);
        return true;
    }
    // Packed reciprocal/square-root are two-operand instructions: the
    // destination must not be read as a merge source.
    if (ins.opcode == GuestOpcode::VectorRcpSqrt && ins.operandCount == 2) {
        EmitVexLoadTo(a, ins, src1, width, xmm0, ymm0);
        if (ins.vectorRsqrt) a.vrsqrtps(v0, v0);
        else a.vrcpps(v0, v0);
        EmitVexStoreVector(a, dst.reg, width);
        return true;
    }
    // A checked memory load runs through a C++ helper that may clobber the
    // caller-saved XMM/YMM registers. Load the memory operand first so the
    // register operand is not destroyed before the ALU operation.
    const bool src1Memory = src1.kind == OperandKind::Memory;
    const bool src2Memory = src2.kind == OperandKind::Memory;
    if (src1Memory && src2Memory) {
        error = "VEX ALU forms with two memory operands are not supported";
        return false;
    }
    if (ins.opcode == GuestOpcode::Pshufd) {
        EmitVexLoadTo(a, ins, src1, width, xmm0, ymm0);
    } else if (src2Memory) {
        EmitVexLoadTo(a, ins, src2, memBits, xmm1, ymm1);
        EmitVexLoadTo(a, ins, src1, width, xmm0, ymm0);
    } else {
        EmitVexLoadTo(a, ins, src1, width, xmm0, ymm0);
        EmitVexLoadTo(a, ins, src2, memBits, xmm1, ymm1);
    }
    switch (ins.opcode) {
    case GuestOpcode::VectorLogic:
        switch (ins.vectorLogic) {
        case VectorLogicOp::Xor: a.vpxor(v0, v0, v1); break;
        case VectorLogicOp::And: a.vpand(v0, v0, v1); break;
        case VectorLogicOp::Or: a.vpor(v0, v0, v1); break;
        case VectorLogicOp::AndNot: a.vpandn(v0, v0, v1); break;
        }
        break;
    case GuestOpcode::VectorAdd:
        if (ins.vectorScalar) {
            if (ins.vectorDouble) a.vaddsd(v0, v0, v1); else a.vaddss(v0, v0, v1);
        } else if (ins.vectorDouble) a.vaddpd(v0, v0, v1); else a.vaddps(v0, v0, v1);
        break;
    case GuestOpcode::VectorSub:
        if (ins.vectorScalar) {
            if (ins.vectorDouble) a.vsubsd(v0, v0, v1); else a.vsubss(v0, v0, v1);
        } else if (ins.vectorDouble) a.vsubpd(v0, v0, v1); else a.vsubps(v0, v0, v1);
        break;
    case GuestOpcode::VectorMul:
        if (ins.vectorScalar) {
            if (ins.vectorDouble) a.vmulsd(v0, v0, v1); else a.vmulss(v0, v0, v1);
        } else if (ins.vectorDouble) a.vmulpd(v0, v0, v1); else a.vmulps(v0, v0, v1);
        break;
    case GuestOpcode::VectorRcpSqrt:
        if (ins.vectorSqrt) {
            if (!ins.vectorScalar) {
                error = "VSQRTSS requires a scalar three-operand VEX encoding";
                return false;
            }
            a.vsqrtss(v0, v0, v1);
        } else if (!ins.vectorScalar) {
            if (ins.vectorRsqrt) a.vrsqrtps(v0, v0);
            else a.vrcpps(v0, v0);
        } else if (ins.vectorRsqrt) {
            a.vrsqrtss(v0, v0, v1);
        } else {
            a.vrcpss(v0, v0, v1);
        }
        break;
    case GuestOpcode::VectorFma: {
        if (!HostHasFma()) {
            error = "FMA3 instructions require FMA on the host CPU";
            return false;
        }
        // FMA uses the destination as an input. Load it after the two source
        // operands because a checked memory load calls a C++ helper.
        const Vec v2 = width == 256 ? Vec::make_ymm(2) : Vec::make_xmm(2);
        EmitVexLoadTo(a, ins, dst, width, xmm2, ymm2);
        const unsigned order = ins.fmaOrder > 2 ? 2 : ins.fmaOrder;
        if (ins.fmaNegate) {
            if (ins.fmaSubtract) {
                if (order == 0) LAYRA_EMIT_FMA(vfnmsub132);
                else if (order == 1) LAYRA_EMIT_FMA(vfnmsub213);
                else LAYRA_EMIT_FMA(vfnmsub231);
            } else {
                if (order == 0) LAYRA_EMIT_FMA(vfnmadd132);
                else if (order == 1) LAYRA_EMIT_FMA(vfnmadd213);
                else LAYRA_EMIT_FMA(vfnmadd231);
            }
        } else if (ins.fmaSubtract) {
            if (order == 0) LAYRA_EMIT_FMA(vfmsub132);
            else if (order == 1) LAYRA_EMIT_FMA(vfmsub213);
            else LAYRA_EMIT_FMA(vfmsub231);
        } else {
            if (order == 0) LAYRA_EMIT_FMA(vfmadd132);
            else if (order == 1) LAYRA_EMIT_FMA(vfmadd213);
            else LAYRA_EMIT_FMA(vfmadd231);
        }
        a.vmovups(ptr(r12, XmmOffset(dst.reg)), v2);
        if (width != 256) {
            a.vpxor(xmm1, xmm1, xmm1);
            a.vmovups(ptr(r12, YmmUpperOffset(dst.reg)), xmm1);
        }
        return true;
    }
    case GuestOpcode::VectorDiv:
        if (ins.vectorScalar) {
            if (ins.vectorDouble) a.vdivsd(v0, v0, v1); else a.vdivss(v0, v0, v1);
        } else if (ins.vectorDouble) a.vdivpd(v0, v0, v1); else a.vdivps(v0, v0, v1);
        break;
    case GuestOpcode::VectorMin:
        if (ins.vectorScalar) {
            if (ins.vectorDouble) a.vminsd(v0, v0, v1); else a.vminss(v0, v0, v1);
        } else if (ins.vectorDouble) a.vminpd(v0, v0, v1); else a.vminps(v0, v0, v1);
        break;
    case GuestOpcode::VectorMax:
        if (ins.vectorScalar) {
            if (ins.vectorDouble) a.vmaxsd(v0, v0, v1); else a.vmaxss(v0, v0, v1);
        } else if (ins.vectorDouble) a.vmaxpd(v0, v0, v1); else a.vmaxps(v0, v0, v1);
        break;
    case GuestOpcode::PackedAdd:
        switch (ins.vectorElementBits) {
        case 8: a.vpaddb(v0, v0, v1); break;
        case 16: a.vpaddw(v0, v0, v1); break;
        case 32: a.vpaddd(v0, v0, v1); break;
        default: a.vpaddq(v0, v0, v1); break;
        }
        break;
    case GuestOpcode::PackedSub:
        switch (ins.vectorElementBits) {
        case 8: a.vpsubb(v0, v0, v1); break;
        case 16: a.vpsubw(v0, v0, v1); break;
        case 32: a.vpsubd(v0, v0, v1); break;
        default: a.vpsubq(v0, v0, v1); break;
        }
        break;
    case GuestOpcode::PackedCompare:
        if (ins.vectorGreater) {
            if (ins.vectorElementBits == 8) a.vpcmpgtb(v0, v0, v1);
            else if (ins.vectorElementBits == 16) a.vpcmpgtw(v0, v0, v1);
            else a.vpcmpgtd(v0, v0, v1);
        } else {
            if (ins.vectorElementBits == 8) a.vpcmpeqb(v0, v0, v1);
            else if (ins.vectorElementBits == 16) a.vpcmpeqw(v0, v0, v1);
            else a.vpcmpeqd(v0, v0, v1);
        }
        break;
    case GuestOpcode::Pmulld: a.vpmulld(v0, v0, v1); break;
    case GuestOpcode::Pshufb: a.vpshufb(v0, v0, v1); break;
    case GuestOpcode::Pshufd:
        a.vpshufd(v0, v0, imm(static_cast<int32_t>(ins.operands[2].immediate & 0xFF)));
        break;
    default:
        return false;
    }
    EmitVexStoreVector(a, dst.reg, width);
    return true;
}

bool EmitVexBroadcast(Assembler& a, const DecodedInstruction& ins, std::string& error) {
    const auto& dst = ins.operands[0];
    const auto& src = ins.operands[1];
    const Vec v0 = dst.width == 256 ? Vec::make_ymm(0) : Vec::make_xmm(0);
    if (src.kind == OperandKind::Xmm) {
        // AVX2 register-source form; the AVX memory form cannot encode it.
        if (!HostHasAvx2()) {
            error = "register-source VBROADCASTSS requires AVX2 on the host CPU";
            return false;
        }
        a.movups(xmm1, ptr(r12, XmmOffset(src.reg)));
        a.vbroadcastss(v0, xmm1);
        EmitVexStoreVector(a, dst.reg, dst.width);
        return true;
    }
    if (!HostHasAvx()) {
        error = "VBROADCASTSS requires AVX on the host CPU";
        return false;
    }
    EmitEffectiveAddress(a, ins, src, r10, r11);
    EmitCheckedLoad(a, r10, 32, rax);
    a.vbroadcastss(v0, ptr(r12, ScratchOffset()));
    EmitVexStoreVector(a, dst.reg, dst.width);
    return true;
}

/// MOVHPS/MOVLPS (and their VEX forms) read or write one 64-bit lane of an
/// XMM register. Implemented directly on the guest vector file so a 64-bit
/// memory operand never turns into a spurious 128-bit access at a page edge.
bool ExecuteHalfMove(ExecutionState* state, const DecodedInstruction* ins) {
    const auto& dst = ins->operands[0];
    const bool high = ins->opcode == GuestOpcode::Movhps;
    const bool vex = ins->vex && ins->operandCount == 3;
    if (dst.kind == OperandKind::Xmm) {
        uint64_t low = 0, highValue = 0;
        const uint8_t mergeReg = vex ? ins->operands[1].reg : dst.reg;
        std::memcpy(&low, reinterpret_cast<const uint8_t*>(&state->ymm[mergeReg * 4]), 8);
        std::memcpy(&highValue,
                    reinterpret_cast<const uint8_t*>(&state->ymm[mergeReg * 4]) + 8, 8);
        const auto& memory = vex ? ins->operands[2] : ins->operands[1];
        const uint64_t address = CalculateEffectiveAddress(state, ins, memory, true);
        if (!LoadGuestValue(state, address, 64)) return false;
        if (high) highValue = state->scratch;
        else low = state->scratch;
        std::memcpy(reinterpret_cast<uint8_t*>(&state->ymm[dst.reg * 4]), &low, 8);
        std::memcpy(reinterpret_cast<uint8_t*>(&state->ymm[dst.reg * 4]) + 8,
                    &highValue, 8);
        state->ymm[dst.reg * 4 + 1] = 0;
        state->ymm[dst.reg * 4 + 2] = 0;
        state->ymm[dst.reg * 4 + 3] = 0;
    } else {
        const auto& src = ins->operands[1];
        uint64_t value = 0;
        std::memcpy(&value,
                    reinterpret_cast<const uint8_t*>(&state->ymm[src.reg * 4]) + (high ? 8 : 0), 8);
        const uint64_t address = CalculateEffectiveAddress(state, ins, dst, true);
        if (!StoreGuestValue(state, address, 64, value)) return false;
    }
    state->rip = ins->nextAddress;
    return true;
}

bool ExecuteLaneShuffleMove(ExecutionState* state, const DecodedInstruction* ins) {
    const auto& dst = ins->operands[0];
    bool lowFromSecond = ins->opcode == GuestOpcode::Movhlps;
    uint64_t low = 0, high = 0;
    if (ins->vex && ins->operandCount == 3) {
        const auto& first = ins->operands[1];
        const auto& second = ins->operands[2];
        std::memcpy(&low, reinterpret_cast<const uint8_t*>(&state->ymm[first.reg * 4]), 8);
        std::memcpy(&high, reinterpret_cast<const uint8_t*>(&state->ymm[second.reg * 4]), 8);
        if (lowFromSecond) {
            std::memcpy(&low,
                        reinterpret_cast<const uint8_t*>(&state->ymm[second.reg * 4]) + 8, 8);
            std::memcpy(&high,
                        reinterpret_cast<const uint8_t*>(&state->ymm[first.reg * 4]) + 8, 8);
        }
    } else {
        const auto& source = ins->operands[1];
        std::memcpy(&low, reinterpret_cast<const uint8_t*>(&state->ymm[dst.reg * 4]), 8);
        std::memcpy(&high, reinterpret_cast<const uint8_t*>(&state->ymm[dst.reg * 4]) + 8, 8);
        if (lowFromSecond) {
            std::memcpy(&low,
                        reinterpret_cast<const uint8_t*>(&state->ymm[source.reg * 4]) + 8, 8);
        } else {
            std::memcpy(&high,
                        reinterpret_cast<const uint8_t*>(&state->ymm[source.reg * 4]), 8);
        }
    }
    std::memcpy(reinterpret_cast<uint8_t*>(&state->ymm[dst.reg * 4]), &low, 8);
    std::memcpy(reinterpret_cast<uint8_t*>(&state->ymm[dst.reg * 4]) + 8, &high, 8);
    state->ymm[dst.reg * 4 + 1] = 0;
    state->ymm[dst.reg * 4 + 2] = 0;
    state->ymm[dst.reg * 4 + 3] = 0;
    state->rip = ins->nextAddress;
    return true;
}

bool EmitVectorAlu(Assembler& a, const DecodedInstruction& ins) {
    const auto& dst = ins.operands[0];
    const auto& src = ins.operands[1];
    const unsigned memBits = ins.vectorScalar ? (ins.vectorDouble ? 64u : 32u) : 128u;
    EmitLoadVectorSource(a, ins, src, memBits);
    a.movups(xmm0, ptr(r12, XmmOffset(dst.reg)));
    switch (ins.opcode) {
    case GuestOpcode::VectorLogic:
        switch (ins.vectorLogic) {
        case VectorLogicOp::Xor: a.xorps(xmm0, xmm1); break;
        case VectorLogicOp::And: a.andps(xmm0, xmm1); break;
        case VectorLogicOp::Or: a.orps(xmm0, xmm1); break;
        case VectorLogicOp::AndNot: a.andnps(xmm0, xmm1); break;
        }
        break;
    case GuestOpcode::VectorAdd:
        if (ins.vectorScalar) {
            if (ins.vectorDouble) a.addsd(xmm0, xmm1); else a.addss(xmm0, xmm1);
        } else if (ins.vectorDouble) a.addpd(xmm0, xmm1); else a.addps(xmm0, xmm1);
        break;
    case GuestOpcode::VectorSub:
        if (ins.vectorScalar) {
            if (ins.vectorDouble) a.subsd(xmm0, xmm1); else a.subss(xmm0, xmm1);
        } else if (ins.vectorDouble) a.subpd(xmm0, xmm1); else a.subps(xmm0, xmm1);
        break;
    case GuestOpcode::VectorMul:
        if (ins.vectorScalar) {
            if (ins.vectorDouble) a.mulsd(xmm0, xmm1); else a.mulss(xmm0, xmm1);
        } else if (ins.vectorDouble) a.mulpd(xmm0, xmm1); else a.mulps(xmm0, xmm1);
        break;
    case GuestOpcode::VectorDiv:
        if (ins.vectorScalar) {
            if (ins.vectorDouble) a.divsd(xmm0, xmm1); else a.divss(xmm0, xmm1);
        } else if (ins.vectorDouble) a.divpd(xmm0, xmm1); else a.divps(xmm0, xmm1);
        break;
    case GuestOpcode::VectorMin:
        if (ins.vectorScalar) {
            if (ins.vectorDouble) a.minsd(xmm0, xmm1); else a.minss(xmm0, xmm1);
        } else if (ins.vectorDouble) a.minpd(xmm0, xmm1); else a.minps(xmm0, xmm1);
        break;
    case GuestOpcode::VectorMax:
        if (ins.vectorScalar) {
            if (ins.vectorDouble) a.maxsd(xmm0, xmm1); else a.maxss(xmm0, xmm1);
        } else if (ins.vectorDouble) a.maxpd(xmm0, xmm1); else a.maxps(xmm0, xmm1);
        break;
    case GuestOpcode::PackedAdd:
        switch (ins.vectorElementBits) {
        case 8: a.paddb(xmm0, xmm1); break;
        case 16: a.paddw(xmm0, xmm1); break;
        case 32: a.paddd(xmm0, xmm1); break;
        default: a.paddq(xmm0, xmm1); break;
        }
        break;
    case GuestOpcode::PackedSub:
        switch (ins.vectorElementBits) {
        case 8: a.psubb(xmm0, xmm1); break;
        case 16: a.psubw(xmm0, xmm1); break;
        case 32: a.psubd(xmm0, xmm1); break;
        default: a.psubq(xmm0, xmm1); break;
        }
        break;
    case GuestOpcode::PackedCompare:
        if (ins.vectorGreater) {
            if (ins.vectorElementBits == 8) a.pcmpgtb(xmm0, xmm1);
            else if (ins.vectorElementBits == 16) a.pcmpgtw(xmm0, xmm1);
            else a.pcmpgtd(xmm0, xmm1);
        } else {
            if (ins.vectorElementBits == 8) a.pcmpeqb(xmm0, xmm1);
            else if (ins.vectorElementBits == 16) a.pcmpeqw(xmm0, xmm1);
            else a.pcmpeqd(xmm0, xmm1);
        }
        break;
    default:
        return false;
    }
    a.movups(ptr(r12, XmmOffset(dst.reg)), xmm0);
    return true;
}

bool EmitVectorCompare(Assembler& a, const DecodedInstruction& ins) {
    const auto& dst = ins.operands[0];
    const auto& src = ins.operands[1];
    EmitLoadVectorSource(a, ins, src, ins.vectorDouble ? 64u : 32u);
    a.movups(xmm0, ptr(r12, XmmOffset(dst.reg)));
    if (ins.vectorDouble) {
        if (ins.vectorOrdered) a.comisd(xmm0, xmm1); else a.ucomisd(xmm0, xmm1);
    } else if (ins.vectorOrdered) {
        a.comiss(xmm0, xmm1);
    } else {
        a.ucomiss(xmm0, xmm1);
    }
    ReplaceFlags(a, kFlagCF | kFlagPF | kFlagZF | kFlagOF | kFlagSF | kFlagAF);
    return true;
}

bool EmitVectorConvert(Assembler& a, const DecodedInstruction& ins, std::string& error) {
    if (ins.vex && !HostHasAvx()) {
        error = "VEX/AVX instructions require AVX on the host CPU";
        return false;
    }
    const auto& dst = ins.operands[0];
    const auto& src = ins.operands[1];
    switch (ins.opcode) {
    case GuestOpcode::Cvtsi2ss:
    case GuestOpcode::Cvtsi2sd: {
        const auto& source = ins.vex && ins.operandCount == 3 ? ins.operands[2] : src;
        if (source.kind == OperandKind::Memory) {
            EmitEffectiveAddress(a, ins, source, r10, r11);
            EmitCheckedLoad(a, r10, source.width, rdx);
        } else {
            EmitReadGuestReg(a, source.reg, rdx);
        }
        // VEX carries an explicit merge source in vvvv; the legacy form uses
        // the destination's previous low lane and preserves the rest.
        const uint8_t mergeReg = ins.vex && ins.operandCount == 3
            ? ins.operands[1].reg : dst.reg;
        a.movups(xmm0, ptr(r12, XmmOffset(mergeReg)));
        if (ins.opcode == GuestOpcode::Cvtsi2ss) {
            if (source.width == 32) a.cvtsi2ss(xmm0, edx); else a.cvtsi2ss(xmm0, rdx);
        } else if (source.width == 32) {
            a.cvtsi2sd(xmm0, edx);
        } else {
            a.cvtsi2sd(xmm0, rdx);
        }
        a.movups(ptr(r12, XmmOffset(dst.reg)), xmm0);
        return true;
    }
    case GuestOpcode::Cvttss2si:
    case GuestOpcode::Cvttsd2si:
    case GuestOpcode::Cvtss2si:
    case GuestOpcode::Cvtsd2si: {
        const bool single = ins.opcode == GuestOpcode::Cvttss2si ||
            ins.opcode == GuestOpcode::Cvtss2si;
        const bool truncate = ins.opcode == GuestOpcode::Cvttss2si ||
            ins.opcode == GuestOpcode::Cvttsd2si;
        EmitLoadVectorSource(a, ins, src, single ? 32u : 64u);
        // The active host MXCSR carries the guest rounding mode, so the
        // rounding forms use the host conversion directly. VEX destinations
        // are GPRs, so no vector register state needs an upper-half clear.
        if (dst.width == 32) {
            if (truncate) {
                if (single) a.cvttss2si(eax, xmm1);
                else a.cvttsd2si(eax, xmm1);
            } else if (single) {
                a.cvtss2si(eax, xmm1);
            } else {
                a.cvtsd2si(eax, xmm1);
            }
        } else if (truncate) {
            if (single) a.cvttss2si(rax, xmm1);
            else a.cvttsd2si(rax, xmm1);
        } else if (single) {
            a.cvtss2si(rax, xmm1);
        } else {
            a.cvtsd2si(rax, xmm1);
        }
        EmitWriteGuestReg(a, dst.reg, dst.width, rax);
        return true;
    }
    case GuestOpcode::Cvtss2sd:
    case GuestOpcode::Cvtsd2ss: {
        const bool singleToDouble = ins.opcode == GuestOpcode::Cvtss2sd;
        if (ins.vex) {
            const auto& src1 = ins.operands[1];
            const auto& src2 = ins.operands[2];
            // Load the scalar source before src1: a checked memory load calls a
            // C++ helper that can clobber caller-saved XMM0. The host VEX
            // conversion keeps src1's bits above the converted lane and clears
            // the upper 128 bits of the destination.
            EmitVexLoadTo(a, ins, src2, singleToDouble ? 32u : 64u, xmm1, ymm1);
            a.vmovups(xmm0, ptr(r12, XmmOffset(src1.reg)));
            if (singleToDouble) a.vcvtss2sd(xmm0, xmm0, xmm1);
            else a.vcvtsd2ss(xmm0, xmm0, xmm1);
            EmitVexStoreVector(a, dst.reg, 128);
            return true;
        }
        EmitLoadVectorSource(a, ins, src, singleToDouble ? 32u : 64u);
        a.movups(xmm0, ptr(r12, XmmOffset(dst.reg)));
        if (singleToDouble) a.cvtss2sd(xmm0, xmm1);
        else a.cvtsd2ss(xmm0, xmm1);
        a.movups(ptr(r12, XmmOffset(dst.reg)), xmm0);
        return true;
    }
    case GuestOpcode::Cvtdq2ps:
    case GuestOpcode::Cvttps2dq:
    case GuestOpcode::Cvtps2dq:
        if (ins.vex) {
            const uint16_t width = dst.width;
            const bool wide = width == 256;
            EmitVexLoadTo(a, ins, src, width, xmm0, ymm0);
            if (ins.opcode == GuestOpcode::Cvtdq2ps) {
                if (wide) a.vcvtdq2ps(ymm0, ymm0);
                else a.vcvtdq2ps(xmm0, xmm0);
            } else if (ins.opcode == GuestOpcode::Cvttps2dq) {
                if (wide) a.vcvttps2dq(ymm0, ymm0);
                else a.vcvttps2dq(xmm0, xmm0);
            } else if (wide) {
                a.vcvtps2dq(ymm0, ymm0);
            } else {
                a.vcvtps2dq(xmm0, xmm0);
            }
            EmitVexStoreVector(a, dst.reg, width);
            return true;
        }
        EmitLoadVectorSource(a, ins, src, 128);
        if (ins.opcode == GuestOpcode::Cvtdq2ps) a.cvtdq2ps(xmm0, xmm1);
        else if (ins.opcode == GuestOpcode::Cvttps2dq) a.cvttps2dq(xmm0, xmm1);
        else a.cvtps2dq(xmm0, xmm1);
        a.movups(ptr(r12, XmmOffset(dst.reg)), xmm0);
        return true;
    case GuestOpcode::Cvtps2pd:
        if (ins.vex) {
            // VCVTPS2PD xmm1, xmm2/m64 converts two floats to two doubles;
            // the VEX.256 form converts four floats from xmm2/m128 to YMM.
            const unsigned sourceBits = dst.width == 256 ? 128u : 64u;
            EmitVexLoadTo(a, ins, src, sourceBits, xmm1, ymm1);
            if (dst.width == 256) a.vcvtps2pd(ymm0, xmm1);
            else a.vcvtps2pd(xmm0, xmm1);
            EmitVexStoreVector(a, dst.reg, dst.width);
            return true;
        }
        EmitLoadVectorSource(a, ins, src, 64);
        a.cvtps2pd(xmm0, xmm1);
        a.movups(ptr(r12, XmmOffset(dst.reg)), xmm0);
        return true;
    case GuestOpcode::Cvtpd2ps:
        if (ins.vex) {
            // VCVTPD2PS xmm1, xmm2/m128 converts two doubles into the low 64
            // bits and clears the rest of XMM1. VEX.256.66.0F 5A keeps an XMM
            // destination: ymm2/m256 supplies four doubles and the four floats
            // land in the low 128 bits, with bits 128..255 of YMM1 cleared.
            const bool source256 = src.kind == OperandKind::Ymm ||
                (src.kind == OperandKind::Memory && src.width == 256);
            EmitVexLoadTo(a, ins, src, source256 ? 256u : 128u, xmm1, ymm1);
            if (source256) a.vcvtpd2ps(xmm0, ymm1);
            else a.vcvtpd2ps(xmm0, xmm1);
            EmitVexStoreVector(a, dst.reg, 128);
            return true;
        }
        EmitLoadVectorSource(a, ins, src, 128);
        a.cvtpd2ps(xmm0, xmm1);
        a.movups(ptr(r12, XmmOffset(dst.reg)), xmm0);
        return true;
    default:
        return false;
    }
}

bool EmitMxcsr(Assembler& a, const DecodedInstruction& ins) {
    const auto& operand = ins.operands[0];
    EmitEffectiveAddress(a, ins, operand, r10, r11);
    if (ins.opcode == GuestOpcode::Ldmxcsr) {
        EmitCheckedLoad(a, r10, 32, rax);
        a.mov(ptr(r12, MxcsrOffset()), eax);
        EmitLoadActiveMxcsr(a);
        return true;
    }
    a.stmxcsr(ptr(r12, MxcsrOffset()));
    a.mov(eax, ptr(r12, MxcsrOffset()));
    EmitCheckedStore(a, r10, 32, rax);
    return true;
}

bool EmitCmov(Assembler& a, const DecodedInstruction& ins) {
    const auto& dst = ins.operands[0];
    const auto& src = ins.operands[1];
    const unsigned bits = dst.width;
    // Checked loads clobber caller-saved host registers, so load a memory
    // source into callee-saved R13 first. Materialize the condition into R14,
    // which is also callee-saved, and only then read the destination.
    bool sourceInR13 = false;
    if (src.kind == OperandKind::Memory) {
        EmitEffectiveAddress(a, ins, src, r10, r11);
        EmitCheckedLoad(a, r10, bits, r13);
        sourceInR13 = true;
    }
    EmitCondition(a, ins.condition);
    a.mov(r14.r8(), al);
    EmitReadGuestReg(a, dst.reg, rax);
    if (sourceInR13) {
        a.mov(rdx, r13);
    } else {
        EmitReadGuestReg(a, src.reg, rdx);
    }
    a.test(r14.r8(), r14.r8());
    a.cmovnz(WidthReg(rax, bits), WidthReg(rdx, bits));
    EmitWriteGuestReg(a, dst.reg, bits, rax);
    return true;
}

bool EmitMulDiv(Assembler& a, const DecodedInstruction& ins, std::string& error) {
    (void)error;
    const auto& src = ins.operands[0];
    const unsigned bits = src.width;
    if (ins.opcode == GuestOpcode::Div || ins.opcode == GuestOpcode::Idiv) {
        EmitCheckedHelper(a, &ExecuteDivide, ins);
        return true;
    }
    // Materialize a memory source before reading guest RAX. The checked-load
    // helper clobbers caller-saved host registers, including RAX, so reading
    // the multiplicand first would multiply the helper's return address.
    bool sourceInR13 = false;
    if (src.kind == OperandKind::Memory) {
        EmitEffectiveAddress(a, ins, src, r10, r11);
        EmitCheckedLoad(a, r10, bits, r13);
        sourceInR13 = true;
    }
    EmitReadGuestReg(a, 0, rax);
    if (sourceInR13) a.mov(rdx, r13);
    else EmitReadGuestReg(a, src.reg, rdx);
    if (ins.opcode == GuestOpcode::Mul) a.mul(WidthReg(rdx, bits));
    else a.imul(WidthReg(rdx, bits));
    if (bits == 8) {
        EmitWriteGuestReg(a, 0, 16, rax);
    } else {
        EmitWriteGuestReg(a, 0, bits, rax);
        EmitWriteGuestReg(a, 2, bits, rdx);
    }
    SaveFlags(a, kFlagCF | kFlagOF);
    return true;
}

bool EmitBitCount(Assembler& a, const DecodedInstruction& ins, std::string& error) {
    const auto& dst = ins.operands[0];
    const auto& src = ins.operands[1];
    const unsigned bits = dst.width;
    if (ins.opcode == GuestOpcode::Popcnt && !HostHasPopcnt()) {
        error = "POPCNT is not supported by this host CPU";
        return false;
    }
    if (ins.opcode == GuestOpcode::Lzcnt && !HostHasLzcnt()) {
        error = "LZCNT is not supported by this host CPU";
        return false;
    }
    if (ins.opcode == GuestOpcode::Tzcnt && !HostHasBmi1()) {
        error = "TZCNT is not supported by this host CPU";
        return false;
    }
    if (src.kind == OperandKind::Memory) {
        EmitEffectiveAddress(a, ins, src, r10, r11);
        EmitCheckedLoad(a, r10, bits, rdx);
    } else {
        EmitReadGuestReg(a, src.reg, rdx);
    }
    if (ins.opcode == GuestOpcode::Popcnt)
        a.popcnt(WidthReg(rax, bits), WidthReg(rdx, bits));
    else if (ins.opcode == GuestOpcode::Lzcnt)
        a.lzcnt(WidthReg(rax, bits), WidthReg(rdx, bits));
    else
        a.tzcnt(WidthReg(rax, bits), WidthReg(rdx, bits));
    // POPCNT/LZCNT/TZCNT define CF/OF/SF/AF/PF and ZF; all are captured by
    // the arithmetic mask. Other architectural flag bits remain untouched.
    SaveFlags(a, kArithmeticFlags);
    EmitWriteGuestReg(a, dst.reg, bits, rax);
    return true;
}

bool EmitVectorExtension(Assembler& a, const DecodedInstruction& ins, std::string& error) {
    const auto& dst = ins.operands[0];
    const auto& src = ins.operands[1];
    const bool ssse3 = ins.opcode == GuestOpcode::Pshufb;
    const bool sse41 = ins.opcode == GuestOpcode::Pmulld || ins.opcode == GuestOpcode::Pminsd ||
        ins.opcode == GuestOpcode::Pmaxsd || ins.opcode == GuestOpcode::Ptest ||
        ins.opcode == GuestOpcode::Roundps || ins.opcode == GuestOpcode::Roundpd ||
        ins.opcode == GuestOpcode::Roundss;
    if ((ins.opcode == GuestOpcode::Movddup || ins.opcode == GuestOpcode::Lddqu) &&
        !HostHasFeature(1, 0, 2, 0)) {
        error = "MOVDDUP/LDDQU require SSE3 on the host CPU";
        return false;
    }
    if (ssse3 && !HostHasSsse3()) {
        error = "PSHUFB requires SSSE3 on the host CPU";
        return false;
    }
    if (sse41 && !HostHasSse41()) {
        error = "This SSE4.1 instruction is not supported by the host CPU";
        return false;
    }
    if (ins.opcode == GuestOpcode::Lddqu) {
        EmitEffectiveAddress(a, ins, src, r10, r11);
        EmitCheckedVectorLoad(a, r10);
        a.lddqu(xmm0, ptr(r12, VectorScratchOffset()));
        a.movups(ptr(r12, XmmOffset(dst.reg)), xmm0);
        return true;
    }
    if (ins.opcode == GuestOpcode::Movddup) {
        // MOVDDUP's memory form reads exactly 8 bytes; loading 16 here would
        // turn a valid end-of-page operand into a spurious guest fault.
        if (src.kind == OperandKind::Xmm) {
            a.movups(xmm1, ptr(r12, XmmOffset(src.reg)));
        } else {
            EmitEffectiveAddress(a, ins, src, r10, r11);
            EmitCheckedLoad(a, r10, 64, rax);
            a.movq(xmm1, rax);
        }
        a.movddup(xmm0, xmm1);
        a.movups(ptr(r12, XmmOffset(dst.reg)), xmm0);
        return true;
    }
    if (ins.opcode == GuestOpcode::Roundps || ins.opcode == GuestOpcode::Roundpd ||
        ins.opcode == GuestOpcode::Roundss) {
        const bool vexScalar = ins.vex && ins.operandCount == 4;
        const auto& roundSource = vexScalar ? ins.operands[2] : src;
        const unsigned memBits = (ins.opcode == GuestOpcode::Roundps ||
                                  ins.opcode == GuestOpcode::Roundpd) ? 128u : 32u;
        EmitLoadVectorSource(a, ins, roundSource, memBits);
        const uint8_t mergeReg = vexScalar ? ins.operands[1].reg : dst.reg;
        a.movups(xmm0, ptr(r12, XmmOffset(mergeReg)));
        const int32_t control = static_cast<int32_t>(
            ins.operands[vexScalar ? 3 : 2].immediate & 0xFF);
        if (ins.opcode == GuestOpcode::Roundps) a.roundps(xmm0, xmm1, imm(control));
        else if (ins.opcode == GuestOpcode::Roundpd) a.roundpd(xmm0, xmm1, imm(control));
        else a.roundss(xmm0, xmm1, imm(control));
        a.movups(ptr(r12, XmmOffset(dst.reg)), xmm0);
        return true;
    }
    EmitLoadVectorSource(a, ins, src, 128);
    a.movups(xmm0, ptr(r12, XmmOffset(dst.reg)));
    switch (ins.opcode) {
    case GuestOpcode::Movddup:
        // The memory form was loaded as 64 bits by EmitLoadVectorSource, but
        // MOVDDUP only reads the low 64-bit lane from either source form.
        a.movddup(xmm0, xmm1);
        break;
    case GuestOpcode::Pshufb: a.pshufb(xmm0, xmm1); break;
    case GuestOpcode::Pmulld: a.pmulld(xmm0, xmm1); break;
    case GuestOpcode::Pminsd: a.pminsd(xmm0, xmm1); break;
    case GuestOpcode::Pmaxsd: a.pmaxsd(xmm0, xmm1); break;
    case GuestOpcode::Ptest:
        a.ptest(xmm0, xmm1);
        SaveFlags(a, kArithmeticFlags);
        return true;
    default: return false;
    }
    a.movups(ptr(r12, XmmOffset(dst.reg)), xmm0);
    return true;
}

bool EmitDirectionFlag(Assembler& a, const DecodedInstruction& ins) {
    a.mov(rax, ptr(r12, FlagsOffset()));
    if (ins.opcode == GuestOpcode::Std) a.or_(rax, imm(static_cast<int32_t>(1ULL << 10)));
    else a.and_(rax, imm(static_cast<int32_t>(~(1ULL << 10))));
    a.mov(ptr(r12, FlagsOffset()), rax);
    return true;
}

#include "vector_misc.inc"

bool EmitOne(Assembler& a, const DecodedInstruction& ins, std::string& error) {
    if (ins.locked && ins.opcode != GuestOpcode::Xadd &&
        ins.opcode != GuestOpcode::Cmpxchg && ins.opcode != GuestOpcode::Xchg) {
        EmitCheckedHelper(a, &ExecuteAtomic, ins);
        return true;
    }
    switch (ins.opcode) {
    case GuestOpcode::Nop:
        return true;
    case GuestOpcode::Mov:
        return EmitMov(a, ins);
    case GuestOpcode::Movbe:
        EmitCheckedHelper(a, &ExecuteMovbe, ins);
        return true;
    case GuestOpcode::Bswap:
        EmitCheckedHelper(a, &ExecuteBswap, ins);
        return true;
    case GuestOpcode::Movzx:
    case GuestOpcode::Movsx: {
        const auto& dst = ins.operands[0];
        const auto& src = ins.operands[1];
        if (src.kind == OperandKind::Memory) {
            EmitEffectiveAddress(a, ins, src, r10, r11);
            EmitCheckedLoad(a, r10, src.width, rax);
        } else {
            EmitReadGuestReg(a, src.reg, rax, src.highByte);
        }
        if (ins.opcode == GuestOpcode::Movsx) {
            if (src.width == 8) a.movsx(rax, al);
            else if (src.width == 16) a.movsx(rax, ax);
            else a.movsxd(rax, eax);
            if (dst.width == 32) a.mov(rax.r32(), rax.r32());
        } else {
            // MOVZX must inspect only the source's architectural width. A
            // plain 32-bit dataflow move would copy high source bits (for
            // example `movzx r15d, dl` must not copy EDX's upper 24 bits).
            if (src.width == 8) a.movzx(rax, al);
            else if (src.width == 16) a.movzx(rax, ax);
            else a.mov(rax.r32(), rax.r32());
        }
        EmitWriteGuestReg(a, dst.reg, dst.width, rax);
        return true;
    }
    case GuestOpcode::Add:
    case GuestOpcode::Adc:
    case GuestOpcode::Sub:
    case GuestOpcode::Sbb:
    case GuestOpcode::Cmp:
    case GuestOpcode::Test:
    case GuestOpcode::Xor:
    case GuestOpcode::And:
    case GuestOpcode::Or:
        return EmitBinary(a, ins);
    case GuestOpcode::Andn:
        return EmitAndn(a, ins);
    case GuestOpcode::Shiftx:
        EmitCheckedHelper(a, &ExecuteShiftx, ins);
        return true;
    case GuestOpcode::Bextr:
        EmitCheckedHelper(a, &ExecuteBextr, ins);
        return true;
    case GuestOpcode::Bzhi:
        EmitCheckedHelper(a, &ExecuteBzhi, ins);
        return true;
    case GuestOpcode::Bls:
        EmitCheckedHelper(a, &ExecuteBls, ins);
        return true;
    case GuestOpcode::Mulx:
        EmitCheckedHelper(a, &ExecuteMulx, ins);
        return true;
    case GuestOpcode::Rotate:
        EmitCheckedHelper(a, &ExecuteRotate, ins);
        return true;
    case GuestOpcode::Rorx:
        EmitCheckedHelper(a, &ExecuteRorx, ins);
        return true;
    case GuestOpcode::Imul:
        return EmitImul(a, ins);
    case GuestOpcode::Movd:
    case GuestOpcode::Movq:
    case GuestOpcode::Movntdq:
        return EmitVectorMove(a, ins);
    case GuestOpcode::Movaps:
    case GuestOpcode::Movups:
    case GuestOpcode::Movdqa:
    case GuestOpcode::Movdqu:
    case GuestOpcode::Movntdqa:
    case GuestOpcode::Movss:
    case GuestOpcode::Movsd:
        if (ins.vex) return EmitVexMove(a, ins, error);
        return EmitVectorMove(a, ins);
    case GuestOpcode::Movhps:
    case GuestOpcode::Movlps:
        EmitCheckedHelper(a, &ExecuteHalfMove, ins);
        return true;
    case GuestOpcode::Movlhps:
    case GuestOpcode::Movhlps:
        EmitCheckedHelper(a, &ExecuteLaneShuffleMove, ins);
        return true;
    case GuestOpcode::VectorLogic:
    case GuestOpcode::VectorAdd:
    case GuestOpcode::VectorSub:
    case GuestOpcode::VectorMul:
    case GuestOpcode::VectorDiv:
    case GuestOpcode::VectorMin:
    case GuestOpcode::VectorMax:
    case GuestOpcode::PackedAdd:
    case GuestOpcode::PackedSub:
    case GuestOpcode::PackedCompare:
        if (ins.vex) return EmitVexAlu(a, ins, error);
        return EmitVectorAlu(a, ins);
    case GuestOpcode::VectorFma:
        if (ins.vex) return EmitVexAlu(a, ins, error);
        error = "FMA requires a VEX-encoded instruction";
        return false;
    case GuestOpcode::VectorRcpSqrt:
        if (ins.vex) return EmitVexAlu(a, ins, error);
        error = "reciprocal/reciprocal-square-root requires a VEX-encoded instruction";
        return false;
    case GuestOpcode::VectorShift:
        if (ins.vex) return EmitVexAlu(a, ins, error);
        error = "packed shifts require a VEX-encoded instruction";
        return false;
    case GuestOpcode::Pshufd:
    case GuestOpcode::Broadcastss:
        if (ins.opcode == GuestOpcode::Broadcastss) return EmitVexBroadcast(a, ins, error);
        return EmitVexAlu(a, ins, error);
    case GuestOpcode::ZeroUpper:
    case GuestOpcode::ZeroAll:
        EmitCheckedHelper(a, &ExecuteVexZero, ins);
        return true;
    case GuestOpcode::VectorCompare:
        return EmitVectorCompare(a, ins);
    case GuestOpcode::Cvtsi2ss:
    case GuestOpcode::Cvtsi2sd:
    case GuestOpcode::Cvttss2si:
    case GuestOpcode::Cvttsd2si:
    case GuestOpcode::Cvtss2si:
    case GuestOpcode::Cvtsd2si:
    case GuestOpcode::Cvtss2sd:
    case GuestOpcode::Cvtsd2ss:
    case GuestOpcode::Cvtdq2ps:
    case GuestOpcode::Cvttps2dq:
    case GuestOpcode::Cvtps2dq:
    case GuestOpcode::Cvtps2pd:
    case GuestOpcode::Cvtpd2ps:
        return EmitVectorConvert(a, ins, error);
    case GuestOpcode::Ldmxcsr:
    case GuestOpcode::Stmxcsr:
        if (ins.vex && !HostHasAvx()) {
            error = "VEX/AVX instructions require AVX on the host CPU";
            return false;
        }
        return EmitMxcsr(a, ins);
    case GuestOpcode::BitScan: {
        EmitCheckedHelper(a, &ExecuteBitScan, ins);
        return true;
    }
    case GuestOpcode::BitTest: {
        EmitCheckedHelper(a, &ExecuteBitTest, ins);
        return true;
    }
    case GuestOpcode::Popcnt:
    case GuestOpcode::Lzcnt:
    case GuestOpcode::Tzcnt:
        return EmitBitCount(a, ins, error);
    case GuestOpcode::StringMove: {
        EmitCheckedHelper(a, &ExecuteString, ins);
        return true;
    }
    case GuestOpcode::StringCompare: {
        EmitCheckedHelper(a, &ExecuteStringCompare, ins);
        return true;
    }
    case GuestOpcode::StringLoad: {
        EmitCheckedHelper(a, &ExecuteStringLoad, ins);
        return true;
    }
    case GuestOpcode::Cmpxchg: {
        EmitCheckedHelper(a, &ExecuteCmpxchg, ins);
        return true;
    }
    case GuestOpcode::Cmpxchg8b: {
        EmitCheckedHelper(a, &ExecuteCmpxchg8b, ins);
        return true;
    }
    case GuestOpcode::Xadd: {
        EmitCheckedHelper(a, &ExecuteXadd, ins);
        return true;
    }
    case GuestOpcode::Xchg: {
        EmitCheckedHelper(a, &ExecuteXchg, ins);
        return true;
    }
    case GuestOpcode::Fence: {
        EmitCheckedHelper(a, &ExecuteFence, ins);
        return true;
    }
    case GuestOpcode::Cpuid: {
        EmitCheckedHelper(a, &ExecuteCpuid, ins);
        return true;
    }
    case GuestOpcode::Rdtsc: {
        EmitCheckedHelper(a, &ExecuteRdtsc, ins);
        return true;
    }
    case GuestOpcode::Rdtscp: {
        EmitCheckedHelper(a, &ExecuteRdtscp, ins);
        return true;
    }
    case GuestOpcode::Xgetbv: {
        EmitCheckedHelper(a, &ExecuteXgetbv, ins);
        return true;
    }
    case GuestOpcode::Xsetbv: {
        EmitCheckedHelper(a, &ExecuteXsetbv, ins);
        return true;
    }
    case GuestOpcode::Xsave: {
        EmitCheckedHelper(a, &ExecuteXsave, ins);
        return true;
    }
    case GuestOpcode::Xrstor: {
        EmitCheckedHelper(a, &ExecuteXrstor, ins);
        return true;
    }
    case GuestOpcode::Fxsave: {
        EmitCheckedHelper(a, &ExecuteFxsave, ins);
        return true;
    }
    case GuestOpcode::Fxrstor: {
        EmitCheckedHelper(a, &ExecuteFxrstor, ins);
        return true;
    }
    case GuestOpcode::X87:
        EmitCheckedHelper(a, &ExecuteX87, ins);
        return true;
    case GuestOpcode::Cld:
    case GuestOpcode::Std:
        return EmitDirectionFlag(a, ins);
    case GuestOpcode::Movddup:
    case GuestOpcode::Lddqu:
    case GuestOpcode::Pminsd:
    case GuestOpcode::Pmaxsd:
    case GuestOpcode::Ptest:
    case GuestOpcode::Roundss:
        return EmitVectorExtension(a, ins, error);
    case GuestOpcode::Pshufb:
    case GuestOpcode::Pmulld:
    case GuestOpcode::Roundps:
    case GuestOpcode::Roundpd:
        if (ins.vex) return EmitVexAlu(a, ins, error);
        return EmitVectorExtension(a, ins, error);
    case GuestOpcode::VectorMisc:
        EmitCheckedHelper(a, &ExecuteVectorMisc, ins);
        // The vector helper performs the architectural operation only. Every
        // other instruction emitter advances RIP here; without this the block
        // epilogue resumes at the previous instruction's end address and the
        // next block starts in the middle of an instruction.
        a.mov(rax, imm(ins.nextAddress));
        a.mov(ptr(r12, RipOffset()), rax);
        return true;
    case GuestOpcode::Cmov:
        return EmitCmov(a, ins);
    case GuestOpcode::Mul:
    case GuestOpcode::Imul1:
    case GuestOpcode::Div:
    case GuestOpcode::Idiv:
        return EmitMulDiv(a, ins, error);
    case GuestOpcode::Inc:
    case GuestOpcode::Dec:
    case GuestOpcode::Neg:
    case GuestOpcode::Not:
        return EmitUnary(a, ins);
    case GuestOpcode::Shl:
    case GuestOpcode::Shr:
    case GuestOpcode::Sar:
        return EmitShift(a, ins);
    case GuestOpcode::Setcc: {
        const auto& dst = ins.operands[0];
        if (dst.kind == OperandKind::Memory) {
            EmitEffectiveAddress(a, ins, dst, r10, r11);
            EmitCondition(a, ins.condition);
            a.movzx(eax, al);
            EmitCheckedStore(a, r10, 8, rax);
        } else {
            EmitCondition(a, ins.condition);
            EmitWriteGuestReg(a, dst.reg, 8, rax, dst.highByte);
        }
        return true;
    }
    case GuestOpcode::Cdqe:
        EmitReadGuestReg(a, 0, rax);
        a.movsxd(rax, eax);
        EmitWriteGuestReg(a, 0, 64, rax);
        return true;
    case GuestOpcode::Cwde:
        EmitReadGuestReg(a, 0, rax);
        a.movsx(rax, ax);
        // CWDE writes EAX, which zero-extends into RAX.
        EmitWriteGuestReg(a, 0, 32, rax);
        return true;
    case GuestOpcode::Cdq:
        EmitReadGuestReg(a, 0, rax);
        a.cdq();
        // CDQ writes EDX, which zero-extends into RDX.
        EmitWriteGuestReg(a, 2, 32, rdx);
        return true;
    case GuestOpcode::Cwd:
        EmitReadGuestReg(a, 0, rax);
        a.cwd();
        // CWD writes DX only and keeps the upper 48 bits of RDX.
        EmitWriteGuestReg(a, 2, 16, rdx);
        return true;
    case GuestOpcode::Cqo:
        EmitReadGuestReg(a, 0, rax);
        a.cqo();
        EmitWriteGuestReg(a, 0, 64, rax);
        EmitWriteGuestReg(a, 2, 64, rdx);
        return true;
    case GuestOpcode::Push:
    case GuestOpcode::Pop:
    case GuestOpcode::Lea:
    case GuestOpcode::Leave:
        EmitCheckedHelper(a,
            ins.opcode == GuestOpcode::Lea ? &ExecuteLea :
            ins.opcode == GuestOpcode::Leave ? &ExecuteLeave : &ExecuteStack,
            ins);
        return true;
    case GuestOpcode::Ret:
        a.mov(Arg0(), r12);
        a.mov(rax, imm(reinterpret_cast<uint64_t>(&ExecuteReturn)));
        a.call(rax);
        EmitEpilogue(a);
        return true;
    case GuestOpcode::Call:
    case GuestOpcode::Jmp: {
        if (ins.operandCount == 1 && ins.operands[0].kind == OperandKind::Immediate) {
            if (ins.opcode == GuestOpcode::Jmp) {
                a.mov(rax, imm(ins.branchTarget));
                a.mov(ptr(r12, RipOffset()), rax);
                EmitEpilogue(a);
                return true;
            }
            a.mov(Arg0(), r12);
            a.mov(Arg1(), imm(reinterpret_cast<uint64_t>(&ins)));
            a.mov(rax, imm(reinterpret_cast<uint64_t>(&ExecuteCall)));
            a.call(rax);
            EmitEpilogue(a);
            return true;
        }
        a.mov(Arg0(), r12);
        a.mov(Arg1(), imm(reinterpret_cast<uint64_t>(&ins)));
        a.mov(rax, imm(reinterpret_cast<uint64_t>(&ExecuteIndirectBranch)));
        a.call(rax);
        EmitEpilogue(a);
        return true;
    }
    case GuestOpcode::Jcc: {
        Label taken = a.new_label();
        Label done = a.new_label();
        EmitCondition(a, ins.condition);
        a.test(al, al);
        a.jnz(taken);
        a.mov(rax, imm(ins.nextAddress));
        a.jmp(done);
        a.bind(taken);
        a.mov(rax, imm(ins.branchTarget));
        a.bind(done);
        a.mov(ptr(r12, RipOffset()), rax);
        EmitEpilogue(a);
        return true;
    }
    case GuestOpcode::Je:
    case GuestOpcode::Jne: {
        Label taken = a.new_label();
        Label done = a.new_label();
        a.test(ptr(r12, FlagsOffset()), imm(static_cast<int32_t>(kFlagZF)));
        if (ins.opcode == GuestOpcode::Je) a.jnz(taken);
        else a.jz(taken);
        a.mov(rax, imm(ins.nextAddress));
        a.jmp(done);
        a.bind(taken);
        a.mov(rax, imm(ins.branchTarget));
        a.bind(done);
        a.mov(ptr(r12, RipOffset()), rax);
        EmitEpilogue(a);
        return true;
    }
    case GuestOpcode::Trap:
    case GuestOpcode::Int:
        a.mov(byte_ptr(r12, TrapOffset()), imm(1));
        EmitEpilogue(a);
        return true;
    }
    error = "Code emitter does not support this decoded opcode.";
    return false;
}

std::string Disassemble(const uint8_t* code, size_t size) {
    ZydisDecoder decoder{};
    ZydisFormatter formatter{};
    if (!ZYAN_SUCCESS(ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64)) ||
        !ZYAN_SUCCESS(ZydisFormatterInit(&formatter, ZYDIS_FORMATTER_STYLE_INTEL))) return {};
    std::ostringstream out;
    size_t offset = 0;
    while (offset < size) {
        ZydisDecodedInstruction ins{};
        ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT]{};
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, code + offset, size - offset,
                                                 &ins, ops))) break;
        char text[160]{};
        ZydisFormatterFormatInstruction(&formatter, &ins, ops, ins.operand_count_visible,
                                        text, sizeof(text), reinterpret_cast<uint64_t>(code) + offset, nullptr);
        out << std::hex << std::setw(4) << std::setfill('0') << offset << ": " << text << '\n';
        offset += ins.length;
    }
    return out.str();
}
} // namespace

bool CodeEmitter::Emit(const BasicBlock& block, EmittedCode& output, std::string& error) {
    CodeHolder code;
    if (code.init(runtime_.environment(), runtime_.cpu_features()) != Error::kOk) {
        error = "AsmJit could not initialize the host code buffer."; return false;
    }
    Assembler a(&code);
    // Win64 and SysV x86-64 both preserve R12. The extra 32 bytes are Win64
    // shadow space; keeping it on both ABIs gives one verified call layout.
    a.push(r12);
    a.push(r13);
    a.push(r14);
    a.sub(rsp, 32);
    a.mov(r12, Arg0());
    // Preserve the host MXCSR for the whole block and apply guest rounding.
    a.stmxcsr(ptr(r12, HostMxcsrOffset()));
    EmitLoadActiveMxcsr(a);
    a.mov(qword_ptr(r12, InstructionIndexOffset()), imm(0));
    for (const auto& ins : block.instructions) {
        // Record the exact guest instruction before it executes. A checked
        // helper that faults exits through EmitFaultGuard, so state.rip is the
        // faulting RIP rather than the block entry address.
        a.mov(rax, imm(ins.address));
        a.mov(ptr(r12, RipOffset()), rax);
        a.inc(qword_ptr(r12, InstructionIndexOffset()));
        if (!EmitOne(a, ins, error)) return false;
        if (ins.controlFlow) break;
    }
    const bool terminatesBlock = !block.instructions.empty() && block.instructions.back().controlFlow;
    if (!terminatesBlock) {
        a.mov(rax, imm(block.sequentialAddress));
        a.mov(ptr(r12, RipOffset()), rax);
        EmitEpilogue(a);
    }
    if (a.finalize() != Error::kOk) { error = "AsmJit failed to finalize a guest block."; return false; }

    output.size = code.code_size();
    if (runtime_.add(&output.entry, &code) != Error::kOk || !output.entry) {
        error = "AsmJit could not allocate executable code for the guest block."; return false;
    }
    output.hostDisassembly = Disassemble(reinterpret_cast<const uint8_t*>(output.entry), output.size);
    return true;
}

} // namespace Layra::Core::Cpu::Recompiler
