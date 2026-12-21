// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "system_service_exports.h"
#include "../../logging/log.h"

namespace Layra::Libs::SystemService {

using namespace HLE;

#define REG_EXP(nid, name, lib, gen, func) manager.RegisterExport({nid, name, lib, gen, func})

void SystemServiceExports::RegisterExports(ModuleManager& manager) {
    (void)manager;
    LOG_WARNING("SYS_SERVICE", "Exports withheld: NIDs, guest ABI, or backend behavior are not verified.");
}

int SystemServiceExports::SystemServiceGetInitialUser(CpuContext& ctx) {
    uint64_t outUserIdPtr = ctx[CpuRegister::Rdi];
    if (outUserIdPtr != 0) {
        ctx.TryWriteInt32(outUserIdPtr, 0x10000000); // Standard default user ID on PS4/PS5
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

int SystemServiceExports::SystemServiceHideSplashScreen(CpuContext& ctx) {
    LOG_INFO("SYS_SERVICE", "sceSystemServiceHideSplashScreen invoked");
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

int SystemServiceExports::SystemServiceGetPowerStatus(CpuContext& ctx) {
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

} // namespace Layra::Libs::SystemService
