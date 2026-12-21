// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "instruction_decoder.h"

namespace Layra::Core::Cpu::Recompiler {

class BlockTranslator {
public:
    explicit BlockTranslator(size_t maxInstructions = 32) : maxInstructions_(maxInstructions) {}
    bool Translate(const Memory::IVirtualMemory& memory, uint64_t address,
                   BasicBlock& block, std::string& error) const;
    size_t MaxInstructions() const noexcept { return maxInstructions_; }
    void SetMaxInstructions(size_t value) noexcept { maxInstructions_ = value; }
    void SetTraceWindow(uint64_t start, uint64_t end) noexcept {
        traceStart_ = start; traceEnd_ = end;
    }
private:
    size_t maxInstructions_;
    uint64_t traceStart_ = 0;
    uint64_t traceEnd_ = 0;
    InstructionDecoder decoder_;
};

} // namespace Layra::Core::Cpu::Recompiler
