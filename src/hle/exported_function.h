// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <functional>
#include "../hle/generation.h"

namespace Layra::HLE {

class CpuContext;

/// Function signature for HLE export handlers.
/// Each handler receives the CPU context and returns an OrbisGen2Result.
using HleHandlerFunc = std::function<int(CpuContext&)>;

/// Describes a single exported HLE function registered by a system library.
/// Ported from SharpEmu.HLE.ExportedFunction.
struct ExportedFunction {
    std::string nid;           ///< NID string (e.g. "WB66evu8bsU")
    std::string name;          ///< Human-readable name (e.g. "sceKernelGetCompiledSdkVersion")
    std::string libraryName;   ///< Library this belongs to (e.g. "libKernel")
    Generation  generation = Generation::None;
    HleHandlerFunc handler;
};

} // namespace Layra::HLE
