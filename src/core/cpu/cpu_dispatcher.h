// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <memory>
#include <unordered_map>
#include "i_cpu_backend.h"
#include "../memory/virtual_memory.h"
#include "../../hle/module_manager.h"
#include "../../hle/generation.h"
#include "../loader/guest_tls.h"

namespace Layra::Core::Cpu {

/// Orchestrates setting up the execution environment (stack, TLS) and hands off to the backend.
/// Ported from SharpEmu.Core.Cpu.CpuDispatcher.
class CpuDispatcher {
public:
    CpuDispatcher(
        std::shared_ptr<Memory::NativeVirtualMemory> virtualMemory,
        std::shared_ptr<HLE::ModuleManager> moduleManager,
        std::shared_ptr<ICpuBackend> cpuBackend = nullptr);

    HLE::OrbisGen2Result DispatchEntry(
        uint64_t entryPoint,
        HLE::Generation generation,
        const std::unordered_map<uint64_t, std::string>& importStubs = {},
        const std::unordered_map<std::string, uint64_t>& runtimeSymbols = {},
        const std::string& processImageName = "eboot.bin",
        CpuExecutionOptions executionOptions = {});

    /// Dispatch a guest function using the normal guest call ABI (no process entry frame).
    HLE::OrbisGen2Result DispatchFunction(
        uint64_t functionAddress,
        HLE::Generation generation,
        const std::unordered_map<uint64_t, std::string>& importStubs = {},
        const std::unordered_map<std::string, uint64_t>& runtimeSymbols = {},
        CpuExecutionOptions executionOptions = {});

    const std::string& LastError() const noexcept { return lastError_; }
    /// Exit reason recorded by the most recent dispatch. Guest exceptions
    /// complete successfully with a result code, so callers need this to keep
    /// them distinct from host backend failures.
    CpuExitReason LastExitReason() const noexcept { return lastExitReason_; }
    uint64_t LastGuestRax() const noexcept { return lastGuestRax_; }

    /// Attach a logical guest thread's persistent static TLS context. The context
    /// remains alive across separate DispatchFunction/DispatchEntry calls.
    void SetGuestTlsContext(std::shared_ptr<Loader::GuestTlsContext> context) {
        guestTlsContext_ = std::move(context);
    }

private:
    std::shared_ptr<Memory::NativeVirtualMemory> virtualMemory_;
    std::shared_ptr<HLE::ModuleManager> moduleManager_;
    std::shared_ptr<ICpuBackend> cpuBackend_;
    std::string lastError_;
    CpuExitReason lastExitReason_ = CpuExitReason::None;
    uint64_t lastGuestRax_ = 0;
    // Guest stack and exit-stub ranges are mapped once per dispatcher and
    // reused by every Dispatch call instead of being remapped each time.
    uint64_t mappedStackBase_ = 0;
    uint64_t mappedTlsBase_ = 0;
    uint64_t mappedProgramExitStubBase_ = 0;
    uint64_t mappedReturnToHostStubBase_ = 0;
    std::shared_ptr<Loader::GuestTlsContext> guestTlsContext_;

    HLE::OrbisGen2Result Dispatch(
        uint64_t entryPoint,
        HLE::Generation generation,
        const std::unordered_map<uint64_t, std::string>& importStubs,
        const std::unordered_map<std::string, uint64_t>& runtimeSymbols,
        const std::string& processImageName,
        CpuExecutionOptions executionOptions,
        bool processEntry);

    uint64_t TryMapStackRegion();
    uint64_t TryMapTlsRegion();
    uint64_t TryMapProgramExitStubRegion();
    uint64_t TryMapReturnToHostStubRegion();
};

} // namespace Layra::Core::Cpu
