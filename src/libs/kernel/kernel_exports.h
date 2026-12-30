// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "../../hle/module_manager.h"
#include "../../hle/cpu_context.h"
#include "../../hle/orbis_result.h"
#include <chrono>
#include <functional>
#include <string>

namespace Layra::Libs::Kernel {

/// Kernel stubs and implementations.
/// Ported from SharpEmu.Libs.Kernel.KernelExports.
class KernelExports {
public:
    /// Resolves a guest-requested dynamic symbol. The runtime installs a
    /// resolver that searches guest modules, HLE data and existing import
    /// stubs. The handler never invents an address when the lookup misses.
    using DynamicSymbolResolver =
        std::function<bool(uint64_t moduleHandle, const std::string& nid, uint64_t& address)>;

    /// Minimum proc_param size accepted by guest libc at offset +0.
    static constexpr uint64_t kProcParamMinimumSize = 0x40;

    /// Per-run kernel process state. The runtime binds the main image's
    /// proc_param address before any module initializer runs; guest thread
    /// callbacks are stored here when libc registers them. Invoking those
    /// callbacks at guest thread teardown is deferred because the scheduler's
    /// host worker teardown has no guest-code re-entry hook yet.
    struct ProcessState {
        uint64_t procParamAddress = 0;
        uint64_t procParamSize = 0;
        bool procParamValid = false;
        uint64_t threadDtors = 0;
        uint64_t threadAtexitCount = 0;
        uint64_t threadAtexitReport = 0;
        // Incremented by _sceKernelRtldThreadAtexitIncrement. It is kept
        // next to the libc thread-atexit callback registrations because both
        // describe the process's thread-teardown atexit state.
        uint64_t rtldThreadAtexitCount = 0;
        // Application heap API pointer registered by libc. Rtld allocation
        // still uses the emulator default heap; routing allocation through
        // this API is deferred.
        uint64_t applicationHeapApi = 0;
    };

    static void RegisterExports(HLE::ModuleManager& manager);
    /// Registers success stubs for exports of the sysmodule libraries that
    /// sceSysmoduleLoadModule accepts. Call before ModuleManager::Freeze().
    static void RegisterSysmoduleExportStubs(HLE::ModuleManager& manager);
    static void SetDynamicSymbolResolver(DynamicSymbolResolver resolver);
    static void SetProcessState(const ProcessState& state);
    static ProcessState GetProcessState();
    static void ResetProcessState();

private:
    static int KernelGetCompiledSdkVersion(HLE::CpuContext& ctx);
    static int KernelGetTscFrequency(HLE::CpuContext& ctx);
    static int SetThreadDtors(HLE::CpuContext& ctx);
    static int SetThreadAtexitCount(HLE::CpuContext& ctx);
    static int SetThreadAtexitReport(HLE::CpuContext& ctx);
    static int RtldThreadAtexitIncrement(HLE::CpuContext& ctx);
    static int GetProcParam(HLE::CpuContext& ctx);
    static int GetSanitizerMallocReplaceExternal(HLE::CpuContext& ctx);
    static int GetSanitizerNewReplaceExternal(HLE::CpuContext& ctx);
    static int KernelIsAddressSanitizerEnabled(HLE::CpuContext& ctx);
    static int RtldSetApplicationHeapAPI(HLE::CpuContext& ctx);
    static int CoredumpRegisterHandler(HLE::CpuContext& ctx);
    static int InstallExceptionHandler(HLE::CpuContext& ctx);
    static int RemoveExceptionHandler(HLE::CpuContext& ctx);
    static int RaiseException(HLE::CpuContext& ctx);
    static int Exit(HLE::CpuContext& ctx);
    static int CatchReturnFromMain(HLE::CpuContext& ctx);
    static int InitEnv(HLE::CpuContext& ctx);
    static int Atexit(HLE::CpuContext& ctx);
    static int KernelGetCurrentCpu(HLE::CpuContext& ctx);
    static int Getpid(HLE::CpuContext& ctx);
    static int SysmoduleLoadModule(HLE::CpuContext& ctx);
    static int SysmoduleLoadModuleInternal(HLE::CpuContext& ctx);
    static int SysmoduleUnloadModule(HLE::CpuContext& ctx);
    static int LoadStartModule(HLE::CpuContext& ctx);

    // Guest threading and synchronization. These are registered under the
    // verified libKernel/libScePosix NIDs listed in RegisterExports.
    static int PthreadCreate(HLE::CpuContext& ctx);
    static int PthreadCreateNameNp(HLE::CpuContext& ctx);
    static int PthreadSetprio(HLE::CpuContext& ctx);
    static int PthreadGetprio(HLE::CpuContext& ctx);
    static int PthreadSetaffinity(HLE::CpuContext& ctx);
    static int Dlsym(HLE::CpuContext& ctx);
    static int StartPthread(HLE::CpuContext& ctx, uint64_t nameAddress);
    static int PthreadExit(HLE::CpuContext& ctx);
    static int PosixPthreadExit(HLE::CpuContext& ctx);
    static int PthreadJoin(HLE::CpuContext& ctx);
    static int PosixPthreadJoin(HLE::CpuContext& ctx);
    static int PthreadSelf(HLE::CpuContext& ctx);
    static int PosixPthreadSelf(HLE::CpuContext& ctx);
    static int PthreadEqual(HLE::CpuContext& ctx);
    static int PosixPthreadEqual(HLE::CpuContext& ctx);
    static int PthreadYield(HLE::CpuContext& ctx);
    static int PthreadRename(HLE::CpuContext& ctx);
    static int PthreadMutexInit(HLE::CpuContext& ctx);
    static int PthreadMutexDestroy(HLE::CpuContext& ctx);
    static int PthreadMutexLock(HLE::CpuContext& ctx);
    static int PthreadMutexTrylock(HLE::CpuContext& ctx);
    static int PthreadMutexUnlock(HLE::CpuContext& ctx);
    static int PthreadRwlockInit(HLE::CpuContext& ctx);
    static int PosixPthreadRwlockInit(HLE::CpuContext& ctx);
    static int PthreadRwlockDestroy(HLE::CpuContext& ctx);
    static int PthreadRwlockRdlock(HLE::CpuContext& ctx);
    static int PthreadRwlockTryrdlock(HLE::CpuContext& ctx);
    static int PthreadRwlockWrlock(HLE::CpuContext& ctx);
    static int PthreadRwlockTrywrlock(HLE::CpuContext& ctx);
    static int PthreadRwlockUnlock(HLE::CpuContext& ctx);
    static int PthreadRwlockattrInit(HLE::CpuContext& ctx);
    static int PthreadRwlockattrDestroy(HLE::CpuContext& ctx);
    static int PthreadRwlockattrSettype(HLE::CpuContext& ctx);
    static int PthreadCondattrInit(HLE::CpuContext& ctx);
    static int PthreadCondattrDestroy(HLE::CpuContext& ctx);
    static int PthreadOnce(HLE::CpuContext& ctx);
    static int PthreadCondInit(HLE::CpuContext& ctx);
    static int PthreadCondDestroy(HLE::CpuContext& ctx);
    static int PthreadCondWait(HLE::CpuContext& ctx);
    static int PthreadCondSignal(HLE::CpuContext& ctx);
    static int PthreadCondBroadcast(HLE::CpuContext& ctx);
    static int PthreadCondTimedwait(HLE::CpuContext& ctx);
    static int PthreadSceCondTimedwait(HLE::CpuContext& ctx);
    static int PthreadCondTimedwaitCore(HLE::CpuContext& ctx,
        std::chrono::steady_clock::time_point deadline, bool posixStyle);
    static int PthreadGetthreadid(HLE::CpuContext& ctx);
    static int PosixPthreadSetprio(HLE::CpuContext& ctx);
    static int PthreadKeyCreate(HLE::CpuContext& ctx);
    static int PosixPthreadKeyCreate(HLE::CpuContext& ctx);
    static int PthreadKeyCreateCore(HLE::CpuContext& ctx, bool posixStyle);
    static int PthreadKeyDelete(HLE::CpuContext& ctx);
    static int PosixPthreadKeyDelete(HLE::CpuContext& ctx);
    static int PthreadKeyDeleteCore(HLE::CpuContext& ctx, bool posixStyle);
    static int PthreadGetspecific(HLE::CpuContext& ctx);
    static int PthreadSetspecific(HLE::CpuContext& ctx);
    static int PosixPthreadSetspecific(HLE::CpuContext& ctx);
    static int PthreadSetspecificCore(HLE::CpuContext& ctx, bool posixStyle);
    static int KernelCreateSema(HLE::CpuContext& ctx);
    static int KernelWaitSema(HLE::CpuContext& ctx);
    static int KernelPollSema(HLE::CpuContext& ctx);
    static int KernelSignalSema(HLE::CpuContext& ctx);
    static int KernelDeleteSema(HLE::CpuContext& ctx);
    static int PosixSemInit(HLE::CpuContext& ctx);
    static int PosixSemWait(HLE::CpuContext& ctx);
    static int PosixSemPost(HLE::CpuContext& ctx);
    static int PosixSemDestroy(HLE::CpuContext& ctx);
    static int KernelCreateEventFlag(HLE::CpuContext& ctx);
    static int KernelCreateEqueue(HLE::CpuContext& ctx);
    static int KernelDeleteEqueue(HLE::CpuContext& ctx);
    static int KernelWaitEqueue(HLE::CpuContext& ctx);
    static int KernelAddUserEvent(HLE::CpuContext& ctx);
    static int KernelAddUserEventEdge(HLE::CpuContext& ctx);
    static int KernelTriggerUserEvent(HLE::CpuContext& ctx);
    static int KernelDeleteUserEvent(HLE::CpuContext& ctx);
    static int KernelGetEventId(HLE::CpuContext& ctx);
    static int KernelGetEventFilter(HLE::CpuContext& ctx);
    static int KernelGetEventData(HLE::CpuContext& ctx);
    static int KernelGetEventUserData(HLE::CpuContext& ctx);
    static int KernelGetEventFflags(HLE::CpuContext& ctx);
    static int KernelGetEventError(HLE::CpuContext& ctx);
    static int KernelAddHRTimerEvent(HLE::CpuContext& ctx);
    static int KernelDeleteHRTimerEvent(HLE::CpuContext& ctx);
    static int KernelGetKqueueFromEqueue(HLE::CpuContext& ctx);
    static int KernelDeleteEventFlag(HLE::CpuContext& ctx);
    static int KernelSetEventFlag(HLE::CpuContext& ctx);
    static int KernelClearEventFlag(HLE::CpuContext& ctx);
    static int KernelWaitEventFlag(HLE::CpuContext& ctx);
    static int KernelPollEventFlag(HLE::CpuContext& ctx);
};

} // namespace Layra::Libs::Kernel
