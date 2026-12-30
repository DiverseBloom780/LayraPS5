// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "system_service_exports.h"
#include "../../logging/log.h"

namespace Layra::Libs::SystemService {

using namespace HLE;

#define REG_EXP(nid, name, lib, gen, func) manager.RegisterExport({nid, name, lib, gen, func})

void SystemServiceExports::RegisterExports(ModuleManager& manager) {
    // KytyPS5 libSystemService.cpp, SharpEmu SystemServiceExports.cs and
    // shadPS4 aerolib.inl agree on this NID and zero return. Other candidates
    // stay withheld because their NIDs or guest ABI are not verified.
    REG_EXP("Vo5V8KAwCmk", "sceSystemServiceHideSplashScreen", "libSceSystemService",
        Generation::Gen4 | Generation::Gen5, SystemServiceHideSplashScreen);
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
