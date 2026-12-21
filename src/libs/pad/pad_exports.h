// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "../../hle/module_manager.h"
#include "../../hle/cpu_context.h"
#include "../../core/pad/pad_service.h"

#include <memory>

namespace Layra::Libs::Pad {

/// Pad HLE exports backed by the runtime-owned PadService.
class PadExports {
public:
    static void RegisterExports(HLE::ModuleManager& manager,
                                std::shared_ptr<Core::Pad::PadService> service);

private:
    static int PadInit(HLE::CpuContext& ctx);
    static int PadOpen(HLE::CpuContext& ctx, Core::Pad::PadService& service);
    static int PadClose(HLE::CpuContext& ctx, Core::Pad::PadService& service);
    static int PadRead(HLE::CpuContext& ctx, Core::Pad::PadService& service);
    static int PadReadState(HLE::CpuContext& ctx,
                            Core::Pad::PadService& service);
    static int PadSetVibration(HLE::CpuContext& ctx,
                               Core::Pad::PadService& service);
    static int PadSetLightBar(HLE::CpuContext& ctx,
                              Core::Pad::PadService& service);
    static int PadResetLightBar(HLE::CpuContext& ctx,
                                Core::Pad::PadService& service);
};

} // namespace Layra::Libs::Pad
