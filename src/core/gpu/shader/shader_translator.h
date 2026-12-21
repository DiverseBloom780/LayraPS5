// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "gcn_ir.h"

#include <cstdint>
#include <string>
#include <vector>

namespace Layra::Core::Gpu {

enum class ShaderStage : uint8_t {
    Vertex,
    Fragment,
    Compute,
};

struct ShaderImageBinding {
    uint32_t binding = 0;
    uint32_t srsrc = 0;
    uint32_t ssamp = 0;
};

/// One raw guest V# consumed by S_LOAD_DWORD*. The descriptor words live in
/// the stage's user-data SGPRs at `baseSgpr..baseSgpr+3`; the executor resolves
/// them at draw time and binds the corresponding guest range.
struct ShaderBufferBinding {
    uint32_t binding = 0;
    uint32_t baseSgpr = 0;
    bool uniform = true;
    // Highest dword the translated shader reads from this descriptor. The
    // executor rejects a V# whose declared size does not cover it.
    uint32_t maximumLoadDword = 0;
    uint32_t maximumStoreDword = 0;
    // Every dword offset written by BUFFER_STORE_DWORD. The executor copies
    // back only these dwords, so a storage dispatch cannot rewrite unrelated
    // bytes in the guest V# range.
    std::vector<uint32_t> storeDwords;
};

struct ShaderVertexInput {
    uint32_t location = 0;
    uint32_t components = 0;
    bool integer = false;
};

struct ShaderTranslationOptions {
    /// Vertex-fetch attributes in VGPR component order. An empty list keeps
    /// the legacy vertex-index-only path untouched.
    std::vector<ShaderVertexInput> vertexInputs;
    /// First combined-image-sampler binding used by this stage. Vertex and
    /// fragment modules use disjoint ranges of one descriptor set.
    uint32_t imageBindingBase = 0;
    /// First uniform/storage buffer binding used by this stage. Vertex and
    /// fragment modules use disjoint ranges: 16..19 and 20..23.
    uint32_t bufferBindingBase = 16;
};

struct SpirvModule {
    std::vector<uint32_t> words;
    std::vector<ShaderImageBinding> images;
    std::vector<ShaderBufferBinding> buffers;
    bool usesPushConstants = false;
};

/// Translates the supported GCN IR subset into a SPIR-V 1.0 vertex or fragment
/// module. Unsupported register reads, type mismatches, exports and control
/// flow are rejected with a diagnostic rather than approximated.
class ShaderTranslator {
public:
    bool Translate(const GcnProgram& program, ShaderStage stage,
                   SpirvModule& module, std::string& error) const;

    bool Translate(const GcnProgram& program, ShaderStage stage,
                   const ShaderTranslationOptions& options,
                   SpirvModule& module, std::string& error) const;
};

} // namespace Layra::Core::Gpu
