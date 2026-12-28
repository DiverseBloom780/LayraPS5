// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <memory>
#include <unordered_map>
#include <mutex>
#include "i_native_cpu_backend.h"
#include "../../hle/module_manager.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace Layra::Core::Cpu {

/// Direct Execution Backend for Windows x86-64.
/// Maps guest executable memory and jumps into it natively.
/// Uses Vectored Exception Handling (VEH) to trap HLE calls and errors.
class DirectExecutionBackend : public INativeCpuBackend {
public:
    DirectExecutionBackend(std::shared_ptr<HLE::ModuleManager> moduleManager);
    ~DirectExecutionBackend() override;

    std::string BackendName() const override { return "DirectExecution_Win64"; }
    std::string LastError() const override { return lastError_; }

    bool TryExecute(
        HLE::CpuContext& context,
        uint64_t entryPoint,
        HLE::Generation generation,
        const std::unordered_map<uint64_t, std::string>& importStubs,
        const std::unordered_map<std::string, uint64_t>& runtimeSymbols,
        const CpuExecutionOptions& executionOptions,
        HLE::OrbisGen2Result& outResult) override;

private:
    std::shared_ptr<HLE::ModuleManager> moduleManager_;
    std::string lastError_;

#ifdef _WIN32
    void* vehHandle_ = nullptr;
    static LONG CALLBACK VectoredExceptionHandler(PEXCEPTION_POINTERS exceptionInfo);

    // Global state for VEH (since VEH is process-wide, we track active instances)
    static std::mutex vehMutex_;
    static std::unordered_map<DWORD, DirectExecutionBackend*> activeThreads_;

    // Per-execution state
    std::unordered_map<uint64_t, HLE::ExportedFunction> importStubMap_;
    HLE::Generation currentGeneration_ = HLE::Generation::None;
    HLE::CpuContext* currentContext_ = nullptr;
    HLE::OrbisGen2Result executionResult_;
    bool isExecuting_ = false;
    CONTEXT hostThreadContext_{};
    volatile uint64_t hostFsBase_ = UINT64_MAX;
    std::shared_ptr<std::atomic_bool> cancellationToken_;
    std::shared_ptr<std::atomic<CpuExitReason>> exitReason_;
    std::shared_ptr<std::atomic_bool> unsupportedOperationObserved_;

    void BuildImportStubMap(const std::unordered_map<uint64_t, std::string>& importStubs, HLE::Generation generation);
    LONG HandleException(PEXCEPTION_POINTERS exceptionInfo);
    LONG CompleteGuestThread(PEXCEPTION_POINTERS exceptionInfo, HLE::OrbisGen2Result result,
                             CpuExitReason reason);
    void SyncContextToHost(HLE::CpuContext& ctx, PCONTEXT winCtx);
    void SyncContextFromHost(const PCONTEXT winCtx, HLE::CpuContext& ctx);
#endif
};

} // namespace Layra::Core::Cpu
