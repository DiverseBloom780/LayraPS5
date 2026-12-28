// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <memory>
#include <functional>
#include <unordered_map>
#include <map>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <chrono>
#include "cpu_context.h"
#include "module_manager.h"
#include "../core/loader/guest_tls.h"
#include "../core/diagnostics/execution_observer.h"

namespace Layra::HLE {

struct GuestThreadStartRequest {
    uint64_t threadHandle = 0;
    uint64_t entryPoint = 0;
    uint64_t argument = 0;
    uint64_t attributeAddress = 0;
    std::string name;
    int priority = 0;
    uint64_t affinityMask = 0;
};

struct GuestThreadSnapshot {
    uint64_t threadHandle = 0;
    std::string name;
    std::string state;
    uint64_t rip = 0;
    std::string blockReason;
};

class IGuestThreadScheduler {
public:
    virtual ~IGuestThreadScheduler() = default;

    virtual void RegisterGuestThreadContext(uint64_t threadHandle, CpuContext* context) = 0;
    virtual uint64_t AllocateThreadHandle() = 0;
    virtual uint64_t RegisterMainThread(CpuContext* context) = 0;
    virtual bool TryGetGuestThreadStackBounds(uint64_t threadHandle,
                                               uint64_t& outStackBase,
                                               uint64_t& outStackSize) {
        (void)threadHandle;
        (void)outStackBase;
        (void)outStackSize;
        return false;
    }
    virtual bool TryStartThread(CpuContext& creatorContext, const GuestThreadStartRequest& request, std::string& outError) = 0;
    virtual bool TryJoinThread(CpuContext& callerContext, uint64_t threadHandle, uint64_t& outReturnValue, std::string& outError) = 0;
    /// Queue (worker) or synchronously deliver (current primary thread) a
    /// synthetic guest exception. `handler` is the installed guest handler
    /// address and `signum` is the SharpEmu-compatible exception type.
    virtual bool TryRaiseGuestException(CpuContext& callerContext, uint64_t targetHandle,
                                        uint64_t handler, int signum,
                                        std::string& outError) = 0;
    /// Runs a guest function synchronously on the calling guest thread and
    /// returns when it reaches the internal return stub. Used by HLE handlers
    /// that must call guest code (for example a scePthreadOnce initializer).
    virtual bool TryCallGuestFunction(CpuContext& callerContext, uint64_t functionAddress,
                                      uint64_t argument, std::string& outError) {
        (void)callerContext;
        (void)functionAddress;
        (void)argument;
        outError = "nested guest calls are not supported by this scheduler";
        return false;
    }
    virtual void Pump(CpuContext& callerContext, const std::string& reason) = 0;
    virtual int WakeBlockedThreads(const std::string& wakeKey, int maxCount = 0x7FFFFFFF) = 0;
    virtual std::vector<GuestThreadSnapshot> SnapshotThreads() = 0;
};

/// Concrete scheduler for the recompiler-owned guest threading model.
///
/// Each guest thread has a runtime-owned handle, an independent CpuContext,
/// guest stack and TLS context, and its own recompiler backend instance. Guest
/// memory, HLE exports and GPU services remain the shared concurrency boundary.
/// This is deliberately not a host pthread wrapper: guest-facing pthread
/// semantics are implemented by the kernel exports.
class GuestThreadScheduler final : public IGuestThreadScheduler,
    public std::enable_shared_from_this<GuestThreadScheduler> {
public:
    GuestThreadScheduler(
        std::shared_ptr<Core::Memory::IVirtualMemory> memory,
        std::shared_ptr<ModuleManager> moduleManager,
        Core::Loader::GuestTlsManager* tlsManager,
        Generation generation,
        std::unordered_map<uint64_t, std::string> importStubs,
        std::unordered_map<std::string, uint64_t> runtimeSymbols,
        std::shared_ptr<std::atomic_bool> cancellationToken,
        std::shared_ptr<Core::Diagnostics::IExecutionObserver> observer = {});
    ~GuestThreadScheduler() override;

    GuestThreadScheduler(const GuestThreadScheduler&) = delete;
    GuestThreadScheduler& operator=(const GuestThreadScheduler&) = delete;

    void RegisterGuestThreadContext(uint64_t threadHandle, CpuContext* context) override;
    uint64_t AllocateThreadHandle() override;
    bool TryStartThread(CpuContext& creatorContext, const GuestThreadStartRequest& request, std::string& outError) override;
    bool TryJoinThread(CpuContext& callerContext, uint64_t threadHandle, uint64_t& outReturnValue, std::string& outError) override;
    bool TryRaiseGuestException(CpuContext& callerContext, uint64_t targetHandle,
                                uint64_t handler, int signum,
                                std::string& outError) override;
    bool TryCallGuestFunction(CpuContext& callerContext, uint64_t functionAddress,
                              uint64_t argument, std::string& outError) override;
    void Pump(CpuContext& callerContext, const std::string& reason) override;
    int WakeBlockedThreads(const std::string& wakeKey, int maxCount = 0x7FFFFFFF) override;
    std::vector<GuestThreadSnapshot> SnapshotThreads() override;

    /// Registers the runtime's primary execution thread and returns its
    /// runtime-owned handle. It is not a host thread identifier.
    uint64_t RegisterMainThread(CpuContext* context) override;
    bool TryGetGuestThreadStackBounds(uint64_t threadHandle,
                                      uint64_t& outStackBase,
                                      uint64_t& outStackSize) override;

    /// Marks the primary thread as completed for diagnostics. The host worker
    /// already finished dispatching; this emits the terminal thread event so
    /// progress does not report the main thread as still running.
    void FinishMainThread();

    void SetDispatchContext(std::unordered_map<uint64_t, std::string> importStubs,
                            std::unordered_map<std::string, uint64_t> runtimeSymbols);

    /// Requests cooperative shutdown and waits up to `grace` for every worker.
    /// Workers that do not stop are detached with their state, stack, TLS and
    /// memory ownership retained by the worker itself. Returns the number of
    /// workers that were detached. Never terminates a host thread.
    size_t Shutdown(std::chrono::milliseconds grace);

    /// True while any non-main guest worker has not completed.
    bool HasLiveWorkers();

private:
    struct ThreadState {
        uint64_t handle = 0;
        std::string name;
        std::string state = "created";
        uint64_t rip = 0;
        uint64_t argument = 0;
        uint64_t result = 0;
        std::string error;
        std::uint64_t stackBase = 0;
        std::uint64_t stackSize = 0;
        std::uint64_t syntheticTlsBase = 0;
        std::uint64_t syntheticTlsSize = 0;
        // A separate guest stack is mapped lazily for exception handlers. Its
        // layout is internal and is not a retail signal-stack ABI.
        std::uint64_t exceptionStackBase = 0;
        std::uint64_t exceptionStackSize = 0;
        std::shared_ptr<Core::Loader::GuestTlsContext> tlsContext;
        std::unique_ptr<CpuContext> context;
        std::thread worker;
        std::mutex gate;
        std::condition_variable completedCondition;
        bool completed = false;
        bool joined = false;
        bool detached = false;
        bool isMain = false;
        bool deliveringException = false;
        bool callingGuestFunction = false;
        bool pendingException = false;
        uint64_t pendingExceptionHandler = 0;
        int pendingExceptionSignal = 0;
    };

    bool TryMapThreadStack(ThreadState& state, std::string& outError);
    bool TryMapSyntheticTls(ThreadState& state, std::string& outError);
    bool TryMapExceptionStack(ThreadState& state, std::string& outError);
    bool TryRunGuestExceptionHandler(ThreadState& state, CpuContext& context,
                                     uint64_t handler, int signum,
                                     uint64_t resumeRip, std::string& outError);
    bool TryDeliverPendingException(ThreadState& state, CpuContext& context,
                                    std::string& outError);
    void RunThread(std::shared_ptr<ThreadState> state, uint64_t entryPoint, uint64_t argument);
    std::shared_ptr<ThreadState> FindThread(uint64_t handle);
    void NotifyThread(const ThreadState& state, Core::Diagnostics::GuestThreadEventKind kind);

    std::shared_ptr<Core::Memory::IVirtualMemory> memory_;
    std::shared_ptr<ModuleManager> moduleManager_;
    Core::Loader::GuestTlsManager* tlsManager_ = nullptr;
    Generation generation_ = Generation::Gen5;
    std::unordered_map<uint64_t, std::string> importStubs_;
    std::unordered_map<std::string, uint64_t> runtimeSymbols_;
    std::shared_ptr<std::atomic_bool> cancellationToken_;
    std::shared_ptr<Core::Diagnostics::IExecutionObserver> observer_;
    std::shared_ptr<std::atomic_bool> shutdownToken_ =
        std::make_shared<std::atomic_bool>(false);

    std::mutex threadsMutex_;
    std::map<uint64_t, std::shared_ptr<ThreadState>> threads_;
    std::atomic<uint64_t> nextHandle_{1};
    std::atomic<uint64_t> nextStackSlot_{0};
    std::atomic<uint64_t> nextExceptionStackSlot_{0};
    std::atomic_bool shuttingDown_{false};
};

/// Thread-local tracking and global coordinator for guest thread lifecycle.
/// Ported from SharpEmu.HLE.GuestThreadExecution.
class GuestThreadExecution {
public:
    static void SetScheduler(std::shared_ptr<IGuestThreadScheduler> scheduler);
    static std::shared_ptr<IGuestThreadScheduler> GetScheduler();

    static bool IsGuestThread();
    static uint64_t CurrentGuestThreadHandle();
    static void SetCurrentGuestThreadHandle(uint64_t handle);

    static uint64_t CurrentFiberAddress();
    static void SetCurrentFiberAddress(uint64_t addr);

    static void Pump(CpuContext& callerContext, const std::string& reason);
    static int WakeBlockedThreads(const std::string& wakeKey, int maxCount = 0x7FFFFFFF);

private:
    static inline std::shared_ptr<IGuestThreadScheduler> s_scheduler;
    static inline std::mutex s_schedulerMutex;
    static thread_local uint64_t t_currentGuestThreadHandle;
    static thread_local uint64_t t_currentFiberAddress;
};

} // namespace Layra::HLE
