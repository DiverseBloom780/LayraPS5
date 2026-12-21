// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "../../hle/module_manager.h"
#include "../../hle/cpu_context.h"
#include "../../core/gpu/gpu_service.h"

#include <memory>

namespace Layra::Libs::Gpu {

/// HLE boundary for the runtime graphics service.
///
/// No retail libSceGnmDriver NID is registered by this class. The local
/// reference snapshot only documents Gen4 submission NIDs, and those are not
/// PS5 ABI evidence. `RegisterTestExports` installs a deliberately synthetic
/// Gen5 export used only by the loader/recompiler/HLE end-to-end fixture.
class GpuExports {
public:
    static void RegisterTestExports(
        HLE::ModuleManager& manager,
        std::shared_ptr<Core::Gpu::GraphicsService> service);

    /// Synthetic NID, chosen to be visibly non-retail. It is intentionally not
    /// shaped like or presented as a Sony identifier.
    static constexpr const char* kTestNid = "LayraTestGnm";
    static constexpr const char* kTestName = "layraTestGnmSubmitCommandBuffers";
    static constexpr const char* kTestLibrary = "libLayraTest";

private:
    static int GnmSubmitCommandBuffers(
        HLE::CpuContext& ctx,
        const std::shared_ptr<Core::Gpu::GraphicsService>& service);
};

} // namespace Layra::Libs::Gpu
