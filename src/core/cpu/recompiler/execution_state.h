// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "hle/cpu_context.h"
#include "core/diagnostics/execution_observer.h"

#include <atomic>
#include <memory>

namespace Layra::Core::Cpu::Recompiler {

struct ExecutionState {
    HLE::CpuContext* context = nullptr;
    uint64_t gpr[HLE::kCpuRegisterCount]{};
    uint64_t flags = 0x202;
    uint64_t rip = 0;
    /// Result of the last checked guest memory load, consumed by emitted code.
    uint64_t scratch = 0;
    /// 16 vector registers in architectural YMM layout: 32 bytes per register.
    /// The low 16 bytes are the legacy XMM view; the upper 16 bytes are the
    /// YMM-only state. Legacy SSE writes leave the upper half untouched, while
    /// VEX.128 writes explicitly clear it.
    uint64_t ymm[64]{};
    /// Guest MXCSR plus the host value saved for the duration of a block.
    uint32_t mxcsr = 0x1F80;
    uint64_t xcr0 = 0x7;
    uint32_t hostMxcsr = 0x1F80;
    /// Guest MXCSR with every exception masked, loaded into the host so guest
    /// rounding applies without allowing unmasked guest exceptions to fault.
    uint32_t activeMxcsr = 0x1F80;
    /// Checked 32-byte staging buffer for vector memory operands.
    uint8_t vectorScratch[32]{};
    bool memoryFault = false;
    /// Checked-access address associated with a memory fault. Zero is also a
    /// valid address, so consumers use memoryFault as the validity gate.
    uint64_t faultAddress = 0;
    /// Width and direction of the rejected checked access (0 when the fault
    /// came from a stack or control-flow check rather than a data operand).
    uint32_t faultBits = 0;
    bool faultWrite = false;
    bool returned = false;
    bool trap = false;
    bool divideError = false;
    /// Set by XSETBV/XRSTOR when the requested state is not representable.
    bool generalProtection = false;
    /// Set by a multi-iteration helper (REP string operations) when the
    /// cooperative cancellation token became visible during the operation.
    bool cancellationRequested = false;
    /// Execution-session token, copied from CpuExecutionOptions for helpers
    /// that can run long enough to matter between block boundaries.
    std::shared_ptr<std::atomic_bool> cancellationToken;
    /// Read-only diagnostic observer. Null in normal execution.
    Diagnostics::IExecutionObserver* observer = nullptr;
    uint64_t guestThreadId = 0;
    /// Index (1-based) of the currently executing instruction inside the
    /// block. Diagnostic watch events use it to report an exact instruction
    /// count even before the block's OnBlock callback runs.
    uint64_t instructionIndex = 0;
    /// x87 register stack. Values are stored as host doubles; 80-bit
    /// extended precision is approximated and converted only at m80
    /// load/store boundaries. x87Top is the architectural TOP pointer and
    /// x87TagWord keeps two bits per physical register (0 valid, 1 zero,
    /// 2 special, 3 empty).
    double x87Stack[8]{};
    uint8_t x87Top = 0;
    uint16_t x87ControlWord = 0x037F;
    uint16_t x87StatusWord = 0;
    uint16_t x87TagWord = 0xFFFF;
};

using CompiledBlockFunction = void (*)(ExecutionState*);

} // namespace Layra::Core::Cpu::Recompiler
