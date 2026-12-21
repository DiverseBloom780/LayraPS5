// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "../../hle/module_manager.h"
#include "../../hle/cpu_context.h"

namespace Layra::Libs::LibcStdio {

/// Libc Standard I/O HLE exports ported from SharpEmu.Libs.LibcStdio.
class LibcStdioExports {
public:
    static void RegisterExports(HLE::ModuleManager& manager);

private:
    static int Fopen(HLE::CpuContext& ctx);
    static int Fclose(HLE::CpuContext& ctx);
    static int Fread(HLE::CpuContext& ctx);
    static int Fwrite(HLE::CpuContext& ctx);
    static int Fseek(HLE::CpuContext& ctx);
    static int Ftell(HLE::CpuContext& ctx);
    static int Fflush(HLE::CpuContext& ctx);
    static int Fgetc(HLE::CpuContext& ctx);
    static int Fputc(HLE::CpuContext& ctx);
    static int Puts(HLE::CpuContext& ctx);
    static int Printf(HLE::CpuContext& ctx);
    static int Snprintf(HLE::CpuContext& ctx);
    static int Getpctype(HLE::CpuContext& ctx);
    static int Getptolower(HLE::CpuContext& ctx);
    static int Getptoupper(HLE::CpuContext& ctx);
};

} // namespace Layra::Libs::LibcStdio
