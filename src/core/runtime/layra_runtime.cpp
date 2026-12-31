// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "layra_runtime.h"
#include "../../hle/guest_thread_execution.h"
#include "../../logging/log.h"
#include "../loader/self_loader.h"
#include "../loader/image_probe.h"
#include "../loader/module_registry.h"
#include "../loader/guest_tls.h"
#include "../../libs/kernel/kernel_exports.h"
#include "../../libs/kernel/kernel_file_exports.h"
#include "../../libs/kernel/runtime_compat_exports.h"
#include "../../libs/libc_internal/libc_internal_exports.h"
#include "../../libs/stubs/game_service_stubs.h"
#include "../../libs/system_service/system_service_exports.h"
#include "../../libs/video_out/video_out_exports.h"
#include "../../libs/agc/agc_exports.h"
#include "../../libs/audio/audio_out_exports.h"
#include "../../libs/pad/pad_exports.h"
#include "../audio/audio_out_service.h"
#include "../pad/pad_service.h"
#include "../../libs/gpu/gpu_exports.h"
#include "../gpu/gpu_service.h"
#include "../diagnostics/mb3_canary_diag.h"
#include "../diagnostics/mb3_canary_trap.h"
#include "../../hle/hle_diagnostics.h"
#include "../../hle/hle_trace_ring.h"
#include "../../hle/guest_exception_handlers.h"
#include "../../hle/generic_tls_resolver.h"
#include "../../hle/ps_nid.h"
#include "../../hle/dynamic_hle_stubs.h"
#include <filesystem>
#include <chrono>
#include <condition_variable>
#include <thread>
#include <unordered_map>
#include <optional>
#include <span>
#include <stdexcept>
#include <algorithm>
#include <cctype>
#include <functional>
#include <sstream>
#include <unordered_set>

namespace Layra::Core::Runtime {
namespace {

std::string Hex(uint64_t value) {
    std::ostringstream out;
    out << "0x" << std::hex << value;
    return out.str();
}

// Fallback title-log label for runs that fail before param.json gives a
// title ID. The title folder name is the closest stable name.
std::string TitleLogFallbackLabel(const std::string& ebootPath) {
    const std::filesystem::path path(ebootPath);
    std::string label = path.parent_path().filename().string();
    if (label.empty()) label = path.stem().string();
    return label;
}

const char* CpuExitReasonName(Cpu::CpuExitReason reason) {
    switch (reason) {
    case Cpu::CpuExitReason::None: return "None";
    case Cpu::CpuExitReason::ThreadTerminated: return "ThreadTerminated";
    case Cpu::CpuExitReason::HostShutdown: return "HostShutdown";
    case Cpu::CpuExitReason::UnhandledException: return "UnhandledException";
    case Cpu::CpuExitReason::NotImplemented: return "NotImplemented";
    case Cpu::CpuExitReason::GuestRequestedExit: return "GuestRequestedExit";
    case Cpu::CpuExitReason::CooperativeCancellation: return "CooperativeCancellation";
    case Cpu::CpuExitReason::GuestException: return "GuestException";
    case Cpu::CpuExitReason::BackendFailure: return "BackendFailure";
    }
    return "Unknown";
}

const char* ModuleStateName(Loader::GuestModuleState state) {
    switch (state) {
    case Loader::GuestModuleState::Discovered: return "discovered";
    case Loader::GuestModuleState::Mapped: return "mapped";
    case Loader::GuestModuleState::Relocated: return "relocated";
    case Loader::GuestModuleState::Initialized: return "initialized";
    case Loader::GuestModuleState::Failed: return "failed";
    }
    return "unknown";
}

class RuntimeHeartbeat {
public:
    RuntimeHeartbeat(std::shared_ptr<HLE::IGuestThreadScheduler> scheduler,
                     std::chrono::milliseconds interval)
        : scheduler_(std::move(scheduler)),
          interval_(interval),
          start_(std::chrono::steady_clock::now()) {
        if (interval_.count() <= 0) return;
        thread_ = std::thread([this] { Loop(); });
    }

    ~RuntimeHeartbeat() { Stop(); }

    RuntimeHeartbeat(const RuntimeHeartbeat&) = delete;
    RuntimeHeartbeat& operator=(const RuntimeHeartbeat&) = delete;

    void Stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

private:
    void Loop() {
        std::unique_lock<std::mutex> lock(mutex_);
        while (!stop_) {
            if (cv_.wait_for(lock, interval_, [this] { return stop_; })) break;
            lock.unlock();
            Emit();
            lock.lock();
        }
    }

    void Emit() {
        auto& ring = HLE::HleTraceRing::Instance();
        std::vector<HLE::GuestThreadHeartbeatStatus> threads;
        std::unordered_map<uint64_t, size_t> indexById;
        const auto addOrUpdate = [&](uint64_t threadId, std::string name,
                                     std::string state, uint64_t rip,
                                     std::string reason = {}) {
            if (threadId == 0) return;
            const auto found = indexById.find(threadId);
            if (found == indexById.end()) {
                if (name.empty()) {
                    name = threadId == 1 ? "main" : "thread-" + std::to_string(threadId);
                }
                indexById.emplace(threadId, threads.size());
                threads.push_back({threadId, std::move(name), std::move(state), rip,
                                   std::move(reason)});
                return;
            }
            auto& status = threads[found->second];
            if (!state.empty()) status.state = std::move(state);
            if (!reason.empty()) status.reason = std::move(reason);
            status.rip = rip;
        };
        if (scheduler_) {
            for (const auto& thread : scheduler_->SnapshotThreads()) {
                addOrUpdate(thread.threadHandle, thread.name, thread.state, thread.rip,
                            thread.blockReason);
            }
        }
        for (const auto& live : ring.SnapshotLiveThreads()) {
            addOrUpdate(live.threadId, live.name, live.state, live.rip);
        }
        uint64_t failedThreads = 0;
        for (const auto& thread : threads) {
            if (thread.state == "failed" || !thread.reason.empty()) ++failedThreads;
        }
        const uint64_t instructions = ring.TotalInstructions();
        const uint64_t hleCalls = ring.HleCallCount();
        const bool frozen = havePreviousCounts_ &&
            instructions == lastInstructions_ && hleCalls == lastHleCalls_;
        const uint64_t elapsedSeconds = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now() - start_).count());
        const std::string line = "beat=" + std::to_string(beat_++) +
            " elapsed_s=" + std::to_string(elapsedSeconds) + " " +
            HLE::FormatHeartbeatLine(instructions, hleCalls,
                ring.LastHleName(), threads, frozen, failedThreads);
        LOG_INFO("HEARTBEAT", line);
        lastInstructions_ = instructions;
        lastHleCalls_ = hleCalls;
        havePreviousCounts_ = true;
    }

    std::shared_ptr<HLE::IGuestThreadScheduler> scheduler_;
    std::chrono::milliseconds interval_{5000};
    std::chrono::steady_clock::time_point start_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool stop_ = false;
    uint64_t beat_ = 1;
    uint64_t lastInstructions_ = 0;
    uint64_t lastHleCalls_ = 0;
    bool havePreviousCounts_ = false;
    std::thread thread_;
};

} // namespace

LayraRuntime::LayraRuntime(
    std::shared_ptr<Memory::NativeVirtualMemory> virtualMemory,
    std::shared_ptr<HLE::ModuleManager> moduleManager,
    std::shared_ptr<HLE::IFileSystem> fileSystem,
    std::shared_ptr<Libs::Kernel::GuestFileSystem> guestFileSystem,
    std::shared_ptr<Core::Gpu::GraphicsService> graphicsService,
    std::shared_ptr<Core::Audio::AudioOutService> audioOutService,
    std::shared_ptr<Core::Pad::PadService> padService)
    : virtualMemory_(std::move(virtualMemory))
    , moduleManager_(std::move(moduleManager))
    , fileSystem_(std::move(fileSystem))
    , guestFileSystem_(guestFileSystem
        ? std::move(guestFileSystem)
        : std::make_shared<Libs::Kernel::GuestFileSystem>())
    , graphicsService_(std::move(graphicsService))
    , audioOutService_(audioOutService
        ? std::move(audioOutService)
        : std::make_shared<Core::Audio::AudioOutService>())
    , padService_(padService
        ? std::move(padService)
        : std::make_shared<Core::Pad::PadService>())
{
    selfLoader_ = std::make_shared<Loader::SelfLoader>(&hleDataSymbols_);
    HLE::HleDataSymbols::SetActive(&hleDataSymbols_);
}

LayraRuntime::~LayraRuntime() {
    (void)Shutdown();
}

std::shared_ptr<LayraRuntime> LayraRuntime::CreateDefault(RuntimeOptions options) {
    auto mem = std::make_shared<Memory::NativeVirtualMemory>();
    auto mm = std::make_shared<HLE::ModuleManager>();
    auto fs = std::make_shared<HLE::PhysicalFileSystem>();
    auto guestFs = std::make_shared<Libs::Kernel::GuestFileSystem>();
    auto audioOut = std::make_shared<Core::Audio::AudioOutService>();
    auto pad = std::make_shared<Core::Pad::PadService>();
    std::shared_ptr<Core::Gpu::GraphicsService> graphics;
    if (options.enableGraphics) {
        graphics = std::make_shared<Core::Gpu::GraphicsService>(*mem);
    }

    // Register basic exports
    Libs::Kernel::KernelExports::RegisterExports(*mm);
    Libs::Kernel::RuntimeCompat::Register(*mm);
    Libs::Kernel::KernelFileExports::RegisterExports(*mm, guestFs);
    Libs::LibcInternal::LibcInternalExports::RegisterExports(*mm);
    Libs::Stubs::GameServiceStubs::RegisterExports(*mm);
    Libs::SystemService::SystemServiceExports::RegisterExports(*mm);
    // VideoOut, AudioOut and Pad are registered because their guest ABI and
    // service paths are covered by focused tests; GNM and stdio remain
    // withheld.
    Libs::VideoOut::VideoOutExports::RegisterExports(*mm);
    // AGC HLE stubs: init/query/create shapes return fake handles and
    // submission shapes are counted no-ops. No GPU work is executed.
    Libs::Agc::AgcExports::RegisterExports(*mm);
    Libs::Audio::AudioOutExports::RegisterExports(*mm, audioOut);
    Libs::Pad::PadExports::RegisterExports(*mm, pad);
    if (graphics && options.enableTestGraphicsExports) {
        Libs::Gpu::GpuExports::RegisterTestExports(*mm, graphics);
    } else if (options.enableTestGraphicsExports) {
        LOG_WARNING("RUNTIME", "Graphics test exports requested without graphics enabled.");
    }
    mm->RegisterExport(HLE::MakeTlsGetAddrExport());
    Libs::Kernel::KernelExports::RegisterSysmoduleExportStubs(*mm);
    HLE::HleDiagnostics::WriteInfo(HLE::HleDiagnostic::Registration,
        "Registered " + std::to_string(mm->Count()) + " HLE exports before registry freeze.");
    for (const auto& issue : mm->RegistrationIssues()) {
        HLE::HleDiagnostics::Write(HLE::HleDiagnostic::Registration,
            "Rejected registration NID '" + issue.nid + "': " + issue.message);
    }
    mm->Freeze();

    return std::make_shared<LayraRuntime>(mem, mm, fs, guestFs, graphics,
                                         audioOut, pad);
}

std::shared_ptr<LayraRuntime> LayraRuntime::CreateDefaultForTesting() {
    RuntimeOptions options;
    options.enableGraphics = true;
    options.enableTestGraphicsExports = true;
    return CreateDefault(options);
}

void LayraRuntime::SetDiagnosticSink(
    std::shared_ptr<Diagnostics::IDiagnosticSink> sink) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (state_ == RuntimeState::Loading || state_ == RuntimeState::Initializing ||
        state_ == RuntimeState::Running || state_ == RuntimeState::Stopping) {
        throw std::logic_error("The diagnostic sink cannot change during execution.");
    }
    diagnosticSink_ = std::move(sink);
}

void LayraRuntime::SetDiagnosticStopAfter(std::string stage) {
    if (stage != "load" && stage != "init" && stage != "entry" && stage != "run") {
        throw std::invalid_argument("Diagnostic stop stage must be load, init, entry or run.");
    }
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (state_ == RuntimeState::Loading || state_ == RuntimeState::Initializing ||
        state_ == RuntimeState::Running || state_ == RuntimeState::Stopping) {
        throw std::logic_error("The diagnostic stop stage cannot change during execution.");
    }
    diagnosticStopAfter_ = std::move(stage);
    diagnosticStopAfterReached_ = false;
}

bool LayraRuntime::DiagnosticStopAfterReached() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return diagnosticStopAfterReached_;
}

void LayraRuntime::SetExecutionRecorder(
    std::shared_ptr<Diagnostics::IExecutionObserver> recorder) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (state_ == RuntimeState::Loading || state_ == RuntimeState::Initializing ||
        state_ == RuntimeState::Running || state_ == RuntimeState::Stopping) {
        throw std::logic_error("The execution recorder cannot change during execution.");
    }
    executionRecorder_ = std::move(recorder);
}

void LayraRuntime::SetDiagnosticStopOnUnresolvedRequired(bool enabled) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (state_ == RuntimeState::Loading || state_ == RuntimeState::Initializing ||
        state_ == RuntimeState::Running || state_ == RuntimeState::Stopping) {
        throw std::logic_error("The unresolved-import policy cannot change during execution.");
    }
    stopOnUnresolvedRequired_ = enabled;
}

void LayraRuntime::SetAfterLoadDiagnosticHook(
    std::function<void(const Diagnostics::GuestAddressMap&)> hook) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (state_ == RuntimeState::Loading || state_ == RuntimeState::Initializing ||
        state_ == RuntimeState::Running || state_ == RuntimeState::Stopping) {
        throw std::logic_error("The after-load diagnostic hook cannot change during execution.");
    }
    afterLoadDiagnosticHook_ = std::move(hook);
}

std::shared_ptr<const Diagnostics::GuestAddressMap> LayraRuntime::GetGuestAddressMap() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return guestAddressMap_;
}

bool LayraRuntime::HasRetainedWorkers() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return retainVirtualMemoryForWorkers_;
}

bool LayraRuntime::Shutdown() {
    RuntimeState activeState = RuntimeState::Idle;
    bool retain = false;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (shutdownComplete_) return !retainVirtualMemoryForWorkers_;
        if (state_ == RuntimeState::Loading || state_ == RuntimeState::Initializing ||
            state_ == RuntimeState::Running) {
            activeState = state_;
        } else {
            shutdownComplete_ = true;
            retain = retainVirtualMemoryForWorkers_;
        }
    }
    if (activeState != RuntimeState::Idle) {
        EmitDiagnostic("runtime", "shutdown",
            "runtime shutdown rejected while execution is active",
            {{"state", RuntimeStateName(activeState)}});
        return false;
    }
    EmitDiagnostic("runtime", "shutdown", "explicit runtime shutdown started",
        {{"retained_workers", retain ? "true" : "false"}});
    if (retain) {
        // A detached guest worker still owns guest-visible memory and service
        // objects. Clearing them here would invalidate the worker's state.
        EmitDiagnostic("runtime", "shutdown",
            "teardown deferred because a guest worker is retained",
            {{"retained_workers", "true"}, {"memory_cleared", "false"}});
        return false;
    }
    HLE::GuestThreadExecution::SetScheduler(nullptr);
    HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(0);
    HLE::GuestThreadExecution::SetCurrentFiberAddress(0);
    if (HLE::HleDataSymbols::Active() == &hleDataSymbols_) {
        HLE::HleDataSymbols::SetActive(nullptr);
    }
    hleDataSymbols_.Shutdown();
    ResetPerRunState();
    if (graphicsService_) graphicsService_->Shutdown();
    if (guestFileSystem_) guestFileSystem_->Reset();
    guestModules_.Clear();
    Loader::ModuleRegistry::Instance().Reset();
    if (virtualMemory_) virtualMemory_->Clear();
    EmitDiagnostic("runtime", "shutdown", "explicit runtime shutdown finished",
        {{"retained_workers", "false"},
         {"memory_cleared", "true"}});
    return true;
}

void LayraRuntime::BuildGuestAddressMap() {
    std::vector<Diagnostics::GuestDataObject> objects;
    for (const auto& object : hleDataSymbols_.SnapshotObjects()) {
        objects.push_back({object.nid, object.address, object.size, object.zeroFilled});
    }
    auto map = std::make_shared<Diagnostics::GuestAddressMap>();
    map->Build(guestModules_.Modules(), virtualMemory_->SnapshotRegions(), objects);
    std::shared_ptr<Diagnostics::IExecutionObserver> recorder;
    std::function<void(const Diagnostics::GuestAddressMap&)> hook;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        guestAddressMap_ = map;
        recorder = executionRecorder_;
        hook = afterLoadDiagnosticHook_;
    }
    if (recorder) recorder->SetAddressMap(map);
    if (hook) hook(*map);
}

void LayraRuntime::EmitDiagnostic(
    const std::string& category, const std::string& stage,
    const std::string& message,
    std::vector<Diagnostics::DiagnosticField> fields) {
    std::shared_ptr<Diagnostics::IDiagnosticSink> sink;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        sink = diagnosticSink_;
    }
    if (!sink) return;
    try {
        sink->Emit({category, stage, message, std::move(fields)});
    } catch (...) {
        // Diagnostics must never change guest execution control flow.
    }
}

bool LayraRuntime::ReachDiagnosticStage(
    const std::string& stage,
    const std::shared_ptr<std::atomic_bool>& cancellationToken) {
    EmitDiagnostic("stage", stage, "reached " + stage);
    std::string stopAfter;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        stopAfter = diagnosticStopAfter_;
    }
    if (stopAfter.empty() || stopAfter == "run" || stopAfter != stage) return false;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        diagnosticStopAfterReached_ = true;
    }
    cancellationToken->store(true, std::memory_order_release);
    EmitDiagnostic("control", stage, "intentional stop-after stage reached",
        {{"stop_after", stopAfter}});
    return true;
}

void LayraRuntime::EmitImageDiagnostics(const Loader::SelfImage& image) {
    const auto& header = image.GetElfHeader();
    EmitDiagnostic("loader", "load", "main image loaded", {
        {"format", image.IsSelf() ? "SELF" : "ELF"},
        {"generation", header.AbiVersion() == 2 ? "Gen5" : "Gen4"},
        {"image_base", Hex(image.ImageBase())},
        {"entry_point", Hex(image.EntryPoint())},
        {"mapped_regions", std::to_string(image.MappedRegions().size())},
        {"preinitializers", std::to_string(image.PreInitializerFunctions().size())},
        {"initializers", std::to_string(image.InitializerFunctions().size())},
        {"finalizers", std::to_string(image.FinalizerFunctions().size())},
        {"tls_module_id", std::to_string(image.TlsModuleId())},
        {"tls_file_size", std::to_string(image.TlsFileSize())},
        {"tls_memory_size", std::to_string(image.TlsMemorySize())},
        {"title", image.Title()},
        {"title_id", image.TitleId()},
        {"version", image.Version()},
        {"ps5_pro_enhanced", image.SupportsPs5Pro() ? "true" : "false"},
    });

    const size_t kMaxUnresolvedEvents = 4096;
    size_t unresolvedEvents = 0;
    for (const auto& module : guestModules_.Modules()) {
        std::string dependencies;
        for (const auto& dependency : module.dependencies) {
            if (!dependencies.empty()) dependencies += ',';
            dependencies += dependency;
        }
        EmitDiagnostic("loader", "module", "guest module", {
            {"name", module.name},
            {"path", module.sourcePath.string()},
            {"state", ModuleStateName(module.state)},
            {"load_bias", Hex(module.loadBias)},
            {"dependencies", dependencies},
            {"imports", std::to_string(module.imports.size())},
            {"exports", std::to_string(module.exports.size())},
            {"tls_module_id", std::to_string(module.tlsModuleId)},
        });

        size_t hleImports = 0;
        size_t hleDataImports = 0;
        size_t guestImports = 0;
        size_t unresolvedImports = 0;
        for (const auto& import : module.imports) {
            switch (import.resolution) {
            case Loader::ImportResolutionKind::HleExport: ++hleImports; break;
            case Loader::ImportResolutionKind::HleData: ++hleDataImports; break;
            case Loader::ImportResolutionKind::GuestModule: ++guestImports; break;
            case Loader::ImportResolutionKind::UnresolvedHle: ++unresolvedImports; break;
            }
            if (import.resolution != Loader::ImportResolutionKind::UnresolvedHle) continue;
            if (unresolvedEvents < kMaxUnresolvedEvents) {
                EmitDiagnostic("loader", "import", "unresolved HLE import", {
                    {"module", module.name},
                    {"nid", import.symbolName},
                    {"library", import.libraryName},
                    {"slot", Hex(import.address)},
                });
                ++unresolvedEvents;
            }
        }
        EmitDiagnostic("loader", "imports", "module import summary", {
            {"module", module.name},
            {"total", std::to_string(module.imports.size())},
            {"hle", std::to_string(hleImports)},
            {"hle_data", std::to_string(hleDataImports)},
            {"guest", std::to_string(guestImports)},
            {"unresolved", std::to_string(unresolvedImports)},
        });
    }
    if (unresolvedEvents >= kMaxUnresolvedEvents) {
        EmitDiagnostic("loader", "import", "unresolved import event limit reached",
            {{"limit", std::to_string(kMaxUnresolvedEvents)}});
    }
}

LayraRuntime::LoadedProcess LayraRuntime::LoadImage(const std::string& ebootPath) {
    if (ebootPath.empty()) {
        throw std::invalid_argument("Executable path cannot be empty.");
    }
    selfLoader_->BeginProcessLoad(*virtualMemory_);
    guestModules_.Clear();
    Loader::ModuleRegistry::Instance().Reset();
    {
        std::string dataSymbolError;
        if (!hleDataSymbols_.Initialize(*virtualMemory_,
                std::filesystem::path(ebootPath).filename().string(),
                dataSymbolError)) {
            throw std::runtime_error("Could not initialize HLE data symbols: " +
                dataSymbolError);
        }
    }

    std::filesystem::path path(ebootPath);
    if (!std::filesystem::exists(path)) {
        throw std::runtime_error("Executable file not found: " + ebootPath);
    }

    auto readImage = [&](const std::filesystem::path& imagePath) {
        const auto fileSize = std::filesystem::file_size(imagePath);
        if (fileSize > static_cast<uintmax_t>(INT32_MAX)) {
            throw std::runtime_error("Images larger than 2 GB are not currently supported: " + imagePath.string());
        }
        std::vector<uint8_t> bytes;
        if (!fileSystem_->TryReadAllBytes(imagePath.string(), bytes)) {
            throw std::runtime_error("Failed to read guest module: " + imagePath.string());
        }
        return bytes;
    };
    auto mainBytes = readImage(path);
    // Reserve the main image before dependencies are placed. Wukong's main
    // image is larger than the module search offset; without the reservation a
    // dependency lands inside the range the main image later overwrites.
    selfLoader_->ReserveMainImage(std::span(mainBytes), *virtualMemory_);
    std::vector<std::string> searchPaths;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        searchPaths = moduleSearchPaths_;
    }
    // Retail dumps keep game-specific modules in several conventional
    // folders, and a decrypted overlay may sit beside the SELF eboot. Expand
    // every configured root the same way, preferring decrypted copies, so
    // libfmod-style dependencies are not reported missing.
    std::vector<std::string> expandedPaths;
    auto addPath = [&](const std::filesystem::path& candidate) {
        if (candidate.empty()) return;
        if (!fileSystem_->Exists(candidate.string())) return;
        expandedPaths.push_back(candidate.string());
    };
    if (searchPaths.empty()) searchPaths.push_back(path.parent_path().string());
    for (const auto& configured : searchPaths) {
        const std::filesystem::path root(configured);
        addPath(root / "decrypted");
        addPath(root);
        for (const char* folder : {"sce_module", "sce_modules", "Media/Modules",
                                   "ps5_modules", "prx", "fakelib"}) {
            addPath(root / "decrypted" / folder);
            addPath(root / folder);
        }
    }
    if (!expandedPaths.empty()) searchPaths = std::move(expandedPaths);
    std::vector<std::filesystem::path> canonicalRoots;
    for (const auto& searchPath : searchPaths) {
        std::error_code error;
        auto canonical = std::filesystem::weakly_canonical(searchPath, error);
        if (!error) canonicalRoots.push_back(std::move(canonical));
    }
    if (canonicalRoots.empty()) throw std::runtime_error("No configured guest module search directory is available.");

    struct PendingModule {
        std::filesystem::path path;
        std::vector<uint8_t> bytes;
        std::vector<std::string> dependencies;
    };
    std::vector<PendingModule> orderedDependencies;
    std::unordered_map<std::string, uint8_t> visitState;
    std::unordered_map<std::string, std::string> namesByPath;
    std::unordered_map<std::string, std::string> pathsByName;
    std::unordered_map<std::string, std::string> aliasesByName;
    std::unordered_set<std::string> hleLibraries;
    for (const auto& exported : moduleManager_->Exports()) hleLibraries.insert(exported.libraryName);
    // Guest dependencies name files (libScePad.prx, libkernel.prx), while HLE
    // registrations use the module name (libScePad, libKernel). Compare stems,
    // not raw strings, or every system dependency looks like a missing file.
    auto moduleStem = [](std::string value) {
        std::transform(value.begin(), value.end(), value.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        for (const char* suffix : {".sprx", ".prx", ".so"}) {
            const std::string ending(suffix);
            if (value.size() >= ending.size() &&
                value.compare(value.size() - ending.size(), ending.size(), ending) == 0) {
                value.resize(value.size() - ending.size());
                break;
            }
        }
        return value;
    };
    std::unordered_set<std::string> hleStems;
    for (const auto& library : hleLibraries) hleStems.insert(moduleStem(library));
    auto isHleLibrary = [&](const std::string& name) {
        return hleStems.contains(moduleStem(name));
    };
    auto isSystemModule = [&](const std::string& name) {
        const std::string stem = moduleStem(name);
        return stem.rfind("libsce", 0) == 0 || stem == "libkernel" || stem == "libc" ||
            stem == "libpthread" || stem == "libm" || stem == "libstdc++";
    };
    auto isFakelibPath = [](const std::filesystem::path& candidate) {
        for (const auto& part : candidate) {
            std::string component = part.string();
            std::transform(component.begin(), component.end(), component.begin(),
                [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (component == "fakelib") return true;
        }
        return false;
    };
    // GPU libraries stay HLE-only. Any fakelib module whose name carries
    // Agc or Gnm (libSceAgc, libSceAgcDriver, libSceGnmDriver, ...) is not
    // loaded as a guest module. libc.prx and Ak*.prx audio modules keep their
    // existing load path.
    auto isFakelibGpuModuleName = [&](const std::string& name) {
        const std::string stem = moduleStem(name);
        return stem.find("agc") != std::string::npos || stem.find("gnm") != std::string::npos;
    };
    auto dependencyComponent = [](const std::string& name, std::filesystem::path& component) {
        component = std::filesystem::path(name);
        return !name.empty() && !component.is_absolute() && !component.has_parent_path() &&
            component.filename().string() == name && name != "." && name != ".." &&
            name.find(':') == std::string::npos && name.find('/') == std::string::npos &&
            name.find('\\') == std::string::npos;
    };
    auto normalizedPath = [](const std::filesystem::path& value) {
        std::string result = value.lexically_normal().string();
#ifdef _WIN32
        std::transform(result.begin(), result.end(), result.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
#endif
        return result;
    };
    auto pathWithin = [&](const std::filesystem::path& candidate, const std::filesystem::path& root) {
        const auto child = normalizedPath(candidate);
        auto parent = normalizedPath(root);
        if (!parent.empty() && parent.back() != std::filesystem::path::preferred_separator) parent.push_back(std::filesystem::path::preferred_separator);
        return child == normalizedPath(root) || child.rfind(parent, 0) == 0;
    };
    auto findDependencyFile = [&](const std::string& name) -> std::optional<std::filesystem::path> {
        std::filesystem::path component;
        if (!dependencyComponent(name, component)) return std::nullopt;
        const auto lowerCase = [](std::string value) {
            std::transform(value.begin(), value.end(), value.begin(),
                [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return value;
        };
        std::vector<std::string> candidates{component.string()};
        // PS5 dependency lists mix file names (libfmod.prx) with module names
        // that carry a version suffix (libRenoirCore.PS5). Append the
        // conventional module suffixes regardless of the existing extension.
        for (const char* extension : {".prx", ".sprx", ".so"}) {
            candidates.emplace_back(component.string() + extension);
        }
        const auto accept = [&](const std::filesystem::path& candidate)
            -> std::optional<std::filesystem::path> {
            std::error_code error;
            const auto canonical = std::filesystem::canonical(candidate, error);
            if (error || std::none_of(canonicalRoots.begin(), canonicalRoots.end(), [&](const auto& allowed) { return pathWithin(canonical, allowed); })) {
                return std::nullopt;
            }
            return canonical;
        };
        for (const auto& candidateName : candidates) {
            const std::string wanted = lowerCase(candidateName);
            for (const auto& root : canonicalRoots) {
                const auto direct = root / candidateName;
                if (fileSystem_->Exists(direct.string())) return accept(direct);
                std::error_code iterateError;
                std::filesystem::directory_iterator iterator(root, iterateError);
                if (iterateError) continue;
                for (const auto& entry : iterator) {
                    std::error_code entryError;
                    if (!entry.is_regular_file(entryError) || entryError) continue;
                    if (lowerCase(entry.path().filename().string()) == wanted) {
                        return accept(entry.path());
                    }
                }
            }
        }
        return std::nullopt;
    };
    auto resolveDependency = [&](const std::string& requester, const std::string& name) {
        std::filesystem::path component;
        if (!dependencyComponent(name, component)) {
            throw std::runtime_error("Module '" + requester + "' has unsafe dependency path '" + name + "'.");
        }
        const auto resolved = findDependencyFile(name);
        if (!resolved) {
            throw std::runtime_error("Module '" + requester + "' requires missing guest dependency '" + name + "'.");
        }
        return *resolved;
    };
    // A retail title that ships sce_module/libc.prx owns the guest libc
    // exports. Load that module even though Layra also registers two HLE libc
    // exports, and load it before every other module so its initializer runs
    // before dependent PRX initializers and before eboot entry. HLE libc
    // exports stay registered as the fallback for NIDs the guest PRX omits;
    // HLE LibcInternal is unrelated and unchanged.
    std::optional<std::filesystem::path> guestLibcPath;
    std::vector<uint8_t> guestLibcBytes;
    if (const auto locatedLibc = findDependencyFile("libc.prx")) {
        auto bytes = readImage(*locatedLibc);
        const auto probe = Loader::ProbeImageBytes(std::span(bytes));
        if (probe.executable) {
            guestLibcPath = *locatedLibc;
            guestLibcBytes = std::move(bytes);
            LOG_INFO("MODULE", "Title ships guest libc module '" + locatedLibc->string() +
                "'; loading it as a guest dependency; HLE libc exports remain fallback.");
        } else {
            LOG_INFO("MODULE", "Title libc image '" + locatedLibc->string() +
                "' is not loadable (" + probe.error + "); libc remains HLE-provided.");
        }
    }
    const bool guestLibcLoaded = guestLibcPath.has_value();
    const std::string guestLibcModuleName = guestLibcLoaded ? guestLibcPath->filename().string() : std::string();
    std::function<void(const std::filesystem::path&, const std::vector<uint8_t>&, const std::string&)> discover;
    discover = [&](const std::filesystem::path& currentPath, const std::vector<uint8_t>& currentBytes, const std::string& moduleName) {
        const std::string pathKey = normalizedPath(currentPath);
        const auto state = visitState.find(pathKey);
        if (state != visitState.end()) {
            if (state->second == 1) throw std::runtime_error("Guest module dependency cycle reaches '" + moduleName + "'.");
            return;
        }
        if (visitState.size() >= 256) throw std::runtime_error("Guest module graph exceeds the 256 module safety limit.");
        visitState[pathKey] = 1;
        namesByPath[pathKey] = moduleName;
        const auto needed = selfLoader_->DiscoverNeededLibraries(currentBytes);
        LOG_INFO("MODULE", "Discovered '" + moduleName + "' at '" + currentPath.string() +
            "' with dependencies=" + std::to_string(needed.size()));
        std::vector<std::string> guestDependencies;
        auto addGuestDependency = [&](const std::filesystem::path& resolved,
                                      const std::string& dependency,
                                      std::vector<uint8_t> dependencyBytes) {
            const std::string dependencyPathKey = normalizedPath(resolved);
            const std::string dependencyName = resolved.filename().string();
            if (dependencyName != dependency) {
                // A stem request (libfmod) may resolve to libfmod.prx. Record
                // the alias so import scopes and dependency order see the same
                // module under both names.
                if (moduleStem(dependencyName) != moduleStem(dependency)) {
                    throw std::runtime_error("Dependency identity '" + dependency + "' does not match selected module filename '" + dependencyName + "'.");
                }
                aliasesByName[dependency] = dependencyPathKey;
            }
            const auto [nameIt, inserted] = pathsByName.emplace(dependency, dependencyPathKey);
            if (!inserted && nameIt->second != dependencyPathKey) {
                throw std::runtime_error("Dependency identity '" + dependency + "' resolves to multiple guest files.");
            }
            guestDependencies.push_back(dependencyName);
            const auto dependencyState = visitState.find(dependencyPathKey);
            if (dependencyState != visitState.end() && dependencyState->second == 1) {
                throw std::runtime_error("Guest module dependency cycle: '" + moduleName + "' -> '" + dependency + "'.");
            }
            if (dependencyState == visitState.end()) {
                discover(resolved, dependencyBytes, dependencyName);
            }
        };
        for (const auto& dependency : needed) {
            const bool guestLibcDependency = guestLibcLoaded && moduleStem(dependency) == "libc";
            // Loader policy: skip fakelib GPU modules by name. This runs before
            // the HLE/system branches so each skipped module is logged by name
            // with the fakelib file that was rejected.
            if (!guestLibcDependency && isFakelibGpuModuleName(dependency)) {
                const auto located = findDependencyFile(dependency);
                if (located && isFakelibPath(*located)) {
                    LOG_INFO("MODULE", "Skipping fakelib GPU module '" + dependency +
                        "' ('" + located->string() + "') required by '" + moduleName +
                        "'; GPU libraries are HLE-only.");
                    EmitDiagnostic("loader", "module", "fakelib GPU module skipped", {
                        {"module", moduleName},
                        {"dependency", dependency},
                        {"path", located->string()},
                    });
                    continue;
                }
            }
            if (isHleLibrary(dependency) && !guestLibcDependency) {
                LOG_INFO("MODULE", "Dependency '" + dependency + "' of '" + moduleName + "' provided by HLE.");
                continue;
            }
            if (isSystemModule(dependency)) {
                // A retail system module is normally an encrypted SELF (or not
                // shipped at all). Leave it to HLE instead of failing the whole
                // load; its unresolved NIDs are reported per import.
                const auto located = findDependencyFile(dependency);
                std::vector<uint8_t> dependencyBytes;
                bool loadable = false;
                std::string reason = "no guest module file";
                if (located) {
                    dependencyBytes = readImage(*located);
                    const auto probe = Loader::ProbeImageBytes(std::span(dependencyBytes));
                    loadable = probe.executable;
                    if (!loadable) reason = probe.error;
                }
                if (!loadable) {
                    LOG_INFO("MODULE", "System dependency '" + dependency + "' of '" +
                        moduleName + "' left to HLE (" + reason + ").");
                    EmitDiagnostic("loader", "module", "system dependency left to HLE", {
                        {"module", moduleName},
                        {"dependency", dependency},
                        {"reason", reason},
                    });
                    continue;
                }
                addGuestDependency(*located, dependency, std::move(dependencyBytes));
                continue;
            }
            const auto resolved = resolveDependency(moduleName, dependency);
            addGuestDependency(resolved, dependency, readImage(resolved));
        }
        if (guestLibcLoaded && moduleStem(moduleName) != "libc" &&
            std::find(guestDependencies.begin(), guestDependencies.end(), guestLibcModuleName) == guestDependencies.end()) {
            // Guest libc exports bind for every guest module that imports libc
            // NIDs, even when the module does not list libc in DT_NEEDED
            // (libSceNpCppWebApi.prx in the PPSA05366 reference log imports 12
            // NIDs from guest libc.prx without listing libc as a dependency).
            guestDependencies.push_back(guestLibcModuleName);
        }
        visitState[pathKey] = 2;
        if (pathKey != normalizedPath(std::filesystem::canonical(path))) {
            orderedDependencies.push_back({currentPath, currentBytes, std::move(guestDependencies)});
        }
    };

    try {
        if (guestLibcLoaded) {
            discover(*guestLibcPath, guestLibcBytes, guestLibcModuleName);
        }
        discover(std::filesystem::canonical(path), mainBytes, path.filename().string());
        LoadedProcess process;
        for (auto& pending : orderedDependencies) {
            auto symbols = guestModules_.ResolutionMap(pending.dependencies);
            auto providers = guestModules_.ResolutionProviderMap(pending.dependencies);
            auto tlsSymbols = guestModules_.TlsResolutionMap(pending.dependencies);
            const auto image = selfLoader_->LoadAdditional(std::span(pending.bytes), *virtualMemory_, *moduleManager_,
                fileSystem_.get(), pending.path.parent_path().string(), symbols, providers,
                pending.path.filename().string(), tlsSymbols);
            Loader::GuestModule module;
            module.name = pending.path.filename().string();
            module.sourcePath = pending.path;
            module.loadBias = image->ImageBase();
            module.image = image;
            module.dependencies = std::move(pending.dependencies);
            module.imports = image->ImportedRelocations();
            module.exports = image->Exports();
            module.state = Loader::GuestModuleState::Relocated;
            module.tlsImageAddress = image->TlsImageAddress();
            module.tlsModuleId = image->TlsModuleId();
            module.tlsFileSize = image->TlsFileSize();
            module.tlsMemorySize = image->TlsMemorySize();
            module.tlsAlignment = image->TlsAlignment();
            const std::string loadedPathKey = normalizedPath(pending.path);
            const std::string loadedModuleName = module.name;
            const bool systemModule = isSystemModule(pending.path.filename().string());
            if (isFakelibPath(pending.path)) {
                // Non-GPU fakelib modules keep loading as before; log each one
                // so per-library decisions can be made later.
                LOG_INFO("MODULE", "Loaded fakelib module '" + pending.path.filename().string() +
                    "' from '" + pending.path.string() + "'.");
                EmitDiagnostic("loader", "module", "fakelib module loaded", {
                    {"module", pending.path.filename().string()},
                    {"path", pending.path.string()},
                });
            }
            guestModules_.Add(std::move(module));
            Loader::ModuleRegistry::Instance().RegisterModule(
                pending.path.string(), image, false, systemModule);
            for (const auto& [alias, aliasPath] : aliasesByName) {
                if (aliasPath == loadedPathKey) {
                    guestModules_.AddAlias(alias, loadedModuleName);
                }
            }
            process.dependencyImages.push_back(image);
            LOG_INFO("MODULE", "Mapped dependency '" + pending.path.filename().string() + "' at 0x" + std::to_string(image->ImageBase()));
        }
        auto mainGuestDependencies = selfLoader_->DiscoverNeededLibraries(mainBytes);
        mainGuestDependencies.erase(std::remove_if(mainGuestDependencies.begin(), mainGuestDependencies.end(),
            [&](const auto& name) {
                if (guestLibcLoaded && moduleStem(name) == "libc") return false;
                return isHleLibrary(name) || isSystemModule(name);
            }), mainGuestDependencies.end());
        if (guestLibcLoaded &&
            std::find(mainGuestDependencies.begin(), mainGuestDependencies.end(), guestLibcModuleName) == mainGuestDependencies.end()) {
            mainGuestDependencies.push_back(guestLibcModuleName);
        }
        auto symbols = guestModules_.ResolutionMap(mainGuestDependencies);
        auto providers = guestModules_.ResolutionProviderMap(mainGuestDependencies);
        auto tlsSymbols = guestModules_.TlsResolutionMap(mainGuestDependencies);
        selfLoader_->ReleaseMainImage(*virtualMemory_);
        process.mainImage = selfLoader_->LoadMainIntoExisting(std::span(mainBytes), *virtualMemory_, *moduleManager_,
            fileSystem_.get(), path.parent_path().string(), symbols, providers,
            path.filename().string(), tlsSymbols);
        Loader::GuestModule mainModule;
        mainModule.name = path.filename().string();
        mainModule.sourcePath = path;
        mainModule.loadBias = process.mainImage->ImageBase();
        mainModule.image = process.mainImage;
        mainModule.dependencies = process.mainImage->NeededLibraries();
        mainModule.imports = process.mainImage->ImportedRelocations();
        mainModule.exports = process.mainImage->Exports();
        mainModule.state = Loader::GuestModuleState::Relocated;
        mainModule.tlsImageAddress = process.mainImage->TlsImageAddress();
        mainModule.tlsModuleId = process.mainImage->TlsModuleId();
        mainModule.tlsFileSize = process.mainImage->TlsFileSize();
        mainModule.tlsMemorySize = process.mainImage->TlsMemorySize();
        mainModule.tlsAlignment = process.mainImage->TlsAlignment();
        for (auto it = mainModule.dependencies.begin(); it != mainModule.dependencies.end();) {
            const bool guestLibcDependency = guestLibcLoaded && moduleStem(*it) == "libc";
            if (isHleLibrary(*it) && !guestLibcDependency) it = mainModule.dependencies.erase(it); else ++it;
        }
        guestModules_.Add(std::move(mainModule));
        Loader::ModuleRegistry::Instance().RegisterModule(
            path.string(), process.mainImage, true, false);
        LOG_INFO("MODULE", "Loaded guest module graph size=" + std::to_string(guestModules_.Size()));
        return process;
    } catch (const std::exception& error) {
        LOG_ERROR("MODULE", std::string("Rolling back guest module load: ") + error.what());
        virtualMemory_->Clear();
        guestModules_.Clear();
        Loader::ModuleRegistry::Instance().Reset();
        throw;
    } catch (...) {
        LOG_ERROR("MODULE", "Rolling back guest module load after an unknown exception.");
        virtualMemory_->Clear();
        guestModules_.Clear();
        Loader::ModuleRegistry::Instance().Reset();
        throw;
    }
}

std::shared_ptr<std::atomic_bool> LayraRuntime::BeginRun() {
    std::shared_ptr<std::atomic_bool> token;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (state_ != RuntimeState::Idle && state_ != RuntimeState::Stopped && state_ != RuntimeState::Failed) {
            throw std::logic_error(std::string("Runtime cannot start while state is ") + RuntimeStateName(state_));
        }
        if (retainVirtualMemoryForWorkers_) {
            throw std::logic_error("Runtime cannot start while a detached guest worker retains memory.");
        }
        shutdownComplete_ = false;
        token = std::make_shared<std::atomic_bool>(false);
        if (!IsValidRuntimeTransition(state_, RuntimeState::Loading)) {
            throw std::logic_error("Invalid runtime transition to Loading.");
        }
        state_ = RuntimeState::Loading;
        lastResult_ = {};
        lastDiagnostics_.clear();
        lastSessionSummary_.clear();
        // A load failure must not report the engine of a previous run.
        lastBackendName_.clear();
        diagnosticStopAfterReached_ = false;
        activeCancellationToken_ = token;
    }
    // The frontend reads VideoOut outside the runtime lock. A new run must not
    // retain the previous title's frame; a failed submission/flip during this
    // run still preserves the frame that this run published. Every other
    // process-wide pool and handle table is reset by the same helper.
    ResetPerRunState();
    if (graphicsService_) graphicsService_->OnRunStart();
    return token;
}

void LayraRuntime::ResetPerRunState() {
    Diagnostics::Mb3Canary::Reset();
    Diagnostics::Mb3CanaryTrap::Reset();
    HLE::HleTraceRing::Instance().Reset();
    if (virtualMemory_) virtualMemory_->ResetAllocationLedger();
    HLE::DynamicHleStubs::Instance().Reset();
    dynamicHleStubByNid_.clear();
    dynamicHleStubPages_.clear();
    nextDynamicHleSlot_ = 0;
    Libs::Kernel::KernelExports::ResetProcessState();
    Libs::Kernel::RuntimeCompat::ResetProcessState();
    Libs::Agc::AgcExports::ResetState();
    HLE::GuestExceptionHandlers::ClearAll();
    Libs::VideoOut::VideoOutService::Instance().Reset();
    if (audioOutService_) audioOutService_->Reset();
    if (padService_) padService_->Reset();
    if (guestFileSystem_) guestFileSystem_->ResetRunState();
    Loader::ModuleRegistry::Instance().Reset();
}

bool LayraRuntime::Transition(RuntimeState state) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (state_ == state) return true;
    if (!IsValidRuntimeTransition(state_, state)) return false;
    state_ = state;
    return true;
}

void LayraRuntime::Complete(const RuntimeExecutionResult& result) {
    if (result.outcome == ExecutionOutcome::GuestReturned ||
        result.outcome == ExecutionOutcome::GuestRequestedExit) {
        HLE::HleTraceRing::Instance().DumpLast("normal close summary",
            HLE::HleTraceRing::kDumpCount);
    } else if (result.outcome == ExecutionOutcome::CooperativelyCancelled) {
        HLE::HleTraceRing::Instance().DumpLast("cooperative cancel summary",
            HLE::HleTraceRing::kCapacity);
    }
    // Guest execution has stopped at every call site that reaches Complete, so
    // no guest instruction can still reference an open descriptor.
    if (graphicsService_) graphicsService_->OnRunEnd();
    if (guestFileSystem_) guestFileSystem_->CloseHandles();
    std::string backend;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        const bool failed = result.outcome != ExecutionOutcome::GuestReturned &&
            result.outcome != ExecutionOutcome::GuestRequestedExit &&
            result.outcome != ExecutionOutcome::CooperativelyCancelled;
        const RuntimeState target = failed ? RuntimeState::Failed : RuntimeState::Stopped;
        if (state_ != target && IsValidRuntimeTransition(state_, target)) state_ = target;
        lastResult_ = result;
        lastDiagnostics_ = result.diagnostic;
        lastSessionSummary_ = std::string(ExecutionOutcomeName(result.outcome)) +
            " (guest result " + std::to_string(static_cast<int>(result.guestResult)) + ")";
        if (!lastBackendName_.empty()) lastSessionSummary_ += " via " + lastBackendName_;
        backend = lastBackendName_;
        activeCancellationToken_.reset();
    }
    EmitDiagnostic("runtime", "complete", "execution completed", {
        {"outcome", ExecutionOutcomeName(result.outcome)},
        {"guest_result", std::to_string(static_cast<int>(result.guestResult))},
        {"diagnostic", result.diagnostic},
        {"backend", backend},
        {"state", RuntimeStateName(GetState())},
    });
}

bool LayraRuntime::ResolveDynamicSymbol(uint64_t moduleHandle, const std::string& symbol, uint64_t& address) {
    if (symbol.empty()) return false;
    const auto tryExisting = [&](const std::string& key) {
        if (key.empty()) return false;
        // Guest exports are indexed by NID string in the module registry.
        if (guestModules_.TryResolve(key, address) && address != 0) return true;
        // HLE data objects expose real guest addresses.
        if (hleDataSymbols_.TryGetAddress(key, address)) return true;
        // A code export that the image already imports has a callable guest
        // stub. Reuse it instead of fabricating a new executable address.
        for (const auto& module : guestModules_.Modules()) {
            if (!module.image) continue;
            for (const auto& entry : module.image->ImportStubs()) {
                if (entry.first != 0 && entry.second == key) {
                    address = entry.first;
                    return true;
                }
            }
        }
        return false;
    };
    // 0x2001 is the PS5SDK libkernel pseudo-handle and 0x1 the libkernel_sys
    // handle used by payload code. Both resolve names to libkernel exports.
    constexpr uint64_t kLibkernelHandles[] = { 0x2001, 0x1 };
    const bool libkernelHandle = std::find(std::begin(kLibkernelHandles),
        std::end(kLibkernelHandles), moduleHandle) != std::end(kLibkernelHandles);
    if (libkernelHandle) {
        const std::string nid = HLE::ComputePsNid(symbol);
        HLE::ExportedFunction exportFunction;
        const bool registered = moduleManager_ &&
            (moduleManager_->TryGetExport(nid, exportFunction) ||
             moduleManager_->TryGetExportByName(symbol, exportFunction));
        if (registered) {
            if (tryExisting(exportFunction.nid)) return true;
            const uint64_t stub = AllocateDynamicHleStub(exportFunction.nid);
            if (stub != 0) {
                address = stub;
                LOG_INFO("RUNTIME", "sceKernelDlsym resolved libkernel symbol '" + symbol +
                    "' NID " + exportFunction.nid + " to dynamic HLE stub " + Hex(stub));
                return true;
            }
        }
        if (tryExisting(nid)) return true;
    }
    return tryExisting(symbol);
}

uint64_t LayraRuntime::AllocateDynamicHleStub(const std::string& nid) {
    if (nid.empty() || !virtualMemory_) return 0;
    const auto existing = dynamicHleStubByNid_.find(nid);
    if (existing != dynamicHleStubByNid_.end()) return existing->second;
    while (nextDynamicHleSlot_ < HLE::DynamicHleStubs::kMaxSlots) {
        const uint64_t slot = nextDynamicHleSlot_++;
        const uint64_t stubAddress = HLE::DynamicHleStubs::kBaseAddress +
            slot * HLE::DynamicHleStubs::kSlotStride;
        const uint64_t page = stubAddress & ~uint64_t{0xFFF};
        if (dynamicHleStubPages_.insert(page).second) {
            try {
                virtualMemory_->Map(page, 0x1000, 0, nullptr, 0,
                    Loader::ProgramHeaderFlags::Read |
                    Loader::ProgramHeaderFlags::Write |
                    Loader::ProgramHeaderFlags::Execute);
            } catch (const std::exception& error) {
                LOG_ERROR("RUNTIME", "Could not map dynamic HLE stub page at " + Hex(page) +
                    ": " + error.what());
                return 0;
            }
        }
        const uint8_t trap[] = { 0x0F, 0x0B, 0xC3 }; // UD2; RET
        if (!virtualMemory_->TryWrite(stubAddress, trap, sizeof(trap))) {
            LOG_ERROR("RUNTIME", "Could not write dynamic HLE stub at " + Hex(stubAddress));
            return 0;
        }
        if (!HLE::DynamicHleStubs::Instance().Register(stubAddress, nid)) return 0;
        dynamicHleStubByNid_.emplace(nid, stubAddress);
        return stubAddress;
    }
    return 0;
}

RuntimeExecutionResult LayraRuntime::ExecuteReserved(
    const std::string& ebootPath,
    const std::shared_ptr<std::atomic_bool>& cancellationToken)
{
    // Every exit path closes the per-title run log. Load failures before the
    // title is known return buffered entries to the base log.
    struct RunLogGuard {
        ~RunLogGuard() { Logging::Log::Instance().EndRunLog(); }
    } runLogGuard;
    RuntimeExecutionResult result;
    bool stillLoading = true;
    auto cancelled = [&] {
        return RuntimeExecutionResult{ExecutionOutcome::CooperativelyCancelled,
            HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED,
            "Execution stopped at a cooperative runtime boundary."};
    };

    const auto phaseStart = std::chrono::steady_clock::now();
    auto emitPhase = [&](const char* phase) {
        const auto now = std::chrono::steady_clock::now();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - phaseStart).count();
        EmitDiagnostic("phase", phase, std::string("phase completed: ") + phase,
            {{"elapsed_ms", std::to_string(elapsed)}});
    };
    try {
        LOG_INFO("RUNTIME", "Loading: " + ebootPath);
        EmitDiagnostic("loader", "load", "loading executable",
            {{"path", ebootPath}});
        auto process = LoadImage(ebootPath);
        auto image = process.mainImage;
        Logging::Log::Instance().SetRunTitle(image->TitleId(), image->Title());
        Libs::Kernel::RuntimeCompat::DirectV2::ConfigureTitleBudget(image->SupportsPs5Pro());
        stillLoading = false;
        // Bind the main image's real proc_param block for this run before any
        // dependency initializer can call sceKernelGetProcParam. The size at
        // +0 is read through guest memory and validated there.
        Libs::Kernel::KernelExports::ProcessState processState;
        processState.procParamAddress = image->ProcParamAddress();
        if (processState.procParamAddress != 0 &&
            virtualMemory_->TryRead(processState.procParamAddress,
                reinterpret_cast<uint8_t*>(&processState.procParamSize),
                sizeof(processState.procParamSize))) {
            processState.procParamValid =
                processState.procParamSize >= Libs::Kernel::KernelExports::kProcParamMinimumSize;
        }
        Libs::Kernel::KernelExports::SetProcessState(processState);
        LOG_INFO("RUNTIME", "Main module proc_param address=0x" +
            [&] { std::ostringstream out; out << std::hex << processState.procParamAddress; return out.str(); }() +
            " size=0x" +
            [&] { std::ostringstream out; out << std::hex << processState.procParamSize; return out.str(); }() +
            (processState.procParamAddress == 0 ? " (absent)" :
                processState.procParamValid ? " (valid)" : " (invalid)"));
        EmitDiagnostic("loader", "proc_param",
            processState.procParamAddress == 0 ? "main module has no proc_param" :
            processState.procParamValid ? "main module proc_param validated" :
            "main module proc_param rejected", {
                {"address", Hex(processState.procParamAddress)},
                {"size", Hex(processState.procParamSize)},
                {"size_decimal", std::to_string(processState.procParamSize)},
                {"present", processState.procParamAddress != 0 ? "true" : "false"},
                {"valid", processState.procParamValid ? "true" : "false"},
            });
        emitPhase("load");
        // sceKernelDlsym must see the modules loaded for this run. The guard
        // clears the process-global resolver on every return path.
        struct DynamicSymbolGuard {
            explicit DynamicSymbolGuard(LayraRuntime& runtime) {
                Libs::Kernel::KernelExports::SetDynamicSymbolResolver(
                    [&runtime](uint64_t handle, const std::string& symbol, uint64_t& address) {
                        return runtime.ResolveDynamicSymbol(handle, symbol, address);
                    });
            }
            ~DynamicSymbolGuard() {
                Libs::Kernel::KernelExports::SetDynamicSymbolResolver({});
            }
        } dynamicSymbolGuard(*this);
        EmitImageDiagnostics(*image);
        BuildGuestAddressMap();
        if (ReachDiagnosticStage("load", cancellationToken)) {
            result = cancelled();
            Complete(result);
            return result;
        }
        if (cancellationToken->load(std::memory_order_acquire)) {
            result = cancelled();
            Complete(result);
            return result;
        }
        const auto guestModules = guestModules_.Modules();
        // Bind every loaded module's HLE import stubs before any initializer
        // runs. A dependency initializer can call a callback in another module
        // that imports an HLE export, so an owner-scoped stub map is too small.
        const auto boundImportStubs = guestModules_.ImportStubs();
        auto requiredUnresolved = std::make_shared<std::unordered_set<uint64_t>>();
        std::unordered_set<std::string> requiredNids;
        for (const auto& module : guestModules) {
            for (const auto& import : module.imports) {
                if (import.resolution == Loader::ImportResolutionKind::UnresolvedHle &&
                    import.required) {
                    requiredNids.insert(import.symbolName);
                }
            }
        }
        for (const auto& module : guestModules) {
            if (!module.image) continue;
            for (const auto& [stub, nid] : module.image->ImportStubs()) {
                if (requiredNids.contains(nid)) requiredUnresolved->insert(stub);
            }
        }
        std::shared_ptr<Diagnostics::IExecutionObserver> executionRecorder;
        bool stopOnUnresolved = false;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            executionRecorder = executionRecorder_;
            stopOnUnresolved = stopOnUnresolvedRequired_;
        }
        if (!Transition(RuntimeState::Initializing)) {
            result = cancelled();
            Complete(result);
            return result;
        }

        LOG_INFO("RUNTIME", "Entry: 0x" + std::to_string(image->EntryPoint()));
        Cpu::CpuBackendKind backendKind;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            backendKind = cpuBackendKind_;
        }
        auto cpuBackend = Cpu::CreateCpuBackend(backendKind, moduleManager_);
        if (!cpuBackend) {
            throw std::runtime_error(std::string("CPU backend '") +
                Cpu::CpuBackendKindName(backendKind) + "' is not available on this host.");
        }
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            lastBackendName_ = cpuBackend->BackendName();
        }
        LOG_INFO("RUNTIME", "Guest CPU backend: " + cpuBackend->BackendName());
        EmitDiagnostic("cpu", "backend", "selected CPU backend",
            {{"backend", cpuBackend->BackendName()},
             {"requested", Cpu::CpuBackendKindName(backendKind)}});
        Cpu::CpuDispatcher dispatcher(virtualMemory_, moduleManager_, std::move(cpuBackend));
        Loader::GuestTlsManager tlsManager;
        for (const auto& module : guestModules) {
            if (module.tlsModuleId == 0) continue;
            if (!module.image || module.tlsMemorySize != module.image->TlsMemorySize() ||
                module.tlsFileSize != module.image->TlsFileSize() ||
                module.tlsFileSize > module.tlsMemorySize ||
                module.image->TlsImage().size() != module.tlsFileSize ||
                module.tlsAlignment != module.image->TlsAlignment() || module.tlsAlignment == 0 ||
                module.tlsImageAddress != module.image->TlsImageAddress()) {
                throw std::runtime_error("TLS metadata validation failed for guest module '" + module.name + "'.");
            }
            const uint64_t alignmentBias = (module.tlsImageAddress - module.image->ImageBase()) % module.tlsAlignment;
            const uint64_t registeredOffset = tlsManager.RegisterModule(module.tlsModuleId,
                module.image->TlsImage(), module.tlsMemorySize, module.tlsAlignment, alignmentBias);
            if (registeredOffset != module.image->TlsStaticOffset()) {
                throw std::runtime_error("TLS static layout mismatch for guest module '" + module.name +
                    "': loader=" + std::to_string(module.image->TlsStaticOffset()) +
                    " runtime=" + std::to_string(registeredOffset) + ".");
            }
            LOG_INFO("RUNTIME", "Registered TLS module '" + module.name + "' id=" +
                std::to_string(module.tlsModuleId) + " template=" +
                std::to_string(module.tlsFileSize) + "/" + std::to_string(module.tlsMemorySize) +
                " align=" + std::to_string(module.tlsAlignment) + " static_offset=" +
                std::to_string(registeredOffset));
        }
        std::shared_ptr<Loader::GuestTlsContext> primaryTlsContext;
        if (!tlsManager.Modules().empty()) {
            primaryTlsContext = tlsManager.CreateThreadContext(virtualMemory_);
            dispatcher.SetGuestTlsContext(primaryTlsContext);
            LOG_INFO("RUNTIME", "Allocated primary guest TLS context TP=0x" +
                std::to_string(primaryTlsContext->ThreadPointer()) + " static_size=" +
                std::to_string(tlsManager.StaticSize()));
        }
        const HLE::Generation generation = image->GetElfHeader().AbiVersion() == 2
            ? HLE::Generation::Gen5 : HLE::Generation::Gen4;
        auto threadScheduler = std::make_shared<HLE::GuestThreadScheduler>(
            virtualMemory_, moduleManager_, &tlsManager, generation,
            boundImportStubs, image->RuntimeSymbols(), cancellationToken,
            executionRecorder);
        const uint64_t mainThreadHandle = threadScheduler->RegisterMainThread(nullptr);
        HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(mainThreadHandle);
        HLE::GuestThreadExecution::SetScheduler(threadScheduler);
        LOG_INFO("RUNTIME", "Guest thread scheduler installed; primary handle=" +
            std::to_string(mainThreadHandle));
        std::chrono::milliseconds heartbeatInterval{5000};
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            heartbeatInterval = heartbeatInterval_;
        }
        auto heartbeat = std::make_unique<RuntimeHeartbeat>(threadScheduler, heartbeatInterval);
        auto unsupportedObserved = std::make_shared<std::atomic_bool>(false);
        auto exitReason = std::make_shared<std::atomic<Cpu::CpuExitReason>>(Cpu::CpuExitReason::None);
        auto dispatchOptions = [&] {
            Cpu::CpuExecutionOptions options;
            options.cancellationToken = cancellationToken;
            options.exitReason = exitReason;
            options.unsupportedOperationObserved = unsupportedObserved;
            options.observer = executionRecorder;
            options.requiredUnresolvedImports = requiredUnresolved;
            options.stopOnUnresolvedRequired = stopOnUnresolved;
            options.traceRegStart = traceRegStart_;
            options.traceRegEnd = traceRegEnd_;
            options.traceRegLimit = traceRegLimit_;
            return options;
        };
        auto runInitializer = [&](const std::shared_ptr<Loader::SelfImage>& owner,
                                  uint64_t address, const std::string& description) {
            if (cancellationToken->load(std::memory_order_acquire)) return HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED;
            LOG_INFO("RUNTIME", "Running " + description + " at 0x" + std::to_string(address));
            EmitDiagnostic("initializer", "init", "dispatching initializer",
                {{"description", description}, {"address", Hex(address)}});
            const auto code = dispatcher.DispatchFunction(address, generation, boundImportStubs,
                owner->RuntimeSymbols(), dispatchOptions());
            EmitDiagnostic("initializer", "init",
                code == HLE::OrbisGen2Result::ORBIS_GEN2_OK
                    ? "initializer completed" : "initializer returned failure",
                {{"description", description},
                 {"address", Hex(address)},
                 {"guest_result", std::to_string(static_cast<int>(code))},
                 {"exit_reason", CpuExitReasonName(dispatcher.LastExitReason())},
                 {"detail", dispatcher.LastError()}});
            return code;
        };
        auto initializerFailed = [&](const std::string& description, HLE::OrbisGen2Result code) {
            if (heartbeat) heartbeat->Stop();
            if (cancellationToken->load(std::memory_order_acquire) ||
                code == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED) {
                result = cancelled();
            } else if (dispatcher.LastExitReason() == Cpu::CpuExitReason::GuestException) {
                result = {ExecutionOutcome::InitializerFailure, code,
                    dispatcher.LastError().empty() ? description + " raised a guest exception."
                                                   : dispatcher.LastError()};
            } else if (!dispatcher.LastError().empty()) {
                result = {ExecutionOutcome::HostBackendFailure, code, dispatcher.LastError()};
            } else if (code == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_IMPLEMENTED ||
                       code == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND) {
                result = {ExecutionOutcome::UnsupportedOperation, code,
                    description + " reached an unsupported HLE operation."};
            } else {
                result = {ExecutionOutcome::InitializerFailure, code,
                    description + " failed with guest result " + std::to_string(static_cast<int>(code)) + "."};
            }
            EmitDiagnostic("initializer", "init", "initializer failed", {
                {"description", description},
                {"guest_result", std::to_string(static_cast<int>(code))},
                {"exit_reason", CpuExitReasonName(dispatcher.LastExitReason())},
                {"detail", dispatcher.LastError()},
            });
            // Dispatch returned. Give every guest worker a bounded grace period
            // to observe the shutdown token before releasing mappings.
            HLE::GuestThreadExecution::SetScheduler(nullptr);
            EmitDiagnostic("runtime", "shutdown", "initializer cleanup started", {});
            const size_t detachedWorkers = threadScheduler->Shutdown(std::chrono::milliseconds(2000));
            EmitDiagnostic("runtime", "shutdown", "scheduler shutdown finished",
                {{"detached_workers", std::to_string(detachedWorkers)}});
            threadScheduler.reset();
            HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(0);
            HLE::GuestThreadExecution::SetCurrentFiberAddress(0);
            dispatcher.SetGuestTlsContext(nullptr);
            primaryTlsContext.reset();
            if (detachedWorkers == 0) {
                EmitDiagnostic("runtime", "shutdown", "guest memory clear started", {});
                virtualMemory_->Clear();
                guestModules_.Clear();
                Loader::ModuleRegistry::Instance().Reset();
                EmitDiagnostic("runtime", "shutdown", "guest memory clear finished", {});
            } else {
                retainVirtualMemoryForWorkers_ = true;
                EmitDiagnostic("runtime", "shutdown",
                    "detached guest workers retain memory; skipping unmap",
                    {{"detached_workers", std::to_string(detachedWorkers)}});
            }
        };

        auto moduleNameFor = [&](const std::shared_ptr<Loader::SelfImage>& moduleImage) {
            for (const auto& module : guestModules_.Modules()) {
                if (module.image == moduleImage) return module.name;
            }
            return std::string("<unknown module>");
        };
        auto runImageInitializers = [&](const std::shared_ptr<Loader::SelfImage>& moduleImage,
                                        const std::string& moduleName) {
            if (moduleImage->InitFunctionEntryPoint() != 0) {
                const auto code = runInitializer(moduleImage, moduleImage->InitFunctionEntryPoint(),
                    moduleName + " DT_INIT initializer");
                if (code != HLE::OrbisGen2Result::ORBIS_GEN2_OK) {
                    initializerFailed(moduleName + " DT_INIT initializer", code);
                    return false;
                }
            }
            for (size_t i = 0; i < moduleImage->InitializerFunctions().size(); ++i) {
                const auto code = runInitializer(moduleImage, moduleImage->InitializerFunctions()[i],
                    moduleName + " init-array initializer " + std::to_string(i));
                if (code != HLE::OrbisGen2Result::ORBIS_GEN2_OK) {
                    initializerFailed(moduleName + " init-array initializer " + std::to_string(i), code);
                    return false;
                }
            }
            guestModules_.SetState(moduleName, Loader::GuestModuleState::Initialized);
            return true;
        };

        for (size_t i = 0; i < image->PreInitializerFunctions().size(); ++i) {
            const auto code = runInitializer(image, image->PreInitializerFunctions()[i],
                "pre-initializer " + std::to_string(i));
            if (code != HLE::OrbisGen2Result::ORBIS_GEN2_OK) {
                initializerFailed("Pre-initializer " + std::to_string(i), code);
                Complete(result);
                return result;
            }
        }
        for (const auto& dependencyImage : process.dependencyImages) {
            const std::string name = moduleNameFor(dependencyImage);
            if (!runImageInitializers(dependencyImage, name)) {
                guestModules_.SetState(name, Loader::GuestModuleState::Failed);
                Complete(result);
                return result;
            }
        }
        const std::string mainModuleName = moduleNameFor(image);
        // SharpEmu starts only preloaded modules. The main image's _start owns
        // its DT_INIT/init-array calls, so running them here would execute the
        // CRT constructors twice. Preinit arrays still run before entry.
        EmitDiagnostic("initializer", "init",
            "main image initializers deferred to guest entry",
            {{"module", mainModuleName},
             {"dt_init", Hex(image->InitFunctionEntryPoint())},
             {"init_array", std::to_string(image->InitializerFunctions().size())}});
        emitPhase("init");
        if (ReachDiagnosticStage("init", cancellationToken)) {
            result = cancelled();
            Complete(result);
            return result;
        }

        if (cancellationToken->load(std::memory_order_acquire) || !Transition(RuntimeState::Running)) {
            result = cancelled();
            Complete(result);
            return result;
        }

        // A one-shot test seam lets the runtime integration suite replace the
        // logical thread context at this exact lifecycle boundary. The normal
        // runtime path has no hook installed.
        std::function<void(Cpu::CpuDispatcher&, Loader::GuestTlsManager&)> beforeEntryHook;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            beforeEntryHook = std::move(beforeProcessEntryHookForTesting_);
            beforeProcessEntryHookForTesting_ = {};
        }
        if (beforeEntryHook) beforeEntryHook(dispatcher, tlsManager);

        if (ReachDiagnosticStage("entry", cancellationToken)) {
            result = cancelled();
            Complete(result);
            return result;
        }

        const std::string imageName = std::filesystem::path(ebootPath).filename().string();
        LOG_INFO("RUNTIME", "Dispatching process entry at 0x" + std::to_string(image->EntryPoint()) +
            " with primary guest TLS context " + (primaryTlsContext ? "attached" : "absent"));
        EmitDiagnostic("cpu", "entry", "dispatching process entry", {
            {"address", Hex(image->EntryPoint())},
            {"backend", LastBackendName()},
            {"tls_context", primaryTlsContext ? "attached" : "absent"},
            {"image", imageName.empty() ? "eboot.bin" : imageName},
        });
        const auto guestCode = dispatcher.DispatchEntry(image->EntryPoint(), generation,
            boundImportStubs, image->RuntimeSymbols(),
            imageName.empty() ? "eboot.bin" : imageName, dispatchOptions());
        if (heartbeat) heartbeat->Stop();
        emitPhase("entry");
        // The guest entry has now had the opportunity to run its own CRT
        // initializers. Record the module as initialized only after entry
        // returns successfully; a faulting entry did not finish them.
        if (guestCode == HLE::OrbisGen2Result::ORBIS_GEN2_OK) {
            guestModules_.SetState(mainModuleName, Loader::GuestModuleState::Initialized);
        } else {
            EmitDiagnostic("initializer", "entry",
                "main image initializers did not complete because entry failed",
                {{"guest_result", Hex(static_cast<uint64_t>(guestCode))}});
        }
        threadScheduler->FinishMainThread();
        // DispatchEntry has joined the native worker. Guest worker threads get
        // a bounded shutdown before their TLS/memory dependencies disappear.
        HLE::GuestThreadExecution::SetScheduler(nullptr);
        const size_t detachedWorkers = threadScheduler->Shutdown(std::chrono::milliseconds(2000));
        if (detachedWorkers != 0) {
            retainVirtualMemoryForWorkers_ = true;
            EmitDiagnostic("runtime", "shutdown",
                "detached guest workers retain memory; skipping unmap",
                {{"detached_workers", std::to_string(detachedWorkers)}});
        }
        threadScheduler.reset();
        HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(0);
        HLE::GuestThreadExecution::SetCurrentFiberAddress(0);
        dispatcher.SetGuestTlsContext(nullptr);
        primaryTlsContext.reset();
        const auto finalExitReason = exitReason->load(std::memory_order_acquire);
        EmitDiagnostic("cpu", "entry", "process entry returned", {
            {"guest_result", std::to_string(static_cast<int>(guestCode))},
            {"guest_rax", Hex(dispatcher.LastGuestRax())},
            {"exit_reason", CpuExitReasonName(finalExitReason)},
            {"detail", dispatcher.LastError()},
            {"unsupported_observed", unsupportedObserved->load(std::memory_order_acquire) ? "true" : "false"},
        });
        if (cancellationToken->load(std::memory_order_acquire) ||
            finalExitReason == Cpu::CpuExitReason::CooperativeCancellation ||
            guestCode == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED) {
            result = cancelled();
        } else if (finalExitReason == Cpu::CpuExitReason::GuestRequestedExit) {
            result = {ExecutionOutcome::GuestRequestedExit, guestCode,
                "Guest invoked the process-exit callback."};
        } else if (finalExitReason == Cpu::CpuExitReason::GuestException) {
            // Guest faults complete normally with an architectural result, so
            // the backend diagnostic must not be reclassified as a host failure.
            const std::string detail = dispatcher.LastError().empty()
                ? "Guest execution stopped with result " +
                  std::to_string(static_cast<int>(guestCode)) + "."
                : dispatcher.LastError();
            result = {ExecutionOutcome::GuestException, guestCode, detail};
        } else if (!dispatcher.LastError().empty()) {
            result = {ExecutionOutcome::HostBackendFailure, guestCode, dispatcher.LastError()};
        } else if (guestCode != HLE::OrbisGen2Result::ORBIS_GEN2_OK) {
            if (guestCode == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_IMPLEMENTED ||
                guestCode == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND) {
                result = {ExecutionOutcome::UnsupportedOperation, guestCode,
                    "Guest execution encountered an unresolved or unsupported HLE operation."};
            } else {
                result = {ExecutionOutcome::GuestException, guestCode,
                    "Guest execution stopped with result " + std::to_string(static_cast<int>(guestCode)) + "."};
            }
        } else if (unsupportedObserved->load(std::memory_order_acquire)) {
            result = {ExecutionOutcome::UnsupportedOperation, guestCode,
                "Guest returned, but at least one HLE import reported an unsupported operation."};
        } else {
            result = {ExecutionOutcome::GuestReturned, guestCode, {}};
        }
    } catch (const std::exception& error) {
        const auto outcome = stillLoading ? ExecutionOutcome::ExecutableLoadFailure
                                          : ExecutionOutcome::HostBackendFailure;
        result = {outcome,
            stillLoading ? HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND
                         : HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP,
            std::string(stillLoading ? "Executable loading failed: " : "Runtime execution failed: ") + error.what()};
        LOG_ERROR("RUNTIME", result.diagnostic);
        EmitDiagnostic(stillLoading ? "loader" : "runtime",
            stillLoading ? "load_failure" : "host_failure",
            stillLoading ? "executable loading failed" : "runtime execution failed",
            {{"detail", error.what()},
             {"outcome", ExecutionOutcomeName(outcome)}});
    } catch (...) {
        result = {ExecutionOutcome::HostBackendFailure,
            HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP,
            "Runtime execution failed with an unknown host exception."};
        EmitDiagnostic("runtime", "host_failure",
            "runtime execution failed with an unknown host exception",
            {{"outcome", ExecutionOutcomeName(result.outcome)}});
    }

    Complete(result);
    LOG_INFO("RUNTIME", "Execution finished: " + std::string(ExecutionOutcomeName(result.outcome)));
    return result;
}

RuntimeExecutionResult LayraRuntime::RunDetailed(const std::string& ebootPath) {
    auto cancellationToken = BeginRun();
    Logging::Log::Instance().BeginRunLog(TitleLogFallbackLabel(ebootPath));
    return ExecuteReserved(ebootPath, cancellationToken);
}

HLE::OrbisGen2Result LayraRuntime::Run(const std::string& ebootPath) {
    const auto result = RunDetailed(ebootPath);
    if (result.outcome == ExecutionOutcome::ExecutableLoadFailure) {
        throw std::runtime_error(result.diagnostic);
    }
    return result.guestResult;
}

std::shared_ptr<RuntimeExecutionTask> LayraRuntime::StartAsync(const std::string& ebootPath) {
    auto self = shared_from_this();
    auto cancellationToken = BeginRun();
    Logging::Log::Instance().BeginRunLog(TitleLogFallbackLabel(ebootPath));
    auto state = std::make_shared<AsyncExecutionState>();
    auto weakSelf = std::weak_ptr<LayraRuntime>(self);
    auto task = std::shared_ptr<RuntimeExecutionTask>(
        new RuntimeExecutionTask(cancellationToken, state, [weakSelf] {
            if (const auto runtime = weakSelf.lock()) runtime->RequestStop();
        }));
    try {
        task->worker_ = std::thread([self = std::move(self), cancellationToken, state, ebootPath] {
            const auto result = self->ExecuteReserved(ebootPath, cancellationToken);
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                state->result = result;
                state->finished = true;
            }
            state->changed.notify_all();
        });
    } catch (const std::exception& error) {
        RuntimeExecutionResult failure{ExecutionOutcome::HostBackendFailure,
            HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP,
            std::string("Could not start runtime worker: ") + error.what()};
        Logging::Log::Instance().EndRunLog();
        Complete(failure);
        throw;
    }
    return task;
}

bool LayraRuntime::RequestStop() noexcept {
    try {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (!activeCancellationToken_) return false;
        activeCancellationToken_->store(true, std::memory_order_release);
        if (graphicsService_) graphicsService_->CancelPending();
        if (state_ == RuntimeState::Stopping) return true;
        if (state_ == RuntimeState::Loading || state_ == RuntimeState::Initializing ||
            state_ == RuntimeState::Running) {
            if (IsValidRuntimeTransition(state_, RuntimeState::Stopping)) {
                state_ = RuntimeState::Stopping;
                return true;
            }
        }
        return false;
    } catch (...) {
        return false;
    }
}

RuntimeSnapshot LayraRuntime::GetSnapshot() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return {state_, lastResult_};
}

RuntimeState LayraRuntime::GetState() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return state_;
}

std::string LayraRuntime::LastExecutionDiagnostics() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return lastDiagnostics_;
}

std::string LayraRuntime::LastSessionSummary() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return lastSessionSummary_;
}

void LayraRuntime::SetCpuBackend(Cpu::CpuBackendKind kind) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (state_ == RuntimeState::Loading || state_ == RuntimeState::Initializing ||
        state_ == RuntimeState::Running || state_ == RuntimeState::Stopping) {
        throw std::logic_error("The guest CPU backend cannot change during execution.");
    }
    cpuBackendKind_ = kind;
}

Cpu::CpuBackendKind LayraRuntime::GetCpuBackend() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return cpuBackendKind_;
}

std::string LayraRuntime::LastBackendName() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return lastBackendName_;
}

void LayraRuntime::SetModuleSearchPaths(std::vector<std::string> paths) {
    std::vector<std::string> normalized;
    std::unordered_set<std::string> seen;
    for (auto& path : paths) {
        if (path.empty()) throw std::invalid_argument("Guest module search paths cannot contain an empty path.");
        std::error_code error;
        auto canonical = std::filesystem::weakly_canonical(path, error);
        if (error) throw std::invalid_argument("Could not normalize guest module search path: " + path);
        auto value = canonical.string();
#ifdef _WIN32
        std::string key = value;
        std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
#else
        const std::string key = value;
#endif
        if (seen.insert(key).second) normalized.push_back(std::move(value));
    }
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (state_ == RuntimeState::Loading || state_ == RuntimeState::Initializing ||
        state_ == RuntimeState::Running || state_ == RuntimeState::Stopping) {
        throw std::logic_error("Guest module search paths cannot change during execution.");
    }
    moduleSearchPaths_ = std::move(normalized);
}

void LayraRuntime::SetRelocationWatch(std::string module, uint64_t offset, uint64_t size) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (state_ == RuntimeState::Loading || state_ == RuntimeState::Initializing ||
        state_ == RuntimeState::Running || state_ == RuntimeState::Stopping) {
        throw std::logic_error("The relocation watch cannot change during execution.");
    }
    selfLoader_->SetRelocationWatch(std::move(module), offset, size);
}

void LayraRuntime::SetHeartbeatIntervalForTesting(std::chrono::milliseconds interval) {
    if (interval.count() <= 0) {
        throw std::invalid_argument("Heartbeat interval must be positive.");
    }
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (state_ == RuntimeState::Loading || state_ == RuntimeState::Initializing ||
        state_ == RuntimeState::Running || state_ == RuntimeState::Stopping) {
        throw std::logic_error("The heartbeat interval cannot change during execution.");
    }
    heartbeatInterval_ = interval;
}

void LayraRuntime::SetTraceReg(uint64_t start, uint64_t end, uint64_t limit) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (state_ == RuntimeState::Initializing ||
        state_ == RuntimeState::Running || state_ == RuntimeState::Stopping) {
        throw std::logic_error("The register trace cannot change during execution.");
    }
    traceRegStart_ = start;
    traceRegEnd_ = end;
    traceRegLimit_ = limit;
}

bool LayraRuntime::SetGuestMounts(const std::vector<Libs::Kernel::GuestMountSpec>& mounts,
                                  std::string& error) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (state_ == RuntimeState::Loading || state_ == RuntimeState::Initializing ||
        state_ == RuntimeState::Running || state_ == RuntimeState::Stopping) {
        error = "guest mounts cannot change during execution";
        return false;
    }
    if (!guestFileSystem_) {
        error = "guest filesystem is unavailable";
        return false;
    }
    return guestFileSystem_->ConfigureMounts(mounts, error);
}

bool LayraRuntime::SetGuestTitleMounts(const std::string& contentRoot,
                                       const std::string& titleRoot,
                                       std::string& error) {
    namespace fs = std::filesystem;
    const fs::path content(contentRoot);
    const fs::path title(titleRoot);
    if (content.empty() || title.empty()) {
        error = "title content and data roots cannot be empty";
        return false;
    }
    std::error_code ec;
    const fs::path savedata = title / "savedata0";
    const fs::path temp = title / "temp0";
    fs::create_directories(savedata, ec);
    if (ec) {
        error = "could not create title savedata directory: " + ec.message();
        return false;
    }
    fs::create_directories(temp, ec);
    if (ec) {
        error = "could not create title temp directory: " + ec.message();
        return false;
    }
    return SetGuestMounts({{"/app0", content, true},
                           {"/savedata0", savedata, false},
                           {"/temp0", temp, false}}, error);
}

void LayraRuntime::SetBeforeProcessEntryHookForTesting(
    std::function<void(Cpu::CpuDispatcher&, Loader::GuestTlsManager&)> hook) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    // Allow the same inactive states as BeginRun so a test can install the hook
    // again for a second sequential launch on one runtime object.
    if (state_ != RuntimeState::Idle && state_ != RuntimeState::Stopped &&
        state_ != RuntimeState::Failed) {
        throw std::logic_error("The process-entry test hook can only be set while runtime is idle or stopped.");
    }
    beforeProcessEntryHookForTesting_ = std::move(hook);
}

} // namespace Layra::Core::Runtime
