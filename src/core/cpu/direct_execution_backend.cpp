// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "direct_execution_backend.h"
#include "../../logging/log.h"
#include "../../hle/hle_dispatch.h"
#include "../../hle/hle_diagnostics.h"
#include "../../hle/hle_trace_ring.h"
#include "../../hle/guest_thread_execution.h"
#include "../../hle/dynamic_hle_stubs.h"
#include <stdexcept>
#include <iomanip>
#include <sstream>
#include <vector>

namespace Layra::Core::Cpu {

#ifdef _WIN32
extern "C" uint64_t LayraReadFsBase();
extern "C" void LayraWriteFsBase(uint64_t base);

namespace {
constexpr DWORD kPfReadWriteFsGsBaseAvailable = 22;
constexpr uint64_t kUnsetFsBase = UINT64_MAX;

std::string Hex(uint64_t value) {
    std::ostringstream stream;
    stream << std::hex << std::uppercase << value;
    return stream.str();
}

struct ScopedExecutableCode {
    void* address = nullptr;
    ~ScopedExecutableCode() { if (address) VirtualFree(address, 0, MEM_RELEASE); }
};

void AppendImmediate64(std::vector<uint8_t>& code, uint64_t value) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(&value);
    code.insert(code.end(), bytes, bytes + sizeof(value));
}

void* CreateGuestFsBootstrap(uint64_t guestFsBase, uint64_t entryPoint, volatile uint64_t* hostFsBaseSlot) {
    std::vector<uint8_t> code;
    code.reserve(40);
    const uint8_t saveRaxR11[] = {0x50, 0x41, 0x53};
    const uint8_t readFsBase[] = {0xF3, 0x48, 0x0F, 0xAE, 0xC0}; // RDFSBASE RAX
    const uint8_t storeHostBase[] = {0x49, 0xBB}; // MOV R11, imm64
    const uint8_t writeHostBase[] = {0x49, 0x89, 0x03}; // MOV [R11], RAX
    const uint8_t writeGuestBasePrefix[] = {0x48, 0xB8}; // MOV RAX, imm64
    const uint8_t writeFsBase[] = {0xF3, 0x48, 0x0F, 0xAE, 0xD0}; // WRFSBASE RAX
    const uint8_t restoreRaxR11[] = {0x41, 0x5B, 0x58};
    const uint8_t pushRax[] = {0x50};
    const uint8_t jumpTargetPrefix[] = {0x48, 0xB8};
    const uint8_t exchangeStackRax[] = {0x48, 0x87, 0x04, 0x24};
    const uint8_t ret[] = {0xC3};
    auto append = [&](const uint8_t* bytes, size_t size) { code.insert(code.end(), bytes, bytes + size); };
    append(saveRaxR11, sizeof(saveRaxR11));
    append(readFsBase, sizeof(readFsBase));
    append(storeHostBase, sizeof(storeHostBase));
    AppendImmediate64(code, reinterpret_cast<uint64_t>(const_cast<uint64_t*>(hostFsBaseSlot)));
    append(writeHostBase, sizeof(writeHostBase));
    append(writeGuestBasePrefix, sizeof(writeGuestBasePrefix));
    AppendImmediate64(code, guestFsBase);
    append(writeFsBase, sizeof(writeFsBase));
    append(restoreRaxR11, sizeof(restoreRaxR11));
    append(pushRax, sizeof(pushRax));
    append(jumpTargetPrefix, sizeof(jumpTargetPrefix));
    AppendImmediate64(code, entryPoint);
    append(exchangeStackRax, sizeof(exchangeStackRax));
    append(ret, sizeof(ret));

    void* allocation = VirtualAlloc(nullptr, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!allocation) return nullptr;
    std::memcpy(allocation, code.data(), code.size());
    DWORD oldProtection = 0;
    if (!VirtualProtect(allocation, 0x1000, PAGE_EXECUTE_READ, &oldProtection)) {
        VirtualFree(allocation, 0, MEM_RELEASE);
        return nullptr;
    }
    if (!FlushInstructionCache(GetCurrentProcess(), allocation, code.size())) {
        VirtualFree(allocation, 0, MEM_RELEASE);
        return nullptr;
    }
    return allocation;
}
}
#endif

#ifdef _WIN32

std::mutex DirectExecutionBackend::vehMutex_;
std::unordered_map<DWORD, DirectExecutionBackend*> DirectExecutionBackend::activeThreads_;

DirectExecutionBackend::DirectExecutionBackend(std::shared_ptr<HLE::ModuleManager> moduleManager)
    : moduleManager_(std::move(moduleManager))
{
    vehHandle_ = AddVectoredExceptionHandler(1, VectoredExceptionHandler);
    if (!vehHandle_) {
        throw std::runtime_error("Failed to register Vectored Exception Handler.");
    }
}

DirectExecutionBackend::~DirectExecutionBackend() {
    if (vehHandle_) {
        RemoveVectoredExceptionHandler(vehHandle_);
    }
}

void DirectExecutionBackend::BuildImportStubMap(const std::unordered_map<uint64_t, std::string>& importStubs, HLE::Generation generation) {
    importStubMap_.clear();
    currentGeneration_ = generation;
    for (const auto& [addr, nid] : importStubs) {
        HLE::ExportedFunction exportFunc;
        if (moduleManager_->TryGetExport(nid, generation, exportFunc)) {
            importStubMap_[addr] = exportFunc;
        } else {
            HLE::ExportedFunction unresolved;
            unresolved.nid = nid;
            unresolved.name = "<unresolved>";
            unresolved.libraryName = "<unknown library>";
            unresolved.generation = generation;
            importStubMap_[addr] = unresolved;
            HLE::HleDiagnostics::Write(HLE::HleDiagnostic::ImportResolution,
                "Unresolved import NID '" + nid + "' for requested generation " +
                std::to_string(static_cast<uint32_t>(generation)) +
                ". Library identity is not available in the current import table.");
        }
    }
}

// Win32 Thread Entry Point
static DWORD WINAPI GuestThreadProc(LPVOID lpParam) {
    (void)lpParam;
    // This thread's execution is entirely managed via SetThreadContext before resuming.
    // It will immediately start executing at the guest entry point.
    // If it reaches here, something went wrong, or it's a dummy proc.
    return 0;
}

bool DirectExecutionBackend::TryExecute(
    HLE::CpuContext& context,
    uint64_t entryPoint,
    HLE::Generation generation,
    const std::unordered_map<uint64_t, std::string>& importStubs,
    const std::unordered_map<std::string, uint64_t>& runtimeSymbols,
    const CpuExecutionOptions& executionOptions,
    HLE::OrbisGen2Result& outResult)
{
    (void)runtimeSymbols;
    static std::atomic_bool experimentalExecutionWarningIssued{false};
    if (!experimentalExecutionWarningIssued.exchange(true, std::memory_order_acq_rel)) {
        LOG_WARNING("BACKEND", "Unrestricted native guest execution is experimental: this backend does not decode or mediate guest system instructions, FSGSBASE writes, indirect branches, or self-modifying code.");
    }
    if (executionOptions.IsCancellationRequested()) {
        if (executionOptions.exitReason) {
            executionOptions.exitReason->store(CpuExitReason::CooperativeCancellation,
                std::memory_order_release);
        }
        outResult = HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED;
        return true;
    }
    ScopedExecutableCode fsBootstrap;
    if (context.fsBase != 0) {
        if (!IsProcessorFeaturePresent(kPfReadWriteFsGsBaseAvailable)) {
            lastError_ = "Guest FS-base execution requires Windows FSGSBASE support (PF_RDWRFSGSBASE_AVAILABLE).";
            HLE::HleDiagnostics::Write(HLE::HleDiagnostic::DispatchFailure, lastError_, true);
            return false;
        }
        hostFsBase_ = kUnsetFsBase;
        fsBootstrap.address = CreateGuestFsBootstrap(context.fsBase, entryPoint, &hostFsBase_);
        if (!fsBootstrap.address) {
            hostFsBase_ = kUnsetFsBase;
            lastError_ = "Could not allocate the guarded guest FS-base bootstrap thunk.";
            HLE::HleDiagnostics::Write(HLE::HleDiagnostic::DispatchFailure, lastError_, true);
            return false;
        }
    }
    BuildImportStubMap(importStubs, generation);

    if (context.guestThreadId == 0) {
        context.guestThreadId = HLE::GuestThreadExecution::CurrentGuestThreadHandle();
    }
    currentContext_ = &context;
    executionResult_ = HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP;
    isExecuting_ = true;
    cancellationToken_ = executionOptions.cancellationToken;
    exitReason_ = executionOptions.exitReason;
    unsupportedOperationObserved_ = executionOptions.unsupportedOperationObserved;
    if (exitReason_) exitReason_->store(CpuExitReason::None, std::memory_order_release);

    // Create a suspended thread to act as the guest CPU core.
    DWORD threadId;
    HANDLE hThread = CreateThread(nullptr, 0, GuestThreadProc, nullptr, CREATE_SUSPENDED, &threadId);
    if (!hThread) {
        lastError_ = "Failed to create guest thread.";
        HLE::HleDiagnostics::Write(HLE::HleDiagnostic::DispatchFailure, lastError_, true);
        isExecuting_ = false;
        currentContext_ = nullptr;
        cancellationToken_.reset();
        exitReason_.reset();
        unsupportedOperationObserved_.reset();
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(vehMutex_);
        activeThreads_[threadId] = this;
    }

    auto finishFailedSetup = [&](bool restoreHostContext) {
        bool canResume = true;
        if (restoreHostContext && !SetThreadContext(hThread, &hostThreadContext_)) {
            HLE::HleDiagnostics::Write(HLE::HleDiagnostic::DispatchFailure,
                "Could not restore the worker's original context during setup recovery.", true);
        }
        if (canResume && ResumeThread(hThread) == static_cast<DWORD>(-1)) {
            canResume = false;
        }
        if (!canResume) {
            HLE::HleDiagnostics::Write(HLE::HleDiagnostic::DispatchFailure,
                "Could not resume the guest worker; forced thread termination is disabled.", true);
        }
        if (canResume && WaitForSingleObject(hThread, INFINITE) != WAIT_OBJECT_0) {
            HLE::HleDiagnostics::Write(HLE::HleDiagnostic::DispatchFailure,
                "Waiting for a failed guest worker failed; forced thread termination is disabled.", true);
        }
        {
            std::lock_guard<std::mutex> lock(vehMutex_);
            activeThreads_.erase(threadId);
        }
        CloseHandle(hThread);
        isExecuting_ = false;
        currentContext_ = nullptr;
        cancellationToken_.reset();
        exitReason_.reset();
        unsupportedOperationObserved_.reset();
    };

    CONTEXT winCtx = {0};
    winCtx.ContextFlags = CONTEXT_FULL;

    // Retrieve base thread context
    if (!GetThreadContext(hThread, &winCtx)) {
        lastError_ = "Failed to get thread context.";
        HLE::HleDiagnostics::Write(HLE::HleDiagnostic::DispatchFailure, lastError_, true);
        finishFailedSetup(false);
        return false;
    }

    // Keep the suspended Windows start context. Guest code runs on the mapped
    // guest stack, so terminal exceptions must restore this context before the
    // worker exits; terminating from inside VEH bypasses normal thread return.
    hostThreadContext_ = winCtx;

    // Initialize with guest context
    SyncContextToHost(context, &winCtx);
    winCtx.Rip = fsBootstrap.address
        ? reinterpret_cast<DWORD64>(fsBootstrap.address) : entryPoint;

    if (!SetThreadContext(hThread, &winCtx)) {
        lastError_ = "Failed to set thread context.";
        HLE::HleDiagnostics::Write(HLE::HleDiagnostic::DispatchFailure, lastError_, true);
        finishFailedSetup(true);
        return false;
    }

    LOG_INFO("BACKEND", "Starting guest thread ID " + std::to_string(threadId));
    if (ResumeThread(hThread) == static_cast<DWORD>(-1)) {
        lastError_ = "Failed to resume guest thread.";
        HLE::HleDiagnostics::Write(HLE::HleDiagnostic::DispatchFailure, lastError_, true);
        finishFailedSetup(true);
        return false;
    }

    // Wait for guest thread to finish or trap
    if (WaitForSingleObject(hThread, INFINITE) != WAIT_OBJECT_0) {
        lastError_ = "Waiting for the guest thread failed.";
        HLE::HleDiagnostics::Write(HLE::HleDiagnostic::DispatchFailure, lastError_, true);
        executionResult_ = HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP;
    }

    {
        std::lock_guard<std::mutex> lock(vehMutex_);
        activeThreads_.erase(threadId);
    }

    CloseHandle(hThread);

    hostFsBase_ = kUnsetFsBase;

    outResult = executionResult_;
    isExecuting_ = false;
    currentContext_ = nullptr;
    cancellationToken_.reset();
    exitReason_.reset();
    unsupportedOperationObserved_.reset();
    return true;
}

LONG CALLBACK DirectExecutionBackend::VectoredExceptionHandler(PEXCEPTION_POINTERS exceptionInfo) {
    DWORD threadId = GetCurrentThreadId();
    DirectExecutionBackend* backend = nullptr;

    {
        std::lock_guard<std::mutex> lock(vehMutex_);
        auto it = activeThreads_.find(threadId);
        if (it != activeThreads_.end()) {
            backend = it->second;
        }
    }

    if (backend && backend->isExecuting_) {
        return backend->HandleException(exceptionInfo);
    }

    return EXCEPTION_CONTINUE_SEARCH;
}

LONG DirectExecutionBackend::HandleException(PEXCEPTION_POINTERS exceptionInfo) {
    struct FsTransition {
        bool active = false;
        bool restoreGuest = true;
        uint64_t guestFsBase = 0;
        ~FsTransition() {
            if (active && restoreGuest) LayraWriteFsBase(guestFsBase);
        }
    } fsTransition;
    if (hostFsBase_ != kUnsetFsBase) {
        fsTransition.active = true;
        fsTransition.guestFsBase = LayraReadFsBase();
        currentContext_->fsBase = fsTransition.guestFsBase;
        LayraWriteFsBase(hostFsBase_);
    }
    auto complete = [&](HLE::OrbisGen2Result result, CpuExitReason reason) {
        fsTransition.restoreGuest = false;
        return CompleteGuestThread(exceptionInfo, result, reason);
    };
    uint64_t rip = exceptionInfo->ContextRecord->Rip;
    DWORD code = exceptionInfo->ExceptionRecord->ExceptionCode;

    if (cancellationToken_ && cancellationToken_->load(std::memory_order_acquire) &&
        (code == EXCEPTION_ILLEGAL_INSTRUCTION || code == EXCEPTION_BREAKPOINT ||
         code == EXCEPTION_ACCESS_VIOLATION)) {
        return complete(
            HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED,
            CpuExitReason::CooperativeCancellation);
    }

    // Is it an import stub trap? (We use UD2: 0x0F 0x0B which throws EXCEPTION_ILLEGAL_INSTRUCTION)
    // Or int 3 (0xCC) which throws EXCEPTION_BREAKPOINT
    if (code == EXCEPTION_ILLEGAL_INSTRUCTION || code == EXCEPTION_BREAKPOINT) {
        HLE::ExportedFunction resolvedExport;
        const HLE::ExportedFunction* exportPtr = nullptr;
        const auto it = importStubMap_.find(rip);
        if (it != importStubMap_.end()) {
            exportPtr = &it->second;
        } else if (HLE::DynamicHleStubs::InRange(rip)) {
            std::string dynamicNid;
            if (HLE::DynamicHleStubs::Instance().TryGetNid(rip, dynamicNid)) {
                if (moduleManager_ &&
                    moduleManager_->TryGetExport(dynamicNid, currentGeneration_, resolvedExport)) {
                    exportPtr = &resolvedExport;
                } else {
                    resolvedExport.nid = dynamicNid;
                    resolvedExport.name = "<unresolved>";
                    resolvedExport.libraryName = "<unknown library>";
                    resolvedExport.generation = currentGeneration_;
                    exportPtr = &resolvedExport;
                }
            }
        }
        if (exportPtr != nullptr) {
            if (cancellationToken_ && cancellationToken_->load(std::memory_order_acquire)) {
                return complete(
                    HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED,
                    CpuExitReason::CooperativeCancellation);
            }
            const auto& exportFunc = *exportPtr;

            // Sync host registers into CpuContext
            SyncContextFromHost(exceptionInfo->ContextRecord, *currentContext_);

            if (exportFunc.handler) {
                // The HLE ABI is context based. A handler may set RAX directly (including
                // a return value wider than int); use its int result only as a fallback.
                const auto invocation = HLE::InvokeHleHandler(exportFunc, *currentContext_);
                if (invocation.threw) {
                    HLE::HleDiagnostics::Write(HLE::HleDiagnostic::HandlerFailure,
                        "Handler " + exportFunc.libraryName + "!" + exportFunc.name +
                        " (NID " + exportFunc.nid + ") threw: " + invocation.error, true);
                } else if (currentContext_->GetReg(HLE::CpuRegister::Rax) ==
                    static_cast<uint64_t>(static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_IMPLEMENTED))) {
                    HLE::HleDiagnostics::Write(HLE::HleDiagnostic::Unsupported,
                        "Unsupported HLE export " + exportFunc.libraryName + "!" + exportFunc.name +
                        " (NID " + exportFunc.nid + ").");
                } else if (currentContext_->GetReg(HLE::CpuRegister::Rax) ==
                    static_cast<uint64_t>(static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT))) {
                    HLE::HleDiagnostics::Write(HLE::HleDiagnostic::InvalidGuestPointer,
                        "HLE export " + exportFunc.libraryName + "!" + exportFunc.name + " (NID " +
                        exportFunc.nid + ") reported a guest memory fault.");
                }
                if (unsupportedOperationObserved_ &&
                    currentContext_->GetReg(HLE::CpuRegister::Rax) ==
                        static_cast<uint64_t>(static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_IMPLEMENTED))) {
                    unsupportedOperationObserved_->store(true, std::memory_order_release);
                }
            } else {
                const uint64_t unresolvedReturn = static_cast<uint64_t>(
                    static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND));
                HLE::HleTraceRing::Instance().RecordUnresolved(
                    HLE::HleTraceThreadId(*currentContext_), exportFunc.nid,
                    HLE::HleTraceArgs(*currentContext_), unresolvedReturn);
                if (HLE::HleTraceRing::Instance().MarkUnresolvedDumpOnce(exportFunc.nid)) {
                    HLE::HleTraceRing::Instance().DumpLast(
                        "unresolved trap NID '" + exportFunc.nid + "'",
                        HLE::HleTraceRing::kDumpCount);
                }
                HLE::HleDiagnostics::Write(HLE::HleDiagnostic::ImportResolution,
                    "Unresolved import hit: NID '" + exportFunc.nid + "'.");
                currentContext_->SetReturn(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
                if (unsupportedOperationObserved_) {
                    unsupportedOperationObserved_->store(true, std::memory_order_release);
                }
            }

            // A fatal HLE request ends the entry instead of returning to the
            // instruction after the noreturn call (frequently UD2).
            if (currentContext_->WasEntryExitRequested()) {
                const int32_t exitCode = currentContext_->EntryExitCode();
                currentContext_->ClearEntryExitRequest();
                return complete(static_cast<HLE::OrbisGen2Result>(exitCode),
                    CpuExitReason::GuestRequestedExit);
            }

            // Sync CpuContext back into host registers
            SyncContextToHost(*currentContext_, exceptionInfo->ContextRecord);

            // Simulate RET instruction to return to guest caller
            uint64_t rsp = exceptionInfo->ContextRecord->Rsp;
            uint64_t retAddress = 0;
            if (currentContext_->TryReadUInt64(rsp, retAddress)) {
                exceptionInfo->ContextRecord->Rip = retAddress;
                exceptionInfo->ContextRecord->Rsp = rsp + 8; // Pop return address
                return EXCEPTION_CONTINUE_EXECUTION;
            } else {
                LOG_ERROR("BACKEND", "Failed to read return address from stack.");
                return complete(
                    HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT,
                    CpuExitReason::GuestException);
            }
        }

        // Check if it's the ReturnToHost stub
        if (rip == 0x7FFDC0000000ULL) { // kReturnToHostStubBaseAddress
            LOG_INFO("BACKEND", "Guest reached ReturnToHost stub.");
            SyncContextFromHost(exceptionInfo->ContextRecord, *currentContext_);
            const bool cancelled = cancellationToken_ && cancellationToken_->load(std::memory_order_acquire);
            return complete(
                cancelled ? HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED : HLE::OrbisGen2Result::ORBIS_GEN2_OK,
                cancelled ? CpuExitReason::CooperativeCancellation : CpuExitReason::ThreadTerminated);
        }

        if (rip == 0x7FFDD0000000ULL) { // kProgramExitStubBaseAddress
            SyncContextFromHost(exceptionInfo->ContextRecord, *currentContext_);
            return complete(HLE::OrbisGen2Result::ORBIS_GEN2_OK,
                CpuExitReason::GuestRequestedExit);
        }
    }

    if (code == EXCEPTION_ACCESS_VIOLATION) {
        const auto* registers = exceptionInfo->ContextRecord;
        LOG_ERROR("BACKEND", "Memory fault at RIP 0x" + Hex(rip) +
                             " accessing 0x" + Hex(exceptionInfo->ExceptionRecord->ExceptionInformation[1]) +
                             " RAX=0x" + Hex(registers->Rax) +
                             " RCX=0x" + Hex(registers->Rcx) +
                             " RDX=0x" + Hex(registers->Rdx) +
                             " RSI=0x" + Hex(registers->Rsi) +
                             " RDI=0x" + Hex(registers->Rdi) +
                             " RBP=0x" + Hex(registers->Rbp) +
                             " R13=0x" + Hex(registers->R13) +
                             " R14=0x" + Hex(registers->R14) +
                             " R15=0x" + Hex(registers->R15) +
                             " RSP=0x" + Hex(registers->Rsp));
        SyncContextFromHost(exceptionInfo->ContextRecord, *currentContext_);
        HLE::HleTraceRing::Instance().DumpLast(
            "guest fault at RIP 0x" + Hex(rip), HLE::HleTraceRing::kDumpCount);
        return complete(
            HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT,
            CpuExitReason::GuestException);
    }

    // Unhandled exception, let it crash or exit thread
    LOG_ERROR("BACKEND", "Unhandled exception " + std::to_string(code) + " at RIP 0x" + std::to_string(rip));
    HLE::HleTraceRing::Instance().DumpLast(
        "unsupported exception at RIP 0x" + Hex(rip), HLE::HleTraceRing::kDumpCount);
    return complete(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP,
        CpuExitReason::GuestException);
}

LONG DirectExecutionBackend::CompleteGuestThread(
    PEXCEPTION_POINTERS exceptionInfo,
    HLE::OrbisGen2Result result,
    CpuExitReason reason)
{
    executionResult_ = result;
    if (exitReason_) exitReason_->store(reason, std::memory_order_release);
    if (hostFsBase_ != kUnsetFsBase) {
        LayraWriteFsBase(hostFsBase_);
        if (LayraReadFsBase() != hostFsBase_) {
            lastError_ = "Native worker failed to restore its original FS base before termination.";
            HLE::HleDiagnostics::Write(HLE::HleDiagnostic::DispatchFailure, lastError_, true);
            executionResult_ = HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP;
            if (exitReason_) exitReason_->store(CpuExitReason::BackendFailure, std::memory_order_release);
        }
    }
    *exceptionInfo->ContextRecord = hostThreadContext_;
    return EXCEPTION_CONTINUE_EXECUTION;
}

void DirectExecutionBackend::SyncContextToHost(HLE::CpuContext& ctx, PCONTEXT winCtx) {
    winCtx->Rax = ctx.GetReg(HLE::CpuRegister::Rax);
    winCtx->Rcx = ctx.GetReg(HLE::CpuRegister::Rcx);
    winCtx->Rdx = ctx.GetReg(HLE::CpuRegister::Rdx);
    winCtx->Rbx = ctx.GetReg(HLE::CpuRegister::Rbx);
    winCtx->Rsp = ctx.GetReg(HLE::CpuRegister::Rsp);
    winCtx->Rbp = ctx.GetReg(HLE::CpuRegister::Rbp);
    winCtx->Rsi = ctx.GetReg(HLE::CpuRegister::Rsi);
    winCtx->Rdi = ctx.GetReg(HLE::CpuRegister::Rdi);
    winCtx->R8  = ctx.GetReg(HLE::CpuRegister::R8);
    winCtx->R9  = ctx.GetReg(HLE::CpuRegister::R9);
    winCtx->R10 = ctx.GetReg(HLE::CpuRegister::R10);
    winCtx->R11 = ctx.GetReg(HLE::CpuRegister::R11);
    winCtx->R12 = ctx.GetReg(HLE::CpuRegister::R12);
    winCtx->R13 = ctx.GetReg(HLE::CpuRegister::R13);
    winCtx->R14 = ctx.GetReg(HLE::CpuRegister::R14);
    winCtx->R15 = ctx.GetReg(HLE::CpuRegister::R15);
    winCtx->EFlags = static_cast<DWORD>(ctx.rflags);
    for (int i = 0; i < 16; ++i) {
        uint64_t low = 0, high = 0;
        ctx.GetXmmRegister(i, low, high);
        winCtx->FltSave.XmmRegisters[i].Low = low;
        winCtx->FltSave.XmmRegisters[i].High = static_cast<LONG64>(high);
    }
    winCtx->MxCsr = ctx.mxcsr;
}

void DirectExecutionBackend::SyncContextFromHost(const PCONTEXT winCtx, HLE::CpuContext& ctx) {
    ctx.SetReg(HLE::CpuRegister::Rax, winCtx->Rax);
    ctx.SetReg(HLE::CpuRegister::Rcx, winCtx->Rcx);
    ctx.SetReg(HLE::CpuRegister::Rdx, winCtx->Rdx);
    ctx.SetReg(HLE::CpuRegister::Rbx, winCtx->Rbx);
    ctx.SetReg(HLE::CpuRegister::Rsp, winCtx->Rsp);
    ctx.SetReg(HLE::CpuRegister::Rbp, winCtx->Rbp);
    ctx.SetReg(HLE::CpuRegister::Rsi, winCtx->Rsi);
    ctx.SetReg(HLE::CpuRegister::Rdi, winCtx->Rdi);
    ctx.SetReg(HLE::CpuRegister::R8,  winCtx->R8);
    ctx.SetReg(HLE::CpuRegister::R9,  winCtx->R9);
    ctx.SetReg(HLE::CpuRegister::R10, winCtx->R10);
    ctx.SetReg(HLE::CpuRegister::R11, winCtx->R11);
    ctx.SetReg(HLE::CpuRegister::R12, winCtx->R12);
    ctx.SetReg(HLE::CpuRegister::R13, winCtx->R13);
    ctx.SetReg(HLE::CpuRegister::R14, winCtx->R14);
    ctx.SetReg(HLE::CpuRegister::R15, winCtx->R15);
    ctx.rflags = winCtx->EFlags;
    ctx.rip = winCtx->Rip;
    for (int i = 0; i < 16; ++i) {
        ctx.SetXmmRegister(i,
            winCtx->FltSave.XmmRegisters[i].Low,
            static_cast<uint64_t>(winCtx->FltSave.XmmRegisters[i].High));
    }
    ctx.mxcsr = winCtx->MxCsr;
}

#endif

} // namespace Layra::Core::Cpu
