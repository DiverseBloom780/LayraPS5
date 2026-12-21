// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "../../hle/module_manager.h"

namespace Layra::Libs::Stubs {

class GameServiceStubs {
public:
    static void RegisterExports(HLE::ModuleManager& manager);
};

} // namespace Layra::Libs::Stubs
