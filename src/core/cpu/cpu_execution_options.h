// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <atomic>
#include <memory>
#include <unordered_set>

#include "../diagnostics/execution_observer.h"

namespace Layra::Core::Cpu {

/// Reads a positive base-0 integer from `name`, or returns `fallback`.
inline uint64_t PositiveEnvironmentUint64(const char* name, uint64_t fallback) {
    const char* text = std::getenv(name);
    if (!text || *text == '\0') return fallback;
    errno = 0;
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(text, &end, 0);
    if (errno != 0 || end == text || *end != '\0' || parsed == 0) return fallback;
    return static_cast<uint64_t>(parsed);
}

inline constexpr uint64_t kDefaultInstructionSlice = 100'000'000;
inline constexpr uint64_t kDefaultSpinSliceLimit = 4;

/// Recompiler instruction slice override. LAYRA_INSTRUCTION_SLICE wins; the
/// legacy LAYRA_INSTRUCTION_BUDGET name is still accepted. Default 100,000,000.
inline uint64_t InstructionSliceFromEnvironment() {
    const char* slice = std::getenv("LAYRA_INSTRUCTION_SLICE");
    if (slice && *slice != '\0')
        return PositiveEnvironmentUint64("LAYRA_INSTRUCTION_SLICE", kDefaultInstructionSlice);
    return PositiveEnvironmentUint64("LAYRA_INSTRUCTION_BUDGET", kDefaultInstructionSlice);
}

/// Consecutive stalled slices before a spin stop (LAYRA_SPIN_SLICES). Default
/// 4 slices, which is 400,000,000 guest instructions at the default slice.
inline uint64_t SpinSliceLimitFromEnvironment() {
    return PositiveEnvironmentUint64("LAYRA_SPIN_SLICES", kDefaultSpinSliceLimit);
}

/// Exit reason for a CPU execution session.
/// Ported from SharpEmu.Core.Cpu.CpuExitReason.
enum class CpuExitReason : int {
    None = 0,
    ThreadTerminated = 1,
    HostShutdown = 2,
    UnhandledException = 3,
    NotImplemented = 4,
    GuestRequestedExit = 5,
    CooperativeCancellation = 6,
    GuestException = 7,
    BackendFailure = 8,
};

/// Configuration options for CPU execution.
/// Ported from SharpEmu.Core.Cpu.CpuExecutionOptions.
struct CpuExecutionOptions {
    bool TraceBasicBlocks = false;
    bool TraceControlTransfers = false;
    bool TraceMemoryAccesses = false;
    bool EnableSingleStep = false;
    bool LogSyscalls = true;
    // Recompiler instruction slice. Native execution currently ignores this.
    // A slice is resumable: when it ends the dispatcher logs progress, yields
    // the host thread, and resumes at the same guest RIP. A single block can
    // overshoot the slice so dispatch never pauses inside a block.
    uint64_t instructionSlice = InstructionSliceFromEnvironment();
    // Consecutive non-progressing slices before the dispatcher logs a spin
    // report and stops. A slice is stalled when it makes no HLE calls, keeps
    // the previous slice's min/max RIP range, and no other live guest thread
    // changes state or RIP.
    uint64_t spinSliceLimit = SpinSliceLimitFromEnvironment();
    std::shared_ptr<std::atomic_bool> cancellationToken;
    std::shared_ptr<std::atomic<CpuExitReason>> exitReason;
    std::shared_ptr<std::atomic_bool> unsupportedOperationObserved;
    std::shared_ptr<Diagnostics::IExecutionObserver> observer;
    std::shared_ptr<const std::unordered_set<uint64_t>> requiredUnresolvedImports;
    bool stopOnUnresolvedRequired = false;
    /// Bounded register trace. When limit is nonzero the recompiler emits
    /// one-instruction blocks and reports post-instruction GPR/RFLAGS for
    /// addresses in [start, end).
    uint64_t traceRegStart = 0;
    uint64_t traceRegEnd = 0;
    uint64_t traceRegLimit = 0;

    bool IsCancellationRequested() const noexcept {
        return cancellationToken && cancellationToken->load(std::memory_order_acquire);
    }
};

} // namespace Layra::Core::Cpu
