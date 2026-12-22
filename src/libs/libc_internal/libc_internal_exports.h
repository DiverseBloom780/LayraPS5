// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "../../hle/module_manager.h"

namespace Layra::Libs::LibcInternal {

class LibcInternalExports {
public:
    static void RegisterExports(HLE::ModuleManager& manager);

private:
    /// Returns a guest-resident 257-entry int16 C-locale table. The three
    /// accessors differ only in which table they select.
    static int GetPctype(HLE::CpuContext& ctx);
    static int GetPtoLower(HLE::CpuContext& ctx);
    static int GetPtoUpper(HLE::CpuContext& ctx);
    /// Writes guest addresses for the libc heap-trace mask/table storage into
    /// the caller's 32-byte info structure (NID NWtTN10cJzE).
    static int HeapGetTraceInfo(HLE::CpuContext& ctx);
};

} // namespace Layra::Libs::LibcInternal
