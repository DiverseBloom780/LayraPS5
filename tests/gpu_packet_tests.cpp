// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu/agc/agc_command_processor.h"
#include "gpu/agc/agc_packet.h"
#include "gpu_test_encoding.h"
#include "core/memory/virtual_memory.h"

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

constexpr uint64_t kBuffer = 0x100000;
constexpr uint64_t kInner = 0x108000;

void WriteWords(NativeVirtualMemory& memory, uint64_t address,
                const std::vector<uint32_t>& words) {
    Require(memory.TryWrite(address, reinterpret_cast<const uint8_t*>(words.data()),
                            words.size() * sizeof(uint32_t)),
            "test fixture could not write guest command words");
}

void TestHeaderMath() {
    const AgcPacketHeader header = AgcPacketHeader::Parse(AgcHeader(5, 0x76, 3));
    Require(header.type == 3, "packet type");
    Require(header.opcode == 0x76, "packet opcode");
    Require(header.custom == 3, "packet custom code");
    Require(header.dwords == 5, "packet length");
    const AgcPacketHeader nop = AgcPacketHeader::Parse(0xFFFF1000u);
    Require(nop.headerOnlyNop && nop.dwords == 1 && nop.opcode == kOpNop,
            "header-only NOP was not recognized");
}

void TestPacketWalk() {
    NativeVirtualMemory memory;
    memory.Map(kBuffer, 0x20000, 0, nullptr, 0,
               ProgramHeaderFlags::Read | ProgramHeaderFlags::Write);
    std::vector<uint32_t> words;
    AppendNop(words);
    AppendRegister(words, kOpSetShaderRegister, 0x48, 0x110000);
    AppendDraw(words, 3);
    AppendEndOfPipe(words);
    WriteWords(memory, kBuffer, words);

    AgcPacketDecoder decoder(memory);
    uint64_t cursor = kBuffer;
    const uint64_t end = kBuffer + words.size() * 4;
    AgcPacket packet;
    std::string error;
    Require(decoder.Decode(cursor, end, packet, error), "first packet: " + error);
    Require(packet.header.dwords == 1 && packet.header.opcode == kOpNop,
            "first packet was not the one-dword NOP");
    cursor += packet.header.dwords * 4;
    Require(decoder.Decode(cursor, end, packet, error), "register packet: " + error);
    Require(packet.payloadDwords == 2, "register packet payload length");
    std::vector<uint32_t> payload;
    Require(decoder.ReadPayload(packet, payload, error), "register payload: " + error);
    Require(payload[0] == 0x48 && payload[1] == 0x110000,
            "register packet payload values");
    cursor += packet.header.dwords * 4;
    Require(decoder.Decode(cursor, end, packet, error), "draw packet: " + error);
    Require(packet.header.dwords == 3, "draw packet length");
}

void TestDecodeRejections() {
    NativeVirtualMemory memory;
    memory.Map(kBuffer, 0x10000, 0, nullptr, 0,
               ProgramHeaderFlags::Read | ProgramHeaderFlags::Write);
    std::vector<uint32_t> badType{0x80000000u};
    WriteWords(memory, kBuffer, badType);
    AgcPacketDecoder decoder(memory);
    AgcPacket packet;
    std::string error;
    Require(!decoder.Decode(kBuffer, kBuffer + 4, packet, error), "type-1 header accepted");
    Require(error.find("type") != std::string::npos, "type error diagnostic");

    std::vector<uint32_t> truncated{AgcHeader(6, kOpSetShaderRegister), 0x48};
    WriteWords(memory, kBuffer, truncated);
    Require(!decoder.Decode(kBuffer, kBuffer + truncated.size() * 4, packet, error),
            "truncated packet accepted");
    Require(error.find("declares") != std::string::npos, "truncation diagnostic");

    std::vector<uint32_t> unknown{AgcHeader(2, 0x99), 0};
    WriteWords(memory, kBuffer, unknown);
    AgcCommandProcessor processor(memory);
    AgcCommandList list;
    Require(!processor.Process(kBuffer, unknown.size() * 4, list, error),
            "unknown packet accepted");
    Require(error.find("Unsupported AGC packet") != std::string::npos,
            "unknown packet diagnostic: " + error);

    std::vector<uint32_t> predicated{AgcHeader(3, kOpDrawIndexAuto) | 1u, 3, 0};
    WriteWords(memory, kBuffer, predicated);
    Require(!processor.Process(kBuffer, predicated.size() * 4, list, error),
            "predicated packet was accepted");
    Require(error.find("predicated") != std::string::npos,
            "predicated packet diagnostic: " + error);

    std::vector<uint32_t> custom{AgcHeader(3, kOpDrawIndexAuto, 1), 3, 0};
    WriteWords(memory, kBuffer, custom);
    Require(!processor.Process(kBuffer, custom.size() * 4, list, error),
            "custom-code packet was accepted");
    Require(error.find("custom code") != std::string::npos,
            "custom-code packet diagnostic: " + error);
}

void TestCommandListAndIndirect() {
    NativeVirtualMemory memory;
    memory.Map(kBuffer, 0x20000, 0, nullptr, 0,
               ProgramHeaderFlags::Read | ProgramHeaderFlags::Write);

    std::vector<uint32_t> inner;
    AppendRegister(inner, kOpSetContextRegister, 0x318, 0x120000);
    AppendRegister(inner, kOpSetContextRegister, 0x31C, 0x28);
    AppendRegister(inner, kOpSetContextRegister, 0x3B0, (64u << 14) | 64u);
    AppendDraw(inner, 3);
    AppendEndOfPipe(inner);
    WriteWords(memory, kInner, inner);

    std::vector<uint32_t> outer;
    AppendRegister(outer, kOpSetShaderRegister, 0x48, 0x110000);
    AppendRegister(outer, kOpSetShaderRegister, 0x08, 0x111000);
    AppendIndirect(outer, kInner, static_cast<uint32_t>(inner.size()));
    WriteWords(memory, kBuffer, outer);

    AgcCommandProcessor processor(memory);
    AgcCommandList list;
    std::string error;
    Require(processor.Process(kBuffer, outer.size() * 4, list, error),
            "indirect stream failed: " + error);
    Require(list.VertexShaderAddress() == 0x110000, "VS address was not decoded");
    Require(list.PixelShaderAddress() == 0x111000, "PS address was not decoded");
    Require(list.draws.size() == 1 && list.draws[0].vertexCount == 3,
            "indirect draw was not decoded");
    Require(list.endOfPipe, "end-of-pipe event was not decoded");
    const AgcColorTarget target = list.Color0();
    Require(target.baseAddress == 0x120000, "color target base");
    Require(target.Width() == 64 && target.Height() == 64, "color target extent");
}

void TestIndexedDraw() {
    NativeVirtualMemory memory;
    memory.Map(kBuffer, 0x20000, 0, nullptr, 0,
               ProgramHeaderFlags::Read | ProgramHeaderFlags::Write);
    std::vector<uint32_t> words;
    AppendRegister(words, kOpSetShaderRegister, 0x48, 0x110000);
    AppendRegister(words, kOpSetShaderRegister, 0x08, 0x111000);
    AppendRegister(words, kOpSetContextRegister, 0x318, 0x120000);
    AppendRegister(words, kOpSetContextRegister, 0x31C, 0x28);
    AppendRegister(words, kOpSetContextRegister, 0x3B0, (64u << 14) | 64u);
    AppendIndexType(words, 1);
    AppendIndexBase(words, 0x130000);
    AppendIndexedDraw(words, 0x130000, 3);
    WriteWords(memory, kBuffer, words);

    AgcCommandProcessor processor(memory);
    AgcCommandList list;
    std::string error;
    Require(processor.Process(kBuffer, words.size() * 4, list, error),
            "indexed stream failed: " + error);
    Require(list.draws.size() == 1 && list.draws[0].indexed,
            "indexed draw was not decoded as indexed");
    Require(list.draws[0].indexAddress == 0x130000 &&
                list.draws[0].indexCount == 3 &&
                list.draws[0].indexStride == 4,
            "indexed draw state was not decoded");
    Require(list.HasIndexedDraw(), "command list did not report its indexed draw");
}

void TestMalformedRegisters() {
    NativeVirtualMemory memory;
    memory.Map(kBuffer, 0x10000, 0, nullptr, 0,
               ProgramHeaderFlags::Read | ProgramHeaderFlags::Write);
    std::vector<uint32_t> words{AgcHeader(3, kOpSetShaderRegister), 0x48, 0};
    WriteWords(memory, kBuffer, words);
    AgcCommandProcessor processor(memory);
    AgcCommandList list;
    std::string error;
    Require(processor.Process(kBuffer, words.size() * 4, list, error),
            "state-only stream should decode: " + error);
    Require(list.shaderRegisters.at(0x48) == 0, "shader register value");
}

} // namespace

int main() {
    try {
        TestHeaderMath();
        TestPacketWalk();
        TestDecodeRejections();
        TestCommandListAndIndirect();
        TestIndexedDraw();
        TestMalformedRegisters();
        std::cout << "PASS: AGC packet decoder and command processor\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: AGC packet tests: " << error.what() << '\n';
        return 1;
    }
}
