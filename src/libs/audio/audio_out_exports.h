// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "../../hle/module_manager.h"
#include "../../hle/cpu_context.h"
#include "../../core/audio/audio_out_service.h"

#include <memory>

namespace Layra::Libs::Audio {

/// AudioOut HLE exports backed by the runtime-owned AudioOutService.
class AudioOutExports {
public:
    static void RegisterExports(HLE::ModuleManager& manager,
                                std::shared_ptr<Core::Audio::AudioOutService> service);

private:
    static int AudioOutInit(HLE::CpuContext& ctx);
    static int AudioOutOpen(HLE::CpuContext& ctx,
                            Core::Audio::AudioOutService& service);
    static int AudioOutClose(HLE::CpuContext& ctx,
                             Core::Audio::AudioOutService& service);
    static int AudioOutOutput(HLE::CpuContext& ctx,
                              Core::Audio::AudioOutService& service);
    static int AudioOutGetPortState(HLE::CpuContext& ctx,
                                    Core::Audio::AudioOutService& service);
};

} // namespace Layra::Libs::Audio
