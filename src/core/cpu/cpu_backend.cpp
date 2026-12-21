// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "cpu_backend.h"

#if defined(_WIN32)
#include "direct_execution_backend.h"
#include "recompiler/recompiler_backend.h"
#endif

namespace Layra::Core::Cpu {

const char* CpuBackendKindName(CpuBackendKind kind) noexcept {
    switch (kind) {
    case CpuBackendKind::Recompiler: return "AsmJitRecompiler_x64";
    case CpuBackendKind::DirectExecution: return "DirectExecution_Win64";
    }
    return "Unknown";
}

std::shared_ptr<ICpuBackend> CreateCpuBackend(
    CpuBackendKind kind,
    std::shared_ptr<HLE::ModuleManager> moduleManager)
{
#if defined(_WIN32)
    switch (kind) {
    case CpuBackendKind::Recompiler: {
        auto backend = std::make_shared<Recompiler::RecompilerBackend>();
        backend->SetModuleManager(std::move(moduleManager));
        return backend;
    }
    case CpuBackendKind::DirectExecution:
        return std::make_shared<DirectExecutionBackend>(std::move(moduleManager));
    }
#else
    (void)kind;
    (void)moduleManager;
#endif
    return nullptr;
}

} // namespace Layra::Core::Cpu
