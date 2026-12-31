// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/cpu/recompiler/recompiler_backend.h"
#include "core/cpu/recompiler/instruction_decoder.h"
#include "core/memory/virtual_memory.h"
#include "hle/guest_thread_execution.h"
#include "libs/kernel/kernel_exports.h"
#include "libs/kernel/runtime_compat_exports.h"
#include "logging/log.h"

#include <windows.h>
#include <asmjit/core/cpu_info.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_set>

using namespace Layra;
using namespace Layra::Core;
using namespace Layra::Core::Cpu::Recompiler;
using Layra::Core::Cpu::CpuExecutionOptions;
using Layra::Core::Cpu::CpuExitReason;
using Layra::Core::Cpu::ICpuBackend;
using namespace Layra::Core::Memory;
using namespace Layra::HLE;

extern "C" uint64_t LayraReadFsBase();
extern "C" uint64_t LayraReadGsBase();

namespace {
// Keep recompiler fixtures out of the low 4 GiB region: under parallel test
// load Windows ASLR can place a host image there, causing a fixed-address
// VirtualAlloc reservation to fail with ERROR_INVALID_ADDRESS (0x1E7).
constexpr uint64_t kCode = 0x00007F0000000000ULL;
constexpr uint64_t kStack = 0x120000000ULL;
constexpr uint64_t kData = 0x130000000ULL;
constexpr uint64_t kReturnToHost = 0x7FFDC0000000ULL;
constexpr uint64_t kFlagCF = 1ULL << 0;
constexpr uint64_t kFlagPF = 1ULL << 2;
constexpr uint64_t kFlagAF = 1ULL << 4;
constexpr uint64_t kFlagZF = 1ULL << 6;
constexpr uint64_t kFlagSF = 1ULL << 7;
constexpr uint64_t kFlagOF = 1ULL << 11;

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

struct Fixture {
    std::shared_ptr<NativeVirtualMemory> memory = std::make_shared<NativeVirtualMemory>();
    CpuContext context{*memory, Generation::Gen5};
    RecompilerBackend backend;

    Fixture() {
        memory->Map(kCode, 0x10000, 0, nullptr, 0,
            Loader::ProgramHeaderFlags::Read | Loader::ProgramHeaderFlags::Write | Loader::ProgramHeaderFlags::Execute);
        memory->Map(kStack, 0x10000, 0, nullptr, 0,
            Loader::ProgramHeaderFlags::Read | Loader::ProgramHeaderFlags::Write);
        memory->Map(kData, 0x10000, 0, nullptr, 0,
            Loader::ProgramHeaderFlags::Read | Loader::ProgramHeaderFlags::Write);
        context.rip = kCode;
        context.rflags = 0x202;
        context.SetReg(CpuRegister::Rsp, kStack + 0x8000);
        context.TryWriteUInt64(kStack + 0x8000, kReturnToHost);
    }

    void WriteCode(const std::vector<uint8_t>& bytes, uint64_t address = kCode) {
        Require(memory->TryWrite(address, bytes.data(), bytes.size()), "could not write guest code fixture");
    }

    void Run(uint64_t entry = kCode, CpuExecutionOptions options = {},
             const std::unordered_map<uint64_t, std::string>& imports = {}) {
        HLE::OrbisGen2Result result = HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP;
        ICpuBackend& selectedBackend = backend;
        const bool ok = selectedBackend.TryExecute(context, entry, Generation::Gen5, imports, {},
            options, result);
        Require(ok, "backend failed: " + backend.LastError());
        Require(result == HLE::OrbisGen2Result::ORBIS_GEN2_OK, "guest result was not success");
    }
};

/// Runs a fixture with a small instruction slice. A JIT block that fails to
/// advance RIP then reports its address instead of re-executing until the
/// production 100M slice and spin window expire.
void RunBounded(Fixture& f) {
    CpuExecutionOptions options;
    options.instructionSlice = 4096;
    f.Run(kCode, options);
}

void TestDecode() {
    Fixture f;
    f.WriteCode({0x48, 0xB8, 0x28, 0, 0, 0, 0, 0, 0, 0, 0xC3});
    InstructionDecoder decoder;
    DecodedInstruction ins;
    std::string error;
    Require(decoder.DecodeOne(*f.memory, kCode, ins, error), error);
    Require(ins.address == kCode && ins.length == 10 && ins.text.find("mov") != std::string::npos,
            "Zydis did not decode MOV RAX, 40 correctly");
    Require(ins.operands[0].kind == OperandKind::Register && ins.operands[1].kind == OperandKind::Immediate &&
            ins.operands[1].immediate == 40, "decoded operand metadata was incorrect");
}

void TestVexShdupDecode() {
    Fixture f;
    f.WriteCode({0xC5,0xFA,0x16,0x45,0xD0,0xC3}); // vmovshdup xmm0,[rbp-0x30]; ret
    InstructionDecoder decoder;
    DecodedInstruction ins;
    std::string error;
    Require(decoder.DecodeOne(*f.memory, kCode, ins, error), error);
    Require(ins.opcode == GuestOpcode::VectorMisc && ins.vex && ins.operandCount == 2 &&
            ins.vectorMisc == VectorMiscOp::MoveShdup,
            "VEX VMOVSHDUP did not decode as a two-operand vector misc move");

    const float lanes[4] = {1.0f, 2.0f, 3.0f, 4.0f};
    Require(f.memory->TryWrite(kData + 0xD0, reinterpret_cast<const uint8_t*>(lanes), sizeof(lanes)),
            "could not write VMOVSHDUP source");
    f.context.SetReg(CpuRegister::Rbp, kData + 0x100);
    f.context.SetReg(CpuRegister::Rsi, kData + 0x200);
    f.WriteCode({0xC5,0xFA,0x16,0x45,0xD0, 0xC5,0xF8,0x11,0x06, 0xC3});
    f.Run();
    float result[4]{};
    Require(f.memory->TryRead(kData + 0x200, reinterpret_cast<uint8_t*>(result), sizeof(result)),
            "could not read VMOVSHDUP result");
    Require(result[0] == 2.0f && result[1] == 2.0f && result[2] == 4.0f && result[3] == 4.0f,
            "VMOVSHDUP did not duplicate the odd lanes");
}

void TestGuestMemoryModel() {
    NativeVirtualMemory memory;
    constexpr uint64_t kRo = 0x0000600000000000ULL;
    constexpr uint64_t kReserved = 0x0000610000000000ULL;
    constexpr uint64_t kBacked = 0x0000620000000000ULL;

    memory.Map(kRo, 0x10000, 0, nullptr, 0,
        Loader::ProgramHeaderFlags::Read);
    const uint8_t marker = 0xA5;
    Require(!memory.TryWrite(kRo, &marker, 1), "read-only region accepted a write");
    uint8_t readBack = 0;
    Require(memory.TryRead(kRo, &readBack, 1), "read-only region rejected a read");

    Require(memory.Reserve(kReserved, 0x40000000ULL), "large sparse reservation failed");
    Require(!memory.TryRead(kReserved + 0x1000, &readBack, 1),
        "reserved page was readable before it was committed");
    Require(!memory.TryWrite(kReserved + 0x1000, &marker, 1),
        "reserved page was writable before it was committed");
    memory.Map(kReserved + 0x100000, 0x20000, 0, nullptr, 0,
        Loader::ProgramHeaderFlags::Read | Loader::ProgramHeaderFlags::Write);
    Require(memory.TryWrite(kReserved + 0x100000, &marker, 1),
        "subrange mapped inside a reservation was not writable");
    Require(memory.TryRead(kReserved + 0x100000, &readBack, 1) && readBack == marker,
        "subrange mapped inside a reservation did not retain data");
    Require(!memory.TryRead(kReserved + 0x200000, &readBack, 1),
        "reservation outside the mapped subrange became readable");

    Require(memory.InitializeDirectBacking(0x100000), "direct backing initialization failed");
    Require(memory.MapBacked(kBacked, 0x10000, 0, Loader::ProgramHeaderFlags::Read |
        Loader::ProgramHeaderFlags::Write), "first direct alias did not map");
    Require(memory.TryWrite(kBacked, &marker, 1), "direct alias was not writable");
    const uint64_t committedAfterTouch = memory.CommittedBackingBytes();
    Require(committedAfterTouch >= 0x10000 && committedAfterTouch <= 0x10000,
        "direct backing committed an unexpected number of bytes");
    Require(memory.MapBacked(kBacked + 0x10000, 0x10000, 0,
        Loader::ProgramHeaderFlags::Read | Loader::ProgramHeaderFlags::Write),
        "second alias did not map");
    Require(memory.TryRead(kBacked + 0x10000, &readBack, 1) && readBack == marker,
        "direct aliases did not share bytes");
    Require(memory.Unmap(kBacked, 0x10000), "direct alias did not unmap");
    Require(!memory.TryRead(kBacked, &readBack, 1), "unmapped direct alias was still readable");
    Require(memory.TryRead(kBacked + 0x10000, &readBack, 1),
        "unmapping one alias released the shared backing");

    Require(memory.Protect(kRo, 0x10000, Loader::ProgramHeaderFlags::Read |
        Loader::ProgramHeaderFlags::Write), "protection change failed");
    Require(memory.TryWrite(kRo, &marker, 1), "writable after protection change");
    Require(memory.Protect(kRo, 0x10000, Loader::ProgramHeaderFlags::Read),
        "second protection change failed");
    Require(!memory.TryWrite(kRo, &marker, 1), "write accepted after read-only protection");
}

void TestDecodeErrors() {
    Fixture f;
    f.WriteCode({0x48}, kCode + 0xFFFF);
    InstructionDecoder decoder;
    DecodedInstruction ins;
    std::string error;
    Require(!decoder.DecodeOne(*f.memory, kCode + 0xFFFF, ins, error) &&
            error.find("Invalid or truncated") != std::string::npos &&
            error.find("bytes=48") != std::string::npos &&
            error.find("reason=") != std::string::npos,
            "truncated guest instruction was not rejected with bytes and reason explicitly");
}

void TestBitManipulation();
void TestStringOperations();
void TestSimdExtensions();

void TestArithmetic() {
    Fixture f;
    f.WriteCode({0x48,0xB8,40,0,0,0,0,0,0,0, 0x48,0xBB,2,0,0,0,0,0,0,0,
                 0x48,0x01,0xD8, 0xC3});
    f.Run();
    Require(f.context.GetReg(CpuRegister::Rax) == 42, "recompiled MOV/MOV/ADD did not produce RAX=42");
    Require(f.backend.CacheStats().compiledBlocks == 1 && f.backend.CacheStats().generatedCodeBytes > 0,
            "AsmJit did not produce a cached host block");
    const auto disassembly = f.backend.LastHostDisassembly();
    Require(!disassembly.empty(), "generated host code could not be decoded by Zydis");
    std::cout << "Generated host code:\n" << disassembly;
    std::cout << "Guest result: RAX=0x" << std::hex << f.context.GetReg(CpuRegister::Rax) << "\n";
}

void TestFlags() {
    {
        Fixture f;
        f.WriteCode({0x48,0xB8,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,
                     0x48,0x83,0xC0,0x01,0xC3});
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0, "carry fixture result was not zero");
        Require((f.context.rflags & (kFlagCF | kFlagZF | kFlagPF)) == (kFlagCF | kFlagZF | kFlagPF),
                "ADD did not preserve independently expected carry/zero/parity flags");
    }
    {
        Fixture f;
        f.WriteCode({0x48,0xB8,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0x7F,
                     0x48,0x83,0xC0,0x01,0xC3});
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0x8000000000000000ULL, "overflow fixture result mismatch");
        Require((f.context.rflags & (kFlagOF | kFlagSF)) == (kFlagOF | kFlagSF) &&
                !(f.context.rflags & (kFlagCF | kFlagZF)), "ADD overflow/sign flags were incorrect");
    }
    {
        Fixture f;
        f.WriteCode({0x48,0xB8,1,0,0,0,0,0,0,0, 0x48,0x83,0xE8,0x02,0xC3});
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == UINT64_MAX && (f.context.rflags & kFlagSF),
                "SUB did not set the expected sign flag");
    }
    {
        Fixture f;
        f.WriteCode({0x19, 0xF6, 0xC3}); // sbb esi,esi
        f.context.rflags |= kFlagCF;
        f.Run();
        if (f.context.GetReg(CpuRegister::Rsi) != 0xFFFFFFFFULL) {
            std::cout << "SBB host code:\n" << f.backend.LastHostDisassembly();
            std::cout << "RSI=0x" << std::hex << f.context.GetReg(CpuRegister::Rsi) << "\n";
        }
        Require(f.context.GetReg(CpuRegister::Rsi) == 0xFFFFFFFFULL,
                "SBB ESI,ESI did not materialize the incoming carry as -1");
    }
    {
        Fixture f;
        f.WriteCode({0xB8,1,0,0,0, 0x83,0xD0,0x02, 0xC3}); // mov eax,1; adc eax,2
        f.context.rflags |= kFlagCF;
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 4,
                "ADC EAX,2 did not add the incoming carry");
    }
}

void TestLogicalAndCompare() {
    Fixture f;
    f.WriteCode({
        0x48,0xB8,0xF0,0,0,0,0,0,0,0,       // mov rax,0xf0
        0x48,0x89,0xC3,                       // mov rbx,rax
        0x48,0xB9,0x0F,0,0,0,0,0,0,0,       // mov rcx,0x0f
        0x48,0x21,0xC8,                       // and rax,rcx
        0x48,0x09,0xC8,                       // or rax,rcx
        0x48,0x31,0xC8,                       // xor rax,rcx
        0x48,0x85,0xC0,                       // test rax,rax
        0x48,0x83,0xF8,0x00,                  // cmp rax,0
        0xC3
    });
    f.Run();
    Require(f.context.GetReg(CpuRegister::Rbx) == 0xF0 && f.context.GetReg(CpuRegister::Rax) == 0,
            "register MOV or logical guest result mismatch");
    Require((f.context.rflags & (kFlagZF | kFlagCF | kFlagOF)) == kFlagZF,
            "TEST/CMP did not produce expected ZF/CF/OF state");
}

void TestMemoryOperandCompare() {
    // A checked guest load is a host helper call. CMP/IMUL/CMOV must keep the
    // left operand out of caller-saved host registers across that call, or a
    // stack canary check observes the helper address instead of the guard.
    {
        Fixture f;
        const std::vector<uint8_t> code = {
            0x48,0xB8,0x00,0xBA,0xFE,0xCA,0xDE,0xC0,0xDE,0xC0, // mov rax,0xC0DEC0DECAFEBA00
            0x48,0xBB,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00, // mov rbx,kData
            0x48,0x89,0x03,                                     // mov [rbx],rax
            0x48,0x8B,0x03,                                     // mov rax,[rbx]
            0x48,0x3B,0x03,                                     // cmp rax,[rbx]
            0x75,0x08,                                           // jne fail
            0x48,0xC7,0xC0,0x01,0x00,0x00,0x00,                  // mov rax,1
            0xC3,                                                // ret
            0x48,0xC7,0xC0,0x02,0x00,0x00,0x00,                  // fail: mov rax,2
            0xC3                                                 // ret
        };
        f.WriteCode(code);
        // Patch the absolute kData immediate in the MOV RBX instruction.
        uint8_t address[8];
        const uint64_t dataAddress = kData;
        std::memcpy(address, &dataAddress, sizeof(address));
        f.WriteCode(std::vector<uint8_t>(address, address + 8), kCode + 12);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 1,
                "CMP RAX,[mem] compared the checked-load helper address instead of the left operand");
    }
    {
        Fixture f;
        f.WriteCode({0x48,0xB8,0x06,0,0,0,0,0,0,0,
                     0x48,0xBB,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
                     0x48,0xC7,0x03,0x07,0x00,0x00,0x00,   // mov qword [rbx],7
                     0x48,0x0F,0xAF,0x03,                  // imul rax,[rbx]
                     0xC3});
        uint8_t address[8];
        const uint64_t dataAddress = kData;
        std::memcpy(address, &dataAddress, sizeof(address));
        f.WriteCode(std::vector<uint8_t>(address, address + 8), kCode + 12);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 42,
                "IMUL RAX,[mem] lost its left operand across the checked load");
    }
    {
        Fixture f;
        f.WriteCode({0x48,0x31,0xC0,                               // xor rax,rax
                     0x48,0xBB,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
                     0x48,0xC7,0x03,0x05,0x00,0x00,0x00,   // mov qword [rbx],5
                     0x48,0x85,0xC0,                       // test rax,rax -> ZF=1
                     0x48,0x0F,0x45,0x03,                  // cmovne rax,[rbx]
                     0xC3});
        uint8_t address[8];
        const uint64_t dataAddress = kData;
        std::memcpy(address, &dataAddress, sizeof(address));
        f.WriteCode(std::vector<uint8_t>(address, address + 8), kCode + 5);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0,
                "CMOVNE with a memory source loaded through the helper despite a false condition");
    }
}

void TestBranches() {
    Fixture f;
    // mov rax,0; cmp rax,0; je +10; mov rbx,1; jmp +10; mov rbx,2; ret
    f.WriteCode({0x48,0xB8,0,0,0,0,0,0,0,0, 0x48,0x83,0xF8,0,
                 0x74,0x0C,
                 0x48,0xBB,1,0,0,0,0,0,0,0, 0xEB,0x0A,
                 0x48,0xBB,2,0,0,0,0,0,0,0, 0xC3});
    f.Run();
    Require(f.context.GetReg(CpuRegister::Rbx) == 2, "JE did not dispatch to its guest branch target");
    Require(f.backend.CacheStats().compiledBlocks >= 2, "conditional branch did not end a translated block");

    // JNE takes the same branch graph when compare operands differ.
    f.WriteCode({0x48,0xB8,1,0,0,0,0,0,0,0, 0x48,0x83,0xF8,0,
                 0x75,0x0C,
                 0x48,0xBB,1,0,0,0,0,0,0,0, 0xEB,0x0A,
                 0x48,0xBB,2,0,0,0,0,0,0,0, 0xC3});
    f.context.SetReg(CpuRegister::Rsp, kStack + 0x8000);
    f.Run();
    Require(f.context.GetReg(CpuRegister::Rbx) == 2, "JNE did not dispatch to its guest target");
}

void TestBlocks() {
    Fixture f;
    // Not-taken JE enters block 2; direct JMP skips the alternate block; block 3 adds and returns.
    f.WriteCode({0x48,0xB8,0,0,0,0,0,0,0,0,
                 0x48,0x83,0xF8,1,
                 0x74,0x0A,
                 0x48,0xBB,5,0,0,0,0,0,0,0,
                 0xEB,0x0A,
                 0x48,0xBB,1,0,0,0,0,0,0,0,
                 0x48,0x01,0xD8,0xC3});
    f.Run();
    Require(f.context.GetReg(CpuRegister::Rax) == 5, "connected guest blocks produced an incorrect result");
    Require(f.backend.CacheStats().compiledBlocks >= 3 && f.backend.CacheStats().executions >= 3,
            "multiple connected blocks were not dispatched independently");
}

void TestCache() {
    Fixture f;
    f.WriteCode({0x48,0xB8,40,0,0,0,0,0,0,0,0xC3});
    f.Run();
    const auto compiled = f.backend.CacheStats().compiledBlocks;
    f.context.SetReg(CpuRegister::Rax, 0);
    f.context.SetReg(CpuRegister::Rsp, kStack + 0x8000);
    f.Run();
    Require(f.context.GetReg(CpuRegister::Rax) == 40 && f.backend.CacheStats().compiledBlocks == compiled &&
            f.backend.CacheStats().cacheHits >= 1, "unchanged translated block was not reused");
    f.WriteCode({0x48,0xB8,41,0,0,0,0,0,0,0,0xC3});
    f.context.SetReg(CpuRegister::Rsp, kStack + 0x8000);
    f.Run();
    Require(f.context.GetReg(CpuRegister::Rax) == 41 && f.backend.CacheStats().invalidations >= 1,
            "modified guest code reused a stale translation");
    const auto& stats = f.backend.CacheStats();
    std::cout << "Cache stats: compiled=" << stats.compiledBlocks << " hits=" << stats.cacheHits
              << " invalidations=" << stats.invalidations << " executions=" << stats.executions
              << " cached_code_bytes=" << stats.generatedCodeBytes << "\n";
}

void TestUnsupported() {
    {
        Fixture f;
        f.WriteCode({0x0F,0x05}); // syscall
        HLE::OrbisGen2Result result{};
        const bool ok = f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result);
        Require(!ok && f.backend.LastError().find("Unsupported guest opcode") != std::string::npos &&
                f.backend.LastError().find("bytes=0f 05") != std::string::npos &&
                f.backend.LastError().find("mnemonic=syscall") != std::string::npos,
                "unsupported instruction did not fail with bytes and mnemonic");
    }
    {
        Fixture lea;
        lea.WriteCode({0x8D,0x03,0xC3}); // lea eax,[rbx]
        lea.context.SetReg(CpuRegister::Rbx, 0x1122334455667788ULL);
        lea.Run();
        Require(lea.context.GetReg(CpuRegister::Rax) == 0x55667788ULL,
                "32-bit LEA did not zero-extend its destination");
    }
    {
        Fixture f;
        f.WriteCode({0xCD,0x41}); // int 0x41 guest assert
        HLE::OrbisGen2Result result{};
        const bool ok = f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result);
        Require(ok && result == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP &&
                f.backend.LastError().find("INT 0x41") != std::string::npos,
                "INT 0x41 was not reported as a guest trap");
    }
    for (const std::vector<uint8_t>& code : {std::vector<uint8_t>{0x67,0x48,0x8B,0x03}}) {
        Fixture form;
        form.WriteCode(code);
        HLE::OrbisGen2Result formResult{};
        Require(!form.backend.TryExecute(form.context, kCode, Generation::Gen5, {}, {}, {}, formResult),
                "unsupported address-size override was accepted");
    }
}

void TestBudget() {
    Fixture f;
    f.WriteCode({0xEB,0xFE}); // jmp to itself
    Logging::Log::Instance().Clear();
    CpuExecutionOptions options;
    options.instructionSlice = 4;
    options.spinSliceLimit = 3;
    HLE::OrbisGen2Result result{};
    const bool ok = f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, options, result);
    Require(!ok && f.backend.LastError().find("Guest spin detected") != std::string::npos,
            "spin detection did not stop an infinite guest loop");
    Require(f.backend.LastError().find("RIP range 0x7f0000000000..0x7f0000000000") != std::string::npos,
            "spin report did not name the stalled RIP range: " + f.backend.LastError());
    bool sliceProgress = false;
    bool spinReport = false;
    bool lastCalls = false;
    for (const auto& entry : Logging::Log::Instance().Snapshot()) {
        if (entry.message.find("Instruction slice") != std::string::npos &&
            entry.message.find("yielding host thread") != std::string::npos) sliceProgress = true;
        if (entry.message.find("Guest spin detected") != std::string::npos) spinReport = true;
        if (entry.message.find("HLE trace dump (guest spin detected") != std::string::npos) lastCalls = true;
    }
    Require(sliceProgress, "slice exhaustion did not log progress and host yield");
    Require(spinReport, "spin stop did not log a spin report");
    Require(lastCalls, "spin stop did not dump the last HLE calls");
}

void TestBudgetResume() {
    {
        // Linear code crosses slice boundaries with a new RIP range each time.
        Fixture f;
        std::vector<uint8_t> code(99, 0x90);
        code.push_back(0xC3);
        f.WriteCode(code);
        Logging::Log::Instance().Clear();
        CpuExecutionOptions options;
        options.instructionSlice = 8;
        options.spinSliceLimit = 2;
        HLE::OrbisGen2Result result{};
        const bool ok = f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, options, result);
        Require(ok && result == HLE::OrbisGen2Result::ORBIS_GEN2_OK,
                "instruction slice became a fatal stop: " + f.backend.LastError());
        size_t slices = 0;
        bool spun = false;
        for (const auto& entry : Logging::Log::Instance().Snapshot()) {
            if (entry.category == "RECOMPILER" &&
                entry.message.find("Instruction slice") != std::string::npos) ++slices;
            if (entry.message.find("Guest spin detected") != std::string::npos) spun = true;
        }
        Require(slices >= 2, "linear code did not cross the configured instruction slices");
        Require(!spun, "RIP range progress was misclassified as a spin");
    }
    {
        // The loop repeats the same RIP range and thread snapshot, but makes an
        // HLE call every iteration; HLE calls are progress, not a spin.
        const uint64_t stub = kCode + 0x8000;
        const uint64_t slot = kCode + 0x200;
        const uint8_t stubCode[] = {0x0F, 0x0B, 0xC3};
        const int32_t callDisplacement = static_cast<int32_t>(slot - (kCode + 16));
        const std::vector<uint8_t> code = {
            0xB9, 40, 0, 0, 0, // mov ecx, 40
            0xBF, 1, 0, 0, 0,   // mov edi, 1
            0xFF, 0x15, static_cast<uint8_t>(callDisplacement & 0xFF),
                static_cast<uint8_t>((callDisplacement >> 8) & 0xFF),
                static_cast<uint8_t>((callDisplacement >> 16) & 0xFF),
                static_cast<uint8_t>((callDisplacement >> 24) & 0xFF), // call qword ptr [rip+slot]
            0x48, 0xFF, 0xC9,   // dec rcx
            0x75, 0xF0,         // jnz kCode + 5
            0xC3                // ret
        };
        Fixture f;
        auto registry = std::make_shared<HLE::ModuleManager>();
        HLE::ExportedFunction exportFunction;
        exportFunction.nid = "LAYRAHLE002";
        exportFunction.name = "LayraTestSliceProgress";
        exportFunction.libraryName = "libLayraTest";
        exportFunction.generation = Generation::Gen5;
        exportFunction.handler = [](CpuContext&) { return 0; };
        Require(registry->RegisterExport(exportFunction), "fixture HLE export registration failed");
        f.backend.SetModuleManager(registry);
        Require(f.memory->TryWrite(stub, stubCode, sizeof(stubCode)),
                "could not write the fixture HLE stub");
        Require(f.context.TryWriteUInt64(slot, stub), "could not write the HLE GOT slot");
        f.WriteCode(code);
        Logging::Log::Instance().Clear();
        const std::unordered_map<uint64_t, std::string> imports{{stub, exportFunction.nid}};
        CpuExecutionOptions options;
        options.instructionSlice = 8;
        options.spinSliceLimit = 1;
        HLE::OrbisGen2Result result{};
        const bool ok = f.backend.TryExecute(f.context, kCode, Generation::Gen5,
            imports, {}, options, result);
        Require(ok && result == HLE::OrbisGen2Result::ORBIS_GEN2_OK,
                "HLE call progress was misclassified as a spin: " + f.backend.LastError());
        Require(f.context.GetReg(CpuRegister::Rcx) == 0,
                "HLE progress loop did not complete all iterations");
        bool sawHleSlice = false;
        for (const auto& entry : Logging::Log::Instance().Snapshot()) {
            if (entry.category == "RECOMPILER" &&
                entry.message.find("Instruction slice") != std::string::npos &&
                entry.message.find("hle_calls=") != std::string::npos &&
                entry.message.find("hle_calls=0") == std::string::npos) {
                sawHleSlice = true;
            }
        }
        Require(sawHleSlice, "slice progress log did not report HLE call progress");
    }
}

void TestMemory() {
    Fixture f;
    const uint64_t location = kData + 0x200;
    f.context.TryWriteUInt64(location, 0x1122334455667788ULL);
    f.WriteCode({0x48,0xBB,0x00,0x02,0x00,0x30,0x01,0x00,0x00,0x00,
                 0x48,0x8B,0x03, 0x48,0x89,0x03, 0xC3});
    f.Run();
    uint64_t result = 0;
    Require(f.context.GetReg(CpuRegister::Rax) == 0x1122334455667788ULL &&
            f.context.TryReadUInt64(location, result) && result == 0x1122334455667788ULL,
            "validated guest memory load/store failed");
}

void TestTls() {
    Fixture f;
    const uint64_t fsBase = kData + 0x1000;
    f.context.fsBase = fsBase;
    f.context.gsBase = kData + 0x3000;
    f.context.TryWriteUInt64(fsBase - 8, 10);
    f.context.TryWriteUInt64(fsBase - 16, 0);
    f.WriteCode({0x64,0x48,0x8B,0x04,0x25,0xF8,0xFF,0xFF,0xFF,
                 0x48,0x83,0xC0,0x01,
                 0x64,0x48,0x89,0x04,0x25,0xF0,0xFF,0xFF,0xFF,0xC3});
    const DWORD fsgsFeature = 22;
    const bool canReadSegments = IsProcessorFeaturePresent(fsgsFeature) != 0;
    const uint64_t hostFsBefore = canReadSegments ? LayraReadFsBase() : 0;
    const uint64_t hostGsBefore = canReadSegments ? LayraReadGsBase() : 0;
    f.Run();
    uint64_t stored = 0;
    Require(f.context.GetReg(CpuRegister::Rax) == 11 && f.context.TryReadUInt64(fsBase - 16, stored) && stored == 11,
            "logical guest FS-relative load/store failed");
    Require(f.context.fsBase == fsBase && f.context.gsBase == kData + 0x3000,
            "guest logical FS/GS state changed");
    if (canReadSegments)
        Require(LayraReadFsBase() == hostFsBefore && LayraReadGsBase() == hostGsBefore,
                "recompiler changed host FS or GS");
}

void TestCleanup() {
    Fixture f;
    f.WriteCode({0x90,0xC3});
    f.Run();
    Require(f.backend.CacheStats().generatedCodeBytes != 0, "expected compiled cache entry");
    f.backend.ClearCodeCache();
    Require(f.backend.CacheStats().generatedCodeBytes == 0, "ClearCodeCache did not release generated code");
}

void TestCalls() {
    {
        Fixture f;
        // mov rax,40; call +5; ret; padding; add rax,2; ret
        f.WriteCode({0x48,0xB8,40,0,0,0,0,0,0,0, 0xE8,0x05,0,0,0, 0xC3,
                     0x90,0x90,0x90,0x90, 0x48,0x83,0xC0,0x02,0xC3});
        f.Run();
        const uint64_t initialRsp = kStack + 0x8000;
        uint64_t returnAddress = 0;
        Require(f.context.GetReg(CpuRegister::Rax) == 42, "direct guest CALL fixture did not produce RAX=42");
        Require(f.context.GetReg(CpuRegister::Rsp) == initialRsp + 8,
                "CALL/RET did not restore the guest stack pointer");
        Require(f.context.TryReadUInt64(initialRsp - 8, returnAddress) && returnAddress == kCode + 15,
                "CALL did not push the expected guest return address");
        Require(f.backend.CacheStats().compiledBlocks >= 3,
                "CALL target was not dispatched as a separate translated block");
        std::cout << "CALL generated host code:\n" << f.backend.LastHostDisassembly();
    }
    {
        Fixture f;
        // Nested forward calls: first returns to +15; second returns to +29.
        f.WriteCode({0x48,0xB8,10,0,0,0,0,0,0,0, 0xE8,0x05,0,0,0, 0xC3,
                     0x90,0x90,0x90,0x90,
                     0x48,0x83,0xC0,0x14, 0xE8,0x0B,0,0,0, 0xC3,
                     0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,
                     0x48,0x83,0xC0,0x0C,0xC3});
        f.Run();
        const uint64_t initialRsp = kStack + 0x8000;
        uint64_t outerReturn = 0, innerReturn = 0;
        Require(f.context.GetReg(CpuRegister::Rax) == 42, "nested guest CALL fixture did not produce RAX=42");
        Require(f.context.GetReg(CpuRegister::Rsp) == initialRsp + 8,
                "nested CALL/RET did not restore guest RSP");
        Require(f.context.TryReadUInt64(initialRsp - 8, outerReturn) && outerReturn == kCode + 15 &&
                f.context.TryReadUInt64(initialRsp - 16, innerReturn) && innerReturn == kCode + 29,
                "nested calls pushed incorrect guest return addresses");
    }
    {
        Fixture f;
        // Function is before the entry: call displacement is negative.
        f.WriteCode({0x48,0x83,0xC0,0x02,0xC3}, kCode);
        f.WriteCode({0x48,0xB8,40,0,0,0,0,0,0,0, 0xE8,0xD1,0xFF,0xFF,0xFF,0xC3}, kCode + 0x20);
        f.Run(kCode + 0x20);
        Require(f.context.GetReg(CpuRegister::Rax) == 42, "backward relative CALL failed");
    }
    {
        Fixture f;
        f.WriteCode({0xE8,0x00,0x00,0x01,0x00}); // unmapped target
        const uint64_t rsp = f.context.GetReg(CpuRegister::Rsp);
        HLE::OrbisGen2Result result{};
        Require(!f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result),
                "CALL to unmapped guest code unexpectedly succeeded");
        Require(f.context.GetReg(CpuRegister::Rsp) == rsp - 8,
                "valid stack push was not committed before invalid target validation");
        Require(f.backend.LastError().find("instruction fetch failed") != std::string::npos,
                "invalid CALL target was not reported as a guest fetch failure");
        std::cout << "Generated host code for direct CALL block:\n" << f.backend.LastHostDisassembly();
    }
    {
        Fixture f;
        f.WriteCode({0xC3});
        f.context.TryWriteUInt64(kStack + 0x8000, kCode + 0x20000);
        HLE::OrbisGen2Result result{};
        Require(!f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result),
                "RET to unmapped guest code unexpectedly succeeded");
        Require(f.backend.LastError().find("instruction fetch failed") != std::string::npos,
                "invalid RET target was not validated by the dispatcher");
    }
    for (uint64_t badRsp : {uint64_t{0x77700000}, kStack + 0x10000 + 4}) {
        Fixture f;
        f.WriteCode({0xE8,0,0,0,0});
        f.context.SetReg(CpuRegister::Rsp, badRsp);
        HLE::OrbisGen2Result result{};
        Require(f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result),
                "faulting CALL did not complete with a guest memory fault");
        Require(result == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT &&
                f.context.GetReg(CpuRegister::Rsp) == badRsp &&
                f.backend.LastError().find("Checked guest memory access failed") != std::string::npos,
                "faulting CALL partially committed RSP or lacked a clear memory fault");
    }
    {
        Fixture f;
        f.WriteCode({0xE8,0xFB,0xFF,0xFF,0xFF}); // recursive CALL to itself
        CpuExecutionOptions options;
        options.instructionSlice = 8;
        HLE::OrbisGen2Result result{};
        Require(!f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, options, result) &&
                f.backend.LastError().find("Guest spin detected") != std::string::npos,
                "spin detection did not stop unbounded recursive calls");
        Require(f.backend.CacheStats().cacheHits > 0,
                "repeated recursive function dispatch did not reuse the code cache");
    }
}

void TestStackOps() {
    {
        Fixture f;
        // One block executes PUSH then RET; the pushed sentinel makes the
        // generated helper path observable without another translated block.
        f.WriteCode({0x50,0xC3});
        f.context.SetReg(CpuRegister::Rax, kReturnToHost);
        const uint64_t initialRsp = f.context.GetReg(CpuRegister::Rsp);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rsp) == initialRsp &&
                f.context.GetReg(CpuRegister::Rax) == kReturnToHost,
                "PUSH/RET helper disassembly fixture did not preserve guest state");
        std::cout << "Generated host code for PUSH/RET:\n" << f.backend.LastHostDisassembly();
    }
    {
        Fixture f;
        f.WriteCode({
            0x50,0x5B,                         // push rax; pop rbx
            0x6A,0x7F,0x59,                   // push +127; pop rcx
            0x6A,0xF8,0x5A,                   // push -8; pop rdx
            0x68,0x78,0x56,0x34,0x12,0x41,0x59, // push imm32; pop r9
            0x68,0x00,0x00,0x00,0x80,0x41,0x58, // push INT32_MIN; pop r8
            0xC3});
        f.context.SetReg(CpuRegister::Rax, 0x1122334455667788ULL);
        const uint64_t initialRsp = f.context.GetReg(CpuRegister::Rsp);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rbx) == 0x1122334455667788ULL,
                "PUSH/POP register did not preserve the pushed value");
        Require(f.context.GetReg(CpuRegister::Rcx) == 127 &&
                f.context.GetReg(CpuRegister::Rdx) == 0xFFFFFFFFFFFFFFF8ULL &&
                f.context.GetReg(CpuRegister::R8) == 0xFFFFFFFF80000000ULL &&
                f.context.GetReg(CpuRegister::R9) == 0x12345678,
                "PUSH imm8/imm32 did not sign-extend or preserve positive values correctly");
        Require(f.context.GetReg(CpuRegister::Rsp) == initialRsp + 8,
                "balanced guest pushes/pops did not restore RSP through top-level RET");
    }
    {
        Fixture f;
        // push qword ptr [rip+disp32]; pop rax; ret (Hello Neighbor 2 and
        // Werewolf Earthblood use this RIP-relative memory-source form).
        const uint64_t source = kCode + 0x8000;
        const uint32_t displacement = static_cast<uint32_t>(source - (kCode + 6));
        const uint64_t value = 0x1122334455667788ULL;
        f.WriteCode({0xFF, 0x35,
            static_cast<uint8_t>(displacement),
            static_cast<uint8_t>(displacement >> 8),
            static_cast<uint8_t>(displacement >> 16),
            static_cast<uint8_t>(displacement >> 24),
            0x58, 0xC3});
        Require(f.context.TryWriteUInt64(source, value),
                "could not write the PUSH memory source");
        const uint64_t initialRsp = f.context.GetReg(CpuRegister::Rsp);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == value &&
                f.context.GetReg(CpuRegister::Rsp) == initialRsp + 8,
                "PUSH qword [rip+disp32] did not push the loaded memory value");
    }
    {
        Fixture f;
        const uint64_t initialRsp = f.context.GetReg(CpuRegister::Rsp);
        f.WriteCode({0xFF, 0x33, 0xC3}); // push qword ptr [rbx]; ret
        f.context.SetReg(CpuRegister::Rbx, 0x77700000ULL);
        HLE::OrbisGen2Result result{};
        Require(f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result),
                "faulting PUSH qword [rbx] did not return a guest memory fault result");
        Require(result == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT &&
                f.context.GetReg(CpuRegister::Rsp) == initialRsp &&
                f.backend.LastError().find("Checked guest memory access failed") != std::string::npos,
                "faulting PUSH qword [rbx] modified RSP or lacked a clear memory fault");
    }
    {
        Fixture f;
        // PUSH RSP writes the pre-decrement value; POP RAX observes it.
        f.WriteCode({0x54,0x58,0xC3});
        const uint64_t initialRsp = f.context.GetReg(CpuRegister::Rsp);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == initialRsp &&
                f.context.GetReg(CpuRegister::Rsp) == initialRsp + 8,
                "PUSH RSP did not push its original value");
    }
    {
        Fixture f;
        // POP RSP replaces the incremented pointer with the popped value.
        const uint64_t initialRsp = kStack + 0x8000;
        f.context.TryWriteUInt64(initialRsp, initialRsp + 8);
        f.context.TryWriteUInt64(initialRsp + 8, kReturnToHost);
        f.WriteCode({0x5C,0x48,0xB8,42,0,0,0,0,0,0,0,0xC3}); // pop rsp; mov rax,42; ret
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 42 &&
                f.context.GetReg(CpuRegister::Rsp) == initialRsp + 16,
                "POP RSP did not use the popped value as final RSP");
    }
    for (const auto& [badRsp, isPop] : std::array<std::pair<uint64_t,bool>,4>{
             std::pair<uint64_t,bool>{0x77700000, false}, {kStack + 0x10000 + 4, false},
             {0x77700000, true}, {kStack + 0x10000 - 4, true}}) {
        Fixture f;
        f.WriteCode(isPop ? std::vector<uint8_t>{0x5B,0xC3} : std::vector<uint8_t>{0x53,0xC3});
        f.context.SetReg(CpuRegister::Rsp, badRsp);
        f.context.SetReg(CpuRegister::Rbx, 0xAABBCCDD);
        HLE::OrbisGen2Result result{};
        Require(f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result),
                "unmapped stack access did not complete with a guest memory fault");
        Require(result == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT &&
                f.context.GetReg(CpuRegister::Rsp) == badRsp &&
                f.context.GetReg(CpuRegister::Rbx) == 0xAABBCCDD &&
                f.backend.LastError().find("Checked guest memory access failed") != std::string::npos,
                "faulting PUSH/POP modified guest architectural state");
    }
    for (const std::vector<uint8_t>& code : {std::vector<uint8_t>{0x66,0x50}, {0x66,0x5B}}) {
        Fixture f;
        f.WriteCode(code);
        HLE::OrbisGen2Result result{};
        Require(!f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result),
                "unsupported 16-bit PUSH/POP form was accepted");
    }
}

void TestEffectiveAddress() {
    {
        Fixture f;
        f.WriteCode({0x48,0x8D,0x03, 0x48,0x8D,0x53,0xF8, 0xC3}); // lea rax,[rbx]; lea rdx,[rbx-8]
        f.context.SetReg(CpuRegister::Rbx, kData + 0x200);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == kData + 0x200 &&
                f.context.GetReg(CpuRegister::Rdx) == kData + 0x1F8,
                "register or signed-displacement LEA result was incorrect");
    }
    for (uint8_t scaleBits = 0; scaleBits < 4; ++scaleBits) {
        Fixture f;
        const uint8_t sib = static_cast<uint8_t>((scaleBits << 6) | (1 << 3) | 3); // RCX index, RBX base
        f.WriteCode({0x48,0x8D,0x44,0x8B,0x08,0xC3});
        // Replace SIB scale byte with 1, 2, 4, or 8.
        f.memory->TryWrite(kCode + 3, &sib, 1);
        f.context.SetReg(CpuRegister::Rbx, kData + 0x100);
        f.context.SetReg(CpuRegister::Rcx, 3);
        f.Run();
        const uint64_t expected = kData + 0x100 + 3 * (uint64_t{1} << scaleBits) + 8;
        Require(f.context.GetReg(CpuRegister::Rax) == expected,
                "scaled-index LEA produced an incorrect effective address");
    }
    {
        Fixture f;
        f.WriteCode({0x48,0x8D,0x05,0x10,0,0,0,0xC3}); // next RIP + 0x10
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == kCode + 7 + 0x10,
                "RIP-relative LEA did not use next guest RIP");
    }
    {
        Fixture f;
        f.WriteCode({0x48,0x8D,0x05,0x00,0x00,0x00,0x70,0xC3}); // unmapped, no dereference
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == kCode + 7 + 0x70000000,
                "LEA faulted or changed the unmapped effective address");
    }
    {
        Fixture f;
        f.WriteCode({0x8D,0x53,0xE0,0xC3}); // lea edx,[rbx-0x20]
        f.context.SetReg(CpuRegister::Rbx, 0x100000020ULL);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rdx) == 0,
                "32-bit LEA did not truncate and zero-extend the effective address");
    }
    {
        Fixture f;
        f.WriteCode({0x64,0x48,0x8D,0x03,0xC3}); // FS:LEA still computes [RBX] without FS base
        f.context.fsBase = kData + 0x1000;
        f.context.SetReg(CpuRegister::Rbx, kData + 0x88);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == kData + 0x88,
                "LEA incorrectly applied FS segment base");
    }
}

void TestMemoryAddressing() {
    {
        Fixture f;
        const uint64_t base = kData + 0x400;
        f.context.TryWriteUInt64(base - 8, 0x1234);
        f.WriteCode({0x48,0x8B,0x43,0xF8, 0x48,0x89,0x43,0xF0, 0xC3});
        f.context.SetReg(CpuRegister::Rbx, base);
        f.Run();
        uint64_t stored = 0;
        Require(f.context.GetReg(CpuRegister::Rax) == 0x1234 &&
                f.context.TryReadUInt64(base - 16, stored) && stored == 0x1234,
                "base-plus-displacement MOV load/store failed");
    }
    {
        Fixture f;
        const uint64_t base = kData + 0x400;
        f.context.TryWriteUInt64(base + 3 * 4 + 8, 0x5678);
        f.WriteCode({0x48,0x8B,0x44,0x8B,0x08, // mov rax,[rbx+rcx*4+8]
                     0x48,0x89,0x44,0x8B,0x10,0xC3}); // mov [rbx+rcx*4+16],rax
        f.context.SetReg(CpuRegister::Rbx, base);
        f.context.SetReg(CpuRegister::Rcx, 3);
        f.Run();
        uint64_t stored = 0;
        Require(f.context.GetReg(CpuRegister::Rax) == 0x5678 &&
                f.context.TryReadUInt64(base + 3 * 4 + 16, stored) && stored == 0x5678,
                "scaled-index MOV load/store failed");
    }
    {
        Fixture f;
        const uint64_t ripTarget = kCode + 7 + 0x20;
        f.context.TryWriteUInt64(ripTarget, 0xAABBCCDD);
        f.WriteCode({0x48,0x8B,0x05,0x20,0,0,0, 0x48,0x89,0x05,0x20,0,0,0, 0xC3});
        f.Run();
        uint64_t stored = 0;
        Require(f.context.GetReg(CpuRegister::Rax) == 0xAABBCCDD &&
                f.context.TryReadUInt64(kCode + 14 + 0x20, stored) && stored == 0xAABBCCDD,
                "RIP-relative MOV load/store failed");
    }
}

void TestCompilerFunction() {
    Fixture f;
    // mov rax,40; call function; ret; function prologue/local/LEA/epilogue.
    f.WriteCode({0x48,0xB8,40,0,0,0,0,0,0,0, 0xE8,0x05,0,0,0, 0xC3,
                 0x90,0x90,0x90,0x90,
                 0x55, 0x48,0x89,0xE5, 0x48,0x83,0xEC,0x10,
                 0x48,0x89,0x45,0xF8, 0x48,0x8B,0x5D,0xF8,
                 0x48,0x8D,0x43,0x02, 0x48,0x89,0xEC, 0x5D,0xC3});
    constexpr uint64_t initialRbp = 0x5566778899AABBCCULL;
    const uint64_t initialRsp = f.context.GetReg(CpuRegister::Rsp);
    f.context.SetReg(CpuRegister::Rbp, initialRbp);
    f.Run();
    uint64_t local = 0, savedRbp = 0, callReturn = 0;
    Require(f.context.GetReg(CpuRegister::Rax) == 42 && f.context.GetReg(CpuRegister::Rbx) == 40,
            "compiler-style function produced incorrect RAX/RBX values");
    Require(f.context.GetReg(CpuRegister::Rbp) == initialRbp &&
            f.context.GetReg(CpuRegister::Rsp) == initialRsp + 8,
            "compiler-style function failed to restore guest RBP/RSP");
    Require(f.context.TryReadUInt64(initialRsp - 24, local) && local == 40 &&
            f.context.TryReadUInt64(initialRsp - 16, savedRbp) && savedRbp == initialRbp &&
            f.context.TryReadUInt64(initialRsp - 8, callReturn) && callReturn == kCode + 15,
            "compiler-style function local, saved RBP, or return address was incorrect");
    std::cout << "Compiler function generated host block:\n" << f.backend.LastHostDisassembly();
}

void TestStackFlagPreservation() {
    Fixture f;
    f.WriteCode({0x48,0xB8,0,0,0,0,0,0,0,0, 0x48,0x83,0xF8,0, // cmp rax,0 sets ZF
                 0x53,0x5B, 0x48,0x8D,0x43,0x00, 0xC3});
    f.context.SetReg(CpuRegister::Rbx, kData);
    f.Run();
    constexpr uint64_t arithmeticFlags = kFlagCF | kFlagPF | kFlagZF | kFlagSF | kFlagOF;
    Require((f.context.rflags & arithmeticFlags) == (kFlagPF | kFlagZF),
            "PUSH/POP/LEA changed guest arithmetic flags");
}

void TestIndirectBranches() {
    {
        Fixture f;
        const uint64_t slot = kCode + 0x120;
        const uint64_t target = kCode + 0x300;
        // mov rax,20; jmp qword ptr [rip+0x110]; target: add rax,22; ret
        f.WriteCode({0x48,0xB8,20,0,0,0,0,0,0,0,
                     0xFF,0x25,0x10,0x01,0,0});
        f.WriteCode({0x48,0x83,0xC0,0x16,0xC3}, target);
        Require(f.context.TryWriteUInt64(slot, target), "could not write the JMP slot");
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 42,
                "memory-indirect JMP did not reach its guest target");
        Require(f.backend.CacheStats().compiledBlocks >= 2,
                "indirect JMP did not dispatch a separate target block");
    }
    {
        Fixture f;
        const uint64_t target = kCode + 0x300;
        const std::vector<uint8_t> code = {
            0x48,0xB8, static_cast<uint8_t>(target & 0xFF),
                 static_cast<uint8_t>((target >> 8) & 0xFF),
                 static_cast<uint8_t>((target >> 16) & 0xFF),
                 static_cast<uint8_t>((target >> 24) & 0xFF),
                 static_cast<uint8_t>((target >> 32) & 0xFF),
                 static_cast<uint8_t>((target >> 40) & 0xFF),
                 static_cast<uint8_t>((target >> 48) & 0xFF),
                 static_cast<uint8_t>((target >> 56) & 0xFF), // mov rax,target
            0xFF,0xD0,                                      // call rax
            0xC3                                            // ret
        };
        f.WriteCode(code);
        f.WriteCode({0x48,0xB8,42,0,0,0,0,0,0,0, 0xC3}, target);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 42,
                "register-indirect CALL did not reach its guest target");
        Require(f.context.GetReg(CpuRegister::Rsp) == kStack + 0x8008,
                "register-indirect CALL/RET did not restore the guest stack");
    }
    {
        Fixture f;
        const uint64_t slot = kCode + 0x120;
        // jmp qword ptr [rip+0x11A] to an unmapped guest address.
        f.WriteCode({0xFF,0x25,0x1A,0x01,0,0});
        Require(f.context.TryWriteUInt64(slot, 0x999999999999ULL),
                "could not write the invalid JMP slot");
        HLE::OrbisGen2Result result{};
        Require(!f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result),
                "indirect JMP to unmapped guest memory unexpectedly succeeded");
        Require(f.backend.LastError().find("instruction fetch failed") != std::string::npos,
                "indirect JMP target failure was not reported as a fetch failure");
    }
}

void TestHleDispatch() {
    const uint64_t stub = kCode + 0x8000;
    const uint64_t slot = kCode + 0x110;
    const uint8_t stubCode[] = { 0x0F, 0x0B, 0xC3 }; // UD2; RET, matching the loader's stub layout.
    const int64_t displacement = static_cast<int64_t>(slot) - static_cast<int64_t>(kCode + 16);
    Require(displacement >= INT32_MIN && displacement <= INT32_MAX,
            "fixture HLE call displacement is out of rel32 range");
    const int32_t relative = static_cast<int32_t>(displacement);
    const std::vector<uint8_t> callStub = {
        0x48,0xBF,21,0,0,0,0,0,0,0,          // mov rdi, 21
        0xFF,0x15, static_cast<uint8_t>(relative & 0xFF),
              static_cast<uint8_t>((relative >> 8) & 0xFF),
              static_cast<uint8_t>((relative >> 16) & 0xFF),
              static_cast<uint8_t>((relative >> 24) & 0xFF), // call qword ptr [rip+slot]
        0x48,0x89,0xC3,                      // mov rbx, rax
        0xC3                                 // ret
    };

    {
        Fixture f;
        auto registry = std::make_shared<HLE::ModuleManager>();
        HLE::ExportedFunction doubler;
        doubler.nid = "LAYRAHLE001";
        doubler.name = "LayraTestDouble";
        doubler.libraryName = "libLayraTest";
        doubler.generation = Generation::Gen5;
        doubler.handler = [](CpuContext& context) {
            context.SetReg(CpuRegister::Rax, context.GetReg(CpuRegister::Rdi) * 2);
            return 0;
        };
        Require(registry->RegisterExport(doubler), "fixture HLE export registration failed");
        f.backend.SetModuleManager(registry);
        Require(f.memory->TryWrite(stub, stubCode, sizeof(stubCode)),
                "could not write the fixture HLE stub");
        Require(f.context.TryWriteUInt64(slot, stub),
                "could not write the HLE GOT slot");
        f.WriteCode(callStub);

        const std::unordered_map<uint64_t, std::string> imports{ { stub, doubler.nid } };
        f.Run(kCode, {}, imports);
        Require(f.context.GetReg(CpuRegister::Rax) == 42 &&
                f.context.GetReg(CpuRegister::Rbx) == 42,
                "recompiled guest did not receive the HLE handler result");
        Require(f.backend.CacheStats().compiledBlocks >= 2,
                "recompiled guest did not continue after the HLE import");
        Require(f.context.GetReg(CpuRegister::Rsp) == kStack + 0x8008,
                "HLE call/return did not preserve the guest stack");
    }

    {
        Fixture f;
        Require(f.memory->TryWrite(stub, stubCode, sizeof(stubCode)),
                "could not write the unresolved fixture stub");
        Require(f.context.TryWriteUInt64(slot, stub),
                "could not write the unresolved HLE GOT slot");
        f.WriteCode(callStub);
        auto unsupported = std::make_shared<std::atomic_bool>(false);
        CpuExecutionOptions options;
        options.unsupportedOperationObserved = unsupported;
        const std::unordered_map<uint64_t, std::string> imports{ { stub, "MISSING001" } };
        f.Run(kCode, options, imports);
        const uint64_t notFound = static_cast<uint64_t>(static_cast<int64_t>(
            HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND));
        Require(f.context.GetReg(CpuRegister::Rax) == notFound &&
                unsupported->load(std::memory_order_acquire),
                "unresolved import was not reported as an unsupported operation");
    }
}

void TestDebugRaiseException() {
    const uint64_t stub = kCode + 0x8000;
    const uint64_t slot = kCode + 0x110;
    const uint8_t stubCode[] = { 0x0F, 0x0B, 0xC3 };
    auto makeRegistry = [] {
        auto registry = std::make_shared<HLE::ModuleManager>();
        Libs::Kernel::RuntimeCompat::Register(*registry);
        return registry;
    };
    const std::unordered_map<uint64_t, std::string> imports{{ stub, "OMDRKKAZ8I4" }};
    {
        Fixture f;
        f.backend.SetModuleManager(makeRegistry());
        Require(f.memory->TryWrite(stub, stubCode, sizeof(stubCode)),
            "could not write the DebugRaiseException stub");
        Require(f.context.TryWriteUInt64(slot, stub),
            "could not write the DebugRaiseException GOT slot");
        const uint64_t error = 0xA002000Eull;
        const int32_t callDisplacement = static_cast<int32_t>(
            static_cast<int64_t>(slot) - static_cast<int64_t>(kCode + 13));
        const std::vector<uint8_t> code = {
            0xBF, static_cast<uint8_t>(error), static_cast<uint8_t>(error >> 8),
                static_cast<uint8_t>(error >> 16), static_cast<uint8_t>(error >> 24), // mov edi, error
            0x31, 0xF6, // xor esi, esi
            0xFF, 0x15, static_cast<uint8_t>(callDisplacement),
                static_cast<uint8_t>(callDisplacement >> 8),
                static_cast<uint8_t>(callDisplacement >> 16),
                static_cast<uint8_t>(callDisplacement >> 24), // call qword ptr [rip+slot]
            0x0F, 0x0B // ud2: must never execute
        };
        f.WriteCode(code);
        auto exitReason = std::make_shared<std::atomic<CpuExitReason>>(CpuExitReason::None);
        CpuExecutionOptions options;
        options.exitReason = exitReason;
        HLE::OrbisGen2Result result = HLE::OrbisGen2Result::ORBIS_GEN2_OK;
        const bool ok = f.backend.TryExecute(f.context, kCode, Generation::Gen5,
            imports, {}, options, result);
        Require(ok, "DebugRaiseException dispatch failed as a host fault: " + f.backend.LastError());
        Require(result == static_cast<HLE::OrbisGen2Result>(static_cast<int32_t>(error)),
            "DebugRaiseException did not terminate the entry with the rdi error");
        Require(exitReason->load(std::memory_order_acquire) == CpuExitReason::GuestRequestedExit,
            "DebugRaiseException did not report GuestRequestedExit");
        Require(f.context.GetReg(CpuRegister::Rax) == error,
            "DebugRaiseException did not leave the error in RAX");
        Require(f.backend.LastError().empty(),
            "DebugRaiseException returned to the guest UD2: " + f.backend.LastError());
    }
    {
        Fixture f;
        f.backend.SetModuleManager(makeRegistry());
        Require(f.memory->TryWrite(stub, stubCode, sizeof(stubCode)),
            "could not write the DebugRaiseException stub");
        Require(f.context.TryWriteUInt64(slot, stub),
            "could not write the DebugRaiseException GOT slot");
        const int32_t callDisplacement = static_cast<int32_t>(
            static_cast<int64_t>(slot) - static_cast<int64_t>(kCode + 16));
        const std::vector<uint8_t> code = {
            0xBF, 0x34, 0x12, 0, 0, // mov edi, 0x1234
            0xBE, 0x01, 0, 0, 0,    // mov esi, 1
            0xFF, 0x15, static_cast<uint8_t>(callDisplacement),
                static_cast<uint8_t>(callDisplacement >> 8),
                static_cast<uint8_t>(callDisplacement >> 16),
                static_cast<uint8_t>(callDisplacement >> 24), // call qword ptr [rip+slot]
            0x48, 0x89, 0xC3, // mov rbx, rax
            0xC3 // ret
        };
        f.WriteCode(code);
        f.Run(kCode, {}, imports);
        const uint64_t expected = static_cast<uint64_t>(static_cast<int64_t>(
            static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT)));
        Require(f.context.GetReg(CpuRegister::Rbx) == expected,
            "DebugRaiseException with nonzero rsi did not return INVALID_ARGUMENT");
        Require(!f.context.WasEntryExitRequested(),
            "DebugRaiseException with nonzero rsi requested an entry exit");
        Require(f.context.GetReg(CpuRegister::Rsp) == kStack + 0x8008,
            "DebugRaiseException with nonzero rsi did not return normally to the guest");
    }
}

void TestVmovntdq() {
    // Exact reached encoding: c5 f9 e7 07 = vmovntdq [rdi], xmm0.
    {
        Fixture f;
        const uint64_t destination = kData + 0x400;
        std::array<uint8_t, 16> poison{};
        poison.fill(0xCC);
        Require(f.memory->TryWrite(destination, poison.data(), poison.size()),
            "could not poison the VMOVNTDQ destination");
        f.context.SetXmmRegister(0, 0x0123456789ABCDEFULL, 0xFEDCBA9876543210ULL);
        f.context.SetReg(CpuRegister::Rdi, destination);
        f.WriteCode({0xC5,0xF9,0xE7,0x07, 0xC3});
        f.Run();
        std::array<uint8_t, 16> stored{};
        Require(f.memory->TryRead(destination, stored.data(), stored.size()),
            "could not read the VMOVNTDQ destination");
        const std::array<uint8_t, 16> expected{
            0xEF,0xCD,0xAB,0x89,0x67,0x45,0x23,0x01,
            0x10,0x32,0x54,0x76,0x98,0xBA,0xDC,0xFE};
        Require(stored == expected,
            "VMOVNTDQ did not store the full 128-bit XMM source");
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error) &&
                ins.opcode == GuestOpcode::Movntdq && ins.vex && ins.vectorWidth == 128 &&
                ins.operandCount == 2,
            "VMOVNTDQ did not decode as a VEX.128 memory store: " + error);
    }
    // A register destination is not a valid encoding.
    {
        Fixture f;
        f.WriteCode({0xC5,0xF9,0xE7,0xC0}); // mod=3 register form
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        Require(!decoder.DecodeOne(*f.memory, kCode, ins, error),
            "VMOVNTDQ with a register destination was accepted by the decoder");
        HLE::OrbisGen2Result result{};
        Require(!f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result) &&
                !f.backend.LastError().empty(),
            "VMOVNTDQ with a register destination was not rejected");
    }
    // VEX.L=1 (256-bit form) is outside the implemented VEX.128 form.
    {
        Fixture f;
        f.WriteCode({0xC5,0xFD,0xE7,0x07}); // vmovntdq [rdi], ymm0 (VEX.L=1)
        HLE::OrbisGen2Result result{};
        Require(!f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result) &&
                !f.backend.LastError().empty(),
            "VEX.256 VMOVNTDQ was accepted instead of rejected");
    }
}

void TestVmovntdqa() {
    // Exact reached encoding: c4 e2 79 2a 06 = vmovntdqa xmm0, [rsi].
    {
        Fixture f;
        const uint64_t source = kData + 0x100;
        const std::array<uint8_t, 16> input{
            0xEF,0xCD,0xAB,0x89,0x67,0x45,0x23,0x01,
            0x10,0x32,0x54,0x76,0x98,0xBA,0xDC,0xFE};
        Require(f.memory->TryWrite(source, input.data(), input.size()),
            "could not write the VMOVNTDQA source");
        f.context.SetReg(CpuRegister::Rsi, source);
        f.WriteCode({0xC4,0xE2,0x79,0x2A,0x06, 0xC3});
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        Require(low == 0x0123456789ABCDEFULL && high == 0xFEDCBA9876543210ULL,
            "VMOVNTDQA did not load the full 128-bit XMM source");
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error) &&
                ins.opcode == GuestOpcode::Movntdqa && ins.vex && ins.vectorWidth == 128 &&
                ins.operandCount == 2,
            "VMOVNTDQA did not decode as a VEX.128 memory load: " + error);
    }
    // VEX.256 encoding is not implemented.
    {
        Fixture f;
        f.WriteCode({0xC4,0xE2,0x7D,0x2A,0x06}); // vmovntdqa ymm0, [rsi] (VEX.L=1)
        HLE::OrbisGen2Result result{};
        Require(!f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result) &&
                !f.backend.LastError().empty(),
            "VEX.256 VMOVNTDQA was accepted instead of rejected");
    }
}

void TestCwde() {
    {
        Fixture f;
        f.context.SetReg(CpuRegister::Rax, 0xDEADBEEF00008000ULL);
        f.WriteCode({0x98, 0xC3}); // cwde; ret
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0x00000000FFFF8000ULL,
            "CWDE did not sign-extend AX into EAX and zero the upper half");
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error) &&
                ins.opcode == GuestOpcode::Cwde && ins.operandCount == 0 && ins.length == 1,
            "CWDE did not decode as a one-byte operand-less operation: " + error);
    }
    {
        Fixture f;
        f.context.SetReg(CpuRegister::Rax, 0x123456789ABCDEF0ULL);
        f.WriteCode({0x98, 0xC3});
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0x00000000FFFFDEF0ULL,
            "CWDE did not extend a negative AX word correctly");
    }
    {
        Fixture f;
        f.context.SetReg(CpuRegister::Rdx, 0x1111111122222222ULL);
        f.context.SetReg(CpuRegister::Rax, 0x1234567880000000ULL);
        f.WriteCode({0x99, 0xC3}); // cdq; ret
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rdx) == 0x00000000FFFFFFFFULL,
            "CDQ did not sign-extend EAX into EDX and zero the upper half");
        Require(f.context.GetReg(CpuRegister::Rax) == 0x1234567880000000ULL,
            "CDQ changed RAX");
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error) &&
                ins.opcode == GuestOpcode::Cdq && ins.operandCount == 0 && ins.length == 1,
            "CDQ did not decode as a one-byte operand-less operation: " + error);
    }
    {
        Fixture f;
        f.context.SetReg(CpuRegister::Rax, 0x0000000012345678ULL);
        f.context.SetReg(CpuRegister::Rdx, 0xABABABABABABABABULL);
        f.WriteCode({0x99, 0xC3}); // cdq; ret
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rdx) == 0,
            "CDQ did not clear EDX for a positive EAX and the upper half");
    }
    {
        Fixture f;
        f.context.SetReg(CpuRegister::Rax, 0x123456789ABCDEF0ULL);
        f.context.SetReg(CpuRegister::Rdx, 0x1111222233330000ULL);
        f.WriteCode({0x66,0x99,0xC3}); // cwd; ret
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rdx) == 0x111122223333FFFFULL,
            "CWD did not sign-extend AX into DX and keep the upper RDX bits");
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error) &&
                ins.opcode == GuestOpcode::Cwd && ins.operandCount == 0 && ins.length == 2,
            "CWD did not decode as an operand-less operation: " + error);
    }
}

void TestMovbe() {
    // Exact reached encoding: 0f 38 f1 06 = movbe dword ptr [rsi], eax.
    {
        Fixture f;
        const uint64_t destination = kData + 0x100;
        f.context.SetReg(CpuRegister::Rsi, destination);
        f.context.SetReg(CpuRegister::Rax, 0x11223344ULL);
        f.WriteCode({0x0F,0x38,0xF1,0x06, 0xC3});
        f.Run();
        uint8_t stored[4]{};
        Require(f.memory->TryRead(destination, stored, sizeof(stored)) &&
                stored[0] == 0x11 && stored[1] == 0x22 && stored[2] == 0x33 && stored[3] == 0x44,
            "32-bit MOVBE store did not byte-swap");
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error) &&
                ins.opcode == GuestOpcode::Movbe && ins.operandCount == 2 &&
                ins.operands[0].kind == OperandKind::Memory && ins.operands[0].width == 32 &&
                ins.operands[1].kind == OperandKind::Register && ins.operands[1].width == 32,
            "MOVBE did not decode as a 32-bit memory store: " + error);
    }
    {
        Fixture f;
        const uint64_t source = kData + 0x100;
        const std::array<uint8_t, 4> input{0x44, 0x33, 0x22, 0x11};
        Require(f.memory->TryWrite(source, input.data(), input.size()),
            "could not write the MOVBE source");
        f.context.SetReg(CpuRegister::Rsi, source);
        f.context.SetReg(CpuRegister::Rax, 0xFFFFFFFFFFFFFFFFULL);
        f.WriteCode({0x0F,0x38,0xF0,0x06, 0xC3}); // movbe eax, [rsi]
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0x0000000044332211ULL,
            "32-bit MOVBE load did not byte-swap and zero-extend");
    }
    {
        Fixture f;
        const uint64_t source = kData + 0x100;
        const std::array<uint8_t, 8> input{0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08};
        Require(f.memory->TryWrite(source, input.data(), input.size()),
            "could not write the 64-bit MOVBE source");
        f.context.SetReg(CpuRegister::Rsi, source);
        f.WriteCode({0x48,0x0F,0x38,0xF0,0x06, 0xC3}); // movbe rax, [rsi]
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0x0102030405060708ULL,
            "64-bit MOVBE load did not byte-swap");
    }
}

void TestBswap() {
    {
        Fixture f;
        f.context.SetReg(CpuRegister::Rax, 0xFFFFFFFF11223344ULL);
        const uint64_t flags = 0x202 | kFlagCF | kFlagZF | kFlagSF | kFlagOF;
        f.context.rflags = flags;
        f.WriteCode({0x0F, 0xC8, 0xC3}); // bswap eax; ret
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0x0000000044332211ULL,
            "32-bit BSWAP did not byte-swap or zero-extend");
        Require(f.context.rflags == flags, "BSWAP changed the flags");
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error) &&
                ins.opcode == GuestOpcode::Bswap && ins.operandCount == 1 &&
                ins.operands[0].kind == OperandKind::Register && ins.operands[0].width == 32,
            "BSWAP did not decode as a 32-bit register operation: " + error);
    }
    {
        Fixture f;
        f.context.SetReg(CpuRegister::Rdi, 0x1122334455667788ULL);
        f.WriteCode({0x48, 0x0F, 0xCF, 0xC3}); // bswap rdi; ret
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rdi) == 0x8877665544332211ULL,
            "64-bit BSWAP did not byte-swap");
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error) &&
                ins.opcode == GuestOpcode::Bswap && ins.operandCount == 1 &&
                ins.operands[0].kind == OperandKind::Register &&
                ins.operands[0].reg == 7 && ins.operands[0].width == 64,
            "BSWAP rdi did not decode as a 64-bit register operation: " + error);
    }
    {
        Fixture f;
        f.context.SetReg(CpuRegister::R8, 0x0102030405060708ULL);
        f.WriteCode({0x49, 0x0F, 0xC8, 0xC3}); // bswap r8; ret
        f.Run();
        Require(f.context.GetReg(CpuRegister::R8) == 0x0807060504030201ULL,
            "BSWAP r8 did not byte-swap");
    }
    {
        Fixture f;
        f.context.SetReg(CpuRegister::Rcx, 0x1122334455667788ULL);
        f.WriteCode({0x0F, 0xC9, 0xC3}); // bswap ecx; ret
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 0x0000000088776655ULL,
            "32-bit BSWAP ecx did not clear the upper half");
    }
}

void WriteF32(CpuContext& c, uint64_t address, float value) {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    Require(c.TryWriteUInt32(address, bits), "could not write float fixture");
}

float ReadF32(CpuContext& c, uint64_t address) {
    uint32_t bits = 0;
    Require(c.TryReadUInt32(address, bits), "could not read float fixture");
    float value = 0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

void WriteU64Imm(std::vector<uint8_t>& code, uint8_t opcode, uint64_t value) {
    code.push_back(0x48);
    code.push_back(opcode);
    for (int i = 0; i < 8; ++i) code.push_back(static_cast<uint8_t>(value >> (i * 8)));
}

void TestBitManipulation() {
    {
        Fixture f;
        f.WriteCode({0x0F,0xB6,0xCA, 0xC3}); // movzx ecx, dl
        f.context.SetReg(CpuRegister::Rdx, 0x1122334455667701ULL);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 1,
                "MOVZX ECX,DL copied bits above the architectural source width");
    }
    {
        Fixture f;
        f.WriteCode({0x48,0x0F,0xB6,0xC2, 0xC3}); // movzx rax, dl
        f.context.SetReg(CpuRegister::Rdx, 0x1122334455667788ULL);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0x88,
                "MOVZX RAX,DL did not truncate to the source byte");
    }
    {
        Fixture f;
        f.WriteCode({0x48,0xB8,0x00,0x01,0,0,0,0,0,0, // mov rax,0x100
                     0x48,0x0F,0xBC,0xC8,             // bsf rcx,rax
                     0xC3});
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 8 &&
                (f.context.rflags & kFlagZF) == 0,
                "BSF did not report the lowest set bit");
    }
    {
        Fixture f;
        f.context.SetReg(CpuRegister::Rdx, 0x55);
        f.WriteCode({0x48,0x31,0xDB, 0x48,0x0F,0xBC,0xD3, 0xC3}); // xor rbx,rbx; bsf rdx,rbx
        f.Run();
        Require((f.context.rflags & kFlagZF) != 0 && f.context.GetReg(CpuRegister::Rdx) == 0x55,
                "BSF zero source did not set ZF or altered the destination");
    }
    {
        Fixture f;
        f.WriteCode({0x48,0xB8,0x00,0x80,0,0,0,0,0,0, // mov rax,0x8000
                     0x48,0x0F,0xBD,0xC8,             // bsr rcx,rax
                     0xC3});
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 15 && (f.context.rflags & kFlagZF) == 0,
                "BSR did not report the highest set bit");
    }
    {
        Fixture f;
        f.context.TryWriteUInt64(kData + 0x300, 0x1000);
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData + 0x300);
        code.insert(code.end(), {0x48,0x0F,0xBC,0x10, 0xC3}); // bsf rdx,[rax]
        f.WriteCode(code);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rdx) == 12,
                "BSF did not read a checked memory source");
    }
    const std::array<std::tuple<std::vector<uint8_t>, uint64_t, uint64_t, bool, std::string>, 4> cases = {{
        {{0x48,0x0F,0xBA,0xE8,0x05}, 0, 0x20, false, "BTS set"},
        {{0x48,0x0F,0xBA,0xE0,0x05}, 0x20, 0x20, true, "BT"},
        {{0x48,0x0F,0xBA,0xF0,0x05}, 0x20, 0, true, "BTR"},
        {{0x48,0x0F,0xBA,0xF8,0x00}, 1, 0, true, "BTC"}
    }};
    for (const auto& [bytes, value, expected, carry, name] : cases) {
        Fixture f;
        f.context.SetReg(CpuRegister::Rax, value);
        std::vector<uint8_t> code = bytes;
        code.push_back(0xC3);
        f.WriteCode(code);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == expected &&
                    (((f.context.rflags & kFlagCF) != 0) == carry),
                std::string(name) + " produced an incorrect result or CF");
    }
    {
        Fixture f;
        f.context.TryWriteUInt64(kData + 0x308, 0);
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData + 0x308);
        code.insert(code.end(), {0x48,0xB9,0x48,0,0,0,0,0,0,0}); // mov rcx,72
        code.insert(code.end(), {0x48,0x0F,0xAB,0x08, 0xC3});     // bts [rax],rcx
        f.WriteCode(code);
        f.Run();
        uint64_t stored = 0;
        Require(f.context.TryReadUInt64(kData + 0x310, stored) && stored == (1ULL << 8) &&
                (f.context.rflags & kFlagCF) == 0,
                "BTS memory bit offset did not address the correct qword/bit");
    }
    {
        Fixture f;
        f.WriteCode({0x48,0xB9,0xF0,0xF0,0,0,0,0,0,0, // mov rcx,0xf0f0
                     0xF3,0x48,0x0F,0xB8,0xC1,          // popcnt rax,rcx
                     0xC3});
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 8 &&
                (f.context.rflags & (kFlagCF|kFlagPF|kFlagSF|kFlagOF|kFlagZF)) == 0,
                "POPCNT produced an incorrect count or flags");
    }
    {
        Fixture f;
        f.WriteCode({0xF3,0x48,0x0F,0xBD,0xC1, 0xC3}); // lzcnt rax,rcx
        f.context.SetReg(CpuRegister::Rcx, 1);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 63 && (f.context.rflags & kFlagCF) == 0,
                "LZCNT did not report the leading-zero count");
    }
    {
        Fixture f;
        f.WriteCode({0xF3,0x48,0x0F,0xBD,0xC1, 0xC3});
        f.context.SetReg(CpuRegister::Rcx, 0);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 64 && (f.context.rflags & kFlagCF) != 0 &&
                (f.context.rflags & kFlagZF) == 0,
                "LZCNT zero source did not set the architectural result/flags");
    }
    {
        Fixture f;
        f.WriteCode({0xF3,0x48,0x0F,0xBC,0xC1, 0xC3}); // tzcnt rax,rcx
        f.context.SetReg(CpuRegister::Rcx, 0x100);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 8 && (f.context.rflags & kFlagCF) == 0,
                "TZCNT did not report the trailing-zero count");
    }
    {
        Fixture f;
        f.WriteCode({0xC4,0x42,0x70,0xF2,0xC0, 0xC3}); // andn r8d,ecx,r8d
        f.context.SetReg(CpuRegister::Rcx, 0xF0);
        f.context.SetReg(CpuRegister::R8, 0x0F);
        f.Run();
        Require(f.context.GetReg(CpuRegister::R8) == 0x0F &&
                    (f.context.rflags & (kFlagZF | kFlagCF | kFlagOF)) == 0,
                "ANDN did not compute ~ecx & r8d or produced incorrect flags");
    }
    {
        Fixture f;
        f.WriteCode({0xC4,0x42,0x70,0xF2,0xC0, 0xC3}); // andn r8d,ecx,r8d
        f.context.SetReg(CpuRegister::Rcx, 0xFFFFFFFF);
        f.context.SetReg(CpuRegister::R8, 0xFFFFFFFF);
        f.Run();
        Require(f.context.GetReg(CpuRegister::R8) == 0 && (f.context.rflags & kFlagZF) != 0,
                "ANDN did not zero-extend its 32-bit result or set ZF");
    }
    {
        Fixture f;
        f.WriteCode({0xC4,0xE2,0xE8,0xF7,0xC1, 0xC3}); // bextr rax,rcx,rdx
        f.context.SetReg(CpuRegister::Rcx, 0xF0F0);
        f.context.SetReg(CpuRegister::Rdx, 0x0404); // start=4, length=4
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0xF &&
                    (f.context.rflags & kFlagCF) == 0 &&
                    (f.context.rflags & kFlagZF) == 0,
                "BEXTR did not extract the requested bit field or set incorrect flags");
    }
    {
        Fixture f;
        f.WriteCode({0xC4,0xE2,0xE8,0xF7,0xC1, 0xC3}); // bextr rax,rcx,rdx
        f.context.SetReg(CpuRegister::Rcx, 0xFFFFFFFFFFFFFFFFULL);
        f.context.SetReg(CpuRegister::Rdx, 0x00000000); // zero length
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0 &&
                    (f.context.rflags & kFlagCF) != 0 &&
                    (f.context.rflags & kFlagZF) != 0,
                "BEXTR zero-length control did not produce the architectural zero result/flags");
    }
    {
        Fixture f;
        f.WriteCode({0xC4,0xE2,0xE8,0xF7,0xC1, 0xC3}); // bextr rax,rcx,rdx
        f.context.SetReg(CpuRegister::Rcx, 0xF000000000000000ULL);
        f.context.SetReg(CpuRegister::Rdx, 0x083C); // start=60, length=8 (truncated)
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0xF &&
                    (f.context.rflags & kFlagCF) == 0,
                "BEXTR truncated field must clear CF and keep the available bits");
    }
}

void TestStringOperations() {
    {
        Fixture f;
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xBE, kData + 0x10);
        WriteU64Imm(code, 0xBF, kData + 0x20);
        WriteU64Imm(code, 0xB9, 0x1234);
        code.insert(code.end(), {0xA4, 0xC3}); // movsb; ret
        f.context.Memory().TryWrite(kData + 0x10, reinterpret_cast<const uint8_t*>("Q"), 1);
        f.WriteCode(code);
        f.Run();
        uint8_t copied = 0;
        Require(f.context.TryReadByte(kData + 0x20, copied) && copied == 'Q' &&
                f.context.GetReg(CpuRegister::Rsi) == kData + 0x11 &&
                f.context.GetReg(CpuRegister::Rdi) == kData + 0x21 &&
                f.context.GetReg(CpuRegister::Rcx) == 0x1234,
                "non-REP MOVSB advanced RCX or produced the wrong pointers");
    }
    {
        Fixture f;
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xBE, kData + 0x40);
        WriteU64Imm(code, 0xBF, kData + 0x100);
        WriteU64Imm(code, 0xB9, 5);
        code.insert(code.end(), {0xF3,0xA4, 0xC3}); // rep movsb; ret
        f.context.Memory().TryWrite(kData + 0x40, reinterpret_cast<const uint8_t*>("Layra"), 5);
        f.WriteCode(code);
        f.Run();
        uint8_t copied[5]{};
        Require(f.context.Memory().TryRead(kData + 0x100, copied, sizeof(copied)) &&
                std::memcmp(copied, "Layra", 5) == 0 &&
                f.context.GetReg(CpuRegister::Rsi) == kData + 0x45 &&
                f.context.GetReg(CpuRegister::Rdi) == kData + 0x105 &&
                f.context.GetReg(CpuRegister::Rcx) == 0,
                "REP MOVSB did not copy the full count or leave the architectural state");
    }
    {
        Fixture f;
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xBE, kData + 0x104);
        WriteU64Imm(code, 0xBF, kData + 0x204);
        WriteU64Imm(code, 0xB9, 5);
        code.insert(code.end(), {0xFD, 0xF3,0xA4, 0xFC, 0xC3}); // std; rep movsb; cld; ret
        f.context.Memory().TryWrite(kData + 0x100, reinterpret_cast<const uint8_t*>("abcde"), 5);
        f.WriteCode(code);
        f.Run();
        uint8_t copied[5]{};
        Require(f.context.Memory().TryRead(kData + 0x200, copied, sizeof(copied)) &&
                std::memcmp(copied, "abcde", 5) == 0 &&
                f.context.GetReg(CpuRegister::Rsi) == kData + 0xFF &&
                f.context.GetReg(CpuRegister::Rdi) == kData + 0x1FF &&
                f.context.GetReg(CpuRegister::Rcx) == 0 &&
                (f.context.rflags & (1ULL << 10)) == 0,
                "DF/REP MOVSB did not decrement pointers or CLD did not clear DF");
    }
    {
        Fixture f;
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xBF, kData + 0x280);
        WriteU64Imm(code, 0xB9, 4);
        WriteU64Imm(code, 0xB8, 0x5A);
        code.insert(code.end(), {0xF3,0xAA, 0xC3}); // rep stosb; ret
        f.WriteCode(code);
        f.Run();
        uint8_t stored[4]{};
        Require(f.context.Memory().TryRead(kData + 0x280, stored, sizeof(stored)) &&
                stored[0] == 0x5A && stored[3] == 0x5A &&
                f.context.GetReg(CpuRegister::Rdi) == kData + 0x284 &&
                f.context.GetReg(CpuRegister::Rcx) == 0,
                "REP STOSB did not fill the destination or update RDI/RCX");
    }
    {
        Fixture f;
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xBE, kData + 0x2C0);
        WriteU64Imm(code, 0xBF, kData + 0x2E0);
        WriteU64Imm(code, 0xB9, 0x77);
        code.insert(code.end(), {0xA5, 0xC3}); // movsd; ret
        f.context.TryWriteUInt32(kData + 0x2C0, 0x11223344);
        f.WriteCode(code);
        f.Run();
        uint32_t copied = 0;
        Require(f.context.TryReadUInt32(kData + 0x2E0, copied) && copied == 0x11223344 &&
                f.context.GetReg(CpuRegister::Rcx) == 0x77,
                "non-REP MOVSD string form conflicted with SSE MOVSD or changed RCX");
    }
    {
        Fixture f;
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xBE, kData + 0x300);
        WriteU64Imm(code, 0xBF, kData + 0x320);
        WriteU64Imm(code, 0xB9, 3);
        code.insert(code.end(), {0x48,0xA5, 0xC3}); // movsq; ret
        f.context.TryWriteUInt64(kData + 0x300, 0x1122334455667788ULL);
        f.WriteCode(code);
        f.Run();
        uint64_t copied = 0;
        Require(f.context.TryReadUInt64(kData + 0x320, copied) && copied == 0x1122334455667788ULL &&
                f.context.GetReg(CpuRegister::Rsi) == kData + 0x308,
                "MOVSQ did not copy one qword or advance RSI by eight");
    }
    {
        Fixture f;
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xBE, kData + 0x10);
        WriteU64Imm(code, 0xBF, kData + 0xFFFF);
        WriteU64Imm(code, 0xB9, 3);
        code.insert(code.end(), {0xF3,0xA4, 0xC3});
        f.context.Memory().TryWrite(kData + 0x10, reinterpret_cast<const uint8_t*>("XYZ"), 3);
        f.WriteCode(code);
        HLE::OrbisGen2Result result{};
        Require(f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result),
                "faulting REP MOVSB did not complete as a guest fault");
        Require(result == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT &&
                f.context.GetReg(CpuRegister::Rdi) == kData + 0x10000 &&
                f.context.GetReg(CpuRegister::Rsi) == kData + 0x11 &&
                f.context.GetReg(CpuRegister::Rcx) == 2,
                "faulting REP MOVSB did not preserve exact partial architectural progress");
    }
    {
        Fixture f;
        constexpr uint64_t kLongData = 0x200000000ULL;
        constexpr uint64_t kLongSize = 0x1000000ULL;
        f.memory->Map(kLongData, kLongSize * 2, 0, nullptr, 0,
            Loader::ProgramHeaderFlags::Read | Loader::ProgramHeaderFlags::Write);
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xBE, kLongData);
        WriteU64Imm(code, 0xBF, kLongData + kLongSize);
        WriteU64Imm(code, 0xB9, kLongSize);
        code.insert(code.end(), {0xF3,0xA4, 0xC3}); // rep movsb; ret
        f.WriteCode(code);
        auto cancellation = std::make_shared<std::atomic_bool>(false);
        std::thread canceller([cancellation] {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            cancellation->store(true, std::memory_order_release);
        });
        CpuExecutionOptions options;
        options.cancellationToken = cancellation;
        HLE::OrbisGen2Result result{};
        const bool completed = f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, options, result);
        canceller.join();
        const uint64_t copied = f.context.GetReg(CpuRegister::Rdi) - (kLongData + kLongSize);
        Require(completed && result == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED &&
                copied > 0 && copied < kLongSize &&
                f.context.GetReg(CpuRegister::Rcx) == kLongSize - copied &&
                f.context.GetReg(CpuRegister::Rsi) == kLongData + copied,
                "REP MOVSB did not observe cooperative cancellation between elements");
    }
}

void TestSimdExtensions() {
    auto FloatBits = [](float value) {
        uint32_t bits = 0; std::memcpy(&bits, &value, sizeof(bits)); return bits;
    };
    {
        Fixture f;
        f.context.SetXmmRegister(1, FloatBits(2.5f), 0xDEADBEEFCAFEBABEULL);
        f.WriteCode({0xF2,0x0F,0x12,0xC1, 0xC3}); // movddup xmm0,xmm1
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        Require(low == FloatBits(2.5f) && high == FloatBits(2.5f),
                "MOVDDUP did not duplicate the low double lane");
    }
    {
        Fixture f;
        const uint64_t value = 0x400C000000000000ULL; // 3.5
        f.context.TryWriteUInt64(kData + 0xFFF8, value);
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData + 0xFFF8);
        code.insert(code.end(), {0xF2,0x0F,0x12,0x00, 0xC3}); // movddup xmm0,[rax]
        f.WriteCode(code);
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        Require(low == value && high == value,
                "MOVDDUP read beyond its 64-bit memory operand at a page boundary");
    }
    {
        Fixture f;
        for (int i = 0; i < 16; ++i) {
            const uint8_t byte = static_cast<uint8_t>(0xA0 + i);
            f.context.Memory().TryWrite(kData + 1 + i, &byte, 1);
        }
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData + 1);
        code.insert(code.end(), {0xF2,0x0F,0xF0,0x00, 0xC3}); // lddqu xmm0,[rax]
        f.WriteCode(code);
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        Require(low == 0xA7A6A5A4A3A2A1A0ULL && high == 0xAFAEADACABAAA9A8ULL,
                "LDDQU did not load the unaligned 128-bit memory operand");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0x0706050403020100ULL, 0x0F0E0D0C0B0A0908ULL);
        f.context.SetXmmRegister(1, 0x0706050403020180ULL, 0x0F0E0D0C0B0A0908ULL);
        f.WriteCode({0x66,0x0F,0x38,0x00,0xC1, 0xC3}); // pshufb xmm0,xmm1
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        Require(low == 0x0706050403020100ULL && high == 0x0F0E0D0C0B0A0908ULL,
                "PSHUFB mask selection or high-bit zeroing was incorrect");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0x0000000300000002ULL, 0x0000000500000004ULL);
        f.context.SetXmmRegister(1, 0x0000000A0000000AULL, 0x0000000A0000000AULL);
        f.WriteCode({0x66,0x0F,0x38,0x40,0xC1, 0xC3}); // pmulld xmm0,xmm1
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        Require(low == 0x0000001E00000014ULL && high == 0x0000003200000028ULL,
                "PMULLD produced an incorrect 32-bit lane product");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0xFFFFFFFB00000001ULL, 0xFFFFFFF700000007ULL);
        f.context.SetXmmRegister(1, 0xFFFFFFFE00000003ULL, 0xFFFFFFF600000004ULL);
        f.WriteCode({0x66,0x0F,0x38,0x39,0xC1, 0xC3}); // pminsd xmm0,xmm1
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        Require(low == 0xFFFFFFFB00000001ULL && high == 0xFFFFFFF600000004ULL,
                "PMINSD did not honor signed 32-bit lane ordering");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0xFFFFFFFB00000001ULL, 0xFFFFFFF700000007ULL);
        f.context.SetXmmRegister(1, 0xFFFFFFFE00000003ULL, 0xFFFFFFF600000004ULL);
        f.WriteCode({0x66,0x0F,0x38,0x3D,0xC1, 0xC3}); // pmaxsd xmm0,xmm1
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        Require(low == 0xFFFFFFFE00000003ULL && high == 0xFFFFFFF700000007ULL,
                "PMAXSD did not honor signed 32-bit lane ordering");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFFFFULL);
        f.context.SetXmmRegister(1, 0, 0);
        f.WriteCode({0x66,0x0F,0x38,0x17,0xC1, 0xC3}); // ptest xmm0,xmm1
        f.Run();
        // PTEST CF is ((~src1) & src2) == 0, so a zero second operand sets
        // both ZF and CF regardless of the first operand.
        Require((f.context.rflags & kFlagZF) != 0 && (f.context.rflags & kFlagCF) != 0,
                "PTEST did not set ZF/CF for a zero AND result");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0x1122334455667788ULL, 0x99AABBCCDDEEFF00ULL);
        f.context.SetXmmRegister(1, 0x1122334455667788ULL, 0x99AABBCCDDEEFF00ULL);
        f.WriteCode({0x66,0x0F,0x38,0x17,0xC1, 0xC3});
        f.Run();
        Require((f.context.rflags & kFlagZF) == 0 && (f.context.rflags & kFlagCF) != 0,
                "PTEST did not clear ZF/set CF for matching operands");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, (uint64_t(FloatBits(-1.2f)) << 32) | FloatBits(1.7f),
                                 (uint64_t(FloatBits(-2.5f)) << 32) | FloatBits(2.5f));
        f.WriteCode({0x66,0x0F,0x3A,0x08,0xC1,0x01, 0xC3}); // roundps xmm0,xmm1,1
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        const float lane0 = [] (uint32_t bits) { float v; std::memcpy(&v, &bits, 4); return v; }(uint32_t(low));
        const float lane1 = [] (uint32_t bits) { float v; std::memcpy(&v, &bits, 4); return v; }(uint32_t(low >> 32));
        const float lane2 = [] (uint32_t bits) { float v; std::memcpy(&v, &bits, 4); return v; }(uint32_t(high));
        const float lane3 = [] (uint32_t bits) { float v; std::memcpy(&v, &bits, 4); return v; }(uint32_t(high >> 32));
        Require(lane0 == 1.0f && lane1 == -2.0f && lane2 == 2.0f && lane3 == -3.0f,
                "ROUNDPS floor control produced incorrect lanes");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0xDEADBEEFCAFEBABEULL, 0x0123456789ABCDEFULL);
        f.context.SetXmmRegister(1, FloatBits(1.5f), 0);
        f.WriteCode({0x66,0x0F,0x3A,0x0A,0xC1,0x00, 0xC3}); // roundss xmm0,xmm1,0
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        float result = 0; const uint32_t resultBits = uint32_t(low);
        std::memcpy(&result, &resultBits, sizeof(result));
        Require(result == 2.0f && high == 0x0123456789ABCDEFULL &&
                (low >> 32) == 0xDEADBEEFULL,
                "ROUNDSS did not preserve the upper 96 bits or round correctly");
    }
    {
        Fixture f;
        const auto doubleBits = [](double value) {
            uint64_t bits = 0;
            std::memcpy(&bits, &value, sizeof(bits));
            return bits;
        };
        f.context.SetXmmRegister(0, 0, 0);
        f.context.SetYmmUpper(0, 0xCCCCCCCCCCCCCCCCULL, 0xDDDDDDDDDDDDDDDDULL);
        f.context.SetXmmRegister(1, doubleBits(1.9), doubleBits(-1.9));
        f.WriteCode({0x66,0x0F,0x3A,0x09,0xC1,0x01, 0xC3}); // roundpd xmm0,xmm1,1
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == doubleBits(1.0) && high == doubleBits(-2.0),
                "ROUNDPD floor control produced incorrect lanes");
        Require(upperLow == 0xCCCCCCCCCCCCCCCCULL && upperHigh == 0xDDDDDDDDDDDDDDDDULL,
                "legacy ROUNDPD changed the upper YMM half");
    }
}

void SetXmmBytes(CpuContext& context, uint8_t reg, const std::array<uint8_t, 16>& bytes) {
    uint64_t low = 0, high = 0;
    std::memcpy(&low, bytes.data(), 8);
    std::memcpy(&high, bytes.data() + 8, 8);
    context.SetXmmRegister(reg, low, high);
}

std::array<uint8_t, 16> GetXmmBytes(CpuContext& context, uint8_t reg) {
    uint64_t low = 0, high = 0;
    context.GetXmmRegister(reg, low, high);
    std::array<uint8_t, 16> bytes{};
    std::memcpy(bytes.data(), &low, 8);
    std::memcpy(bytes.data() + 8, &high, 8);
    return bytes;
}

bool HostSupportsAvx2();

void TestSseExt() {
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0x4040000040000000ULL, 0x4100000040800000ULL); // 2,3,4,8
        f.context.SetXmmRegister(1, 0x41A0000041200000ULL, 0x4220000041F00000ULL); // 10,20,30,40
        f.WriteCode({0xF2,0x0F,0xD0,0xC1, 0xC3}); // addsubps xmm0,xmm1
        f.Run();
        const auto bytes = GetXmmBytes(f.context, 0);
        float lanes[4]{};
        std::memcpy(lanes, bytes.data(), sizeof(lanes));
        Require(lanes[0] == -8.0f && lanes[1] == 23.0f && lanes[2] == -26.0f && lanes[3] == 48.0f,
                "ADDSUBPS alternated subtract/add lanes incorrectly");
    }
    {
        Fixture f;
        const std::array<uint8_t, 16> source{0xFF, 0x80, 0x00, 0x7F, 1, 2, 3, 4,
                                             5, 6, 7, 8, 9, 10, 11, 12};
        SetXmmBytes(f.context, 1, source);
        f.WriteCode({0x66,0x0F,0x38,0x1C,0xC1, 0xC3}); // pabsb xmm0,xmm1
        f.Run();
        const auto bytes = GetXmmBytes(f.context, 0);
        Require(bytes[0] == 1 && bytes[1] == 128 && bytes[2] == 0 && bytes[3] == 127,
                "PABSB did not produce unsigned magnitudes");
    }
    {
        Fixture f;
        std::array<uint8_t, 16> a{}, b{};
        for (uint8_t i = 0; i < 16; ++i) { a[i] = i; b[i] = static_cast<uint8_t>(16 + i); }
        SetXmmBytes(f.context, 0, a);
        SetXmmBytes(f.context, 1, b);
        f.WriteCode({0x66,0x0F,0x3A,0x0F,0xC1,0x08, 0xC3}); // palignr xmm0,xmm1,8
        f.Run();
        const auto bytes = GetXmmBytes(f.context, 0);
        Require(bytes[0] == 24 && bytes[7] == 31 && bytes[8] == 0 && bytes[15] == 7,
                "PALIGNR concatenation direction or shift count was incorrect");
    }
    {
        Fixture f;
        const std::array<uint8_t, 16> a{2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17};
        const std::array<uint8_t, 16> b{0xFF, 2, 0xFE, 4, 3, 0xFC, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14};
        SetXmmBytes(f.context, 0, a);
        SetXmmBytes(f.context, 1, b);
        f.WriteCode({0x66,0x0F,0x38,0x04,0xC1, 0xC3}); // pmaddubsw xmm0,xmm1
        f.Run();
        const auto bytes = GetXmmBytes(f.context, 0);
        int16_t pair = 0; std::memcpy(&pair, bytes.data(), 2);
        Require(pair == 4, "PMADDUBSW pair accumulation or saturation was incorrect");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0x00011170FFFFFFFFULL, 0x0000000600000005ULL);
        f.context.SetXmmRegister(1, 0x0000000800000007ULL, 0x0000000A00000009ULL);
        f.WriteCode({0x66,0x0F,0x38,0x2B,0xC1, 0xC3}); // packusdw xmm0,xmm1
        f.Run();
        const auto bytes = GetXmmBytes(f.context, 0);
        uint16_t words[8]{}; std::memcpy(words, bytes.data(), sizeof(words));
        Require(words[0] == 0 && words[1] == 0xFFFF && words[2] == 5 && words[3] == 6 &&
                words[4] == 7 && words[7] == 10,
                "PACKUSDW saturation or source order was incorrect");
    }
    {
        Fixture f;
        const std::array<uint8_t, 16> source{0xFF, 0xFE, 3, 4, 5, 6, 7, 8,
                                             9, 10, 11, 12, 13, 14, 15, 16};
        SetXmmBytes(f.context, 1, source);
        f.WriteCode({0x66,0x0F,0x38,0x20,0xC1, 0xC3}); // pmovsxbw xmm0,xmm1
        f.Run();
        const auto bytes = GetXmmBytes(f.context, 0);
        int16_t words[8]{}; std::memcpy(words, bytes.data(), sizeof(words));
        Require(words[0] == -1 && words[1] == -2 && words[2] == 3 && words[7] == 8,
                "PMOVSXBW sign extension was incorrect");
    }
    if (HostSupportsAvx2()) {
        {
            Fixture f;
            const std::array<uint8_t, 16> source{0xFF, 0xFE, 3, 4, 5, 6, 7, 8,
                                                 9, 10, 11, 12, 13, 14, 15, 16};
            SetXmmBytes(f.context, 1, source);
            // vpmovsxbw xmm0, xmm1 (VEX.128.66.0F38.0 20 /r)
            f.WriteCode({0xC4,0xE2,0x79,0x20,0xC1, 0xC3});
            f.Run();
            const auto bytes = GetXmmBytes(f.context, 0);
            int16_t words[8]{}; std::memcpy(words, bytes.data(), sizeof(words));
            Require(words[0] == -1 && words[1] == -2 && words[2] == 3 && words[7] == 8,
                    "VEX PMOVSXBW sign extension was incorrect");
        }
        {
            Fixture f;
            const std::array<uint8_t, 16> source{0xFF, 0xFE, 3, 4, 5, 6, 7, 8,
                                                 9, 10, 11, 12, 13, 14, 15, 0xF0};
            SetXmmBytes(f.context, 1, source);
            // vpmovsxbw ymm0, xmm1 (VEX.256.66.0F38.0 20 /r)
            f.WriteCode({0xC4,0xE2,0x7D,0x20,0xC1, 0xC3});
            f.Run();
            uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
            f.context.GetXmmRegister(0, low, high);
            f.context.GetYmmUpper(0, upperLow, upperHigh);
            int16_t words[16]{};
            std::memcpy(words, &low, 8);
            std::memcpy(words + 4, &high, 8);
            std::memcpy(words + 8, &upperLow, 8);
            std::memcpy(words + 12, &upperHigh, 8);
            Require(words[0] == -1 && words[1] == -2 && words[2] == 3 && words[7] == 8 &&
                    words[8] == 9 && words[15] == -16,
                    "VEX.256 VPMOVSXBW sign extension was incorrect");
        }
        {
            Fixture f;
            f.context.SetXmmRegister(1, 0x1122334455667788ULL, 0x99AABBCCDDEEFF00ULL);
            // vpbroadcastq xmm0, xmm1 (VEX.128.66.0F38.0 59 /r)
            f.WriteCode({0xC4,0xE2,0x79,0x59,0xC1, 0xC3});
            f.Run();
            uint64_t low = 0, high = 0;
            f.context.GetXmmRegister(0, low, high);
            Require(low == 0x1122334455667788ULL &&
                        high == 0x1122334455667788ULL,
                    "VEX VPBROADCASTQ did not replicate the low quadword");
        }
    }
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0x4080000040000000ULL, 0x4100000040800000ULL);
        f.context.SetXmmRegister(1, 0xC1A00000C1200000ULL, 0xC2200000C1F00000ULL);
        f.WriteCode({0x66,0x0F,0x3A,0x0C,0xC1,0x0A, 0xC3}); // blendps xmm0,xmm1,0xa
        f.Run();
        const auto bytes = GetXmmBytes(f.context, 0);
        float lanes[4]{}; std::memcpy(lanes, bytes.data(), sizeof(lanes));
        Require(lanes[0] == 2.0f && lanes[1] == -20.0f && lanes[2] == 4.0f && lanes[3] == -40.0f,
                "BLENDPS immediate lane selection was incorrect");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0x400000003F800000ULL, 0x4080000040400000ULL);
        f.context.SetXmmRegister(1, 0x3F8000003F800000ULL, 0x3F8000003F800000ULL);
        f.WriteCode({0x66,0x0F,0x3A,0x40,0xC1,0xFF, 0xC3}); // dpps xmm0,xmm1,0xff
        f.Run();
        const auto bytes = GetXmmBytes(f.context, 0);
        float lanes[4]{}; std::memcpy(lanes, bytes.data(), sizeof(lanes));
        Require(lanes[0] == 10.0f && lanes[1] == 10.0f && lanes[2] == 10.0f && lanes[3] == 10.0f,
                "DPPS dot product or output broadcast was incorrect");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0x4080000040000000ULL, 0x4100000040800000ULL);
        f.context.SetXmmRegister(1, 0x4140000041200000ULL, 0x41F0000041A00000ULL); // 10,12,20,30
        f.WriteCode({0x66,0x0F,0x3A,0x21,0xC1,0x90, 0xC3}); // insertps xmm0,xmm1,0x90
        f.Run();
        const auto bytes = GetXmmBytes(f.context, 0);
        float lanes[4]{}; std::memcpy(lanes, bytes.data(), sizeof(lanes));
        Require(lanes[0] == 2.0f && lanes[1] == 20.0f && lanes[2] == 4.0f && lanes[3] == 8.0f,
                "INSERTPS source/destination lane control was incorrect");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0x4080000040000000ULL, 0x4100000040800000ULL); // 2,4,8,10
        const uint32_t pattern = 0xDEADBEEF;
        Require(f.context.TryWriteUInt32(kData + 0xFFFC, pattern),
                "INSERTPS page-end fixture was not writable");
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData + 0xFFFC);
        code.insert(code.end(), {0x66,0x0F,0x3A,0x21,0x00,0xF0, 0xC3}); // insertps xmm0,[rax],0xf0
        f.WriteCode(code);
        f.Run();
        const auto bytes = GetXmmBytes(f.context, 0);
        uint32_t lanes[4]{};
        std::memcpy(lanes, bytes.data(), sizeof(lanes));
        Require(lanes[0] == 0x40000000u && lanes[1] == 0x40800000u &&
                lanes[2] == 0x40800000u && lanes[3] == pattern,
                "INSERTPS memory source over-read the page or applied the ignored source lane");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0x4080000040000000ULL, 0x4100000040800000ULL);
        f.context.SetXmmRegister(1, 0x4140000041200000ULL, 0x41F0000041A00000ULL);
        f.WriteCode({0x66,0x0F,0x3A,0x21,0xC1,0x0F, 0xC3}); // insertps xmm0,xmm1,0x0f
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        Require(low == 0 && high == 0,
                "INSERTPS all-bit zero mask did not clear every destination lane");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, 0x0000000200000001ULL, 0x0000000400000003ULL);
        f.WriteCode({0xC4,0xE3,0x79,0x17,0xC8,0x02, 0xC3}); // vextractps eax,xmm1,2
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 3,
                "VEXTRACTPS did not extract the selected lane into the GPR");
    }
    {
        Fixture f;
        const std::array<uint8_t, 16> source{0xAA, 0xBB, 0xCC, 0xDD, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
        SetXmmBytes(f.context, 0, source);
        f.context.SetReg(CpuRegister::Rax, 0x1122334455667788ULL);
        f.WriteCode({0x66,0x0F,0x3A,0x14,0xC0,0x02, 0xC3}); // pextrb eax,xmm0,2
        f.Run();
        Require((f.context.GetReg(CpuRegister::Rax) & 0xFF) == 0xCC,
                "PEXTRB did not extract the requested byte lane");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0x0706050403020100ULL, 0x0F0E0D0C0B0A0908ULL);
        f.context.SetReg(CpuRegister::Rax, 0x99);
        f.WriteCode({0x66,0x0F,0x3A,0x20,0xC0,0x05, 0xC3}); // pinsrb xmm0,eax,5
        f.Run();
        const auto bytes = GetXmmBytes(f.context, 0);
        Require(bytes[5] == 0x99 && bytes[4] == 0x04 && bytes[6] == 0x06,
                "PINSRB did not replace one byte lane");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0x0000000300000002ULL, 0x0000000500000004ULL);
        f.context.SetXmmRegister(1, 0xFFFFFFFB00000001ULL, 0xFFFFFFF700000007ULL);
        f.WriteCode({0x66,0x0F,0x38,0x3B,0xC1, 0xC3}); // pminud xmm0,xmm1
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        Require(low == 0x0000000300000001ULL && high == 0x0000000500000004ULL,
                "PMINUD did not use unsigned 32-bit ordering");
    }
}

void TestAvx2() {
    if (!HostSupportsAvx2()) {
        std::cout << "SKIP: AVX2 recompiler vectors need an AVX2 host\n";
        return;
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, 0x0000000100000000ULL, 0x0000000300000002ULL);
        f.context.SetYmmUpper(1, 0x0000000500000004ULL, 0x0000000700000006ULL);
        f.context.SetXmmRegister(2, 0x0000000A0000000AULL, 0x0000000A0000000AULL);
        f.context.SetYmmUpper(2, 0x0000000A0000000AULL, 0x0000000A0000000AULL);
        f.WriteCode({0xC4,0xE2,0x75,0x47,0xC2, 0xC3}); // vpsllvd ymm0,ymm1,ymm2
        f.Run();
        uint64_t d0 = 0, d1 = 0, d2 = 0, d3 = 0;
        f.context.GetXmmRegister(0, d0, d1);
        f.context.GetYmmUpper(0, d2, d3);
        Require(d0 == 0x000000140000000AULL && d2 == 0x00000140000000A0ULL &&
                d3 == 0x0000050000000280ULL,
                "VPSLLVD per-lane variable shifts were incorrect");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, 0x0000000300000002ULL, 0x0000000100000000ULL);
        f.context.SetYmmUpper(1, 0x0000000700000006ULL, 0x0000000500000004ULL);
        f.context.SetXmmRegister(2, 0x0000004400000043ULL, 0x0000004600000045ULL);
        f.context.SetYmmUpper(2, 0x0000004800000047ULL, 0x0000004A00000049ULL);
        f.WriteCode({0xC4,0xE2,0x75,0x36,0xC2, 0xC3}); // vpermd ymm0,ymm1,ymm2
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == 0x0000004600000045ULL && high == 0x0000004400000043ULL &&
                upperLow == 0x0000004A00000049ULL && upperHigh == 0x0000004800000047ULL,
                "VPERMD index selection was incorrect");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, 0x0000000200000002ULL, 0x0000000200000002ULL);
        f.context.SetYmmUpper(1, 0x0000000200000002ULL, 0x0000000200000002ULL);
        f.context.SetXmmRegister(2, 0x0000000400000003ULL, 0x0000000600000005ULL);
        f.context.SetYmmUpper(2, 0x0000000800000007ULL, 0x0000000A00000009ULL);
        f.WriteCode({0xC4,0xE3,0x75,0x02,0xC2,0xAA, 0xC3}); // vpblendd ymm0,ymm1,ymm2,0xaa
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == 0x0000000400000002ULL && high == 0x0000000600000002ULL &&
                upperLow == 0x0000000800000002ULL && upperHigh == 0x0000000A00000002ULL,
                "VPBLENDD immediate lane selection was incorrect");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, 0x1122334455667788ULL, 0x99AABBCCDDEEFF00ULL);
        f.context.SetYmmUpper(1, 1, 2);
        f.context.SetXmmRegister(2, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        f.WriteCode({0xC4,0xE3,0x75,0x38,0xC2,0x01, 0xC3}); // vinserti128 ymm0,ymm1,xmm2,1
        f.Run();
        uint64_t upperLow = 0, upperHigh = 0;
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(upperLow == 0xAAAAAAAAAAAAAAAAULL && upperHigh == 0xBBBBBBBBBBBBBBBBULL,
                "VINSERTI128 did not replace the selected 128-bit lane");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, 0x1111111122222222ULL, 0x3333333344444444ULL);
        f.context.SetYmmUpper(1, 0x5555555566666666ULL, 0x7777777788888888ULL);
        f.context.SetXmmRegister(2, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        f.context.SetYmmUpper(2, 0xCCCCCCCCCCCCCCCCULL, 0xDDDDDDDDDDDDDDDDULL);
        f.WriteCode({0xC4,0xE3,0x75,0x46,0xC2,0x21, 0xC3}); // vperm2i128 ymm0,ymm1,ymm2,0x21
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == 0x5555555566666666ULL && high == 0x7777777788888888ULL &&
                upperLow == 0xAAAAAAAAAAAAAAAAULL && upperHigh == 0xBBBBBBBBBBBBBBBBULL,
                "VPERM2I128 lane selection was incorrect");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, 0x4000000000000000ULL, 0x0000000000000000ULL);
        f.WriteCode({0xC4,0xE2,0x7D,0x19,0xC1, 0xC3}); // vbroadcastsd ymm0,xmm1
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == 0x4000000000000000ULL && high == 0x4000000000000000ULL &&
                upperLow == 0x4000000000000000ULL && upperHigh == 0x4000000000000000ULL,
                "VBROADCASTSD did not replicate the low double lane");
    }
}

bool HostSupportsAvx() {
    return asmjit::CpuInfo::host().has_feature(asmjit::CpuFeatures::X86::kAVX);
}

bool HostSupportsAvx2() {
    return asmjit::CpuInfo::host().has_feature(asmjit::CpuFeatures::X86::kAVX2);
}

void TestGuestThreads() {
    Fixture f;
    auto registry = std::make_shared<HLE::ModuleManager>();
    Libs::Kernel::KernelExports::RegisterExports(*registry);
    const uint64_t mutexAddress = kData + 0x400;
    const uint64_t counterAddress = kData + 0x500;
    const uint64_t structBase = kData + 0x600;
    HLE::ExportedFunction mutexInit;
    Require(registry->TryGetExportByName("pthread_mutex_init", mutexInit),
            "pthread_mutex_init export was not registered");
    f.context.SetReg(CpuRegister::Rdi, mutexAddress);
    mutexInit.handler(f.context);
    Require(f.context.GetReg(CpuRegister::Rax) == 0 && f.context.TryWriteUInt64(counterAddress, 0),
            "guest thread test mutex or counter initialization failed");
    for (int i = 0; i < 4; ++i) {
        Require(f.context.TryWriteUInt64(structBase + i * 0x20, mutexAddress) &&
                f.context.TryWriteUInt64(structBase + i * 0x20 + 8, counterAddress),
                "could not initialize guest thread argument structures");
    }

    const uint64_t stubLock = kCode + 0x8000;
    const uint64_t stubUnlock = kCode + 0x8100;
    const uint64_t stubSelf = kCode + 0x8200;
    const uint64_t slotLock = kCode + 0x200;
    const uint64_t slotUnlock = kCode + 0x208;
    const uint64_t slotSelf = kCode + 0x210;
    const uint8_t stubCode[] = {0x0F, 0x0B, 0xC3};
    Require(f.memory->TryWrite(stubLock, stubCode, sizeof(stubCode)) &&
            f.memory->TryWrite(stubUnlock, stubCode, sizeof(stubCode)) &&
            f.memory->TryWrite(stubSelf, stubCode, sizeof(stubCode)),
            "could not write guest thread HLE stubs");
    Require(f.context.TryWriteUInt64(slotLock, stubLock) &&
            f.context.TryWriteUInt64(slotUnlock, stubUnlock) &&
            f.context.TryWriteUInt64(slotSelf, stubSelf),
            "could not write guest thread HLE slots");

    const uint64_t threadEntry = kCode + 0x1000;
    auto appendCall = [&](std::vector<uint8_t>& code, uint64_t slot) {
        const uint64_t next = threadEntry + code.size() + 6;
        const int64_t displacement = static_cast<int64_t>(slot) - static_cast<int64_t>(next);
        Require(displacement >= INT32_MIN && displacement <= INT32_MAX,
                "guest thread HLE call displacement is out of range");
        const int32_t relative = static_cast<int32_t>(displacement);
        code.insert(code.end(), {0xFF,0x15,
            static_cast<uint8_t>(relative & 0xFF),
            static_cast<uint8_t>((relative >> 8) & 0xFF),
            static_cast<uint8_t>((relative >> 16) & 0xFF),
            static_cast<uint8_t>((relative >> 24) & 0xFF)});
    };
    std::vector<uint8_t> threadCode = {
        0x53,                         // push rbx
        0x48,0x89,0xFB,               // mov rbx,rdi
        0x48,0x8B,0x3B                // mov rdi,[rbx] (mutex handle address)
    };
    appendCall(threadCode, slotLock);
    threadCode.insert(threadCode.end(), {
        0x48,0x8B,0x7B,0x08,          // mov rdi,[rbx+8] (counter address)
        0x48,0x8B,0x07,               // mov rax,[rdi]
        0x48,0x83,0xC0,0x01,          // add rax,1
        0x48,0x89,0x07,               // mov [rdi],rax
        0x48,0x8B,0x3B                // mov rdi,[rbx] (mutex handle address)
    });
    appendCall(threadCode, slotUnlock);
    appendCall(threadCode, slotSelf);
    threadCode.insert(threadCode.end(), {
        0x48,0x89,0x43,0x10,          // mov [rbx+0x10],rax (pthread_self value)
        0x31,0xC0,                    // xor eax,eax
        0x5B,                         // pop rbx
        0xC3                          // ret
    });
    f.WriteCode(threadCode, threadEntry);

    std::unordered_map<uint64_t, std::string> imports;
    for (const auto& exportInfo : registry->Exports()) {
        if (exportInfo.name == "pthread_mutex_lock") imports[stubLock] = exportInfo.nid;
        else if (exportInfo.name == "pthread_mutex_unlock") imports[stubUnlock] = exportInfo.nid;
        else if (exportInfo.name == "pthread_self") imports[stubSelf] = exportInfo.nid;
    }
    Require(imports.size() == 3, "guest thread test did not resolve all required imports");

    auto scheduler = std::make_shared<HLE::GuestThreadScheduler>(
        f.memory, registry, nullptr, Generation::Gen5, imports,
        std::unordered_map<std::string, uint64_t>{}, nullptr);
    HLE::GuestThreadExecution::SetScheduler(scheduler);
    const uint64_t mainHandle = scheduler->RegisterMainThread(&f.context);
    HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(mainHandle);
    std::vector<uint64_t> handles;
    for (int i = 0; i < 4; ++i) {
        HLE::GuestThreadStartRequest request;
        request.threadHandle = scheduler->AllocateThreadHandle();
        request.entryPoint = threadEntry;
        request.argument = structBase + i * 0x20;
        request.name = "worker-" + std::to_string(i);
        std::string error;
        Require(scheduler->TryStartThread(f.context, request, error),
                "guest thread start failed: " + error);
        handles.push_back(request.threadHandle);
    }
    std::unordered_set<uint64_t> threadIds;
    for (int i = 0; i < 4; ++i) {
        uint64_t returnValue = 0;
        std::string error;
        Require(scheduler->TryJoinThread(f.context, handles[i], returnValue, error),
                "guest thread join failed: " + error);
        uint64_t threadId = 0;
        Require(returnValue == 0 && f.context.TryReadUInt64(structBase + i * 0x20 + 0x10, threadId) &&
                threadId != 0 && threadIds.insert(threadId).second,
                "guest thread did not return cleanly or expose a distinct pthread_self identity");
    }
    uint64_t counter = 0;
    Require(f.context.TryReadUInt64(counterAddress, counter) && counter == 4,
            "mutex-protected guest counter did not observe all worker increments");
    const auto snapshots = scheduler->SnapshotThreads();
    Require(snapshots.size() >= 5, "guest thread scheduler snapshot omitted live threads");
    HLE::GuestThreadExecution::SetScheduler(nullptr);
    scheduler.reset();
    HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(0);
}

void TestPthreadMutexObjectModel() {
    auto memory = std::make_shared<NativeVirtualMemory>();
    constexpr uint64_t kScratch = 0x0000600000000000ULL;
    memory->Map(kScratch, 0x1000, 0, nullptr, 0,
        Loader::ProgramHeaderFlags::Read | Loader::ProgramHeaderFlags::Write);
    HLE::ModuleManager registry;
    Libs::Kernel::KernelExports::RegisterExports(registry);
    auto findExport = [&](const char* name) {
        HLE::ExportedFunction function;
        Require(registry.TryGetExportByName(name, function),
            std::string("missing mutex export ") + name);
        return function;
    };
    HLE::ExportedFunction mutexInit = findExport("pthread_mutex_init");
    HLE::ExportedFunction mutexDestroy = findExport("pthread_mutex_destroy");
    HLE::ExportedFunction mutexLock = findExport("pthread_mutex_lock");
    HLE::ExportedFunction mutexTrylock = findExport("pthread_mutex_trylock");
    HLE::ExportedFunction mutexUnlock = findExport("pthread_mutex_unlock");
    HLE::CpuContext context(*memory, Generation::Gen5);
    auto invoke = [&](const HLE::ExportedFunction& function, uint64_t address) {
        context.SetReg(CpuRegister::Rdi, address);
        (void)function.handler(context);
        return context.GetReg(CpuRegister::Rax);
    };
    const uint64_t notFound = static_cast<uint64_t>(static_cast<int64_t>(
        HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND));
    const uint64_t busy = static_cast<uint64_t>(static_cast<int64_t>(
        HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_BUSY));
    const uint64_t memoryFault = static_cast<uint64_t>(static_cast<int64_t>(
        HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT));

    const uint64_t storage1 = kScratch + 0x100;
    const uint64_t storage2 = kScratch + 0x120;
    const uint64_t zeroStorage = kScratch + 0x140;
    const uint64_t magicStorage = kScratch + 0x148;
    Require(invoke(mutexInit, storage1) == 0, "mutex init failed");
    uint64_t object1 = 0;
    Require(memory->TryRead(storage1, reinterpret_cast<uint8_t*>(&object1), sizeof(object1)),
        "mutex storage was not readable");
    Require(object1 != 0 && object1 != storage1,
        "mutex init did not store a distinct guest pointer");
    uint64_t objectWord = 0;
    uint32_t laneWord = 0;
    Require(memory->TryRead(object1, reinterpret_cast<uint8_t*>(&objectWord), sizeof(objectWord)) &&
            objectWord == 0 &&
            memory->TryRead(object1 + 0x20, reinterpret_cast<uint8_t*>(&laneWord), sizeof(laneWord)) &&
            laneWord == 0,
        "mutex object was not zeroed guest memory");
    const uint32_t marker = 0x100;
    uint32_t tail = 0;
    Require(memory->TryWrite(object1 + 0x20, reinterpret_cast<const uint8_t*>(&marker), sizeof(marker)) &&
            memory->TryRead(object1 + 0x20, reinterpret_cast<uint8_t*>(&laneWord), sizeof(laneWord)) &&
            laneWord == marker &&
            memory->TryRead(object1 + 0x3C, reinterpret_cast<uint8_t*>(&tail), sizeof(tail)),
        "mutex object at +0x20 was not readable/writable guest memory of at least 0x40 bytes");

    Require(invoke(mutexLock, storage1) == 0, "mutex lock via pointer failed");
    std::atomic<uint64_t> contenderResult{0};
    std::thread contender([&] {
        HLE::CpuContext other(*memory, Generation::Gen5);
        other.SetReg(CpuRegister::Rdi, storage1);
        (void)mutexTrylock.handler(other);
        contenderResult.store(other.GetReg(CpuRegister::Rax), std::memory_order_release);
    });
    contender.join();
    Require(contenderResult.load(std::memory_order_acquire) == busy,
        "mutex trylock via pointer did not report busy while locked");
    Require(invoke(mutexUnlock, storage1) == 0, "mutex unlock via pointer failed");
    Require(invoke(mutexTrylock, storage1) == 0, "mutex trylock via pointer failed");
    Require(invoke(mutexUnlock, storage1) == 0, "mutex unlock after trylock failed");

    Require(invoke(mutexInit, storage2) == 0, "second mutex init failed");
    uint64_t object2 = 0;
    Require(memory->TryRead(storage2, reinterpret_cast<uint8_t*>(&object2), sizeof(object2)) &&
            object2 != 0 && object2 != object1,
        "two mutexes did not get distinct guest objects");
    Require(invoke(mutexDestroy, storage1) == 0, "mutex destroy failed");
    Require(invoke(mutexLock, storage1) == notFound,
        "lock after destroy did not return the documented not-found error");
    const uint64_t zeroWord = 0;
    Require(memory->TryWrite(zeroStorage, reinterpret_cast<const uint8_t*>(&zeroWord), sizeof(zeroWord)),
        "zero-initialized mutex storage was not writable");
    Require(invoke(mutexLock, zeroStorage) == 0,
        "lock on zero-initialized mutex did not lazily initialize it");
    uint64_t zeroObject = 0;
    Require(memory->TryRead(zeroStorage, reinterpret_cast<uint8_t*>(&zeroObject), sizeof(zeroObject)) &&
            zeroObject != 0 && zeroObject != zeroStorage &&
            zeroObject != object1 && zeroObject != object2,
        "lazy mutex lock did not store a distinct guest mutex pointer");
    uint64_t zeroObjectWord = 0;
    Require(memory->TryRead(zeroObject, reinterpret_cast<uint8_t*>(&zeroObjectWord), sizeof(zeroObjectWord)) &&
            zeroObjectWord == 0,
        "lazy mutex object was not zeroed guest memory");
    std::atomic<uint64_t> lazyContenderResult{0};
    std::thread lazyContender([&] {
        HLE::CpuContext other(*memory, Generation::Gen5);
        other.SetReg(CpuRegister::Rdi, zeroStorage);
        (void)mutexTrylock.handler(other);
        lazyContenderResult.store(other.GetReg(CpuRegister::Rax), std::memory_order_release);
    });
    lazyContender.join();
    Require(lazyContenderResult.load(std::memory_order_acquire) == busy,
        "lazy mutex trylock did not report busy while locked");
    Require(invoke(mutexUnlock, zeroStorage) == 0,
        "unlock after lazy mutex lock failed");
    Require(invoke(mutexTrylock, zeroStorage) == 0,
        "trylock after lazy mutex unlock failed");
    Require(invoke(mutexUnlock, zeroStorage) == 0,
        "unlock after lazy mutex trylock failed");
    const uint64_t magic = 0x4D757465784D7574ULL;
    Require(memory->TryWrite(magicStorage, reinterpret_cast<const uint8_t*>(&magic), sizeof(magic)),
        "magic mutex storage was not writable");
    Require(invoke(mutexLock, magicStorage) == notFound,
        "lock on magic-initialized mutex did not return the documented not-found error");
    Require(invoke(mutexLock, kScratch + 0x2000) == memoryFault,
        "lock on unreadable mutex storage did not return memory fault");
}

void TestPthreadCondObjectModel() {
    auto memory = std::make_shared<NativeVirtualMemory>();
    constexpr uint64_t kScratch = 0x0000600000000000ULL;
    memory->Map(kScratch, 0x1000, 0, nullptr, 0,
        Loader::ProgramHeaderFlags::Read | Loader::ProgramHeaderFlags::Write);
    HLE::ModuleManager registry;
    Libs::Kernel::KernelExports::RegisterExports(registry);
    auto findExport = [&](const char* name) {
        HLE::ExportedFunction function;
        Require(registry.TryGetExportByName(name, function),
            std::string("missing condition export ") + name);
        return function;
    };
    HLE::ExportedFunction condInit = findExport("pthread_cond_init");
    HLE::ExportedFunction condDestroy = findExport("pthread_cond_destroy");
    HLE::ExportedFunction condWait = findExport("pthread_cond_wait");
    HLE::ExportedFunction condSignal = findExport("pthread_cond_signal");
    HLE::ExportedFunction condBroadcast = findExport("pthread_cond_broadcast");
    HLE::ExportedFunction mutexLock = findExport("pthread_mutex_lock");
    HLE::ExportedFunction mutexUnlock = findExport("pthread_mutex_unlock");
    auto token = std::make_shared<std::atomic_bool>(false);
    HLE::CpuContext context(*memory, Generation::Gen5, token);
    auto invoke = [&](const HLE::ExportedFunction& function, uint64_t address,
                      uint64_t second = 0) {
        context.SetReg(CpuRegister::Rdi, address);
        context.SetReg(CpuRegister::Rsi, second);
        (void)function.handler(context);
        return context.GetReg(CpuRegister::Rax);
    };
    const uint64_t notFound = static_cast<uint64_t>(static_cast<int64_t>(
        HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND));
    const uint64_t memoryFault = static_cast<uint64_t>(static_cast<int64_t>(
        HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT));
    const uint64_t invalidArgument = static_cast<uint64_t>(static_cast<int64_t>(
        HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT));
    const uint64_t canceled = static_cast<uint64_t>(static_cast<int64_t>(
        HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED));

    const uint64_t storage1 = kScratch + 0x100;
    const uint64_t storage2 = kScratch + 0x120;
    const uint64_t zeroBroadcast = kScratch + 0x140;
    const uint64_t zeroSignal = kScratch + 0x148;
    const uint64_t zeroWait = kScratch + 0x150;
    const uint64_t mutexStorage = kScratch + 0x180;
    const uint64_t magicStorage = kScratch + 0x1A0;
    Require(invoke(condInit, storage1) == 0, "cond init failed");
    uint64_t object1 = 0;
    Require(memory->TryRead(storage1, reinterpret_cast<uint8_t*>(&object1), sizeof(object1)),
        "cond storage was not readable");
    Require(object1 != 0 && object1 != storage1,
        "cond init did not store a distinct guest pointer");
    uint64_t objectWord = 0;
    uint32_t laneWord = 0;
    uint32_t tailWord = 0;
    Require(memory->TryRead(object1, reinterpret_cast<uint8_t*>(&objectWord), sizeof(objectWord)) &&
            objectWord == 0 &&
            memory->TryRead(object1 + 0x20, reinterpret_cast<uint8_t*>(&laneWord), sizeof(laneWord)) &&
            laneWord == 0 &&
            memory->TryRead(object1 + 0x3C, reinterpret_cast<uint8_t*>(&tailWord), sizeof(tailWord)) &&
            tailWord == 0,
        "cond object was not zeroed guest memory of at least 0x40 bytes");
    const uint32_t marker = 0x200;
    Require(memory->TryWrite(object1 + 0x20, reinterpret_cast<const uint8_t*>(&marker), sizeof(marker)) &&
            memory->TryRead(object1 + 0x20, reinterpret_cast<uint8_t*>(&laneWord), sizeof(laneWord)) &&
            laneWord == marker &&
            memory->TryRead(object1 + 0x3C, reinterpret_cast<uint8_t*>(&tailWord), sizeof(tailWord)),
        "cond object at +0x20 was not readable/writable guest memory of at least 0x40 bytes");

    Require(invoke(condInit, storage2) == 0, "second cond init failed");
    uint64_t object2 = 0;
    Require(memory->TryRead(storage2, reinterpret_cast<uint8_t*>(&object2), sizeof(object2)) &&
            object2 != 0 && object2 != object1,
        "two conds did not get distinct guest objects");
    Require(invoke(condSignal, storage1) == 0, "cond signal via pointer failed");
    Require(invoke(condBroadcast, storage2) == 0, "cond broadcast via pointer failed");

    Require(invoke(condBroadcast, zeroBroadcast) == 0,
        "broadcast on zero-initialized cond did not lazily initialize it");
    uint64_t broadcastObject = 0;
    Require(memory->TryRead(zeroBroadcast, reinterpret_cast<uint8_t*>(&broadcastObject), sizeof(broadcastObject)) &&
            broadcastObject != 0 && broadcastObject != zeroBroadcast &&
            broadcastObject != object1 && broadcastObject != object2,
        "lazy cond broadcast did not store a distinct guest cond pointer");
    uint64_t broadcastWord = 0;
    Require(memory->TryRead(broadcastObject, reinterpret_cast<uint8_t*>(&broadcastWord), sizeof(broadcastWord)) &&
            broadcastWord == 0,
        "lazy cond object was not zeroed guest memory");
    Require(invoke(condSignal, zeroSignal) == 0,
        "signal on zero-initialized cond did not lazily initialize it");
    uint64_t signalObject = 0;
    Require(memory->TryRead(zeroSignal, reinterpret_cast<uint8_t*>(&signalObject), sizeof(signalObject)) &&
            signalObject != 0 && signalObject != zeroSignal &&
            signalObject != object1 && signalObject != object2 &&
            signalObject != broadcastObject,
        "lazy cond signal did not store a distinct guest cond pointer");

    // Condition wait on zero-initialized storage must lazily create the guest
    // object and block until its cancellation timeout expires.
    std::atomic_bool waiterStarted{false};
    std::atomic_bool waiterFinished{false};
    std::atomic<uint64_t> waiterResult{0};
    std::atomic<uint64_t> waiterUnlockResult{1};
    std::thread waiter([&] {
        HLE::CpuContext other(*memory, Generation::Gen5, token);
        other.SetReg(CpuRegister::Rdi, mutexStorage);
        (void)mutexLock.handler(other);
        Require(other.GetReg(CpuRegister::Rax) == 0,
            "cond waiter could not lazily lock its mutex");
        other.SetReg(CpuRegister::Rdi, zeroWait);
        other.SetReg(CpuRegister::Rsi, mutexStorage);
        waiterStarted.store(true, std::memory_order_release);
        (void)condWait.handler(other);
        waiterResult.store(other.GetReg(CpuRegister::Rax), std::memory_order_release);
        other.SetReg(CpuRegister::Rdi, mutexStorage);
        (void)mutexUnlock.handler(other);
        waiterUnlockResult.store(other.GetReg(CpuRegister::Rax), std::memory_order_release);
        waiterFinished.store(true, std::memory_order_release);
    });
    while (!waiterStarted.load(std::memory_order_acquire))
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    Require(!waiterFinished.load(std::memory_order_acquire),
        "cond wait on zero-initialized storage returned before its timeout");
    token->store(true, std::memory_order_release);
    waiter.join();
    Require(waiterResult.load(std::memory_order_acquire) == canceled,
        "cond wait on zero-initialized storage was not canceled by its timeout");
    Require(waiterUnlockResult.load(std::memory_order_acquire) == 0,
        "cond wait on zero-initialized storage did not reacquire the mutex");
    token->store(false, std::memory_order_release);
    uint64_t waitObject = 0;
    Require(memory->TryRead(zeroWait, reinterpret_cast<uint8_t*>(&waitObject), sizeof(waitObject)) &&
            waitObject != 0 && waitObject != zeroWait && waitObject != object1 &&
            waitObject != object2 && waitObject != broadcastObject &&
            waitObject != signalObject,
        "lazy cond wait did not store a distinct guest cond pointer");

    Require(invoke(condDestroy, storage1) == 0, "cond destroy failed");
    Require(invoke(condBroadcast, storage1) == notFound,
        "broadcast after destroy did not return the documented not-found error");
    Require(invoke(condSignal, storage1) == notFound,
        "signal after destroy did not return the documented not-found error");
    Require(invoke(condWait, storage1, mutexStorage) == notFound,
        "wait after destroy did not return the documented not-found error");
    Require(invoke(condDestroy, storage1) == notFound,
        "second cond destroy did not return the documented not-found error");

    const uint64_t magic = 0x4D757465784D7574ULL;
    Require(memory->TryWrite(magicStorage, reinterpret_cast<const uint8_t*>(&magic), sizeof(magic)),
        "magic cond storage was not writable");
    Require(invoke(condBroadcast, magicStorage) == notFound,
        "broadcast on invalid cond storage did not return the documented not-found error");
    Require(invoke(condSignal, magicStorage) == notFound,
        "signal on invalid cond storage did not return the documented not-found error");
    Require(invoke(condDestroy, magicStorage) == notFound,
        "destroy on invalid cond storage did not return the documented not-found error");

    Require(invoke(condInit, 0) == invalidArgument,
        "cond init on null storage did not return invalid argument");
    Require(invoke(condInit, kScratch + 0x2000) == memoryFault,
        "cond init on unreadable storage did not return memory fault");
    Require(invoke(condBroadcast, kScratch + 0x2000) == memoryFault,
        "broadcast on unreadable cond storage did not return memory fault");
    Require(invoke(condSignal, kScratch + 0x2000) == memoryFault,
        "signal on unreadable cond storage did not return memory fault");
    Require(invoke(condWait, kScratch + 0x2000, mutexStorage) == memoryFault,
        "wait on unreadable cond storage did not return memory fault");
    Require(invoke(condWait, storage2, kScratch + 0x2000) == memoryFault,
        "wait with unreadable mutex storage did not return memory fault");
    Require(invoke(condDestroy, kScratch + 0x2000) == memoryFault,
        "destroy on unreadable cond storage did not return memory fault");
}

void TestAvx() {
    if (!HostSupportsAvx()) {
        std::cout << "SKIP: host CPU does not expose AVX/YMM state\n";
        return;
    }
    auto FloatBits = [](float value) {
        uint32_t bits = 0; std::memcpy(&bits, &value, sizeof(bits)); return bits;
    };
    auto DoubleBits = [](double value) {
        uint64_t bits = 0; std::memcpy(&bits, &value, sizeof(bits)); return bits;
    };
    {
        Fixture f;
        f.context.SetXmmRegister(0, DoubleBits(3.0), 0);
        f.context.SetXmmRegister(1, DoubleBits(9.0), 0);
        f.WriteCode({0xC5,0xF3,0x5E,0xC0, 0xC3}); // vdivsd xmm0,xmm1,xmm0
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        double result = 0.0;
        std::memcpy(&result, &low, sizeof(result));
        Require(result == 3.0, "VDIVSD did not divide the scalar double lanes");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0xDEADBEEF3F800000ULL, 0x0123456789ABCDEFULL);
        f.WriteCode({0xC4,0xE2,0x79,0x18,0xC0, 0xC3}); // vbroadcastss xmm0,xmm0
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        Require(low == 0x3F8000003F800000ULL && high == 0x3F8000003F800000ULL,
                "register-source VBROADCASTSS did not replicate the low lane");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(6, 0xAABBCCDD3F800000ULL, 0x1122334455667788ULL);
        f.context.SetXmmRegister(4, 0x40000000ULL, 0xDEADBEEFDEADBEEFULL);
        f.WriteCode({0xC4,0xE1,0x4A,0xC2,0xF4,0x01, 0xC3}); // vcmpss xmm6,xmm6,xmm4,1
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(6, low, high);
        Require(low == 0xAABBCCDDFFFFFFFFULL && high == 0x1122334455667788ULL,
                "VCMPSS did not produce the lane mask while preserving the merge lanes");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0x1111111111111111ULL, 0x1111111111111111ULL);
        f.context.SetXmmRegister(2, 0x2222222222222222ULL, 0x2222222222222222ULL);
        f.WriteCode({0xC4,0xE3,0x79,0x0E,0xC2,0xAA, 0xC3}); // vpblendw xmm0,xmm0,xmm2,0xAA
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        Require(low == 0x2222111122221111ULL && high == 0x2222111122221111ULL,
                "VPBLENDW selected the wrong 16-bit lanes");
    }
    {
        Fixture f;
        // vinsertps xmm0, xmm1, xmm2, 0xb0: source lane 2, destination lane 3.
        f.context.SetXmmRegister(1, 0x4140000041200000ULL, 0x41F0000041A00000ULL); // 10,12,20,30
        f.context.SetXmmRegister(2, 0x4080000040000000ULL, 0x4100000040800000ULL); // 1,2,3,4
        f.WriteCode({0xC4,0xE3,0x71,0x21,0xC2,0xB0, 0xC3});
        f.Run();
        const auto bytes = GetXmmBytes(f.context, 0);
        float lanes[4]{};
        std::memcpy(lanes, bytes.data(), sizeof(lanes));
        Require(lanes[0] == 10.0f && lanes[1] == 12.0f && lanes[2] == 20.0f && lanes[3] == 4.0f,
                "VINSERTPS immediate lane selection was incorrect");
    }
    {
        Fixture f;
        // The exact rejected dump form: vinsertps xmm0, xmm1, xmm0, 0x10.
        // The source and destination alias, so both reads must happen first.
        f.context.SetXmmRegister(0, 0x4080000040000000ULL, 0x4100000040800000ULL); // 1,2,3,4
        f.context.SetXmmRegister(1, 0x4140000041200000ULL, 0x41F0000041A00000ULL); // 10,12,20,30
        f.context.SetYmmUpper(0, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        f.WriteCode({0xC4,0xE3,0x71,0x21,0xC0,0x10, 0xC3});
        f.Run();
        const auto bytes = GetXmmBytes(f.context, 0);
        float lanes[4]{};
        std::memcpy(lanes, bytes.data(), sizeof(lanes));
        uint64_t upperLow = 0, upperHigh = 0;
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(lanes[0] == 10.0f && lanes[1] == 2.0f && lanes[2] == 20.0f && lanes[3] == 30.0f,
                "VINSERTPS aliasing or destination lane selection was incorrect");
        Require(upperLow == 0 && upperHigh == 0,
                "VEX.128 VINSERTPS did not zero the upper YMM half");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, 0x4140000041200000ULL, 0x41F0000041A00000ULL); // 10,12,20,30
        const uint32_t pattern = 0xDEADBEEF;
        Require(f.context.TryWriteUInt32(kData + 0xFFFC, pattern),
                "VINSERTPS memory fixture was not writable");
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData + 0xFFFC);
        // vinsertps xmm0, xmm1, [rax], 0xf0: imm8[7:6] must be ignored for m32.
        code.insert(code.end(), {0xC4,0xE3,0x71,0x21,0x00,0xF0, 0xC3});
        f.WriteCode(code);
        f.Run();
        const auto bytes = GetXmmBytes(f.context, 0);
        uint32_t lanes[4]{};
        std::memcpy(lanes, bytes.data(), sizeof(lanes));
        Require(lanes[0] == 0x41200000u && lanes[1] == 0x41400000u &&
                lanes[2] == 0x41A00000u && lanes[3] == pattern,
                "VINSERTPS memory source over-read or used the ignored source lane");
    }
    {
        Fixture f;
        // Exact dump bytes: vshufpd xmm1, xmm0, xmm0, 1.
        const double source[2] = {1.0, 2.0};
        uint64_t sourceBits[2]{};
        std::memcpy(sourceBits, source, sizeof(sourceBits));
        f.context.SetXmmRegister(0, sourceBits[0], sourceBits[1]);
        f.WriteCode({0xC5,0xF9,0xC6,0xC8,0x01, 0xC3});
        f.Run();
        const auto bytes = GetXmmBytes(f.context, 1);
        double lanes[2]{};
        std::memcpy(lanes, bytes.data(), sizeof(lanes));
        Require(lanes[0] == 2.0 && lanes[1] == 1.0,
                "VSHUFPD did not execute the exact dump encoding");
    }
    {
        Fixture f;
        // vshufpd xmm2, xmm0, xmm1, 3: low from source 0 lane 1, high from
        // source 1 lane 1.
        const double source0[2] = {1.0, 2.0};
        const double source1[2] = {10.0, 20.0};
        uint64_t s0[2]{}, s1[2]{};
        std::memcpy(s0, source0, sizeof(s0));
        std::memcpy(s1, source1, sizeof(s1));
        f.context.SetXmmRegister(0, s0[0], s0[1]);
        f.context.SetXmmRegister(1, s1[0], s1[1]);
        f.WriteCode({0xC5,0xF9,0xC6,0xD1,0x03, 0xC3});
        f.Run();
        const auto bytes = GetXmmBytes(f.context, 2);
        double lanes[2]{};
        std::memcpy(lanes, bytes.data(), sizeof(lanes));
        Require(lanes[0] == 2.0 && lanes[1] == 20.0,
                "VSHUFPD selected the wrong double lanes");
    }
    {
        Fixture f;
        // vshufpd ymm1, ymm0, ymm0, 4: low lane uses imm[0:1], high lane
        // uses imm[2:3]. A 128-bit-style selector would produce [1,1,3,3].
        const double source[4] = {1.0, 2.0, 3.0, 4.0};
        uint64_t q[4]{};
        std::memcpy(q, source, sizeof(q));
        f.context.SetXmmRegister(0, q[0], q[1]);
        f.context.SetYmmUpper(0, q[2], q[3]);
        f.WriteCode({0xC5,0xFD,0xC6,0xC8,0x04, 0xC3});
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(1, low, high);
        f.context.GetYmmUpper(1, upperLow, upperHigh);
        const uint64_t words[4] = {low, high, upperLow, upperHigh};
        double lanes[4]{};
        std::memcpy(lanes, words, sizeof(lanes));
        Require(lanes[0] == 1.0 && lanes[1] == 1.0 &&
                lanes[2] == 4.0 && lanes[3] == 3.0,
                "VSHUFPD 256-bit lane selectors used the low-lane immediate bits");
    }
    {
        Fixture f;
        // shufps xmm0, xmm1, 0x1b: low lanes from the destination, high lanes
        // from the source.
        const float destination[4] = {1.0f, 2.0f, 3.0f, 4.0f};
        const float source[4] = {10.0f, 20.0f, 30.0f, 40.0f};
        uint64_t d0 = 0, d1 = 0, s0 = 0, s1 = 0;
        std::memcpy(&d0, destination, 8);
        std::memcpy(&d1, destination + 2, 8);
        std::memcpy(&s0, source, 8);
        std::memcpy(&s1, source + 2, 8);
        f.context.SetXmmRegister(0, d0, d1);
        f.context.SetXmmRegister(1, s0, s1);
        f.WriteCode({0x0F,0xC6,0xC1,0x1B, 0xC3});
        f.Run();
        const auto bytes = GetXmmBytes(f.context, 0);
        float lanes[4]{};
        std::memcpy(lanes, bytes.data(), sizeof(lanes));
        Require(lanes[0] == 4.0f && lanes[1] == 3.0f &&
                lanes[2] == 20.0f && lanes[3] == 10.0f,
                "SHUFPS selected the wrong float lanes");
    }
    {
        Fixture f;
        // VINSERTPS is a VEX.128 instruction. A VEX.L=1 encoding must stay an
        // explicit rejection; it must never be executed as a 128-bit form.
        f.WriteCode({0xC4,0xE3,0x75,0x21,0xC2,0xB0}); // vinsertps with VEX.L=1
        HLE::OrbisGen2Result result{};
        Require(!f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result) &&
                !f.backend.LastError().empty(),
                "VEX.L=1 VINSERTPS was not rejected explicitly: " + f.backend.LastError());
    }
    {
        Fixture f;
        // The exact rejected dump form: vrcpps xmm2, xmm1.
        f.context.SetXmmRegister(1, 0x408000003F800000ULL, 0x4180000041100000ULL);
        f.context.SetXmmRegister(2, 0xDEADBEEFDEADBEEFULL, 0xDEADBEEFDEADBEEFULL);
        f.WriteCode({0xC5,0xF8,0x53,0xD1, 0xC3});
        f.Run();
        const auto bytes = GetXmmBytes(f.context, 2);
        float lanes[4]{};
        std::memcpy(lanes, bytes.data(), sizeof(lanes));
        Require(std::fabs(lanes[0] - 1.0f) < 0.01f && std::fabs(lanes[1] - 0.25f) < 0.01f &&
                std::fabs(lanes[2] - (1.0f / 9.0f)) < 0.01f &&
                std::fabs(lanes[3] - (1.0f / 16.0f)) < 0.01f,
                "VRCpps did not compute the packed reciprocal lanes");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, 0x408000003F800000ULL, 0x4180000041100000ULL);
        f.WriteCode({0xC5,0xF8,0x52,0xD1, 0xC3}); // vrsqrtps xmm2,xmm1
        f.Run();
        const auto bytes = GetXmmBytes(f.context, 2);
        float lanes[4]{};
        std::memcpy(lanes, bytes.data(), sizeof(lanes));
        Require(std::fabs(lanes[0] - 1.0f) < 0.01f && std::fabs(lanes[1] - 0.5f) < 0.01f &&
                std::fabs(lanes[2] - (1.0f / 3.0f)) < 0.01f &&
                std::fabs(lanes[3] - 0.25f) < 0.01f,
                "VRSQRTPS did not compute the packed reciprocal-square-root lanes");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, 0x408000003F800000ULL, 0x4180000041100000ULL);
        f.context.SetYmmUpper(1, 0x4200000041C00000ULL, 0x4280000042400000ULL); // 25,36,49,64
        f.WriteCode({0xC5,0xFC,0x53,0xD1, 0xC3}); // vrcpps ymm2,ymm1
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(2, low, high);
        f.context.GetYmmUpper(2, upperLow, upperHigh);
        const uint32_t bits[8] = {uint32_t(low), uint32_t(low >> 32), uint32_t(high), uint32_t(high >> 32),
            uint32_t(upperLow), uint32_t(upperLow >> 32), uint32_t(upperHigh), uint32_t(upperHigh >> 32)};
        const float expected[8] = {1.0f, 0.25f, 1.0f / 9.0f, 1.0f / 16.0f,
            1.0f / 25.0f, 1.0f / 36.0f, 1.0f / 49.0f, 1.0f / 64.0f};
        for (int i = 0; i < 8; ++i) {
            float lane = 0;
            std::memcpy(&lane, &bits[i], sizeof(lane));
            Require(std::fabs(lane - expected[i]) < 0.01f,
                    "VRCpps YMM produced an incorrect reciprocal lane");
        }
    }
    {
        Fixture f;
        WriteF32(f.context, kData, 4.0f);
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData);
        code.insert(code.end(), {0xC5,0xF8,0x53,0x00, 0xC3}); // vrcpps xmm0,[rax]
        f.WriteCode(code);
        f.Run();
        const auto bytes = GetXmmBytes(f.context, 0);
        float lane = 0;
        std::memcpy(&lane, bytes.data(), sizeof(lane));
        Require(std::fabs(lane - 0.25f) < 0.01f,
                "VRCpps memory source did not load and invert the scalar lane");
    }
    {
        Fixture f;
        // The exact rejected dump form: vcmpps xmm6, xmm1, xmm6, 0x02 (LE_OS).
        f.context.SetXmmRegister(1, 0x400000003F800000ULL, 0x4080000040400000ULL); // 1,2,3,4
        f.context.SetXmmRegister(6, 0x3F80000040000000ULL, 0x4080000040A00000ULL); // 2,1,5,4
        f.WriteCode({0xC5,0xF0,0xC2,0xF6,0x02, 0xC3});
        f.Run();
        const auto bytes = GetXmmBytes(f.context, 6);
        uint32_t lanes[4]{};
        std::memcpy(lanes, bytes.data(), sizeof(lanes));
        Require(lanes[0] == 0xFFFFFFFFu && lanes[1] == 0u &&
                lanes[2] == 0xFFFFFFFFu && lanes[3] == 0xFFFFFFFFu,
                "VCMPPS packed predicate or lane mask was incorrect");
    }
    {
        Fixture f;
        const uint64_t one = 0x3FF0000000000000ULL;
        const uint64_t two = 0x4000000000000000ULL;
        const uint64_t three = 0x4008000000000000ULL;
        f.context.SetXmmRegister(1, one, three);
        f.context.SetXmmRegister(2, two, two);
        f.WriteCode({0xC5,0xF1,0xC2,0xC2,0x01, 0xC3}); // vcmppd xmm0,xmm1,xmm2,1 (LT_OS)
        f.Run();
        const auto bytes = GetXmmBytes(f.context, 0);
        uint64_t low = 0, high = 0;
        std::memcpy(&low, bytes.data(), sizeof(low));
        std::memcpy(&high, bytes.data() + 8, sizeof(high));
        Require(low == UINT64_MAX && high == 0,
                "VCMPPD packed compare did not produce the expected qword masks");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, 0x4000000000000000ULL, 0xAAAAAAAAAAAAAAAAULL);
        f.context.SetXmmRegister(2, 0x4000000000000000ULL, 0xBBBBBBBBBBBBBBBBULL);
        f.WriteCode({0xC5,0xF3,0xC2,0xC2,0x00, 0xC3}); // vcmpsd xmm0,xmm1,xmm2,0 (EQ_OQ)
        f.Run();
        const auto bytes = GetXmmBytes(f.context, 0);
        uint64_t low = 0, high = 0;
        std::memcpy(&low, bytes.data(), sizeof(low));
        std::memcpy(&high, bytes.data() + 8, sizeof(high));
        Require(low == UINT64_MAX && high == 0xAAAAAAAAAAAAAAAAULL,
                "VCMPSD did not preserve the merge lane or set the scalar mask");
    }
    {
        Fixture f;
        for (int i = 0; i < 8; ++i) {
            WriteF32(f.context, kData + i * 4, static_cast<float>(i + 1));
            WriteF32(f.context, kData + 0x40 + i * 4, static_cast<float>((i + 1) * 10));
        }
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData);
        WriteU64Imm(code, 0xBB, kData + 0x40);
        WriteU64Imm(code, 0xB9, kData + 0x80);
        code.insert(code.end(), {
            0xC5,0xFC,0x10,0x00,       // vmovups ymm0,[rax]
            0xC5,0xFC,0x10,0x0B,       // vmovups ymm1,[rbx]
            0xC5,0xFC,0x58,0xD1,       // vaddps ymm2,ymm0,ymm1
            0xC5,0xFC,0x11,0x11,       // vmovups [rcx],ymm2
            0xC3
        });
        f.WriteCode(code);
        f.Run();
        for (int i = 0; i < 8; ++i) {
            Require(ReadF32(f.context, kData + 0x80 + i * 4) == static_cast<float>((i + 1) * 11),
                    "VADDPS YMM produced an incorrect 256-bit lane");
        }
        uint64_t upperLow = 0, upperHigh = 0;
        f.context.GetYmmUpper(2, upperLow, upperHigh);
        uint32_t lanes[4] = {uint32_t(upperLow), uint32_t(upperLow >> 32),
                             uint32_t(upperHigh), uint32_t(upperHigh >> 32)};
        for (int i = 0; i < 4; ++i) {
            float lane = 0; std::memcpy(&lane, &lanes[i], sizeof(lane));
            Require(lane == static_cast<float>((i + 5) * 11),
                    "VADDPS did not populate the YMM upper half");
        }
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, (uint64_t(FloatBits(2.0f)) << 32) | FloatBits(1.0f),
                                 (uint64_t(FloatBits(4.0f)) << 32) | FloatBits(3.0f));
        f.context.SetXmmRegister(2, (uint64_t(FloatBits(20.0f)) << 32) | FloatBits(10.0f),
                                 (uint64_t(FloatBits(40.0f)) << 32) | FloatBits(30.0f));
        f.context.SetYmmUpper(0, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        f.WriteCode({0xC5,0xF0,0x58,0xC2, 0xC3}); // vaddps xmm0,xmm1,xmm2
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == ((uint64_t(FloatBits(22.0f)) << 32) | FloatBits(11.0f)) &&
                high == ((uint64_t(FloatBits(44.0f)) << 32) | FloatBits(33.0f)) &&
                upperLow == 0 && upperHigh == 0,
                "VEX.128 ADDPS did not zero the destination's upper YMM half");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0xDEADBEEFCAFEBABEULL, 0x0123456789ABCDEFULL);
        f.context.SetXmmRegister(2, (uint64_t(FloatBits(2.0f)) << 32) | FloatBits(1.0f),
                                 0x1111111122222222ULL);
        f.context.SetYmmUpper(0, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        f.WriteCode({0x0F,0x58,0xC2, 0xC3}); // addps xmm0,xmm2 (legacy SSE)
        f.Run();
        uint64_t upperLow = 0, upperHigh = 0;
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(upperLow == 0xAAAAAAAAAAAAAAAAULL && upperHigh == 0xBBBBBBBBBBBBBBBBULL,
                "legacy SSE ADDPS unexpectedly modified the upper YMM half");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0x0123456789ABCDEFULL, 0xDEADBEEFCAFEBABEULL);
        f.context.SetYmmUpper(0, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        f.WriteCode({0xC5,0xF8,0x77, 0xC3}); // vzeroupper
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == 0x0123456789ABCDEFULL && high == 0xDEADBEEFCAFEBABEULL &&
                upperLow == 0 && upperHigh == 0,
                "VZEROUPPER did not preserve low XMM state or clear upper YMM state");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0x0123456789ABCDEFULL, 0xDEADBEEFCAFEBABEULL);
        f.context.SetYmmUpper(0, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        f.WriteCode({0xC5,0xFC,0x77, 0xC3}); // vzeroall
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == 0 && high == 0 && upperLow == 0 && upperHigh == 0,
                "VZEROALL did not clear the complete architectural vector register");
    }
    if (asmjit::CpuInfo::host().has_feature(asmjit::CpuFeatures::X86::kFMA)) {
        Fixture f;
        f.context.SetXmmRegister(6, FloatBits(2.0f), 0xDEADBEEFCAFEBABEULL);
        f.context.SetXmmRegister(5, (uint64_t(0x11223344) << 32) | FloatBits(3.0f),
                                 0x8877665544332211ULL);
        f.context.SetXmmRegister(3, FloatBits(4.0f), 0x0123456789ABCDEFULL);
        // vfmadd231ss xmm6, xmm5, xmm3 (VEX.128.66.0F38.W0 B9 /r)
        f.WriteCode({0xC4,0xE2,0x51,0xB9,0xF3, 0xC3});
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(6, low, high);
        // Only the scalar element is architecturally meaningful to the guest
        // startup code; the upper-lane preservation rule is not asserted here.
        (void)high;
        Require(static_cast<uint32_t>(low) == FloatBits(14.0f),
                "VFMADD231SS produced low=0x" + std::to_string(low));
    } else {
        std::cout << "SKIP: host CPU does not expose FMA3\n";
    }
    {
        Fixture f;
        const uint64_t lowFloats = uint64_t(FloatBits(1.9f)) |
            (uint64_t(FloatBits(-2.9f)) << 32);
        const uint64_t highFloats = uint64_t(FloatBits(3.5f)) |
            (uint64_t(FloatBits(-0.5f)) << 32);
        f.context.SetXmmRegister(2, lowFloats, highFloats);
        f.WriteCode({0xC5,0xFA,0x5B,0xC2, 0xC3}); // vcvttps2dq xmm0,xmm2
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        const uint64_t expectedLow = uint64_t(1) | (uint64_t(0xFFFFFFFEULL) << 32);
        Require(low == expectedLow && high == 3,
                "VCVTTPS2DQ did not truncate each packed lane toward zero");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(2, uint64_t(1) | (uint64_t(2) << 32),
                                 uint64_t(3) | (uint64_t(4) << 32));
        f.WriteCode({0xC5,0xF8,0x5B,0xC2, 0xC3}); // vcvtdq2ps xmm0,xmm2
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        Require(low == (uint64_t(FloatBits(1.0f)) | (uint64_t(FloatBits(2.0f)) << 32)) &&
                high == (uint64_t(FloatBits(3.0f)) | (uint64_t(FloatBits(4.0f)) << 32)),
                "VCVTDQ2PS did not convert each packed integer lane");
    }
    if (!HostSupportsAvx2()) {
        std::cout << "SKIP: host CPU does not expose AVX2 integer vectors\n";
        return;
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, 10, 20);
        f.context.SetYmmUpper(1, 30, 40);
        // Poison the destination: VPERMQ must read the immediate selector, not
        // the destination's previous contents as a second vector source.
        f.context.SetXmmRegister(2, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        f.context.SetYmmUpper(2, 0xCCCCCCCCCCCCCCCCULL, 0xDDDDDDDDDDDDDDDDULL);
        // vpermq ymm2, ymm1, 0x1b (VEX.256.66.0F3A.W1 00 /r)
        f.WriteCode({0xC4,0xE3,0xFD,0x00,0xD1,0x1B, 0xC3});
        RunBounded(f);
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(2, low, high);
        f.context.GetYmmUpper(2, upperLow, upperHigh);
        Require(low == 40 && high == 30 && upperLow == 20 && upperHigh == 10,
                "VPERMQ 0x1b did not reverse the source qwords");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, 10, 20);
        f.context.SetYmmUpper(1, 30, 40);
        // vpermq ymm2, ymm1, 0x00: every lane selects source qword 0.
        f.WriteCode({0xC4,0xE3,0xFD,0x00,0xD1,0x00, 0xC3});
        RunBounded(f);
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(2, low, high);
        f.context.GetYmmUpper(2, upperLow, upperHigh);
        Require(low == 10 && high == 10 && upperLow == 10 && upperHigh == 10,
                "VPERMQ 0x00 did not broadcast source qword 0");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, 10, 20);
        f.context.SetYmmUpper(1, 30, 40);
        // vpermq ymm2, ymm1, 0xe4: lane i selects source qword i.
        f.WriteCode({0xC4,0xE3,0xFD,0x00,0xD1,0xE4, 0xC3});
        RunBounded(f);
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(2, low, high);
        f.context.GetYmmUpper(2, upperLow, upperHigh);
        Require(low == 10 && high == 20 && upperLow == 30 && upperHigh == 40,
                "VPERMQ 0xe4 did not preserve the source qword order");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, 10, 20);
        f.context.SetYmmUpper(1, 30, 40);
        // vpermq ymm2, ymm1, 0xff: every lane selects source qword 3.
        f.WriteCode({0xC4,0xE3,0xFD,0x00,0xD1,0xFF, 0xC3});
        RunBounded(f);
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(2, low, high);
        f.context.GetYmmUpper(2, upperLow, upperHigh);
        Require(low == 40 && high == 40 && upperLow == 40 && upperHigh == 40,
                "VPERMQ 0xff did not broadcast source qword 3");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, 10, 20);
        f.context.SetYmmUpper(1, 30, 40);
        // vpermq ymm1, ymm1, 0x1b: destination aliases the source.
        f.WriteCode({0xC4,0xE3,0xFD,0x00,0xC9,0x1B, 0xC3});
        RunBounded(f);
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(1, low, high);
        f.context.GetYmmUpper(1, upperLow, upperHigh);
        Require(low == 40 && high == 30 && upperLow == 20 && upperHigh == 10,
                "VPERMQ in-place permutation did not reverse the qwords");
    }
    {
        Fixture f;
        f.context.TryWriteUInt64(kData, 10);
        f.context.TryWriteUInt64(kData + 8, 20);
        f.context.TryWriteUInt64(kData + 16, 30);
        f.context.TryWriteUInt64(kData + 24, 40);
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData);
        code.insert(code.end(), {0xC4,0xE3,0xFD,0x00,0x10,0x1B, 0xC3}); // vpermq ymm2,[rax],0x1b
        f.WriteCode(code);
        RunBounded(f);
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(2, low, high);
        f.context.GetYmmUpper(2, upperLow, upperHigh);
        Require(low == 40 && high == 30 && upperLow == 20 && upperHigh == 10,
                "VPERMQ memory source did not select the requested qwords");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, 0x1122334455667788ULL, 0x99AABBCCDDEEFF00ULL);
        // vpextrq rax, xmm1, 1 (VEX.128.66.0F3A.W1 16 /r ib)
        f.WriteCode({0xC4,0xE3,0xF9,0x16,0xC8,0x01, 0xC3});
        RunBounded(f);
        Require(f.context.GetReg(CpuRegister::Rax) == 0x99AABBCCDDEEFF00ULL,
                "VPEXTRQ did not extract the selected qword");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, 0x1122334455667788ULL, 0x99AABBCCDDEEFF00ULL);
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData);
        code.insert(code.end(), {0xC4,0xE3,0xF9,0x16,0x08,0x00, 0xC3}); // vpextrq [rax],xmm1,0
        f.WriteCode(code);
        RunBounded(f);
        uint64_t stored = 0;
        Require(f.context.TryReadUInt64(kData, stored) && stored == 0x1122334455667788ULL,
                "VPEXTRQ memory destination did not store the selected qword");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(2, 0x1111111111111111ULL, 0x2222222222222222ULL);
        f.context.SetReg(CpuRegister::Rax, 0x99AABBCCDDEEFF00ULL);
        // vpinsrq xmm1, xmm2, rax, 1 (VEX.128.66.0F3A.W1 22 /r ib)
        f.WriteCode({0xC4,0xE3,0xE9,0x22,0xC8,0x01, 0xC3});
        RunBounded(f);
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(1, low, high);
        Require(low == 0x1111111111111111ULL && high == 0x99AABBCCDDEEFF00ULL,
                "VPINSRQ did not merge the selected qword into the destination");
    }
    {
        Fixture f;
        for (int i = 0; i < 8; ++i) {
            WriteF32(f.context, kData + i * 4, static_cast<float>((i + 1) * 10));
        }
        const uint64_t lowBits = (uint64_t(FloatBits(2.0f)) << 32) | FloatBits(1.0f);
        const uint64_t highBits = (uint64_t(FloatBits(4.0f)) << 32) | FloatBits(3.0f);
        const uint64_t upperLowBits = (uint64_t(FloatBits(6.0f)) << 32) | FloatBits(5.0f);
        const uint64_t upperHighBits = (uint64_t(FloatBits(8.0f)) << 32) | FloatBits(7.0f);
        f.context.SetXmmRegister(0, lowBits, highBits);
        f.context.SetYmmUpper(0, upperLowBits, upperHighBits);
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData);
        code.insert(code.end(), {0xC5,0xFC,0x58,0x10, 0xC3}); // vaddps ymm2,ymm0,[rax]
        f.WriteCode(code);
        RunBounded(f);
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(2, low, high);
        f.context.GetYmmUpper(2, upperLow, upperHigh);
        const uint32_t lanes[8] = {
            uint32_t(low), uint32_t(low >> 32), uint32_t(high), uint32_t(high >> 32),
            uint32_t(upperLow), uint32_t(upperLow >> 32),
            uint32_t(upperHigh), uint32_t(upperHigh >> 32)};
        for (int i = 0; i < 8; ++i) {
            float lane = 0;
            std::memcpy(&lane, &lanes[i], sizeof(lane));
            Require(lane == static_cast<float>((i + 1) * 11),
                    "VADDPS with a memory source lost the register operand");
        }
    }
    {
        Fixture f;
        const uint64_t lowBits = (uint64_t(FloatBits(2.0f)) << 32) | FloatBits(1.0f);
        const uint64_t highBits = (uint64_t(FloatBits(4.0f)) << 32) | FloatBits(3.0f);
        const uint64_t upperLowBits = (uint64_t(FloatBits(6.0f)) << 32) | FloatBits(5.0f);
        const uint64_t upperHighBits = (uint64_t(FloatBits(8.0f)) << 32) | FloatBits(7.0f);
        f.context.SetXmmRegister(0, lowBits, highBits);
        f.context.SetYmmUpper(0, upperLowBits, upperHighBits);
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData);
        code.insert(code.end(), {0xC5,0xFC,0x29,0x00, 0xC3}); // vmovaps [rax],ymm0
        f.WriteCode(code);
        RunBounded(f);
        uint64_t stored[4] = {};
        Require(f.context.TryReadUInt64(kData, stored[0]) &&
                f.context.TryReadUInt64(kData + 8, stored[1]) &&
                f.context.TryReadUInt64(kData + 16, stored[2]) &&
                f.context.TryReadUInt64(kData + 24, stored[3]),
                "VMOVAPS store did not write the full YMM destination");
        Require(stored[0] == lowBits && stored[1] == highBits &&
                stored[2] == upperLowBits && stored[3] == upperHighBits,
                "VMOVAPS aligned store lost the value across the alignment check");
    }
    {
        Fixture f;
        const uint64_t lowBits = (uint64_t(FloatBits(2.0f)) << 32) | FloatBits(1.0f);
        const uint64_t highBits = (uint64_t(FloatBits(4.0f)) << 32) | FloatBits(3.0f);
        f.context.SetXmmRegister(0, lowBits, highBits);
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData);
        code.insert(code.end(), {0x0F,0x29,0x00, 0xC3}); // movaps [rax],xmm0
        f.WriteCode(code);
        RunBounded(f);
        uint64_t storedLow = 0, storedHigh = 0;
        Require(f.context.TryReadUInt64(kData, storedLow) &&
                f.context.TryReadUInt64(kData + 8, storedHigh) &&
                storedLow == lowBits && storedHigh == highBits,
                "MOVAPS aligned store lost the value across the alignment check");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, 0x0000000200000001ULL, 0x0000000400000003ULL);
        f.context.SetYmmUpper(1, 0x0000000600000005ULL, 0x0000000800000007ULL);
        f.context.SetXmmRegister(2, 0x0000000A0000000AULL, 0x0000000A0000000AULL);
        f.context.SetYmmUpper(2, 0x0000000A0000000AULL, 0x0000000A0000000AULL);
        f.WriteCode({0xC5,0xF5,0xFE,0xC2, 0xC3}); // vpaddd ymm0,ymm1,ymm2
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == 0x0000000C0000000BULL && high == 0x0000000E0000000DULL &&
                upperLow == 0x000000100000000FULL && upperHigh == 0x0000001200000011ULL,
                "VPADDD YMM did not add all eight 32-bit lanes");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, 0x0000000200000001ULL, 0x0000000400000003ULL);
        f.context.SetYmmUpper(1, 0x0000000600000005ULL, 0x0000000800000007ULL);
        f.WriteCode({0xC5,0xFD,0x70,0xC1,0x1B, 0xC3}); // vpshufd ymm0,ymm1,0x1b
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == 0x0000000300000004ULL && high == 0x0000000100000002ULL &&
                upperLow == 0x0000000700000008ULL && upperHigh == 0x0000000500000006ULL,
                "VPSHUFD YMM did not reverse all eight dword lanes");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, 0x0000000200000003ULL, 0x0000000400000005ULL);
        f.context.SetYmmUpper(1, 0x0000000600000007ULL, 0x0000000800000009ULL);
        f.context.SetXmmRegister(2, 0x0000000A0000000AULL, 0x0000000A0000000AULL);
        f.context.SetYmmUpper(2, 0x0000000A0000000AULL, 0x0000000A0000000AULL);
        f.WriteCode({0xC4,0xE2,0x75,0x40,0xC2, 0xC3}); // vpmulld ymm0,ymm1,ymm2
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == 0x000000140000001EULL && high == 0x0000002800000032ULL &&
                upperLow == 0x0000003C00000046ULL && upperHigh == 0x000000500000005AULL,
                "VPMULLD YMM did not multiply all eight 32-bit lanes");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(5, 0x0123456789ABCDEFULL, 0xDEADBEEFCAFEBABEULL);
        f.context.SetYmmUpper(5, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        f.WriteCode({0xC5,0xD5,0xEF,0xED, 0xC3}); // vpxor ymm5,ymm5,ymm5
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(5, low, high);
        f.context.GetYmmUpper(5, upperLow, upperHigh);
        Require(low == 0 && high == 0 && upperLow == 0 && upperHigh == 0,
                "VPXOR YMM did not clear all 256 destination bits");
    }
    {
        Fixture f;
        // Eight signed 16-bit lanes of 256 and 127. VPACKUSWB saturates 256
        // to 0xFF and keeps 127 as 0x7F.
        f.context.SetXmmRegister(1, 0x0100010001000100ULL, 0x0100010001000100ULL);
        f.context.SetXmmRegister(2, 0x007F007F007F007FULL, 0x007F007F007F007FULL);
        f.WriteCode({0xC5,0xF1,0x67,0xC2, 0xC3}); // vpackuswb xmm0,xmm1,xmm2
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        Require(low == 0xFFFFFFFFFFFFFFFFULL && high == 0x7F7F7F7F7F7F7F7FULL,
                "VPACKUSWB did not pack or saturate both source operands");
    }
    {
        Fixture f;
        // VEX.256 packs each 128-bit lane independently. Copying the low lane
        // into the high lane would put 0xFF in the upper 64 bits instead of 0x7F.
        f.context.SetXmmRegister(1, 0x0100010001000100ULL, 0x0100010001000100ULL);
        f.context.SetYmmUpper(1, 0x0100010001000100ULL, 0x0100010001000100ULL);
        f.context.SetXmmRegister(2, 0x007F007F007F007FULL, 0x007F007F007F007FULL);
        f.context.SetYmmUpper(2, 0x007F007F007F007FULL, 0x007F007F007F007FULL);
        f.WriteCode({0xC5,0xF5,0x67,0xC2, 0xC3}); // vpackuswb ymm0,ymm1,ymm2
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == 0xFFFFFFFFFFFFFFFFULL && high == 0x7F7F7F7F7F7F7F7FULL &&
                upperLow == 0xFFFFFFFFFFFFFFFFULL && upperHigh == 0x7F7F7F7F7F7F7F7FULL,
                "VPACKUSWB YMM did not pack each 128-bit lane independently");
    }
}

void TestVexSqrtss() {
    if (!HostSupportsAvx()) {
        std::cout << "SKIP: host CPU does not expose AVX state\n";
        return;
    }
    auto PackFloats = [](float a, float b, float c, float d,
                         uint64_t& low, uint64_t& high) {
        float lanes[4] = {a, b, c, d};
        std::memcpy(&low, lanes, sizeof(low));
        std::memcpy(&high, lanes + 2, sizeof(high));
    };
    auto UnpackFloats = [](uint64_t low, uint64_t high, float (&lanes)[4]) {
        std::memcpy(lanes, &low, sizeof(low));
        std::memcpy(lanes + 2, &high, sizeof(high));
    };

    // Exact Hello Neighbor 2 encoding: c5 f2 51 e9 = vsqrtss xmm5, xmm1, xmm1.
    {
        Fixture f;
        f.WriteCode({0xC5,0xF2,0x51,0xE9,0xC3});
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "VSQRTSS exact encoding failed to decode: " + error);
        Require(ins.opcode == GuestOpcode::VectorRcpSqrt && ins.vex &&
                ins.operandCount == 3 && ins.vectorScalar && ins.vectorSqrt &&
                !ins.vectorRsqrt,
                "VSQRTSS exact encoding decoded wrong metadata");
        // VEX.L=1 is not the implemented VEX.128 scalar form.
        f.WriteCode({0xC5,0xF6,0x51,0xEA,0xC3});
        DecodedInstruction invalid;
        std::string invalidError;
        Require(!decoder.DecodeOne(*f.memory, kCode, invalid, invalidError),
                "VEX.L=1 VSQRTSS was accepted instead of rejected");
    }

    // Register form: sqrt the low lane of source 2, keep lanes 1..3 from
    // source 1, and clear the destination's upper YMM half.
    {
        Fixture f;
        uint64_t src1Low = 0, src1High = 0, src2Low = 0, src2High = 0;
        PackFloats(10.0f, 20.0f, 30.0f, 40.0f, src1Low, src1High);
        PackFloats(9.0f, 1.5f, 2.5f, 3.5f, src2Low, src2High);
        f.context.SetXmmRegister(1, src1Low, src1High);
        f.context.SetXmmRegister(2, src2Low, src2High);
        f.context.SetYmmUpper(5, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        f.WriteCode({0xC5,0xF2,0x51,0xEA,0xC3}); // vsqrtss xmm5, xmm1, xmm2
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(5, low, high);
        f.context.GetYmmUpper(5, upperLow, upperHigh);
        float lanes[4]{};
        UnpackFloats(low, high, lanes);
        Require(std::fabs(lanes[0] - 3.0f) < 1e-6f && lanes[1] == 20.0f &&
                lanes[2] == 30.0f && lanes[3] == 40.0f,
                "VSQRTSS did not compute sqrt(src2[0]) and merge src1 lanes");
        Require(upperLow == 0 && upperHigh == 0,
                "VSQRTSS did not clear the upper YMM half");
    }

    // Memory form: the scalar source is read as 32 bits from guest memory.
    {
        Fixture f;
        uint64_t src1Low = 0, src1High = 0, src2Low = 0, src2High = 0;
        PackFloats(10.0f, 20.0f, 30.0f, 40.0f, src1Low, src1High);
        PackFloats(16.0f, 99.0f, 98.0f, 97.0f, src2Low, src2High);
        f.context.SetXmmRegister(1, src1Low, src1High);
        const uint64_t source = kData + 0x100;
        Require(f.memory->TryWrite(source, reinterpret_cast<const uint8_t*>(&src2Low), 8) &&
                f.memory->TryWrite(source + 8, reinterpret_cast<const uint8_t*>(&src2High), 8),
                "could not write VSQRTSS memory source");
        f.context.SetReg(CpuRegister::Rax, source);
        f.context.SetYmmUpper(5, 0xCCCCCCCCCCCCCCCCULL, 0xDDDDDDDDDDDDDDDDULL);
        f.WriteCode({0xC5,0xF2,0x51,0x28,0xC3}); // vsqrtss xmm5, xmm1, [rax]
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(5, low, high);
        f.context.GetYmmUpper(5, upperLow, upperHigh);
        float lanes[4]{};
        UnpackFloats(low, high, lanes);
        Require(std::fabs(lanes[0] - 4.0f) < 1e-6f && lanes[1] == 20.0f &&
                lanes[2] == 30.0f && lanes[3] == 40.0f,
                "VSQRTSS memory form did not compute sqrt and merge src1 lanes");
        Require(upperLow == 0 && upperHigh == 0,
                "VSQRTSS memory form did not clear the upper YMM half");
    }
}

void TestVexBlendVariable() {
    if (!HostSupportsAvx()) {
        std::cout << "SKIP: host CPU does not expose AVX state\n";
        return;
    }
    auto Dwords = [](uint32_t lane0, uint32_t lane1) {
        return static_cast<uint64_t>(lane0) |
            (static_cast<uint64_t>(lane1) << 32);
    };
    // Exact Hello Neighbor 2 encoding: c4 e3 61 4a d0 20 =
    // vblendvps xmm2, xmm3, xmm0, xmm2.
    {
        Fixture f;
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        f.WriteCode({0xC4,0xE3,0x61,0x4A,0xD0,0x20, 0xC3});
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vblendvps decode failed: " + error);
        Require(ins.opcode == GuestOpcode::VectorMisc && ins.vex &&
                ins.vectorMisc == VectorMiscOp::BlendVariable &&
                ins.vectorElementBits == 32 && ins.operandCount == 4 &&
                ins.operands[0].kind == OperandKind::Xmm && ins.operands[0].reg == 2 &&
                ins.operands[1].kind == OperandKind::Xmm && ins.operands[1].reg == 3 &&
                ins.operands[2].kind == OperandKind::Xmm && ins.operands[2].reg == 0 &&
                ins.operands[3].kind == OperandKind::Xmm && ins.operands[3].reg == 2,
                "vblendvps decoded wrong metadata");
        f.context.SetXmmRegister(3, Dwords(100u, 200u), Dwords(300u, 400u));
        f.context.SetXmmRegister(0, Dwords(1u, 2u), Dwords(3u, 4u));
        f.context.SetXmmRegister(2, Dwords(0u, 0x80000000u),
                                Dwords(0xFFFFFFFFu, 0u));
        f.context.SetYmmUpper(2, 0xCCCCCCCCCCCCCCCCULL, 0xDDDDDDDDDDDDDDDDULL);
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(2, low, high);
        f.context.GetYmmUpper(2, upperLow, upperHigh);
        Require(low == Dwords(100u, 2u) && high == Dwords(3u, 400u),
                "VBLENDVPS sign-bit lane selection was wrong");
        Require(upperLow == 0 && upperHigh == 0,
                "VBLENDVPS VEX.128 did not clear the upper YMM half");
    }
    // Exact Werewolf: The Apocalypse - Earthblood encoding:
    // c4 e3 69 4a c8 10 = vblendvps xmm1, xmm2, xmm0, xmm1. The mask is
    // also the destination, so the mask must be read before the write.
    {
        Fixture f;
        f.WriteCode({0xC4,0xE3,0x69,0x4A,0xC8,0x10, 0xC3});
        f.context.SetXmmRegister(2, Dwords(10u, 20u), Dwords(30u, 40u));
        f.context.SetXmmRegister(0, Dwords(1u, 2u), Dwords(3u, 4u));
        f.context.SetXmmRegister(1, Dwords(0x80000000u, 0u),
                                Dwords(0x7FFFFFFFu, 0xFFFFFFFFu));
        f.context.SetYmmUpper(1, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(1, low, high);
        f.context.GetYmmUpper(1, upperLow, upperHigh);
        Require(low == Dwords(1u, 20u) && high == Dwords(30u, 4u),
                "VBLENDVPS destination-as-mask selection was wrong");
        Require(upperLow == 0 && upperHigh == 0,
                "VBLENDVPS VEX.128 destination did not clear the upper YMM half");
    }
    // VEX.256 register form: vblendvps ymm4, ymm1, ymm2, ymm3.
    {
        Fixture f;
        f.WriteCode({0xC4,0xE3,0x75,0x4A,0xE2,0x30, 0xC3});
        f.context.SetXmmRegister(1, Dwords(100u, 200u), Dwords(300u, 400u));
        f.context.SetYmmUpper(1, Dwords(500u, 600u), Dwords(700u, 800u));
        f.context.SetXmmRegister(2, Dwords(1u, 2u), Dwords(3u, 4u));
        f.context.SetYmmUpper(2, Dwords(5u, 6u), Dwords(7u, 8u));
        f.context.SetXmmRegister(3, Dwords(0u, 0x80000000u),
                                Dwords(0u, 0x80000000u));
        f.context.SetYmmUpper(3, Dwords(0x80000000u, 0u),
                              Dwords(0x80000000u, 0u));
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(4, low, high);
        f.context.GetYmmUpper(4, upperLow, upperHigh);
        Require(low == Dwords(100u, 2u) && high == Dwords(300u, 4u) &&
                upperLow == Dwords(5u, 600u) && upperHigh == Dwords(7u, 800u),
                "VBLENDVPS 256-bit sign-bit lane selection was wrong");
    }
}

void TestVexScalarConvert() {
    if (!HostSupportsAvx()) {
        std::cout << "SKIP: host CPU does not expose AVX state\n";
        return;
    }
    auto FloatBits = [](float value) {
        uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        return bits;
    };
    auto DoubleBits = [](double value) {
        uint64_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        return bits;
    };
    auto AsFloat = [](uint64_t bits) {
        const uint32_t narrow = static_cast<uint32_t>(bits);
        float value = 0.0f;
        std::memcpy(&value, &narrow, sizeof(value));
        return value;
    };
    auto AsDouble = [](uint64_t bits) {
        double value = 0.0;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    };
    auto RunReg = [&](bool singleToDouble, uint64_t src2Low, uint64_t src2High,
                      uint64_t src1Low, uint64_t src1High,
                      uint64_t& outLow, uint64_t& outHigh,
                      uint64_t& upperLow, uint64_t& upperHigh) {
        Fixture f;
        f.context.SetXmmRegister(1, src1Low, src1High);
        f.context.SetXmmRegister(2, src2Low, src2High);
        f.context.SetYmmUpper(0, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        // vcvtss2sd/vcvtsd2ss xmm0, xmm1, xmm2 (VEX.128.F3/F2.0F 5A).
        f.WriteCode({0xC5, static_cast<uint8_t>(singleToDouble ? 0xF2 : 0xF3),
                     0x5A, 0xC2, 0xC3});
        f.Run();
        f.context.GetXmmRegister(0, outLow, outHigh);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
    };

    const uint64_t src1Low = 0x11223344AABBCCDDULL;
    const uint64_t src1High = 0x99AABBCCDDEEFF00ULL;
    uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;

    // Exact reached encoding: c5 fa 5a f0 = vcvtss2sd xmm6, xmm0, xmm0.
    {
        Fixture f;
        f.context.SetXmmRegister(0,
            (uint64_t(0xDEADBEEF) << 32) | FloatBits(1.5f),
            0x1122334455667788ULL);
        f.context.SetYmmUpper(6, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        f.WriteCode({0xC5,0xFA,0x5A,0xF0, 0xC3});
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "VCVTSS2SD exact encoding failed to decode: " + error);
        Require(ins.opcode == GuestOpcode::Cvtss2sd && ins.vex && ins.operandCount == 3,
                "VCVTSS2SD exact encoding decoded wrong metadata");
        f.Run();
        f.context.GetXmmRegister(6, low, high);
        f.context.GetYmmUpper(6, upperLow, upperHigh);
        Require(low == DoubleBits(1.5) && high == 0x1122334455667788ULL &&
                upperLow == 0 && upperHigh == 0,
                "VCVTSS2SD exact encoding did not convert or preserve src1 upper bits");
    }

    // Normal values in both directions.
    RunReg(true, uint64_t(FloatBits(-2.25f)) | (uint64_t(0xDEADBEEF) << 32),
           0x7FF80000CAFEBABEULL, src1Low, src1High, low, high, upperLow, upperHigh);
    Require(low == DoubleBits(-2.25) && high == src1High && upperLow == 0 && upperHigh == 0,
            "VCVTSS2SD did not convert a normal float or preserve src1 upper bits");
    RunReg(false, DoubleBits(2.25), 0xDEADBEEFCAFEBABEULL,
           src1Low, src1High, low, high, upperLow, upperHigh);
    Require(static_cast<uint32_t>(low) == FloatBits(2.25f) &&
            ((low >> 32) & 0xFFFFFFFFULL) == (src1Low >> 32) &&
            high == src1High && upperLow == 0 && upperHigh == 0,
            "VCVTSD2SS did not convert a normal double or preserve src1 upper bits");
    RunReg(false, DoubleBits(-0.125), 0, src1Low, src1High, low, high, upperLow, upperHigh);
    Require(static_cast<uint32_t>(low) == FloatBits(-0.125f) &&
            ((low >> 32) & 0xFFFFFFFFULL) == (src1Low >> 32) && high == src1High,
            "VCVTSD2SS did not convert a negative normal double");

    // Zero, infinity, and NaN.
    RunReg(true, FloatBits(0.0f), 0, src1Low, src1High, low, high, upperLow, upperHigh);
    Require(low == 0 && high == src1High, "VCVTSS2SD did not preserve +0.0");
    RunReg(true, FloatBits(-0.0f), 0, src1Low, src1High, low, high, upperLow, upperHigh);
    Require(low == 0x8000000000000000ULL && high == src1High,
            "VCVTSS2SD did not preserve -0.0");
    RunReg(false, DoubleBits(0.0), 0, src1Low, src1High, low, high, upperLow, upperHigh);
    Require((low & 0xFFFFFFFFULL) == 0, "VCVTSD2SS did not preserve +0.0");
    RunReg(false, 0x8000000000000000ULL, 0, src1Low, src1High, low, high, upperLow, upperHigh);
    Require(static_cast<uint32_t>(low) == 0x80000000U,
            "VCVTSD2SS did not preserve -0.0");
    RunReg(true, 0x7F800000ULL, 0, src1Low, src1High, low, high, upperLow, upperHigh);
    Require(low == 0x7FF0000000000000ULL, "VCVTSS2SD did not preserve +infinity");
    RunReg(true, 0xFF800000ULL, 0, src1Low, src1High, low, high, upperLow, upperHigh);
    Require(low == 0xFFF0000000000000ULL, "VCVTSS2SD did not preserve -infinity");
    RunReg(false, 0x7FF0000000000000ULL, 0, src1Low, src1High, low, high, upperLow, upperHigh);
    Require(static_cast<uint32_t>(low) == 0x7F800000U, "VCVTSD2SS did not preserve +infinity");
    RunReg(false, 0xFFF0000000000000ULL, 0, src1Low, src1High, low, high, upperLow, upperHigh);
    Require(static_cast<uint32_t>(low) == 0xFF800000U, "VCVTSD2SS did not preserve -infinity");
    RunReg(true, 0x7FC12345ULL, 0, src1Low, src1High, low, high, upperLow, upperHigh);
    Require(std::isnan(AsDouble(low)) && high == src1High,
            "VCVTSS2SD did not convert a quiet NaN");
    RunReg(true, 0x7F812345ULL, 0, src1Low, src1High, low, high, upperLow, upperHigh);
    Require(std::isnan(AsDouble(low)), "VCVTSS2SD did not convert a signaling NaN");
    RunReg(false, 0x7FF8000000001234ULL, 0, src1Low, src1High, low, high, upperLow, upperHigh);
    Require(std::isnan(AsFloat(low)) && high == src1High,
            "VCVTSD2SS did not convert a quiet NaN");
    RunReg(false, 0x7FF0000000001234ULL, 0, src1Low, src1High, low, high, upperLow, upperHigh);
    Require(std::isnan(AsFloat(low)), "VCVTSD2SS did not convert a signaling NaN");

    // Denormals and overflow use the host MXCSR conversion semantics.
    RunReg(true, 0x00000001ULL, 0, src1Low, src1High, low, high, upperLow, upperHigh);
    Require(low == 0x36A0000000000000ULL, "VCVTSS2SD did not convert a float denormal");
    RunReg(false, 0x0000000000000001ULL, 0, src1Low, src1High, low, high, upperLow, upperHigh);
    Require((low & 0xFFFFFFFFULL) == 0,
            "VCVTSD2SS did not underflow a double denormal to zero");
    RunReg(false, 0x7FEFFFFFFFFFFFFFULL, 0, src1Low, src1High, low, high, upperLow, upperHigh);
    Require(static_cast<uint32_t>(low) == 0x7F800000U,
            "VCVTSD2SS did not convert large positive double to +infinity");
    RunReg(false, 0xFFEFFFFFFFFFFFFFULL, 0, src1Low, src1High, low, high, upperLow, upperHigh);
    Require(static_cast<uint32_t>(low) == 0xFF800000U,
            "VCVTSD2SS did not convert large negative double to -infinity");

    // Memory source forms.
    {
        Fixture f;
        Require(f.context.TryWriteUInt32(kData + 0x300, FloatBits(-7.5f)),
                "could not write VCVTSS2SD memory source");
        f.context.SetXmmRegister(1, src1Low, src1High);
        f.context.SetYmmUpper(0, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData + 0x300);
        code.insert(code.end(), {0xC5,0xF2,0x5A,0x00, 0xC3}); // vcvtss2sd xmm0,xmm1,[rax]
        f.WriteCode(code);
        f.Run();
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == DoubleBits(-7.5) && high == src1High &&
                upperLow == 0 && upperHigh == 0,
                "VCVTSS2SD memory source produced the wrong result");
    }
    {
        Fixture f;
        Require(f.context.TryWriteUInt64(kData + 0x308, DoubleBits(3.5)),
                "could not write VCVTSD2SS memory source");
        f.context.SetXmmRegister(1, src1Low, src1High);
        f.context.SetYmmUpper(0, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData + 0x308);
        code.insert(code.end(), {0xC5,0xF3,0x5A,0x00, 0xC3}); // vcvtsd2ss xmm0,xmm1,[rax]
        f.WriteCode(code);
        f.Run();
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(static_cast<uint32_t>(low) == FloatBits(3.5f) &&
                ((low >> 32) & 0xFFFFFFFFULL) == (src1Low >> 32) &&
                high == src1High && upperLow == 0 && upperHigh == 0,
                "VCVTSD2SS memory source produced the wrong result");
    }
    {
        Fixture f;
        f.WriteCode({0xC5,0xFE,0x5A,0xC2}); // VEX.256 form is not supported.
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        Require(!decoder.DecodeOne(*f.memory, kCode, ins, error),
                "VEX.256 VCVTSS2SD was accepted instead of rejected");
    }
}

void TestSimd() {
    {
        Fixture f;
        // Unaligned 16-byte load/store through checked vector helpers.
        for (int i = 0; i < 4; ++i) WriteF32(f.context, kData + 3 + i * 4, static_cast<float>(i + 1));
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData + 3);          // mov rax, src
        code.insert(code.end(), {0x0F, 0x10, 0x00}); // movups xmm0, [rax]
        WriteU64Imm(code, 0xB9, kData + 0x103);      // mov rcx, dst
        code.insert(code.end(), {0x0F, 0x11, 0x01, 0xC3}); // movups [rcx], xmm0; ret
        f.WriteCode(code);
        f.Run();
        for (int i = 0; i < 4; ++i)
            Require(ReadF32(f.context, kData + 0x103 + i * 4) == static_cast<float>(i + 1),
                    "unaligned MOVUPS round trip changed a lane");
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        Require((low & 0xFFFFFFFFULL) == 0x3F800000ULL &&
                (high >> 32) == 0x40800000ULL,
                "MOVUPS did not load the expected XMM lanes");
    }
    {
        Fixture f;
        f.WriteCode({0x48,0xB8,0x88,0x77,0x66,0x55,0x44,0x33,0x22,0x11,
                     0x66,0x48,0x0F,0x6E,0xC0,   // movq xmm0, rax
                     0x66,0x48,0x0F,0x7E,0xC1,   // movq rcx, xmm0
                     0x66,0x0F,0x6E,0xC8,       // movd xmm1, eax
                     0x66,0x0F,0x7E,0xCA,       // movd edx, xmm1
                     0xC3});
        f.Run();
        uint64_t low = 0, high = 0, low1 = 0, high1 = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetXmmRegister(1, low1, high1);
        Require(f.context.GetReg(CpuRegister::Rcx) == 0x1122334455667788ULL &&
                low == 0x1122334455667788ULL && high == 0,
                "MOVQ GPR<->XMM did not preserve the low 64 bits or zero the upper half");
        Require(f.context.GetReg(CpuRegister::Rdx) == 0x55667788ULL &&
                low1 == 0x55667788ULL && high1 == 0,
                "MOVD GPR<->XMM did not zero-extend or clear the upper lanes");
    }
    {
        Fixture f;
        for (int i = 0; i < 4; ++i) {
            WriteF32(f.context, kData + i * 4, static_cast<float>(i + 1));
            WriteF32(f.context, kData + 0x40 + i * 4, static_cast<float>((i + 1) * 10));
        }
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData);
        WriteU64Imm(code, 0xBB, kData + 0x40);
        WriteU64Imm(code, 0xB9, kData + 0x80);
        code.insert(code.end(), {
            0x0F,0x10,0x00,        // movups xmm0,[rax]
            0x0F,0x10,0x0B,        // movups xmm1,[rbx]
            0x0F,0x58,0xC1,        // addps xmm0,xmm1
            0x0F,0x11,0x01,        // movups [rcx],xmm0
            0x0F,0x10,0x00,        // movups xmm0,[rax]
            0x0F,0x10,0x0B,        // movups xmm1,[rbx]
            0x0F,0x59,0xC1,        // mulps xmm0,xmm1
            0x0F,0x11,0x41,0x40,   // movups [rcx+0x40],xmm0
            0xC3});
        f.WriteCode(code);
        f.Run();
        for (int i = 0; i < 4; ++i) {
            Require(ReadF32(f.context, kData + 0x80 + i * 4) == static_cast<float>((i + 1) * 11),
                    "ADDPS produced an incorrect lane");
            Require(ReadF32(f.context, kData + 0xC0 + i * 4) == static_cast<float>((i + 1) * (i + 1) * 10),
                    "MULPS produced an incorrect lane");
        }
    }
    {
        Fixture f;
        // Scalar ADDSD replaces only the low 64-bit lane; the upper lane that
        // MOVUPS loaded must survive the scalar operation.
        const double lhs = 1.5;
        const double rhs = 2.25;
        uint64_t lhsBits = 0;
        std::memcpy(&lhsBits, &lhs, sizeof(lhsBits));
        f.context.TryWriteUInt64(kData, lhsBits);
        f.context.TryWriteUInt64(kData + 8, 0xDEADBEEFCAFEBABEULL);
        uint64_t rhsBits = 0;
        std::memcpy(&rhsBits, &rhs, sizeof(rhsBits));
        f.context.TryWriteUInt64(kData + 0x80, rhsBits);
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData);
        WriteU64Imm(code, 0xBB, kData + 0x80);
        code.insert(code.end(), {
            0x0F,0x10,0x00,        // movups xmm0,[rax] (loads both lanes)
            0xF2,0x0F,0x10,0x0B,   // movsd xmm1,[rbx]
            0xF2,0x0F,0x58,0xC1,   // addsd xmm0,xmm1
            0xC3});
        f.WriteCode(code);
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        double result = 0;
        std::memcpy(&result, &low, sizeof(result));
        Require(result == 3.75, "ADDSD produced an incorrect scalar result");
        Require(high == 0xDEADBEEFCAFEBABEULL,
                "ADDSD did not preserve the upper 64-bit lane");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0xFFFFFFFF00000000ULL, 0x0F0F0F0F0F0F0F0FULL);
        f.context.SetXmmRegister(1, 0x00000000FFFFFFFFULL, 0xF0F0F0F0F0F0F0F0ULL);
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData + 0x100);
        code.insert(code.end(), {0x0F,0x57,0xC1, 0x0F,0x11,0x00, 0xC3});
        f.WriteCode(code);
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        Require(low == 0xFFFFFFFFFFFFFFFFULL && high == 0xFFFFFFFFFFFFFFFFULL,
                "XORPS did not produce the expected 128-bit result");
    }
    {
        Fixture f;
        f.context.rflags = 0x202 | kFlagSF | kFlagOF;
        WriteF32(f.context, kData, 1.0f);
        WriteF32(f.context, kData + 0x40, 2.0f);
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData);
        WriteU64Imm(code, 0xBB, kData + 0x40);
        code.insert(code.end(), {0xF3,0x0F,0x10,0x00, 0xF3,0x0F,0x10,0x0B, 0x0F,0x2E,0xC1, 0xC3});
        f.WriteCode(code);
        f.Run();
        const uint64_t flags = f.context.rflags;
        Require((flags & kFlagCF) != 0 && (flags & kFlagZF) == 0,
                "UCOMISS did not set CF/clear ZF for a less-than compare");
        Require((flags & (kFlagSF | kFlagOF | kFlagAF)) == 0,
                "UCOMISS did not clear OF/SF/AF");
    }
    {
        Fixture f;
        f.WriteCode({0x48,0xB8,0x00,0x00,0x00,0x00,0xFF,0xFF,0xFF,0x00, // 0x00FFFFFF00000000
                     0xF3,0x48,0x0F,0x2A,0xC0,   // cvtsi2ss xmm0, rax
                     0xF3,0x48,0x0F,0x2C,0xC0,   // cvttss2si rax, xmm0
                     0xF3,0x0F,0x5A,0xC1,       // cvtss2sd xmm0, xmm1
                     0xF2,0x0F,0x5A,0xC1,       // cvtsd2ss xmm0, xmm1
                     0xC3});
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0x00FFFFFF00000000ULL,
                "CVTSI2SS/CVTTSS2SI round trip lost integer precision");
    }
    {
        Fixture f;
        f.context.mxcsr = 0x7F80;
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData + 0x200);
        code.insert(code.end(), {0x0F,0xAE,0x18, 0x0F,0xAE,0x10, 0xC3}); // stmxcsr; ldmxcsr
        f.WriteCode(code);
        f.Run();
        uint32_t stored = 0;
        Require(f.context.TryReadUInt32(kData + 0x200, stored) && stored == 0x7F80,
                "STMXCSR did not store the guest control word");
        Require(f.context.mxcsr == 0x7F80, "LDMXCSR did not restore the guest MXCSR");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0x0000000200000001ULL, 0x0000000300000004ULL);
        f.context.SetXmmRegister(1, 0x0000000100000001ULL, 0x0000000100000001ULL);
        f.context.SetXmmRegister(3, 0, 0);
        f.context.SetXmmRegister(4, 1, 1);
        // paddd xmm0,xmm1; psubq xmm3,xmm4
        f.WriteCode({0x66,0x0F,0xFE,0xC1, 0x66,0x0F,0xFB,0xDC, 0xC3});
        f.Run();
        uint64_t low = 0, high = 0, low3 = 0, high3 = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetXmmRegister(3, low3, high3);
        Require(low == 0x0000000300000002ULL && high == 0x0000000400000005ULL,
                "PADDD produced an incorrect per-lane result");
        Require(low3 == 0xFFFFFFFFFFFFFFFFULL && high3 == 0xFFFFFFFFFFFFFFFFULL,
                "PSUBQ did not wrap the 64-bit lanes correctly");
    }
}

void TestVptest() {
    const uint64_t clearedFlags = kFlagOF | kFlagSF | kFlagAF | kFlagPF;
    auto RunVptest = [&](uint64_t src1Low, uint64_t src1High,
                         uint64_t src2Low, uint64_t src2High,
                         bool expectZF, bool expectCF) {
        Fixture f;
        f.context.SetXmmRegister(0, src1Low, src1High);
        f.context.SetXmmRegister(1, src2Low, src2High);
        f.context.rflags = 0x202 | clearedFlags;
        f.WriteCode({0xC4,0xE2,0x79,0x17,0xC1, 0xC3}); // vptest xmm0,xmm1; ret
        f.Run();
        const uint64_t flags = f.context.rflags;
        Require(((flags & kFlagZF) != 0) == expectZF &&
                ((flags & kFlagCF) != 0) == expectCF,
                "VPTEST produced incorrect ZF/CF flags");
        Require((flags & clearedFlags) == 0,
                "VPTEST did not clear OF/SF/AF/PF");
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        Require(low == src1Low && high == src1High,
                "VPTEST modified its first source register");
    };
    // Reached encoding: vptest xmm0, xmm0 (all zero sets ZF and CF).
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0, 0);
        f.context.rflags = 0x202 | clearedFlags;
        f.WriteCode({0xC4,0xE2,0x79,0x17,0xC0, 0xC3}); // vptest xmm0,xmm0; ret
        f.Run();
        Require((f.context.rflags & kFlagZF) != 0 &&
                (f.context.rflags & kFlagCF) != 0 &&
                (f.context.rflags & clearedFlags) == 0,
                "VPTEST all-zero operands did not set ZF/CF and clear OF/SF/AF/PF");
    }
    RunVptest(UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX, false, true);
    RunVptest(0xFF, 0, 0xFF00, 0, true, false);
    RunVptest(0x0F, 0, 0x13, 0, false, false);
    {
        // Memory source form: vptest xmm0, [rax].
        Fixture f;
        const std::array<uint8_t, 16> source{0x0F, 0, 0, 0, 0, 0, 0, 0,
                                             0, 0, 0, 0, 0, 0, 0, 0};
        Require(f.memory->TryWrite(kData, source.data(), source.size()),
                "could not write VPTEST memory source");
        f.context.SetXmmRegister(0, 0x13, 0);
        f.context.SetReg(CpuRegister::Rax, kData);
        f.context.rflags = 0x202 | clearedFlags;
        f.WriteCode({0xC4,0xE2,0x79,0x17,0x00, 0xC3}); // vptest xmm0,[rax]; ret
        f.Run();
        Require((f.context.rflags & kFlagZF) == 0 &&
                (f.context.rflags & kFlagCF) == 0 &&
                (f.context.rflags & clearedFlags) == 0,
                "VPTEST memory source produced incorrect flags");
    }
}

void TestVpcmpistrm() {
    constexpr uint64_t kArithmetic = kFlagCF | kFlagPF | kFlagAF | kFlagZF | kFlagSF | kFlagOF;
    auto MakeBytes = [](std::initializer_list<uint8_t> values) {
        std::array<uint8_t, 16> result{};
        size_t index = 0;
        for (const uint8_t value : values) {
            if (index < result.size()) result[index++] = value;
        }
        return result;
    };
    auto MakeWords = [](std::initializer_list<uint16_t> values) {
        std::array<uint8_t, 16> result{};
        size_t index = 0;
        for (const uint16_t value : values) {
            if (index < 8) std::memcpy(result.data() + index * 2, &value, 2);
            ++index;
        }
        return result;
    };
    {
        Fixture f;
        f.WriteCode({0xC4,0xE3,0x79,0x62,0xD2,0x78}); // vpcmpistrm xmm2,xmm2,0x78
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error), error);
        Require(ins.opcode == GuestOpcode::VectorMisc && ins.vex &&
                ins.vectorMisc == VectorMiscOp::Pcmpistrm && ins.operandCount == 3 &&
                ins.operands[0].kind == OperandKind::Xmm &&
                ins.operands[1].kind == OperandKind::Xmm &&
                ins.operands[2].immediate == 0x78,
                "VPCMPISTRM did not decode with two XMM sources and imm8");
    }
    auto RunRegister = [&](uint8_t src1Reg, uint8_t src2Reg,
                           const std::array<uint8_t, 16>& src1,
                           const std::array<uint8_t, 16>& src2,
                           uint8_t imm, const std::array<uint8_t, 16>& expected,
                           bool expectCF, bool expectZF, bool expectSF, bool expectOF,
                           const char* label) {
        Fixture f;
        SetXmmBytes(f.context, 0, MakeBytes({0xAA,0xAA,0xAA,0xAA,0xAA,0xAA,0xAA,0xAA,
                                             0xAA,0xAA,0xAA,0xAA,0xAA,0xAA,0xAA,0xAA}));
        SetXmmBytes(f.context, src1Reg, src1);
        if (src1Reg != src2Reg) SetXmmBytes(f.context, src2Reg, src2);
        f.context.SetYmmUpper(0, 0x1111111111111111ULL, 0x2222222222222222ULL);
        f.context.rflags = 0x202 | kArithmetic;
        const uint8_t modrm = static_cast<uint8_t>(0xC0 | (src1Reg << 3) | src2Reg);
        f.WriteCode({0xC4,0xE3,0x79,0x62,modrm,imm,0xC3});
        f.Run();
        Require(GetXmmBytes(f.context, 0) == expected,
                std::string("VPCMPISTRM XMM0 mask mismatch: ") + label);
        const uint64_t expectedFlags = (expectCF ? kFlagCF : 0) |
            (expectZF ? kFlagZF : 0) | (expectSF ? kFlagSF : 0) |
            (expectOF ? kFlagOF : 0);
        Require((f.context.rflags & kArithmetic) == expectedFlags,
                std::string("VPCMPISTRM flags mismatch: ") + label);
        Require((f.context.rflags & 0x202) == 0x202,
                "VPCMPISTRM changed non-arithmetic flags");
        uint64_t upperLow = 0, upperHigh = 0;
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(upperLow == 0 && upperHigh == 0,
                std::string("VPCMPISTRM did not clear the VEX upper lane: ") + label);
    };
    const auto pattern1 = MakeBytes({1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16});
    const auto pattern2 = MakeBytes({1,9,3,8,5,6,7,8,9,10,11,12,13,14,15,99});
    auto partialByteMask = MakeBytes({});
    partialByteMask[1] = 0xFF;
    partialByteMask[3] = 0xFF;
    partialByteMask[15] = 0xFF;
    // Equal-each bytes, masked-negative polarity, byte/word mask (imm 0x78).
    RunRegister(2, 1, pattern1, pattern2, 0x78, partialByteMask,
                true, false, false, false, "equal-each 0x78 byte mask");
    // Same comparison with output selection bit clear: bit mask in low bits.
    auto partialBitMask = MakeBytes({});
    partialBitMask[0] = 0x0A; // bits 1, 3, 15 -> 0x800A
    partialBitMask[1] = 0x80;
    RunRegister(2, 1, pattern1, pattern2, 0x38, partialBitMask,
                true, false, false, false, "equal-each 0x38 bit mask");
    {
        const auto src1 = MakeBytes({'a','b',0,'d','e','f','g','h','i','j','k','l','m','n','o','p'});
        const auto src2 = MakeBytes({'a','X','c','d','e','f','g','h','i','j','k','l','m','n','o','p'});
        auto expected = MakeBytes({});
        for (size_t i = 1; i < 16; ++i) expected[i] = 0xFF;
        RunRegister(2, 1, src1, src2, 0x78, expected,
                    true, false, true, false, "zero in src1");
    }
    {
        const auto src1 = MakeBytes({'a','b','c','d','e','f','g','h','i','j','k','l','m','n','o','p'});
        const auto src2 = MakeBytes({'a','X',0,'d','e','f','g','h','i','j','k','l','m','n','o','p'});
        auto expected = MakeBytes({});
        expected[1] = 0xFF;
        RunRegister(2, 1, src1, src2, 0x78, expected,
                    true, true, false, false, "zero in src2");
    }
    {
        const auto src1 = MakeBytes({1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16});
        const auto src2 = MakeBytes({17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32});
        auto expected = MakeBytes({});
        for (auto& byte : expected) byte = 0xFF;
        RunRegister(2, 1, src1, src2, 0x78, expected,
                    true, false, false, true, "no match");
    }
    {
        // Reached encoding: vpcmpistrm xmm2, xmm2, 0x78 with identical data.
        RunRegister(2, 2, pattern1, pattern1, 0x78, MakeBytes({}),
                    false, false, false, false, "full match");
    }
    {
        // Equal-any bytes, positive polarity, bit-mask output (imm 0x00).
        const auto src1 = MakeBytes({'a','e','i','o','u','x','x','x','x','x','x','x','x','x','x','x'});
        const auto src2 = MakeBytes({'a','b','e','z','i','z','o','z','u','z','x','z','z','z','z','z'});
        auto expected = MakeBytes({});
        expected[0] = 0x55;
        expected[1] = 0x05;
        RunRegister(2, 1, src1, src2, 0x00, expected,
                    true, false, false, true, "equal any");
    }
    {
        // Ranges on signed words, positive polarity, bit-mask output (imm 0x07).
        const auto src1 = MakeWords({static_cast<uint16_t>(-10), 5, 1, 2, 3, 4, 5, 6});
        const auto src2 = MakeWords({static_cast<uint16_t>(-1), 3, 10,
                                     static_cast<uint16_t>(-20), 7, 8, 9, 11});
        auto expected = MakeBytes({});
        expected[0] = 0x03;
        RunRegister(2, 1, src1, src2, 0x07, expected,
                    true, false, false, true, "signed word ranges");
    }
    {
        // Ranges on unsigned words, positive polarity, bit-mask output (imm 0x05).
        const auto src1 = MakeWords({10, 20, 30, 40, 50, 60, 70, 80});
        const auto src2 = MakeWords({5, 10, 15, 20, 25, 30, 35, 40});
        auto expected = MakeBytes({});
        expected[0] = 0xEE;
        RunRegister(2, 1, src1, src2, 0x05, expected,
                    true, false, false, false, "unsigned word ranges");
    }
    {
        // Equal-ordered bytes with an implicit length, byte mask (imm 0x4C).
        const auto src1 = MakeBytes({'a','b','c',0});
        const auto src2 = MakeBytes({'z','a','b','c','x','a','b','c','q',
                                     'z','z','z','z','z','z','z'});
        auto expected = MakeBytes({});
        expected[1] = 0xFF;
        expected[5] = 0xFF;
        RunRegister(2, 1, src1, src2, 0x4C, expected,
                    true, false, true, false, "equal ordered");
    }
    {
        // Memory second source form: vpcmpistrm xmm2, [rax], 0x78.
        Fixture f;
        SetXmmBytes(f.context, 2, pattern1);
        Require(f.memory->TryWrite(kData, pattern2.data(), pattern2.size()),
                "could not write VPCMPISTRM memory source");
        SetXmmBytes(f.context, 0, MakeBytes({0xAA,0xAA,0xAA,0xAA,0xAA,0xAA,0xAA,0xAA,
                                             0xAA,0xAA,0xAA,0xAA,0xAA,0xAA,0xAA,0xAA}));
        f.context.SetReg(CpuRegister::Rax, kData);
        f.context.rflags = 0x202 | kArithmetic;
        f.WriteCode({0xC4,0xE3,0x79,0x62,0x10,0x78,0xC3}); // vpcmpistrm xmm2,[rax],0x78; ret
        f.Run();
        Require(GetXmmBytes(f.context, 0) == partialByteMask,
                "VPCMPISTRM memory source produced the wrong mask");
        Require((f.context.rflags & kArithmetic) == kFlagCF,
                "VPCMPISTRM memory source produced the wrong flags");
    }
}

void TestVpcmpistri() {
    constexpr uint64_t kArithmetic = kFlagCF | kFlagPF | kFlagAF | kFlagZF | kFlagSF | kFlagOF;
    auto MakeBytes = [](std::initializer_list<uint8_t> values) {
        std::array<uint8_t, 16> result{};
        size_t index = 0;
        for (const uint8_t value : values) {
            if (index < result.size()) result[index++] = value;
        }
        return result;
    };
    auto MakeWords = [](std::initializer_list<uint16_t> values) {
        std::array<uint8_t, 16> result{};
        size_t index = 0;
        for (const uint16_t value : values) {
            if (index < 8) std::memcpy(result.data() + index * 2, &value, 2);
            ++index;
        }
        return result;
    };
    {
        Fixture f;
        f.WriteCode({0xC4,0xE3,0x79,0x63,0xD2,0x38}); // vpcmpistri xmm2,xmm2,0x38
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error), error);
        Require(ins.opcode == GuestOpcode::VectorMisc && ins.vex &&
                ins.vectorMisc == VectorMiscOp::Pcmpistri && ins.operandCount == 3 &&
                ins.operands[0].kind == OperandKind::Xmm && ins.operands[0].reg == 2 &&
                ins.operands[1].kind == OperandKind::Xmm && ins.operands[1].reg == 2 &&
                ins.operands[2].immediate == 0x38,
                "VPCMPISTRI 0x38 did not decode with two XMM sources and imm8");
    }
    {
        Fixture f;
        f.WriteCode({0xC4,0xE3,0x79,0x63,0xC8,0x00}); // vpcmpistri xmm1,xmm0,0x00
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error), error);
        Require(ins.opcode == GuestOpcode::VectorMisc && ins.vex &&
                ins.vectorMisc == VectorMiscOp::Pcmpistri && ins.operandCount == 3 &&
                ins.operands[0].kind == OperandKind::Xmm && ins.operands[0].reg == 1 &&
                ins.operands[1].kind == OperandKind::Xmm && ins.operands[1].reg == 0 &&
                ins.operands[2].immediate == 0x00,
                "VPCMPISTRI 0x00 did not decode as xmm1, xmm0, 0x00");
    }
    auto RunRegister = [&](uint8_t src1Reg, uint8_t src2Reg,
                           const std::array<uint8_t, 16>& src1,
                           const std::array<uint8_t, 16>& src2,
                           uint8_t imm, uint64_t expectedIndex,
                           bool expectCF, bool expectZF, bool expectSF, bool expectOF,
                           const char* label) {
        Fixture f;
        SetXmmBytes(f.context, src1Reg, src1);
        if (src1Reg != src2Reg) SetXmmBytes(f.context, src2Reg, src2);
        f.context.SetReg(CpuRegister::Rcx, 0xFFFFFFFFDEADBEEFULL);
        f.context.rflags = 0x202 | kArithmetic;
        const uint8_t modrm = static_cast<uint8_t>(0xC0 | (src1Reg << 3) | src2Reg);
        f.WriteCode({0xC4,0xE3,0x79,0x63,modrm,imm,0xC3});
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == expectedIndex,
                std::string("VPCMPISTRI ECX mismatch: ") + label);
        const uint64_t expectedFlags = (expectCF ? kFlagCF : 0) |
            (expectZF ? kFlagZF : 0) | (expectSF ? kFlagSF : 0) |
            (expectOF ? kFlagOF : 0);
        Require((f.context.rflags & kArithmetic) == expectedFlags,
                std::string("VPCMPISTRI flags mismatch: ") + label);
        Require((f.context.rflags & 0x202) == 0x202,
                std::string("VPCMPISTRI changed non-arithmetic flags: ") + label);
    };
    const auto letters = MakeBytes({'a','b','c','d','e','f','g','h',
                                    'i','j','k','l','m','n','o','p'});
    // Reached encoding vpcmpistri xmm1, xmm0, 0x00: equal-any match at index 0.
    RunRegister(1, 0, letters,
                MakeBytes({'a','Q','R','S','T','U','V','W','X','Y','Z','0','1','2','3','4'}),
                0x00, 0, true, false, false, true, "match at index 0");
    // Equal-any match in the middle at index 7.
    RunRegister(1, 0, letters,
                MakeBytes({'Q','R','S','T','U','V','W','h','X','Y','Z','0','1','2','3','4'}),
                0x00, 7, true, false, false, false, "match in middle");
    // Equal-any with no overlap: ECX = 16 and all arithmetic flags clear.
    RunRegister(1, 0, letters,
                MakeBytes({'Q','R','S','T','U','V','W','X','Y','Z','0','1','2','3','4','5'}),
                0x00, 16, false, false, false, false, "no match");
    const auto pattern1 = MakeBytes({1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16});
    const auto pattern2 = MakeBytes({1,9,3,8,5,6,7,8,9,10,11,12,13,14,15,99});
    // Reached encoding vpcmpistri xmm2, xmm2, 0x38: identical full sources
    // under masked-negative polarity produce no bits, so ECX = 16.
    RunRegister(2, 2, pattern1, pattern1, 0x38, 16,
                false, false, false, false, "reached 0x38 no set bits");
    // Equal-each masked-negative 0x38 on differing full sources: bits 1,3,15,
    // so the least-significant index is 1.
    RunRegister(2, 1, pattern1, pattern2, 0x38, 1,
                true, false, false, false, "equal-each 0x38 LSB index");
    {
        const auto src1 = MakeBytes({'a','b',0,'d','e','f','g','h','i','j','k','l','m','n','o','p'});
        const auto src2 = MakeBytes({'a','X','c','d','e','f','g','h','i','j','k','l','m','n','o','p'});
        RunRegister(2, 1, src1, src2, 0x38, 1,
                    true, false, true, false, "zero in src1");
    }
    {
        const auto src1 = MakeBytes({'a','b','c','d','e','f','g','h','i','j','k','l','m','n','o','p'});
        const auto src2 = MakeBytes({'a','X',0,'d','e','f','g','h','i','j','k','l','m','n','o','p'});
        RunRegister(2, 1, src1, src2, 0x38, 1,
                    true, true, false, false, "zero in src2");
    }
    // imm8 bit 6 set selects the most-significant set bit: bits 1,3,15 -> 15.
    RunRegister(2, 1, pattern1, pattern2, 0x78, 15,
                true, false, false, false, "most-significant selection");
    {
        // Equal-each words with positive polarity (imm 0x09): match at word 3.
        const auto src1 = MakeWords({0x1111,0x2222,0x3333,0x4444,0x5555,0x6666,0x7777,0x8888});
        const auto src2 = MakeWords({0x9999,0x9999,0x9999,0x4444,0x9999,0x9999,0x9999,0x9999});
        RunRegister(2, 1, src1, src2, 0x09, 3,
                    true, false, false, false, "word middle index");
    }
    {
        // Memory second source form: vpcmpistri xmm2, [rax], 0x38.
        Fixture f;
        SetXmmBytes(f.context, 2, pattern1);
        Require(f.memory->TryWrite(kData, pattern2.data(), pattern2.size()),
                "could not write VPCMPISTRI memory source");
        f.context.SetReg(CpuRegister::Rax, kData);
        f.context.SetReg(CpuRegister::Rcx, 0xFFFFFFFFDEADBEEFULL);
        f.context.rflags = 0x202 | kArithmetic;
        f.WriteCode({0xC4,0xE3,0x79,0x63,0x10,0x38,0xC3}); // vpcmpistri xmm2,[rax],0x38; ret
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 1,
                "VPCMPISTRI memory source produced the wrong index");
        Require((f.context.rflags & kArithmetic) == kFlagCF,
                "VPCMPISTRI memory source produced the wrong flags");
        Require((f.context.rflags & 0x202) == 0x202,
                "VPCMPISTRI memory source changed non-arithmetic flags");
    }
}

void TestVpcmpestri() {
    constexpr uint64_t kArithmetic = kFlagCF | kFlagPF | kFlagAF | kFlagZF | kFlagSF | kFlagOF;
    auto MakeBytes = [](std::initializer_list<uint8_t> values) {
        std::array<uint8_t, 16> result{};
        size_t index = 0;
        for (const uint8_t value : values) {
            if (index < result.size()) result[index++] = value;
        }
        return result;
    };
    {
        // Reached encoding: vpcmpestri xmm1, xmm2, 0x08.
        Fixture f;
        f.WriteCode({0xC4,0xE3,0x79,0x61,0xCA,0x08});
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error), error);
        Require(ins.opcode == GuestOpcode::VectorMisc && ins.vex &&
                ins.vectorMisc == VectorMiscOp::Pcmpestri && ins.operandCount == 3 &&
                ins.operands[0].kind == OperandKind::Xmm && ins.operands[0].reg == 1 &&
                ins.operands[1].kind == OperandKind::Xmm && ins.operands[1].reg == 2 &&
                ins.operands[2].immediate == 0x08,
                "VPCMPESTRI 0x08 did not decode as xmm1, xmm2, 0x08");
    }
    auto RunRegister = [&](uint8_t src1Reg, uint8_t src2Reg,
                           const std::array<uint8_t, 16>& src1,
                           const std::array<uint8_t, 16>& src2,
                           uint32_t eaxLength, uint32_t edxLength,
                           uint8_t imm, uint64_t expectedIndex,
                           bool expectCF, bool expectZF, bool expectSF, bool expectOF,
                           const char* label) {
        Fixture f;
        SetXmmBytes(f.context, src1Reg, src1);
        if (src1Reg != src2Reg) SetXmmBytes(f.context, src2Reg, src2);
        // Set nonzero upper halves so the implementation must read EAX/EDX,
        // not RAX/RDX.
        f.context.SetReg(CpuRegister::Rax, 0x1234567800000000ULL | eaxLength);
        f.context.SetReg(CpuRegister::Rdx, 0x9ABCDEF000000000ULL | edxLength);
        f.context.SetReg(CpuRegister::Rcx, 0xFFFFFFFFDEADBEEFULL);
        f.context.rflags = 0x202 | kArithmetic;
        const uint8_t modrm = static_cast<uint8_t>(0xC0 | (src1Reg << 3) | src2Reg);
        f.WriteCode({0xC4,0xE3,0x79,0x61,modrm,imm,0xC3});
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == expectedIndex,
                std::string("VPCMPESTRI ECX mismatch: ") + label);
        const uint64_t expectedFlags = (expectCF ? kFlagCF : 0) |
            (expectZF ? kFlagZF : 0) | (expectSF ? kFlagSF : 0) |
            (expectOF ? kFlagOF : 0);
        Require((f.context.rflags & kArithmetic) == expectedFlags,
                std::string("VPCMPESTRI flags mismatch: ") + label);
        Require((f.context.rflags & 0x202) == 0x202,
                std::string("VPCMPESTRI changed non-arithmetic flags: ") + label);
    };
    const auto base = MakeBytes({1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16});
    auto Different = [&](const std::array<uint8_t, 16>& src) {
        auto out = src;
        for (auto& byte : out) byte = static_cast<uint8_t>(byte + 1);
        return out;
    };
    // Reached encoding with equal-each bytes (0x08): match at index 0 sets
    // OF from IntRes2[0] and CF from the nonzero mask.
    RunRegister(1, 2, base, base, 16, 16, 0x08, 0,
                true, false, false, true, "match at index 0");
    {
        // A zero at index 2 in src2 must not terminate an explicit string;
        // the match at index 5 remains valid.
        auto src2 = Different(base);
        src2[2] = 0;
        src2[5] = base[5];
        RunRegister(1, 2, base, src2, 16, 16, 0x08, 5,
                    true, false, false, false, "match in middle");
    }
    {
        const auto src2 = Different(base);
        RunRegister(1, 2, base, src2, 16, 16, 0x08, 16,
                    false, false, false, false, "no match");
    }
    {
        // Negative EAX is interpreted as -(-4) = 4. The match at index 6 is
        // beyond that length and invalid; SF reports src1 length below 16.
        auto src2 = Different(base);
        src2[1] = base[1];
        src2[6] = base[6];
        RunRegister(1, 2, base, src2, static_cast<uint32_t>(-4), 16, 0x08, 1,
                    true, false, true, false, "negative src1 length");
    }
    {
        // Negative EDX is interpreted as -(-3) = 3. The match at index 7 is
        // beyond that length and invalid; ZF reports src2 length below 16.
        auto src2 = Different(base);
        src2[2] = base[2];
        src2[7] = base[7];
        RunRegister(1, 2, base, src2, 16, static_cast<uint32_t>(-3), 0x08, 2,
                    true, true, false, false, "negative src2 length");
    }
    {
        // Length above 16 saturates to 16: index 15 is valid.
        auto src2 = Different(base);
        src2[15] = base[15];
        RunRegister(1, 2, base, src2, 100, 100, 0x08, 15,
                    true, false, false, false, "length above 16");
    }
    {
        // src1 length below 16: only indices 0..2 are valid; match at 2 sets
        // SF, and a later match at 7 is invalid.
        auto src2 = Different(base);
        src2[2] = base[2];
        src2[7] = base[7];
        RunRegister(1, 2, base, src2, 3, 16, 0x08, 2,
                    true, false, true, false, "src1 length below 16");
    }
    {
        // src2 length below 16: only indices 0..4 are valid; match at 1 sets
        // ZF, and a later match at 7 is invalid.
        auto src2 = Different(base);
        src2[1] = base[1];
        src2[7] = base[7];
        RunRegister(1, 2, base, src2, 16, 5, 0x08, 1,
                    true, true, false, false, "src2 length below 16");
    }
    {
        // Most-significant selection: imm8 bit 6 is set (0x48). Matches at
        // indices 1, 3 and 15 select 15; IntRes2[0] is clear so OF is clear.
        auto src2 = Different(base);
        src2[1] = base[1];
        src2[3] = base[3];
        src2[15] = base[15];
        RunRegister(1, 2, base, src2, 16, 16, 0x48, 15,
                    true, false, false, false, "most-significant selection");
    }
    {
        // Memory second source form: vpcmpestri xmm1, [rbx], 0x08. EAX/EDX
        // hold the explicit lengths, so the address uses a different register.
        Fixture f;
        SetXmmBytes(f.context, 1, base);
        auto memorySource = Different(base);
        memorySource[4] = base[4];
        Require(f.memory->TryWrite(kData, memorySource.data(), memorySource.size()),
                "could not write VPCMPESTRI memory source");
        f.context.SetReg(CpuRegister::Rbx, kData);
        f.context.SetReg(CpuRegister::Rax, 16);
        f.context.SetReg(CpuRegister::Rdx, 16);
        f.context.SetReg(CpuRegister::Rcx, 0xFFFFFFFFDEADBEEFULL);
        f.context.rflags = 0x202 | kArithmetic;
        f.WriteCode({0xC4,0xE3,0x79,0x61,0x0B,0x08,0xC3}); // vpcmpestri xmm1,[rbx],0x08; ret
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 4,
                "VPCMPESTRI memory source produced the wrong index");
        Require((f.context.rflags & kArithmetic) == kFlagCF,
                "VPCMPESTRI memory source produced the wrong flags");
        Require((f.context.rflags & 0x202) == 0x202,
                "VPCMPESTRI memory source changed non-arithmetic flags");
    }
}

void TestVectorFault() {
    {
        Fixture f;
        f.WriteCode({0x48,0x31,0xC0, 0x0F,0x10,0x00, 0xC3}); // xor rax,rax; movups xmm0,[rax]; ret
        HLE::OrbisGen2Result result{};
        Require(f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result),
                "unmapped vector load did not complete as a guest fault");
        Require(result == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT &&
                f.backend.LastError().find("Checked guest memory access failed") != std::string::npos,
                "unmapped vector load did not use the unified memory-fault result");
    }
    {
        Fixture g;
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData + 2);
        code.insert(code.end(), {0x0F,0x28,0x00, 0xC3}); // movaps xmm0,[rax] (unaligned)
        g.WriteCode(code);
        HLE::OrbisGen2Result alignedResult{};
        Require(g.backend.TryExecute(g.context, kCode, Generation::Gen5, {}, {}, {}, alignedResult),
                "unaligned MOVAPS did not complete as a guest fault");
        Require(alignedResult == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT,
                "unaligned MOVAPS was not rejected");
    }
    {
        Fixture g;
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData + 0xFFFC);
        code.insert(code.end(), {0x0F,0x10,0x00, 0xC3}); // movups xmm0,[rax] crossing page end
        g.WriteCode(code);
        HLE::OrbisGen2Result crossResult{};
        Require(g.backend.TryExecute(g.context, kCode, Generation::Gen5, {}, {}, {}, crossResult),
                "page-crossing vector load did not complete as a guest fault");
        Require(crossResult == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT,
                "page-crossing vector load was not rejected");
    }
    {
        Fixture g;
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData + 0x20000);
        code.insert(code.end(), {0xC4,0xE3,0x71,0x21,0x00,0x00, 0xC3}); // vinsertps xmm0,xmm1,[rax],0
        g.WriteCode(code);
        HLE::OrbisGen2Result result{};
        Require(g.backend.TryExecute(g.context, kCode, Generation::Gen5, {}, {}, {}, result),
                "unmapped VINSERTPS source did not complete as a guest fault");
        Require(result == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT,
                "unmapped VINSERTPS source was not reported as a memory fault");
        Require(g.backend.LastError().find("address 0x0,") == std::string::npos,
                "VINSERTPS fault lost the rejected source address");
    }
}

void TestCmov() {
    {
        Fixture f;
        f.WriteCode({0x48,0x39,0xD8, 0x48,0x0F,0x44,0xCA, 0xC3}); // cmp rax,rbx; cmovz rcx,rdx
        f.context.SetReg(CpuRegister::Rax, 7);
        f.context.SetReg(CpuRegister::Rbx, 7);
        f.context.SetReg(CpuRegister::Rcx, 0x1111);
        f.context.SetReg(CpuRegister::Rdx, 0x2222);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 0x2222,
                "CMOVZ did not move when ZF was set");
    }
    {
        Fixture f;
        f.WriteCode({0x48,0x39,0xD8, 0x48,0x0F,0x45,0xCA, 0xC3}); // cmp rax,rbx; cmovnz rcx,rdx
        f.context.SetReg(CpuRegister::Rax, 1);
        f.context.SetReg(CpuRegister::Rbx, 2);
        f.context.SetReg(CpuRegister::Rcx, 0x1111);
        f.context.SetReg(CpuRegister::Rdx, 0x2222);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 0x2222,
                "CMOVNZ did not move when ZF was clear");
    }
    {
        Fixture f;
        f.WriteCode({0x4D,0x85,0xF6,0xC3}); // test r14,r14; ret
        f.context.SetReg(CpuRegister::R14, 0x1900000000ULL);
        f.Run();
        Require((f.context.rflags & kFlagZF) == 0,
                "64-bit TEST set ZF for a nonzero high dword");
    }
    {
        Fixture f;
        f.WriteCode({0x4D,0x85,0xF6, 0x0F,0x9E,0xC0, 0xC3}); // test r14,r14; setle al; ret
        f.context.SetReg(CpuRegister::R14, 0x1900000000ULL);
        f.Run();
        Require((f.context.GetReg(CpuRegister::Rax) & 0xFF) == 0,
                "SETLE materialized true for a positive 64-bit value");
    }
    {
        // PPSA03130 fault block: a positive 64-bit value must not satisfy
        // signed CMOVLE. A 32-bit TEST would see the low dword as zero and
        // wrongly move the full value into R15.
        Fixture f;
        f.WriteCode({0x41,0xBF,0x01,0x00,0x00,0x00, 0x4D,0x85,0xF6,
                     0x4D,0x0F,0x4E,0xFE, 0x4D,0x0F,0xAF,0xFB, 0xC3});
        f.context.SetReg(CpuRegister::R14, 0x1900000000ULL);
        f.context.SetReg(CpuRegister::R11, 0x12C);
        f.Run();
        Require(f.context.GetReg(CpuRegister::R15) == 0x12C,
                "64-bit TEST/CMOVLE moved a positive value (PPSA03130 regression)");
    }
    {
        Fixture f;
        f.WriteCode({0x48,0x39,0xD8, 0x48,0x0F,0x4C,0xCA, 0xC3}); // cmp rax,rbx; cmovl rcx,rdx
        f.context.SetReg(CpuRegister::Rax, static_cast<uint64_t>(-1));
        f.context.SetReg(CpuRegister::Rbx, 1);
        f.context.SetReg(CpuRegister::Rcx, 0x1111);
        f.context.SetReg(CpuRegister::Rdx, 0x2222);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 0x2222,
                "CMOVL did not move for a negative 64-bit comparison");
    }
    {
        Fixture f;
        f.WriteCode({0x48,0x39,0xD8, 0x48,0x0F,0x4D,0xCA, 0xC3}); // cmp rax,rbx; cmovge rcx,rdx
        f.context.SetReg(CpuRegister::Rax, static_cast<uint64_t>(-1));
        f.context.SetReg(CpuRegister::Rbx, 1);
        f.context.SetReg(CpuRegister::Rcx, 0x1111);
        f.context.SetReg(CpuRegister::Rdx, 0x2222);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 0x1111,
                "CMOVGE moved for a negative 64-bit comparison");
    }
    {
        Fixture f;
        f.WriteCode({0x48,0x39,0xD8, 0x48,0x0F,0x4F,0xCA, 0xC3}); // cmp rax,rbx; cmovg rcx,rdx
        f.context.SetReg(CpuRegister::Rax, 2);
        f.context.SetReg(CpuRegister::Rbx, 1);
        f.context.SetReg(CpuRegister::Rcx, 0x1111);
        f.context.SetReg(CpuRegister::Rdx, 0x2222);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 0x2222,
                "CMOVG did not move for a positive 64-bit comparison");
    }
    {
        Fixture f;
        f.WriteCode({0x48,0x39,0xD8, 0x48,0x0F,0x44,0x0E, 0xC3}); // cmp rax,rbx; cmovz rcx,[rsi]
        f.context.SetReg(CpuRegister::Rax, 5);
        f.context.SetReg(CpuRegister::Rbx, 5);
        f.context.SetReg(CpuRegister::Rcx, 0x1111);
        f.context.SetReg(CpuRegister::Rsi, kData + 0x40);
        Require(f.context.TryWriteUInt64(kData + 0x40, 0xABCDEF), "could not write CMOV memory source");
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 0xABCDEF,
                "CMOVZ with a memory source did not load the source operand");
    }
}

void TestSetcc() {
    struct SetccCase {
        uint8_t opcode;
        Condition condition;
        uint64_t trueFlags;
        uint64_t falseFlags;
    };
    const uint64_t base = 0x202 | kFlagAF;
    const SetccCase cases[] = {
        {0x90, Condition::Overflow, base | kFlagOF, base},
        {0x91, Condition::NoOverflow, base, base | kFlagOF},
        {0x92, Condition::Below, base | kFlagCF, base},
        {0x93, Condition::AboveOrEqual, base, base | kFlagCF},
        {0x94, Condition::Equal, base | kFlagZF, base},
        {0x95, Condition::NotEqual, base, base | kFlagZF},
        {0x96, Condition::BelowOrEqual, base | kFlagCF, base},
        {0x97, Condition::Above, base, base | kFlagCF},
        {0x98, Condition::Sign, base | kFlagSF, base},
        {0x99, Condition::NoSign, base, base | kFlagSF},
        {0x9A, Condition::Parity, base | kFlagPF, base},
        {0x9B, Condition::NoParity, base, base | kFlagPF},
        {0x9C, Condition::Less, base | kFlagSF, base},
        {0x9D, Condition::GreaterOrEqual, base, base | kFlagSF},
        {0x9E, Condition::LessOrEqual, base | kFlagZF, base},
        {0x9F, Condition::Greater, base, base | kFlagZF},
    };

    for (const auto& test : cases) {
        Fixture f;
        const uint64_t initialValue = 0x11223344556677A5ULL;
        const uint64_t upperBits = initialValue & ~0xFFULL;
        f.WriteCode({0x0F, test.opcode, 0xC0, 0xC3});
        f.WriteCode({0x0F, test.opcode, 0x47, 0x01, 0xC3}, kCode + 0x100); // setcc [rdi+1]; ret

        InstructionDecoder decoder;
        DecodedInstruction decoded;
        std::string error;
        Require(decoder.DecodeOne(*f.memory, kCode, decoded, error),
                "SETcc opcode 0F " + std::to_string(test.opcode) + " failed to decode: " + error);
        Require(decoded.opcode == GuestOpcode::Setcc && decoded.condition == test.condition &&
                decoded.operandCount == 1 && decoded.operands[0].kind == OperandKind::Register &&
                decoded.operands[0].width == 8,
                "SETcc opcode 0F " + std::to_string(test.opcode) + " decoded wrong metadata");

        for (unsigned pass = 0; pass < 2; ++pass) {
            const uint64_t flags = pass == 0 ? test.trueFlags : test.falseFlags;
            const uint64_t expectedByte = pass == 0 ? 1 : 0;

            f.context.SetReg(CpuRegister::Rsp, kStack + 0x8000);
            Require(f.context.TryWriteUInt64(kStack + 0x8000, kReturnToHost),
                    "could not reset SETcc fixture stack");
            f.context.SetReg(CpuRegister::Rax, initialValue);
            f.context.rflags = flags;
            f.Run();
            Require(f.context.GetReg(CpuRegister::Rax) == (upperBits | expectedByte),
                    "SETcc opcode 0F " + std::to_string(test.opcode) +
                    " wrote the wrong value or changed upper register bits");
            Require((f.context.rflags & 0xFFFULL) == flags,
                    "SETcc opcode 0F " + std::to_string(test.opcode) + " changed flags");

            constexpr uint64_t kMemoryAddress = kData + 0x180;
            const uint8_t poison[] = {0xAA, 0x55, 0xBB};
            Require(f.memory->TryWrite(kMemoryAddress, poison, sizeof(poison)),
                    "could not poison SETcc memory destination");
            f.context.SetReg(CpuRegister::Rsp, kStack + 0x8000);
            Require(f.context.TryWriteUInt64(kStack + 0x8000, kReturnToHost),
                    "could not reset SETcc memory fixture stack");
            f.context.SetReg(CpuRegister::Rdi, kMemoryAddress);
            f.context.rflags = flags;
            f.Run(kCode + 0x100);
            std::array<uint8_t, 3> bytes{};
            Require(f.memory->TryRead(kMemoryAddress, bytes.data(), bytes.size()),
                    "could not read SETcc memory destination");
            Require(bytes[0] == 0xAA && bytes[1] == expectedByte && bytes[2] == 0xBB,
                    "SETcc memory form did not write exactly one byte");
            Require((f.context.rflags & 0xFFFULL) == flags,
                    "SETcc memory form changed flags");
        }
    }
}

void TestRorx() {
    {
        Fixture f;
        f.WriteCode({0xC4,0xE3,0xFB,0xF0,0xC1,0x08, 0xC3}); // rorx rax,rcx,8; ret
        f.context.SetReg(CpuRegister::Rcx, 0x0123456789ABCDEFULL);
        f.context.rflags = 0x202 | kFlagCF | kFlagZF;
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0xEF0123456789ABCDULL,
                "RORX 64-bit did not rotate the source right by imm8");
        Require(f.context.rflags == (0x202 | kFlagCF | kFlagZF),
                "RORX changed the arithmetic flags");
    }
    {
        Fixture f;
        f.WriteCode({0xC4,0xE3,0x7B,0xF0,0xD1,0x08, 0xC3}); // rorx edx,ecx,8; ret
        f.context.SetReg(CpuRegister::Rcx, 0x1111111189ABCDEFULL);
        f.context.SetReg(CpuRegister::Rdx, 0xFFFFFFFFFFFFFFFFULL);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rdx) == 0xEF89ABCDULL,
                "RORX 32-bit did not rotate or zero-extend the destination");
    }
    {
        Fixture f;
        const uint64_t source = 0x8000000000000001ULL;
        Require(f.memory->TryWrite(kData + 0x40, reinterpret_cast<const uint8_t*>(&source),
                    sizeof(source)), "could not write the RORX memory source");
        f.context.SetReg(CpuRegister::Rax, kData + 0x40);
        // Exact reached encoding: c4 e3 fb f0 10 04 = rorx rdx, [rax], 4.
        f.WriteCode({0xC4,0xE3,0xFB,0xF0,0x10,0x04, 0xC3});
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rdx) == 0x1800000000000000ULL,
                "RORX memory source rotation was incorrect");
    }
}

void TestCvtps2pd() {
    if (!HostSupportsAvx()) {
        std::cout << "SKIP: host CPU does not expose AVX state\n";
        return;
    }
    auto FloatBits = [](float value) {
        uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        return bits;
    };
    auto DoubleBits = [](double value) {
        uint64_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        return bits;
    };
    {
        Fixture f;
        const float source[4] = {1.5f, -2.25f, 0.0f, 0.0f};
        Require(f.memory->TryWrite(kData, reinterpret_cast<const uint8_t*>(source),
                    sizeof(source)), "could not write the VCVTPS2PD source");
        f.context.SetReg(CpuRegister::Rax, kData);
        f.context.SetReg(CpuRegister::Rdx, 0);
        f.context.SetYmmUpper(4, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        // Exact reached encoding: c5 f8 5a 24 d0 = vcvtps2pd xmm4, [rax+rdx*8].
        f.WriteCode({0xC5,0xF8,0x5A,0x24,0xD0, 0xC3});
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(4, low, high);
        f.context.GetYmmUpper(4, upperLow, upperHigh);
        Require(low == DoubleBits(1.5) && high == DoubleBits(-2.25) &&
                upperLow == 0 && upperHigh == 0,
                "VCVTPS2PD 128-bit memory conversion or upper YMM clearing was wrong");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1,
            static_cast<uint64_t>(FloatBits(-0.125f)) |
                (static_cast<uint64_t>(FloatBits(4.0f)) << 32),
            static_cast<uint64_t>(FloatBits(0.5f)) |
                (static_cast<uint64_t>(FloatBits(-8.0f)) << 32));
        f.WriteCode({0xC5,0xFC,0x5A,0xC1, 0xC3}); // vcvtps2pd ymm0,xmm1; ret
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == DoubleBits(-0.125) && high == DoubleBits(4.0) &&
                upperLow == DoubleBits(0.5) && upperHigh == DoubleBits(-8.0),
                "VCVTPS2PD 256-bit conversion was incorrect");
    }
    {
        Fixture f;
        const float source[2] = {3.0f, -6.5f};
        Require(f.memory->TryWrite(kData, reinterpret_cast<const uint8_t*>(source),
                    sizeof(source)), "could not write the CVTPS2PD source");
        f.context.SetReg(CpuRegister::Rax, kData);
        f.context.SetYmmUpper(0, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        f.WriteCode({0x0F,0x5A,0x00, 0xC3}); // cvtps2pd xmm0,[rax]; ret
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == DoubleBits(3.0) && high == DoubleBits(-6.5) &&
                upperLow == 0xAAAAAAAAAAAAAAAAULL && upperHigh == 0xBBBBBBBBBBBBBBBBULL,
                "CVTPS2PD legacy conversion or upper YMM preservation was wrong");
    }
}

void TestVexGaps() {
    if (!HostSupportsAvx()) {
        std::cout << "SKIP: host CPU does not expose AVX state\n";
        return;
    }
    auto FloatBits = [](float value) {
        uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        return bits;
    };
    auto DoubleBits = [](double value) {
        uint64_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        return bits;
    };
    auto Dwords = [](uint32_t lane0, uint32_t lane1) {
        return static_cast<uint64_t>(lane0) |
            (static_cast<uint64_t>(lane1) << 32);
    };
    // Decoder metadata for the exact reached encodings.
    {
        Fixture f;
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        f.WriteCode({0xC5,0xF1,0x73,0xF9,0x08, 0xC3}); // vpslldq xmm1,xmm1,8; ret
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vpslldq decode failed: " + error);
        Require(ins.opcode == GuestOpcode::VectorShift && ins.vex &&
                ins.vectorShiftBytes && ins.vectorShiftLeft &&
                ins.vectorWidth == 128 && ins.operandCount == 3 &&
                ins.operands[0].kind == OperandKind::Xmm && ins.operands[0].reg == 1 &&
                ins.operands[1].kind == OperandKind::Xmm && ins.operands[1].reg == 1 &&
                ins.operands[2].kind == OperandKind::Immediate &&
                ins.operands[2].immediate == 8,
                "vpslldq decoded wrong metadata");
        f.WriteCode({0xC5,0xF1,0x73,0xD9,0x08, 0xC3}); // vpsrldq xmm1,xmm1,8; ret
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vpsrldq decode failed: " + error);
        Require(ins.opcode == GuestOpcode::VectorShift && ins.vex &&
                ins.vectorShiftBytes && !ins.vectorShiftLeft &&
                ins.operandCount == 3 &&
                ins.operands[2].kind == OperandKind::Immediate &&
                ins.operands[2].immediate == 8,
                "vpsrldq decoded wrong metadata");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, 0x0706050403020100ULL, 0x0F0E0D0C0B0A0908ULL);
        f.context.SetYmmUpper(1, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        f.WriteCode({0xC5,0xF1,0x73,0xF9,0x08, 0xC3}); // vpslldq xmm1,xmm1,8; ret
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(1, low, high);
        f.context.GetYmmUpper(1, upperLow, upperHigh);
        Require(low == 0 && high == 0x0706050403020100ULL,
                "VPSLLDQ did not shift the 128-bit register left by bytes");
        Require(upperLow == 0 && upperHigh == 0,
                "VEX.128 VPSLLDQ did not zero the upper YMM half");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(1, 0x0706050403020100ULL, 0x0F0E0D0C0B0A0908ULL);
        f.WriteCode({0xC5,0xF1,0x73,0xD9,0x08, 0xC3}); // vpsrldq xmm1,xmm1,8; ret
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(1, low, high);
        Require(low == 0x0F0E0D0C0B0A0908ULL && high == 0,
                "VPSRLDQ did not shift the 128-bit register right by bytes");
    }
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0x1111111111111111ULL, 0x2222222222222222ULL);
        f.context.SetXmmRegister(1, 0x0706050403020100ULL, 0x0F0E0D0C0B0A0908ULL);
        f.WriteCode({0xC5,0xF9,0x73,0xF9,0x10, 0xC3}); // vpslldq xmm0,xmm1,0x10; ret
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        Require(low == 0 && high == 0,
                "VPSLLDQ shift count of 16 bytes did not clear the destination");
    }
    {
        Fixture f;
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        f.WriteCode({0xC5,0xF9,0xD7,0xD0, 0xC3}); // vpmovmskb edx,xmm0; ret
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vpmovmskb decode failed: " + error);
        Require(ins.opcode == GuestOpcode::VectorMisc && ins.vex &&
                ins.vectorMisc == VectorMiscOp::Pmovmskb && ins.operandCount == 2 &&
                ins.operands[0].kind == OperandKind::Register &&
                ins.operands[0].reg == 2 && ins.operands[0].width == 32 &&
                ins.operands[1].kind == OperandKind::Xmm && ins.operands[1].reg == 0,
                "vpmovmskb decoded wrong metadata");
        f.WriteCode({0xC5,0xF9,0x5A,0xC9, 0xC3}); // vcvtpd2ps xmm1,xmm1; ret
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vcvtpd2ps decode failed: " + error);
        Require(ins.opcode == GuestOpcode::Cvtpd2ps && ins.vex && ins.operandCount == 2 &&
                ins.operands[0].kind == OperandKind::Xmm &&
                ins.operands[1].kind == OperandKind::Xmm,
                "vcvtpd2ps decoded wrong metadata");
        f.WriteCode({0xC4,0xE1,0x7D,0x5A,0xC1, 0xC3}); // vcvtpd2ps xmm0,ymm1; ret
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vcvtpd2ps VEX.256 decode failed: " + error);
        Require(ins.opcode == GuestOpcode::Cvtpd2ps && ins.vex && ins.operandCount == 2 &&
                ins.operands[0].kind == OperandKind::Xmm && ins.operands[0].reg == 0 &&
                ins.operands[1].kind == OperandKind::Ymm && ins.operands[1].reg == 1,
                "vcvtpd2ps VEX.256 decoded wrong metadata");
        f.WriteCode({0xC4,0xE2,0x5D,0x3B,0xF1, 0xC3}); // vpminud ymm6,ymm4,ymm1; ret
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vpminud decode failed: " + error);
        Require(ins.opcode == GuestOpcode::VectorMisc && ins.vex &&
                ins.vectorMisc == VectorMiscOp::PMin && ins.vectorUnsigned &&
                ins.vectorElementBits == 32 && ins.vectorWidth == 256 &&
                ins.operandCount == 3 && ins.operands[0].reg == 6 &&
                ins.operands[1].reg == 4 && ins.operands[2].reg == 1,
                "vpminud decoded wrong metadata");
        f.WriteCode({0xC5, 0xF9, 0x50, 0xC9, 0xC3}); // vmovmskpd ecx,xmm1; ret
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vmovmskpd decode failed: " + error);
        Require(ins.opcode == GuestOpcode::VectorMisc && ins.vex &&
                ins.vectorMisc == VectorMiscOp::Movmskpd && ins.operandCount == 2 &&
                ins.operands[0].kind == OperandKind::Register &&
                ins.operands[0].reg == 1 && ins.operands[0].width == 32 &&
                ins.operands[1].kind == OperandKind::Xmm && ins.operands[1].reg == 1,
                "vmovmskpd decoded wrong metadata");
        f.WriteCode({0xC4, 0xE1, 0x7D, 0x50, 0xC9, 0xC3}); // vmovmskpd ecx,ymm1; ret
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vmovmskpd ymm decode failed: " + error);
        Require(ins.opcode == GuestOpcode::VectorMisc && ins.vex &&
                ins.vectorMisc == VectorMiscOp::Movmskpd && ins.operandCount == 2 &&
                ins.operands[1].kind == OperandKind::Ymm && ins.operands[1].reg == 1,
                "vmovmskpd ymm decoded wrong metadata");
        f.WriteCode({0x66, 0x0F, 0x50, 0xC9, 0xC3}); // movmskpd ecx,xmm1; ret
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "movmskpd decode failed: " + error);
        Require(ins.opcode == GuestOpcode::VectorMisc && !ins.vex &&
                ins.vectorMisc == VectorMiscOp::Movmskpd && ins.operandCount == 2 &&
                ins.operands[1].kind == OperandKind::Xmm,
                "movmskpd decoded wrong metadata");
    }
    // vpmovmskb 128-bit source: sign bits and 32-bit zero-extension.
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0xFE7E81017FFF0080ULL, 0x8000000000808000ULL);
        f.context.SetReg(CpuRegister::Rdx, 0xFFFFFFFFFFFFFFFFULL);
        f.WriteCode({0xC5,0xF9,0xD7,0xD0, 0xC3}); // vpmovmskb edx,xmm0; ret
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rdx) == 0x86A5ULL,
                "VPMOVMSKB 128-bit mask or 32-bit zero extension was wrong");
    }
        // vpmovmskb 256-bit source.
    {
        Fixture f;
        f.context.SetXmmRegister(1, 0, 0);
        f.context.SetYmmUpper(1, 0x0000000000000080ULL, 0x8000000000000000ULL);
        f.context.SetReg(CpuRegister::Rcx, 0xFFFFFFFFFFFFFFFFULL);
        f.WriteCode({0xC4, 0xE1, 0x7D, 0xD7, 0xC9, 0xC3}); // vpmovmskb ecx,ymm1; ret
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 0x80010000ULL,
                "VPMOVMSKB 256-bit mask was wrong");
    }
    // vmovmskpd 128-bit source: sign bits of two doubles.
    {
        Fixture f;
        f.context.SetXmmRegister(1, 0xBFF8000000000000ULL, 0x4000000000000000ULL); // -1.5, +2.0
        f.context.SetReg(CpuRegister::Rcx, 0xFFFFFFFFFFFFFFFFULL);
        const uint64_t flags = f.context.rflags;
        f.WriteCode({0xC5, 0xF9, 0x50, 0xC9, 0xC3}); // vmovmskpd ecx,xmm1; ret
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 1ULL,
                "VMOVMSKPD 128-bit mask was wrong");
        Require(f.context.rflags == flags, "VMOVMSKPD changed the flags");
    }
    // vmovmskpd 128-bit source: negative zero and negative qNaN set bits.
    {
        Fixture f;
        f.context.SetXmmRegister(2, 0x8000000000000000ULL, 0xFFF8000000000000ULL);
        f.context.SetReg(CpuRegister::Rcx, 0);
        f.WriteCode({0xC5, 0xF9, 0x50, 0xCA, 0xC3}); // vmovmskpd ecx,xmm2; ret
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 3ULL,
                "VMOVMSKPD did not collect negative zero/NaN sign bits");
    }
    // vmovmskpd 256-bit source: sign bits of four doubles.
    {
        Fixture f;
        f.context.SetXmmRegister(1, 0xBFF0000000000000ULL, 0x3FF0000000000000ULL); // -1.0, +1.0
        f.context.SetYmmUpper(1, 0xC010000000000000ULL, 0x7FF8000000000000ULL); // -4.0, +qNaN
        f.context.SetReg(CpuRegister::Rcx, 0xFFFFFFFFFFFFFFFFULL);
        const uint64_t flags = f.context.rflags;
        f.WriteCode({0xC4, 0xE1, 0x7D, 0x50, 0xC9, 0xC3}); // vmovmskpd ecx,ymm1; ret
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 5ULL,
                "VMOVMSKPD 256-bit mask was wrong");
        Require(f.context.rflags == flags, "VMOVMSKPD 256-bit changed the flags");
    }
    // vmovmskpd 256-bit source: positive zero, negative double, positive and negative NaN.
    {
        Fixture f;
        f.context.SetXmmRegister(3, 0x0000000000000000ULL, 0xC000000000000000ULL); // +0.0, -2.0
        f.context.SetYmmUpper(3, 0x7FF8000000000000ULL, 0xFFF8000000000000ULL); // +qNaN, -qNaN
        f.context.SetReg(CpuRegister::Rcx, 0xFFFFFFFFFFFFFFFFULL);
        f.WriteCode({0xC4, 0xE1, 0x7D, 0x50, 0xCB, 0xC3}); // vmovmskpd ecx,ymm3; ret
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 0xAULL,
                "VMOVMSKPD 256-bit sign-bit order was wrong");
    }
    // Legacy movmskpd 128-bit form.
    {
        Fixture f;
        f.context.SetXmmRegister(1, 0x8000000000000000ULL, 0x0000000000000000ULL);
        f.context.SetReg(CpuRegister::Rcx, 0);
        f.WriteCode({0x66, 0x0F, 0x50, 0xC9, 0xC3}); // movmskpd ecx,xmm1; ret
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 1ULL,
                "MOVMSKPD 128-bit mask was wrong");
    }
    // vmovmskps 128-bit source (exact log encoding c5 f8 50 c0): sign
    // bits of four floats and 32-bit zero extension into RAX.
    {
        Fixture f;
        f.context.SetXmmRegister(0, 0xC00000003F800000ULL, 0x0000000080000000ULL);
        f.context.SetReg(CpuRegister::Rax, 0xFFFFFFFFFFFFFFFFULL);
        const uint64_t flags = f.context.rflags;
        f.WriteCode({0xC5, 0xF8, 0x50, 0xC0, 0xC3}); // vmovmskps eax,xmm0; ret
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 6ULL,
                "VMOVMSKPS 128-bit mask or zero extension was wrong");
        Require(f.context.rflags == flags, "VMOVMSKPS changed the flags");
    }
    // vmovmskps 256-bit source: sign bits of eight floats.
    {
        Fixture f;
        f.context.SetXmmRegister(1, 0xBF8000003F800000ULL, 0xC000000040000000ULL);
        // +1.0, -1.0, +2.0, -2.0
        f.context.SetYmmUpper(1, 0x0000000080000000ULL, 0x7FC00000FFC00000ULL);
        // -0.0, +0.0, -qNaN, +qNaN
        f.context.SetReg(CpuRegister::Rax, 0xFFFFFFFFFFFFFFFFULL);
        f.WriteCode({0xC4, 0xE1, 0x7C, 0x50, 0xC1, 0xC3}); // vmovmskps eax,ymm1; ret
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0x5AULL,
                "VMOVMSKPS 256-bit mask or zero extension was wrong");
    }
    // Legacy movmskps 128-bit form.
    {
        Fixture f;
        f.context.SetXmmRegister(1, 0x8000000000000000ULL, 0x3F80000000000000ULL);
        f.context.SetReg(CpuRegister::Rcx, 0xFFFFFFFFFFFFFFFFULL);
        f.WriteCode({0x0F, 0x50, 0xC9, 0xC3}); // movmskps ecx,xmm1; ret
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 2ULL,
                "MOVMSKPS 128-bit mask was wrong");
    }

    // vcvtpd2ps VEX.128 register form (exact PPSA03390 encoding).
    {
        Fixture f;
        f.context.SetXmmRegister(1, DoubleBits(1.5), DoubleBits(-2.5));
        f.context.SetYmmUpper(1, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        f.WriteCode({0xC5,0xF9,0x5A,0xC9, 0xC3}); // vcvtpd2ps xmm1,xmm1; ret
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(1, low, high);
        f.context.GetYmmUpper(1, upperLow, upperHigh);
        const uint64_t expected = static_cast<uint64_t>(FloatBits(1.5f)) |
            (static_cast<uint64_t>(FloatBits(-2.5f)) << 32);
        Require(low == expected && high == 0 && upperLow == 0 && upperHigh == 0,
                "VCVTPD2PS 128-bit register conversion or upper clearing was wrong");
    }
    // vcvtpd2ps VEX.128 memory source with negative zero.
    {
        Fixture f;
        const double source[2] = {3.5, -0.0};
        Require(f.memory->TryWrite(kData, reinterpret_cast<const uint8_t*>(source),
                    sizeof(source)), "could not write the VCVTPD2PS source");
        f.context.SetReg(CpuRegister::Rax, kData);
        f.context.SetXmmRegister(2, 0x1111111111111111ULL, 0x2222222222222222ULL);
        f.context.SetYmmUpper(2, 0x3333333333333333ULL, 0x4444444444444444ULL);
        f.WriteCode({0xC5,0xF9,0x5A,0x10, 0xC3}); // vcvtpd2ps xmm2,[rax]; ret
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(2, low, high);
        f.context.GetYmmUpper(2, upperLow, upperHigh);
        const uint64_t expected = static_cast<uint64_t>(FloatBits(3.5f)) |
            (static_cast<uint64_t>(FloatBits(-0.0f)) << 32);
        Require(low == expected && high == 0 && upperLow == 0 && upperHigh == 0,
                "VCVTPD2PS 128-bit memory conversion or negative-zero sign was wrong");
    }
    // vcvtpd2ps VEX.256 register form with 1.0, -0.0 and NaN.
    {
        Fixture f;
        f.context.SetXmmRegister(1, DoubleBits(1.0), DoubleBits(-0.0));
        f.context.SetYmmUpper(1, 0x7FF8000000000000ULL, DoubleBits(4.0));
        f.WriteCode({0xC4,0xE1,0x7D,0x5A,0xC1, 0xC3}); // vcvtpd2ps xmm0,ymm1; ret
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        const uint32_t nanLane = static_cast<uint32_t>(high);
        Require(low == (static_cast<uint64_t>(FloatBits(1.0f)) |
                        (static_cast<uint64_t>(FloatBits(-0.0f)) << 32)) &&
                (nanLane & 0x7F800000u) == 0x7F800000u &&
                (nanLane & 0x007FFFFFu) != 0 &&
                static_cast<uint32_t>(high >> 32) == FloatBits(4.0f) &&
                upperLow == 0 && upperHigh == 0,
                "VCVTPD2PS 256-bit register conversion, NaN, or upper clearing was wrong");
    }
    // vcvtpd2ps VEX.256 memory form.
    {
        Fixture f;
        const double source[4] = {2.0, 0.5, -3.0, -0.0};
        Require(f.memory->TryWrite(kData, reinterpret_cast<const uint8_t*>(source),
                    sizeof(source)), "could not write the VCVTPD2PS 256-bit source");
        f.context.SetReg(CpuRegister::Rax, kData);
        f.WriteCode({0xC4,0xE1,0x7D,0x5A,0x00, 0xC3}); // vcvtpd2ps xmm0,[rax] (VEX.256); ret
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        const uint64_t expectedLow = static_cast<uint64_t>(FloatBits(2.0f)) |
            (static_cast<uint64_t>(FloatBits(0.5f)) << 32);
        const uint64_t expectedHigh = static_cast<uint64_t>(FloatBits(-3.0f)) |
            (static_cast<uint64_t>(FloatBits(-0.0f)) << 32);
        Require(low == expectedLow && high == expectedHigh &&
                upperLow == 0 && upperHigh == 0,
                "VCVTPD2PS 256-bit memory conversion was wrong");
    }
    // Legacy CVTPD2PS register form: clears the upper XMM half, keeps the YMM
    // upper half untouched.
    {
        Fixture f;
        f.context.SetXmmRegister(1, DoubleBits(6.0), DoubleBits(-1.25));
        f.context.SetXmmRegister(0, 0x1111111111111111ULL, 0x2222222222222222ULL);
        f.context.SetYmmUpper(0, 0xCCCCCCCCCCCCCCCCULL, 0xDDDDDDDDDDDDDDDDULL);
        f.WriteCode({0x66,0x0F,0x5A,0xC1, 0xC3}); // cvtpd2ps xmm0,xmm1; ret
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        const uint64_t expected = static_cast<uint64_t>(FloatBits(6.0f)) |
            (static_cast<uint64_t>(FloatBits(-1.25f)) << 32);
        Require(low == expected && high == 0 &&
                upperLow == 0xCCCCCCCCCCCCCCCCULL && upperHigh == 0xDDDDDDDDDDDDDDDDULL,
                "legacy CVTPD2PS result or upper YMM preservation was wrong");
    }
    // Legacy CVTPD2PS memory form.
    {
        Fixture f;
        const double source[2] = {-7.5, 0.25};
        Require(f.memory->TryWrite(kData, reinterpret_cast<const uint8_t*>(source),
                    sizeof(source)), "could not write the legacy CVTPD2PS source");
        f.context.SetReg(CpuRegister::Rcx, kData);
        f.WriteCode({0x66,0x0F,0x5A,0x01, 0xC3}); // cvtpd2ps xmm0,[rcx]; ret
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        const uint64_t expected = static_cast<uint64_t>(FloatBits(-7.5f)) |
            (static_cast<uint64_t>(FloatBits(0.25f)) << 32);
        Require(low == expected && high == 0, "legacy CVTPD2PS memory conversion was wrong");
    }
    // vpminud VEX.128 register form with 0xFFFFFFFF versus 0.
    {
        Fixture f;
        f.context.SetXmmRegister(4, Dwords(0xFFFFFFFFu, 0u), Dwords(1u, 0x80000000u));
        f.context.SetXmmRegister(2, Dwords(0u, 0xFFFFFFFFu),
            Dwords(0xFFFFFFFFu, 0x7FFFFFFFu));
        f.context.SetXmmRegister(0, 0x1111111111111111ULL, 0x2222222222222222ULL);
        f.context.SetYmmUpper(0, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        f.WriteCode({0xC4,0xE2,0x59,0x3B,0xC2, 0xC3}); // vpminud xmm0,xmm4,xmm2; ret
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == 0 && high == Dwords(1u, 0x7FFFFFFFu) &&
                upperLow == 0 && upperHigh == 0,
                "VPMINUD 128-bit register unsigned minimum or upper clearing was wrong");
    }
    // vpminud VEX.256 register form (exact PPSA07426 encoding).
    {
        Fixture f;
        f.context.SetXmmRegister(4, Dwords(0xFFFFFFFFu, 0u), Dwords(0x80000000u, 5u));
        f.context.SetYmmUpper(4, Dwords(0x7FFFFFFFu, 0xFFFFFFFFu),
            Dwords(1u, 0xFFFFFFFEu));
        f.context.SetXmmRegister(1, Dwords(0u, 0xFFFFFFFFu), Dwords(0x7FFFFFFFu, 5u));
        f.context.SetYmmUpper(1, Dwords(0x80000000u, 10u), Dwords(0xFFFFFFFEu, 1u));
        f.context.SetXmmRegister(6, 0xDEADBEEFDEADBEEFULL, 0xDEADBEEFDEADBEEFULL);
        f.context.SetYmmUpper(6, 0xDEADBEEFDEADBEEFULL, 0xDEADBEEFDEADBEEFULL);
        f.WriteCode({0xC4,0xE2,0x5D,0x3B,0xF1, 0xC3}); // vpminud ymm6,ymm4,ymm1; ret
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(6, low, high);
        f.context.GetYmmUpper(6, upperLow, upperHigh);
        Require(low == 0 && high == Dwords(0x7FFFFFFFu, 5u) &&
                upperLow == Dwords(0x7FFFFFFFu, 10u) &&
                upperHigh == Dwords(1u, 1u),
                "VPMINUD 256-bit register unsigned minimum was wrong");
    }
    // vpminud VEX.128 memory source.
    {
        Fixture f;
        const uint32_t source[4] = {0xFFFFFFFFu, 0u, 0x7FFFFFFFu, 0x80000000u};
        Require(f.memory->TryWrite(kData, reinterpret_cast<const uint8_t*>(source),
                    sizeof(source)), "could not write the VPMINUD memory source");
        f.context.SetReg(CpuRegister::Rax, kData);
        f.context.SetXmmRegister(4, Dwords(0u, 0xFFFFFFFFu),
            Dwords(0x80000000u, 0x7FFFFFFFu));
        f.context.SetXmmRegister(0, 0x1111111111111111ULL, 0x2222222222222222ULL);
        f.context.SetYmmUpper(0, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        f.WriteCode({0xC4,0xE2,0x59,0x3B,0x00, 0xC3}); // vpminud xmm0,xmm4,[rax]; ret
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == 0 && high == Dwords(0x7FFFFFFFu, 0x7FFFFFFFu) &&
                upperLow == 0 && upperHigh == 0,
                "VPMINUD 128-bit memory unsigned minimum was wrong");
    }
    // vpminud VEX.256 memory source.
    {
        Fixture f;
        const uint32_t source[8] = {0u, 0xFFFFFFFFu, 0x80000000u, 0x7FFFFFFFu,
            3u, 2u, 5u, 4u};
        Require(f.memory->TryWrite(kData, reinterpret_cast<const uint8_t*>(source),
                    sizeof(source)), "could not write the VPMINUD 256-bit source");
        f.context.SetReg(CpuRegister::Rax, kData);
        f.context.SetXmmRegister(4, Dwords(0xFFFFFFFFu, 0u),
            Dwords(0x7FFFFFFFu, 0x80000000u));
        f.context.SetYmmUpper(4, Dwords(2u, 3u), Dwords(4u, 5u));
        f.WriteCode({0xC4,0xE2,0x5D,0x3B,0x00, 0xC3}); // vpminud ymm0,ymm4,[rax]; ret
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == 0 && high == Dwords(0x7FFFFFFFu, 0x7FFFFFFFu) &&
                upperLow == Dwords(2u, 2u) && upperHigh == Dwords(4u, 4u),
                "VPMINUD 256-bit memory unsigned minimum was wrong");
    }
    // Legacy PMINUD memory form; the upper YMM half stays untouched.
    {
        Fixture f;
        const uint32_t source[4] = {0u, 0xFFFFFFFFu, 0x80000000u, 0x7FFFFFFFu};
        Require(f.memory->TryWrite(kData, reinterpret_cast<const uint8_t*>(source),
                    sizeof(source)), "could not write the legacy PMINUD source");
        f.context.SetReg(CpuRegister::Rcx, kData);
        f.context.SetXmmRegister(0, Dwords(0xFFFFFFFFu, 0u), Dwords(5u, 6u));
        f.context.SetYmmUpper(0, 0xCCCCCCCCCCCCCCCCULL, 0xDDDDDDDDDDDDDDDDULL);
        f.WriteCode({0x66,0x0F,0x38,0x3B,0x01, 0xC3}); // pminud xmm0,[rcx]; ret
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == 0 && high == Dwords(5u, 6u) &&
                upperLow == 0xCCCCCCCCCCCCCCCCULL && upperHigh == 0xDDDDDDDDDDDDDDDDULL,
                "legacy PMINUD memory unsigned minimum was wrong");
    }
    // vblendps VEX.128 register form (exact PPSA03390 encoding).
    {
        Fixture f;
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        f.WriteCode({0xC4,0xE3,0x79,0x0C,0xE6,0x02, 0xC3}); // vblendps xmm4,xmm0,xmm6,2; ret
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vblendps decode failed: " + error);
        Require(ins.opcode == GuestOpcode::VectorMisc && ins.vex &&
                ins.vectorMisc == VectorMiscOp::Blend && ins.vectorElementBits == 32 &&
                ins.operandCount == 4 &&
                ins.operands[0].kind == OperandKind::Xmm && ins.operands[0].reg == 4 &&
                ins.operands[1].kind == OperandKind::Xmm && ins.operands[1].reg == 0 &&
                ins.operands[2].kind == OperandKind::Xmm && ins.operands[2].reg == 6 &&
                ins.operands[3].kind == OperandKind::Immediate &&
                ins.operands[3].immediate == 2,
                "vblendps decoded wrong metadata");
        f.context.SetXmmRegister(0, Dwords(1u, 2u), Dwords(3u, 4u));
        f.context.SetXmmRegister(6, Dwords(10u, 20u), Dwords(30u, 40u));
        f.context.SetXmmRegister(4, 0, 0);
        f.context.SetYmmUpper(4, 0xCCCCCCCCCCCCCCCCULL, 0xDDDDDDDDDDDDDDDDULL);
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(4, low, high);
        f.context.GetYmmUpper(4, upperLow, upperHigh);
        Require(low == Dwords(1u, 20u) && high == Dwords(3u, 4u),
                "VBLENDPS imm8 lane selection was wrong");
        Require(upperLow == 0 && upperHigh == 0,
                "VBLENDPS VEX.128 did not clear the upper YMM half");
    }
    // vblendps VEX.256 register form: imm8 bits 4..7 select the upper lane.
    {
        Fixture f;
        f.context.SetXmmRegister(0, Dwords(1u, 2u), Dwords(3u, 4u));
        f.context.SetYmmUpper(0, Dwords(5u, 6u), Dwords(7u, 8u));
        f.context.SetXmmRegister(6, Dwords(10u, 20u), Dwords(30u, 40u));
        f.context.SetYmmUpper(6, Dwords(50u, 60u), Dwords(70u, 80u));
        f.WriteCode({0xC4,0xE3,0x7D,0x0C,0xE6,0x82, 0xC3}); // vblendps ymm4,ymm0,ymm6,0x82; ret
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(4, low, high);
        f.context.GetYmmUpper(4, upperLow, upperHigh);
        Require(low == Dwords(1u, 20u) && high == Dwords(3u, 4u) &&
                upperLow == Dwords(5u, 6u) && upperHigh == Dwords(7u, 80u),
                "VBLENDPS 256-bit imm8 lane selection was wrong");
    }
    // vblendpd VEX.256 register form (exact PPSA04610 encoding at 0x801079fb4).
    {
        Fixture f;
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        f.WriteCode({0xC4,0xE3,0x7D,0x0D,0xC3,0x04, 0xC3}); // vblendpd ymm0,ymm0,ymm3,4; ret
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vblendpd decode failed: " + error);
        Require(ins.opcode == GuestOpcode::VectorMisc && ins.vex &&
                ins.vectorMisc == VectorMiscOp::Blend && ins.vectorElementBits == 64 &&
                ins.operandCount == 4 &&
                ins.operands[0].kind == OperandKind::Ymm && ins.operands[0].reg == 0 &&
                ins.operands[1].kind == OperandKind::Ymm && ins.operands[1].reg == 0 &&
                ins.operands[2].kind == OperandKind::Ymm && ins.operands[2].reg == 3 &&
                ins.operands[3].kind == OperandKind::Immediate &&
                ins.operands[3].immediate == 4,
                "vblendpd decoded wrong metadata");
        f.context.SetXmmRegister(0, 0x1111111111111111ULL, 0x2222222222222222ULL);
        f.context.SetYmmUpper(0, 0x3333333333333333ULL, 0x4444444444444444ULL);
        f.context.SetXmmRegister(3, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        f.context.SetYmmUpper(3, 0xCCCCCCCCCCCCCCCCULL, 0xDDDDDDDDDDDDDDDDULL);
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == 0x1111111111111111ULL && high == 0x2222222222222222ULL &&
                upperLow == 0xCCCCCCCCCCCCCCCCULL && upperHigh == 0x4444444444444444ULL,
                "VBLENDPD imm8 lane selection was wrong");
    }
    // vinsertf128 VEX.256 register form (exact PPSA07426 encoding).
    {
        Fixture f;
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        f.WriteCode({0xC4,0xC3,0x1D,0x18,0xE5,0x01, 0xC3}); // vinsertf128 ymm4,ymm12,xmm13,1; ret
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vinsertf128 decode failed: " + error);
        Require(ins.opcode == GuestOpcode::VectorMisc && ins.vex &&
                ins.vectorMisc == VectorMiscOp::VinsertI128 && ins.operandCount == 4 &&
                ins.operands[0].kind == OperandKind::Ymm && ins.operands[0].reg == 4 &&
                ins.operands[1].kind == OperandKind::Ymm && ins.operands[1].reg == 12 &&
                ins.operands[2].kind == OperandKind::Xmm && ins.operands[2].reg == 13 &&
                ins.operands[3].kind == OperandKind::Immediate &&
                ins.operands[3].immediate == 1,
                "vinsertf128 decoded wrong metadata");
        f.context.SetXmmRegister(12, 0x1111111111111111ULL, 0x2222222222222222ULL);
        f.context.SetYmmUpper(12, 0x3333333333333333ULL, 0x4444444444444444ULL);
        f.context.SetXmmRegister(13, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(4, low, high);
        f.context.GetYmmUpper(4, upperLow, upperHigh);
        Require(low == 0x1111111111111111ULL && high == 0x2222222222222222ULL &&
                upperLow == 0xAAAAAAAAAAAAAAAAULL && upperHigh == 0xBBBBBBBBBBBBBBBBULL,
                "VINSERTF128 lane insertion was wrong");
    }
    // vperm2f128 VEX.256 register form (exact PPSA04610 encoding at 0x801079fae).
    {
        Fixture f;
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        f.WriteCode({0xC4,0xE3,0x7D,0x06,0xE3,0x31, 0xC3}); // vperm2f128 ymm4,ymm0,ymm3,0x31; ret
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vperm2f128 decode failed: " + error);
        Require(ins.opcode == GuestOpcode::VectorMisc && ins.vex &&
                ins.vectorMisc == VectorMiscOp::Vperm2I128 && ins.operandCount == 4 &&
                ins.operands[0].kind == OperandKind::Ymm && ins.operands[0].reg == 4 &&
                ins.operands[1].kind == OperandKind::Ymm && ins.operands[1].reg == 0 &&
                ins.operands[2].kind == OperandKind::Ymm && ins.operands[2].reg == 3 &&
                ins.operands[3].kind == OperandKind::Immediate &&
                ins.operands[3].immediate == 0x31,
                "vperm2f128 decoded wrong metadata");
        f.context.SetXmmRegister(0, 0x1111111111111111ULL, 0x2222222222222222ULL);
        f.context.SetYmmUpper(0, 0x3333333333333333ULL, 0x4444444444444444ULL);
        f.context.SetXmmRegister(3, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        f.context.SetYmmUpper(3, 0xCCCCCCCCCCCCCCCCULL, 0xDDDDDDDDDDDDDDDDULL);
        f.context.SetXmmRegister(4, 0xDEADBEEFDEADBEEFULL, 0xDEADBEEFDEADBEEFULL);
        f.context.SetYmmUpper(4, 0xDEADBEEFDEADBEEFULL, 0xDEADBEEFDEADBEEFULL);
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(4, low, high);
        f.context.GetYmmUpper(4, upperLow, upperHigh);
        Require(low == 0x3333333333333333ULL && high == 0x4444444444444444ULL &&
                upperLow == 0xCCCCCCCCCCCCCCCCULL && upperHigh == 0xDDDDDDDDDDDDDDDDULL,
                "VPERM2F128 0x31 lane selection was wrong");
    }
    // vhaddpd VEX.128 register form (exact PPSA02113 encoding).
    {
        Fixture f;
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        f.WriteCode({0xC5,0xF9,0x7C,0xC0, 0xC3}); // vhaddpd xmm0,xmm0,xmm0; ret
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vhaddpd decode failed: " + error);
        Require(ins.opcode == GuestOpcode::VectorMisc && ins.vex &&
                ins.vectorMisc == VectorMiscOp::HorizontalAdd && ins.vectorDouble &&
                ins.operandCount == 3 &&
                ins.operands[0].kind == OperandKind::Xmm && ins.operands[0].reg == 0 &&
                ins.operands[1].kind == OperandKind::Xmm && ins.operands[1].reg == 0 &&
                ins.operands[2].kind == OperandKind::Xmm && ins.operands[2].reg == 0,
                "vhaddpd decoded wrong metadata");
        f.context.SetXmmRegister(0, DoubleBits(1.0), DoubleBits(2.0));
        f.context.SetYmmUpper(0, 0xCCCCCCCCCCCCCCCCULL, 0xDDDDDDDDDDDDDDDDULL);
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == DoubleBits(3.0) && high == DoubleBits(3.0),
                "VHADDPD horizontal double add was wrong");
        Require(upperLow == 0 && upperHigh == 0,
                "VHADDPD VEX.128 did not clear the upper YMM half");
    }
    // vroundps VEX.128 imm8 downward rounding (exact PPSA03390 encoding).
    {
        Fixture f;
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        f.WriteCode({0xC4,0xE3,0x79,0x08,0xC9,0x09, 0xC3}); // vroundps xmm1,xmm1,9; ret
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vroundps decode failed: " + error);
        Require(ins.opcode == GuestOpcode::Roundps && ins.vex && ins.operandCount == 3 &&
                ins.operands[0].kind == OperandKind::Xmm && ins.operands[0].reg == 1 &&
                ins.operands[1].kind == OperandKind::Xmm && ins.operands[1].reg == 1 &&
                ins.operands[2].kind == OperandKind::Immediate &&
                ins.operands[2].immediate == 9,
                "vroundps decoded wrong metadata");
        f.context.SetXmmRegister(1, Dwords(FloatBits(1.9f), FloatBits(-1.9f)),
                                    Dwords(FloatBits(2.5f), FloatBits(-2.5f)));
        f.context.SetYmmUpper(1, 0xCCCCCCCCCCCCCCCCULL, 0xDDDDDDDDDDDDDDDDULL);
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(1, low, high);
        f.context.GetYmmUpper(1, upperLow, upperHigh);
        Require(low == Dwords(FloatBits(1.0f), FloatBits(-2.0f)) &&
                high == Dwords(FloatBits(2.0f), FloatBits(-3.0f)),
                "VROUNDPS imm8 downward rounding was wrong");
        Require(upperLow == 0 && upperHigh == 0,
                "VROUNDPS VEX.128 did not clear the upper YMM half");
    }
    // vroundps VEX.256 nearest-even immediate mode.
    {
        Fixture f;
        f.context.SetXmmRegister(1, Dwords(FloatBits(2.5f), FloatBits(3.5f)),
                                    Dwords(FloatBits(-2.5f), FloatBits(-3.5f)));
        f.context.SetYmmUpper(1, Dwords(FloatBits(4.5f), FloatBits(-4.5f)),
                                 Dwords(FloatBits(1.1f), FloatBits(-1.1f)));
        f.WriteCode({0xC4,0xE3,0x7D,0x08,0xC9,0x08, 0xC3}); // vroundps ymm1,ymm1,8; ret
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(1, low, high);
        f.context.GetYmmUpper(1, upperLow, upperHigh);
        Require(low == Dwords(FloatBits(2.0f), FloatBits(4.0f)) &&
                high == Dwords(FloatBits(-2.0f), FloatBits(-4.0f)) &&
                upperLow == Dwords(FloatBits(4.0f), FloatBits(-4.0f)) &&
                upperHigh == Dwords(FloatBits(1.0f), FloatBits(-1.0f)),
                "VROUNDPS VEX.256 nearest-even rounding was wrong");
    }
    // vroundps memory source form with upward immediate mode.
    {
        Fixture f;
        const float source[4] = {1.1f, -1.1f, 2.0f, 2.9f};
        Require(f.memory->TryWrite(kData, reinterpret_cast<const uint8_t*>(source),
                    sizeof(source)), "could not write VROUNDPS source");
        f.context.SetReg(CpuRegister::Rax, kData);
        f.context.SetXmmRegister(1, 0, 0);
        f.WriteCode({0xC4,0xE3,0x79,0x08,0x08,0x0A, 0xC3}); // vroundps xmm1,[rax],0x0a; ret
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(1, low, high);
        Require(low == Dwords(FloatBits(2.0f), FloatBits(-1.0f)) &&
                high == Dwords(FloatBits(2.0f), FloatBits(3.0f)),
                "VROUNDPS memory upward rounding was wrong");
    }
    // vroundpd VEX.128 floor rounding (exact PPSA07426/PPSA02113 encoding).
    {
        Fixture f;
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        f.WriteCode({0xC4,0xE3,0x79,0x09,0xC0,0x01, 0xC3}); // vroundpd xmm0,xmm0,1; ret
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vroundpd decode failed: " + error);
        Require(ins.opcode == GuestOpcode::Roundpd && ins.vex && ins.operandCount == 3 &&
                ins.operands[0].kind == OperandKind::Xmm && ins.operands[0].reg == 0 &&
                ins.operands[1].kind == OperandKind::Xmm && ins.operands[1].reg == 0 &&
                ins.operands[2].kind == OperandKind::Immediate &&
                ins.operands[2].immediate == 1,
                "vroundpd decoded wrong metadata");
        f.context.SetXmmRegister(0, DoubleBits(1.9), DoubleBits(-1.9));
        f.context.SetYmmUpper(0, 0xCCCCCCCCCCCCCCCCULL, 0xDDDDDDDDDDDDDDDDULL);
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == DoubleBits(1.0) && high == DoubleBits(-2.0),
                "VROUNDPD imm8 floor rounding was wrong");
        Require(upperLow == 0 && upperHigh == 0,
                "VROUNDPD VEX.128 did not clear the upper YMM half");
    }
    // vroundpd VEX.256 nearest-even immediate mode.
    {
        Fixture f;
        f.context.SetXmmRegister(1, DoubleBits(2.5), DoubleBits(3.5));
        f.context.SetYmmUpper(1, DoubleBits(-2.5), DoubleBits(-3.5));
        f.WriteCode({0xC4,0xE3,0x7D,0x09,0xC9,0x08, 0xC3}); // vroundpd ymm1,ymm1,8; ret
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(1, low, high);
        f.context.GetYmmUpper(1, upperLow, upperHigh);
        Require(low == DoubleBits(2.0) && high == DoubleBits(4.0) &&
                upperLow == DoubleBits(-2.0) && upperHigh == DoubleBits(-4.0),
                "VROUNDPD VEX.256 nearest-even rounding was wrong");
    }
    // vroundpd memory source form with ceiling immediate mode.
    {
        Fixture f;
        const double source[2] = {1.1, -1.1};
        Require(f.memory->TryWrite(kData, reinterpret_cast<const uint8_t*>(source),
                    sizeof(source)), "could not write VROUNDPD source");
        f.context.SetReg(CpuRegister::Rax, kData);
        f.context.SetXmmRegister(1, 0, 0);
        f.WriteCode({0xC4,0xE3,0x79,0x09,0x08,0x0A, 0xC3}); // vroundpd xmm1,[rax],0x0a; ret
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(1, low, high);
        Require(low == DoubleBits(2.0) && high == DoubleBits(-1.0),
                "VROUNDPD memory ceiling rounding was wrong");
    }
    // vpermpd VEX.256 register form (exact PPSA07426 encoding). It aliases
    // VPERMQ with 64-bit elements.
    {
        Fixture f;
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        f.WriteCode({0xC4,0xE3,0xFD,0x01,0xED,0x50, 0xC3}); // vpermpd ymm5,ymm5,0x50; ret
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vpermpd decode failed: " + error);
        Require(ins.opcode == GuestOpcode::VectorMisc && ins.vex &&
                ins.vectorMisc == VectorMiscOp::VpermQ && ins.vectorElementBits == 64 &&
                ins.operandCount == 3 &&
                ins.operands[0].kind == OperandKind::Ymm && ins.operands[0].reg == 5 &&
                ins.operands[1].kind == OperandKind::Ymm && ins.operands[1].reg == 5 &&
                ins.operands[2].kind == OperandKind::Immediate &&
                ins.operands[2].immediate == 0x50,
                "vpermpd decoded wrong metadata");
        f.context.SetXmmRegister(5, 10, 20);
        f.context.SetYmmUpper(5, 30, 40);
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(5, low, high);
        f.context.GetYmmUpper(5, upperLow, upperHigh);
        Require(low == 10 && high == 10 && upperLow == 20 && upperHigh == 20,
                "VPERMPD 0x50 did not select the requested qwords");
    }
    // vpermpd VEX.256 memory form (exact PPSA02113 encoding).
    {
        Fixture f;
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        f.WriteCode({0xC4,0xC3,0xFD,0x01,0x07,0x4E, 0xC3}); // vpermpd ymm0,[r15],0x4e; ret
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vpermpd memory decode failed: " + error);
        Require(ins.opcode == GuestOpcode::VectorMisc && ins.vex &&
                ins.vectorMisc == VectorMiscOp::VpermQ && ins.vectorElementBits == 64 &&
                ins.operandCount == 3 &&
                ins.operands[0].kind == OperandKind::Ymm && ins.operands[0].reg == 0 &&
                ins.operands[1].kind == OperandKind::Memory &&
                ins.operands[2].kind == OperandKind::Immediate &&
                ins.operands[2].immediate == 0x4e,
                "vpermpd memory form decoded wrong metadata");
        const uint64_t source[4] = {10, 20, 30, 40};
        Require(f.memory->TryWrite(kData, reinterpret_cast<const uint8_t*>(source),
                    sizeof(source)), "could not write VPERMPD source");
        f.context.SetReg(CpuRegister::R15, kData);
        f.context.SetXmmRegister(0, 0, 0);
        f.context.SetYmmUpper(0, 0, 0);
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == 30 && high == 40 && upperLow == 10 && upperHigh == 20,
                "VPERMPD memory source did not select the requested qwords");
    }
    // vstmxcsr VEX.128 (exact PPSA04610 encoding).
    {
        Fixture f;
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        f.WriteCode({0xC5,0xF8,0xAE,0x5D,0xF4}); // vstmxcsr [rbp-0xc]
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vstmxcsr decode failed: " + error);
        Require(ins.opcode == GuestOpcode::Stmxcsr && ins.vex &&
                ins.operandCount == 1 &&
                ins.operands[0].kind == OperandKind::Memory &&
                ins.operands[0].width == 32,
                "vstmxcsr decoded wrong metadata");
    }
    {
        Fixture f;
        f.context.mxcsr = 0x7F80;
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData + 0x200);
        code.insert(code.end(), {0xC5,0xF8,0xAE,0x18, 0xC3}); // vstmxcsr [rax]; ret
        f.WriteCode(code);
        f.Run();
        uint32_t stored = 0;
        Require(f.context.TryReadUInt32(kData + 0x200, stored) && stored == 0x7F80,
                "VSTMXCSR did not store the guest control word");
        Require(f.context.mxcsr == 0x7F80,
                "VSTMXCSR changed the guest MXCSR");
    }
    {
        Fixture f;
        f.context.mxcsr = 0x1F80;
        Require(f.context.TryWriteUInt32(kData + 0x200, 0x5F80),
                "could not write VLDMXCSR source");
        std::vector<uint8_t> code;
        WriteU64Imm(code, 0xB8, kData + 0x200);
        code.insert(code.end(), {0xC5,0xF8,0xAE,0x10, 0xC3}); // vldmxcsr [rax]; ret
        f.WriteCode(code);
        f.Run();
        Require(f.context.mxcsr == 0x5F80,
                "VLDMXCSR did not load the guest MXCSR");
    }
    // vcvtss2si VEX.128 (exact PPSA07426/PPSA02113 encodings).
    {
        Fixture f;
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        f.WriteCode({0xC5,0xFA,0x2D,0x1D,0x9A,0x27,0xF1,0x03});
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vcvtss2si decode failed: " + error);
        Require(ins.opcode == GuestOpcode::Cvtss2si && ins.vex &&
                ins.operandCount == 2 &&
                ins.operands[0].kind == OperandKind::Register &&
                ins.operands[0].width == 32 &&
                ins.operands[1].kind == OperandKind::Memory &&
                ins.operands[1].width == 32,
                "vcvtss2si memory form decoded wrong metadata");
        f.WriteCode({0xC5,0x7A,0x2D,0x2D,0xE1,0x7F,0x8A,0x02});
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vcvtss2si second decode failed: " + error);
        Require(ins.opcode == GuestOpcode::Cvtss2si && ins.vex &&
                ins.operandCount == 2 &&
                ins.operands[0].kind == OperandKind::Register &&
                ins.operands[0].width == 32 &&
                ins.operands[1].kind == OperandKind::Memory &&
                ins.operands[1].width == 32,
                "vcvtss2si second memory form decoded wrong metadata");
    }
    {
        Fixture f;
        f.context.mxcsr = 0x1F80;
        f.context.SetXmmRegister(1, FloatBits(2.5f), 0);
        f.WriteCode({0xC5,0xFA,0x2D,0xC1, 0xC3}); // vcvtss2si eax,xmm1; ret
        f.Run();
        Require(static_cast<int32_t>(f.context.GetReg(CpuRegister::Rax)) == 2,
                "VCVTSS2SI nearest-even 2.5 did not round to 2");
    }
    {
        Fixture f;
        f.context.mxcsr = 0x5F80; // guest round toward +infinity
        f.context.SetXmmRegister(1, FloatBits(2.1f), 0);
        f.WriteCode({0xC5,0xFA,0x2D,0xC1, 0xC3}); // vcvtss2si eax,xmm1; ret
        f.Run();
        Require(static_cast<int32_t>(f.context.GetReg(CpuRegister::Rax)) == 3,
                "VCVTSS2SI did not apply the guest MXCSR rounding mode");
    }
    {
        Fixture f;
        f.context.mxcsr = 0x1F80;
        Require(f.context.TryWriteUInt32(kData + 0x300, FloatBits(3.5f)),
                "could not write VCVTSS2SI source");
        f.context.SetReg(CpuRegister::Rcx, kData + 0x300);
        f.WriteCode({0xC5,0xFA,0x2D,0x01, 0xC3}); // vcvtss2si eax,[rcx]; ret
        f.Run();
        Require(static_cast<int32_t>(f.context.GetReg(CpuRegister::Rax)) == 4,
                "VCVTSS2SI memory source did not round 3.5 to 4");
    }
    {
        Fixture f;
        f.context.mxcsr = 0x1F80;
        f.context.SetXmmRegister(1, DoubleBits(4.5), 0);
        f.WriteCode({0xF2,0x48,0x0F,0x2D,0xC1, 0xC3}); // cvtsd2si rax,xmm1; ret
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 4,
                "CVTSD2SI did not round 4.5 to the nearest even value");
    }
    // vcvtdq2ps VEX.256 YMM (exact PPSA03016 encoding).
    {
        Fixture f;
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        f.WriteCode({0xC4,0x41,0x7C,0x5B,0xD9, 0xC3}); // vcvtdq2ps ymm11,ymm9; ret
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vcvtdq2ps ymm decode failed: " + error);
        Require(ins.opcode == GuestOpcode::Cvtdq2ps && ins.vex &&
                ins.vectorWidth == 256 && ins.operandCount == 2 &&
                ins.operands[0].kind == OperandKind::Ymm && ins.operands[0].reg == 11 &&
                ins.operands[1].kind == OperandKind::Ymm && ins.operands[1].reg == 9,
                "vcvtdq2ps ymm decoded wrong metadata");
        f.context.SetXmmRegister(9, Dwords(1, 2), Dwords(3, 4));
        f.context.SetYmmUpper(9, Dwords(5, 6), Dwords(7, 8));
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(11, low, high);
        f.context.GetYmmUpper(11, upperLow, upperHigh);
        Require(low == Dwords(FloatBits(1.0f), FloatBits(2.0f)) &&
                high == Dwords(FloatBits(3.0f), FloatBits(4.0f)) &&
                upperLow == Dwords(FloatBits(5.0f), FloatBits(6.0f)) &&
                upperHigh == Dwords(FloatBits(7.0f), FloatBits(8.0f)),
                "VCVTDQ2PS VEX.256 did not convert all eight lanes");
    }
    // vpmaxuw VEX.256 (exact PPSA02113 encoding; 0x75 carries VEX.L=1).
    {
        auto Words4 = [](uint16_t a, uint16_t b, uint16_t c, uint16_t d) {
            return static_cast<uint64_t>(a) | (static_cast<uint64_t>(b) << 16) |
                (static_cast<uint64_t>(c) << 32) | (static_cast<uint64_t>(d) << 48);
        };
        Fixture f;
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        f.WriteCode({0xC4,0xE2,0x75,0x3E,0xD5}); // vpmaxuw ymm2,ymm1,ymm5
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vpmaxuw decode failed: " + error);
        Require(ins.opcode == GuestOpcode::VectorMisc && ins.vex &&
                ins.vectorMisc == VectorMiscOp::PMax && ins.vectorUnsigned &&
                ins.vectorElementBits == 16 && ins.vectorWidth == 256 &&
                ins.operandCount == 3 &&
                ins.operands[0].kind == OperandKind::Ymm && ins.operands[0].reg == 2 &&
                ins.operands[1].kind == OperandKind::Ymm && ins.operands[1].reg == 1 &&
                ins.operands[2].kind == OperandKind::Ymm && ins.operands[2].reg == 5,
                "vpmaxuw decoded wrong metadata");
        f.context.SetXmmRegister(1, Words4(0x0001, 0xFFFF, 0x7FFF, 0x8000),
            Words4(10, 20, 30, 40));
        f.context.SetYmmUpper(1, Words4(50, 60, 70, 80),
            Words4(0x8000, 0x7FFF, 0xFFFF, 0x0001));
        f.context.SetXmmRegister(5, Words4(2, 1, 0x8000, 0x7FFF),
            Words4(40, 30, 20, 10));
        f.context.SetYmmUpper(5, Words4(80, 70, 60, 50),
            Words4(0x7FFF, 0x8000, 0x0001, 0xFFFF));
        f.context.SetXmmRegister(2, 0x1111111111111111ULL, 0x2222222222222222ULL);
        f.context.SetYmmUpper(2, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        f.WriteCode({0xC4,0xE2,0x75,0x3E,0xD5,0xC3}); // vpmaxuw ymm2,ymm1,ymm5; ret
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(2, low, high);
        f.context.GetYmmUpper(2, upperLow, upperHigh);
        Require(low == Words4(2, 0xFFFF, 0x8000, 0x8000) &&
                high == Words4(40, 30, 30, 40) &&
                upperLow == Words4(80, 70, 70, 80) &&
                upperHigh == Words4(0x8000, 0x8000, 0xFFFF, 0xFFFF),
                "VPMAXUW did not compute the unsigned 16-bit maximum across all lanes");
    }
    // vpminsd VEX.128 (exact PPSA07426 encoding).
    {
        Fixture f;
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        f.WriteCode({0xC4,0xC2,0x79,0x39,0xC5}); // vpminsd xmm0,xmm0,xmm13
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vpminsd decode failed: " + error);
        Require(ins.opcode == GuestOpcode::VectorMisc && ins.vex &&
                ins.vectorMisc == VectorMiscOp::PMin && !ins.vectorUnsigned &&
                ins.vectorElementBits == 32 && ins.vectorWidth == 128 &&
                ins.operandCount == 3 &&
                ins.operands[0].kind == OperandKind::Xmm && ins.operands[0].reg == 0 &&
                ins.operands[1].kind == OperandKind::Xmm && ins.operands[1].reg == 0 &&
                ins.operands[2].kind == OperandKind::Xmm && ins.operands[2].reg == 13,
                "vpminsd decoded wrong metadata");
        f.context.SetXmmRegister(0, Dwords(0xFFFFFFFBu, 10u),
            Dwords(0x80000000u, 0x7FFFFFFFu));
        f.context.SetXmmRegister(13, Dwords(3u, 0xFFFFFFECu),
            Dwords(0xFFFFFFFFu, 0x7FFFFFFFu));
        f.context.SetYmmUpper(0, 0xAAAAAAAAAAAAAAAAULL, 0xBBBBBBBBBBBBBBBBULL);
        f.WriteCode({0xC4,0xC2,0x79,0x39,0xC5,0xC3}); // vpminsd xmm0,xmm0,xmm13; ret
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == Dwords(0xFFFFFFFBu, 0xFFFFFFECu) &&
                high == Dwords(0x80000000u, 0x7FFFFFFFu) &&
                upperLow == 0 && upperHigh == 0,
                "VPMINSD did not compute the signed 32-bit minimum or clear upper lanes");
    }
    // vbroadcastf128 ymm0, xmmword ptr [rax] must broadcast the loaded 16-byte
    // memory source into both YMM lanes. The MallocBinned3 FPoolInfoLarge fill
    // (PPSA29344/23226/16527/10053) stores this result over every pool header.
    {
        Fixture f;
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        f.WriteCode({0xC4,0xE2,0x7D,0x1A,0x00}); // vbroadcastf128 ymm0,[rax]
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "vbroadcastf128 decode failed: " + error);
        Require(ins.opcode == GuestOpcode::VectorMisc && ins.vex &&
                ins.vectorMisc == VectorMiscOp::Vbroadcast128 &&
                ins.vectorWidth == 256 && ins.operandCount == 2 &&
                ins.operands[0].kind == OperandKind::Ymm && ins.operands[0].reg == 0 &&
                ins.operands[1].kind == OperandKind::Memory &&
                ins.operands[1].width == 128,
                "vbroadcastf128 decoded wrong metadata");
        const std::array<uint8_t, 16> header = {
            0x34,0x12,0x43,0x39, 0,0,0,0, 0,0,0,0, 0,0,0,0};
        Require(f.memory->TryWrite(kData + 0x300, header.data(), header.size()),
                "could not write vbroadcastf128 source");
        f.context.SetReg(CpuRegister::Rax, kData + 0x300);
        f.context.SetXmmRegister(0, 0x1111111111111111ULL, 0x2222222222222222ULL);
        f.context.SetYmmUpper(0, 0x3333333333333333ULL, 0x4444444444444444ULL);
        f.WriteCode({0xC4,0xE2,0x7D,0x1A,0x00, 0xC3}); // vbroadcastf128 ymm0,[rax]; ret
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(0, low, high);
        f.context.GetYmmUpper(0, upperLow, upperHigh);
        Require(low == 0x0000000039431234ULL && high == 0 &&
                upperLow == 0x0000000039431234ULL && upperHigh == 0,
                "VBROADCASTF128 did not broadcast the loaded 128-bit memory source");
    }
}

void TestBls() {
    {
        Fixture f;
        f.WriteCode({0xC4,0xE2,0x70,0xF3,0xD9,0xC3}); // blsi ecx,ecx; ret
        f.context.SetReg(CpuRegister::Rcx, 0x80);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 0x80 &&
                (f.context.rflags & kFlagCF) == 0 && (f.context.rflags & kFlagZF) == 0,
                "BLSI did not isolate the lowest set bit");
    }
    {
        Fixture f;
        f.WriteCode({0xC4,0xE2,0x70,0xF3,0xCB,0xC3}); // blsr ecx,ebx; ret
        f.context.SetReg(CpuRegister::Rbx, 0x240);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 0x200,
                "BLSR did not clear the lowest set bit");
    }
    {
        Fixture f;
        f.WriteCode({0xC4,0xE2,0x70,0xF3,0xD3,0xC3}); // blsmsk ecx,ebx; ret
        f.context.SetReg(CpuRegister::Rbx, 0x240);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 0x7F,
                "BLSMSK did not build the mask through the lowest set bit");
    }
    {
        Fixture f;
        f.WriteCode({0xC4,0xE2,0x70,0xF3,0xD9,0xC3}); // blsi ecx,ecx; ret
        f.context.SetReg(CpuRegister::Rcx, 0);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 0 &&
                (f.context.rflags & kFlagCF) != 0 && (f.context.rflags & kFlagZF) != 0,
                "BLSI did not report a zero source");
    }
}

void TestBzhi() {
    {
        Fixture f;
        f.WriteCode({0xC4,0xE2,0xE8,0xF5,0xC1,0xC3}); // bzhi rax,rcx,rdx; ret
        f.context.SetReg(CpuRegister::Rcx, 0xFFFFFFFFFFFFFFFFULL);
        f.context.SetReg(CpuRegister::Rdx, 0);
        f.context.rflags |= kFlagOF | kFlagPF | kFlagAF;
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0 &&
                (f.context.rflags & (kFlagCF | kFlagZF | kFlagSF | kFlagOF)) == kFlagZF,
                "BZHI with index 0 did not produce zero and ZF without CF/SF/OF");
    }
    {
        Fixture f;
        f.WriteCode({0xC4,0xE2,0x68,0xF5,0xC1,0xC3}); // bzhi eax,ecx,edx; ret
        f.context.SetReg(CpuRegister::Rcx, 0xFFFFFFFFULL);
        f.context.SetReg(CpuRegister::Rdx, 32);
        f.context.rflags |= kFlagOF;
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0xFFFFFFFFULL &&
                (f.context.rflags & (kFlagCF | kFlagZF | kFlagSF | kFlagOF)) ==
                    (kFlagCF | kFlagSF),
                "32-bit BZHI with index equal to operand size did not copy the source and set CF/SF");
    }
    {
        Fixture f;
        f.WriteCode({0xC4,0xE2,0xE8,0xF5,0xC1,0xC3}); // bzhi rax,rcx,rdx; ret
        f.context.SetReg(CpuRegister::Rcx, 0x123456789ABCDEF0ULL);
        f.context.SetReg(CpuRegister::Rdx, 0x120000000000000CULL);
        f.context.rflags |= kFlagOF;
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0xEF0 &&
                (f.context.rflags & (kFlagCF | kFlagZF | kFlagSF | kFlagOF)) == 0,
                "64-bit BZHI did not use the low index byte or keep the requested mask");
    }
    {
        Fixture f;
        f.WriteCode({0xC4,0xE2,0xE8,0xF5,0x07,0xC3}); // bzhi rax,qword [rdi],rdx; ret
        f.context.TryWriteUInt64(kData, 0xFEDCBA9876543210ULL);
        f.context.SetReg(CpuRegister::Rdi, kData);
        f.context.SetReg(CpuRegister::Rdx, 64);
        f.context.rflags |= kFlagOF;
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0xFEDCBA9876543210ULL &&
                (f.context.rflags & (kFlagCF | kFlagZF | kFlagSF | kFlagOF)) ==
                    (kFlagCF | kFlagSF),
                "64-bit memory-source BZHI with index equal to operand size was incorrect");
    }
    {
        Fixture f;
        f.WriteCode({0xC4,0xE2,0x68,0xF5,0x07,0xC3}); // bzhi eax,dword [rdi],edx; ret
        f.context.TryWriteUInt32(kData, 0x80000010U);
        f.context.SetReg(CpuRegister::Rdi, kData);
        f.context.SetReg(CpuRegister::Rdx, 0x100); // low byte 0
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0 &&
                (f.context.rflags & (kFlagCF | kFlagZF | kFlagSF | kFlagOF)) == kFlagZF,
                "32-bit memory-source BZHI did not mask the index to its low byte");
    }
    {
        Fixture f;
        f.WriteCode({0xC4,0xE2,0xE8,0xF5,0xC1,0xC3}); // bzhi rax,rcx,rdx; ret
        f.context.SetReg(CpuRegister::Rcx, 0x8000000000000000ULL);
        f.context.SetReg(CpuRegister::Rdx, 63);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0 &&
                (f.context.rflags & (kFlagCF | kFlagZF | kFlagSF | kFlagOF)) == kFlagZF,
                "BZHI did not clear the sign bit when the mask excludes bit 63");
    }
    {
        Fixture f;
        f.WriteCode({0xC4,0xE2,0xE8,0xF5,0xC1,0xC3}); // bzhi rax,rcx,rdx; ret
        f.context.SetReg(CpuRegister::Rcx, 0x8000000000000000ULL);
        f.context.SetReg(CpuRegister::Rdx, 64);
        f.context.rflags |= kFlagOF;
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0x8000000000000000ULL &&
                (f.context.rflags & (kFlagCF | kFlagZF | kFlagSF | kFlagOF)) ==
                    (kFlagCF | kFlagSF),
                "64-bit BZHI with index equal to operand size did not preserve the source and set CF/SF");
    }
}

void TestHighByteRegisters() {
    {
        Fixture f;
        f.WriteCode({0x0F,0xB6,0xFD,0xC3}); // movzx edi,ch; ret
        f.context.SetReg(CpuRegister::Rcx, 0x71CA22C4ULL);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rdi) == 0x22,
                "MOVZX did not read the CH high byte");
    }
    {
        Fixture f;
        f.WriteCode({0x88,0xC5,0xC3}); // mov ch,al; ret
        f.context.SetReg(CpuRegister::Rax, 0xAB);
        f.context.SetReg(CpuRegister::Rcx, 0x11223344ULL);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 0x1122AB44ULL,
                "MOV to CH did not preserve the other register bytes");
    }
    {
        Fixture f;
        f.WriteCode({0x00,0xC4,0xC3}); // add ah,al; ret
        f.context.SetReg(CpuRegister::Rax, 0x11221205ULL);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0x11221705ULL,
                "ADD did not operate on the AH high byte");
    }
    {
        Fixture f;
        f.WriteCode({0xFE,0xC5,0xC3}); // inc ch; ret
        f.context.SetReg(CpuRegister::Rcx, 0x112233FFULL);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 0x112234FFULL,
                "INC did not operate on the CH high byte: " +
                    std::to_string(f.context.GetReg(CpuRegister::Rcx)));
    }
    {
        Fixture f;
        f.WriteCode({0x84,0xC0,0x0F,0x94,0xC4,0xC3}); // test al,al; setz ah; ret
        f.context.SetReg(CpuRegister::Rax, 0x11220000ULL);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0x11220100ULL,
                "SETZ did not write the AH high byte");
    }
}

void TestMulDiv() {
    {
        Fixture f;
        f.WriteCode({0x48,0xF7,0xE1, 0xC3}); // mul rcx
        f.context.SetReg(CpuRegister::Rax, 3);
        f.context.SetReg(CpuRegister::Rcx, 5);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 15 &&
                f.context.GetReg(CpuRegister::Rdx) == 0 &&
                (f.context.rflags & (kFlagCF | kFlagOF)) == 0,
                "MUL did not produce RDX:RAX=15 or cleared the overflow flags");
    }
    {
        Fixture f;
        f.context.TryWriteUInt64(kData, 7);
        f.context.SetReg(CpuRegister::Rbx, kData);
        f.context.SetReg(CpuRegister::Rax, 6);
        f.WriteCode({0x48,0xF7,0x23, 0xC3}); // mul qword [rbx]
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 42 &&
                f.context.GetReg(CpuRegister::Rdx) == 0 &&
                (f.context.rflags & (kFlagCF | kFlagOF)) == 0,
                "MUL with a memory source clobbered the guest multiplicand");
    }
    {
        Fixture f;
        f.context.TryWriteUInt32(kData, 7);
        f.context.SetReg(CpuRegister::Rbx, kData);
        f.context.SetReg(CpuRegister::Rax, 6);
        f.WriteCode({0xF7,0x23, 0xC3}); // mul dword [rbx]
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 42 &&
                f.context.GetReg(CpuRegister::Rdx) == 0,
                "32-bit MUL with a memory source clobbered the guest multiplicand");
    }
    {
        Fixture f;
        f.context.TryWriteUInt16(kData, 7);
        f.context.SetReg(CpuRegister::Rbx, kData);
        f.context.SetReg(CpuRegister::Rax, 6);
        f.WriteCode({0x66,0xF7,0x23, 0xC3}); // mul word [rbx]
        f.Run();
        Require((f.context.GetReg(CpuRegister::Rax) & 0xFFFF) == 42 &&
                (f.context.GetReg(CpuRegister::Rdx) & 0xFFFF) == 0,
                "16-bit MUL with a memory source clobbered the guest multiplicand");
    }
    {
        Fixture f;
        const uint8_t byteValue = 7;
        f.memory->TryWrite(kData, &byteValue, 1);
        f.context.SetReg(CpuRegister::Rbx, kData);
        f.context.SetReg(CpuRegister::Rax, 6);
        f.WriteCode({0xF6,0x23, 0xC3}); // mul byte [rbx]
        f.Run();
        Require((f.context.GetReg(CpuRegister::Rax) & 0xFFFF) == 42,
                "8-bit MUL with a memory source clobbered the guest multiplicand");
    }
    {
        Fixture f;
        f.context.TryWriteUInt64(kData, 3);
        f.context.SetReg(CpuRegister::Rbx, kData);
        f.context.SetReg(CpuRegister::Rax, 0xFFFFFFFFFFFFFFFEULL); // -2
        f.WriteCode({0x48,0xF7,0x2B, 0xC3}); // imul qword [rbx]
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0xFFFFFFFFFFFFFFFAULL &&
                f.context.GetReg(CpuRegister::Rdx) == UINT64_MAX,
                "IMUL with a memory source clobbered the guest multiplicand");
    }
    {
        Fixture f;
        f.WriteCode({0x48,0xF7,0xE1, 0xC3});
        f.context.SetReg(CpuRegister::Rax, 0xFFFFFFFFFFFFFFFFULL);
        f.context.SetReg(CpuRegister::Rcx, 2);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0xFFFFFFFFFFFFFFFEULL &&
                f.context.GetReg(CpuRegister::Rdx) == 1 &&
                (f.context.rflags & (kFlagCF | kFlagOF)) == (kFlagCF | kFlagOF),
                "64-bit MUL did not produce the high half or set CF/OF");
    }
    {
        Fixture f;
        f.WriteCode({0xF7,0xF1, 0xC3}); // div ecx
        f.context.SetReg(CpuRegister::Rax, 100);
        f.context.SetReg(CpuRegister::Rdx, 0);
        f.context.SetReg(CpuRegister::Rcx, 7);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 14 &&
                f.context.GetReg(CpuRegister::Rdx) == 2,
                "32-bit DIV produced an incorrect quotient or remainder");
    }
    {
        Fixture f;
        f.WriteCode({0xF7,0xF9, 0xC3}); // idiv ecx
        f.context.SetReg(CpuRegister::Rax, 0xFFFFFF9CULL); // -100
        f.context.SetReg(CpuRegister::Rdx, 0xFFFFFFFFULL);
        f.context.SetReg(CpuRegister::Rcx, 7);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0xFFFFFFF2ULL &&
                f.context.GetReg(CpuRegister::Rdx) == 0xFFFFFFFEULL,
                "32-bit IDIV produced an incorrect signed quotient or remainder");
    }
    {
        Fixture f;
        f.WriteCode({0xF7,0xF1, 0xC3});
        f.context.SetReg(CpuRegister::Rax, 1);
        f.context.SetReg(CpuRegister::Rdx, 0);
        f.context.SetReg(CpuRegister::Rcx, 0);
        HLE::OrbisGen2Result result{};
        Require(f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result),
                "divide by zero did not complete as a guest trap");
        Require(result == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP &&
                f.backend.LastError().find("divide error") != std::string::npos,
                "divide by zero was not reported as a guest divide error");
        Require(f.context.GetReg(CpuRegister::Rax) == 1,
                "divide error modified the guest accumulator");
    }
    {
        Fixture f;
        f.WriteCode({0x48,0xF7,0xE9, 0xC3}); // imul rcx
        f.context.SetReg(CpuRegister::Rax, 0xFFFFFFFFFFFFFFFEULL); // -2
        f.context.SetReg(CpuRegister::Rcx, 3);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0xFFFFFFFFFFFFFFFAULL &&
                f.context.GetReg(CpuRegister::Rdx) == UINT64_MAX,
                "64-bit one-operand IMUL did not produce the signed high/low halves (RAX=0x" +
                std::to_string(f.context.GetReg(CpuRegister::Rax)) + " RDX=0x" +
                std::to_string(f.context.GetReg(CpuRegister::Rdx)) + ")");
    }
    {
        Fixture f;
        f.WriteCode({0xF6,0xE9, 0xC3}); // imul cl
        f.context.SetReg(CpuRegister::Rax, 0xFE); // -2
        f.context.SetReg(CpuRegister::Rcx, 3);
        f.Run();
        Require((f.context.GetReg(CpuRegister::Rax) & 0xFFFF) == 0xFFFA,
                "8-bit one-operand IMUL did not write AX");
    }
    {
        Fixture f;
        f.WriteCode({0x66,0xF7,0xE9, 0xC3}); // imul cx
        f.context.SetReg(CpuRegister::Rax, 0xFFFE); // -2
        f.context.SetReg(CpuRegister::Rcx, 3);
        f.Run();
        Require((f.context.GetReg(CpuRegister::Rax) & 0xFFFF) == 0xFFFA &&
                (f.context.GetReg(CpuRegister::Rdx) & 0xFFFF) == 0xFFFF,
                "16-bit one-operand IMUL did not write DX:AX");
    }
    {
        Fixture f;
        f.WriteCode({0xF6,0xF9, 0xC3}); // idiv cl
        f.context.SetReg(CpuRegister::Rax, 0xFF9C); // AX=-100
        f.context.SetReg(CpuRegister::Rcx, 7);
        f.Run();
        Require((f.context.GetReg(CpuRegister::Rax) & 0xFFFF) == 0xFEF2,
                "8-bit IDIV produced an incorrect signed quotient/remainder");
    }
    {
        Fixture f;
        f.WriteCode({0x66,0xF7,0xF9, 0xC3}); // idiv cx
        f.context.SetReg(CpuRegister::Rax, 0xFF9C);
        f.context.SetReg(CpuRegister::Rdx, 0xFFFF); // DX:AX=-100
        f.context.SetReg(CpuRegister::Rcx, 7);
        f.Run();
        Require((f.context.GetReg(CpuRegister::Rax) & 0xFFFF) == 0xFFF2 &&
                (f.context.GetReg(CpuRegister::Rdx) & 0xFFFF) == 0xFFFE,
                "16-bit IDIV produced an incorrect signed quotient/remainder");
    }
    {
        Fixture f;
        f.WriteCode({0x48,0xF7,0xF1, 0xC3}); // div rcx
        f.context.SetReg(CpuRegister::Rax, 100);
        f.context.SetReg(CpuRegister::Rdx, 0);
        f.context.SetReg(CpuRegister::Rcx, 7);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 14 &&
                f.context.GetReg(CpuRegister::Rdx) == 2,
                "64-bit DIV produced an incorrect quotient or remainder");
    }
    {
        Fixture f;
        f.WriteCode({0x48,0xF7,0xF9, 0xC3}); // idiv rcx
        f.context.SetReg(CpuRegister::Rax, 0xFFFFFFFFFFFFFF9CULL); // -100
        f.context.SetReg(CpuRegister::Rdx, UINT64_MAX);
        f.context.SetReg(CpuRegister::Rcx, 7);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0xFFFFFFFFFFFFFFF2ULL &&
                f.context.GetReg(CpuRegister::Rdx) == 0xFFFFFFFFFFFFFFFEULL,
                "64-bit IDIV produced an incorrect signed quotient or remainder");
    }
    {
        Fixture f;
        f.WriteCode({0xF6,0xE1, 0xC3}); // mul cl
        f.context.SetReg(CpuRegister::Rax, 0xFE);
        f.context.SetReg(CpuRegister::Rcx, 2);
        f.Run();
        Require((f.context.GetReg(CpuRegister::Rax) & 0xFFFF) == 0x01FC &&
                (f.context.rflags & (kFlagCF | kFlagOF)) == (kFlagCF | kFlagOF),
                "8-bit MUL did not produce AX or set CF/OF");
    }
    {
        Fixture f;
        f.WriteCode({0x66,0xF7,0xE1, 0xC3}); // mul cx
        f.context.SetReg(CpuRegister::Rax, 0xFFFF);
        f.context.SetReg(CpuRegister::Rcx, 2);
        f.Run();
        Require((f.context.GetReg(CpuRegister::Rax) & 0xFFFF) == 0xFFFE &&
                (f.context.GetReg(CpuRegister::Rdx) & 0xFFFF) == 1 &&
                (f.context.rflags & (kFlagCF | kFlagOF)) == (kFlagCF | kFlagOF),
                "16-bit MUL did not produce DX:AX or set CF/OF");
    }
    {
        Fixture f;
        f.WriteCode({0xF7,0xE1, 0xC3}); // mul ecx
        f.context.SetReg(CpuRegister::Rax, 0xFFFFFFFFULL);
        f.context.SetReg(CpuRegister::Rcx, 2);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0xFFFFFFFEULL &&
                f.context.GetReg(CpuRegister::Rdx) == 1 &&
                (f.context.rflags & (kFlagCF | kFlagOF)) == (kFlagCF | kFlagOF),
                "32-bit MUL did not produce EDX:EAX or set CF/OF");
    }
    {
        Fixture f;
        f.WriteCode({0xF6,0xF1, 0xC3}); // div cl
        f.context.SetReg(CpuRegister::Rax, 0x0107);
        f.context.SetReg(CpuRegister::Rdx, 0);
        f.context.SetReg(CpuRegister::Rcx, 2);
        f.Run();
        Require((f.context.GetReg(CpuRegister::Rax) & 0xFFFF) == 0x0183,
                "8-bit DIV did not write AL/AH correctly");
    }
    {
        Fixture f;
        f.WriteCode({0x66,0xF7,0xF1, 0xC3}); // div cx
        f.context.SetReg(CpuRegister::Rax, 60000);
        f.context.SetReg(CpuRegister::Rdx, 0);
        f.context.SetReg(CpuRegister::Rcx, 7);
        f.Run();
        Require((f.context.GetReg(CpuRegister::Rax) & 0xFFFF) == 8571 &&
                (f.context.GetReg(CpuRegister::Rdx) & 0xFFFF) == 3,
                "16-bit DIV did not produce AX/DX correctly (RAX=0x" +
                std::to_string(f.context.GetReg(CpuRegister::Rax) & 0xFFFF) +
                " RDX=0x" + std::to_string(f.context.GetReg(CpuRegister::Rdx) & 0xFFFF) + ")");
    }
    {
        Fixture f;
        f.WriteCode({0xF6,0xF1, 0xC3}); // div cl
        f.context.SetReg(CpuRegister::Rax, 0x0200);
        f.context.SetReg(CpuRegister::Rcx, 1);
        HLE::OrbisGen2Result result{};
        Require(f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result) &&
                result == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP,
                "8-bit DIV quotient overflow did not raise a guest divide error");
    }
    {
        Fixture f;
        f.WriteCode({0x48,0xF7,0xF1, 0xC3}); // div rcx
        f.context.SetReg(CpuRegister::Rax, 0);
        f.context.SetReg(CpuRegister::Rdx, 1);
        f.context.SetReg(CpuRegister::Rcx, 1);
        HLE::OrbisGen2Result result{};
        Require(f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result) &&
                result == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP &&
                f.context.GetReg(CpuRegister::Rax) == 0 &&
                f.context.GetReg(CpuRegister::Rdx) == 1,
                "64-bit DIV overflow did not trap or modified architectural registers");
    }
    {
        Fixture f;
        f.WriteCode({0x48,0xF7,0xF9, 0xC3}); // idiv rcx
        f.context.SetReg(CpuRegister::Rax, 0);
        f.context.SetReg(CpuRegister::Rdx, 0x8000000000000000ULL);
        f.context.SetReg(CpuRegister::Rcx, UINT64_MAX); // -1
        HLE::OrbisGen2Result result{};
        Require(f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result) &&
                result == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP,
                "INT64_MIN / -1 did not raise a guest divide error");
    }
}

void TestMxcsr() {
    {
        Fixture f;
        f.context.mxcsr = 0x1F80;
        f.context.SetXmmRegister(0, 0x3F800000ULL, 0); // 1.0f
        f.context.SetXmmRegister(1, 0, 0);            // 0.0f
        f.WriteCode({0x0F,0x5E,0xC1,0xC3});            // divss xmm0,xmm1
        f.Run();
        Require((f.context.mxcsr & 0x3F) != 0 &&
                (f.context.mxcsr & (1u << 2)) != 0,
                "masked DIVSS did not merge the zero-divide MXCSR status bit");
        Require((f.context.mxcsr & 0x1F80) == 0x1F80,
                "MXCSR status merge disturbed the guest control/mask bits");
    }
    {
        Fixture f;
        f.context.mxcsr = 0x7F80; // all exceptions masked, round-to-nearest
        f.context.SetXmmRegister(0, 0x3F800000ULL, 0); // 1.0f
        f.context.SetXmmRegister(1, 0x3F800000ULL, 0); // 1.0f
        f.WriteCode({0x0F,0x58,0xC1,0xC3}); // addss xmm0,xmm1
        f.Run();
        Require((f.context.mxcsr & 0x3F) == 0,
                "clean SSE operation invented an MXCSR exception status");
        Require((f.context.mxcsr & 0x7F80) == 0x7F80,
                "clean SSE operation changed guest MXCSR control bits");
    }
    {
        Fixture f;
        f.context.mxcsr = 0x1F80;
        f.context.SetXmmRegister(0, 0x3F800000ULL, 0);
        f.context.SetXmmRegister(1, 0x7FC00000ULL, 0); // qNaN
        f.WriteCode({0x0F,0x2E,0xC1, 0xC3}); // ucomiss xmm0,xmm1
        f.Run();
        Require((f.context.rflags & (kFlagCF | kFlagPF | kFlagZF)) ==
                    (kFlagCF | kFlagPF | kFlagZF),
                "UCOMISS did not set unordered flags for a qNaN operand");
        Require((f.context.mxcsr & 0x3F) == 0,
                "UCOMISS with a qNaN incorrectly raised an MXCSR invalid exception");
    }
    {
        Fixture f;
        f.context.mxcsr = 0x1F80;
        f.context.SetXmmRegister(0, 0x3F800000ULL, 0);
        f.context.SetXmmRegister(1, 0x7FC00000ULL, 0); // qNaN
        f.WriteCode({0x0F,0x2F,0xC1, 0xC3}); // comiss xmm0,xmm1
        f.Run();
        Require((f.context.rflags & (kFlagCF | kFlagPF | kFlagZF)) ==
                    (kFlagCF | kFlagPF | kFlagZF),
                "COMISS did not set unordered flags for a qNaN operand");
        Require((f.context.mxcsr & 0x1) != 0,
                "COMISS with a qNaN did not raise the MXCSR invalid exception");
        Require((f.context.mxcsr & 0x1F80) == 0x1F80,
                "COMISS invalid status changed guest MXCSR control bits");
    }
    {
        Fixture f;
        f.context.mxcsr = 0x1F80;
        f.context.SetXmmRegister(0, 0x3F800000ULL, 0);
        f.context.SetXmmRegister(1, 0x7F800001ULL, 0); // sNaN
        f.WriteCode({0x0F,0x2E,0xC1, 0xC3}); // ucomiss xmm0,xmm1
        f.Run();
        Require((f.context.mxcsr & 0x1) != 0,
                "UCOMISS with an sNaN did not raise the MXCSR invalid exception");
    }
    {
        Fixture f;
        f.context.mxcsr = 0x5F80; // round toward +infinity, all exceptions masked
        f.context.SetXmmRegister(0, 0x3F800000ULL, 0);
        f.context.SetXmmRegister(1, 0x33800000ULL, 0); // 2^-24
        f.WriteCode({0xF3,0x0F,0x58,0xC1, 0xC3}); // addss xmm0,xmm1
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        Require(static_cast<uint32_t>(low) == 0x3F800001ULL,
                "guest round-toward-positive-infinity was not applied to ADDSS");
        Require((f.context.mxcsr & 0x6000) == 0x4000,
                "guestr rounding control was not preserved in MXCSR");
    }
    {
        Fixture f;
        f.context.mxcsr = 0x9F80; // flush-to-zero, all exceptions masked
        f.context.SetXmmRegister(0, 0x0D800000ULL, 0); // 2^-100
        f.context.SetXmmRegister(1, 0x30800000ULL, 0); // 2^-30
        f.WriteCode({0xF3,0x0F,0x59,0xC1, 0xC3}); // mulss xmm0,xmm1
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        Require(low == 0, "FTZ did not flush a subnormal MULSS result to zero");
        Require((f.context.mxcsr & 0x8000) != 0,
                "FTZ control bit was not preserved in MXCSR");
    }
    {
        Fixture f;
        f.context.mxcsr = 0x1FC0; // denormals-are-zero, all exceptions masked
        f.context.SetXmmRegister(0, 0x00000001ULL, 0); // smallest subnormal
        f.context.SetXmmRegister(1, 0x3F800000ULL, 0);
        f.WriteCode({0xF3,0x0F,0x59,0xC1, 0xC3}); // mulss xmm0,xmm1
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        Require(low == 0, "DAZ did not treat a subnormal MULSS input as zero");
        Require((f.context.mxcsr & 0x40) != 0,
                "DAZ control bit was not preserved in MXCSR");
    }
    {
        Fixture f;
        f.context.mxcsr = 0x1F80;
        f.context.SetXmmRegister(0, 0x0D800000ULL, 0); // 2^-100
        f.context.SetXmmRegister(1, 0x30800000ULL, 0); // 2^-30
        f.WriteCode({0xF3,0x0F,0x59,0xC1, 0xC3}); // mulss xmm0,xmm1
        f.Run();
        uint64_t low = 0, high = 0;
        f.context.GetXmmRegister(0, low, high);
        Require(low != 0, "default MXCSR incorrectly flushed a subnormal result to zero");
    }
}

void TestCpuid() {
    {
        Fixture f;
        f.WriteCode({0x0F,0x31,0xC3}); // rdtsc; ret
        f.Run();
        Require((f.context.GetReg(CpuRegister::Rax) | f.context.GetReg(CpuRegister::Rdx)) != 0,
                "RDTSC did not return a timestamp in EDX:EAX");
    }
    {
        Fixture f;
        f.WriteCode({0x0F,0xA2,0xC3});
        f.context.SetReg(CpuRegister::Rax, 0);
        f.context.SetReg(CpuRegister::Rcx, 0);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0xD &&
                f.context.GetReg(CpuRegister::Rbx) == 0x7279614CULL &&
                f.context.GetReg(CpuRegister::Rdx) == 0x55504320ULL &&
                f.context.GetReg(CpuRegister::Rcx) == 0x35535061ULL,
                "CPUID leaf 0 did not report the synthetic vendor and maximum leaf");
    }
    {
        Fixture f;
        f.WriteCode({0x0F,0xA2,0xC3});
        f.context.SetReg(CpuRegister::Rax, 1);
        f.context.SetReg(CpuRegister::Rcx, 0);
        f.Run();
        const uint64_t ecx = f.context.GetReg(CpuRegister::Rcx);
        const uint64_t edx = f.context.GetReg(CpuRegister::Rdx);
        Require((ecx & ((1ULL << 26) | (1ULL << 27))) == ((1ULL << 26) | (1ULL << 27)),
                "CPUID leaf 1 did not advertise the implemented XSAVE state model");
        Require((edx & (1ULL << 26)) != 0, "CPUID leaf 1 did not advertise SSE2");
        Require((ecx & ((1ULL << 12) | (1ULL << 25))) == 0,
                "CPUID leaf 1 advertised unimplemented FMA/AES");
        const bool avx = (ecx & (1ULL << 28)) != 0;
        Require(!avx || (ecx & (1ULL << 27)) != 0,
                "CPUID advertised AVX without OSXSAVE/XSAVE state support");
        Require((edx & (1ULL << 24)) != 0,
                "CPUID did not advertise implemented FXSAVE/FXRSTOR support");
        Require((ecx & ((1ULL << 0) | (1ULL << 9) | (1ULL << 19) |
                        (1ULL << 28))) == 0,
                "CPUID advertised a partial SSE3/SSSE3/SSE4.1/AVX family");
    }
    {
        Fixture f;
        f.WriteCode({0x0F,0xA2,0xC3});
        f.context.SetReg(CpuRegister::Rax, 7);
        f.context.SetReg(CpuRegister::Rcx, 0);
        f.Run();
        Require((f.context.GetReg(CpuRegister::Rbx) & ~(1ULL << 5)) == 0,
                "CPUID leaf 7 advertised unsupported BMI/AVX-512 bits");
    }
    {
        Fixture f;
        f.WriteCode({0x0F,0xA2,0xC3});
        f.context.SetReg(CpuRegister::Rax, 0xD);
        f.context.SetReg(CpuRegister::Rcx, 0);
        f.Run();
        Require((f.context.GetReg(CpuRegister::Rax) & 0x7) == 0x7 &&
                f.context.GetReg(CpuRegister::Rbx) == 832,
                "CPUID leaf 0xD did not describe the implemented XCR0 area");
        f.context.SetReg(CpuRegister::Rsp, kStack + 0x8000);
        f.context.SetReg(CpuRegister::Rax, 0xD);
        f.context.SetReg(CpuRegister::Rcx, 1);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 160 &&
                    f.context.GetReg(CpuRegister::Rbx) == 0,
                "CPUID 0xD:1 x87 size/offset");
        f.context.SetReg(CpuRegister::Rsp, kStack + 0x8000);
        f.context.SetReg(CpuRegister::Rax, 0xD);
        f.context.SetReg(CpuRegister::Rcx, 2);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 416 &&
                    f.context.GetReg(CpuRegister::Rbx) == 160,
                "CPUID 0xD:2 SSE size/offset");
        f.context.SetReg(CpuRegister::Rsp, kStack + 0x8000);
        f.context.SetReg(CpuRegister::Rax, 0xD);
        f.context.SetReg(CpuRegister::Rcx, 3);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 256 &&
                    f.context.GetReg(CpuRegister::Rbx) == 576,
                "CPUID 0xD:3 YMM size/offset");
    }
    {
        Fixture f;
        f.WriteCode({0x0F,0x01,0xD0,0xC3}); // xgetbv
        f.context.SetReg(CpuRegister::Rcx, 0);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0x7 &&
                f.context.GetReg(CpuRegister::Rdx) == 0,
                "XGETBV did not return the guest XCR0 subset");
    }
    {
        Fixture f;
        f.WriteCode({0x0F,0x01,0xD1,0xC3}); // xsetbv
        f.context.SetReg(CpuRegister::Rcx, 0);
        f.context.SetReg(CpuRegister::Rax, 0x7);
        f.context.SetReg(CpuRegister::Rdx, 0);
        f.Run();
        Require(f.context.xcr0 == 0x7, "XSETBV did not commit a supported XCR0 value");
    }
    {
        Fixture f;
        f.WriteCode({0x0F,0x01,0xD1,0xC3});
        f.context.SetReg(CpuRegister::Rcx, 0);
        f.context.SetReg(CpuRegister::Rax, 0x8);
        HLE::OrbisGen2Result result{};
        Require(f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result) &&
                result == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP,
                "XSETBV accepted an unsupported XCR0 component");
    }
    {
        Fixture f;
        const uint64_t area = kData + 0x800;
        f.context.xcr0 = 0x7;
        f.context.SetXmmRegister(3, 0x1122334455667788ULL, 0x99AABBCCDDEEFF00ULL);
        f.context.SetYmmUpper(3, 0x0123456789ABCDEFULL, 0xFEDCBA9876543210ULL);
        std::vector<uint8_t> code = {0x48,0xBB};
        for (int i = 0; i < 8; ++i) code.push_back(static_cast<uint8_t>(area >> (i * 8)));
        code.insert(code.end(), {0x0F,0xAE,0x23});      // xsave [rbx]
        code.insert(code.end(), {0x66,0x0F,0xEF,0xDB}); // pxor xmm3,xmm3
        code.insert(code.end(), {0xC5,0xF8,0x77});      // vzeroupper
        code.insert(code.end(), {0x0F,0xAE,0x2B,0xC3}); // xrstor [rbx]; ret
        f.WriteCode(code);
        f.Run();
        uint64_t savedLow = 0, savedHigh = 0, savedMxcsr = 0, xstateBv = 0;
        Require(f.memory->TryRead(area + 24, reinterpret_cast<uint8_t*>(&savedMxcsr), 4) &&
                savedMxcsr == 0x1F80, "XSAVE did not write MXCSR into the legacy area");
        Require(f.memory->TryRead(area + 512, reinterpret_cast<uint8_t*>(&xstateBv), 8) &&
                xstateBv == 0x7, "XSAVE did not mark the enabled XCR0 components");
        Require(f.memory->TryRead(area + 160 + 48, reinterpret_cast<uint8_t*>(&savedLow), 8) &&
                f.memory->TryRead(area + 160 + 56, reinterpret_cast<uint8_t*>(&savedHigh), 8) &&
                savedLow == 0x1122334455667788ULL && savedHigh == 0x99AABBCCDDEEFF00ULL,
                "XSAVE did not preserve XMM3");
        uint64_t restoredLow = 0, restoredHigh = 0, restoredUpperLow = 0, restoredUpperHigh = 0;
        f.context.GetXmmRegister(3, restoredLow, restoredHigh);
        f.context.GetYmmUpper(3, restoredUpperLow, restoredUpperHigh);
        Require(restoredLow == 0x1122334455667788ULL &&
                restoredHigh == 0x99AABBCCDDEEFF00ULL &&
                restoredUpperLow == 0x0123456789ABCDEFULL &&
                restoredUpperHigh == 0xFEDCBA9876543210ULL,
                "XRSTOR did not restore the saved XMM/YMM state");
    }
    {
        // XCR0=1 (x87 only): the architectural area is 576 bytes, and the
        // disabled AVX extension must not be written.
        Fixture f;
        const uint64_t area = kData + 0x900;
        f.context.xcr0 = 0x1;
        f.context.SetXmmRegister(3, 0x1122334455667788ULL, 0x99AABBCCDDEEFF00ULL);
        const auto fill = [&](uint64_t address, uint8_t value, size_t count) {
            for (size_t i = 0; i < count; ++i)
                Require(f.memory->TryWrite(address + i, &value, 1),
                        "could not prefill XSAVE guard bytes");
        };
        const auto matches = [&](uint64_t address, uint8_t value, size_t count) {
            for (size_t i = 0; i < count; ++i) {
                uint8_t observed = 0;
                if (!f.memory->TryRead(address + i, &observed, 1) || observed != value) return false;
            }
            return true;
        };
        fill(area + 576, 0xAA, 16);
        std::vector<uint8_t> code = {0x48,0xBB};
        for (int i = 0; i < 8; ++i) code.push_back(static_cast<uint8_t>(area >> (i * 8)));
        code.insert(code.end(), {0x0F,0xAE,0x23,0xC3});
        f.WriteCode(code);
        f.Run();
        uint64_t xstateBv = 0, leakedXmm = 0;
        Require(f.memory->TryRead(area + 512, reinterpret_cast<uint8_t*>(&xstateBv), 8) &&
                xstateBv == 0x1, "XCR0=1 XSAVE did not mark only the x87 component");
        Require(matches(area + 576, 0xAA, 16),
                "XCR0=1 XSAVE wrote beyond the 576-byte architectural area");
        Require(f.memory->TryRead(area + 160 + 48, reinterpret_cast<uint8_t*>(&leakedXmm), 8) &&
                leakedXmm != 0x1122334455667788ULL,
                "XCR0=1 XSAVE saved disabled XMM state");
    }
    {
        Fixture f;
        f.context.xcr0 = 0x7;
        const uint64_t area = kData + 0x801; // deliberately misaligned
        std::vector<uint8_t> code = {0x48,0xBB};
        for (int i = 0; i < 8; ++i) code.push_back(static_cast<uint8_t>(area >> (i * 8)));
        code.insert(code.end(), {0x0F,0xAE,0x23,0xC3});
        f.WriteCode(code);
        HLE::OrbisGen2Result result{};
        Require(f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result) &&
                result == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP,
                "XSAVE accepted a misaligned state area");
    }
    {
        Fixture f;
        const uint64_t area = kData + 0xA00;
        const uint64_t invalidState = 0x8;
        Require(f.memory->TryWrite(area + 512, reinterpret_cast<const uint8_t*>(&invalidState), 8),
                "could not write the invalid XRSTOR state mask");
        f.context.xcr0 = 0x7;
        std::vector<uint8_t> code = {0x48,0xBB};
        for (int i = 0; i < 8; ++i) code.push_back(static_cast<uint8_t>(area >> (i * 8)));
        code.insert(code.end(), {0x0F,0xAE,0x2B,0xC3});
        f.WriteCode(code);
        HLE::OrbisGen2Result result{};
        Require(f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result) &&
                result == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP,
                "XRSTOR accepted a state component outside XCR0");
    }
    {
        // Selective restore: a clear XSTATE_BV component returns to its
        // architectural initial state instead of retaining the old value.
        Fixture f;
        const uint64_t area = kData + 0xB00;
        const uint64_t xstateBv = 0;
        f.context.xcr0 = 0x7;
        f.context.mxcsr = 0x1F80;
        f.context.SetXmmRegister(3, 0x1122334455667788ULL, 0x99AABBCCDDEEFF00ULL);
        f.context.SetYmmUpper(3, 0x0123456789ABCDEFULL, 0xFEDCBA9876543210ULL);
        std::vector<uint8_t> areaBytes(832, 0xAA);
        std::memcpy(areaBytes.data() + 512, &xstateBv, sizeof(xstateBv));
        const uint64_t xcompBv = 0;
        std::memcpy(areaBytes.data() + 520, &xcompBv, sizeof(xcompBv));
        Require(f.memory->TryWrite(area, areaBytes.data(), areaBytes.size()),
                "could not prefill selective XRSTOR fixture");
        std::vector<uint8_t> code = {0x48,0xBB};
        for (int i = 0; i < 8; ++i) code.push_back(static_cast<uint8_t>(area >> (i * 8)));
        code.insert(code.end(), {0x0F,0xAE,0x2B,0xC3});
        f.WriteCode(code);
        f.Run();
        uint64_t low = 0, high = 0, upperLow = 0, upperHigh = 0;
        f.context.GetXmmRegister(3, low, high);
        f.context.GetYmmUpper(3, upperLow, upperHigh);
        Require(f.context.mxcsr == 0x1F80 && low == 0 && high == 0 &&
                    upperLow == 0 && upperHigh == 0,
                "XRSTOR did not restore clear components to initial state");
    }
    {
        Fixture f;
        const uint64_t area = kData + 0xB80;
        const uint64_t xstateBv = 0x2;
        const uint32_t invalidMxcsr = 0x10000;
        Require(f.memory->TryWrite(area + 512, reinterpret_cast<const uint8_t*>(&xstateBv), 8) &&
                    f.memory->TryWrite(area + 24, reinterpret_cast<const uint8_t*>(&invalidMxcsr), 4),
                "could not write the invalid MXCSR fixture");
        f.context.xcr0 = 0x7;
        std::vector<uint8_t> code = {0x48,0xBB};
        for (int i = 0; i < 8; ++i) code.push_back(static_cast<uint8_t>(area >> (i * 8)));
        code.insert(code.end(), {0x0F,0xAE,0x2B,0xC3});
        f.WriteCode(code);
        HLE::OrbisGen2Result result{};
        Require(f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result) &&
                result == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP,
                "XRSTOR accepted reserved MXCSR bits");
    }
    {
        Fixture f;
        const uint64_t area = kData + 0x700;
        f.context.SetXmmRegister(3, 0x1122334455667788ULL, 0x99AABBCCDDEEFF00ULL);
        std::vector<uint8_t> code = {0x48,0xBB};
        for (int i = 0; i < 8; ++i) code.push_back(static_cast<uint8_t>(area >> (i * 8)));
        code.insert(code.end(), {0x0F,0xAE,0x03});      // fxsave [rbx]
        code.insert(code.end(), {0x66,0x0F,0xEF,0xDB}); // pxor xmm3,xmm3
        code.insert(code.end(), {0x0F,0xAE,0x0B,0xC3}); // fxrstor [rbx]; ret
        f.WriteCode(code);
        f.Run();
        uint64_t savedMxcsr = 0, restoredLow = 0, restoredHigh = 0;
        uint8_t abridgedTag = 0;
        Require(f.memory->TryRead(area + 24, reinterpret_cast<uint8_t*>(&savedMxcsr), 4) &&
                savedMxcsr == 0x1F80, "FXSAVE did not write MXCSR");
        Require(f.memory->TryRead(area + 4, &abridgedTag, 1) && abridgedTag == 0xFF,
                "FXSAVE did not mark unmodeled x87 registers empty");
        f.context.GetXmmRegister(3, restoredLow, restoredHigh);
        Require(restoredLow == 0x1122334455667788ULL &&
                restoredHigh == 0x99AABBCCDDEEFF00ULL,
                "FXRSTOR did not restore XMM3");
    }
}

void TestAtomics() {
    {
        Fixture f;
        const uint64_t location = kData + 0x300;
        f.context.TryWriteUInt64(location, 10);
        f.context.SetReg(CpuRegister::Rbx, location);
        f.context.SetReg(CpuRegister::Rax, 5);
        f.WriteCode({0xF0,0x48,0x83,0x03,0x05, 0xF0,0x48,0xFF,0x03,
                     0xF0,0x48,0xF7,0x1B, 0xF0,0x48,0xF7,0x13, 0xC3});
        f.Run();
        uint64_t value = 0;
        Require(f.context.TryReadUInt64(location, value) && value == 15,
                "LOCK ADD/INC/NEG/NOT arithmetic was incorrect");
        Require((f.context.rflags & (kFlagZF | kFlagSF)) == kFlagSF,
                "LOCK NOT did not preserve flags or LOCK NEG set the wrong sign flag");
    }
    {
        Fixture f;
        const uint64_t location = kData + 0x310;
        f.context.TryWriteUInt64(location, 4);
        f.context.SetReg(CpuRegister::Rbx, location);
        f.context.SetReg(CpuRegister::Rax, 3);
        f.WriteCode({0xF0,0x48,0x0F,0xC1,0x03,0xC3}); // lock xadd [rbx],rax
        f.Run();
        uint64_t value = 0;
        Require(f.context.TryReadUInt64(location, value) && value == 7 &&
                f.context.GetReg(CpuRegister::Rax) == 4,
                "LOCK XADD did not return the old value or commit the sum");
    }
    {
        Fixture f;
        const uint64_t location = kData + 0x320;
        f.context.TryWriteUInt64(location, 7);
        f.context.SetReg(CpuRegister::Rbx, location);
        f.context.SetReg(CpuRegister::Rax, 7);
        f.context.SetReg(CpuRegister::Rcx, 9);
        f.WriteCode({0xF0,0x48,0x0F,0xB1,0x0B,0xC3}); // lock cmpxchg [rbx],rcx
        f.Run();
        uint64_t value = 0;
        Require(f.context.TryReadUInt64(location, value) && value == 9 &&
                (f.context.rflags & kFlagZF) != 0,
                "CMPXCHG success did not store the source or set ZF");
    }
    {
        Fixture f;
        const uint64_t location = kData + 0x330;
        f.context.TryWriteUInt64(location, 7);
        f.context.SetReg(CpuRegister::Rbx, location);
        f.context.SetReg(CpuRegister::Rax, 8);
        f.context.SetReg(CpuRegister::Rcx, 9);
        f.WriteCode({0xF0,0x48,0x0F,0xB1,0x0B,0xC3});
        f.Run();
        uint64_t value = 0;
        Require(f.context.TryReadUInt64(location, value) && value == 7 &&
                f.context.GetReg(CpuRegister::Rax) == 7 && (f.context.rflags & kFlagZF) == 0,
                "CMPXCHG failure did not load the accumulator or preserve memory");
    }
    {
        Fixture f;
        const uint64_t location = kData + 0x340;
        f.context.TryWriteUInt64(location, 0x1111222233334444ULL);
        f.context.SetReg(CpuRegister::Rbx, location);
        f.context.SetReg(CpuRegister::Rax, 0xAAAABBBBCCCCDDDDULL);
        f.WriteCode({0x48,0x87,0x03,0xC3}); // xchg [rbx],rax
        f.Run();
        uint64_t value = 0;
        Require(f.context.TryReadUInt64(location, value) && value == 0xAAAABBBBCCCCDDDDULL &&
                f.context.GetReg(CpuRegister::Rax) == 0x1111222233334444ULL,
                "XCHG did not exchange the memory and register operands");
    }
    {
        Fixture f;
        const uint64_t location = kData + 0x351; // deliberately unaligned
        f.context.TryWriteUInt64(location, 41);
        f.context.SetReg(CpuRegister::Rbx, location);
        f.WriteCode({0xF0,0x48,0x83,0x03,0x01,0xC3});
        f.Run();
        uint64_t value = 0;
        Require(f.context.TryReadUInt64(location, value) && value == 42,
                "unaligned LOCK operation did not use the checked fallback");
    }
    {
        Fixture f;
        const uint64_t location = kData + 0x370;
        f.context.TryWriteUInt64(location, 0x0000000200000001ULL);
        f.context.SetReg(CpuRegister::Rdi, location);
        f.context.SetReg(CpuRegister::Rbx, 3);
        f.context.SetReg(CpuRegister::Rax, 1);
        f.context.SetReg(CpuRegister::Rdx, 2);
        f.context.SetReg(CpuRegister::Rcx, 4);
        f.WriteCode({0x0F,0xC7,0x0F,0xC3}); // cmpxchg8b [rdi]
        f.Run();
        uint64_t value = 0;
        Require(f.context.TryReadUInt64(location, value) && value == 0x0000000400000003ULL &&
                (f.context.rflags & kFlagZF) != 0,
                "CMPXCHG8B success did not write ECX:EBX or set ZF");
    }
    {
        Fixture f;
        const uint64_t location = kData + 0x380;
        f.context.TryWriteUInt64(location, 0x0000000800000007ULL);
        f.context.SetReg(CpuRegister::Rdi, location);
        f.context.SetReg(CpuRegister::Rbx, 3);
        f.context.SetReg(CpuRegister::Rax, 7);
        f.context.SetReg(CpuRegister::Rdx, 9);
        f.context.SetReg(CpuRegister::Rcx, 4);
        f.WriteCode({0x0F,0xC7,0x0F,0xC3});
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 7 &&
                f.context.GetReg(CpuRegister::Rdx) == 8 &&
                (f.context.rflags & kFlagZF) == 0,
                "CMPXCHG8B failure did not load EDX:EAX or clear ZF");
    }
    {
        Fixture f;
        const uint64_t location = kData + 0x390;
        f.context.TryWriteUInt64(location, 0x1111222233334444ULL);
        f.context.TryWriteUInt64(location + 8, 0x5555666677778888ULL);
        f.context.SetReg(CpuRegister::Rdi, location);
        f.context.SetReg(CpuRegister::Rax, 0x1111222233334444ULL);
        f.context.SetReg(CpuRegister::Rdx, 0x5555666677778888ULL);
        f.context.SetReg(CpuRegister::Rbx, 0xAAAABBBBCCCCDDDDULL);
        f.context.SetReg(CpuRegister::Rcx, 0xEEEEFFFF00001111ULL);
        f.WriteCode({0x48,0x0F,0xC7,0x0F,0xC3}); // cmpxchg16b [rdi]
        f.Run();
        uint64_t low = 0, high = 0;
        Require(f.context.TryReadUInt64(location, low) &&
                f.context.TryReadUInt64(location + 8, high) &&
                low == 0xAAAABBBBCCCCDDDDULL && high == 0xEEEEFFFF00001111ULL &&
                (f.context.rflags & kFlagZF) != 0,
                "CMPXCHG16B success did not write RCX:RBX or set ZF");
    }
    {
        Fixture f;
        const uint64_t location = kData + 0x3A0;
        f.context.TryWriteUInt64(location, 1);
        f.context.TryWriteUInt64(location + 8, 2);
        f.context.SetReg(CpuRegister::Rdi, location);
        f.context.SetReg(CpuRegister::Rax, 3);
        f.context.SetReg(CpuRegister::Rdx, 4);
        f.context.SetReg(CpuRegister::Rbx, 5);
        f.context.SetReg(CpuRegister::Rcx, 6);
        f.WriteCode({0x48,0x0F,0xC7,0x0F,0xC3});
        f.Run();
        uint64_t low = 0, high = 0;
        Require(f.context.TryReadUInt64(location, low) &&
                f.context.TryReadUInt64(location + 8, high) &&
                low == 1 && high == 2 &&
                f.context.GetReg(CpuRegister::Rax) == 1 &&
                f.context.GetReg(CpuRegister::Rdx) == 2 &&
                (f.context.rflags & kFlagZF) == 0,
                "CMPXCHG16B failure did not load RDX:RAX or preserve memory");
    }
    {
        Fixture f;
        const uint64_t location = kData + 0x3B1; // deliberately unaligned
        f.context.SetReg(CpuRegister::Rdi, location);
        f.WriteCode({0x48,0x0F,0xC7,0x0F,0xC3});
        HLE::OrbisGen2Result result{};
        Require(f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result) &&
                result == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP,
                "unaligned CMPXCHG16B did not fault with a guest trap");
    }
    {
        Fixture f;
        f.WriteCode({0xF0,0x48,0x01,0xD8}); // lock add rax,rbx (invalid)
        HLE::OrbisGen2Result result{};
        Require(!f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result) &&
                f.backend.LastError().find("LOCK") != std::string::npos,
                "invalid register LOCK form was not rejected by name");
    }
    {
        Fixture f;
        const uint64_t location = kData + 0x360;
        f.context.TryWriteUInt64(location, 0);
        std::vector<uint8_t> code = {0x48,0xBB};
        for (int i = 0; i < 8; ++i) code.push_back(static_cast<uint8_t>(location >> (i * 8)));
        const std::vector<uint8_t> loop = {
            0x49,0xC7,0xC0,0x01,0x00,0x00,0x00, // mov r8,1
            0xF0,0x4C,0x0F,0xC1,0x03,             // lock xadd [rbx],r8
            0x48,0xFF,0xC9,                       // dec rcx
            0x75,0xEF,                            // jnz loop
            0xC3
        };
        code.insert(code.end(), loop.begin(), loop.end());
        f.WriteCode(code);
        std::atomic<bool> failed{false};
        std::array<std::thread, 4> threads;
        for (unsigned i = 0; i < threads.size(); ++i) {
            threads[i] = std::thread([&, i]() {
                CpuContext context(*f.memory, Generation::Gen5);
                RecompilerBackend backend;
                context.rip = kCode;
                context.rflags = 0x202;
                context.SetReg(CpuRegister::Rsp, kStack + 0x1000 + i * 0x1000);
                context.TryWriteUInt64(kStack + 0x1000 + i * 0x1000, kReturnToHost);
                context.SetReg(CpuRegister::Rbx, location);
                context.SetReg(CpuRegister::Rcx, 100000);
                HLE::OrbisGen2Result result{};
                if (!backend.TryExecute(context, kCode, Generation::Gen5, {}, {}, {}, result) ||
                    result != HLE::OrbisGen2Result::ORBIS_GEN2_OK) failed.store(true);
            });
        }
        for (auto& thread : threads) thread.join();
        uint64_t value = 0;
        Require(!failed.load(), "a concurrent LOCK XADD guest thread failed");
        Require(f.context.TryReadUInt64(location, value) && value == 400000,
                "concurrent LOCK XADD lost updates");
    }
}

void TestSystemOps() {
    {
        Fixture f;
        f.context.SetReg(CpuRegister::Rax, 5);
        f.context.SetReg(CpuRegister::Rbx, 5);
        f.WriteCode({0x48,0x39,0xD8, 0x0F,0x94,0xC3, 0x0F,0x95,0xC1, 0xC3});
        f.Run();
        Require((f.context.GetReg(CpuRegister::Rbx) & 0xFF) == 1 &&
                (f.context.GetReg(CpuRegister::Rcx) & 0xFF) == 0,
                "SETcc did not materialize the tested condition flags");
    }
    {
        Fixture f;
        const uint64_t location = kData + 0x3C0;
        f.context.TryWriteUInt64(location, 0xAA);
        std::vector<uint8_t> code = {0x48,0xBB};
        for (int i = 0; i < 8; ++i) code.push_back(static_cast<uint8_t>(location >> (i * 8)));
        code.insert(code.end(), {0x48,0x39,0xC0, 0x0F,0x94,0x03, 0xC3});
        f.WriteCode(code);
        f.Run();
        uint8_t observed[2] = {0, 0};
        Require(f.memory->TryRead(location, observed, 2) &&
                observed[0] == 1 && observed[1] == 0,
                "SETcc memory destination wrote the wrong byte width or value");
    }
    {
        Fixture f;
        const uint64_t location = kData + 0x3C8;
        std::vector<uint8_t> code = {0x48,0xBB};
        for (int i = 0; i < 8; ++i) code.push_back(static_cast<uint8_t>(location >> (i * 8)));
        code.insert(code.end(), {0x0F,0xAE,0xF0, 0x0F,0xAE,0xE8, 0x0F,0xAE,0xF8,
                                 0xF3,0x90, 0x48,0xC7,0x03,0x2A,0x00,0x00,0x00, 0xC3});
        f.WriteCode(code);
        f.Run();
        uint64_t value = 0;
        Require(f.context.TryReadUInt64(location, value) && value == 42,
                "MFENCE/LFENCE/SFENCE/PAUSE did not execute in sequence");
    }
}

void TestRdtscp() {
    {
        Fixture f;
        f.WriteCode({0x0F,0x01,0xF9,0xC3}); // rdtscp; ret
        f.context.SetReg(CpuRegister::Rax, 0xFFFFFFFFFFFFFFFFULL);
        f.context.SetReg(CpuRegister::Rcx, 0xFFFFFFFFFFFFFFFFULL);
        f.context.SetReg(CpuRegister::Rdx, 0xFFFFFFFFFFFFFFFFULL);
        f.Run();
        const uint64_t rax = f.context.GetReg(CpuRegister::Rax);
        const uint64_t rcx = f.context.GetReg(CpuRegister::Rcx);
        const uint64_t rdx = f.context.GetReg(CpuRegister::Rdx);
        Require((rax != 0 || rdx != 0),
                "RDTSCP did not return a timestamp in EDX:EAX");
        Require(rax <= 0xFFFFFFFFULL && rdx <= 0xFFFFFFFFULL && rcx <= 0xFFFFFFFFULL,
                "RDTSCP did not zero-extend EAX, EDX and ECX writes");
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error) &&
                ins.opcode == GuestOpcode::Rdtscp && ins.operandCount == 0 &&
                ins.length == 3,
            "RDTSCP did not decode as a three-byte operand-less operation: " + error);
    }
    {
        Fixture f;
        f.WriteCode({0x0F,0x01,0xF9,0xC3});
        f.context.SetReg(CpuRegister::Rcx, 0x1234567800000000ULL);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) <= 0xFFFFFFFFULL,
                "RDTSCP kept the upper RCX bits instead of writing ECX");
    }
}

void TestAddress32() {
    // Exact reached encoding: 67 8d 81 ff fe fe fe = lea eax, [ecx-0x1010101].
    {
        Fixture f;
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        f.WriteCode({0x67,0x8D,0x81,0xFF,0xFE,0xFE,0xFE, 0xC3});
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                "32-bit address-size LEA decode failed: " + error);
        Require(ins.opcode == GuestOpcode::Lea && ins.operandCount == 2 &&
                ins.operands[0].kind == OperandKind::Register &&
                ins.operands[0].width == 32 &&
                ins.operands[1].kind == OperandKind::Memory &&
                ins.operands[1].address32 && ins.operands[1].hasBase &&
                ins.operands[1].reg == 1 && !ins.operands[1].hasIndex,
                "32-bit address-size LEA decoded wrong metadata");
        f.context.SetReg(CpuRegister::Rcx, 0x1122334455667788ULL);
        f.context.SetReg(CpuRegister::Rax, 0xFFFFFFFFFFFFFFFFULL);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0x0000000054657687ULL,
                "32-bit address-size LEA did not wrap and zero-extend the result");
    }
    {
        Fixture f;
        f.WriteCode({0x67,0x8D,0x81,0xFF,0xFE,0xFE,0xFE, 0xC3});
        f.context.SetReg(CpuRegister::Rcx, 1);
        f.context.SetReg(CpuRegister::Rax, 0);
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 0x00000000FEFEFF00ULL,
                "32-bit address-size LEA did not wrap a negative displacement");
    }
    // Emitted fast path: the fault address proves the 32-bit truncation.
    {
        Fixture f;
        f.WriteCode({0x67,0x8B,0x01,0xC3}); // mov eax, dword ptr [ecx]; ret
        f.context.SetReg(CpuRegister::Rcx, 0x11111111DEADBE00ULL);
        HLE::OrbisGen2Result result{};
        Require(f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result),
                "32-bit address-size load did not complete as a guest fault");
        Require(result == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT &&
                f.backend.LastFaultAddress() == 0xDEADBE00ULL,
                "32-bit address-size load did not truncate the effective address to 32 bits");
    }
    {
        Fixture f;
        f.WriteCode({0x67,0x8B,0x44,0x8B,0x08,0xC3}); // mov eax,[ebx+ecx*4+8]; ret
        f.context.SetReg(CpuRegister::Rbx, 0x11111111FFFFFFF8ULL);
        f.context.SetReg(CpuRegister::Rcx, 0x2222222200000004ULL);
        HLE::OrbisGen2Result result{};
        Require(f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result),
                "32-bit address-size scaled load did not complete as a guest fault");
        Require(result == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT &&
                f.backend.LastFaultAddress() == 0x00000010ULL,
                "32-bit address-size scaled load did not wrap modulo 2^32");
    }
    {
        Fixture f;
        f.WriteCode({0x67,0x89,0x01,0xC3}); // mov dword ptr [ecx], eax; ret
        f.context.SetReg(CpuRegister::Rcx, 0x3333333377770000ULL);
        HLE::OrbisGen2Result result{};
        Require(f.backend.TryExecute(f.context, kCode, Generation::Gen5, {}, {}, {}, result),
                "32-bit address-size store did not complete as a guest fault");
        Require(result == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT &&
                f.backend.LastFaultAddress() == 0x77770000ULL,
                "32-bit address-size store did not truncate the effective address to 32 bits");
    }
}

void TestPrefetchNoOps() {
    struct Form {
        const char* name;
        std::vector<uint8_t> bytes;
        bool memoryAddress;
    };
    const std::vector<Form> forms = {
        {"prefetchnta", {0x0F,0x18,0x00}, true},
        {"prefetcht0", {0x0F,0x18,0x08}, true},
        {"prefetcht1", {0x0F,0x18,0x10}, true},
        {"prefetcht2", {0x0F,0x18,0x18}, true},
        {"prefetch", {0x0F,0x0D,0x00}, true},
        {"prefetchw", {0x0F,0x0D,0x08}, true},
        {"clflush", {0x0F,0xAE,0x38}, true},
        {"clflushopt", {0x66,0x0F,0xAE,0x38}, true},
        {"clwb", {0x66,0x0F,0xAE,0x30}, true},
        {"lfence", {0x0F,0xAE,0xE8}, false},
        {"mfence", {0x0F,0xAE,0xF0}, false},
        {"sfence", {0x0F,0xAE,0xF8}, false},
        {"pause", {0xF3,0x90}, false},
    };
    InstructionDecoder decoder;
    for (const auto& form : forms) {
        {
            Fixture f;
            f.WriteCode(form.bytes);
            DecodedInstruction ins;
            std::string error;
            Require(decoder.DecodeOne(*f.memory, kCode, ins, error),
                    std::string("decode failed for ") + form.name + ": " + error);
            Require(ins.length == form.bytes.size(),
                    std::string("wrong length decoding ") + form.name);
            if (form.memoryAddress) {
                Require(ins.opcode == GuestOpcode::Nop && ins.operandCount == 1,
                        std::string("cache-hint instruction did not decode as a one-operand no-op: ") + form.name);
            } else {
                Require(ins.opcode == GuestOpcode::Fence && ins.operandCount == 0,
                        std::string("fence/PAUSE did not decode as a zero-operand fence: ") + form.name);
            }
            Require(ins.text.find(form.name) != std::string::npos,
                    std::string("decoded text did not name ") + form.name);
        }
        auto execute = [&](uint64_t address) {
            Fixture f;
            const uint64_t location = kData + 0x300;
            std::vector<uint8_t> code = form.bytes;
            // mov qword ptr [rbx], 42; ret
            code.insert(code.end(), {0x48,0xC7,0x03,0x2A,0x00,0x00,0x00,0xC3});
            f.WriteCode(code);
            f.context.SetReg(CpuRegister::Rbx, location);
            f.context.SetReg(CpuRegister::Rax, address);
            f.Run();
            uint64_t marker = 0;
            Require(f.context.TryReadUInt64(location, marker) && marker == 42,
                    std::string(form.name) + " did not execute as a no-op");
            if (form.memoryAddress) {
                Require(f.context.GetReg(CpuRegister::Rax) == address,
                        std::string(form.name) + " changed its address register");
            }
        };
        if (form.memoryAddress) {
            execute(0);
            execute(0x00007A0000000000ULL); // unmapped in this fixture
        } else {
            execute(0);
        }
    }
}

void TestStringCompare() {
    {
        Fixture f;
        f.memory->TryWrite(kData + 0x100, reinterpret_cast<const uint8_t*>("abcX"), 4);
        f.memory->TryWrite(kData + 0x200, reinterpret_cast<const uint8_t*>("abcY"), 4);
        f.context.SetReg(CpuRegister::Rsi, kData + 0x100);
        f.context.SetReg(CpuRegister::Rdi, kData + 0x200);
        f.context.SetReg(CpuRegister::Rcx, 4);
        f.WriteCode({0xF3,0xA6,0xC3}); // repe cmpsb
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 0 &&
                f.context.GetReg(CpuRegister::Rsi) == kData + 0x104 &&
                f.context.GetReg(CpuRegister::Rdi) == kData + 0x204 &&
                (f.context.rflags & kFlagZF) == 0,
                "REPE CMPSB did not stop on the first mismatch with exact pointer progress");
    }
    {
        Fixture f;
        f.memory->TryWrite(kData + 0x210, reinterpret_cast<const uint8_t*>("bca"), 3);
        f.context.SetReg(CpuRegister::Rax, 'a');
        f.context.SetReg(CpuRegister::Rdi, kData + 0x210);
        f.context.SetReg(CpuRegister::Rcx, 3);
        f.WriteCode({0xF2,0xAE,0xC3}); // repne scasb
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 0 &&
                f.context.GetReg(CpuRegister::Rdi) == kData + 0x213 &&
                (f.context.rflags & kFlagZF) != 0,
                "REPNE SCASB did not stop at the matching accumulator byte");
    }
    {
        Fixture f;
        f.memory->TryWrite(kData + 0x220, reinterpret_cast<const uint8_t*>("aaX"), 3);
        f.context.SetReg(CpuRegister::Rax, 'a');
        f.context.SetReg(CpuRegister::Rdi, kData + 0x220);
        f.context.SetReg(CpuRegister::Rcx, 3);
        f.WriteCode({0xF3,0xAE,0xC3}); // repe scasb
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 0 &&
                (f.context.rflags & kFlagZF) == 0,
                "REPE SCASB did not stop at the first non-matching byte");
    }
    {
        Fixture f;
        f.memory->TryWrite(kData + 0x230, reinterpret_cast<const uint8_t*>("xyz"), 3);
        f.context.SetReg(CpuRegister::Rsi, kData + 0x232);
        f.context.SetReg(CpuRegister::Rcx, 3);
        f.WriteCode({0xFD, 0xF3,0xAC,0xC3}); // std; repe lodsb
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rax) == 'x' &&
                f.context.GetReg(CpuRegister::Rsi) == kData + 0x22F &&
                f.context.GetReg(CpuRegister::Rcx) == 0,
                "REP LODSB with DF=1 did not load and decrement exactly");
    }
    {
        Fixture f;
        f.memory->TryWrite(kData + 0x240, reinterpret_cast<const uint8_t*>("same"), 4);
        f.memory->TryWrite(kData + 0x250, reinterpret_cast<const uint8_t*>("same"), 4);
        f.context.SetReg(CpuRegister::Rsi, kData + 0x240);
        f.context.SetReg(CpuRegister::Rdi, kData + 0x250);
        f.context.SetReg(CpuRegister::Rcx, 4);
        f.WriteCode({0xF3,0xA6,0xC3});
        f.Run();
        Require(f.context.GetReg(CpuRegister::Rcx) == 0 &&
                (f.context.rflags & kFlagZF) != 0,
                "REPE CMPSB changed flags after an equal run");
    }
}

void TestX87() {
    {
        // FLD/FSTP m64 and m80 round-trip through the extended format.
        Fixture f;
        const double value = 12.5;
        const uint64_t src64 = kData + 0x100;
        const uint64_t dst80 = kData + 0x120;
        const uint64_t src80 = kData + 0x140;
        const uint64_t dst64 = kData + 0x160;
        const uint8_t extended[10] = {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xC8,0x02,0x40};
        Require(f.memory->TryWrite(src64, reinterpret_cast<const uint8_t*>(&value), 8) &&
                f.memory->TryWrite(src80, extended, 10),
                "could not write x87 memory fixture");
        f.context.SetReg(CpuRegister::Rbx, src64);
        f.context.SetReg(CpuRegister::Rcx, dst80);
        f.context.SetReg(CpuRegister::Rdx, src80);
        f.context.SetReg(CpuRegister::Rsi, dst64);
        f.WriteCode({0xDD,0x03, 0xDB,0x39, 0xDB,0x2A, 0xDD,0x1E, 0xC3});
        f.Run();
        uint8_t stored80[10]{};
        Require(f.memory->TryRead(dst80, stored80, 10) &&
                std::memcmp(stored80, extended, 10) == 0,
                "x87 m64 to m80 store did not match the extended format");
        double stored64 = 0;
        Require(f.memory->TryRead(dst64, reinterpret_cast<uint8_t*>(&stored64), 8) &&
                stored64 == 12.5,
                "x87 m80 load to m64 store did not round-trip 12.5");
    }
    {
        // Register arithmetic order for SUBR/DIVR and the popping forms.
        auto runBinary = [](std::vector<uint8_t> operation, double first, double second) {
            Fixture f;
            const uint64_t a = kData + 0x100;
            const uint64_t b = kData + 0x108;
            const uint64_t out = kData + 0x110;
            Require(f.memory->TryWrite(a, reinterpret_cast<const uint8_t*>(&first), 8) &&
                    f.memory->TryWrite(b, reinterpret_cast<const uint8_t*>(&second), 8),
                    "could not write x87 arithmetic fixture");
            f.context.SetReg(CpuRegister::Rbx, a);
            f.context.SetReg(CpuRegister::Rcx, b);
            f.context.SetReg(CpuRegister::Rdx, out);
            std::vector<uint8_t> code = {0xDD,0x03, 0xDD,0x01}; // fld [rbx]; fld [rcx]
            code.insert(code.end(), operation.begin(), operation.end());
            code.insert(code.end(), {0xDD,0x1A, 0xC3}); // fstp qword [rdx]; ret
            f.WriteCode(code);
            f.Run();
            double result = 0;
            Require(f.memory->TryRead(out, reinterpret_cast<uint8_t*>(&result), 8),
                    "could not read x87 arithmetic result");
            return result;
        };
        auto close = [](double a, double b) { return std::fabs(a - b) < 1e-12; };
        Require(close(runBinary({0xD8,0xE1}, 3.0, 10.0), 7.0),
                "FSUB ST0,ST1 result was wrong");
        Require(close(runBinary({0xD8,0xE9}, 3.0, 10.0), -7.0),
                "FSUBR ST0,ST1 did not compute ST1-ST0");
        Require(close(runBinary({0xDE,0xE9}, 3.0, 10.0), -7.0),
                "FSUBP did not compute ST1-ST0 and pop");
        Require(close(runBinary({0xDE,0xE1}, 3.0, 10.0), 7.0),
                "FSUBRP did not compute ST0-ST1 and pop");
        Require(close(runBinary({0xD8,0xF1}, 3.0, 10.0), 10.0 / 3.0),
                "FDIV ST0,ST1 result was wrong");
        Require(close(runBinary({0xD8,0xF9}, 3.0, 10.0), 0.3),
                "FDIVR ST0,ST1 did not compute ST1/ST0");
        Require(close(runBinary({0xDE,0xF9}, 3.0, 10.0), 0.3),
                "FDIVP did not compute ST1/ST0 and pop");
        Require(close(runBinary({0xDE,0xF1}, 3.0, 10.0), 10.0 / 3.0),
                "FDIVRP did not compute ST0/ST1 and pop");
        Require(close(runBinary({0xD8,0xC1}, 3.0, 10.0), 13.0) &&
                close(runBinary({0xDE,0xC1}, 3.0, 10.0), 13.0) &&
                close(runBinary({0xD8,0xC9}, 3.0, 10.0), 30.0) &&
                close(runBinary({0xDE,0xC9}, 3.0, 10.0), 30.0),
                "FADD/FMUL register or popping forms were wrong");
    }
    {
        // Compare condition codes and FNSTSW AX.
        auto runCompare = [](double a, double b) {
            Fixture f;
            const uint64_t lhs = kData + 0x100;
            const uint64_t rhs = kData + 0x108;
            const uint64_t out = kData + 0x110;
            Require(f.memory->TryWrite(lhs, reinterpret_cast<const uint8_t*>(&a), 8) &&
                    f.memory->TryWrite(rhs, reinterpret_cast<const uint8_t*>(&b), 8),
                    "could not write x87 compare fixture");
            f.context.SetReg(CpuRegister::Rbx, lhs);
            f.context.SetReg(CpuRegister::Rcx, rhs);
            f.context.SetReg(CpuRegister::Rdx, out);
            f.context.SetReg(CpuRegister::Rax, 0x123456789ABCDEF0ULL);
            // fld [rbx]; fld [rcx]; fcom st(1); fnstsw ax; mov [rdx],ax; ret
            f.WriteCode({0xDD,0x03, 0xDD,0x01, 0xD8,0xD1, 0xDF,0xE0, 0x66,0x89,0x02, 0xC3});
            f.Run();
            uint16_t status = 0;
            Require(f.memory->TryRead(out, reinterpret_cast<uint8_t*>(&status), 2),
                    "could not read x87 status word");
            Require((f.context.GetReg(CpuRegister::Rax) & 0xFFFFFFFFFFFF0000ULL) ==
                    0x123456789ABC0000ULL,
                    "FNSTSW AX changed bits above AX");
            Require((status & 0xFFFF) ==
                    static_cast<uint16_t>(f.context.GetReg(CpuRegister::Rax) & 0xFFFF),
                    "FNSTSW AX did not match the stored status word");
            return status;
        };
        const double qnan = std::numeric_limits<double>::quiet_NaN();
        uint16_t status = runCompare(3.0, 5.0);
        Require((status & 0x4500) == 0 && (status & 0x3800) == 0x3000,
                "FCOM greater-than condition codes or TOP were wrong");
        status = runCompare(5.0, 3.0);
        Require((status & 0x4500) == 0x0100, "FCOM less-than C0 was wrong");
        status = runCompare(4.0, 4.0);
        Require((status & 0x4500) == 0x4000, "FCOM equal C3 was wrong");
        status = runCompare(4.0, qnan);
        Require((status & 0x4500) == 0x4500 && (status & 1) != 0,
                "FCOM unordered codes or invalid flag were wrong: status=" +
                std::to_string(status));
    }
    {
        // FCOMI maps the comparison to EFLAGS.
        auto runComI = [](double a, double b) {
            Fixture f;
            const uint64_t lhs = kData + 0x100;
            const uint64_t rhs = kData + 0x108;
            Require(f.memory->TryWrite(lhs, reinterpret_cast<const uint8_t*>(&a), 8) &&
                    f.memory->TryWrite(rhs, reinterpret_cast<const uint8_t*>(&b), 8),
                    "could not write FCOMI fixture");
            f.context.SetReg(CpuRegister::Rbx, lhs);
            f.context.SetReg(CpuRegister::Rcx, rhs);
            f.WriteCode({0xDD,0x03, 0xDD,0x01, 0xDB,0xF1, 0xC3}); // fcomi st(0),st(1)
            f.Run();
            return f.context.rflags & (kFlagCF | kFlagPF | kFlagZF | kFlagOF | kFlagSF | kFlagAF);
        };
        Require(runComI(3.0, 5.0) == 0, "FCOMI greater-than flags were wrong");
        Require(runComI(5.0, 3.0) == kFlagCF, "FCOMI less-than CF was wrong");
        Require(runComI(4.0, 4.0) == kFlagZF, "FCOMI equal ZF was wrong");
        Require(runComI(4.0, std::numeric_limits<double>::quiet_NaN()) ==
                (kFlagCF | kFlagPF | kFlagZF), "FCOMI unordered flags were wrong");
    }
    {
        // FISTP honors all four control-word rounding modes.
        const double values[2] = {2.5, -2.5};
        const int32_t expected[2][4] = {{2, 2, 3, 2}, {-2, -3, -2, -2}};
        for (int valueIndex = 0; valueIndex < 2; ++valueIndex) {
            for (unsigned mode = 0; mode < 4; ++mode) {
                Fixture f;
                const uint64_t cwAddress = kData + 0x100;
                const uint64_t valueAddress = kData + 0x108;
                const uint64_t out = kData + 0x110;
                const uint16_t cw = static_cast<uint16_t>(0x037F | (mode << 10));
                const double value = values[valueIndex];
                Require(f.memory->TryWrite(cwAddress, reinterpret_cast<const uint8_t*>(&cw), 2) &&
                        f.memory->TryWrite(valueAddress, reinterpret_cast<const uint8_t*>(&value), 8),
                        "could not write FIST rounding fixture");
                f.context.SetReg(CpuRegister::Rbx, cwAddress);
                f.context.SetReg(CpuRegister::Rcx, valueAddress);
                f.context.SetReg(CpuRegister::Rdx, out);
                // fldcw [rbx]; fld qword [rcx]; fistp dword [rdx]; ret
                f.WriteCode({0xD9,0x2B, 0xDD,0x01, 0xDB,0x1A, 0xC3});
                f.Run();
                int32_t result = 0;
                Require(f.memory->TryRead(out, reinterpret_cast<uint8_t*>(&result), 4) &&
                        result == expected[valueIndex][mode],
                        "FISTP rounding mode result was wrong");
            }
        }
    }
    {
        // FISTTP truncates toward zero and pops regardless of the control-word
        // rounding mode. Exact reached encoding form: dd /1 m64.
        Fixture f;
        const uint64_t cwAddress = kData + 0x100;
        const uint64_t valueAddress = kData + 0x108;
        const uint64_t out = kData + 0x110;
        const uint16_t cw = static_cast<uint16_t>(0x0B7F); // round toward +inf
        const double value = 2.9;
        Require(f.memory->TryWrite(cwAddress, reinterpret_cast<const uint8_t*>(&cw), 2) &&
                f.memory->TryWrite(valueAddress, reinterpret_cast<const uint8_t*>(&value), 8),
                "could not write FISTTP fixture");
        f.context.SetReg(CpuRegister::Rbx, cwAddress);
        f.context.SetReg(CpuRegister::Rcx, valueAddress);
        f.context.SetReg(CpuRegister::Rdx, out);
        // fldcw [rbx]; fld qword [rcx]; fisttp qword [rdx]; ret
        f.WriteCode({0xD9,0x2B, 0xDD,0x01, 0xDD,0x0A, 0xC3});
        f.Run();
        int64_t stored = 0;
        Require(f.memory->TryRead(out, reinterpret_cast<uint8_t*>(&stored), 8) && stored == 2,
                "FISTTP did not truncate toward zero with round-up control word");
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        Require(decoder.DecodeOne(*f.memory, kCode + 4, ins, error) &&
                ins.x87 == X87Op::Fisttp && ins.x87Pop == 1 && ins.operandCount == 1,
                "FISTTP did not decode as a popping x87 integer store: " + error);
    }
    {
        // FXCH swaps ST0/ST1; FFREE leaves TOP unchanged; FINCSTP/FDECSTP move it.
        Fixture f;
        const double a = 3.0, b = 5.0;
        const uint64_t aAddress = kData + 0x100;
        const uint64_t bAddress = kData + 0x108;
        const uint64_t out1 = kData + 0x110;
        const uint64_t out2 = kData + 0x118;
        Require(f.memory->TryWrite(aAddress, reinterpret_cast<const uint8_t*>(&a), 8) &&
                f.memory->TryWrite(bAddress, reinterpret_cast<const uint8_t*>(&b), 8),
                "could not write FXCH fixture");
        f.context.SetReg(CpuRegister::Rbx, aAddress);
        f.context.SetReg(CpuRegister::Rcx, bAddress);
        f.context.SetReg(CpuRegister::Rdx, out1);
        f.context.SetReg(CpuRegister::Rsi, out2);
        // fld [rbx]; fld [rcx]; fxch st(1); fstp [rdx]; fstp [rsi]
        f.WriteCode({0xDD,0x03, 0xDD,0x01, 0xD9,0xC9, 0xDD,0x1A, 0xDD,0x1E, 0xC3});
        f.Run();
        double first = 0, second = 0;
        Require(f.memory->TryRead(out1, reinterpret_cast<uint8_t*>(&first), 8) &&
                f.memory->TryRead(out2, reinterpret_cast<uint8_t*>(&second), 8) &&
                first == 3.0 && second == 5.0,
                "FXCH did not swap ST0 and ST1");
    }
    {
        Fixture f;
        const double a = 3.0, b = 5.0;
        const uint64_t aAddress = kData + 0x100;
        const uint64_t bAddress = kData + 0x108;
        const uint64_t out = kData + 0x110;
        const uint64_t statusAddress = kData + 0x118;
        Require(f.memory->TryWrite(aAddress, reinterpret_cast<const uint8_t*>(&a), 8) &&
                f.memory->TryWrite(bAddress, reinterpret_cast<const uint8_t*>(&b), 8),
                "could not write FFREE fixture");
        f.context.SetReg(CpuRegister::Rbx, aAddress);
        f.context.SetReg(CpuRegister::Rcx, bAddress);
        f.context.SetReg(CpuRegister::Rdx, out);
        f.context.SetReg(CpuRegister::Rsi, statusAddress);
        // fld [rbx]; fld [rcx]; ffree st(0); fnstsw ax; mov [rsi],ax; ret
        f.WriteCode({0xDD,0x03, 0xDD,0x01, 0xDD,0xC0, 0xDF,0xE0, 0x66,0x89,0x06, 0xC3});
        f.Run();
        uint16_t status = 0;
        Require(f.memory->TryRead(statusAddress, reinterpret_cast<uint8_t*>(&status), 2) &&
                (status & 0x3800) == 0x3000 && (status & 1) == 0,
                "FFREE changed TOP or raised an exception");
    }
    {
        Fixture f;
        const double a = 3.0, b = 5.0;
        const uint64_t aAddress = kData + 0x100;
        const uint64_t bAddress = kData + 0x108;
        const uint64_t out = kData + 0x110;
        Require(f.memory->TryWrite(aAddress, reinterpret_cast<const uint8_t*>(&a), 8) &&
                f.memory->TryWrite(bAddress, reinterpret_cast<const uint8_t*>(&b), 8),
                "could not write FINCSTP fixture");
        f.context.SetReg(CpuRegister::Rbx, aAddress);
        f.context.SetReg(CpuRegister::Rcx, bAddress);
        f.context.SetReg(CpuRegister::Rdx, out);
        // fld [rbx]; fld [rcx]; fincstp; fdecstp; fstp [rdx]; ret
        f.WriteCode({0xDD,0x03, 0xDD,0x01, 0xD9,0xF7, 0xD9,0xF6, 0xDD,0x1A, 0xC3});
        f.Run();
        double value = 0;
        Require(f.memory->TryRead(out, reinterpret_cast<uint8_t*>(&value), 8) && value == 5.0,
                "FINCSTP/FDECSTP did not move TOP");
    }
    {
        // Integer load/arithmetic and basic constant/rounding helpers.
        Fixture f;
        const int32_t left = -7, right = 10;
        const uint64_t leftAddress = kData + 0x100;
        const uint64_t rightAddress = kData + 0x104;
        const uint64_t out = kData + 0x108;
        Require(f.memory->TryWrite(leftAddress, reinterpret_cast<const uint8_t*>(&left), 4) &&
                f.memory->TryWrite(rightAddress, reinterpret_cast<const uint8_t*>(&right), 4),
                "could not write FILD fixture");
        f.context.SetReg(CpuRegister::Rbx, leftAddress);
        f.context.SetReg(CpuRegister::Rcx, rightAddress);
        f.context.SetReg(CpuRegister::Rdx, out);
        // fild dword [rbx]; fiadd dword [rcx]; fistp dword [rdx]; ret
        f.WriteCode({0xDB,0x03, 0xDA,0x01, 0xDB,0x1A, 0xC3});
        f.Run();
        int32_t result = 0;
        Require(f.memory->TryRead(out, reinterpret_cast<uint8_t*>(&result), 4) && result == 3,
                "FILD/FIADD/FISTP integer arithmetic was wrong");
    }
    {
        // FNSTENV [rbp-0x28] stores the 28-byte 64-bit-mode environment.
        Fixture f;
        const double value = 12.5;
        const uint16_t cw = 0x0B7F;
        const uint64_t cwAddress = kData + 0x100;
        const uint64_t valueAddress = kData + 0x108;
        const uint64_t frame = kData + 0x300;
        const uint64_t envAddress = frame - 0x28;
        uint8_t guard[32];
        std::memset(guard, 0xCC, sizeof(guard));
        Require(f.memory->TryWrite(cwAddress, reinterpret_cast<const uint8_t*>(&cw), 2) &&
                f.memory->TryWrite(valueAddress, reinterpret_cast<const uint8_t*>(&value), 8) &&
                f.memory->TryWrite(envAddress, guard, sizeof(guard)),
                "could not write FNSTENV fixture");
        f.context.SetReg(CpuRegister::Rbx, cwAddress);
        f.context.SetReg(CpuRegister::Rcx, valueAddress);
        f.context.SetReg(CpuRegister::Rbp, frame);
        // fldcw [rbx]; fld qword [rcx]; fnstenv [rbp-0x28]; ret
        f.WriteCode({0xD9,0x2B, 0xDD,0x01, 0xD9,0x75,0xD8, 0xC3});
        f.Run();
        uint8_t environment[28]{};
        Require(f.memory->TryRead(envAddress, environment, sizeof(environment)),
                "could not read FNSTENV output");
        auto word = [&](size_t offset) {
            return static_cast<uint16_t>(environment[offset] |
                (static_cast<uint16_t>(environment[offset + 1]) << 8));
        };
        Require(word(0) == cw, "FNSTENV control word was wrong");
        Require(word(4) == 0x3800, "FNSTENV status word TOP was wrong");
        Require(word(8) == 0x3FFF, "FNSTENV tag word was wrong");
        Require(word(2) == 0xFFFF && word(6) == 0xFFFF &&
                word(10) == 0xFFFF && word(26) == 0xFFFF,
                "FNSTENV reserved words were not 0xFFFF");
        for (size_t offset = 12; offset < 26; ++offset)
            Require(environment[offset] == 0, "FNSTENV pointer fields were not zero");
        uint8_t tail = 0;
        Require(f.memory->TryRead(envAddress + 28, &tail, 1) && tail == 0xCC,
                "FNSTENV wrote past the 28-byte environment");
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        Require(decoder.DecodeOne(*f.memory, kCode + 4, ins, error) &&
                ins.opcode == GuestOpcode::X87 && ins.x87 == X87Op::Fnstenv &&
                ins.operandCount == 1 && ins.operands[0].kind == OperandKind::Memory &&
                ins.operands[0].width == 224,
                "FNSTENV did not decode as a 28-byte x87 memory store: " + error);
    }
    {
        // FLDENV [rbp-0x28] restores the 28-byte 64-bit-mode environment.
        Fixture f;
        const uint64_t frame = kData + 0x300;
        const uint64_t envAddress = frame - 0x28;
        uint8_t environment[28]{};
        auto put16 = [&](size_t offset, uint16_t value) {
            environment[offset] = static_cast<uint8_t>(value & 0xFF);
            environment[offset + 1] = static_cast<uint8_t>(value >> 8);
        };
        put16(0, 0x0B7F);
        put16(2, 0xFFFF);
        put16(4, 0x6800); // TOP=5, C3=1
        put16(6, 0xFFFF);
        put16(8, 0x3FFF);
        put16(10, 0xFFFF);
        put16(26, 0xFFFF);
        for (size_t offset = 12; offset < 26; ++offset) environment[offset] = 0x5A;
        Require(f.memory->TryWrite(envAddress, environment, sizeof(environment)),
                "could not write FLDENV fixture");
        f.context.SetReg(CpuRegister::Rbp, frame);
        // fldenv [rbp-0x28]; ret
        f.WriteCode({0xD9,0x65,0xD8, 0xC3});
        f.Run();
        Require(f.context.fpuControlWord == 0x0B7F, "FLDENV control word was wrong");
        Require(f.context.fpuStatusWord == 0x6800, "FLDENV status word was wrong");
        Require(f.context.fpuTagWord == 0x3FFF, "FLDENV tag word was wrong");
        Require(f.context.fpuTop == 5, "FLDENV did not restore TOP from the status word");
        InstructionDecoder decoder;
        DecodedInstruction ins;
        std::string error;
        Require(decoder.DecodeOne(*f.memory, kCode, ins, error) &&
                ins.opcode == GuestOpcode::X87 && ins.x87 == X87Op::Fldenv &&
                ins.operandCount == 1 && ins.operands[0].kind == OperandKind::Memory &&
                ins.operands[0].width == 224,
                "FLDENV did not decode as a 28-byte x87 memory load: " + error);
    }
    {
        // FLDENV masks reserved control bits and derives ES/B from exceptions.
        const uint64_t frame = kData + 0x300;
        const uint64_t envAddress = frame - 0x28;
        {
            Fixture f;
            uint8_t environment[28]{};
            auto put16 = [&](size_t offset, uint16_t value) {
                environment[offset] = static_cast<uint8_t>(value & 0xFF);
                environment[offset + 1] = static_cast<uint8_t>(value >> 8);
            };
            put16(0, 0xFFFF);
            put16(4, 0xFFFF);
            put16(8, 0xFFFF);
            Require(f.memory->TryWrite(envAddress, environment, sizeof(environment)),
                    "could not write masked FLDENV fixture");
            f.context.SetReg(CpuRegister::Rbp, frame);
            f.WriteCode({0xD9,0x65,0xD8, 0xC3}); // fldenv [rbp-0x28]; ret
            f.Run();
            Require(f.context.fpuControlWord == 0x1F7F,
                    "FLDENV did not mask reserved control-word bits");
            Require(f.context.fpuStatusWord == 0x7F7F,
                    "FLDENV did not clear ES/B for masked exceptions");
            Require(f.context.fpuTagWord == 0xFFFF && f.context.fpuTop == 7,
                    "FLDENV masked case restored the wrong tag word or TOP");
        }
        {
            Fixture g;
            uint8_t unmasked[28]{};
            auto putUnmasked16 = [&](size_t offset, uint16_t value) {
                unmasked[offset] = static_cast<uint8_t>(value & 0xFF);
                unmasked[offset + 1] = static_cast<uint8_t>(value >> 8);
            };
            putUnmasked16(0, 0x0B7E); // IE unmasked
            putUnmasked16(4, 0x0001); // IE pending
            putUnmasked16(8, 0xFFFF);
            Require(g.memory->TryWrite(envAddress, unmasked, sizeof(unmasked)),
                    "could not write unmasked FLDENV fixture");
            g.context.SetReg(CpuRegister::Rbp, frame);
            g.WriteCode({0xD9,0x65,0xD8, 0xC3});
            g.Run();
            Require(g.context.fpuControlWord == 0x0B7E &&
                    g.context.fpuStatusWord == 0x8081,
                    "FLDENV did not set ES/B for an unmasked exception");
        }
    }
    {
        Fixture f;
        const double pi = 3.14159265358979323846;
        const uint64_t out = kData + 0x110;
        f.context.SetReg(CpuRegister::Rdx, out);
        f.WriteCode({0xD9,0xE8, 0xD9,0xE0, 0xD9,0xE1, 0xD9,0xFA, 0xDD,0x1A, 0xC3});
        f.Run();
        double value = 0;
        Require(f.memory->TryRead(out, reinterpret_cast<uint8_t*>(&value), 8) && value == 1.0,
                "FLD1/FCHS/FABS/FSQRT chain was wrong");
        (void)pi;
    }
}

} // namespace

int main(int argc, char** argv) {
    static_assert(std::is_base_of_v<ICpuBackend, RecompilerBackend>);
    if (argc != 2) return 2;
    const std::string test = argv[1];
    try {
        if (test == "decode") TestDecode();
        else if (test == "decode_vmovss") TestVexShdupDecode();
        else if (test == "guest_memory") TestGuestMemoryModel();
        else if (test == "decode_errors") TestDecodeErrors();
        else if (test == "arithmetic") { TestArithmetic(); TestBitManipulation(); }
        else if (test == "flags") TestFlags();
        else if (test == "logical") TestLogicalAndCompare();
        else if (test == "memory_compare") TestMemoryOperandCompare();
        else if (test == "branches") TestBranches();
        else if (test == "blocks") TestBlocks();
        else if (test == "cache") TestCache();
        else if (test == "unsupported") TestUnsupported();
        else if (test == "budget") TestBudget();
        else if (test == "budget_resume") TestBudgetResume();
        else if (test == "memory") { TestMemory(); TestStringOperations(); }
        else if (test == "tls") TestTls();
        else if (test == "cleanup") TestCleanup();
        else if (test == "calls") TestCalls();
        else if (test == "stack_ops") TestStackOps();
        else if (test == "effective_address") TestEffectiveAddress();
        else if (test == "memory_addressing") TestMemoryAddressing();
        else if (test == "compiler_function") TestCompilerFunction();
        else if (test == "stack_flags") TestStackFlagPreservation();
        else if (test == "indirect") TestIndirectBranches();
        else if (test == "hle") TestHleDispatch();
        else if (test == "debug_raise") TestDebugRaiseException();
        else if (test == "vmovntdq") TestVmovntdq();
        else if (test == "vmovntdqa") TestVmovntdqa();
        else if (test == "cwde") TestCwde();
        else if (test == "movbe") TestMovbe();
        else if (test == "bswap") TestBswap();
        else if (test == "simd") { TestSimd(); TestSimdExtensions(); }
        else if (test == "vptest") TestVptest();
        else if (test == "vpcmpistrm") TestVpcmpistrm();
        else if (test == "vpcmpistri") TestVpcmpistri();
        else if (test == "vpcmpestri") TestVpcmpestri();
        else if (test == "simd_fault") TestVectorFault();
        else if (test == "sse_ext") TestSseExt();
        else if (test == "avx2") TestAvx2();
        else if (test == "avx") TestAvx();
        else if (test == "vcvt") TestVexScalarConvert();
        else if (test == "vsqrtss") TestVexSqrtss();
        else if (test == "vblendvps") TestVexBlendVariable();
        else if (test == "threading") TestGuestThreads();
        else if (test == "mutex") TestPthreadMutexObjectModel();
        else if (test == "cond") TestPthreadCondObjectModel();
        else if (test == "cmov") TestCmov();
        else if (test == "setcc") TestSetcc();
        else if (test == "bls") TestBls();
        else if (test == "bzhi") TestBzhi();
        else if (test == "rorx") TestRorx();
        else if (test == "cvtps2pd") TestCvtps2pd();
        else if (test == "vex_gaps") TestVexGaps();
        else if (test == "high_byte") TestHighByteRegisters();
        else if (test == "muldiv") TestMulDiv();
        else if (test == "cpuid") TestCpuid();
        else if (test == "mxcsr") TestMxcsr();
        else if (test == "atomics") { TestAtomics(); TestSystemOps(); }
        else if (test == "prefetch") TestPrefetchNoOps();
        else if (test == "rdtscp") TestRdtscp();
        else if (test == "addr32") TestAddress32();
        else if (test == "strings_compare") TestStringCompare();
        else if (test == "x87") TestX87();
        else return 2;
        std::cout << "PASS: recompiler " << test << "\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: recompiler " << test << ": " << e.what() << "\n";
        return 1;
    }
}
