// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "recompiler_backend.h"
#include "../../../hle/hle_dispatch.h"
#include "../../../hle/hle_diagnostics.h"
#include "../../../hle/hle_trace_ring.h"
#include "../../../hle/guest_thread_execution.h"
#include "../../../hle/dynamic_hle_stubs.h"
#include "../../../logging/log.h"
#include "../../diagnostics/mb3_canary_diag.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <iomanip>
#include <limits>
#include <memory>
#include <sstream>
#include <thread>
#include <vector>

namespace Layra::Core::Cpu::Recompiler {
namespace {
constexpr uint64_t kReturnToHostStub = 0x7FFDC0000000ULL;
constexpr uint64_t kProgramExitStub = 0x7FFDD0000000ULL;

void SyncFromContext(const HLE::CpuContext& context, ExecutionState& state) {
    state.context = const_cast<HLE::CpuContext*>(&context);
    for (int i = 0; i < HLE::kCpuRegisterCount; ++i)
        state.gpr[i] = context.GetReg(static_cast<HLE::CpuRegister>(i));
    state.flags = context.rflags;
    state.rip = context.rip;
    for (int i = 0; i < 16; ++i) {
        uint64_t low = 0, high = 0;
        uint64_t upperLow = 0, upperHigh = 0;
        context.GetXmmRegister(i, low, high);
        context.GetYmmUpper(i, upperLow, upperHigh);
        state.ymm[i * 4] = low;
        state.ymm[i * 4 + 1] = high;
        state.ymm[i * 4 + 2] = upperLow;
        state.ymm[i * 4 + 3] = upperHigh;
    }
    state.mxcsr = context.mxcsr;
    state.xcr0 = context.xcr0;
    state.x87Top = context.fpuTop;
    state.x87ControlWord = context.fpuControlWord;
    state.x87StatusWord = context.fpuStatusWord;
    state.x87TagWord = context.fpuTagWord;
    for (int i = 0; i < 8; ++i) state.x87Stack[i] = context.fpuStack[i];
}

void SyncToContext(const ExecutionState& state) {
    for (int i = 0; i < HLE::kCpuRegisterCount; ++i)
        state.context->SetReg(static_cast<HLE::CpuRegister>(i), state.gpr[i]);
    state.context->rflags = state.flags;
    state.context->rip = state.rip;
    for (int i = 0; i < 16; ++i) {
        state.context->SetXmmRegister(i, state.ymm[i * 4], state.ymm[i * 4 + 1]);
        state.context->SetYmmUpper(i, state.ymm[i * 4 + 2], state.ymm[i * 4 + 3]);
    }
    state.context->mxcsr = state.mxcsr;
    state.context->xcr0 = state.xcr0;
    state.context->fpuTop = state.x87Top;
    state.context->fpuControlWord = state.x87ControlWord;
    state.context->fpuStatusWord = state.x87StatusWord;
    state.context->fpuTagWord = state.x87TagWord;
    for (int i = 0; i < 8; ++i) state.context->fpuStack[i] = state.x87Stack[i];
}

std::string RipText(uint64_t rip) {
    std::ostringstream out; out << "0x" << std::hex << rip; return out.str();
}

// Fingerprint of the other live guest threads. A change in any other thread's
// state or RIP counts as guest thread progress and resets spin detection.
uint64_t ThreadProgressStamp(HLE::HleTraceRing& ring, uint64_t selfThreadId) {
    std::vector<HLE::GuestThreadHeartbeatStatus> threads = ring.SnapshotLiveThreads();
    std::sort(threads.begin(), threads.end(),
        [](const HLE::GuestThreadHeartbeatStatus& left,
           const HLE::GuestThreadHeartbeatStatus& right) {
            return left.threadId < right.threadId;
        });
    std::ostringstream rows;
    for (const auto& thread : threads) {
        if (thread.threadId == selfThreadId) continue;
        rows << thread.threadId << ':' << thread.name << ':' << thread.state << ':'
             << thread.rip << ':' << thread.reason << ';';
    }
    const std::string text = rows.str();
    uint64_t hash = 1469598103934665603ULL;
    for (unsigned char byte : text) {
        hash ^= byte;
        hash *= 1099511628211ULL;
    }
    return hash;
}
} // namespace

RecompilerBackend::RecompilerBackend(size_t maxBlockInstructions)
    : translator_(maxBlockInstructions) {}

bool RecompilerBackend::TryExecute(
    HLE::CpuContext& context,
    uint64_t entryPoint,
    HLE::Generation generation,
    const std::unordered_map<uint64_t, std::string>& importStubs,
    const std::unordered_map<std::string, uint64_t>& runtimeSymbols,
    const CpuExecutionOptions& executionOptions,
    HLE::OrbisGen2Result& outResult) {
    (void)runtimeSymbols;
    // A register trace needs post-instruction state. The translator emits
    // one-instruction blocks only inside the requested window; the rest of the
    // run keeps normal block granularity.
    translator_.SetMaxInstructions(32);
    translator_.SetTraceWindow(executionOptions.traceRegLimit != 0
        ? executionOptions.traceRegStart : 0,
        executionOptions.traceRegLimit != 0 ? executionOptions.traceRegEnd : 0);
    lastError_.clear();
    lastFaultAddress_ = 0;
    lastFaultClassification_.clear();
    context.rip = entryPoint;
    ExecutionState state;
    state.cancellationToken = executionOptions.cancellationToken;
    state.observer = executionOptions.observer.get();
    state.guestThreadId = context.guestThreadId != 0
        ? context.guestThreadId : HLE::GuestThreadExecution::CurrentGuestThreadHandle();
    ::Layra::Core::Diagnostics::Mb3Canary::SetCurrentGuestThreadId(state.guestThreadId);
    SyncFromContext(context, state);
    HLE::HleTraceRing* traceRing = &HLE::HleTraceRing::Instance();
    std::unique_ptr<HLE::HleTraceRing::ThreadScope> liveThread;
    if (trackLiveThread_ && state.guestThreadId != 0) {
        const std::string threadName = state.guestThreadId == 1
            ? std::string("main") : "thread-" + std::to_string(state.guestThreadId);
        liveThread = std::make_unique<HLE::HleTraceRing::ThreadScope>(
            state.guestThreadId, threadName, entryPoint);
    }
    uint64_t executedInstructions = 0;
    const uint64_t sliceSize = (std::max)(uint64_t{1}, executionOptions.instructionSlice);
    const uint64_t spinSliceLimit = (std::max)(uint64_t{1}, executionOptions.spinSliceLimit);
    uint64_t sliceInstructions = 0;
    uint64_t sliceIndex = 0;
    uint64_t sliceHleCallsStart = traceRing->HleCallCount();
    uint64_t sliceMinRip = UINT64_MAX;
    uint64_t sliceMaxRip = 0;
    bool sliceHasBlocks = false;
    uint64_t previousSliceMinRip = 0;
    uint64_t previousSliceMaxRip = 0;
    bool havePreviousSliceRange = false;
    uint64_t stalledSlices = 0;
    uint64_t threadProgressStamp = ThreadProgressStamp(*traceRing, state.guestThreadId);
    const uint32_t generationKey = static_cast<uint32_t>(generation);

    // Resolve every import stub once per dispatch. The loader leaves a UD2 at
    // each stub address; the recompiler intercepts the address itself at the
    // block boundary, so no native execution of the stub is ever attempted.
    std::unordered_map<uint64_t, HLE::ExportedFunction> resolvedImports;
    std::unordered_map<uint64_t, std::string> unresolvedImports;
    uint64_t stubMin = UINT64_MAX;
    uint64_t stubMax = 0;
    for (const auto& [address, nid] : importStubs) {
        stubMin = (std::min)(stubMin, address);
        stubMax = (std::max)(stubMax, address);
        HLE::ExportedFunction exportFunction;
        if (moduleManager_ && moduleManager_->TryGetExport(nid, generation, exportFunction)) {
            resolvedImports.emplace(address, std::move(exportFunction));
        } else {
            unresolvedImports.emplace(address, nid);
        }
    }

    auto fail = [&](const std::string& why, CpuExitReason reason) {
        if (reason == CpuExitReason::NotImplemented) {
            std::string dump = " registers=";
            static const char* names[] = {"rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi",
                "r8","r9","r10","r11","r12","r13","r14","r15"};
            for (size_t index = 0; index < 16; ++index) {
                dump += std::string(index ? ":" : "") + names[index] + "=" + RipText(state.gpr[index]);
            }
            lastError_ = why + dump;
            HLE::HleTraceRing::Instance().DumpLast(
                "unsupported opcode at RIP " + RipText(state.rip) + " " + why,
                HLE::HleTraceRing::kCapacity);
        } else {
            lastError_ = why;
            if (reason == CpuExitReason::GuestException) {
                HLE::HleTraceRing::Instance().DumpLast(
                    "guest fault at RIP " + RipText(state.rip),
                    HLE::HleTraceRing::kCapacity);
            }
        }
        if (executionOptions.exitReason) executionOptions.exitReason->store(reason, std::memory_order_release);
        if (executionOptions.unsupportedOperationObserved && reason == CpuExitReason::NotImplemented)
            executionOptions.unsupportedOperationObserved->store(true, std::memory_order_release);
        outResult = HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP;
        SyncToContext(state);
        return false;
    };

    // Guest faults are reported like the native backend's VEH path: the
    // backend completes with a specific guest result rather than claiming a
    // host failure.
    auto guestFault = [&](const std::string& why, HLE::OrbisGen2Result code) {
        // Guest faults complete the dispatch with a specific result, but the
        // diagnostic stays available to the dispatcher and tests.
        lastError_ = why;
        HLE::HleTraceRing::Instance().DumpLast(
            "guest fault at RIP " + RipText(state.rip),
            HLE::HleTraceRing::kCapacity);
        if (executionOptions.exitReason)
            executionOptions.exitReason->store(CpuExitReason::GuestException, std::memory_order_release);
        outResult = code;
        SyncToContext(state);
        return true;
    };

    // Runs one resolved HLE export at a stub boundary. Returns 0 to continue
    // the block loop, 1 when the dispatch returned true, and 2 when it failed.
    const auto invokeExport = [&](const HLE::ExportedFunction& exportFunction) -> int {
        SyncToContext(state);
        const uint64_t callerRip = state.rip;
        if (liveThread) liveThread->SetRip(callerRip);
        const auto hleStarted = std::chrono::steady_clock::now();
        if (state.observer) {
            state.observer->OnHleCallBegin(callerRip, exportFunction.libraryName,
                exportFunction.name, exportFunction.nid, state.guestThreadId);
        }
        context.diagnosticInstructionCount = executedInstructions;
        context.diagnosticThreadId = state.guestThreadId;
        const auto invocation = HLE::InvokeHleHandler(exportFunction, context);
        if (state.observer) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - hleStarted).count();
            state.observer->OnHleCallEnd(context.GetReg(HLE::CpuRegister::Rax),
                invocation.threw, static_cast<uint64_t>(elapsed));
        }
        if (invocation.threw) {
            HLE::HleDiagnostics::Write(HLE::HleDiagnostic::HandlerFailure,
                "Handler " + exportFunction.libraryName + "!" + exportFunction.name +
                " (NID " + exportFunction.nid + ") threw: " + invocation.error, true);
            if (executionOptions.unsupportedOperationObserved)
                executionOptions.unsupportedOperationObserved->store(true, std::memory_order_release);
        } else {
            const uint64_t returned = context.GetReg(HLE::CpuRegister::Rax);
            if (returned == static_cast<uint64_t>(static_cast<int32_t>(
                    HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_IMPLEMENTED))) {
                HLE::HleDiagnostics::Write(HLE::HleDiagnostic::Unsupported,
                    "Unsupported HLE export " + exportFunction.libraryName + "!" +
                    exportFunction.name + " (NID " + exportFunction.nid + ").");
                if (executionOptions.unsupportedOperationObserved)
                    executionOptions.unsupportedOperationObserved->store(true, std::memory_order_release);
            } else if (returned == static_cast<uint64_t>(static_cast<int32_t>(
                    HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT))) {
                HLE::HleDiagnostics::Write(HLE::HleDiagnostic::InvalidGuestPointer,
                    "HLE export " + exportFunction.libraryName + "!" + exportFunction.name +
                    " (NID " + exportFunction.nid + ") reported a guest memory fault.");
            }
        }

        // A fatal HLE request must terminate the entry before the guest
        // executes any instruction after the noreturn call (commonly UD2).
        if (context.WasEntryExitRequested()) {
            const int32_t exitCode = context.EntryExitCode();
            context.ClearEntryExitRequest();
            if (executionOptions.exitReason)
                executionOptions.exitReason->store(CpuExitReason::GuestRequestedExit,
                    std::memory_order_release);
            outResult = static_cast<HLE::OrbisGen2Result>(exitCode);
            return 1;
        }

        // A thread-exit export can request termination by pointing RIP at the
        // host return sentinel. Do not unwind that request through the normal
        // call-stack return path; the loop will observe the stub and finish
        // the dispatch with the value the export placed in RAX.
        if (context.rip == kReturnToHostStub) {
            SyncFromContext(context, state);
            state.returned = false;
            return 0;
        }

        // The guest reached the stub through its normal call ABI, so the top of
        // the guest stack is the return address. Pop it exactly as the native
        // backend's trap handler does.
        const uint64_t stackPointer = context.GetReg(HLE::CpuRegister::Rsp);
        uint64_t returnAddress = 0;
        if (!context.TryReadUInt64(stackPointer, returnAddress)) {
            fail("HLE return address could not be read from guest stack at " +
                 RipText(stackPointer), CpuExitReason::GuestException);
            return 2;
        }
        context.SetReg(HLE::CpuRegister::Rsp, stackPointer + sizeof(uint64_t));
        context.rip = returnAddress;
        SyncFromContext(context, state);
        state.returned = false;
        return 0;
    };

    while (true) {
        if (executionOptions.IsCancellationRequested() || context.IsCancellationRequested()) {
            if (executionOptions.exitReason)
                executionOptions.exitReason->store(CpuExitReason::CooperativeCancellation, std::memory_order_release);
            outResult = HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED;
            SyncToContext(state);
            return true;
        }
        if (state.rip == kReturnToHostStub || state.rip == kProgramExitStub) {
            if (executionOptions.exitReason) {
                executionOptions.exitReason->store(state.rip == kProgramExitStub
                    ? CpuExitReason::GuestRequestedExit : CpuExitReason::ThreadTerminated,
                    std::memory_order_release);
            }
            outResult = HLE::OrbisGen2Result::ORBIS_GEN2_OK;
            SyncToContext(state);
            return true;
        }

        // Import stubs occupy a sparse aperture. A range test avoids two hash
        // lookups on every normal block boundary.
        const bool inStubRange = stubMin <= stubMax &&
            state.rip >= stubMin && state.rip <= stubMax;
        const auto resolvedImport = inStubRange
            ? resolvedImports.find(state.rip) : resolvedImports.end();
        if (resolvedImport != resolvedImports.end()) {
            const int outcome = invokeExport(resolvedImport->second);
            if (outcome == 1) return true;
            if (outcome == 2) return false;
            continue;
        }

        // Dynamic HLE stubs are allocated on demand by sceKernelDlsym for
        // registered exports that the image never imported.
        if (HLE::DynamicHleStubs::InRange(state.rip)) {
            std::string dynamicNid;
            if (HLE::DynamicHleStubs::Instance().TryGetNid(state.rip, dynamicNid)) {
                HLE::ExportedFunction dynamicExport;
                if (moduleManager_ &&
                    moduleManager_->TryGetExport(dynamicNid, generation, dynamicExport)) {
                    const int outcome = invokeExport(dynamicExport);
                    if (outcome == 1) return true;
                    if (outcome == 2) return false;
                    continue;
                }
                // The stub has no handler for this generation: report it like
                // an unresolved import instead of executing past UD2.
                SyncToContext(state);
                if (liveThread) liveThread->SetRip(state.rip);
                const uint64_t unresolvedReturn = static_cast<uint64_t>(
                    static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND));
                traceRing->RecordUnresolved(state.guestThreadId, dynamicNid,
                    HLE::HleTraceArgs(context), unresolvedReturn);
                if (traceRing->MarkUnresolvedDumpOnce(dynamicNid)) {
                    traceRing->DumpLast("unresolved trap NID '" + dynamicNid + "'",
                        HLE::HleTraceRing::kDumpCount);
                }
                context.SetReturn(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
                if (executionOptions.unsupportedOperationObserved)
                    executionOptions.unsupportedOperationObserved->store(true, std::memory_order_release);
                const uint64_t stackPointer = context.GetReg(HLE::CpuRegister::Rsp);
                uint64_t returnAddress = 0;
                if (!context.TryReadUInt64(stackPointer, returnAddress)) {
                    return fail("Unresolved dynamic HLE stub has no readable guest return address at " +
                                RipText(stackPointer), CpuExitReason::GuestException);
                }
                HLE::HleDiagnostics::Write(HLE::HleDiagnostic::ImportResolution,
                    "Unresolved dynamic HLE stub hit: NID '" + dynamicNid +
                    "' return=" + RipText(returnAddress) +
                    " instructions=" + std::to_string(executedInstructions) +
                    " thread=" + std::to_string(state.guestThreadId) + ".");
                context.SetReg(HLE::CpuRegister::Rsp, stackPointer + sizeof(uint64_t));
                context.rip = returnAddress;
                SyncFromContext(context, state);
                state.returned = false;
                continue;
            }
        }

        const auto unresolvedImport = inStubRange
            ? unresolvedImports.find(state.rip) : unresolvedImports.end();
        if (unresolvedImport != unresolvedImports.end()) {
            SyncToContext(state);
            if (liveThread) liveThread->SetRip(state.rip);
            const bool required = executionOptions.requiredUnresolvedImports &&
                executionOptions.requiredUnresolvedImports->contains(state.rip);
            const bool requiredStop = required && executionOptions.stopOnUnresolvedRequired;
            const uint64_t unresolvedReturn = requiredStop ? 0 : static_cast<uint64_t>(
                static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND));
            traceRing->RecordUnresolved(state.guestThreadId, unresolvedImport->second,
                HLE::HleTraceArgs(context), unresolvedReturn);
            if (traceRing->MarkUnresolvedDumpOnce(unresolvedImport->second)) {
                traceRing->DumpLast("unresolved trap NID '" + unresolvedImport->second + "'" +
                    (requiredStop ? " (required stop)" : ""),
                    HLE::HleTraceRing::kDumpCount);
            }
            if (requiredStop) {
                const uint64_t stackPointer = context.GetReg(HLE::CpuRegister::Rsp);
                uint64_t returnAddress = 0;
                (void)context.TryReadUInt64(stackPointer, returnAddress);
                if (state.observer) {
                    state.observer->OnUnresolvedRequiredImport(state.rip,
                        unresolvedImport->second, returnAddress, state.guestThreadId);
                }
                HLE::HleDiagnostics::Write(HLE::HleDiagnostic::ImportResolution,
                    "Required unresolved import hit: NID '" + unresolvedImport->second +
                    "' stub=" + RipText(state.rip) + " caller=" + RipText(returnAddress) +
                    " instructions=" + std::to_string(executedInstructions) +
                    " thread=" + std::to_string(state.guestThreadId) + ".", true);
                if (executionOptions.exitReason) {
                    executionOptions.exitReason->store(CpuExitReason::NotImplemented,
                        std::memory_order_release);
                }
                if (executionOptions.unsupportedOperationObserved) {
                    executionOptions.unsupportedOperationObserved->store(true,
                        std::memory_order_release);
                }
                outResult = HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_IMPLEMENTED;
                SyncToContext(state);
                return true;
            }
            context.SetReturn(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
            if (executionOptions.unsupportedOperationObserved)
                executionOptions.unsupportedOperationObserved->store(true, std::memory_order_release);
            const uint64_t stackPointer = context.GetReg(HLE::CpuRegister::Rsp);
            uint64_t returnAddress = 0;
            if (!context.TryReadUInt64(stackPointer, returnAddress)) {
                return fail("Unresolved HLE import has no readable guest return address at " +
                            RipText(stackPointer), CpuExitReason::GuestException);
            }
            HLE::HleDiagnostics::Write(HLE::HleDiagnostic::ImportResolution,
                "Unresolved import hit: NID '" + unresolvedImport->second +
                "' return=" + RipText(returnAddress) +
                " instructions=" + std::to_string(executedInstructions) +
                " thread=" + std::to_string(state.guestThreadId) + ".");
            context.SetReg(HLE::CpuRegister::Rsp, stackPointer + sizeof(uint64_t));
            context.rip = returnAddress;
            SyncFromContext(context, state);
            state.returned = false;
            continue;
        }

        auto block = cache_.Find(state.rip, generationKey);
        if (block) {
            // The translator caps a block at 32 instructions, each at most 15
            // bytes. Verify into a stack buffer; the old per-hit vector
            // allocation was measurable on commercial workloads.
            std::array<uint8_t, 32 * 15> current{};
            const size_t sourceSize = block->guest.sourceBytes.size();
            if (sourceSize > current.size() ||
                !context.Memory().TryRead(state.rip, current.data(), sourceSize)) {
                cache_.Invalidate(state.rip, generationKey);
                return fail("Guest code became unreadable at RIP " + RipText(state.rip), CpuExitReason::GuestException);
            }
            cache_.RecordVerifiedBytes(sourceSize);
            if (!std::equal(block->guest.sourceBytes.begin(), block->guest.sourceBytes.end(),
                            current.begin())) {
                cache_.Invalidate(state.rip, generationKey);
                block = nullptr;
            } else {
                cache_.RecordHit();
            }
        }
        if (!block) {
            BasicBlock translated;
            std::string translationError;
            if (!translator_.Translate(context.Memory(), state.rip, translated, translationError))
                return fail(translationError, CpuExitReason::NotImplemented);
            block = cache_.Compile(std::move(translated), generationKey, translationError);
            if (!block) return fail(translationError, CpuExitReason::BackendFailure);
        }
        const uint64_t count = block->guest.instructions.size();
        if (sliceInstructions != 0 &&
            (sliceInstructions >= sliceSize || count > sliceSize - sliceInstructions)) {
            ++sliceIndex;
            const uint64_t sliceHleCalls = traceRing->HleCallCount() - sliceHleCallsStart;
            const uint64_t nextThreadProgressStamp =
                ThreadProgressStamp(*traceRing, state.guestThreadId);
            const bool rangeChanged = !havePreviousSliceRange ||
                sliceMinRip != previousSliceMinRip || sliceMaxRip != previousSliceMaxRip;
            const bool threadProgress = nextThreadProgressStamp != threadProgressStamp;
            if (sliceHleCalls != 0 || rangeChanged || threadProgress) stalledSlices = 0;
            else ++stalledSlices;
            const std::string sliceRange = sliceHasBlocks
                ? RipText(sliceMinRip) + ".." + RipText(sliceMaxRip) : std::string("<none>");
            LOG_INFO("RECOMPILER",
                "Instruction slice " + std::to_string(sliceIndex) + " complete at RIP " +
                RipText(state.rip) + ": instructions=" + std::to_string(sliceInstructions) +
                " total_instructions=" + std::to_string(executedInstructions) +
                " hle_calls=" + std::to_string(sliceHleCalls) +
                " rip_range=" + sliceRange + " stalled_slices=" + std::to_string(stalledSlices) +
                " thread=" + std::to_string(state.guestThreadId) +
                "; yielding host thread, resuming at the same RIP");
            if (stalledSlices >= spinSliceLimit) {
                const std::string lastHle = traceRing->LastHleName().empty()
                    ? std::string("<none>") : traceRing->LastHleName();
                const std::string report = "Guest spin detected at RIP " + RipText(state.rip) +
                    " after " + std::to_string(stalledSlices) + " consecutive stalled slices" +
                    " (window=" + std::to_string(spinSliceLimit) + ", RIP range " + sliceRange +
                    ", slice_instructions=" + std::to_string(sliceInstructions) +
                    ", total_instructions=" + std::to_string(executedInstructions) +
                    ", hle_calls=0, guest_thread_progress=none, last_hle=" + lastHle + ")";
                LOG_WARNING("RECOMPILER", report);
                traceRing->DumpLast("guest spin detected at RIP " + RipText(state.rip) +
                    " RIP range " + sliceRange, HLE::HleTraceRing::kDumpCount);
                return fail(report, CpuExitReason::BackendFailure);
            }
            previousSliceMinRip = sliceMinRip;
            previousSliceMaxRip = sliceMaxRip;
            havePreviousSliceRange = true;
            threadProgressStamp = nextThreadProgressStamp;
            sliceInstructions = 0;
            sliceMinRip = UINT64_MAX;
            sliceMaxRip = 0;
            sliceHasBlocks = false;
            sliceHleCallsStart = traceRing->HleCallCount();
            std::this_thread::yield();
            continue;
        }
        sliceInstructions += count;
        if (sliceHasBlocks) {
            sliceMinRip = (std::min)(sliceMinRip, state.rip);
            sliceMaxRip = (std::max)(sliceMaxRip, state.rip);
        } else {
            sliceHasBlocks = true;
            sliceMinRip = state.rip;
            sliceMaxRip = state.rip;
        }
        executedInstructions += count;
        traceRing->AddInstructions(count);
        state.memoryFault = false;
        state.returned = false;
        state.trap = false;
        state.divideError = false;
        state.generalProtection = false;
        state.faultAddress = 0;
        state.cancellationRequested = false;
        if (liveThread) liveThread->SetRip(state.rip);
        block->host.entry(&state);
        cache_.RecordExecution();
        if (state.observer) {
            std::array<uint64_t, 64> addresses{};
            size_t count = block->guest.instructions.size();
            if (state.memoryFault || state.trap || state.divideError || state.generalProtection) {
                count = 0;
                for (const auto& instruction : block->guest.instructions) {
                    if (instruction.address >= state.rip) break;
                    ++count;
                }
            }
            count = (std::min)(count, addresses.size());
            for (size_t index = 0; index < count; ++index) {
                addresses[index] = block->guest.instructions[index].address;
            }
            state.observer->OnBlock(block->guest.guestAddress, addresses.data(), count,
                                    state.guestThreadId);
            if (executionOptions.traceRegLimit != 0 && count == 1 &&
                block->guest.guestAddress >= executionOptions.traceRegStart &&
                block->guest.guestAddress < executionOptions.traceRegEnd) {
                state.observer->OnInstruction(block->guest.guestAddress, state.gpr,
                    state.flags, block->guest.instructions[0].text, state.guestThreadId);
            }
        }
        if (state.cancellationRequested) {
            SyncToContext(state);
            if (executionOptions.exitReason)
                executionOptions.exitReason->store(CpuExitReason::CooperativeCancellation,
                    std::memory_order_release);
            outResult = HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED;
            return true;
        }
        if (state.memoryFault) {
            // The emitted block records the exact faulting instruction and the
            // checked helper records the rejected address. Both are preserved
            // across guest exception-handler dispatch so a retry resumes at
            // that instruction instead of replaying the thread entry.
            lastFaultAddress_ = state.faultAddress;
            lastFaultClassification_ = "memory";
            std::string mapping = "unmapped";
            for (const auto& region : state.context->Memory().SnapshotRegions()) {
                if (state.faultAddress >= region.virtualAddress &&
                    state.faultAddress - region.virtualAddress < region.memorySize) {
                    mapping = "region=<" + RipText(region.virtualAddress) + "+" +
                        RipText(region.memorySize) + "> prot=" +
                        std::to_string(static_cast<uint32_t>(region.protection));
                    break;
                }
            }
            std::string faultInstruction;
            std::string blockTrace;
            for (const auto& instruction : block->guest.instructions) {
                if (instruction.address > state.rip) break;
                blockTrace += (blockTrace.empty() ? "" : " ; ") +
                    RipText(instruction.address) + ":" + instruction.text;
                if (instruction.address == state.rip) faultInstruction = instruction.text;
            }
            std::string objectDump;
            for (unsigned index = 0; index < 4; ++index) {
                uint64_t word = 0;
                if (state.context->TryReadUInt64(state.gpr[7] + index * 8, word)) {
                    objectDump += " [rdi+" + std::to_string(index * 8) + "]=" + RipText(word);
                }
            }
            // The hash-node pointer is the other input to the failing lookup.
            for (unsigned index = 0; index < 3; ++index) {
                uint64_t word = 0;
                if (state.context->TryReadUInt64(state.gpr[6] + index * 8, word)) {
                    objectDump += " [rsi+" + std::to_string(index * 8) + "]=" + RipText(word);
                }
            }
            const std::string why = "Checked guest memory access failed in block at RIP " +
                        RipText(block->guest.guestAddress) + " (fault RIP " +
                        RipText(state.rip) +
                        (faultInstruction.empty() ? "" : " instruction='" + faultInstruction + "'") +
                        (blockTrace.empty() ? "" : " block=[" + blockTrace + "]") +
                        (objectDump.empty() ? "" : " object=" + objectDump) +
                        ", address " +
                        RipText(state.faultAddress) + ", size=" +
                        std::to_string(state.faultBits) + " bits, " +
                        (state.faultWrite ? "write" : "read") + ", rsp=" +
                        RipText(state.gpr[4]) + ", " + mapping + ", native=" +
                        state.context->Memory().DescribeNativeProtection(state.faultAddress) + ")";
            const std::string registers =
                " rax=" + RipText(state.gpr[0]) + " rcx=" + RipText(state.gpr[1]) +
                " rdx=" + RipText(state.gpr[2]) + " rbx=" + RipText(state.gpr[3]) +
                " rbp=" + RipText(state.gpr[5]) + " rsi=" + RipText(state.gpr[6]) +
                " rdi=" + RipText(state.gpr[7]) + " r8=" + RipText(state.gpr[8]) +
                " r9=" + RipText(state.gpr[9]) + " r10=" + RipText(state.gpr[10]) +
                " r11=" + RipText(state.gpr[11]) + " r12=" + RipText(state.gpr[12]) +
                " r13=" + RipText(state.gpr[13]) + " r14=" + RipText(state.gpr[14]) +
                " r15=" + RipText(state.gpr[15]);
            std::string stack = " stack=[";
            for (unsigned index = 0; index < 12; ++index) {
                uint64_t word = 0;
                if (!state.context->TryReadUInt64(state.gpr[4] + index * 8, word)) break;
                if (index != 0) stack += ",";
                stack += RipText(word);
            }
            stack += "]";
            std::string frames = " frames=[";
            uint64_t frame = state.gpr[5];
            for (unsigned index = 0; index < 12 && frame != 0; ++index) {
                uint64_t savedFrame = 0, returnAddress = 0;
                if (!state.context->TryReadUInt64(frame, savedFrame) ||
                    !state.context->TryReadUInt64(frame + 8, returnAddress)) break;
                if (index != 0) frames += ",";
                frames += RipText(returnAddress);
                if (savedFrame <= frame || savedFrame - frame > 0x100000) break;
                frame = savedFrame;
            }
            frames += "]";
            const std::string withRegisters = why + registers + stack + frames;
            HLE::HleDiagnostics::Write(HLE::HleDiagnostic::InvalidGuestPointer, withRegisters, true);
            return guestFault(withRegisters, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
        }
        if (state.divideError) {
            lastFaultClassification_ = "divide";
            const std::string why = "Guest divide error in block at RIP " +
                        RipText(state.rip);
            HLE::HleDiagnostics::Write(HLE::HleDiagnostic::HandlerFailure, why, true);
            return guestFault(why, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP);
        }
        if (state.generalProtection) {
            lastFaultClassification_ = "general-protection";
            HLE::HleDiagnostics::Write(HLE::HleDiagnostic::HandlerFailure,
                "Guest general-protection fault in block at RIP " +
                RipText(state.rip) + ".", true);
            return guestFault("Guest general-protection fault in block at RIP " +
                              RipText(state.rip),
                              HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP);
        }
        if (state.trap) {
            lastFaultClassification_ = "trap";
            HLE::HleDiagnostics::Write(HLE::HleDiagnostic::HandlerFailure,
                "Guest executed a trap (UD2 or INT 0x41) at RIP " + RipText(state.rip) + ".", true);
            return guestFault("Guest executed a trap (UD2 or INT 0x41) in block at RIP " +
                              RipText(state.rip),
                              HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP);
        }
    }
}

} // namespace Layra::Core::Cpu::Recompiler
