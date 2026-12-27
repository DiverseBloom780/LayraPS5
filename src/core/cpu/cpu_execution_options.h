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

/// Recompiler instruction budget override. Default is unchanged unless
/// LAYRA_INSTRUCTION_BUDGET is set to a positive integer (base 0).
inline uint64_t InstructionBudgetFromEnvironment() {
    constexpr uint64_t kDefaultBudget = 100'000'000;
    const char* text = std::getenv("LAYRA_INSTRUCTION_BUDGET");
    if (!text || *text == '\0') return kDefaultBudget;
    errno = 0;
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(text, &end, 0);
    if (errno != 0 || end == text || *end != '\0' || parsed == 0) return kDefaultBudget;
    return static_cast<uint64_t>(parsed);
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
    // Recompiler instruction budget. Native execution currently ignores this.
    // Retail CRT static initializers clear large exception/unwind tables in
    // guest BSS; one million instructions is not enough for a single
    // production initializer. The wall-clock timeout remains the runaway
    // guard, so keep a generous architectural budget here.
    uint64_t instructionBudget = InstructionBudgetFromEnvironment();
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
