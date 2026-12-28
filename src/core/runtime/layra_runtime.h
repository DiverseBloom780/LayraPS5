// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <memory>
#include <chrono>
#include <vector>
#include <atomic>
#include <unordered_map>
#include <unordered_set>
#include <functional>
#include <mutex>
#include "runtime_execution.h"
#include "../diagnostics/session_trace.h"
#include "../diagnostics/execution_observer.h"
#include "../diagnostics/guest_address_map.h"
#include "../../hle/orbis_result.h"
#include "../loader/self_image.h"
#include "../loader/self_loader.h"
#include "../loader/guest_module.h"
#include "../memory/virtual_memory.h"
#include "../cpu/cpu_dispatcher.h"
#include "../cpu/cpu_backend.h"
#include "../../hle/module_manager.h"
#include "../../hle/hle_data_symbols.h"
#include "../../hle/filesystem.h"
#include "../../libs/kernel/guest_filesystem.h"

namespace Layra::Core::Gpu {
class GraphicsService;
}

namespace Layra::Core::Audio {
class AudioOutService;
}

namespace Layra::Core::Pad {
class PadService;
}

namespace Layra::Core::Runtime {

struct RuntimeOptions {
    /// Creates the runtime-owned graphics service and its HLE boundary.
    bool enableGraphics = true;
    /// Installs the synthetic `libLayraTest` submission export. This is a
    /// test-only seam, never a retail PS5 interface.
    bool enableTestGraphicsExports = false;
};

/// LayraRuntime encapsulates the emulator's execution environment.
/// Owns the loader, memory, and module manager.
/// Ported from SharpEmu.Core.Runtime.SharpEmuRuntime.
class LayraRuntime : public std::enable_shared_from_this<LayraRuntime> {
public:
    LayraRuntime(
        std::shared_ptr<Memory::NativeVirtualMemory> virtualMemory,
        std::shared_ptr<HLE::ModuleManager> moduleManager,
        std::shared_ptr<HLE::IFileSystem> fileSystem,
        std::shared_ptr<Libs::Kernel::GuestFileSystem> guestFileSystem = {},
        std::shared_ptr<Core::Gpu::GraphicsService> graphicsService = {},
        std::shared_ptr<Core::Audio::AudioOutService> audioOutService = {},
        std::shared_ptr<Core::Pad::PadService> padService = {});

    ~LayraRuntime();

    /// Runs the specified executable.
    HLE::OrbisGen2Result Run(const std::string& ebootPath);
    RuntimeExecutionResult RunDetailed(const std::string& ebootPath);
    std::shared_ptr<RuntimeExecutionTask> StartAsync(const std::string& ebootPath);
    bool RequestStop() noexcept;
    RuntimeSnapshot GetSnapshot() const;
    RuntimeState GetState() const;

    std::shared_ptr<Memory::NativeVirtualMemory> GetVirtualMemory() const { return virtualMemory_; }
    std::shared_ptr<HLE::ModuleManager> GetModuleManager() const { return moduleManager_; }

    /// Selects the guest CPU engine. The dynamic recompiler is the production
    /// default; native execution must be requested explicitly and never runs
    /// as an implicit fallback. Selection is rejected during a live run.
    void SetCpuBackend(Cpu::CpuBackendKind kind);
    Cpu::CpuBackendKind GetCpuBackend() const;

    /// Name of the engine used by the most recent (or current) run.
    std::string LastBackendName() const;

    std::string LastExecutionDiagnostics() const;
    std::string LastSessionSummary() const;
    std::vector<Loader::GuestModule> GuestModules() const { return guestModules_.Modules(); }
    void SetModuleSearchPaths(std::vector<std::string> paths);
    /// Bounded relocation-target diagnostic, relative to a module load bias.
    void SetRelocationWatch(std::string module, uint64_t offset, uint64_t size);
    /// Bounded post-instruction register trace over an absolute guest range.
    void SetTraceReg(uint64_t start, uint64_t end, uint64_t limit);
    /// Overrides the 5-second runtime heartbeat interval (tests only).
    void SetHeartbeatIntervalForTesting(std::chrono::milliseconds interval);

    /// Diagnostic seam used by the headless runner. It is process-local and
    /// must be installed before a run. The sink receives bounded lifecycle and
    /// loader facts; it cannot alter rendering or CPU instruction behavior.
    void SetDiagnosticSink(std::shared_ptr<Diagnostics::IDiagnosticSink> sink);
    /// Selects an intentional early stop point: load, init, entry, or run.
    void SetDiagnosticStopAfter(std::string stage);
    bool DiagnosticStopAfterReached() const;
    void SetExecutionRecorder(std::shared_ptr<Diagnostics::IExecutionObserver> recorder);
    void SetDiagnosticStopOnUnresolvedRequired(bool enabled);
    void SetAfterLoadDiagnosticHook(
        std::function<void(const Diagnostics::GuestAddressMap&)> hook);
    std::shared_ptr<const Diagnostics::GuestAddressMap> GetGuestAddressMap() const;
    /// Releases runtime-owned guest memory and services. Safe to call more than
    /// once. Returns false when a detached guest worker still owns memory.
    bool Shutdown();
    bool HasRetainedWorkers() const;

    /// Replaces the guest mount table used by the registered kernel file
    /// exports. May only be called while the runtime is idle/stopped/failed;
    /// open guest descriptors are closed when the table changes.
    bool SetGuestMounts(const std::vector<Libs::Kernel::GuestMountSpec>& mounts,
                        std::string& error);

    /// Installs the conventional per-title mounts: read-only `/app0` below
    /// `contentRoot`, and writable `/savedata0` and `/temp0` below
    /// `titleRoot`. The two writable directories are created if missing.
    bool SetGuestTitleMounts(const std::string& contentRoot,
                             const std::string& titleRoot,
                             std::string& error);
    std::shared_ptr<Libs::Kernel::GuestFileSystem> GetGuestFileSystem() const {
        return guestFileSystem_;
    }
    std::shared_ptr<Core::Gpu::GraphicsService> GetGraphicsService() const {
        return graphicsService_;
    }
    std::shared_ptr<Core::Audio::AudioOutService> GetAudioOutService() const {
        return audioOutService_;
    }
    std::shared_ptr<Core::Pad::PadService> GetPadService() const {
        return padService_;
    }

    /// One-shot runtime integration-test seam invoked after all initializers
    /// and immediately before process entry. Production callers should not set it.
    void SetBeforeProcessEntryHookForTesting(
        std::function<void(Cpu::CpuDispatcher&, Loader::GuestTlsManager&)> hook);

    static std::shared_ptr<LayraRuntime> CreateDefault(RuntimeOptions options = {});
    /// Creates the default runtime plus the explicitly synthetic graphics
    /// submission export used by the E2E acceptance fixture.
    static std::shared_ptr<LayraRuntime> CreateDefaultForTesting();

private:
    std::shared_ptr<Memory::NativeVirtualMemory> virtualMemory_;
    std::shared_ptr<HLE::ModuleManager> moduleManager_;
    std::shared_ptr<HLE::IFileSystem> fileSystem_;
    std::shared_ptr<Libs::Kernel::GuestFileSystem> guestFileSystem_;
    std::shared_ptr<Core::Gpu::GraphicsService> graphicsService_;
    std::shared_ptr<Core::Audio::AudioOutService> audioOutService_;
    std::shared_ptr<Core::Pad::PadService> padService_;
    HLE::HleDataSymbols hleDataSymbols_;
    std::shared_ptr<Loader::SelfLoader> selfLoader_;
    Loader::GuestModuleRegistry guestModules_;
    std::vector<std::string> moduleSearchPaths_;
    Cpu::CpuBackendKind cpuBackendKind_ = Cpu::CpuBackendKind::Recompiler;
    std::string lastBackendName_;

    mutable std::mutex stateMutex_;
    RuntimeState state_ = RuntimeState::Idle;
    RuntimeExecutionResult lastResult_;
    std::shared_ptr<std::atomic_bool> activeCancellationToken_;
    std::string lastDiagnostics_;
    std::string lastSessionSummary_;
    std::function<void(Cpu::CpuDispatcher&, Loader::GuestTlsManager&)>
        beforeProcessEntryHookForTesting_;
    std::shared_ptr<Diagnostics::IDiagnosticSink> diagnosticSink_;
    std::shared_ptr<Diagnostics::IExecutionObserver> executionRecorder_;
    std::shared_ptr<const Diagnostics::GuestAddressMap> guestAddressMap_;
    std::function<void(const Diagnostics::GuestAddressMap&)> afterLoadDiagnosticHook_;
    std::string diagnosticStopAfter_ = "run";
    bool diagnosticStopAfterReached_ = false;
    bool stopOnUnresolvedRequired_ = false;
    uint64_t traceRegStart_ = 0;
    uint64_t traceRegEnd_ = 0;
    uint64_t traceRegLimit_ = 0;
    std::chrono::milliseconds heartbeatInterval_{5000};
    bool shutdownComplete_ = false;
    /// Set when a guest worker could not stop within the shutdown grace period.
    /// The worker retains the memory object, so the runtime must not clear or
    /// unmap it underneath the live worker.
    bool retainVirtualMemoryForWorkers_ = false;

    void EmitDiagnostic(const std::string& category, const std::string& stage,
                        const std::string& message,
                        std::vector<Diagnostics::DiagnosticField> fields = {});
    bool ReachDiagnosticStage(const std::string& stage,
                              const std::shared_ptr<std::atomic_bool>& cancellationToken);
    void EmitImageDiagnostics(const Loader::SelfImage& image);
    void BuildGuestAddressMap();
    bool ResolveDynamicSymbol(uint64_t moduleHandle, const std::string& symbol, uint64_t& address);
    uint64_t AllocateDynamicHleStub(const std::string& nid);
    std::unordered_map<std::string, uint64_t> dynamicHleStubByNid_;
    std::unordered_set<uint64_t> dynamicHleStubPages_;
    uint64_t nextDynamicHleSlot_ = 0;

    /// Clears every process-wide per-run pool, handle table and service state.
    /// Called from BeginRun and Shutdown only, when no guest thread runs.
    void ResetPerRunState();
    std::shared_ptr<std::atomic_bool> BeginRun();
    RuntimeExecutionResult ExecuteReserved(const std::string& ebootPath,
        const std::shared_ptr<std::atomic_bool>& cancellationToken);
    bool Transition(RuntimeState state);
    void Complete(const RuntimeExecutionResult& result);
    /// Loading is performed only inside an owned run operation so memory and
    /// state transitions cannot race with external callers.
    struct LoadedProcess {
        std::shared_ptr<Loader::SelfImage> mainImage;
        std::vector<std::shared_ptr<Loader::SelfImage>> dependencyImages;
    };
    LoadedProcess LoadImage(const std::string& ebootPath);
};

} // namespace Layra::Core::Runtime
