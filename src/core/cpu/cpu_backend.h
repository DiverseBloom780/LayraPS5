// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <string>
#include "i_cpu_backend.h"
#include "../../hle/module_manager.h"

namespace Layra::Core::Cpu {

/// Guest CPU engines selectable by the runtime. The dynamic recompiler is the
/// production backend; native execution exists only as an explicitly selected
/// diagnostic engine and is never used as an implicit fallback.
enum class CpuBackendKind {
    Recompiler,
    DirectExecution,
};

const char* CpuBackendKindName(CpuBackendKind kind) noexcept;

/// Creates the requested backend. Returns nullptr when the engine is not
/// compiled for this host so callers can report a hard failure instead of
/// silently running guest code somewhere else.
std::shared_ptr<ICpuBackend> CreateCpuBackend(
    CpuBackendKind kind,
    std::shared_ptr<HLE::ModuleManager> moduleManager);

} // namespace Layra::Core::Cpu
