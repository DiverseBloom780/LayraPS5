// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "cpu_dispatcher.h"
#include "../../logging/log.h"
#include "cpu_backend.h"
#include <stdexcept>
#include <cstring>
#include <algorithm>

namespace Layra::Core::Cpu {

// Memory layout constants matching SharpEmu.
constexpr uint64_t kStackBaseAddress = 0x7FFFF0000000ULL;
constexpr uint64_t kStackSize = 0x00200000ULL; // 2MB
constexpr uint64_t kTlsBaseAddress = 0x7FFE00000000ULL;
constexpr uint64_t kTlsSize = 0x00010000ULL; // 64KB
constexpr uint64_t kTlsPrefixSize = 0x00001000ULL;
constexpr uint64_t kProgramExitStubBaseAddress = 0x7FFDD0000000ULL;
constexpr uint64_t kReturnToHostStubBaseAddress = 0x7FFDC0000000ULL;
constexpr uint64_t kReturnToHostStubStride = 0x01000000ULL;

CpuDispatcher::CpuDispatcher(
    std::shared_ptr<Memory::NativeVirtualMemory> virtualMemory,
    std::shared_ptr<HLE::ModuleManager> moduleManager,
    std::shared_ptr<ICpuBackend> cpuBackend)
    : virtualMemory_(std::move(virtualMemory))
    , moduleManager_(std::move(moduleManager))
    , cpuBackend_(std::move(cpuBackend))
{
    if (!cpuBackend_) {
        // The production guest engine is the dynamic recompiler. Native
        // execution is only reachable by explicitly constructing it.
        cpuBackend_ = CreateCpuBackend(CpuBackendKind::Recompiler, moduleManager_);
    }
}

HLE::OrbisGen2Result CpuDispatcher::DispatchEntry(
    uint64_t entryPoint,
    HLE::Generation generation,
    const std::unordered_map<uint64_t, std::string>& importStubs,
    const std::unordered_map<std::string, uint64_t>& runtimeSymbols,
    const std::string& processImageName,
    CpuExecutionOptions executionOptions)
{
    return Dispatch(entryPoint, generation, importStubs, runtimeSymbols, processImageName,
                    executionOptions, true);
}

HLE::OrbisGen2Result CpuDispatcher::DispatchFunction(
    uint64_t functionAddress,
    HLE::Generation generation,
    const std::unordered_map<uint64_t, std::string>& importStubs,
    const std::unordered_map<std::string, uint64_t>& runtimeSymbols,
    CpuExecutionOptions executionOptions)
{
    return Dispatch(functionAddress, generation, importStubs, runtimeSymbols, {},
                    executionOptions, false);
}

HLE::OrbisGen2Result CpuDispatcher::Dispatch(
    uint64_t entryPoint,
    HLE::Generation generation,
    const std::unordered_map<uint64_t, std::string>& importStubs,
    const std::unordered_map<std::string, uint64_t>& runtimeSymbols,
    const std::string& processImageName,
    CpuExecutionOptions executionOptions,
    bool processEntry)
{
    LOG_INFO("DISPATCHER", "Dispatch STARTING backend=" +
        std::string(cpuBackend_ ? cpuBackend_->BackendName() : "<none>") +
        " entry=0x" + std::to_string(entryPoint));
    lastError_.clear();
    lastExitReason_ = CpuExitReason::None;
    if (executionOptions.exitReason) {
        executionOptions.exitReason->store(CpuExitReason::None, std::memory_order_release);
    }
    if (executionOptions.IsCancellationRequested()) {
        if (executionOptions.exitReason) {
            executionOptions.exitReason->store(CpuExitReason::CooperativeCancellation, std::memory_order_release);
        }
        return HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED;
    }
    if (!cpuBackend_) {
        lastError_ = std::string("CPU backend '") + CpuBackendKindName(CpuBackendKind::Recompiler) +
            "' is unavailable on this host.";
        if (executionOptions.exitReason) {
            executionOptions.exitReason->store(CpuExitReason::BackendFailure, std::memory_order_release);
        }
        LOG_ERROR("DISPATCHER", lastError_);
        return HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP;
    }

    auto setupFailure = [&](const std::string& diagnostic) {
        lastError_ = diagnostic;
        if (executionOptions.exitReason) {
            executionOptions.exitReason->store(CpuExitReason::BackendFailure, std::memory_order_release);
        }
        LOG_ERROR("DISPATCHER", diagnostic);
        return HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT;
    };

    uint64_t stackBase = TryMapStackRegion();
    if (stackBase == 0) {
        return setupFailure("Failed to map guest stack region.");
    }

    uint64_t tlsBase = guestTlsContext_ ? guestTlsContext_->ThreadPointer() : TryMapTlsRegion();
    if (tlsBase == 0) {
        return setupFailure("Failed to map guest TLS region.");
    }

    HLE::CpuContext context(*virtualMemory_, generation, executionOptions.cancellationToken);
    context.rip = entryPoint;
    context.rflags = 0x202; // IF flag set
    // A logical TLS context and the synthesized compatibility TCB both describe
    // guest-visible TLS. Kernel ABI exports write errno at fsBase+0x40, so the
    // compatibility TCB must be addressable through FS even for modules that do
    // not carry PT_TLS.
    context.fsBase = tlsBase;
    context.gsBase = 0; // Windows GS remains the host TEB; guest static TLS uses FS.
    if (guestTlsContext_) {
        const auto logicalTlsContext = guestTlsContext_;
        context.tlsAddressResolver = [logicalTlsContext](uint32_t moduleId, uint64_t offset) {
            return logicalTlsContext->ResolveAddress(moduleId, offset);
        };
    }

    // FreeBSD/PS5 startup code expects a minimally initialized TCB at FS:0
    // and uses the static TLS area before making its first import call.
    // Leaving these words zero makes libc startup follow invalid TLS links.
    if (!guestTlsContext_ && (!context.TryWriteUInt64(tlsBase - 0xF0, 0) ||
        !context.TryWriteUInt64(tlsBase + 0x00, tlsBase) ||
        !context.TryWriteUInt64(tlsBase + 0x10, tlsBase) ||
        !context.TryWriteUInt64(tlsBase + 0x28, 0xC0DEC0DECAFEBA00ULL) ||
        !context.TryWriteUInt64(tlsBase + 0x800, 0xC0DEC0DECAFEBA00ULL) ||
        !context.TryWriteUInt64(tlsBase + 0x810, 0xC0DEC0DECAFEBA00ULL) ||
        !context.TryWriteUInt64(tlsBase + 0x60, tlsBase))) {
        return setupFailure("Failed to initialize guest TLS/TCB.");
    }

    uint64_t programExitStubAddress = TryMapProgramExitStubRegion();
    if (programExitStubAddress == 0) {
        return setupFailure("Failed to map program-exit stub region.");
    }

    uint64_t returnToHostStubAddress = TryMapReturnToHostStubRegion();
    if (returnToHostStubAddress == 0) {
        return setupFailure("Failed to map ReturnToHost stub region.");
    }

    // Set RSP to top of stack, minus 8 for return address
    uint64_t rsp = stackBase + kStackSize - sizeof(uint64_t);
    context.SetReg(HLE::CpuRegister::Rsp, rsp);

    // Write return address to stack
    if (!context.TryWriteUInt64(rsp, returnToHostStubAddress)) {
        return setupFailure("Failed to write guest return address to stack.");
    }

    // Seed the caller frame used by the CRT's frame-pointer unwinding.  A
    // zero RBP is not a valid guest frame boundary; startup code can execute
    // a `leave` before returning to the host and would otherwise pivot RSP to
    // an invalid address (the original -1 fault).
    const uint64_t sentinelFrame = (rsp - 0x20) & ~0xFULL;
    const uint64_t sentinelRsp = sentinelFrame - sizeof(uint64_t);
    if (!context.TryWriteUInt64(sentinelFrame, 0) ||
        !context.TryWriteUInt64(sentinelFrame + 8, 0) ||
        !context.TryWriteUInt64(sentinelRsp, 0)) {
        return setupFailure("Failed to initialize guest frame sentinel.");
    }
    context.SetReg(HLE::CpuRegister::Rbp, sentinelFrame);
    context.SetReg(HLE::CpuRegister::Rsp, sentinelRsp);

    if (processEntry) {
        // Process startup receives a small argument frame in RDI. Function
        // initializers instead enter with no arguments and a return address
        // at the top of the guest stack.
        const std::string imageName = processImageName.empty() ? "eboot.bin" : processImageName;
        const uint64_t nameAddress = (sentinelRsp - imageName.size() - 1) & ~0xFULL;
        const uint64_t paramsAddress = (nameAddress - 0x20) & ~0xFULL;
        const uint64_t entryRsp = paramsAddress - sizeof(uint64_t);
        const uint8_t zero = 0;
        if (!context.Memory().TryWrite(nameAddress, reinterpret_cast<const uint8_t*>(imageName.c_str()), imageName.size()) ||
            !context.Memory().TryWrite(nameAddress + imageName.size(), &zero, 1)) {
            return setupFailure("Failed to write process image name to guest stack.");
        }

        auto writeU32 = [&](uint64_t address, uint32_t value) {
            return context.Memory().TryWrite(address, reinterpret_cast<const uint8_t*>(&value), sizeof(value));
        };
        if (!writeU32(paramsAddress, 1) ||
            !writeU32(paramsAddress + 4, 0) ||
            !context.TryWriteUInt64(paramsAddress + 8, nameAddress) ||
            !context.TryWriteUInt64(paramsAddress + 16, 0) ||
            !context.TryWriteUInt64(paramsAddress + 24, 0) ||
            !context.TryWriteUInt64(entryRsp, returnToHostStubAddress)) {
            return setupFailure("Failed to write process entry frame.");
        }
        context.SetReg(HLE::CpuRegister::Rsp, entryRsp);
        context.SetReg(HLE::CpuRegister::Rdi, paramsAddress);
        // PS5 process entry ABI: rdi=entry parameters, rsi=exit handler.
        context.SetReg(HLE::CpuRegister::Rsi, programExitStubAddress);
        context.SetReg(HLE::CpuRegister::Rdx, 0);
    } else {
        context.SetReg(HLE::CpuRegister::Rsp, rsp);
        context.SetReg(HLE::CpuRegister::Rbp, 0);
        context.SetReg(HLE::CpuRegister::Rdi, 0);
        context.SetReg(HLE::CpuRegister::Rsi, 0);
        context.SetReg(HLE::CpuRegister::Rdx, 0);
    }

    HLE::OrbisGen2Result result;
    bool success = cpuBackend_->TryExecute(
        context, entryPoint, generation, importStubs, runtimeSymbols, executionOptions, result);
    lastExitReason_ = executionOptions.exitReason
        ? executionOptions.exitReason->load(std::memory_order_acquire)
        : CpuExitReason::None;
    lastGuestRax_ = context.GetReg(HLE::CpuRegister::Rax);

    if (!success) {
        lastError_ = cpuBackend_->LastError();
        if (executionOptions.exitReason) {
            executionOptions.exitReason->store(CpuExitReason::BackendFailure, std::memory_order_release);
        }
        LOG_ERROR("DISPATCHER", "CPU backend failed: " + lastError_);
        return HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP; // Generic trap error on failure
    }

    // A guest fault completes the dispatch successfully, but its diagnostic is
    // still needed by the runtime outcome classification.
    lastError_ = cpuBackend_->LastError();
    return result;
}

uint64_t CpuDispatcher::TryMapProgramExitStubRegion() {
    if (mappedProgramExitStubBase_ != 0) return mappedProgramExitStubBase_;
    try {
        virtualMemory_->Map(kProgramExitStubBaseAddress, 0x1000, 0, nullptr, 0,
            Loader::ProgramHeaderFlags::Read |
            Loader::ProgramHeaderFlags::Write |
            Loader::ProgramHeaderFlags::Execute);

        // Trap the guest's process-exit callback so runtime results can
        // distinguish it from an ordinary entry-point return.
        const uint8_t code[] = { 0x0F, 0x0B };
        if (!virtualMemory_->TryWrite(kProgramExitStubBaseAddress, code, sizeof(code))) {
            return 0;
        }
        mappedProgramExitStubBase_ = kProgramExitStubBaseAddress;
        return mappedProgramExitStubBase_;
    } catch (...) {
        return 0;
    }
}

uint64_t CpuDispatcher::TryMapStackRegion() {
    if (mappedStackBase_ != 0) return mappedStackBase_;
    try {
        virtualMemory_->Map(kStackBaseAddress, kStackSize, 0, nullptr, 0,
            Loader::ProgramHeaderFlags::Read | Loader::ProgramHeaderFlags::Write);
        mappedStackBase_ = kStackBaseAddress;
        return mappedStackBase_;
    } catch (...) {
        return 0;
    }
}

uint64_t CpuDispatcher::TryMapTlsRegion() {
    if (mappedTlsBase_ != 0) return mappedTlsBase_;
    try {
        virtualMemory_->Map(kTlsBaseAddress - kTlsPrefixSize,
            kTlsSize + kTlsPrefixSize, 0, nullptr, 0,
            Loader::ProgramHeaderFlags::Read | Loader::ProgramHeaderFlags::Write);
        mappedTlsBase_ = kTlsBaseAddress;
        return mappedTlsBase_;
    } catch (...) {
        return 0;
    }
}

uint64_t CpuDispatcher::TryMapReturnToHostStubRegion() {
    if (mappedReturnToHostStubBase_ != 0) return mappedReturnToHostStubBase_;
    try {
        virtualMemory_->Map(kReturnToHostStubBaseAddress, 0x1000, 0, nullptr, 0,
            Loader::ProgramHeaderFlags::Read | Loader::ProgramHeaderFlags::Write | Loader::ProgramHeaderFlags::Execute);

        // UD2 leaves RIP on the sentinel instruction, allowing the VEH to
        // identify this return target without relying on breakpoint RIP rules.
        const uint8_t returnTrap[] = { 0x0F, 0x0B };
        if (!virtualMemory_->TryWrite(kReturnToHostStubBaseAddress, returnTrap, sizeof(returnTrap))) {
            return 0;
        }

        mappedReturnToHostStubBase_ = kReturnToHostStubBaseAddress;
        return mappedReturnToHostStubBase_;
    } catch (...) {
        return 0;
    }
}

} // namespace Layra::Core::Cpu
