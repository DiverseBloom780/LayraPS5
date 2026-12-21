// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "../../hle/module_manager.h"
#include "../../hle/cpu_context.h"

namespace Layra::Libs::SystemService {

/// SystemService HLE exports ported from SharpEmu.Libs.SystemService.
class SystemServiceExports {
public:
    static void RegisterExports(HLE::ModuleManager& manager);

private:
    static int SystemServiceGetInitialUser(HLE::CpuContext& ctx);
    static int SystemServiceHideSplashScreen(HLE::CpuContext& ctx);
    static int SystemServiceGetPowerStatus(HLE::CpuContext& ctx);
};

} // namespace Layra::Libs::SystemService
