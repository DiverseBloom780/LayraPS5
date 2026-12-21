// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "../../hle/module_manager.h"
#include "../../hle/cpu_context.h"

namespace Layra::Libs::UserService {

/// UserService HLE exports ported from SharpEmu.Libs.UserService.
class UserServiceExports {
public:
    static void RegisterExports(HLE::ModuleManager& manager);

private:
    static int UserServiceInitialize(HLE::CpuContext& ctx);
    static int UserServiceTerminate(HLE::CpuContext& ctx);
    static int UserServiceGetInitialUser(HLE::CpuContext& ctx);
    static int UserServiceGetUserName(HLE::CpuContext& ctx);
    static int UserServiceGetLoginUserIdList(HLE::CpuContext& ctx);
};

} // namespace Layra::Libs::UserService
