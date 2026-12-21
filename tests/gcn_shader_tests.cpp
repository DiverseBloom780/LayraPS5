// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/memory/virtual_memory.h"
#include "gpu/shader/gcn_ir.h"
#include "gpu/shader/shader_translator.h"
#include "gpu_test_encoding.h"

#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace Layra::Core::Gpu;
using namespace Layra::GpuTests;
using Layra::Core::Memory::NativeVirtualMemory;
using Layra::Core::Loader::ProgramHeaderFlags;

namespace {

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

constexpr uint64_t kShader = 0x110000;

void WriteWords(NativeVirtualMemory& memory, uint64_t address,
                const std::vector<uint32_t>& words) {
    Require(memory.TryWrite(address, reinterpret_cast<const uint8_t*>(words.data()),
                            words.size() * sizeof(uint32_t)),
            "could not write shader words");
}

struct SpirvInstruction {
    uint16_t opcode = 0;
    std::vector<uint32_t> operands;
};

std::vector<SpirvInstruction> ParseSpirv(const SpirvModule& module) {
    Require(module.words.size() >= 5, "SPIR-V module is too short");
    Require(module.words[0] == 0x07230203u, "SPIR-V magic");
    std::vector<SpirvInstruction> result;
    size_t cursor = 5;
    while (cursor < module.words.size()) {
        const uint32_t first = module.words[cursor];
        const uint32_t wordCount = first >> 16;
        Require(wordCount != 0 && cursor + wordCount <= module.words.size(),
                "malformed SPIR-V instruction word count");
        SpirvInstruction instruction;
        instruction.opcode = static_cast<uint16_t>(first & 0xFFFFu);
        instruction.operands.assign(module.words.begin() + cursor + 1,
                                    module.words.begin() + cursor + wordCount);
        result.push_back(std::move(instruction));
        cursor += wordCount;
    }
    return result;
}

void TestDecodeVertexShader() {
    NativeVirtualMemory memory;
    memory.Map(kShader, 0x10000, 0, nullptr, 0,
               ProgramHeaderFlags::Read | ProgramHeaderFlags::Write);
    const auto words = BuildVertexShader();
    WriteWords(memory, kShader, words);

    GcnDecoder decoder;
    GcnProgram program;
    std::string error;
    Require(decoder.Decode(memory, kShader, program, error), "decode failed: " + error);
    Require(program.instructions.size() == 13, "unexpected VS instruction count");
    Require(program.instructions.front().opcode == GcnOpcode::MovB32,
            "first VS instruction");
    Require(program.instructions[3].opcode == GcnOpcode::CmpEqU32 &&
                program.instructions[3].destination == 106,
            "VCC comparison");
    Require(program.instructions[4].opcode == GcnOpcode::CndmaskB32 &&
                program.instructions[4].operandCount == 3,
            "V_CNDMASK decode");
    Require(program.instructions.back().opcode == GcnOpcode::EndProgram,
            "S_ENDPGM decode");

    ShaderTranslator translator;
    SpirvModule module;
    Require(translator.Translate(program, ShaderStage::Vertex, module, error),
            "vertex translation failed: " + error);
    const auto instructions = ParseSpirv(module);
    bool foundEntry = false;
    for (const auto& instruction : instructions) {
        if (instruction.opcode == 15) { // OpEntryPoint
            Require(instruction.operands.size() >= 2, "entry point operands");
            Require(instruction.operands[0] == 0, "VS execution model");
            foundEntry = true;
        }
    }
    Require(foundEntry, "VS module has no OpEntryPoint");
    Require(module.words[3] > 1, "SPIR-V bound");
}

void TestDecodePixelShaderWithLiteral() {
    NativeVirtualMemory memory;
    memory.Map(kShader, 0x10000, 0, nullptr, 0,
               ProgramHeaderFlags::Read | ProgramHeaderFlags::Write);
    const auto words = BuildPixelShader();
    WriteWords(memory, kShader, words);

    GcnDecoder decoder;
    GcnProgram program;
    std::string error;
    Require(decoder.Decode(memory, kShader, program, error), "decode failed: " + error);
    Require(program.instructions[0].sizeDwords == 2, "literal instruction size");
    Require(program.instructions[0].operands[0].kind == GcnOperandKind::Literal &&
                program.instructions[0].operands[0].value == 0x3E800000u,
            "literal operand bits");
    Require(program.instructions[5].opcode == GcnOpcode::AddF32,
            "V_ADD_F32 decode");

    ShaderTranslator translator;
    SpirvModule module;
    Require(translator.Translate(program, ShaderStage::Fragment, module, error),
            "pixel translation failed: " + error);
    const auto instructions = ParseSpirv(module);
    bool foundEntry = false;
    bool foundOrigin = false;
    for (const auto& instruction : instructions) {
        if (instruction.opcode == 15) {
            Require(instruction.operands[0] == 4, "FS execution model");
            foundEntry = true;
        }
        if (instruction.opcode == 16 && instruction.operands.size() >= 2 &&
            instruction.operands[1] == 7) {
            foundOrigin = true;
        }
    }
    Require(foundEntry, "FS module has no OpEntryPoint");
    Require(foundOrigin, "FS module has no OriginUpperLeft execution mode");
}

void TestWideVop3Form() {
    NativeVirtualMemory memory;
    memory.Map(kShader, 0x10000, 0, nullptr, 0,
               ProgramHeaderFlags::Read | ProgramHeaderFlags::Write);
    std::vector<uint32_t> words;
    AppendVop3(words, kOpVMovB32, 4, 5);
    AppendVop3B(words, kOpVCmpEqU32, kVcc, Vgpr(4), kInline0);
    AppendVop3(words, kOpVCndmaskB32, 1, kInline0, kInlineOne, kVcc);
    AppendExp(words, 32, 1, 1, 1, 1);
    AppendEndProgram(words);
    // Independent GFX10 word checks: MOV uses major 0x34 with the opcode at
    // bits 16-25; the scalar-destination compare uses major 0x35.
    Require(words[0] == 0xD1810004u, "GFX10 VOP3 MOV word encoding");
    Require(words[2] == 0xD4C2006Au, "GFX10 VOP3 compare word encoding");
    WriteWords(memory, kShader, words);

    GcnDecoder decoder;
    GcnProgram program;
    std::string error;
    Require(decoder.Decode(memory, kShader, program, error), "VOP3 decode: " + error);
    Require(program.instructions.size() == 5, "VOP3 instruction count");
    ShaderTranslator translator;
    SpirvModule module;
    Require(translator.Translate(program, ShaderStage::Vertex, module, error),
            "VOP3 translation: " + error);
}

void TestComputeShaderTranslation() {
    NativeVirtualMemory memory;
    memory.Map(kShader, 0x10000, 0, nullptr, 0,
               ProgramHeaderFlags::Read | ProgramHeaderFlags::Write);
    WriteWords(memory, kShader, BuildComputeShader());

    GcnDecoder decoder;
    GcnProgram program;
    std::string error;
    Require(decoder.Decode(memory, kShader, program, error),
            "compute decode failed: " + error);
    Require(program.instructions.size() == 9, "unexpected compute instruction count");
    const GcnInstruction& firstStore = program.instructions[1];
    Require(firstStore.opcode == GcnOpcode::BufferStoreDword,
            "BUFFER_STORE_DWORD opcode");
    Require(firstStore.bufferVdata == 1 && firstStore.bufferSrsrc == 0 &&
                firstStore.bufferSoffset == 0 && firstStore.bufferOffset == 0,
            "BUFFER_STORE_DWORD fields");
    Require(program.instructions[3].bufferOffset == 4 &&
                program.instructions[5].bufferOffset == 8 &&
                program.instructions[7].bufferOffset == 12,
            "BUFFER_STORE_DWORD offsets");

    ShaderTranslator translator;
    SpirvModule module;
    ShaderTranslationOptions options;
    options.bufferBindingBase = 0;
    Require(translator.Translate(program, ShaderStage::Compute, options, module,
                                 error),
            "compute translation failed: " + error);
    Require(module.buffers.size() == 1 && !module.buffers.front().uniform,
            "compute module is missing its storage-buffer binding");
    Require(module.buffers.front().binding == 0,
            "compute storage buffer binding is not zero");
    Require(module.buffers.front().maximumStoreDword == 3,
            "compute module did not record the last store dword");
    const auto instructions = ParseSpirv(module);
    bool foundEntry = false;
    bool foundLocalSize = false;
    bool foundStore = false;
    for (const auto& instruction : instructions) {
        if (instruction.opcode == 15) {
            Require(instruction.operands[0] == 5, "compute execution model");
            foundEntry = true;
        }
        if (instruction.opcode == 16 && instruction.operands.size() >= 5 &&
            instruction.operands[1] == 17) {
            Require(instruction.operands[2] == 1 && instruction.operands[3] == 1 &&
                        instruction.operands[4] == 1,
                    "compute local size");
            foundLocalSize = true;
        }
        if (instruction.opcode == 62) foundStore = true; // OpStore
    }
    Require(foundEntry && foundLocalSize && foundStore,
            "compute module is missing its entry/local-size/store");
}

void TestComputeRejections() {
    NativeVirtualMemory memory;
    memory.Map(kShader, 0x10000, 0, nullptr, 0,
               ProgramHeaderFlags::Read | ProgramHeaderFlags::Write);
    GcnDecoder decoder;
    GcnProgram program;
    std::string error;

    WriteWords(memory, kShader, {0xE0701000u, 0x00000100u});
    Require(!decoder.Decode(memory, kShader, program, error),
            "offen MUBUF store was accepted");
    Require(error.find("address/cache modifier") != std::string::npos,
            "MUBUF modifier diagnostic: " + error);

    WriteWords(memory, kShader, {0xE0740000u, 0x00000100u});
    Require(!decoder.Decode(memory, kShader, program, error),
            "unsupported MUBUF opcode was accepted");
    Require(error.find("MUBUF opcode") != std::string::npos,
            "MUBUF opcode diagnostic: " + error);

    WriteWords(memory, kShader, {0xE0700002u, 0x00000100u, 0xBF810000u});
    Require(decoder.Decode(memory, kShader, program, error),
            "unaligned MUBUF store decode: " + error);
    ShaderTranslator translator;
    SpirvModule module;
    ShaderTranslationOptions options;
    options.bufferBindingBase = 0;
    Require(!translator.Translate(program, ShaderStage::Compute, options, module,
                                  error),
            "unaligned MUBUF store was accepted");
    Require(error.find("not dword aligned") != std::string::npos,
            "unaligned store diagnostic: " + error);

    WriteWords(memory, kShader, {0xE0700000u, 0x04000100u, 0xBF810000u});
    Require(decoder.Decode(memory, kShader, program, error),
            "SGPR-offset MUBUF store decode: " + error);
    Require(!translator.Translate(program, ShaderStage::Compute, options, module,
                                  error),
            "SGPR-offset MUBUF store was accepted");
    Require(error.find("zero SGPR offset") != std::string::npos,
            "SGPR-offset store diagnostic: " + error);

    std::vector<uint32_t> vertexWithStore = BuildVertexShader();
    vertexWithStore.insert(vertexWithStore.end() - 1,
                           {0xE0700000u, 0x00000100u});
    WriteWords(memory, kShader, vertexWithStore);
    Require(decoder.Decode(memory, kShader, program, error),
            "graphics store decode: " + error);
    Require(!translator.Translate(program, ShaderStage::Vertex, module, error),
            "graphics shader accepted BUFFER_STORE_DWORD");
    Require(error.find("only modeled in a compute shader") != std::string::npos,
            "graphics store diagnostic: " + error);
}

void TestRejections() {
    NativeVirtualMemory memory;
    memory.Map(kShader, 0x10000, 0, nullptr, 0,
               ProgramHeaderFlags::Read | ProgramHeaderFlags::Write);
    std::vector<uint32_t> bad{0xDEADBEEFu};
    WriteWords(memory, kShader, bad);
    GcnDecoder decoder;
    GcnProgram program;
    std::string error;
    Require(!decoder.Decode(memory, kShader, program, error), "invalid word accepted");
    Require(error.find("Unsupported GCN") != std::string::npos, "unsupported diagnostic");

    std::vector<uint32_t> wrongTarget;
    AppendVop3(wrongTarget, kOpVMovB32, 0, kInline0);
    AppendExp(wrongTarget, 0, 0, 0, 0, 0);
    AppendEndProgram(wrongTarget);
    WriteWords(memory, kShader, wrongTarget);
    Require(decoder.Decode(memory, kShader, program, error), "wrong-target decode");
    ShaderTranslator translator;
    SpirvModule module;
    Require(!translator.Translate(program, ShaderStage::Vertex, module, error),
            "vertex shader accepted MRT0 export");
    Require(error.find("export target") != std::string::npos, "export target diagnostic");

    std::vector<uint32_t> scalarRead;
    // User data SGPRs 0-31 are now modeled as push constants; special SGPRs
    // such as s32 must still be rejected rather than silently defaulted.
    AppendVop3(scalarRead, kOpVMovB32, 0, 32); // s32
    AppendExp(scalarRead, 32, 0, 0, 0, 0);
    AppendEndProgram(scalarRead);
    WriteWords(memory, kShader, scalarRead);
    Require(decoder.Decode(memory, kShader, program, error), "scalar-read decode");
    Require(!translator.Translate(program, ShaderStage::Vertex, module, error),
            "unsupported SGPR read accepted");
    Require(error.find("s32") != std::string::npos, "SGPR diagnostic");

    std::vector<uint32_t> noCompare;
    AppendVop3(noCompare, kOpVMovB32, 0, kInline0);
    AppendVop3(noCompare, kOpVCndmaskB32, 1, kInline0, kInlineOne, kVcc);
    AppendExp(noCompare, 32, 1, 1, 1, 1);
    AppendEndProgram(noCompare);
    WriteWords(memory, kShader, noCompare);
    Require(decoder.Decode(memory, kShader, program, error), "no-compare decode");
    Require(!translator.Translate(program, ShaderStage::Vertex, module, error),
            "V_CNDMASK without a comparison was accepted");
    Require(error.find("comparison") != std::string::npos, "comparison diagnostic");

    std::vector<uint32_t> modified;
    AppendVop3(modified, kOpVMovB32, 0, kInline0);
    modified[1] |= (1u << 27); // output modifier
    AppendExp(modified, 32, 0, 0, 0, 0);
    AppendEndProgram(modified);
    WriteWords(memory, kShader, modified);
    Require(!decoder.Decode(memory, kShader, program, error),
            "VOP3 output modifier was accepted");
    Require(error.find("modifiers") != std::string::npos,
            "VOP3 modifier diagnostic: " + error);

    std::vector<uint32_t> absolute;
    AppendVop3(absolute, kOpVMovB32, 0, kInlineNegHalf);
    absolute[0] |= (1u << 8); // VOP3A abs, word0[10:8]
    AppendExp(absolute, 32, 0, 0, 0, 0);
    AppendEndProgram(absolute);
    WriteWords(memory, kShader, absolute);
    Require(!decoder.Decode(memory, kShader, program, error),
            "VOP3 absolute-value modifier was accepted");
    Require(error.find("modifiers") != std::string::npos,
            "VOP3 abs diagnostic: " + error);

    std::vector<uint32_t> clamped;
    AppendVop3(clamped, kOpVAddF32, 0, kInline0, kInlineOne);
    clamped[0] |= (1u << 15); // GFX10 VOP3A clamp, word0[15]
    AppendExp(clamped, 32, 0, 0, 0, 0);
    AppendEndProgram(clamped);
    WriteWords(memory, kShader, clamped);
    Require(!decoder.Decode(memory, kShader, program, error),
            "VOP3 clamp was accepted");
    Require(error.find("modifiers") != std::string::npos,
            "VOP3 clamp diagnostic: " + error);

    std::vector<uint32_t> opSelect;
    AppendVop3(opSelect, kOpVAddF32, 0, kInline0, kInlineOne);
    opSelect[0] |= (1u << 11); // GFX10 VOP3A OP_SEL[0], word0[11]
    AppendExp(opSelect, 32, 0, 0, 0, 0);
    AppendEndProgram(opSelect);
    WriteWords(memory, kShader, opSelect);
    Require(!decoder.Decode(memory, kShader, program, error),
            "VOP3 op_sel was accepted");
    Require(error.find("modifiers") != std::string::npos,
            "VOP3 op_sel diagnostic: " + error);

    // Canonical VOP2 src1 is a VGPR number, even when the value is 255. It
    // must not be treated as a literal that consumes the following dword.
    std::vector<uint32_t> canonical;
    AppendVop2(canonical, 0x03, 0, kInline0, 255);
    AppendEndProgram(canonical);
    WriteWords(memory, kShader, canonical);
    Require(decoder.Decode(memory, kShader, program, error),
            "canonical VOP2 with VGPR255 src1 failed: " + error);
    Require(program.instructions.size() == 2, "VOP2 consumed an unexpected literal dword");
    Require(program.instructions[0].operands[1].kind == GcnOperandKind::Vgpr &&
                program.instructions[0].operands[1].value == 255,
            "VOP2 src1 was not decoded as VGPR255");

    std::vector<uint32_t> vopc;
    AppendVopc(vopc, 0xC2, Vgpr(4), Vgpr(5));
    AppendEndProgram(vopc);
    WriteWords(memory, kShader, vopc);
    Require(decoder.Decode(memory, kShader, program, error),
            "canonical VOPC failed: " + error);
    Require(program.instructions[0].opcode == GcnOpcode::CmpEqU32 &&
                program.instructions[0].operands[1].kind == GcnOperandKind::Vgpr &&
                program.instructions[0].operands[1].value == 5,
            "canonical VOPC src1 was not decoded as VGPR5");
}

} // namespace

int main() {
    try {
        TestDecodeVertexShader();
        TestDecodePixelShaderWithLiteral();
        TestWideVop3Form();
        TestComputeShaderTranslation();
        TestComputeRejections();
        TestRejections();
        std::cout << "PASS: GFX10 shader decode and direct SPIR-V translation\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: GCN shader tests: " << error.what() << '\n';
        return 1;
    }
}
