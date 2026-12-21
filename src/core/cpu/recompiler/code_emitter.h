// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "execution_state.h"
#include "recompiler_types.h"

#include <asmjit/core.h>
#include <asmjit/x86.h>

namespace Layra::Core::Cpu::Recompiler {

struct EmittedCode {
    CompiledBlockFunction entry = nullptr;
    size_t size = 0;
    std::string hostDisassembly;
};

class CodeEmitter {
public:
    explicit CodeEmitter(asmjit::JitRuntime& runtime) : runtime_(runtime) {}
    bool Emit(const BasicBlock& block, EmittedCode& output, std::string& error);
private:
    asmjit::JitRuntime& runtime_;
};

} // namespace Layra::Core::Cpu::Recompiler
