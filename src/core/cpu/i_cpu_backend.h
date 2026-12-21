// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <unordered_map>
#include "cpu_execution_options.h"
#include "../../hle/cpu_context.h"
#include "../../hle/orbis_result.h"
#include "../../hle/generation.h"

namespace Layra::Core::Cpu {

/// Common execution boundary for CPU engines. Implementations consume the same
/// runtime-created context and must report unsupported guest operations rather
/// than silently transferring them to another backend.
class ICpuBackend {
public:
    virtual ~ICpuBackend() = default;
    virtual std::string BackendName() const = 0;
    virtual std::string LastError() const = 0;
    virtual bool TryExecute(
        HLE::CpuContext& context,
        uint64_t entryPoint,
        HLE::Generation generation,
        const std::unordered_map<uint64_t, std::string>& importStubs,
        const std::unordered_map<std::string, uint64_t>& runtimeSymbols,
        const CpuExecutionOptions& executionOptions,
        HLE::OrbisGen2Result& outResult) = 0;
};

} // namespace Layra::Core::Cpu
