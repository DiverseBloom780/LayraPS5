// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "user_service_exports.h"
#include "../../logging/log.h"
#include <cstring>

namespace Layra::Libs::UserService {

using namespace HLE;

#define REG_EXP(nid, name, lib, gen, func) manager.RegisterExport({nid, name, lib, gen, func})

void UserServiceExports::RegisterExports(ModuleManager& manager) {
    (void)manager;
    LOG_WARNING("USER_SERVICE", "Exports withheld: NIDs, guest ABI, or backend behavior are not verified.");
}

int UserServiceExports::UserServiceInitialize(CpuContext& ctx) {
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

int UserServiceExports::UserServiceTerminate(CpuContext& ctx) {
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

int UserServiceExports::UserServiceGetInitialUser(CpuContext& ctx) {
    uint64_t outUserIdPtr = ctx[CpuRegister::Rdi];
    if (outUserIdPtr != 0) {
        ctx.TryWriteInt32(outUserIdPtr, 0x10000000);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

int UserServiceExports::UserServiceGetUserName(CpuContext& ctx) {
    int32_t userId = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    (void)userId;
    uint64_t nameBufPtr = ctx[CpuRegister::Rsi];
    uint64_t maxLen = ctx[CpuRegister::Rdx];

    if (nameBufPtr != 0 && maxLen > 0) {
        const char userName[] = "Player1";
        ctx.Memory().TryWrite(nameBufPtr, reinterpret_cast<const uint8_t*>(userName), 
                              std::min(static_cast<size_t>(maxLen), sizeof(userName)));
    }

    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

int UserServiceExports::UserServiceGetLoginUserIdList(CpuContext& ctx) {
    uint64_t listPtr = ctx[CpuRegister::Rdi];
    if (listPtr != 0) {
        // First 4 bytes: user ID, next: terminator 0xFFFFFFFF
        int32_t userIds[2] = { 0x10000000, -1 };
        ctx.Memory().TryWrite(listPtr, reinterpret_cast<const uint8_t*>(userIds), sizeof(userIds));
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

} // namespace Layra::Libs::UserService
