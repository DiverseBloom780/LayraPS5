// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/memory/virtual_memory.h"
#include "hle/cpu_context.h"
#include "hle/guest_exception_handlers.h"
#include "hle/guest_thread_execution.h"
#include "hle/hle_dispatch.h"
#include "hle/module_manager.h"
#include "libs/kernel/kernel_exports.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace Layra;
using namespace Layra::Core;
using namespace Layra::Core::Memory;
using namespace Layra::HLE;
using namespace Layra::Libs::Kernel;

namespace {
constexpr uint64_t kCode = 0x00007F0000000000ULL;
constexpr uint64_t kData = 0x0000000130000000ULL;
constexpr uint64_t kDivideEntry = kCode + 0x2000;
constexpr uint64_t kDivideHandler = kCode + 0x2100;
constexpr uint64_t kRaiseEntry = kCode + 0x2200;
constexpr uint64_t kRaiseHandler = kCode + 0x2300;
constexpr uint64_t kNoopHandler = kCode + 0x2400;
constexpr uint64_t kSegvEntry = kCode + 0x2500;
constexpr uint64_t kSegvHandler = kCode + 0x2600;
constexpr uint64_t kIllEntry = kCode + 0x2700;
constexpr uint64_t kIllHandler = kCode + 0x2800;
constexpr const char* kInstallNid = "WkwEd3N7w0Y";
constexpr const char* kRemoveNid = "Qhv5ARAoOEc";
constexpr const char* kRaiseNid = "il03nluKfMk";

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

uint64_t Result(const CpuContext& context) {
    return context.GetReg(CpuRegister::Rax);
}

struct Fixture {
    std::shared_ptr<NativeVirtualMemory> memory = std::make_shared<NativeVirtualMemory>();
    std::shared_ptr<ModuleManager> modules = std::make_shared<ModuleManager>();
    CpuContext mainContext{*memory, Generation::Gen5};
    std::unique_ptr<GuestThreadScheduler> scheduler;
    uint64_t mainHandle = 0;

    Fixture() {
        memory->Map(kCode, 0x10000, 0, nullptr, 0,
            Loader::ProgramHeaderFlags::Read | Loader::ProgramHeaderFlags::Write |
            Loader::ProgramHeaderFlags::Execute);
        memory->Map(kData, 0x10000, 0, nullptr, 0,
            Loader::ProgramHeaderFlags::Read | Loader::ProgramHeaderFlags::Write);
        KernelExports::RegisterExports(*modules);
        scheduler = std::make_unique<GuestThreadScheduler>(memory, modules, nullptr,
            Generation::Gen5, std::unordered_map<uint64_t, std::string>{},
            std::unordered_map<std::string, uint64_t>{},
            std::make_shared<std::atomic_bool>(false));
        mainHandle = scheduler->RegisterMainThread(&mainContext);
        GuestThreadExecution::SetScheduler(
            std::shared_ptr<IGuestThreadScheduler>(scheduler.get(), [](IGuestThreadScheduler*) {}));
        GuestThreadExecution::SetCurrentGuestThreadHandle(mainHandle);
    }

    ~Fixture() {
        GuestThreadExecution::SetScheduler(nullptr);
        GuestThreadExecution::SetCurrentGuestThreadHandle(0);
        GuestExceptionHandlers::ClearAll();
    }

    void Write(uint64_t address, const std::vector<uint8_t>& bytes) {
        Require(memory->TryWrite(address, bytes.data(), bytes.size()),
                "could not write guest exception test code");
    }

    void WriteU64(uint64_t address, uint64_t value) {
        for (int i = 0; i < 8; ++i) {
            const uint8_t byte = static_cast<uint8_t>(value >> (i * 8));
            Require(memory->TryWrite(address + static_cast<uint64_t>(i), &byte, 1),
                    "could not write guest exception test data");
        }
    }

    ExportedFunction Export(const char* nid) {
        ExportedFunction function;
        Require(modules->TryGetExport(nid, Generation::Gen5, function),
                std::string("missing exception export ") + nid);
        return function;
    }

    uint64_t Call(CpuContext& context, const char* nid) {
        const auto invocation = InvokeHleHandler(Export(nid), context);
        Require(!invocation.threw, "exception HLE handler threw: " + invocation.error);
        return Result(context);
    }

    uint64_t Install(CpuContext& context, int signum, uint64_t handler) {
        context.SetReg(CpuRegister::Rdi, static_cast<uint64_t>(signum));
        context.SetReg(CpuRegister::Rsi, handler);
        return Call(context, kInstallNid);
    }

    uint64_t Remove(CpuContext& context, int signum) {
        context.SetReg(CpuRegister::Rdi, static_cast<uint64_t>(signum));
        return Call(context, kRemoveNid);
    }

    uint64_t Raise(CpuContext& context, uint64_t target, int signum) {
        context.SetReg(CpuRegister::Rdi, target);
        context.SetReg(CpuRegister::Rsi, static_cast<uint64_t>(signum));
        return Call(context, kRaiseNid);
    }
};

std::vector<uint8_t> MovRbx(uint64_t value) {
    std::vector<uint8_t> code = {0x48, 0xBB};
    for (int i = 0; i < 8; ++i) code.push_back(static_cast<uint8_t>(value >> (i * 8)));
    return code;
}

std::vector<uint8_t> MovRsp(uint64_t value) {
    std::vector<uint8_t> code = {0x48, 0xBC};
    for (int i = 0; i < 8; ++i) code.push_back(static_cast<uint8_t>(value >> (i * 8)));
    return code;
}

void Append(std::vector<uint8_t>& target, const std::vector<uint8_t>& source) {
    target.insert(target.end(), source.begin(), source.end());
}

uint64_t StartWorker(Fixture& fixture, uint64_t entry, const std::string& name) {
    GuestThreadStartRequest request;
    request.threadHandle = fixture.scheduler->AllocateThreadHandle();
    request.entryPoint = entry;
    request.name = name;
    std::string error;
    Require(fixture.scheduler->TryStartThread(fixture.mainContext, request, error), error);
    return request.threadHandle;
}

void JoinWorker(Fixture& fixture, uint64_t handle, uint64_t& returnValue,
                std::string& error) {
    Require(fixture.scheduler->TryJoinThread(fixture.mainContext, handle, returnValue, error),
            "worker join failed: " + error);
}

void TestDivideHandlerRetries() {
    Fixture fixture;
    const uint64_t divisor = kData + 0x100;
    fixture.WriteU64(divisor, 0);

    std::vector<uint8_t> code = MovRbx(divisor);
    Append(code, {0x31, 0xD2});                         // xor edx,edx
    Append(code, {0xB8, 0x0A, 0x00, 0x00, 0x00});      // mov eax,10
    Append(code, {0x48, 0xF7, 0x33, 0xC3});             // div qword [rbx]; ret
    fixture.Write(kDivideEntry, code);
    fixture.Write(kDivideHandler, {0x48, 0xC7, 0x03, 0x02, 0x00, 0x00, 0x00, 0xC3});

    Require(fixture.Install(fixture.mainContext, 8, kDivideHandler) == 0,
            "SIGFPE handler installation failed");
    const uint64_t worker = StartWorker(fixture, kDivideEntry, "divide-retry");
    uint64_t result = 0;
    std::string error;
    JoinWorker(fixture, worker, result, error);
    Require(error.empty(), "divide handler worker failed: " + error);
    Require(result == 5, "divide handler did not repair the divisor and retry at the faulting RIP");
    Require(fixture.Remove(fixture.mainContext, 8) == 0, "SIGFPE handler removal failed");
}

void TestPreFaultSideEffectsAreNotReplayed() {
    Fixture fixture;
    const uint64_t counter = kData + 0x700;
    const uint64_t divisor = kData + 0x708;
    fixture.WriteU64(counter, 0);
    fixture.WriteU64(divisor, 0);

    std::vector<uint8_t> code = MovRbx(counter);
    Append(code, {0x48,0xFF,0x03}); // inc qword [rbx]
    Append(code, MovRbx(divisor));
    Append(code, {0x31,0xD2}); // xor edx,edx
    Append(code, {0xB8,0x0A,0x00,0x00,0x00}); // mov eax,10
    Append(code, {0x48,0xF7,0x33}); // div qword [rbx] (fault once)
    Append(code, MovRbx(counter));
    Append(code, {0x48,0x8B,0x03,0xC3}); // mov rax,[rbx]; ret
    fixture.Write(kDivideEntry, code);
    fixture.Write(kDivideHandler, {0x48,0xC7,0x03,0x02,0x00,0x00,0x00,0xC3});

    Require(fixture.Install(fixture.mainContext, 8, kDivideHandler) == 0,
            "SIGFPE handler installation failed for side-effect proof");
    const uint64_t worker = StartWorker(fixture, kDivideEntry, "fault-context");
    uint64_t result = 0;
    std::string error;
    JoinWorker(fixture, worker, result, error);
    Require(error.empty(), "fault-context worker failed: " + error);
    uint64_t observed = 0;
    Require(fixture.memory->TryRead(counter, reinterpret_cast<uint8_t*>(&observed), 8),
            "could not read the side-effect counter");
    Require(observed == 1, "fault-context retry replayed a pre-fault store");
    Require(result == 1, "fault-context retry did not return from the faulting path");
    Require(fixture.Remove(fixture.mainContext, 8) == 0,
            "SIGFPE handler removal failed for side-effect proof");
}

void TestFaultContextPreservesRspFlagsAndSimd() {
    Fixture fixture;
    const uint64_t divisor = kData + 0x900;
    const uint64_t input = kData + 0x940;
    const uint64_t output = kData + 0x980;
    const uint64_t observationStack = kData + 0x9C0;
    fixture.WriteU64(divisor, 0);
    const std::array<uint8_t, 16> inputBytes = {
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
        0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x00};
    fixture.Write(input, std::vector<uint8_t>(inputBytes.begin(), inputBytes.end()));

    // The handler deliberately changes RSP, RFLAGS and XMM0. The retry must
    // observe the interrupted state, not the handler's architectural changes.
    std::vector<uint8_t> code = {0x49, 0x89, 0xE4}; // mov r12,rsp
    Append(code, MovRbx(input));
    Append(code, {0xF3, 0x0F, 0x6F, 0x03}); // movdqu xmm0,[rbx]
    Append(code, MovRsp(observationStack));
    Append(code, MovRbx(divisor));
    Append(code, {0x31, 0xD2}); // xor edx,edx
    Append(code, {0xB8, 0x0A, 0x00, 0x00, 0x00}); // mov eax,10
    Append(code, {0x48, 0xF7, 0x33}); // div qword [rbx] (faults once)
    Append(code, MovRbx(output));
    Append(code, {0xF3, 0x0F, 0x7F, 0x03}); // movdqu [rbx],xmm0
    Append(code, {0x48, 0x89, 0x63, 0x10}); // mov [rbx+0x10],rsp
    Append(code, {0x48, 0x89, 0x43, 0x18}); // mov [rbx+0x18],rax (quotient)
    Append(code, {0x0F, 0x92, 0xC0}); // setc al
    Append(code, {0x88, 0x43, 0x20}); // mov [rbx+0x20],al
    Append(code, {0xB8, 0x05, 0x00, 0x00, 0x00}); // mov eax,5
    Append(code, {0x4C, 0x89, 0xE4}); // mov rsp,r12
    Append(code, {0xC3}); // ret
    fixture.Write(kDivideEntry, code);

    std::vector<uint8_t> handler = MovRbx(divisor);
    Append(handler, {0x48, 0xC7, 0x03, 0x02, 0x00, 0x00, 0x00}); // mov qword [rbx],2
    Append(handler, {0x66, 0x0F, 0xEF, 0xC0}); // pxor xmm0,xmm0
    Append(handler, {0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00}); // sub rsp,0x80
    Append(handler, {0x48, 0x81, 0xC4, 0x80, 0x00, 0x00, 0x00}); // add rsp,0x80
    Append(handler, {0x31, 0xC0}); // xor eax,eax
    Append(handler, {0x83, 0xE8, 0x01}); // sub eax,1 sets CF
    Append(handler, {0xC3}); // ret
    fixture.Write(kDivideHandler, handler);

    Require(fixture.Install(fixture.mainContext, 8, kDivideHandler) == 0,
            "SIGFPE handler installation failed for context preservation");
    const uint64_t worker = StartWorker(fixture, kDivideEntry, "fault-context-state");
    uint64_t result = 0;
    std::string error;
    JoinWorker(fixture, worker, result, error);
    Require(error.empty(), "fault-context state worker failed: " + error);

    std::array<uint8_t, 16> observedXmm{};
    Require(fixture.memory->TryRead(output,
                                   reinterpret_cast<uint8_t*>(observedXmm.data()),
                                   observedXmm.size()),
            "could not read the retry XMM0 observation");
    Require(observedXmm == inputBytes,
            "fault-context retry did not restore XMM0 after the handler modified it");
    uint64_t observedRsp = 0;
    Require(fixture.memory->TryRead(output + 0x10,
                                   reinterpret_cast<uint8_t*>(&observedRsp),
                                   sizeof(observedRsp)),
            "could not read the retry RSP observation");
    Require(observedRsp == observationStack,
            "fault-context retry did not restore the interrupted RSP");
    uint8_t observedCarry = 1;
    Require(fixture.memory->TryRead(output + 0x20, &observedCarry, 1),
            "could not read the retry carry observation");
    Require(observedCarry == 0,
            "fault-context retry did not restore the interrupted RFLAGS carry flag");
    Require(result == 5, "fault-context retry did not complete the divide");
    Require(fixture.Remove(fixture.mainContext, 8) == 0,
            "SIGFPE handler removal failed for context preservation");
}

void TestExplicitRaiseToWorker() {
    Fixture fixture;
    const uint64_t flag = kData + 0x200;
    const uint64_t marker = kData + 0x208;
    fixture.WriteU64(flag, 0);
    fixture.WriteU64(marker, 0);

    std::vector<uint8_t> code = MovRbx(flag);
    Append(code, {0x48, 0x83, 0x3B, 0x00}); // cmp qword [rbx],0
    Append(code, {0x74, 0xFA});             // je loop
    Append(code, MovRbx(marker));
    Append(code, {0xC3});
    fixture.Write(kRaiseEntry, code);
    fixture.Write(kRaiseHandler, {0x48, 0xC7, 0x03, 0x34, 0x12, 0x00, 0x00, 0xC3});

    Require(fixture.Install(fixture.mainContext, 10, kRaiseHandler) == 0,
            "SIGUSR1 handler installation failed");
    const uint64_t worker = StartWorker(fixture, kRaiseEntry, "raise-target");
    Require(fixture.Raise(fixture.mainContext, worker, 10) == 0,
            "sceKernelRaiseException did not accept a worker target");
    fixture.WriteU64(flag, 1);
    uint64_t result = 0;
    std::string error;
    JoinWorker(fixture, worker, result, error);
    Require(error.empty(), "raised worker failed: " + error);
    uint64_t observed = 0;
    Require(fixture.memory->TryRead(marker, reinterpret_cast<uint8_t*>(&observed), 8) &&
            observed == 0x1234,
            "explicit raise did not run the installed guest handler at a safe point");
    Require(fixture.Remove(fixture.mainContext, 10) == 0, "SIGUSR1 handler removal failed");
}

void TestSegvHandlerRetries() {
    Fixture fixture;
    const uint64_t pointer = kData + 0x500;
    fixture.WriteU64(pointer, 0x0000500000000000ULL); // unmapped

    std::vector<uint8_t> code = MovRbx(pointer);
    Append(code, {0x48,0x8B,0x1B}); // mov rbx,[rbx]
    Append(code, {0x48,0x8B,0x03, 0xC3}); // mov rax,[rbx]; ret
    fixture.Write(kSegvEntry, code);

    // Exact-RIP retry means the faulting instruction is re-executed, not the
    // thread entry. A page-fault handler cannot remap guest memory in this
    // focused ABI, so it repairs the faulting instruction in place. The code
    // cache revalidates the block bytes and the retry observes the patched
    // load. This would fail under the old thread-entry restart, which would
    // read the original unmapped pointer again.
    std::vector<uint8_t> handler = MovRbx(kSegvEntry + 0x0D);
    handler.push_back(0x48); handler.push_back(0xB8); // mov rax,imm64
    const uint64_t patched = 0x9090C300000077B8ULL;     // mov eax,0x77; ret; nop nop
    for (int i = 0; i < 8; ++i)
        handler.push_back(static_cast<uint8_t>(patched >> (i * 8)));
    Append(handler, {0x48,0x89,0x03, 0xC3}); // mov [rbx],rax; ret
    fixture.Write(kSegvHandler, handler);

    Require(fixture.Install(fixture.mainContext, 11, kSegvHandler) == 0,
            "SIGSEGV handler installation failed");
    const uint64_t worker = StartWorker(fixture, kSegvEntry, "segv-retry");
    uint64_t result = 0;
    std::string error;
    JoinWorker(fixture, worker, result, error);
    Require(error.empty(), "SIGSEGV handler worker failed: " + error);
    Require(result == 0x77,
            "page-fault handler did not repair the pointer before the retry");
    Require(fixture.Remove(fixture.mainContext, 11) == 0, "SIGSEGV handler removal failed");
}

void TestIllHandlerRetries() {
    Fixture fixture;
    const uint64_t flag = kData + 0x520;
    fixture.WriteU64(flag, 0);

    std::vector<uint8_t> code = MovRbx(flag);
    Append(code, {0x80,0x3B,0x00}); // cmp byte [rbx],0
    Append(code, {0x75,0x02});      // jne done (skip UD2)
    Append(code, {0x0F,0x0B});      // ud2
    Append(code, {0xB8,0x07,0x00,0x00,0x00, 0xC3}); // mov eax,7; ret
    fixture.Write(kIllEntry, code);

    // The handler patches the faulting UD2 to NOPs. A thread-entry restart
    // would also work because the flag is set, but exact-RIP recovery at the
    // faulting instruction must observe the patched opcode.
    std::vector<uint8_t> handler = MovRbx(kIllEntry + 0x0F);
    Append(handler, {0xC6,0x03,0x90, 0xC6,0x43,0x01,0x90, 0xC3}); // patch UD2 to NOP NOP
    fixture.Write(kIllHandler, handler);

    Require(fixture.Install(fixture.mainContext, 4, kIllHandler) == 0,
            "SIGILL handler installation failed");
    const uint64_t worker = StartWorker(fixture, kIllEntry, "ill-retry");
    uint64_t result = 0;
    std::string error;
    JoinWorker(fixture, worker, result, error);
    Require(error.empty(), "SIGILL handler worker failed: " + error);
    Require(result == 7,
            "invalid-opcode handler did not redirect the retried guest path");
    Require(fixture.Remove(fixture.mainContext, 4) == 0, "SIGILL handler removal failed");
}

void TestRemoveAndInvalidInstall() {
    Fixture fixture;
    Require(fixture.Install(fixture.mainContext, 4, kNoopHandler) == 0,
            "SIGILL handler installation failed");
    Require(fixture.Install(fixture.mainContext, 4, kNoopHandler) ==
            static_cast<uint64_t>(static_cast<int32_t>(
                OrbisGen2Result::ORBIS_GEN2_ERROR_ALREADY_EXISTS)),
            "duplicate exception handler installation was not rejected");
    Require(fixture.Remove(fixture.mainContext, 4) == 0, "exception handler removal failed");
    uint64_t handler = 0;
    Require(!GuestExceptionHandlers::TryGet(4, handler),
            "removed exception handler remained registered");
    Require(fixture.Remove(fixture.mainContext, 4) ==
            static_cast<uint64_t>(static_cast<int32_t>(
                OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND)),
            "removing a missing exception handler did not return NOT_FOUND");
    Require(fixture.Install(fixture.mainContext, 99, kNoopHandler) ==
            static_cast<uint64_t>(static_cast<int32_t>(
                OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT)),
            "unsupported exception signal was not rejected");
}

void TestUnhandledFaultRemainsFailure() {
    Fixture fixture;
    const uint64_t divisor = kData + 0x300;
    fixture.WriteU64(divisor, 0);
    std::vector<uint8_t> code = MovRbx(divisor);
    Append(code, {0x31, 0xD2});
    Append(code, {0xB8, 0x0A, 0x00, 0x00, 0x00});
    Append(code, {0x48, 0xF7, 0x33, 0xC3});
    fixture.Write(kDivideEntry, code);

    const uint64_t worker = StartWorker(fixture, kDivideEntry, "unhandled-divide");
    uint64_t result = 0;
    std::string error;
    JoinWorker(fixture, worker, result, error);
    Require(!error.empty(), "unhandled guest divide did not remain a guest failure");
    Require(error.find("divide") != std::string::npos ||
            error.find("result") != std::string::npos,
            "unhandled divide failure lost its diagnostic");
}

void TestRetryLimit() {
    Fixture fixture;
    const uint64_t divisor = kData + 0x400;
    fixture.WriteU64(divisor, 0);
    std::vector<uint8_t> code = MovRbx(divisor);
    Append(code, {0x31, 0xD2});
    Append(code, {0xB8, 0x0A, 0x00, 0x00, 0x00});
    Append(code, {0x48, 0xF7, 0x33, 0xC3});
    fixture.Write(kDivideEntry, code);
    fixture.Write(kNoopHandler, {0xC3}); // does not repair the divisor

    Require(fixture.Install(fixture.mainContext, 8, kNoopHandler) == 0,
            "retry-limit SIGFPE handler installation failed");
    const uint64_t worker = StartWorker(fixture, kDivideEntry, "retry-limit");
    uint64_t result = 0;
    std::string error;
    JoinWorker(fixture, worker, result, error);
    Require(error.find("retry limit") != std::string::npos,
            "faulting guest did not stop at the bounded exception retry limit");
    Require(error.find("classification divide") != std::string::npos &&
                error.find("rip 0x") != std::string::npos,
            "retry-limit diagnostic lost its fault classification or RIP: " + error);
}

} // namespace

int main() {
    try {
        TestDivideHandlerRetries();
        TestPreFaultSideEffectsAreNotReplayed();
        TestFaultContextPreservesRspFlagsAndSimd();
        TestExplicitRaiseToWorker();
        TestSegvHandlerRetries();
        TestIllHandlerRetries();
        TestRemoveAndInvalidInstall();
        TestUnhandledFaultRemainsFailure();
        TestRetryLimit();
        std::cout << "PASS: guest exception delivery\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: guest exception delivery: " << error.what() << "\n";
        return 1;
    }
}
