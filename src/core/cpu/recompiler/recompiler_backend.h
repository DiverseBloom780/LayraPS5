// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "../i_cpu_backend.h"
#include "block_translator.h"
#include "code_cache.h"
#include "../../../hle/module_manager.h"

#include <memory>

namespace Layra::Core::Cpu::Recompiler {

class RecompilerBackend final : public ICpuBackend {
public:
    explicit RecompilerBackend(size_t maxBlockInstructions = 32);
    std::string BackendName() const override { return "AsmJitRecompiler_x64"; }
    std::string LastError() const override { return lastError_; }
    bool TryExecute(HLE::CpuContext& context, uint64_t entryPoint,
        HLE::Generation generation,
        const std::unordered_map<uint64_t, std::string>& importStubs,
        const std::unordered_map<std::string, uint64_t>& runtimeSymbols,
        const CpuExecutionOptions& executionOptions,
        HLE::OrbisGen2Result& outResult) override;

    /// Exact checked-access address from the most recent guest memory fault.
    /// Valid only when the dispatch completed with ORBIS_GEN2_ERROR_MEMORY_FAULT.
    uint64_t LastFaultAddress() const { return lastFaultAddress_; }
    std::string LastFaultClassification() const { return lastFaultClassification_; }

    RecompilerCacheStats CacheStats() const { return cache_.Stats(); }
    std::string LastHostDisassembly() const { return cache_.LastHostDisassembly(); }
    void ClearCodeCache() { cache_.Clear(); }

    /// Supplies the HLE registry used to resolve import stubs. Without it, a
    /// stub hit is reported as an unresolved import, never executed natively.
    void SetModuleManager(std::shared_ptr<HLE::ModuleManager> moduleManager) {
        moduleManager_ = std::move(moduleManager);
    }

    /// Nested dispatches (an HLE handler that calls guest code on the same
    /// thread) must not re-register the thread in the heartbeat table.
    void SetTrackLiveThread(bool track) { trackLiveThread_ = track; }

private:
    BlockTranslator translator_;
    CodeCache cache_;
    std::shared_ptr<HLE::ModuleManager> moduleManager_;
    bool trackLiveThread_ = true;
    std::string lastError_;
    uint64_t lastFaultAddress_ = 0;
    std::string lastFaultClassification_;
};

} // namespace Layra::Core::Cpu::Recompiler
