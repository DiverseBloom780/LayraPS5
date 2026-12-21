// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "../../hle/module_manager.h"
#include "../../hle/cpu_context.h"
#include "../../hle/orbis_result.h"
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

    static void RegisterExports(HLE::ModuleManager& manager);
    static void SetDynamicSymbolResolver(DynamicSymbolResolver resolver);

private:
    static int KernelGetCompiledSdkVersion(HLE::CpuContext& ctx);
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

    // Guest threading and synchronization. These are registered under the
    // verified libKernel/libScePosix NIDs listed in RegisterExports.
    static int PthreadCreate(HLE::CpuContext& ctx);
    static int PthreadCreateNameNp(HLE::CpuContext& ctx);
    static int PthreadSetprio(HLE::CpuContext& ctx);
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
    static int PthreadMutexInit(HLE::CpuContext& ctx);
    static int PthreadMutexDestroy(HLE::CpuContext& ctx);
    static int PthreadMutexLock(HLE::CpuContext& ctx);
    static int PthreadMutexTrylock(HLE::CpuContext& ctx);
    static int PthreadMutexUnlock(HLE::CpuContext& ctx);
    static int PthreadCondInit(HLE::CpuContext& ctx);
    static int PthreadCondDestroy(HLE::CpuContext& ctx);
    static int PthreadCondWait(HLE::CpuContext& ctx);
    static int PthreadCondSignal(HLE::CpuContext& ctx);
    static int PthreadCondBroadcast(HLE::CpuContext& ctx);
    static int KernelCreateSema(HLE::CpuContext& ctx);
    static int KernelWaitSema(HLE::CpuContext& ctx);
    static int KernelPollSema(HLE::CpuContext& ctx);
    static int KernelSignalSema(HLE::CpuContext& ctx);
    static int KernelDeleteSema(HLE::CpuContext& ctx);
    static int KernelCreateEventFlag(HLE::CpuContext& ctx);
    static int KernelDeleteEventFlag(HLE::CpuContext& ctx);
    static int KernelSetEventFlag(HLE::CpuContext& ctx);
    static int KernelClearEventFlag(HLE::CpuContext& ctx);
    static int KernelWaitEventFlag(HLE::CpuContext& ctx);
    static int KernelPollEventFlag(HLE::CpuContext& ctx);
};

} // namespace Layra::Libs::Kernel
