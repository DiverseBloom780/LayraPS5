// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "hle/module_manager.h"
#include "hle/guest_thread_execution.h"
#include "hle/hle_dispatch.h"
#include "hle/hle_data_symbols.h"
#include "hle/ps_nid.h"
#include "hle/dynamic_hle_stubs.h"
#include "hle/hle_trace_ring.h"
#include "core/memory/virtual_memory.h"
#include "core/loader/guest_tls.h"
#include "core/loader/module_registry.h"
#include "libs/kernel/kernel_exports.h"
#include "libs/kernel/kernel_file_exports.h"
#include "libs/kernel/guest_filesystem.h"
#include "libs/kernel/runtime_compat_exports.h"
#include "libs/libc_internal/libc_internal_exports.h"
#include "libs/stubs/game_service_stubs.h"
#include "libs/system_service/system_service_exports.h"
#include "libs/video_out/video_out_exports.h"
#include "libs/agc/agc_exports.h"
#include "logging/log.h"
#ifdef _WIN32
#include "core/cpu/cpu_dispatcher.h"
#include "core/cpu/direct_execution_backend.h"
#include "core/cpu/cpu_execution_options.h"
#include "core/cpu/recompiler/recompiler_backend.h"
#endif
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace {
using namespace Layra;

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

class TestMemory final : public Core::Memory::IVirtualMemory {
public:
    void Clear() override { bytes_.fill(0); mapped_ = false; }
    void Map(uint64_t address, uint64_t size, uint64_t, const uint8_t* data,
        size_t dataSize, Core::Loader::ProgramHeaderFlags) override {
        if (mapped_ || address != kBase || size > bytes_.size() || dataSize > size ||
            (dataSize && data == nullptr)) throw std::invalid_argument("invalid test mapping");
        if (dataSize) std::memcpy(bytes_.data(), data, dataSize);
        mapped_ = true;
    }
    std::vector<Core::Memory::VirtualMemoryRegion> SnapshotRegions() const override { return {}; }
    bool TryRead(uint64_t address, uint8_t* dest, size_t size) const override {
        if (!Contains(address, size) || (size && !dest)) return false;
        if (size) std::memcpy(dest, bytes_.data() + (address - kBase), size);
        return true;
    }
    bool TryWrite(uint64_t address, const uint8_t* src, size_t size) override {
        if (!Contains(address, size) || (size && !src)) return false;
        if (size) std::memcpy(bytes_.data() + (address - kBase), src, size);
        return true;
    }
    static constexpr uint64_t kBase = 0x1000;
private:
    bool Contains(uint64_t address, size_t size) const {
        return mapped_ && address >= kBase && address - kBase <= bytes_.size() &&
            size <= bytes_.size() - static_cast<size_t>(address - kBase);
    }
    std::array<uint8_t, 0x1000> bytes_{};
    bool mapped_ = false;
};

void TestRegistry() {
    HLE::ModuleManager manager;
    const HLE::ExportedFunction exportFunction{
        "testNid", "testExport", "libTest", HLE::Generation::Gen5,
        [](HLE::CpuContext& ctx) { return ctx.SetReturn(23); }};
    Require(manager.RegisterExport(exportFunction), "first export registration failed");
    Require(!manager.RegisterExport(exportFunction), "duplicate NID was accepted");
    Require(manager.Count() == 1, "duplicate changed export count");
    Require(manager.RegistrationIssues().size() == 1, "duplicate was not diagnosed");
    HLE::ExportedFunction found;
    Require(manager.TryGetExport("testNid", HLE::Generation::Gen5, found), "Gen5 export lookup failed");
    Require(!manager.TryGetExport("testNid", HLE::Generation::Gen4, found), "wrong generation resolved");
    Require(!manager.TryGetExport("missing", found), "unknown NID resolved");
    Require(found.libraryName == "libTest", "library identity was lost");
    manager.Freeze();
    Require(manager.IsFrozen(), "registry did not freeze");

    HLE::ModuleManager nameCollisions;
    Require(nameCollisions.RegisterExport({"nameNid1", "sameName", "libA", HLE::Generation::Gen5,
        [](HLE::CpuContext&) { return 0; }}), "first named export registration failed");
    Require(nameCollisions.RegisterExport({"nameNid2", "sameName", "libB", HLE::Generation::Gen5,
        [](HLE::CpuContext&) { return 0; }}), "distinct NID registration should succeed despite name collision");
    Require(nameCollisions.RegistrationIssues().size() == 1, "ambiguous name was not diagnosed");
    Require(nameCollisions.TryGetExportByName("sameName", found) && found.nid == "nameNid1",
        "ambiguous name lookup did not deterministically retain the first export");
}

void TestDirectMemoryBudget() {
    constexpr uint64_t kBaseDirect = 12ull * 1024ull * 1024ull * 1024ull;
    constexpr uint64_t kProDirect = kBaseDirect + 1216ull * 1024ull * 1024ull;
    Libs::Kernel::RuntimeCompat::DirectV2::ResetDirectMemoryBudget();
    HLE::ModuleManager manager;
    Libs::Kernel::RuntimeCompat::Register(manager);
    TestMemory memory;
    memory.Map(TestMemory::kBase, 0x1000, 0, nullptr, 0,
        Core::Loader::ProgramHeaderFlags::Read | Core::Loader::ProgramHeaderFlags::Write);
    HLE::CpuContext context(memory, HLE::Generation::Gen5);
    const auto invoke = [&](const char* nid) {
        HLE::ExportedFunction function;
        Require(manager.TryGetExport(nid, HLE::Generation::Gen5, function),
            std::string("missing direct-memory export ") + nid);
        const auto result = HLE::InvokeHleHandler(function, context);
        Require(!result.threw, std::string("direct-memory export threw: ") + nid);
        return result.guestRax;
    };
    const auto getFreeDirect = [&](uint64_t slot) {
        context.SetReg(HLE::CpuRegister::Rdi, slot);
        context.SetReg(HLE::CpuRegister::Rsi, 0);
        context.SetReg(HLE::CpuRegister::Rdx, 0);
        context.SetReg(HLE::CpuRegister::Rcx, 0);
        context.SetReg(HLE::CpuRegister::R8, 0);
        Require(invoke("C0f7TJcbfac") == 0, "sceKernelAvailableDirectMemorySize failed");
        uint64_t available = 0;
        Require(memory.TryRead(slot, reinterpret_cast<uint8_t*>(&available), sizeof(available)),
            "available direct-memory output was not written");
        return available;
    };

    Require(invoke("pO96TwzOm5E") == kBaseDirect,
        "sceKernelGetDirectMemorySize did not report the 12 GiB base title budget");
    const uint64_t freeSlot = TestMemory::kBase + 0x100;
    Require(getFreeDirect(freeSlot) == kBaseDirect,
        "available direct memory did not match the initial 12 GiB pool");

    const uint64_t physicalSlot = TestMemory::kBase + 0x200;
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    context.SetReg(HLE::CpuRegister::Rdx, 0x4000);
    context.SetReg(HLE::CpuRegister::Rcx, 0x4000);
    context.SetReg(HLE::CpuRegister::R8, 3);
    context.SetReg(HLE::CpuRegister::R9, physicalSlot);
    Require(invoke("rTXw65xmLIA") == 0, "direct-memory allocation failed");
    int64_t physical = -1;
    Require(memory.TryRead(physicalSlot, reinterpret_cast<uint8_t*>(&physical), sizeof(physical)) &&
        physical == 0, "direct-memory allocation did not return offset zero");
    Require(getFreeDirect(freeSlot) == kBaseDirect - 0x4000,
        "available direct memory did not decrease with the live allocation");

    // Releasing a direct allocation and allocating the same physical range
    // again records ALLOC_REMAP with the release and allocation sources.
    Layra::Logging::Log::Instance().Clear();
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, 0x4000);
    Require(invoke("MBuItvba6z8") == 0, "direct-memory release failed");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    context.SetReg(HLE::CpuRegister::Rdx, 0x4000);
    context.SetReg(HLE::CpuRegister::Rcx, 0x4000);
    context.SetReg(HLE::CpuRegister::R8, 3);
    context.SetReg(HLE::CpuRegister::R9, physicalSlot);
    Require(invoke("rTXw65xmLIA") == 0,
        "direct-memory reallocation after release failed");
    bool sawDirectReuse = false;
    for (const auto& entry : Layra::Logging::Log::Instance().Snapshot()) {
        if (entry.message.find("ALLOC_REMAP kind=direct") != std::string::npos &&
            entry.message.find("old=[physical=0x0 length=0x4000 type=0x3") != std::string::npos &&
            entry.message.find("source=sceKernelReleaseDirectMemory") != std::string::npos &&
            entry.message.find(
                "new=[physical=0x0 length=0x4000 type=0x3 source=sceKernelAllocateDirectMemory]") !=
                std::string::npos) {
            sawDirectReuse = true;
            break;
        }
    }
    Require(sawDirectReuse,
        "direct physical offset reuse after release was not logged as ALLOC_REMAP");

    Libs::Kernel::RuntimeCompat::DirectV2::ConfigureTitleBudget(true);
    Require(invoke("pO96TwzOm5E") == kProDirect,
        "PS5 Pro title budget did not report 13,504 MiB");
    Require(getFreeDirect(freeSlot) == kProDirect,
        "available direct memory did not follow the PS5 Pro pool budget");
    Libs::Kernel::RuntimeCompat::DirectV2::ResetDirectMemoryBudget();
}

void TestRegisteredExports() {
    HLE::ModuleManager manager;
    Libs::Kernel::KernelExports::RegisterExports(manager);
    Libs::Kernel::RuntimeCompat::Register(manager);
    Libs::LibcInternal::LibcInternalExports::RegisterExports(manager);
    Libs::Stubs::GameServiceStubs::RegisterExports(manager);
    HLE::ExportedFunction sdkVersion;
    Require(manager.TryGetExport("WB66evu8bsU", HLE::Generation::Gen5, sdkVersion),
        "verified kernel SDK export was not registered");
    TestMemory memory;
    HLE::CpuContext context(memory, HLE::Generation::Gen5);
    auto result = HLE::InvokeHleHandler(sdkVersion, context);
    Require(!result.threw && result.guestRax == 0, "representative functional kernel export failed");

    HLE::ExportedFunction unsupported;
    Require(manager.TryGetExport("jqb7HntFQFc", HLE::Generation::Gen5, unsupported),
        "verified game-service NID was not registered");
    result = HLE::InvokeHleHandler(unsupported, context);
    Require(!result.threw && static_cast<int32_t>(result.guestRax) ==
        static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_IMPLEMENTED),
        "unsupported game service did not return an explicit error");

    // The compatibility libc exports read guest memory directly; map a page and
    // verify the formatted length, wide length and direct-memory size contracts.
    memory.Map(TestMemory::kBase, 0x1000, 0, nullptr, 0,
               Core::Loader::ProgramHeaderFlags::Read |
                   Core::Loader::ProgramHeaderFlags::Write);
    const char format[] = "value=%d";
    Require(memory.TryWrite(TestMemory::kBase,
                            reinterpret_cast<const uint8_t*>(format),
                            sizeof(format) - 1),
            "printf format string was not writable");
    HLE::ExportedFunction printfExport;
    Require(manager.TryGetExport("hcuQgD53UxM", HLE::Generation::Gen5, printfExport),
            "printf compatibility export was not registered");
    context.SetReg(HLE::CpuRegister::Rdi, TestMemory::kBase);
    context.SetReg(HLE::CpuRegister::Rsi, 42);
    result = HLE::InvokeHleHandler(printfExport, context);
    Require(!result.threw && result.guestRax == 8,
            "printf did not return the formatted character count");

    const char16_t wide[] = u"abc";
    Require(memory.TryWrite(TestMemory::kBase + 0x100,
                            reinterpret_cast<const uint8_t*>(wide), sizeof(wide)),
            "wide string was not writable");
    HLE::ExportedFunction wcslenExport;
    Require(manager.TryGetExport("WkkeywLJcgU", HLE::Generation::Gen5, wcslenExport),
            "wcslen compatibility export was not registered");
    context.SetReg(HLE::CpuRegister::Rdi, TestMemory::kBase + 0x100);
    result = HLE::InvokeHleHandler(wcslenExport, context);
    Require(!result.threw && result.guestRax == 3,
            "wcslen did not count wide characters");

    HLE::ExportedFunction directSizeExport;
    Require(manager.TryGetExport("pO96TwzOm5E", HLE::Generation::Gen5,
                                 directSizeExport),
            "sceKernelGetDirectMemorySize compatibility export was not registered");
    result = HLE::InvokeHleHandler(directSizeExport, context);
    Require(!result.threw && result.guestRax == 12ull * 1024ull * 1024ull * 1024ull,
            "direct memory size did not report the 12 GiB PS5 base title budget");

    // clock_gettime writes {tv_sec, tv_nsec} for realtime and monotonic clocks
    // and fails with -1 plus errno for a null/bad pointer or bad clock id.
    HLE::ExportedFunction clockExport;
    Require(manager.TryGetExport("lLMT9vJAck0", HLE::Generation::Gen5, clockExport),
            "clock_gettime export was not registered");
    const uint64_t timespecAddress = TestMemory::kBase + 0x200;
    const uint64_t errnoAddress = TestMemory::kBase + 0x140;
    context.fsBase = TestMemory::kBase + 0x100;
    const auto readTimespec = [&](int64_t& seconds, int64_t& nanoseconds) {
        Require(memory.TryRead(timespecAddress, reinterpret_cast<uint8_t*>(&seconds), 8) &&
                memory.TryRead(timespecAddress + 8, reinterpret_cast<uint8_t*>(&nanoseconds), 8),
                "clock_gettime did not write a readable timespec");
    };
    const auto readErrno = [&]() {
        int32_t value = 0;
        Require(memory.TryRead(errnoAddress, reinterpret_cast<uint8_t*>(&value), 4),
                "clock_gettime errno slot was not readable");
        return value;
    };
    context.SetReg(HLE::CpuRegister::Rdi, 0); // CLOCK_REALTIME
    context.SetReg(HLE::CpuRegister::Rsi, timespecAddress);
    result = HLE::InvokeHleHandler(clockExport, context);
    Require(!result.threw && result.guestRax == 0, "clock_gettime(CLOCK_REALTIME) failed");
    int64_t realtimeSeconds = 0, realtimeNanoseconds = 0;
    readTimespec(realtimeSeconds, realtimeNanoseconds);
    Require(realtimeSeconds > 1600000000LL, "CLOCK_REALTIME seconds were not epoch time");
    Require(realtimeNanoseconds >= 0 && realtimeNanoseconds < 1000000000LL,
            "CLOCK_REALTIME nanoseconds were out of range");

    context.SetReg(HLE::CpuRegister::Rdi, 4); // CLOCK_MONOTONIC
    result = HLE::InvokeHleHandler(clockExport, context);
    Require(!result.threw && result.guestRax == 0, "clock_gettime(CLOCK_MONOTONIC) failed");
    int64_t monotonicSeconds = 0, monotonicNanoseconds = 0;
    readTimespec(monotonicSeconds, monotonicNanoseconds);
    Require(monotonicSeconds >= 0 && monotonicNanoseconds >= 0 &&
            monotonicNanoseconds < 1000000000LL,
            "CLOCK_MONOTONIC timespec was out of range");
    context.SetReg(HLE::CpuRegister::Rdi, 4);
    result = HLE::InvokeHleHandler(clockExport, context);
    Require(!result.threw && result.guestRax == 0, "second clock_gettime(CLOCK_MONOTONIC) failed");
    int64_t laterSeconds = 0, laterNanoseconds = 0;
    readTimespec(laterSeconds, laterNanoseconds);
    Require(laterSeconds > monotonicSeconds ||
            (laterSeconds == monotonicSeconds && laterNanoseconds >= monotonicNanoseconds),
            "CLOCK_MONOTONIC went backwards");

    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    result = HLE::InvokeHleHandler(clockExport, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
            readErrno() == EFAULT, "clock_gettime(null) did not report EFAULT");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, 0x900000);
    result = HLE::InvokeHleHandler(clockExport, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
            readErrno() == EFAULT, "clock_gettime(unmapped) did not report EFAULT");
    context.SetReg(HLE::CpuRegister::Rdi, 0x12345);
    context.SetReg(HLE::CpuRegister::Rsi, timespecAddress);
    result = HLE::InvokeHleHandler(clockExport, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
            readErrno() == EINVAL, "clock_gettime(bad clock) did not report EINVAL");
    context.fsBase = 0;

    // _sceKernelRtldThreadAtexitIncrement increments the process-state count
    // beside the libc thread-atexit callback registrations and returns 0.
    Libs::Kernel::KernelExports::ResetProcessState();
    HLE::ExportedFunction setAtexitExport;
    HLE::ExportedFunction rtldIncrementExport;
    Require(manager.TryGetExport("pB-yGZ2nQ9o", HLE::Generation::Gen5, setAtexitExport) &&
            manager.TryGetExport("Tz4RNUCBbGI", HLE::Generation::Gen5, rtldIncrementExport),
            "rtld thread-atexit exports were not registered");
    constexpr uint64_t kThreadAtexitCallback = 0x1122334455667788ULL;
    context.SetReg(HLE::CpuRegister::Rdi, kThreadAtexitCallback);
    result = HLE::InvokeHleHandler(setAtexitExport, context);
    Require(!result.threw && result.guestRax == 0,
            "_sceKernelSetThreadAtexitCount failed");
    context.SetReg(HLE::CpuRegister::Rdi, 0x800000000ULL);
    result = HLE::InvokeHleHandler(rtldIncrementExport, context);
    Require(!result.threw && result.guestRax == 0,
            "_sceKernelRtldThreadAtexitIncrement did not return 0");
    result = HLE::InvokeHleHandler(rtldIncrementExport, context);
    Require(!result.threw && result.guestRax == 0,
            "second _sceKernelRtldThreadAtexitIncrement did not return 0");
    const auto processState = Libs::Kernel::KernelExports::GetProcessState();
    Require(processState.rtldThreadAtexitCount == 2,
            "_sceKernelRtldThreadAtexitIncrement did not increment process state");
    Require(processState.threadAtexitCount == kThreadAtexitCallback,
            "rtld increment disturbed the thread atexit callback registration");
    Libs::Kernel::KernelExports::ResetProcessState();
    Require(Libs::Kernel::KernelExports::GetProcessState().rtldThreadAtexitCount == 0,
            "ResetProcessState did not clear the rtld thread atexit count");
}

void TestUtcLocaltimeConversion() {
    using namespace Libs::Kernel::RuntimeCompat;
    HLE::ModuleManager manager;
    Libs::Kernel::RuntimeCompat::Register(manager);
    HLE::ExportedFunction forwardExport;
    HLE::ExportedFunction inverseExport;
    Require(manager.TryGetExport("-o5uEDpN+oY", HLE::Generation::Gen5, forwardExport),
        "sceKernelConvertUtcToLocaltime was not registered");
    Require(manager.TryGetExport("0NTHN1NKONI", HLE::Generation::Gen5, inverseExport),
        "sceKernelConvertLocaltimeToUtc was not registered");
    Require(forwardExport.name == "sceKernelConvertUtcToLocaltime" &&
            inverseExport.name == "sceKernelConvertLocaltimeToUtc",
        "convert exports have unexpected names");

    constexpr int64_t kWinterUtc = 1705320000LL; // 2024-01-15 12:00:00 UTC
    constexpr int64_t kSummerUtc = 1721044800LL; // 2024-07-15 12:00:00 UTC
    const Detail::HostTimezone easternStandard{-18000, 0};
    const Detail::HostTimezone easternDaylight{-18000, 3600};
    const Detail::HostTimezone positiveEast{7200, 0};
    Require(Detail::UtcToLocalWithZone(kWinterUtc, easternStandard) == kWinterUtc - 18000,
        "negative east offset sign is inverted");
    Require(Detail::UtcToLocalWithZone(kSummerUtc, easternDaylight) == kSummerUtc - 14400,
        "DST offset was not added to the standard offset");
    Require(Detail::UtcToLocalWithZone(kWinterUtc, positiveEast) == kWinterUtc + 7200,
        "positive east offset sign is inverted");
    Detail::GuestTimesec sample{};
    Detail::FillTimesec(kSummerUtc, easternDaylight, sample);
    Require(sizeof(sample) == 16 && sample.westSec == static_cast<uint32_t>(-18000) &&
            sample.dstSec == 3600,
        "timesec layout or DST fields are wrong");
    Detail::FillTimesec(kWinterUtc, easternStandard, sample);
    Require(sample.westSec == static_cast<uint32_t>(-18000) && sample.dstSec == 0,
        "standard-time timesec fields are wrong");
    Require(Detail::LocalToUtcWithZone(
            Detail::UtcToLocalWithZone(kSummerUtc, easternDaylight), easternDaylight) == kSummerUtc,
        "deterministic local/UTC round-trip failed");

    TestMemory memory;
    memory.Map(TestMemory::kBase, 0x1000, 0, nullptr, 0,
        Core::Loader::ProgramHeaderFlags::Read | Core::Loader::ProgramHeaderFlags::Write);
    HLE::CpuContext context(memory, HLE::Generation::Gen5);
    const uint64_t localAddress = TestMemory::kBase + 0x100;
    const uint64_t timesecAddress = TestMemory::kBase + 0x180;
    const uint64_t dstSecondsAddress = TestMemory::kBase + 0x200;
    const uint64_t inverseUtcAddress = TestMemory::kBase + 0x240;
    const uint64_t inverseTimesecAddress = TestMemory::kBase + 0x280;
    const uint64_t inverseDstAddress = TestMemory::kBase + 0x2C0;
    const uint64_t badTailAddress = TestMemory::kBase + 0xFF8;
    const uint64_t badDstAddress = TestMemory::kBase + 0xFFC;

    const auto writeBytes = [&](uint64_t address, const void* source, size_t size) {
        Require(memory.TryWrite(address, static_cast<const uint8_t*>(source), size),
            "could not seed test memory");
    };
    const auto readBytes = [&](uint64_t address, void* destination, size_t size) {
        Require(memory.TryRead(address, static_cast<uint8_t*>(destination), size),
            "could not read test memory");
    };
    const auto callForward = [&](int64_t utc, uint64_t local, uint64_t timesec, uint64_t dst) {
        context.SetReg(HLE::CpuRegister::Rdi, static_cast<uint64_t>(utc));
        context.SetReg(HLE::CpuRegister::Rsi, local);
        context.SetReg(HLE::CpuRegister::Rdx, timesec);
        context.SetReg(HLE::CpuRegister::Rcx, dst);
        return HLE::InvokeHleHandler(forwardExport, context);
    };
    const auto callInverse = [&](int64_t local, uint64_t utc, uint64_t timesec, uint64_t dst) {
        context.SetReg(HLE::CpuRegister::Rdi, static_cast<uint64_t>(local));
        context.SetReg(HLE::CpuRegister::Rsi, 0);
        context.SetReg(HLE::CpuRegister::Rdx, utc);
        context.SetReg(HLE::CpuRegister::Rcx, timesec);
        context.SetReg(HLE::CpuRegister::R8, dst);
        return HLE::InvokeHleHandler(inverseExport, context);
    };
    const auto expectError = [&](const HLE::HleInvocationResult& result, int32_t code,
                                 const char* message) {
        Require(!result.threw && static_cast<int32_t>(result.guestRax) == code, message);
    };

    const std::array<uint8_t, 16> zeroTimesec{};
    for (const int64_t utc : {kWinterUtc, kSummerUtc}) {
        Detail::HostTimezone expectedZone{};
        Require(Detail::HostTimezoneAtUtc(utc, expectedZone),
            "host timezone lookup failed for test instant");
        const int64_t expectedLocal = Detail::UtcToLocalWithZone(utc, expectedZone);
        const int64_t sentinel = 0x1122334455667788LL;
        writeBytes(localAddress, &sentinel, sizeof(sentinel));
        writeBytes(timesecAddress, zeroTimesec.data(), zeroTimesec.size());
        const auto forward = callForward(utc, localAddress, timesecAddress, dstSecondsAddress);
        Require(!forward.threw && forward.guestRax == 0,
            "sceKernelConvertUtcToLocaltime failed on a valid call");
        int64_t localValue = 0;
        Detail::GuestTimesec timesec{};
        int64_t dstValue = 0;
        readBytes(localAddress, &localValue, sizeof(localValue));
        readBytes(timesecAddress, &timesec, sizeof(timesec));
        readBytes(dstSecondsAddress, &dstValue, sizeof(dstValue));
        Require(localValue == expectedLocal,
            "converted local time disagrees with the host timezone at the instant");
        Require(timesec.t == utc, "timesec.t did not preserve the UTC instant");
        Require(static_cast<int32_t>(timesec.westSec) == expectedZone.standardEastSeconds,
            "timesec west_sec is not the standard offset east of UTC");
        Require(static_cast<int32_t>(timesec.dstSec) == expectedZone.dstSeconds,
            "timesec dst_sec is not the DST seconds in effect");
        Require(dstValue == expectedZone.dstSeconds,
            "dst_seconds output did not match the DST seconds in effect");

        const int64_t utcSentinel = 0x0102030405060708LL;
        writeBytes(inverseUtcAddress, &utcSentinel, sizeof(utcSentinel));
        writeBytes(inverseTimesecAddress, zeroTimesec.data(), zeroTimesec.size());
        const int32_t inverseDstSentinel = -12345;
        writeBytes(inverseDstAddress, &inverseDstSentinel, sizeof(inverseDstSentinel));
        const auto inverse = callInverse(localValue, inverseUtcAddress,
            inverseTimesecAddress, inverseDstAddress);
        Require(!inverse.threw && inverse.guestRax == 0,
            "sceKernelConvertLocaltimeToUtc failed on a round-trip call");
        int64_t utcValue = 0;
        Detail::GuestTimesec inverseTimesec{};
        int32_t inverseDst = 0;
        readBytes(inverseUtcAddress, &utcValue, sizeof(utcValue));
        readBytes(inverseTimesecAddress, &inverseTimesec, sizeof(inverseTimesec));
        readBytes(inverseDstAddress, &inverseDst, sizeof(inverseDst));
        Require(utcValue == utc, "local-to-UTC round-trip changed the UTC instant");
        Require(inverseTimesec.t == utc && inverseTimesec.westSec == timesec.westSec &&
                inverseTimesec.dstSec == timesec.dstSec,
            "inverse timesec fields do not match the forward conversion");
        Require(inverseDst == expectedZone.dstSeconds,
            "inverse dst_seconds output is wrong");
    }

    // Optional rcx=0 is accepted, as the retail libc caller passes zero.
    writeBytes(localAddress, zeroTimesec.data(), 8);
    writeBytes(timesecAddress, zeroTimesec.data(), 16);
    auto result = callForward(kWinterUtc, localAddress, timesecAddress, 0);
    Require(!result.threw && result.guestRax == 0,
        "sceKernelConvertUtcToLocaltime rejected a null optional dst pointer");
    writeBytes(inverseUtcAddress, zeroTimesec.data(), 8);
    writeBytes(inverseTimesecAddress, zeroTimesec.data(), 16);
    result = callInverse(kWinterUtc, inverseUtcAddress, inverseTimesecAddress,
        inverseDstAddress);
    Require(!result.threw && result.guestRax == 0,
        "inverse conversion failed with a null rsi reserved argument");

    const int64_t localSentinel = 0x0F1E2D3C4B5A6978LL;
    const std::array<uint8_t, 16> timesecSentinel = {
        0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
        0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F};
    const std::array<uint8_t, 8> tailSentinel = {
        0x10, 0x11, 0x12, 0x13, 0x10, 0x11, 0x12, 0x13};
    const auto resetSentinels = [&]() {
        writeBytes(localAddress, &localSentinel, sizeof(localSentinel));
        writeBytes(timesecAddress, timesecSentinel.data(), timesecSentinel.size());
        writeBytes(dstSecondsAddress, &localSentinel, sizeof(localSentinel));
        writeBytes(badTailAddress, timesecSentinel.data(), 8);
        writeBytes(badDstAddress, timesecSentinel.data(), 4);
    };
    const auto requireForwardUntouched = [&](const char* message) {
        int64_t localValue = 0;
        std::array<uint8_t, 16> timesecValue{};
        int64_t dstValue = 0;
        readBytes(localAddress, &localValue, sizeof(localValue));
        readBytes(timesecAddress, timesecValue.data(), timesecValue.size());
        readBytes(dstSecondsAddress, &dstValue, sizeof(dstValue));
        std::array<uint8_t, 8> tailValue{};
        readBytes(badTailAddress, tailValue.data(), tailValue.size());
        std::array<uint8_t, 4> dstTailValue{};
        readBytes(badDstAddress, dstTailValue.data(), dstTailValue.size());
        Require(localValue == localSentinel, std::string(message) + ": local");
        Require(timesecValue == timesecSentinel, std::string(message) + ": timesec");
        Require(dstValue == localSentinel, std::string(message) + ": dst");
        Require(tailValue == tailSentinel, std::string(message) + ": tail");
        Require(std::memcmp(dstTailValue.data(), timesecSentinel.data(), dstTailValue.size()) == 0,
            std::string(message) + ": dst tail");
    };

    resetSentinels();
    result = callForward(kWinterUtc, 0, timesecAddress, 0);
    expectError(result, Detail::kErrorEfault, "null local_time did not return EFAULT");
    requireForwardUntouched("null local_time wrote partial output");

    resetSentinels();
    result = callForward(kWinterUtc, localAddress, 0, 0);
    expectError(result, Detail::kErrorEfault, "null timesec did not return EFAULT");
    requireForwardUntouched("null timesec wrote partial output");

    resetSentinels();
    result = callForward(kWinterUtc, localAddress, badTailAddress, 0);
    expectError(result, Detail::kErrorEfault, "cross-page timesec did not return EFAULT");
    requireForwardUntouched("cross-page timesec wrote partial output");

    resetSentinels();
    result = callForward(kWinterUtc, localAddress, timesecAddress, badDstAddress);
    expectError(result, Detail::kErrorEfault, "bad optional dst pointer did not return EFAULT");
    requireForwardUntouched("bad optional dst pointer wrote partial output");

    resetSentinels();
    result = callForward(kWinterUtc, 0x900000u, timesecAddress, 0);
    expectError(result, Detail::kErrorEfault, "unmapped local_time did not return EFAULT");
    requireForwardUntouched("unmapped local_time wrote partial output");

    const int64_t inverseUtcSentinel = 0x7766554433221100LL;
    writeBytes(inverseUtcAddress, &inverseUtcSentinel, sizeof(inverseUtcSentinel));
    writeBytes(inverseTimesecAddress, timesecSentinel.data(), timesecSentinel.size());
    result = callInverse(kWinterUtc, 0, inverseTimesecAddress, inverseDstAddress);
    expectError(result, Detail::kErrorEfault, "inverse null utc pointer did not return EFAULT");
    std::array<uint8_t, 16> inverseTimesecValue{};
    readBytes(inverseTimesecAddress, inverseTimesecValue.data(), inverseTimesecValue.size());
    Require(inverseTimesecValue == timesecSentinel, "inverse null utc wrote partial output");

    writeBytes(inverseUtcAddress, &inverseUtcSentinel, sizeof(inverseUtcSentinel));
    result = callInverse(kWinterUtc, inverseUtcAddress, 0, inverseDstAddress);
    expectError(result, Detail::kErrorEfault, "inverse null timesec pointer did not return EFAULT");
    int64_t inverseUtcValue = 0;
    readBytes(inverseUtcAddress, &inverseUtcValue, sizeof(inverseUtcValue));
    Require(inverseUtcValue == inverseUtcSentinel, "inverse null timesec wrote partial output");
}

void TestGetModuleInfoFromAddr() {
    using namespace Libs::Kernel::RuntimeCompat;
    HLE::ModuleManager manager;
    Libs::Kernel::RuntimeCompat::Register(manager);
    HLE::ExportedFunction infoExport;
    Require(manager.TryGetExport("f7KBOafysXo", HLE::Generation::Gen5, infoExport),
        "sceKernelGetModuleInfoFromAddr was not registered");
    Require(infoExport.name == "sceKernelGetModuleInfoFromAddr",
        "module info export has an unexpected name");

    constexpr uint64_t kEbootBase = 0x800000000ull;
    constexpr uint64_t kEbootSize = 0x200000ull;
    constexpr uint64_t kLibcBase = 0x806000000ull;
    constexpr uint64_t kLibcSize = 0x400000ull;
    const auto makeImage = [](uint64_t base, uint64_t size) {
        std::vector<Core::Memory::VirtualMemoryRegion> regions;
        regions.emplace_back(base, size, 0, 0,
            Core::Loader::ProgramHeaderFlags::Read |
            Core::Loader::ProgramHeaderFlags::Execute);
        return std::make_shared<Core::Loader::SelfImage>(
            false, Core::Loader::ElfHeader{},
            std::vector<Core::Loader::ProgramHeader>{}, std::move(regions),
            std::unordered_map<uint64_t, std::string>{},
            std::unordered_map<std::string, uint64_t>{},
            std::vector<Core::Loader::ImportedSymbolRelocation>{},
            std::vector<uint64_t>{}, std::vector<uint64_t>{}, uint64_t{0}, base);
    };
    Core::Loader::ModuleRegistry::Instance().Reset();
    const int32_t libcHandle = Core::Loader::ModuleRegistry::Instance().RegisterModule(
        "C:/fake/sce_module/libc.prx", makeImage(kLibcBase, kLibcSize), false, true);
    const int32_t ebootHandle = Core::Loader::ModuleRegistry::Instance().RegisterModule(
        "C:/fake/eboot.bin", makeImage(kEbootBase, kEbootSize), true, false);
    Require(libcHandle != ebootHandle && libcHandle > 0 && ebootHandle > 0,
        "fake loader handles were not assigned");

    TestMemory memory;
    memory.Map(TestMemory::kBase, 0x1000, 0, nullptr, 0,
        Core::Loader::ProgramHeaderFlags::Read | Core::Loader::ProgramHeaderFlags::Write);
    HLE::CpuContext context(memory, HLE::Generation::Gen5);
    constexpr size_t kInfoSize = 0x1A8;
    const uint64_t infoAddress = TestMemory::kBase + 0x300;
    const auto invoke = [&](uint64_t address, uint64_t flags, uint64_t info) {
        context.SetReg(HLE::CpuRegister::Rdi, address);
        context.SetReg(HLE::CpuRegister::Rsi, flags);
        context.SetReg(HLE::CpuRegister::Rdx, info);
        return HLE::InvokeHleHandler(infoExport, context);
    };
    const auto fillInfo = [&](uint8_t value) {
        std::array<uint8_t, kInfoSize> bytes;
        bytes.fill(value);
        Require(memory.TryWrite(infoAddress, bytes.data(), bytes.size()),
            "could not seed module info buffer");
    };
    const auto readInfo = [&]() {
        std::array<uint8_t, kInfoSize> bytes{};
        Require(memory.TryRead(infoAddress, bytes.data(), bytes.size()),
            "could not read module info buffer");
        return bytes;
    };
    const auto isAllZero = [](const uint8_t* data, size_t begin, size_t end) {
        for (size_t i = begin; i < end; ++i) if (data[i] != 0) return false;
        return true;
    };
    const auto expectFailure = [&](uint64_t address, uint64_t flags, int32_t code,
                                   const char* message) {
        fillInfo(0xA5);
        const auto result = invoke(address, flags, infoAddress);
        Require(!result.threw && static_cast<int32_t>(result.guestRax) == code, message);
        const auto bytes = readInfo();
        Require(isAllZero(bytes.data(), 0, bytes.size()),
            "module info failure did not clear the struct");
    };
    const auto readU64 = [](const uint8_t* data, size_t offset) {
        uint64_t value = 0;
        std::memcpy(&value, data + offset, sizeof(value));
        return value;
    };
    const auto readU32 = [](const uint8_t* data, size_t offset) {
        uint32_t value = 0;
        std::memcpy(&value, data + offset, sizeof(value));
        return value;
    };
    const auto readI32 = [](const uint8_t* data, size_t offset) {
        int32_t value = 0;
        std::memcpy(&value, data + offset, sizeof(value));
        return value;
    };

    fillInfo(0xCC);
    auto result = invoke(kEbootBase + 0x1234, 1, infoAddress);
    Require(!result.threw && result.guestRax == 0, "eboot module info flags=1 failed");
    auto info = readInfo();
    Require(readU64(info.data(), 0) == kInfoSize, "module info st_size is not 0x1A8");
    const char expectedEbootName[] = "eboot.bin";
    Require(std::memcmp(info.data() + 0x08, expectedEbootName, sizeof(expectedEbootName)) == 0,
        "module info eboot name is wrong");
    Require(isAllZero(info.data(), 0x08 + sizeof(expectedEbootName), 0x108),
        "module info name bytes beyond the terminator were not zeroed");
    Require(readI32(info.data(), 0x108) == ebootHandle,
        "module info eboot id is not the loader handle");
    Require(isAllZero(info.data(), 0x10C, 0x160),
        "module info wrote invented extended fields");
    Require(readU64(info.data(), 0x160) == kEbootBase,
        "module info eboot base address is wrong");
    Require(readU32(info.data(), 0x168) == kEbootSize,
        "module info eboot size is wrong");
    Require(isAllZero(info.data(), 0x16C, 0x1A0),
        "module info segment 0 protection or extra segments were not zeroed");
    Require(readU32(info.data(), 0x1A0) == 1,
        "module info segment_count is not one");
    Require(isAllZero(info.data(), 0x1A4, kInfoSize),
        "module info trailing bytes were not zeroed");

    fillInfo(0xCC);
    result = invoke(kLibcBase + 0x2345, 1, infoAddress);
    Require(!result.threw && result.guestRax == 0, "libc module info flags=1 failed");
    info = readInfo();
    const char expectedLibcName[] = "libc.prx";
    Require(readU64(info.data(), 0) == kInfoSize &&
            std::memcmp(info.data() + 0x08, expectedLibcName, sizeof(expectedLibcName)) == 0,
        "libc module info header or name is wrong");
    Require(readI32(info.data(), 0x108) == libcHandle,
        "libc module info id is not the loader handle");
    Require(readU64(info.data(), 0x160) == kLibcBase &&
            readU32(info.data(), 0x168) == kLibcSize,
        "libc module info base or size is wrong");
    Require(isAllZero(info.data(), 0x10C, 0x160) &&
            isAllZero(info.data(), 0x16C, 0x1A0),
        "libc module info wrote extended fields");

    fillInfo(0xCC);
    result = invoke(kEbootBase + 0x1234, 2, infoAddress);
    Require(!result.threw && result.guestRax == 0,
        "eboot module info flags=2 should accept the main module");
    info = readInfo();
    Require(readI32(info.data(), 0x108) == ebootHandle,
        "flags=2 eboot id changed");

    expectFailure(kEbootBase, 0, Detail::kErrorEinval,
        "invalid flags=0 did not return EINVAL");
    expectFailure(kEbootBase, 3, Detail::kErrorEinval,
        "invalid flags=3 did not return EINVAL");
    expectFailure(kEbootBase, static_cast<uint64_t>(-1), Detail::kErrorEinval,
        "invalid flags=-1 did not return EINVAL");
    expectFailure(kLibcBase + 0x2345, 2, Detail::kErrorEsrch,
        "flags=2 did not refuse the system module libc with ESRCH");
    expectFailure(0x900000000ull, 1, Detail::kErrorEsrch,
        "unmapped address did not return ESRCH with flags=1");
    expectFailure(0x900000000ull, 2, Detail::kErrorEsrch,
        "unmapped address did not return ESRCH with flags=2");

    fillInfo(0xCC);
    result = invoke(kEbootBase + 0x1234, 1, 0);
    Require(!result.threw && static_cast<int32_t>(result.guestRax) == Detail::kErrorEfault,
        "null module info pointer did not return EFAULT");
    const auto untouchedInfo = readInfo();
    Require(untouchedInfo[0] == 0xCC && untouchedInfo[0x1A7] == 0xCC,
        "null module info pointer changed unrelated memory");

    const uint64_t badTailAddress = TestMemory::kBase + 0xFF8;
    const std::array<uint8_t, 8> tailSentinel = {1, 2, 3, 4, 5, 6, 7, 8};
    Require(memory.TryWrite(badTailAddress, tailSentinel.data(), tailSentinel.size()),
        "could not seed module info tail");
    result = invoke(kEbootBase + 0x1234, 1, badTailAddress);
    Require(!result.threw && static_cast<int32_t>(result.guestRax) == Detail::kErrorEfault,
        "cross-page module info pointer did not return EFAULT");
    std::array<uint8_t, 8> tailValue{};
    Require(memory.TryRead(badTailAddress, tailValue.data(), tailValue.size()) &&
            tailValue == tailSentinel,
        "cross-page module info pointer wrote partial output");

    Core::Loader::ModuleRegistry::Instance().Reset();
}

void TestKernelModuleInfoListMprotectDebug() {
    using namespace Libs::Kernel::RuntimeCompat;
    HLE::ModuleManager manager;
    Libs::Kernel::RuntimeCompat::Register(manager);
    HLE::ExportedFunction infoExport, listExport, protectExport, debugExport;
    Require(manager.TryGetExport("kUpgrXIrz7Q", HLE::Generation::Gen5, infoExport) &&
            infoExport.name == "sceKernelGetModuleInfo",
        "sceKernelGetModuleInfo was not registered");
    Require(manager.TryGetExport("IuxnUuXk6Bg", HLE::Generation::Gen5, listExport) &&
            listExport.name == "sceKernelGetModuleList",
        "sceKernelGetModuleList was not registered");
    Require(manager.TryGetExport("vSMAm3cxYTY", HLE::Generation::Gen5, protectExport) &&
            protectExport.name == "sceKernelMprotect",
        "sceKernelMprotect was not registered");
    Require(manager.TryGetExport("9JYNqN6jAKI", HLE::Generation::Gen5, debugExport) &&
            debugExport.name == "sceKernelDebugOutText",
        "sceKernelDebugOutText was not registered");

    constexpr uint64_t kEbootBase = 0x800000000ull;
    constexpr uint64_t kEbootSize = 0x200000ull;
    constexpr uint64_t kLibcBase = 0x806000000ull;
    constexpr uint64_t kLibcSize = 0x400000ull;
    const auto makeImage = [](uint64_t base, uint64_t size) {
        std::vector<Core::Memory::VirtualMemoryRegion> regions;
        regions.emplace_back(base, size, 0, 0,
            Core::Loader::ProgramHeaderFlags::Read |
            Core::Loader::ProgramHeaderFlags::Execute);
        return std::make_shared<Core::Loader::SelfImage>(
            false, Core::Loader::ElfHeader{},
            std::vector<Core::Loader::ProgramHeader>{}, std::move(regions),
            std::unordered_map<uint64_t, std::string>{},
            std::unordered_map<std::string, uint64_t>{},
            std::vector<Core::Loader::ImportedSymbolRelocation>{},
            std::vector<uint64_t>{}, std::vector<uint64_t>{}, uint64_t{0}, base);
    };
    Core::Loader::ModuleRegistry::Instance().Reset();
    const int32_t libcHandle = Core::Loader::ModuleRegistry::Instance().RegisterModule(
        "C:/fake/sce_module/libc.prx", makeImage(kLibcBase, kLibcSize), false, true);
    const int32_t ebootHandle = Core::Loader::ModuleRegistry::Instance().RegisterModule(
        "C:/fake/eboot.bin", makeImage(kEbootBase, kEbootSize), true, false);

    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    const auto rw = Core::Loader::ProgramHeaderFlags::Read |
        Core::Loader::ProgramHeaderFlags::Write;
    constexpr uint64_t scratch = 0x27000000;
    memory->Map(scratch, 0x8000, 0, nullptr, 0, rw);
    HLE::CpuContext context(*memory, HLE::Generation::Gen5);
    const auto invoke = [&](const HLE::ExportedFunction& function,
                            uint64_t rdi, uint64_t rsi, uint64_t rdx) {
        context.SetReg(HLE::CpuRegister::Rdi, rdi);
        context.SetReg(HLE::CpuRegister::Rsi, rsi);
        context.SetReg(HLE::CpuRegister::Rdx, rdx);
        const auto result = HLE::InvokeHleHandler(function, context);
        Require(!result.threw, "kernel export threw: " + function.name);
        return static_cast<int32_t>(result.guestRax);
    };
    const auto readU32 = [&](uint64_t address) {
        uint32_t value = 0;
        Require(memory->TryRead(address, reinterpret_cast<uint8_t*>(&value), sizeof(value)),
            "test value was not readable");
        return value;
    };
    const auto readI32 = [&](uint64_t address) {
        int32_t value = 0;
        Require(memory->TryRead(address, reinterpret_cast<uint8_t*>(&value), sizeof(value)),
            "test value was not readable");
        return value;
    };
    const auto readU64 = [&](uint64_t address) {
        uint64_t value = 0;
        Require(memory->TryRead(address, reinterpret_cast<uint8_t*>(&value), sizeof(value)),
            "test value was not readable");
        return value;
    };
    const auto writeBytes = [&](uint64_t address, const void* data, size_t size) {
        Require(memory->TryWrite(address, static_cast<const uint8_t*>(data), size),
            "test value was not writable");
    };

    constexpr uint64_t infoAddress = scratch + 0x300;
    constexpr size_t kInfoSize = 0x160;
    // sceKernelGetModuleInfo with a zero pre-filled size.
    {
        std::array<uint8_t, kInfoSize> seed;
        seed.fill(0xCC);
        const uint64_t zero = 0;
        std::memcpy(seed.data(), &zero, sizeof(zero));
        writeBytes(infoAddress, seed.data(), seed.size());
        Require(invoke(infoExport, static_cast<uint64_t>(ebootHandle), infoAddress, 0) == 0,
            "sceKernelGetModuleInfo eboot failed");
        std::array<uint8_t, kInfoSize> info{};
        Require(memory->TryRead(infoAddress, info.data(), info.size()),
            "module info buffer was not readable");
        Require(readU64(infoAddress) == kInfoSize, "by-handle module info st_size is not 0x160");
        const char expectedName[] = "eboot.bin";
        Require(std::memcmp(info.data() + 0x08, expectedName, sizeof(expectedName)) == 0,
            "by-handle module info eboot name is wrong");
        Require(readU64(infoAddress + 0x108) == kEbootBase,
            "by-handle module info eboot base is wrong");
        Require(readU32(infoAddress + 0x110) == kEbootSize,
            "by-handle module info eboot size is wrong");
        Require(readI32(infoAddress + 0x114) == 5,
            "by-handle module info segment protection is not read+execute");
        Require(readU32(infoAddress + 0x148) == 1,
            "by-handle module info segment count is not one");
        Require(info[0x08 + sizeof(expectedName)] == 0,
            "by-handle module info name was not terminated");
    }
    // Caller-prefilled size 0x160, libc handle.
    {
        const uint64_t size = kInfoSize;
        writeBytes(infoAddress, &size, sizeof(size));
        Require(invoke(infoExport, static_cast<uint64_t>(libcHandle), infoAddress, 0) == 0,
            "sceKernelGetModuleInfo libc failed");
        const char expectedName[] = "libc.prx";
        std::array<uint8_t, kInfoSize> info{};
        Require(memory->TryRead(infoAddress, info.data(), info.size()) &&
                std::memcmp(info.data() + 0x08, expectedName, sizeof(expectedName)) == 0,
            "by-handle module info libc name is wrong");
        Require(readU64(infoAddress) == kInfoSize &&
                readU64(infoAddress + 0x108) == kLibcBase &&
                readU32(infoAddress + 0x110) == kLibcSize,
            "by-handle module info libc base or size is wrong");
    }
    // Rejected caller size, unknown handle, null and unmapped buffers.
    {
        const uint64_t badSize = 0x100;
        writeBytes(infoAddress, &badSize, sizeof(badSize));
        Require(invoke(infoExport, static_cast<uint64_t>(ebootHandle), infoAddress, 0) ==
                Detail::kErrorEinval,
            "mismatched module info size did not return EINVAL");
        Require(readU64(infoAddress) == 0x100,
            "mismatched module info size changed the caller's size field");
    }
    Require(invoke(infoExport, 999, infoAddress, 0) == Detail::kErrorEsrch,
        "unknown module handle did not return ESRCH");
    Require(invoke(infoExport, static_cast<uint64_t>(ebootHandle), 0, 0) ==
            Detail::kErrorEinval,
        "null module info pointer did not return EINVAL");
    Require(invoke(infoExport, static_cast<uint64_t>(ebootHandle), 0x900000000ull, 0) ==
            Detail::kErrorEfault,
        "unmapped module info pointer did not return EFAULT");

    // sceKernelGetModuleList.
    constexpr uint64_t handlesAddress = scratch + 0x100;
    constexpr uint64_t countAddress = scratch + 0x180;
    {
        const uint64_t countSentinel = 0x5555555555555555ULL;
        writeBytes(countAddress, &countSentinel, sizeof(countSentinel));
        const int32_t handlesSeed[2] = {-1, -1};
        writeBytes(handlesAddress, handlesSeed, sizeof(handlesSeed));
        Require(invoke(listExport, handlesAddress, 8, countAddress) == 0,
            "sceKernelGetModuleList failed");
        Require(readU64(countAddress) == 2,
            "sceKernelGetModuleList count is not two");
        Require(readI32(handlesAddress) == libcHandle &&
                readI32(handlesAddress + 4) == ebootHandle,
            "sceKernelGetModuleList did not return handles in ascending order");
    }
    // More loaded modules than capacity: count and capacity handles are
    // written, then INVALID_ARGUMENT is returned.
    {
        const int32_t handlesSeed[2] = {-1, 0x0BADC0DE};
        writeBytes(handlesAddress, handlesSeed, sizeof(handlesSeed));
        const uint64_t countZero = 0;
        writeBytes(countAddress, &countZero, sizeof(countZero));
        Require(invoke(listExport, handlesAddress, 1, countAddress) == Detail::kErrorEinval,
            "sceKernelGetModuleList over capacity did not return EINVAL");
        Require(readU64(countAddress) == 2,
            "sceKernelGetModuleList over capacity did not write the total count");
        Require(readI32(handlesAddress) == libcHandle &&
                readI32(handlesAddress + 4) == 0x0BADC0DE,
            "sceKernelGetModuleList over capacity wrote beyond capacity");
    }
    Require(invoke(listExport, 0, 0, countAddress) == 0 && readU64(countAddress) == 2,
        "sceKernelGetModuleList count-only query failed");
    Require(invoke(listExport, handlesAddress, 8, 0) == Detail::kErrorEinval,
        "sceKernelGetModuleList null count pointer did not return EINVAL");
    Require(invoke(listExport, handlesAddress, 8, 0x900000000ull) == Detail::kErrorEfault,
        "sceKernelGetModuleList unmapped count pointer did not return EFAULT");

    // sceKernelDebugOutText before mprotect removes write access.
    constexpr uint64_t textAddress = scratch + 0x400;
    {
        const char text[] = "guest debug line\n";
        writeBytes(textAddress, text, sizeof(text));
        Require(invoke(debugExport, 7, textAddress, 0) == 0,
            "sceKernelDebugOutText failed");
        Require(invoke(debugExport, 7, 0, 0) == Detail::kErrorEinval,
            "sceKernelDebugOutText null string did not return EINVAL");
        Require(invoke(debugExport, 7, 0x900000000ull, 0) == Detail::kErrorEinval,
            "sceKernelDebugOutText unmapped string did not return EINVAL");
    }

    // sceKernelMprotect updates tracked and host protection and returns 0.
    const auto regionProtection = [&](uint64_t address) {
        for (const auto& region : memory->SnapshotRegions()) {
            if (address >= region.virtualAddress &&
                address - region.virtualAddress < region.memorySize) {
                return region.protection;
            }
        }
        return Core::Loader::ProgramHeaderFlags::None;
    };
    {
        Require(invoke(protectExport, scratch, 0x2000, 5) == 0,
            "sceKernelMprotect read+execute failed");
        const auto flags = regionProtection(scratch);
        Require((static_cast<uint32_t>(flags) & static_cast<uint32_t>(
                    Core::Loader::ProgramHeaderFlags::Write)) == 0 &&
                (static_cast<uint32_t>(flags) & static_cast<uint32_t>(
                    Core::Loader::ProgramHeaderFlags::Read)) != 0,
            "sceKernelMprotect did not remove write protection from the range");
        const uint8_t probe = 0x5A;
        Require(!memory->TryWrite(scratch, &probe, 1),
            "sceKernelMprotect left the range writable after read+execute");
        Require(invoke(protectExport, scratch, 0x2000, 3) == 0,
            "sceKernelMprotect read+write failed");
        const auto writable = regionProtection(scratch);
        Require((static_cast<uint32_t>(writable) & static_cast<uint32_t>(
                    Core::Loader::ProgramHeaderFlags::Write)) != 0,
            "sceKernelMprotect did not restore write protection");
        Require(memory->TryWrite(scratch, &probe, 1),
            "sceKernelMprotect did not restore host write access");
    }
    Require(invoke(protectExport, 0, 0x1000, 3) == Detail::kErrorEinval,
        "sceKernelMprotect null address did not return EINVAL");
    Require(invoke(protectExport, scratch, 0, 3) == Detail::kErrorEinval,
        "sceKernelMprotect zero length did not return EINVAL");
    Require(invoke(protectExport, scratch, 0x1000, 8) == Detail::kErrorEinval,
        "sceKernelMprotect invalid protection did not return EINVAL");
    Require(static_cast<uint32_t>(invoke(protectExport, 0x900000000ull, 0x1000, 3)) ==
            0x80020002u,
        "sceKernelMprotect unmapped range did not return the protect failure code");

    Core::Loader::ModuleRegistry::Instance().Reset();
}

void TestPsNidAndDynamicStubs() {
    using namespace Layra::HLE;
    // Known NID vectors, including names from the PPSA29344 dlsym log.
    Require(ComputePsNid("sceKernelDlsym") == "LwG8g3niqwA", "sceKernelDlsym NID mismatch");
    Require(ComputePsNid("sceKernelDebugOutText") == "9JYNqN6jAKI", "sceKernelDebugOutText NID mismatch");
    Require(ComputePsNid("sceKernelMprotect") == "vSMAm3cxYTY", "sceKernelMprotect NID mismatch");
    Require(ComputePsNid("sceKernelGetModuleInfo") == "kUpgrXIrz7Q", "sceKernelGetModuleInfo NID mismatch");
    Require(ComputePsNid("sceKernelGetModuleList") == "IuxnUuXk6Bg", "sceKernelGetModuleList NID mismatch");
    Require(ComputePsNid("sceKernelBatchMap") == "2SKEx6bSq-4", "sceKernelBatchMap NID mismatch");
    Require(ComputePsNid("sceKernelMapDirectMemory") == "L-Q3LEjIbgA", "sceKernelMapDirectMemory NID mismatch");
    Require(ComputePsNid("open") == "wuCroIGjt2g", "libc open NID mismatch");
    Require(ComputePsNid("stat") == "E6ao34wPw+U", "libc stat NID mismatch");

    auto& stubs = DynamicHleStubs::Instance();
    stubs.Reset();
    Require(DynamicHleStubs::InRange(DynamicHleStubs::kBaseAddress),
        "dynamic stub base is outside the trampoline aperture");
    Require(!DynamicHleStubs::InRange(DynamicHleStubs::kBaseAddress - 8),
        "address below the dynamic stub aperture was accepted");
    Require(!DynamicHleStubs::InRange(DynamicHleStubs::kBaseAddress +
            DynamicHleStubs::kMaxSlots * DynamicHleStubs::kSlotStride),
        "address past the dynamic stub aperture was accepted");
    const uint64_t slot = DynamicHleStubs::kBaseAddress + 3 * DynamicHleStubs::kSlotStride;
    std::string nid;
    Require(!stubs.TryGetNid(slot, nid), "unregistered dynamic stub slot resolved");
    Require(stubs.Register(slot, "9JYNqN6jAKI"), "dynamic stub slot did not register");
    Require(!stubs.Register(slot, "9JYNqN6jAKI"), "dynamic stub slot registered twice");
    Require(!stubs.Register(slot + 1, "9JYNqN6jAKI"), "unaligned dynamic stub slot registered");
    Require(!stubs.Register(0x1000, "9JYNqN6jAKI"), "out-of-range dynamic stub registered");
    Require(stubs.TryGetNid(slot, nid) && nid == "9JYNqN6jAKI",
        "dynamic stub slot did not resolve to its NID");
    Require(stubs.Size() == 1, "dynamic stub registry size is wrong");
    stubs.Reset();
    Require(!stubs.TryGetNid(slot, nid), "dynamic stub registry did not reset");
    Require(stubs.Size() == 0, "dynamic stub registry size did not reset");
}

class PthreadOnceTestScheduler final : public HLE::IGuestThreadScheduler {
public:
    std::mutex gate;
    std::condition_variable cv;
    bool started = false;
    bool release = false;
    std::atomic<int> initCalls{0};

    void RegisterGuestThreadContext(uint64_t, HLE::CpuContext*) override {}
    uint64_t AllocateThreadHandle() override { return 0; }
    uint64_t RegisterMainThread(HLE::CpuContext*) override { return 0; }
    bool TryStartThread(HLE::CpuContext&, const HLE::GuestThreadStartRequest&, std::string&) override {
        return false;
    }
    bool TryJoinThread(HLE::CpuContext&, uint64_t, uint64_t&, std::string&) override { return false; }
    bool TryRaiseGuestException(HLE::CpuContext&, uint64_t, uint64_t, int, std::string&) override {
        return false;
    }
    bool TryCallGuestFunction(HLE::CpuContext&, uint64_t, uint64_t, std::string&) override {
        ++initCalls;
        {
            std::lock_guard<std::mutex> lock(gate);
            started = true;
        }
        cv.notify_all();
        std::unique_lock<std::mutex> lock(gate);
        cv.wait(lock, [&] { return release; });
        return true;
    }
    void Pump(HLE::CpuContext&, const std::string&) override {}
    int WakeBlockedThreads(const std::string&, int) override { return 0; }
    std::vector<HLE::GuestThreadSnapshot> SnapshotThreads() override { return {}; }
};

class PthreadAttrTestScheduler final : public HLE::IGuestThreadScheduler {
public:
    std::map<uint64_t, std::pair<uint64_t, uint64_t>> stackBounds;

    void RegisterGuestThreadContext(uint64_t, HLE::CpuContext*) override {}
    uint64_t AllocateThreadHandle() override { return 0; }
    uint64_t RegisterMainThread(HLE::CpuContext*) override { return 0; }
    bool TryStartThread(HLE::CpuContext&, const HLE::GuestThreadStartRequest&, std::string&) override {
        return false;
    }
    bool TryJoinThread(HLE::CpuContext&, uint64_t, uint64_t&, std::string&) override { return false; }
    bool TryRaiseGuestException(HLE::CpuContext&, uint64_t, uint64_t, int, std::string&) override {
        return false;
    }
    void Pump(HLE::CpuContext&, const std::string&) override {}
    int WakeBlockedThreads(const std::string&, int) override { return 0; }
    std::vector<HLE::GuestThreadSnapshot> SnapshotThreads() override { return {}; }
    bool TryGetGuestThreadStackBounds(uint64_t threadHandle, uint64_t& outBase,
                                      uint64_t& outSize) override {
        const auto found = stackBounds.find(threadHandle);
        if (found == stackBounds.end()) {
            outBase = 0;
            outSize = 0;
            return false;
        }
        outBase = found->second.first;
        outSize = found->second.second;
        return true;
    }
};

void TestInitClusterHandlers() {
    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    HLE::ModuleManager manager;
    Libs::Kernel::KernelExports::RegisterExports(manager);
    Libs::Kernel::RuntimeCompat::Register(manager);
    Libs::LibcInternal::LibcInternalExports::RegisterExports(manager);
    Libs::Stubs::GameServiceStubs::RegisterExports(manager);
    Libs::Kernel::KernelExports::RegisterSysmoduleExportStubs(manager);
    HLE::CpuContext context(*memory, HLE::Generation::Gen5);
    constexpr uint64_t scratch = 0x21000000;
    const auto flags = Core::Loader::ProgramHeaderFlags::Read |
        Core::Loader::ProgramHeaderFlags::Write;
    memory->Map(scratch, 0x4000, 0, nullptr, 0, flags);
    const auto invoke = [&](const char* nid) {
        HLE::ExportedFunction function;
        Require(manager.TryGetExport(nid, HLE::Generation::Gen5, function),
            std::string("missing export ") + nid);
        const auto result = HLE::InvokeHleHandler(function, context);
        Require(!result.threw, std::string("export threw: ") + nid);
        return result.guestRax;
    };
    const auto errorValue = [](int32_t code) {
        return static_cast<uint64_t>(static_cast<int64_t>(code));
    };
    const auto writeU64 = [&](uint64_t address, uint64_t value) {
        Require(memory->TryWrite(address, reinterpret_cast<const uint8_t*>(&value), sizeof(value)),
            "guest u64 write failed");
    };
    const auto readU64 = [&](uint64_t address) {
        uint64_t value = 0;
        Require(memory->TryRead(address, reinterpret_cast<uint8_t*>(&value), sizeof(value)),
            "guest u64 read failed");
        return value;
    };
    const auto writeI32 = [&](uint64_t address, int32_t value) {
        Require(memory->TryWrite(address, reinterpret_cast<const uint8_t*>(&value), sizeof(value)),
            "guest i32 write failed");
    };
    const auto readU16 = [&](uint64_t address) {
        uint16_t value = 0;
        Require(memory->TryRead(address, reinterpret_cast<uint8_t*>(&value), sizeof(value)),
            "guest u16 read failed");
        return value;
    };
    const auto readU32 = [&](uint64_t address) {
        uint32_t value = 0;
        Require(memory->TryRead(address, reinterpret_cast<uint8_t*>(&value), sizeof(value)),
            "guest u32 read failed");
        return value;
    };
    const int32_t invalidArgument =
        static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    const int32_t memoryFault =
        static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    const int32_t notFound =
        static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    const int32_t sysmoduleInvalidValue = static_cast<int32_t>(0x805A1000u);

    // sceSysmoduleLoadModule: all 26 observed module IDs plus the two earlier
    // baseline IDs succeed, unknown Gen5 IDs succeed as synthetic stubs like
    // SharpEmu/KytyPS5, and known module exports exist as success stubs.
    for (uint64_t moduleId : {uint64_t{0x06}, uint64_t{0x07}, uint64_t{0x0b}, uint64_t{0x17},
                              uint64_t{0x19}, uint64_t{0x1a}, uint64_t{0x1b}, uint64_t{0x1c},
                              uint64_t{0x83}, uint64_t{0x88}, uint64_t{0x8e}, uint64_t{0x95},
                              uint64_t{0x96}, uint64_t{0x9d}, uint64_t{0xa0},
                              uint64_t{0xa3}, uint64_t{0xa4}, uint64_t{0xa5}, uint64_t{0xa6},
                              uint64_t{0xa8}, uint64_t{0xab}, uint64_t{0xac},
                              uint64_t{0xb4}, uint64_t{0xba}, uint64_t{0xcc},
                              uint64_t{0xcf}, uint64_t{0xe7}, uint64_t{0x100}, uint64_t{0x105},
                              uint64_t{0x10b}, uint64_t{0x10d}, uint64_t{0x10f},
                              uint64_t{0x110}, uint64_t{0x112}, uint64_t{0x113},
                              uint64_t{0x115}}) {
        context.SetReg(HLE::CpuRegister::Rdi, moduleId);
        Require(invoke("g8cM39EUZ6o") == 0,
            "sceSysmoduleLoadModule rejected a known module ID");
    }
    Require(Core::Loader::ModuleRegistry::Instance().IsSysmoduleLoaded(0x1a),
        "sceSysmoduleLoadModule did not mark libSceVoice (0x1a) loaded");
    bool sawVoiceName = false;
    for (const auto& entry : Layra::Logging::Log::Instance().Snapshot()) {
        if (entry.message.find("module_id=0x1a name=libSceVoice") != std::string::npos) {
            sawVoiceName = true;
            break;
        }
    }
    Require(sawVoiceName,
        "sceSysmoduleLoadModule did not log the module ID and name for 0x1a");
    // Explicit newly added ID: 277 (0x115) libSceNpCppWebApi; acceptance is
    // tracked here while real PRX loading stays deferred.
    context.SetReg(HLE::CpuRegister::Rdi, 277);
    Require(invoke("g8cM39EUZ6o") == 0,
        "sceSysmoduleLoadModule rejected newly added ID 277");
    // Explicit newly accepted ID 11 (0x0b) libSceNgs2 (PPSA07837).
    context.SetReg(HLE::CpuRegister::Rdi, 0x0b);
    Require(invoke("g8cM39EUZ6o") == 0,
        "sceSysmoduleLoadModule rejected libSceNgs2 (0x0b)");
    // Explicit newly accepted ID 7 (0x07) libSceUlt (WILD HEARTS).
    context.SetReg(HLE::CpuRegister::Rdi, 0x07);
    Require(invoke("g8cM39EUZ6o") == 0,
        "sceSysmoduleLoadModule rejected libSceUlt (0x07)");
    // Wild Hearts (PPSA07837) loads module ID 0x132, which is not in the
    // PS4-era public table. SharpEmu and KytyPS5 accept unknown PS5 IDs as
    // synthetic stubs instead of failing and letting the title abort.
    context.SetReg(HLE::CpuRegister::Rdi, 0x132);
    Require(invoke("g8cM39EUZ6o") == 0,
        "sceSysmoduleLoadModule rejected PPSA07837 module ID 0x132");
    Require(Core::Loader::ModuleRegistry::Instance().IsSysmoduleLoaded(0x132),
        "sceSysmoduleLoadModule did not mark module 0x132 loaded");
    context.SetReg(HLE::CpuRegister::Rdi, 0x1234);
    Require(invoke("g8cM39EUZ6o") == 0,
        "sceSysmoduleLoadModule did not accept an unknown Gen5 module ID");
    Require(Core::Loader::ModuleRegistry::Instance().IsSysmoduleLoaded(0x1234),
        "sceSysmoduleLoadModule did not mark an unknown Gen5 module loaded");
    // sceSysmoduleLoadModuleInternal (39iV5E1HoCk): AnyPS5 libSceSysmodule
    // Export.cpp returns SCE_SYSMODULE_ERROR_INVALID_VALUE for an empty index,
    // accepts internal bit-31 IDs and known public IDs, and rejects others.
    // Index 0x1f is libSceRegMgr, which libSceAgc loads during startup.
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("39iV5E1HoCk") == errorValue(sysmoduleInvalidValue),
        "sceSysmoduleLoadModuleInternal accepted an empty module ID");
    context.SetReg(HLE::CpuRegister::Rdi, 0x8000001f);
    Require(invoke("39iV5E1HoCk") == 0,
        "sceSysmoduleLoadModuleInternal rejected libSceRegMgr (0x8000001f)");
    context.SetReg(HLE::CpuRegister::Rdi, 0x80000022);
    Require(invoke("39iV5E1HoCk") == 0,
        "sceSysmoduleLoadModuleInternal rejected libSceVideoOut (0x80000022)");
    context.SetReg(HLE::CpuRegister::Rdi, 0x80001234);
    Require(invoke("39iV5E1HoCk") == errorValue(notFound),
        "sceSysmoduleLoadModuleInternal accepted an unknown internal module ID");
    context.SetReg(HLE::CpuRegister::Rdi, 0x83);
    Require(invoke("39iV5E1HoCk") == 0,
        "sceSysmoduleLoadModuleInternal rejected a known public module ID");
    context.SetReg(HLE::CpuRegister::Rdi, 0x1234);
    Require(invoke("39iV5E1HoCk") == errorValue(notFound),
        "sceSysmoduleLoadModuleInternal did not return NOT_FOUND for an unknown module ID");
    HLE::ExportedFunction stub;
    Require(manager.TryGetExport("ts6GlZOKRrE", HLE::Generation::Gen5, stub) &&
            manager.TryGetExport("6bwFkosYRQg", HLE::Generation::Gen5, stub) &&
            manager.TryGetExport("kFhuwHrIUqs", HLE::Generation::Gen5, stub),
        "known sysmodule export stubs were not registered");
    Require(invoke("ts6GlZOKRrE") == 0, "known sysmodule export stub did not return 0");

    // sceSysmoduleUnloadModule (eR2bZFAAU0Q): shadPS4 returns 0x805A1000 for
    // id 0 and unknown ids, 0 and clears the table entry for a loaded module,
    // and 0x805A1001 (UNLOADED) for a known module that is not loaded.
    const int32_t sysmoduleUnloaded = static_cast<int32_t>(0x805A1001u);
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("eR2bZFAAU0Q") == errorValue(sysmoduleInvalidValue),
        "sceSysmoduleUnloadModule accepted id 0");
    context.SetReg(HLE::CpuRegister::Rdi, 0x4321);
    Require(invoke("eR2bZFAAU0Q") == errorValue(sysmoduleInvalidValue),
        "sceSysmoduleUnloadModule did not return INVALID_VALUE for an unknown id");
    Require(Core::Loader::ModuleRegistry::Instance().IsSysmoduleLoaded(0x83),
        "sceSysmoduleLoadModule did not mark module 0x83 loaded");
    context.SetReg(HLE::CpuRegister::Rdi, 0x83);
    Require(invoke("eR2bZFAAU0Q") == 0,
        "sceSysmoduleUnloadModule did not return 0 for a loaded module");
    Require(!Core::Loader::ModuleRegistry::Instance().IsSysmoduleLoaded(0x83),
        "sceSysmoduleUnloadModule did not clear the loaded module entry");
    Require(invoke("eR2bZFAAU0Q") == errorValue(sysmoduleUnloaded),
        "sceSysmoduleUnloadModule did not return UNLOADED for a known unloaded module");

    // scePthreadCondattrInit / Destroy: shadPS4 stores a pointer to an 8-byte
    // struct {int c_pshared; u32 c_clockid}; default is pshared 0 and clock 0
    // (Realtime). Destroy returns POSIX_EINVAL (22) for a null pointer or a
    // null stored pointer and clears *attr on success.
    const uint64_t posixEinval = 22;
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("m5-2bsNfv7s") == errorValue(invalidArgument),
        "scePthreadCondattrInit accepted a null pointer");
    const uint64_t condAttrAddress = scratch + 0x180;
    writeU64(condAttrAddress, 0);
    context.SetReg(HLE::CpuRegister::Rdi, condAttrAddress);
    Require(invoke("m5-2bsNfv7s") == 0, "scePthreadCondattrInit failed");
    const uint64_t condAttrPointer = readU64(condAttrAddress);
    Require(condAttrPointer != 0 && condAttrPointer != 1,
        "scePthreadCondattrInit did not write a struct pointer");
    Require(readU64(condAttrPointer) == 0,
        "scePthreadCondattrInit did not write pshared 0 / clock Realtime 0");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("waPcxYiR3WA") == posixEinval,
        "scePthreadCondattrDestroy did not return EINVAL for a null pointer");
    const uint64_t emptyCondAttr = scratch + 0x188;
    writeU64(emptyCondAttr, 0);
    context.SetReg(HLE::CpuRegister::Rdi, emptyCondAttr);
    Require(invoke("waPcxYiR3WA") == posixEinval && readU64(emptyCondAttr) == 0,
        "scePthreadCondattrDestroy did not return EINVAL for a null stored pointer");
    context.SetReg(HLE::CpuRegister::Rdi, condAttrAddress);
    Require(invoke("waPcxYiR3WA") == 0 && readU64(condAttrAddress) == 0,
        "scePthreadCondattrDestroy did not clear the stored pointer");
    Require(invoke("waPcxYiR3WA") == posixEinval,
        "scePthreadCondattrDestroy accepted an already cleared pointer");

    // scePthreadOnce: control states follow shadPS4/KytyPS5
    // (0 NeverDone, 1 Done, 2 InProgress, 3 Wait) in a 16-byte block with the
    // state at +0 and the mutex pointer at +8. Null arguments are invalid; a
    // new block whose init routine cannot run fails with TRY_AGAIN and leaves
    // state at 0.
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, scratch + 0x1000);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    Require(invoke("14bOACANTBo") == errorValue(invalidArgument),
        "scePthreadOnce accepted a null control block");
    const uint64_t onceControl = scratch + 0x1C0;
    writeI32(onceControl, 0);
    writeI32(onceControl + 4, 0x5A5A5A5A);
    const uint64_t onceMutexSentinel = 0x1122334455667788ULL;
    writeU64(onceControl + 8, onceMutexSentinel);
    context.SetReg(HLE::CpuRegister::Rdi, onceControl);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke("14bOACANTBo") == errorValue(invalidArgument),
        "scePthreadOnce accepted a null init routine");
    context.SetReg(HLE::CpuRegister::Rdi, onceControl);
    context.SetReg(HLE::CpuRegister::Rsi, 0x1000);
    Require(invoke("14bOACANTBo") == errorValue(static_cast<int32_t>(0x80020023u)),
        "scePthreadOnce without a runnable init routine did not return TRY_AGAIN");
    Require(readU32(onceControl) == 0 && readU32(onceControl + 4) == 0x5A5A5A5A &&
            readU64(onceControl + 8) == onceMutexSentinel,
        "failed scePthreadOnce changed the control block or mutex pointer");
    // A state outside 0..3 returns POSIX_EINVAL (22), as in shadPS4 and KytyPS5.
    writeI32(onceControl, 4);
    context.SetReg(HLE::CpuRegister::Rdi, onceControl);
    context.SetReg(HLE::CpuRegister::Rsi, 0x1000);
    Require(invoke("14bOACANTBo") == posixEinval,
        "scePthreadOnce did not return EINVAL for an invalid control state");
    // A Done block returns 0 on a second call without running the initializer
    // (no scheduler is installed here, so running 0x1000 would fail).
    writeI32(onceControl, 1);
    context.SetReg(HLE::CpuRegister::Rdi, onceControl);
    context.SetReg(HLE::CpuRegister::Rsi, 0x1000);
    Require(invoke("14bOACANTBo") == 0 && readU32(onceControl) == 1,
        "scePthreadOnce did not return 0 for a Done control block");
    // Concurrent caller: the owner publishes InProgress (2), a waiter publishes
    // Wait (3), and both return 0 after the owner stores Done (1).
    {
        auto scheduler = std::make_shared<PthreadOnceTestScheduler>();
        const auto previousScheduler = HLE::GuestThreadExecution::GetScheduler();
        struct SchedulerRestore {
            std::shared_ptr<HLE::IGuestThreadScheduler> previous;
            ~SchedulerRestore() { HLE::GuestThreadExecution::SetScheduler(previous); }
        } restore{previousScheduler};
        HLE::GuestThreadExecution::SetScheduler(scheduler);
        const uint64_t waitControl = scratch + 0x1E0;
        writeI32(waitControl, 0);
        writeI32(waitControl + 4, 0x5A5A5A5A);
        writeU64(waitControl + 8, onceMutexSentinel);
        HLE::ExportedFunction onceFunction;
        Require(manager.TryGetExport("14bOACANTBo", HLE::Generation::Gen5, onceFunction),
            "missing export 14bOACANTBo");
        HLE::CpuContext ownerContext(*memory, HLE::Generation::Gen5);
        HLE::CpuContext waiterContext(*memory, HLE::Generation::Gen5);
        uint64_t ownerResult = 0xFFFFFFFFFFFFFFFFULL;
        bool ownerThrew = true;
        std::thread ownerThread([&] {
            ownerContext.SetReg(HLE::CpuRegister::Rdi, waitControl);
            ownerContext.SetReg(HLE::CpuRegister::Rsi, 0x2000);
            ownerContext.SetReg(HLE::CpuRegister::Rdx, 0);
            const auto result = HLE::InvokeHleHandler(onceFunction, ownerContext);
            ownerThrew = result.threw;
            ownerResult = result.guestRax;
        });
        {
            std::unique_lock<std::mutex> lock(scheduler->gate);
            scheduler->cv.wait_for(lock, std::chrono::seconds(5),
                [&] { return scheduler->started; });
        }
        Require(scheduler->started && readU32(waitControl) == 2,
            "scePthreadOnce owner did not publish InProgress (2)");
        std::atomic<bool> sawWait{false};
        std::thread releaser([&] {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (std::chrono::steady_clock::now() < deadline) {
                uint32_t state = 0;
                if (memory->TryRead(waitControl, reinterpret_cast<uint8_t*>(&state),
                        sizeof(state)) && state == 3) {
                    sawWait = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            {
                std::lock_guard<std::mutex> lock(scheduler->gate);
                scheduler->release = true;
            }
            scheduler->cv.notify_all();
        });
        waiterContext.SetReg(HLE::CpuRegister::Rdi, waitControl);
        waiterContext.SetReg(HLE::CpuRegister::Rsi, 0x2000);
        waiterContext.SetReg(HLE::CpuRegister::Rdx, 0);
        const auto waiterResult = HLE::InvokeHleHandler(onceFunction, waiterContext);
        releaser.join();
        ownerThread.join();
        Require(!ownerThrew && !waiterResult.threw,
            "concurrent scePthreadOnce handlers threw");
        Require(sawWait.load(),
            "concurrent scePthreadOnce caller did not publish Wait (3)");
        Require(ownerResult == 0 && waiterResult.guestRax == 0,
            "concurrent scePthreadOnce calls did not both return 0");
        Require(readU32(waitControl) == 1 && readU32(waitControl + 4) == 0x5A5A5A5A &&
                readU64(waitControl + 8) == onceMutexSentinel,
            "scePthreadOnce did not finish in Done (1) or touched the mutex pointer");
        Require(scheduler->initCalls.load() == 1,
            "scePthreadOnce ran the initializer more than once");
        context.SetReg(HLE::CpuRegister::Rdi, waitControl);
        context.SetReg(HLE::CpuRegister::Rsi, 0x2000);
        context.SetReg(HLE::CpuRegister::Rdx, 0);
        Require(invoke("14bOACANTBo") == 0 && scheduler->initCalls.load() == 1 &&
                readU32(waitControl) == 1,
            "scePthreadOnce reran the initializer for a Done control block");
    }

    // sceNpGetState: state pointer required; offline profile reports state 1.
    context.SetReg(HLE::CpuRegister::Rdi, 1);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke("eQH7nWPcAgc") == errorValue(static_cast<int32_t>(0x80550003u)),
        "sceNpGetState accepted a null state pointer");
    context.SetReg(HLE::CpuRegister::Rsi, scratch + 0x200);
    Require(invoke("eQH7nWPcAgc") == 0 && readU32(scratch + 0x200) == 1,
        "sceNpGetState did not write state 1");

    // sceNpGetAccountCountryA: signed-out offline shape zeros the country code.
    writeU64(scratch + 0x204, 0xFFFFFFFFFFFFFFFFULL);
    context.SetReg(HLE::CpuRegister::Rdi, 1);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke("JT+t00a3TxA") == errorValue(static_cast<int32_t>(0x80550003u)),
        "sceNpGetAccountCountryA accepted a null country pointer");
    context.SetReg(HLE::CpuRegister::Rsi, scratch + 0x204);
    Require(invoke("JT+t00a3TxA") == errorValue(static_cast<int32_t>(0x80550006u)),
        "sceNpGetAccountCountryA did not return SIGNED_OUT");
    Require(readU32(scratch + 0x204) == 0,
        "sceNpGetAccountCountryA did not zero the country code");

    // sceAudioOut2Initialize: accepts any argument and returns 0.
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("g2tViFIohHE") == 0, "sceAudioOut2Initialize(null) failed");
    context.SetReg(HLE::CpuRegister::Rdi, scratch + 0x100);
    Require(invoke("g2tViFIohHE") == 0, "sceAudioOut2Initialize(non-null) failed");

    // sceAjmInitialize (Gen5): nonzero reserved value is allowed; context ids
    // increase; a null output pointer returns 0x806A0001.
    const int32_t ajmError = static_cast<int32_t>(0x806A0001u);
    context.SetReg(HLE::CpuRegister::Rdi, 0x0000000300000000ULL);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke("dl+4eHSzUu4") == errorValue(ajmError),
        "sceAjmInitialize accepted a null output pointer");
    context.SetReg(HLE::CpuRegister::Rsi, scratch + 0x208);
    writeI32(scratch + 0x208, 0x7FFFFFFF);
    Require(invoke("dl+4eHSzUu4") == 0,
        "sceAjmInitialize failed for Gen5 nonzero reserved");
    const uint32_t firstAjmId = readU32(scratch + 0x208);
    Require(invoke("dl+4eHSzUu4") == 0 && readU32(scratch + 0x208) == firstAjmId + 1,
        "sceAjmInitialize did not hand out increasing context ids");

    // sceAjmModuleRegister / ModuleUnregister / Finalize (Kyty shapes, with
    // the exact codec calls seen in the PPSA03130 log).
    const int32_t ajmInvalidContext = static_cast<int32_t>(0x80930002u);
    const int32_t ajmInvalidParameter = static_cast<int32_t>(0x80930005u);
    const int32_t ajmCodecNotSupported = static_cast<int32_t>(0x80930008u);
    context.SetReg(HLE::CpuRegister::Rdi, firstAjmId + 100);
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    Require(invoke("Q3dyFuwGn64") == errorValue(ajmInvalidContext),
        "sceAjmModuleRegister accepted an unknown context");
    context.SetReg(HLE::CpuRegister::Rdi, firstAjmId);
    context.SetReg(HLE::CpuRegister::Rsi, 7);
    Require(invoke("Q3dyFuwGn64") == errorValue(ajmInvalidParameter),
        "sceAjmModuleRegister accepted an invalid codec id");
    context.SetReg(HLE::CpuRegister::Rsi, 3);
    Require(invoke("Q3dyFuwGn64") == errorValue(ajmCodecNotSupported),
        "sceAjmModuleRegister accepted an unsupported codec");
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    Require(invoke("Q3dyFuwGn64") == 0,
        "sceAjmModuleRegister failed for AT9 codec 1");
    context.SetReg(HLE::CpuRegister::Rsi, 0x18);
    Require(invoke("Wi7DtlLV+KI") == 0,
        "sceAjmModuleUnregister failed for codec 0x18");
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    Require(invoke("Wi7DtlLV+KI") == 0,
        "sceAjmModuleUnregister failed for codec 1");
    context.SetReg(HLE::CpuRegister::Rdi, firstAjmId);
    Require(invoke("MHur6qCsUus") == 0,
        "sceAjmFinalize failed for a live context");
    context.SetReg(HLE::CpuRegister::Rdi, firstAjmId);
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    Require(invoke("Q3dyFuwGn64") == errorValue(ajmInvalidContext),
        "sceAjmModuleRegister accepted a finalized context");

    // sceAjmBatchInitialize (MmpF1XsQiHw, SharpEmu shape): the 40-byte info
    // block holds buffer at +0, offset 0 at +8, size at +16, and two zeros.
    const uint64_t batchInfo = scratch + 0xB00;
    const uint64_t batchBuffer = scratch + 0x1000;
    for (uint64_t offset = 0; offset < 40; offset += 8)
        writeU64(batchInfo + offset, 0xAAAAAAAAAAAAAAAAULL);
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, 0x708);
    context.SetReg(HLE::CpuRegister::Rdx, batchInfo);
    Require(invoke("MmpF1XsQiHw") == errorValue(ajmInvalidParameter),
        "sceAjmBatchInitialize accepted a null buffer");
    context.SetReg(HLE::CpuRegister::Rdi, batchBuffer);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    Require(invoke("MmpF1XsQiHw") == errorValue(ajmInvalidParameter),
        "sceAjmBatchInitialize accepted a null info pointer");
    Require(readU64(batchInfo) == 0xAAAAAAAAAAAAAAAAULL,
        "sceAjmBatchInitialize wrote info for a null buffer");
    context.SetReg(HLE::CpuRegister::Rdi, batchBuffer);
    context.SetReg(HLE::CpuRegister::Rsi, 0x708);
    context.SetReg(HLE::CpuRegister::Rdx, batchInfo);
    Require(invoke("MmpF1XsQiHw") == 0, "sceAjmBatchInitialize failed");
    Require(readU64(batchInfo + 0x00) == batchBuffer,
        "sceAjmBatchInitialize buffer field was wrong");
    Require(readU64(batchInfo + 0x08) == 0,
        "sceAjmBatchInitialize did not zero the offset field");
    Require(readU64(batchInfo + 0x10) == 0x708,
        "sceAjmBatchInitialize size field was wrong");
    Require(readU64(batchInfo + 0x18) == 0 && readU64(batchInfo + 0x20) == 0,
        "sceAjmBatchInitialize did not zero the last-job fields");

    // Ampr command buffer constructors and SetBuffer (SharpEmu shapes).
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("8aI7R7WaOlc") == 0,
        "sceAmprCommandBufferConstructor(null) failed");
    const uint64_t amprBuffer = scratch + 0x240;
    writeU64(amprBuffer, 0xAAAAAAAAAAAAAAAAULL);
    writeU64(amprBuffer + 0x10, 0xBBBBBBBBBBBBBBBBULL);
    context.SetReg(HLE::CpuRegister::Rdi, amprBuffer);
    Require(invoke("8aI7R7WaOlc") == 0, "sceAmprCommandBufferConstructor failed");
    Require(readU64(amprBuffer) == 0 && readU64(amprBuffer + 0x10) == 0,
        "sceAmprCommandBufferConstructor did not clear the 24-byte header");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("a8uLzYY--tM") == 0,
        "sceAmprAprCommandBufferConstructor(null) failed");
    const uint64_t aprBuffer = scratch + 0x280;
    writeU64(aprBuffer + 0x18, 0x1111111111111111ULL);
    writeU64(aprBuffer + 0x20, 0x2222222222222222ULL);
    context.SetReg(HLE::CpuRegister::Rdi, aprBuffer);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    Require(invoke("a8uLzYY--tM") == aprBuffer,
        "sceAmprAprCommandBufferConstructor did not return the command buffer in RAX");
    Require(readU64(aprBuffer + 0x18) == 0 && readU64(aprBuffer + 0x20) == 0,
        "sceAmprAprCommandBufferConstructor did not zero the reserved slots");
    const uint64_t amprSet = scratch + 0x300;
    const uint64_t amprData = scratch + 0x800;
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, amprData);
    context.SetReg(HLE::CpuRegister::Rdx, 0x1000);
    Require(invoke("N-FSPA4S3nI") == errorValue(invalidArgument),
        "sceAmprCommandBufferSetBuffer accepted a null command buffer");
    writeU64(amprSet + 0x10, 0);
    context.SetReg(HLE::CpuRegister::Rdi, amprSet);
    context.SetReg(HLE::CpuRegister::Rsi, amprData);
    context.SetReg(HLE::CpuRegister::Rdx, 0x1000);
    Require(invoke("N-FSPA4S3nI") == 0, "sceAmprCommandBufferSetBuffer failed");
    Require(readU32(amprSet + 0x0C) == 0x1000 && readU64(amprSet + 0x10) == amprData &&
            readU32(amprSet + 0x04) == 0 && readU32(amprSet + 0x08) == 0,
        "sceAmprCommandBufferSetBuffer wrote the wrong command buffer fields");
    Require(invoke("N-FSPA4S3nI") == errorValue(static_cast<int32_t>(0x80020010u)),
        "sceAmprCommandBufferSetBuffer did not return EBUSY for a second buffer");

    // sceKernelLoadStartModule: shadPS4 error shapes. Null path EFAULT
    // (0x8002000E); flags, options or empty path EINVAL (0x80020016); path
    // length >= 0x400 ENAMETOOLONG (0x8002003F). Existing modules return their
    // handle and pRes is untouched because no initializer runs. Dynamic loading
    // stays deferred, so a missing module is NOT_FOUND and pRes is untouched.
    const int32_t kernelEfault = static_cast<int32_t>(0x8002000Eu);
    const int32_t kernelEinval = static_cast<int32_t>(0x80020016u);
    const int32_t kernelEnameTooLong = static_cast<int32_t>(0x8002003Fu);
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rcx, 0);
    context.SetReg(HLE::CpuRegister::R8, 0);
    context.SetReg(HLE::CpuRegister::R9, 0);
    Require(invoke("wzvqT4UqKX8") == errorValue(kernelEfault),
        "sceKernelLoadStartModule did not return EFAULT for a null path");
    const uint64_t modulePath = scratch + 0x320;
    const char missingPath[] = "libmissing.so";
    Require(memory->TryWrite(modulePath, reinterpret_cast<const uint8_t*>(missingPath),
                sizeof(missingPath)), "could not write the module path fixture");
    context.SetReg(HLE::CpuRegister::Rdi, modulePath);
    context.SetReg(HLE::CpuRegister::R9, 0);
    context.SetReg(HLE::CpuRegister::Rcx, 1);
    Require(invoke("wzvqT4UqKX8") == errorValue(kernelEinval),
        "sceKernelLoadStartModule did not return EINVAL for nonzero flags");
    context.SetReg(HLE::CpuRegister::Rcx, 0);
    context.SetReg(HLE::CpuRegister::R8, scratch + 0x700);
    Require(invoke("wzvqT4UqKX8") == errorValue(kernelEinval),
        "sceKernelLoadStartModule did not return EINVAL for non-null options");
    context.SetReg(HLE::CpuRegister::R8, 0);
    const uint64_t emptyPath = scratch + 0x360;
    Require(memory->TryWrite(emptyPath, reinterpret_cast<const uint8_t*>(""), 1),
        "could not write the empty path fixture");
    context.SetReg(HLE::CpuRegister::Rdi, emptyPath);
    Require(invoke("wzvqT4UqKX8") == errorValue(kernelEinval),
        "sceKernelLoadStartModule did not return EINVAL for an empty path");
    const uint64_t longPath = scratch + 0x3000;
    {
        std::array<uint8_t, 0x401> longName{};
        longName.fill(static_cast<uint8_t>('A'));
        Require(memory->TryWrite(longPath, longName.data(), longName.size()),
            "could not write the long path fixture");
    }
    context.SetReg(HLE::CpuRegister::Rdi, longPath);
    Require(invoke("wzvqT4UqKX8") == errorValue(kernelEnameTooLong),
        "sceKernelLoadStartModule did not return ENAMETOOLONG for a 0x400 path");
    writeI32(scratch + 0x3F0, -1);
    context.SetReg(HLE::CpuRegister::Rdi, modulePath);
    context.SetReg(HLE::CpuRegister::R9, scratch + 0x3F0);
    Require(invoke("wzvqT4UqKX8") == errorValue(notFound),
        "sceKernelLoadStartModule did not return NOT_FOUND for a missing module");
    Require(readU32(scratch + 0x3F0) == 0xFFFFFFFFu,
        "sceKernelLoadStartModule wrote pRes without running an initializer");
    const int32_t fakeHandle = Core::Loader::ModuleRegistry::Instance().RegisterModule(
        "libfake.so", nullptr, false);
    Require(fakeHandle > 0, "could not seed the module registry fixture");
    const uint64_t fakePath = scratch + 0x340;
    const char fakeName[] = "libfake.so";
    Require(memory->TryWrite(fakePath, reinterpret_cast<const uint8_t*>(fakeName), sizeof(fakeName)),
        "could not write the loaded module path fixture");
    writeI32(scratch + 0x3F0, 0x12345678);
    context.SetReg(HLE::CpuRegister::Rdi, fakePath);
    context.SetReg(HLE::CpuRegister::R9, scratch + 0x3F0);
    Require(invoke("wzvqT4UqKX8") == static_cast<uint64_t>(static_cast<int64_t>(fakeHandle)),
        "sceKernelLoadStartModule did not return the loaded module handle");
    Require(readU32(scratch + 0x3F0) == 0x12345678u,
        "sceKernelLoadStartModule wrote pRes for an already-started module");
    Core::Loader::ModuleRegistry::Instance().Reset();

    // SaveDataInitialize3 / UserServiceInitialize / NpGameIntentInitialize:
    // references accept null or non-null parameters and return 0.
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("TywrFKCoLGY") == 0, "SaveDataInitialize3(null) failed");
    context.SetReg(HLE::CpuRegister::Rdi, scratch + 0x100);
    Require(invoke("TywrFKCoLGY") == 0, "SaveDataInitialize3(non-null) failed");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("j3YMu1MVNNo") == 0, "UserServiceInitialize(null) failed");
    context.SetReg(HLE::CpuRegister::Rdi, scratch + 0x100);
    Require(invoke("j3YMu1MVNNo") == 0, "UserServiceInitialize(non-null) failed");
    writeU64(scratch + 0x100, 0x28);
    context.SetReg(HLE::CpuRegister::Rdi, scratch + 0x100);
    Require(invoke("m87BHxt-H60") == 0, "NpGameIntentInitialize(init_param) failed");

    // sceUltInitialize (libSceUlt): SharpEmu and KytyPS5 ignore the argument
    // registers and return 0; Wild Hearts calls it with rdi=1, rsi=pointer.
    context.SetReg(HLE::CpuRegister::Rdi, 1);
    context.SetReg(HLE::CpuRegister::Rsi, scratch + 0x100);
    Require(invoke("hZIg1EWGsHM") == 0, "sceUltInitialize failed");
    Require(invoke("hZIg1EWGsHM") == 0, "sceUltInitialize was not repeatable");

    // sceRtcGetCurrentTick: Kyty and SharpEmu write UTC microseconds since
    // 0001-01-01; null returns 0x80B50002 and an unmapped pointer faults.
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("18B2NS1y9UU") == errorValue(static_cast<int32_t>(0x80B50002u)),
        "sceRtcGetCurrentTick(null) did not return INVALID_POINTER");
    writeU64(scratch + 0x180, 0);
    context.SetReg(HLE::CpuRegister::Rdi, scratch + 0x180);
    Require(invoke("18B2NS1y9UU") == 0, "sceRtcGetCurrentTick failed");
    constexpr uint64_t kRtcEpochTicks = 0xDCBFFEFF2BC000ULL;
    const uint64_t rtcTick = readU64(scratch + 0x180);
    Require(rtcTick > kRtcEpochTicks + 1700000000ULL * 1000000ULL &&
            rtcTick < kRtcEpochTicks + 2000000000ULL * 1000000ULL,
        "sceRtcGetCurrentTick did not write UTC microseconds since 0001-01-01");
    context.SetReg(HLE::CpuRegister::Rdi, scratch + 0x8000);
    Require(invoke("18B2NS1y9UU") == errorValue(memoryFault),
        "sceRtcGetCurrentTick did not return memory fault for an unmapped pointer");

    // sceRtcGetCurrentClockLocalTime: SharpEmu, KytyPS5 and shadPS4 write a
    // 16-byte local calendar time; null returns 0x80B50002 and an unmapped
    // pointer returns memory fault.
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("ZPD1YOKI+Kw") == errorValue(static_cast<int32_t>(0x80B50002u)),
        "sceRtcGetCurrentClockLocalTime(null) did not return INVALID_POINTER");
    const uint64_t localClockAddress = scratch + 0x1A0;
    writeU64(localClockAddress, 0);
    writeU64(localClockAddress + 8, 0);
    context.SetReg(HLE::CpuRegister::Rdi, localClockAddress);
    Require(invoke("ZPD1YOKI+Kw") == 0, "sceRtcGetCurrentClockLocalTime failed");
    const uint16_t clockYear = readU16(localClockAddress);
    const uint16_t clockMonth = readU16(localClockAddress + 2);
    const uint16_t clockDay = readU16(localClockAddress + 4);
    const uint16_t clockHour = readU16(localClockAddress + 6);
    const uint16_t clockMinute = readU16(localClockAddress + 8);
    const uint16_t clockSecond = readU16(localClockAddress + 10);
    const uint32_t clockMicrosecond = readU32(localClockAddress + 12);
    Require(clockYear >= 2024 && clockYear <= 2100 && clockMonth >= 1 && clockMonth <= 12 &&
            clockDay >= 1 && clockDay <= 31 && clockHour < 24 && clockMinute < 60 &&
            clockSecond < 60 && clockMicrosecond < 1000000,
        "sceRtcGetCurrentClockLocalTime did not write a valid local calendar time");
    context.SetReg(HLE::CpuRegister::Rdi, scratch + 0x8000);
    Require(invoke("ZPD1YOKI+Kw") == errorValue(memoryFault),
        "sceRtcGetCurrentClockLocalTime did not return memory fault for an unmapped pointer");

    // sceRtcGetTick: KytyPS5, shadPS4 and SharpEmu validate the 16-byte
    // calendar date with the shared RTC error codes and write microseconds
    // since 0001-01-01. The Unix epoch equals 0xDCBFFEFF2BC000 ticks.
    const uint64_t rtcTickDate = scratch + 0x1E0;
    const uint64_t rtcTickOut = scratch + 0x1F0;
    const auto writeRtcDate = [&](uint16_t year, uint16_t month, uint16_t day,
                                  uint16_t hour, uint16_t minute, uint16_t second,
                                  uint32_t microsecond) {
        writeU64(rtcTickDate, static_cast<uint64_t>(year) |
            (static_cast<uint64_t>(month) << 16) |
            (static_cast<uint64_t>(day) << 32) |
            (static_cast<uint64_t>(hour) << 48));
        writeU64(rtcTickDate + 8, static_cast<uint64_t>(minute) |
            (static_cast<uint64_t>(second) << 16) |
            (static_cast<uint64_t>(microsecond) << 32));
    };
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, rtcTickOut);
    Require(invoke("8w-H19ip48I") == errorValue(static_cast<int32_t>(0x80B50002u)),
        "sceRtcGetTick(null time) did not return INVALID_POINTER");
    context.SetReg(HLE::CpuRegister::Rdi, rtcTickDate);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke("8w-H19ip48I") == errorValue(static_cast<int32_t>(0x80B50002u)),
        "sceRtcGetTick(null tick) did not return INVALID_POINTER");
    writeRtcDate(1970, 1, 1, 0, 0, 0, 0);
    context.SetReg(HLE::CpuRegister::Rdi, rtcTickDate);
    context.SetReg(HLE::CpuRegister::Rsi, rtcTickOut);
    Require(invoke("8w-H19ip48I") == 0 &&
            readU64(rtcTickOut) == 0xDCBFFEFF2BC000ULL,
        "sceRtcGetTick did not convert the Unix epoch to RTC ticks");
    writeRtcDate(1970, 1, 1, 0, 0, 1, 500000);
    Require(invoke("8w-H19ip48I") == 0 &&
            readU64(rtcTickOut) == 0xDCBFFEFF2BC000ULL + 1500000ULL,
        "sceRtcGetTick lost microseconds");
    writeRtcDate(2024, 2, 29, 23, 59, 59, 999999);
    Require(invoke("8w-H19ip48I") == 0,
        "sceRtcGetTick rejected a valid leap day");
    writeRtcDate(2024, 13, 1, 0, 0, 0, 0);
    Require(invoke("8w-H19ip48I") == errorValue(static_cast<int32_t>(0x80B50009u)),
        "sceRtcGetTick did not return INVALID_MONTH");
    writeRtcDate(2023, 2, 29, 0, 0, 0, 0);
    Require(invoke("8w-H19ip48I") == errorValue(static_cast<int32_t>(0x80B5000Au)),
        "sceRtcGetTick did not return INVALID_DAY for a non-leap February 29");
    context.SetReg(HLE::CpuRegister::Rdi, scratch + 0x8000);
    context.SetReg(HLE::CpuRegister::Rsi, rtcTickOut);
    Require(invoke("8w-H19ip48I") == errorValue(memoryFault),
        "sceRtcGetTick did not return memory fault for an unreadable time pointer");
    writeRtcDate(1970, 1, 1, 0, 0, 0, 0);
    context.SetReg(HLE::CpuRegister::Rdi, rtcTickDate);
    context.SetReg(HLE::CpuRegister::Rsi, scratch + 0x8000);
    Require(invoke("8w-H19ip48I") == errorValue(memoryFault),
        "sceRtcGetTick did not return memory fault for an unwritable tick pointer");

    // sceRtcSetTick: KytyPS5, shadPS4 and SharpEmu share this inverse
    // conversion from microseconds since 0001-01-01 into the 16-byte date.
    const uint64_t rtcSetDate = scratch + 0x220;
    const uint64_t rtcSetTick = scratch + 0x230;
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, rtcSetTick);
    Require(invoke("ueega6v3GUw") == errorValue(static_cast<int32_t>(0x80B50002u)),
        "sceRtcSetTick(null time) did not return INVALID_POINTER");
    context.SetReg(HLE::CpuRegister::Rdi, rtcSetDate);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke("ueega6v3GUw") == errorValue(static_cast<int32_t>(0x80B50002u)),
        "sceRtcSetTick(null tick) did not return INVALID_POINTER");
    writeU64(rtcSetTick, 0xDCBFFEFF2BC000ULL);
    context.SetReg(HLE::CpuRegister::Rdi, rtcSetDate);
    context.SetReg(HLE::CpuRegister::Rsi, rtcSetTick);
    Require(invoke("ueega6v3GUw") == 0 &&
            readU64(rtcSetDate) == (1970ULL | (1ULL << 16) | (1ULL << 32)) &&
            readU64(rtcSetDate + 8) == 0,
        "sceRtcSetTick did not convert the Unix epoch to 1970-01-01");
    writeU64(rtcSetTick, 0xDCBFFEFF2BC000ULL + 86400000000ULL +
        2ULL * 3600000000ULL + 3ULL * 60000000ULL + 4ULL * 1000000ULL + 500000ULL);
    Require(invoke("ueega6v3GUw") == 0 &&
            readU64(rtcSetDate) ==
                (1970ULL | (1ULL << 16) | (2ULL << 32) | (2ULL << 48)) &&
            readU64(rtcSetDate + 8) ==
                (3ULL | (4ULL << 16) | (500000ULL << 32)),
        "sceRtcSetTick did not split days, hours, minutes, seconds and microseconds");
    writeRtcDate(2024, 2, 29, 23, 59, 59, 999999);
    context.SetReg(HLE::CpuRegister::Rdi, rtcTickDate);
    context.SetReg(HLE::CpuRegister::Rsi, rtcTickOut);
    Require(invoke("8w-H19ip48I") == 0,
        "sceRtcGetTick failed before the SetTick round trip");
    writeU64(rtcSetTick, readU64(rtcTickOut));
    context.SetReg(HLE::CpuRegister::Rdi, rtcSetDate);
    context.SetReg(HLE::CpuRegister::Rsi, rtcSetTick);
    Require(invoke("ueega6v3GUw") == 0 &&
            readU64(rtcSetDate) ==
                (2024ULL | (2ULL << 16) | (29ULL << 32) | (23ULL << 48)) &&
            readU64(rtcSetDate + 8) ==
                (59ULL | (59ULL << 16) | (999999ULL << 32)),
        "sceRtcSetTick did not round-trip a leap-day timestamp");
    context.SetReg(HLE::CpuRegister::Rdi, rtcSetDate);
    context.SetReg(HLE::CpuRegister::Rsi, scratch + 0x8000);
    Require(invoke("ueega6v3GUw") == errorValue(memoryFault),
        "sceRtcSetTick did not return memory fault for an unreadable tick pointer");
    writeU64(rtcSetTick, 0xDCBFFEFF2BC000ULL);
    context.SetReg(HLE::CpuRegister::Rdi, scratch + 0x8000);
    context.SetReg(HLE::CpuRegister::Rsi, rtcSetTick);
    Require(invoke("ueega6v3GUw") == errorValue(memoryFault),
        "sceRtcSetTick did not return memory fault for an unwritable date pointer");

    // CommonDialogInitialize: no arguments and idempotent.
    Require(invoke("uoUpLGNkygk") == 0 && invoke("uoUpLGNkygk") == 0,
        "CommonDialogInitialize was not idempotent");

    // NetCtlRegisterCallback: stores the callback, writes id 0/1, never invokes.
    const uint64_t callbackIdAddress = scratch + 0x140;
    context.SetReg(HLE::CpuRegister::Rdi, 0x802970970);
    context.SetReg(HLE::CpuRegister::Rsi, 0x1111);
    context.SetReg(HLE::CpuRegister::Rdx, callbackIdAddress);
    Require(invoke("UJ+Z7Q+4ck0") == 0 && readU32(callbackIdAddress) == 0,
        "NetCtlRegisterCallback first registration failed");
    context.SetReg(HLE::CpuRegister::Rdi, 0x802970978);
    context.SetReg(HLE::CpuRegister::Rsi, 0x2222);
    context.SetReg(HLE::CpuRegister::Rdx, callbackIdAddress + 4);
    Require(invoke("UJ+Z7Q+4ck0") == 0 && readU32(callbackIdAddress + 4) == 1,
        "NetCtlRegisterCallback second registration did not get the next id");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    context.SetReg(HLE::CpuRegister::Rdx, callbackIdAddress + 8);
    Require(invoke("UJ+Z7Q+4ck0") == errorValue(static_cast<int32_t>(0x80412107u)),
        "NetCtlRegisterCallback accepted a null function");
    context.SetReg(HLE::CpuRegister::Rdi, 0x802970970);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    Require(invoke("UJ+Z7Q+4ck0") == errorValue(static_cast<int32_t>(0x80412107u)),
        "NetCtlRegisterCallback accepted a null callback id pointer");
    context.SetReg(HLE::CpuRegister::Rdx, 0x600000000000ULL);
    Require(invoke("UJ+Z7Q+4ck0") == errorValue(memoryFault),
        "NetCtlRegisterCallback accepted an unwritable callback id pointer");

    // NpEntitlementAccessGetSkuFlag: writes full SKU flag 3, rejects null/bad out.
    const uint64_t skuFlagAddress = scratch + 0x150;
    writeI32(skuFlagAddress, -1);
    context.SetReg(HLE::CpuRegister::Rdi, skuFlagAddress);
    Require(invoke("lPDO62PpJIA") == 0 && readU32(skuFlagAddress) == 3,
        "NpEntitlementAccessGetSkuFlag did not write the full SKU flag");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("lPDO62PpJIA") == errorValue(static_cast<int32_t>(0x817D0002u)),
        "NpEntitlementAccessGetSkuFlag accepted a null pointer");
    context.SetReg(HLE::CpuRegister::Rdi, 0x600000000000ULL);
    Require(invoke("lPDO62PpJIA") == errorValue(memoryFault),
        "NpEntitlementAccessGetSkuFlag accepted an unwritable pointer");

    // NpCreateAsyncRequest: validates param size >= 24 and returns positive ids.
    const uint64_t asyncParam = scratch + 0x200;
    writeU64(asyncParam, 24);
    writeU64(asyncParam + 8, 0x7F);
    writeI32(static_cast<uint64_t>(asyncParam + 16), 700);
    context.SetReg(HLE::CpuRegister::Rdi, asyncParam);
    const uint64_t firstRequestId = invoke("eiqMCt9UshI");
    Require(static_cast<int32_t>(firstRequestId) > 0,
        "NpCreateAsyncRequest did not return a positive request id");
    context.SetReg(HLE::CpuRegister::Rdi, asyncParam);
    const uint64_t secondRequestId = invoke("eiqMCt9UshI");
    Require(static_cast<int32_t>(secondRequestId) > static_cast<int32_t>(firstRequestId),
        "NpCreateAsyncRequest request ids did not advance");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("eiqMCt9UshI") == errorValue(static_cast<int32_t>(0x80550003u)),
        "NpCreateAsyncRequest accepted a null parameter");
    writeU64(asyncParam, 8);
    context.SetReg(HLE::CpuRegister::Rdi, asyncParam);
    Require(invoke("eiqMCt9UshI") == errorValue(static_cast<int32_t>(0x80550011u)),
        "NpCreateAsyncRequest accepted a short parameter");
    context.SetReg(HLE::CpuRegister::Rdi, 0x600000000000ULL);
    Require(invoke("eiqMCt9UshI") == errorValue(memoryFault),
        "NpCreateAsyncRequest accepted an unreadable parameter");

    // UserServiceGetInitialUser: writes SharpEmu PrimaryUserId 0x10000000,
    // returns 0, and rejects null or unwritable output.
    const uint64_t initialUserAddress = scratch + 0x1A0;
    writeI32(initialUserAddress, 0);
    context.SetReg(HLE::CpuRegister::Rdi, initialUserAddress);
    Require(invoke("CdWp0oHWGr0") == 0 && readU32(initialUserAddress) == 0x10000000u,
        "UserServiceGetInitialUser did not write the initial user 0x10000000");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("CdWp0oHWGr0") ==
            errorValue(static_cast<int32_t>(0x80960005u)),
        "UserServiceGetInitialUser accepted a null pointer");
    context.SetReg(HLE::CpuRegister::Rdi, 0x600000000000ULL);
    Require(invoke("CdWp0oHWGr0") == errorValue(memoryFault),
        "UserServiceGetInitialUser accepted an unwritable pointer");

    // NpCheckNpReachability: offline SharpEmu semantics return SIGNED_OUT for
    // a positive request id and INVALID_ARGUMENT for a non-positive id.
    context.SetReg(HLE::CpuRegister::Rdi, firstRequestId);
    context.SetReg(HLE::CpuRegister::Rsi, 0x10000000);
    Require(invoke("KfGZg2y73oM") ==
            errorValue(static_cast<int32_t>(0x80550006u)),
        "NpCheckNpReachability did not return SIGNED_OUT");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("KfGZg2y73oM") ==
            errorValue(static_cast<int32_t>(0x80550003u)),
        "NpCheckNpReachability accepted request id 0");
    context.SetReg(HLE::CpuRegister::Rdi, static_cast<uint64_t>(-2));
    Require(invoke("KfGZg2y73oM") ==
            errorValue(static_cast<int32_t>(0x80550003u)),
        "NpCheckNpReachability accepted a negative request id");

    // NetPoolCreate: positive monotonic ids, optional name, size validation.
    const uint64_t poolNameAddress = scratch + 0x300;
    const char poolName[] = "atlas-pool";
    Require(memory->TryWrite(poolNameAddress,
            reinterpret_cast<const uint8_t*>(poolName), sizeof(poolName)),
        "could not seed pool name");
    context.SetReg(HLE::CpuRegister::Rdi, poolNameAddress);
    context.SetReg(HLE::CpuRegister::Rsi, 0xC0000);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    const uint64_t firstPoolId = invoke("dgJBaeJnGpo");
    Require(static_cast<int32_t>(firstPoolId) > 0,
        "NetPoolCreate did not return a positive pool id");
    context.SetReg(HLE::CpuRegister::Rdi, poolNameAddress);
    context.SetReg(HLE::CpuRegister::Rsi, 0x200000);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    const uint64_t secondPoolId = invoke("dgJBaeJnGpo");
    Require(static_cast<int32_t>(secondPoolId) > static_cast<int32_t>(firstPoolId),
        "NetPoolCreate pool ids did not advance");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, 0x4000);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    const uint64_t thirdPoolId = invoke("dgJBaeJnGpo");
    Require(static_cast<int32_t>(thirdPoolId) > static_cast<int32_t>(secondPoolId),
        "NetPoolCreate did not accept a null optional name");
    context.SetReg(HLE::CpuRegister::Rdi, poolNameAddress);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    Require(invoke("dgJBaeJnGpo") ==
            errorValue(static_cast<int32_t>(0x80410116u)),
        "NetPoolCreate accepted zero size");
    context.SetReg(HLE::CpuRegister::Rsi, static_cast<uint64_t>(-1));
    Require(invoke("dgJBaeJnGpo") ==
            errorValue(static_cast<int32_t>(0x80410116u)),
        "NetPoolCreate accepted negative size");

    // NetGetMemoryPoolStats: writes 32-byte stats with pool_size at 0.
    const uint64_t poolStatsAddress = scratch + 0x340;
    for (uint64_t offset = 0; offset < 32; offset += 8)
        writeU64(poolStatsAddress + offset, 0xCCCCCCCCCCCCCCCCULL);
    context.SetReg(HLE::CpuRegister::Rdi, firstPoolId);
    context.SetReg(HLE::CpuRegister::Rsi, poolStatsAddress);
    Require(invoke("rMyh97BU5pY") == 0 &&
            readU64(poolStatsAddress) == 0xC0000 &&
            readU32(poolStatsAddress + 8) == 0 &&
            readU32(poolStatsAddress + 16) == 0 &&
            readU32(poolStatsAddress + 28) == 0,
        "NetGetMemoryPoolStats did not write the pool size and zero stats");
    context.SetReg(HLE::CpuRegister::Rdi, firstPoolId);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke("rMyh97BU5pY") ==
            errorValue(static_cast<int32_t>(0x80410116u)),
        "NetGetMemoryPoolStats accepted a null output pointer");
    context.SetReg(HLE::CpuRegister::Rdi, firstPoolId);
    context.SetReg(HLE::CpuRegister::Rsi, 0x600000000000ULL);
    Require(invoke("rMyh97BU5pY") ==
            errorValue(static_cast<int32_t>(0x8041010Eu)),
        "NetGetMemoryPoolStats accepted an unwritable output pointer");
    context.SetReg(HLE::CpuRegister::Rdi, 0x7FFFFFFF);
    context.SetReg(HLE::CpuRegister::Rsi, poolStatsAddress);
    Require(invoke("rMyh97BU5pY") ==
            errorValue(static_cast<int32_t>(0x80410109u)),
        "NetGetMemoryPoolStats accepted an unknown pool id");

    // NetPoolDestroy: removes the pool; subsequent destroy/stats fail EBADF.
    context.SetReg(HLE::CpuRegister::Rdi, firstPoolId);
    Require(invoke("K7RlrTkI-mw") == 0, "NetPoolDestroy failed for a live pool");
    context.SetReg(HLE::CpuRegister::Rdi, firstPoolId);
    Require(invoke("K7RlrTkI-mw") ==
            errorValue(static_cast<int32_t>(0x80410109u)),
        "NetPoolDestroy did not reject a destroyed pool");
    context.SetReg(HLE::CpuRegister::Rdi, firstPoolId);
    context.SetReg(HLE::CpuRegister::Rsi, poolStatsAddress);
    Require(invoke("rMyh97BU5pY") ==
            errorValue(static_cast<int32_t>(0x80410109u)),
        "NetGetMemoryPoolStats still found a destroyed pool");
    context.SetReg(HLE::CpuRegister::Rdi, secondPoolId);
    context.SetReg(HLE::CpuRegister::Rsi, poolStatsAddress);
    Require(invoke("rMyh97BU5pY") == 0 && readU64(poolStatsAddress) == 0x200000,
        "NetGetMemoryPoolStats lookup by surviving pool id failed");
    context.SetReg(HLE::CpuRegister::Rdi, thirdPoolId);
    Require(invoke("K7RlrTkI-mw") == 0, "NetPoolDestroy failed for null-name pool");

    // SslInit / Http2Init / NpWebApi2Initialize: create ids per SharpEmu.
    context.SetReg(HLE::CpuRegister::Rdi, 0xC0000);
    const uint64_t sslId = invoke("hdpVEUDFW3s");
    Require(static_cast<int32_t>(sslId) > 0, "SslInit did not return a positive id");
    context.SetReg(HLE::CpuRegister::Rdi, 0xC0000);
    const uint64_t secondSslId = invoke("hdpVEUDFW3s");
    Require(static_cast<int32_t>(secondSslId) > static_cast<int32_t>(sslId),
        "SslInit ids did not advance");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("hdpVEUDFW3s") ==
            errorValue(static_cast<int32_t>(0x8095F008u)),
        "SslInit accepted zero pool size");

    context.SetReg(HLE::CpuRegister::Rdi, static_cast<int32_t>(firstPoolId));
    context.SetReg(HLE::CpuRegister::Rsi, static_cast<int32_t>(sslId));
    context.SetReg(HLE::CpuRegister::Rdx, 0xC0000);
    context.SetReg(HLE::CpuRegister::Rcx, 8);
    const uint64_t http2Id = invoke("3JCe3lCbQ8A");
    Require(static_cast<int32_t>(http2Id) > 0, "Http2Init did not return a positive id");
    context.SetReg(HLE::CpuRegister::Rdi, static_cast<int32_t>(firstPoolId));
    context.SetReg(HLE::CpuRegister::Rsi, static_cast<int32_t>(sslId));
    context.SetReg(HLE::CpuRegister::Rdx, 0xC0000);
    context.SetReg(HLE::CpuRegister::Rcx, 8);
    const uint64_t secondHttp2Id = invoke("3JCe3lCbQ8A");
    Require(static_cast<int32_t>(secondHttp2Id) > static_cast<int32_t>(http2Id),
        "Http2Init ids did not advance");
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    context.SetReg(HLE::CpuRegister::Rcx, 8);
    Require(invoke("3JCe3lCbQ8A") ==
            errorValue(static_cast<int32_t>(0x817B11FEu)),
        "Http2Init accepted zero pool size");
    context.SetReg(HLE::CpuRegister::Rdx, 0xC0000);
    context.SetReg(HLE::CpuRegister::Rcx, 0);
    Require(invoke("3JCe3lCbQ8A") ==
            errorValue(static_cast<int32_t>(0x817B11FEu)),
        "Http2Init accepted zero max requests");

    context.SetReg(HLE::CpuRegister::Rdi, static_cast<int32_t>(http2Id));
    context.SetReg(HLE::CpuRegister::Rsi, 0x80000);
    const uint64_t webApi2Id = invoke("+o9816YQhqQ");
    Require(static_cast<int32_t>(webApi2Id) > 0,
        "NpWebApi2Initialize did not return a positive id");
    context.SetReg(HLE::CpuRegister::Rdi, static_cast<int32_t>(http2Id));
    context.SetReg(HLE::CpuRegister::Rsi, 0x80000);
    const uint64_t secondWebApi2Id = invoke("+o9816YQhqQ");
    Require(static_cast<int32_t>(secondWebApi2Id) > static_cast<int32_t>(webApi2Id),
        "NpWebApi2Initialize ids did not advance");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("+o9816YQhqQ") ==
            errorValue(static_cast<int32_t>(0x80553402u)),
        "NpWebApi2Initialize accepted zero http context id");
    context.SetReg(HLE::CpuRegister::Rdi, static_cast<int32_t>(http2Id));
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke("+o9816YQhqQ") ==
            errorValue(static_cast<int32_t>(0x80553402u)),
        "NpWebApi2Initialize accepted zero pool size");

    // NpSessionSignalingInitialize: SharpEmu accepts the param and returns 0.
    context.SetReg(HLE::CpuRegister::Rdi, scratch + 0x220);
    Require(invoke("ysmw6J-P8Ak") == 0,
        "NpSessionSignalingInitialize(non-null) failed");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("ysmw6J-P8Ak") == 0,
        "NpSessionSignalingInitialize(null) failed");

    // NP startup chain shapes only: HttpInit -> HttpCreateTemplate, Json2
    // initializers, PushEventCreateHandle, VoiceQoSInit, ShareInitialize and
    // NetResolverCreate. Real UDS data, entitlement lists and HTTP request
    // template connection semantics remain deferred.
    context.SetReg(HLE::CpuRegister::Rdi, 1);
    context.SetReg(HLE::CpuRegister::Rsi, static_cast<int32_t>(sslId));
    context.SetReg(HLE::CpuRegister::Rdx, 0xC0000);
    const uint64_t httpContextId = invoke("A9cVMUtEp4Y");
    Require(static_cast<int32_t>(httpContextId) > 0,
        "HttpInit did not return a positive context id");
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    Require(invoke("A9cVMUtEp4Y") == errorValue(static_cast<int32_t>(0x804311FEu)),
        "HttpInit accepted zero pool size");

    const uint64_t userAgentAddress = scratch + 0x400;
    const char userAgent[] = "LayraTest/1.0";
    Require(memory->TryWrite(userAgentAddress,
            reinterpret_cast<const uint8_t*>(userAgent), sizeof(userAgent)),
        "could not seed HTTP user agent");
    context.SetReg(HLE::CpuRegister::Rdi, static_cast<int32_t>(httpContextId));
    context.SetReg(HLE::CpuRegister::Rsi, userAgentAddress);
    context.SetReg(HLE::CpuRegister::Rdx, 1);
    context.SetReg(HLE::CpuRegister::Rcx, 0);
    const uint64_t httpTemplateId = invoke("0gYjPTR-6cY");
    Require(static_cast<int32_t>(httpTemplateId) > 0,
        "HttpCreateTemplate did not return a positive template id");
    context.SetReg(HLE::CpuRegister::Rdi, 0x7FFFFFFF);
    Require(invoke("0gYjPTR-6cY") == errorValue(static_cast<int32_t>(0x80431100u)),
        "HttpCreateTemplate accepted an unknown context id");

    const uint64_t jsonSelf = scratch + 0x420;
    const uint64_t jsonInitParam = scratch + 0x440;
    writeU64(jsonInitParam, 0);
    context.SetReg(HLE::CpuRegister::Rdi, jsonSelf);
    context.SetReg(HLE::CpuRegister::Rsi, jsonInitParam);
    Require(invoke("Cxwy7wHq4J0") == 0,
        "JsonInitializerInitializeV1 failed for non-null self");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("Cxwy7wHq4J0") == errorValue(invalidArgument),
        "JsonInitializerInitializeV1 accepted null self");
    context.SetReg(HLE::CpuRegister::Rdi, jsonInitParam);
    context.SetReg(HLE::CpuRegister::Rsi, jsonSelf);
    Require(invoke("IXW-z8pggfg") == 0,
        "JsonInitializerInitialize2 failed for non-null arguments");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("IXW-z8pggfg") == errorValue(invalidArgument),
        "JsonInitializerInitialize2 accepted null self");

    context.SetReg(HLE::CpuRegister::Rdi, static_cast<int32_t>(webApi2Id));
    const uint64_t pushEventHandle = invoke("WV1GwM32NgY");
    Require(static_cast<int32_t>(pushEventHandle) > 0,
        "NpWebApi2PushEventCreateHandle did not return a positive handle");
    context.SetReg(HLE::CpuRegister::Rdi, 0x7FFFFFFF);
    Require(invoke("WV1GwM32NgY") == errorValue(static_cast<int32_t>(0x80553402u)),
        "NpWebApi2PushEventCreateHandle accepted an unknown context id");

    context.SetReg(HLE::CpuRegister::Rdi, scratch + 0x460);
    context.SetReg(HLE::CpuRegister::Rsi, 262144);
    context.SetReg(HLE::CpuRegister::Rdx, 536870912);
    Require(invoke("U8IfNl6-Css") == 0,
        "VoiceQoSInit did not return 0");

    context.SetReg(HLE::CpuRegister::Rdi, 131072);
    context.SetReg(HLE::CpuRegister::Rsi, 700);
    context.SetReg(HLE::CpuRegister::Rdx, 0x1FFF);
    Require(invoke("nBDD66kiFW8") == 0,
        "ShareInitialize did not return 0");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("nBDD66kiFW8") == errorValue(invalidArgument),
        "ShareInitialize accepted zero heap size");
    // sceShareSetScreenshotOverlayImage: KytyPS5 and SharpEmu return OK.
    context.SetReg(HLE::CpuRegister::Rdi, scratch + 0x4A0);
    context.SetReg(HLE::CpuRegister::Rsi, 0x2e);
    context.SetReg(HLE::CpuRegister::Rdx, 0x3f8);
    context.SetReg(HLE::CpuRegister::Rcx, 1);
    Require(invoke("T64o-315wbg") == 0,
        "sceShareSetScreenshotOverlayImage did not return 0");

    const uint64_t resolverNameAddress = scratch + 0x480;
    const char resolverName[] = "SonyResolver";
    Require(memory->TryWrite(resolverNameAddress,
            reinterpret_cast<const uint8_t*>(resolverName), sizeof(resolverName)),
        "could not seed resolver name");
    context.SetReg(HLE::CpuRegister::Rdi, resolverNameAddress);
    context.SetReg(HLE::CpuRegister::Rsi, 3);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    const uint64_t resolverId = invoke("C4UgDHHPvdw");
    Require(static_cast<int32_t>(resolverId) > 0,
        "NetResolverCreate did not return a positive resolver id");
    context.SetReg(HLE::CpuRegister::Rdx, 1);
    Require(invoke("C4UgDHHPvdw") == errorValue(static_cast<int32_t>(0x80410116u)),
        "NetResolverCreate accepted nonzero flags");

    // SystemServiceParamGetInt: reference-observed defaults are param 1 -> 1,
    // param 4 -> 180, param 5 -> 0; unknown params -> 0.
    const uint64_t systemParamOut = scratch + 0x160;
    const auto checkSystemParam = [&](int32_t paramId, uint32_t expected) {
        writeI32(systemParamOut, -1);
        context.SetReg(HLE::CpuRegister::Rdi, static_cast<uint64_t>(paramId));
        context.SetReg(HLE::CpuRegister::Rsi, systemParamOut);
        Require(invoke("fZo48un7LK4") == 0 && readU32(systemParamOut) == expected,
            "SystemServiceParamGetInt wrote the wrong value for param " + std::to_string(paramId));
    };
    checkSystemParam(1, 1);
    checkSystemParam(4, 180);
    checkSystemParam(5, 0);
    checkSystemParam(99, 0);
    context.SetReg(HLE::CpuRegister::Rdi, 1);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke("fZo48un7LK4") == errorValue(static_cast<int32_t>(0x80A10003u)),
        "SystemServiceParamGetInt accepted a null output pointer");
    context.SetReg(HLE::CpuRegister::Rsi, 0x600000000000ULL);
    Require(invoke("fZo48un7LK4") == errorValue(memoryFault),
        "SystemServiceParamGetInt accepted an unwritable output pointer");

    // Atlas SystemService shapes: null -> PARAMETER, empty queue -> NO_EVENT,
    // queued event copy, and GetStatus event_num + cpu-mode-normal byte.
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("656LMQSrg6U") == errorValue(static_cast<int32_t>(0x80A10003u)),
        "sceSystemServiceReceiveEvent accepted a null event pointer");
    const uint64_t eventAddress = scratch + 0x800;
    context.SetReg(HLE::CpuRegister::Rdi, eventAddress);
    Require(invoke("656LMQSrg6U") == errorValue(static_cast<int32_t>(0x80A10004u)),
        "sceSystemServiceReceiveEvent did not return NO_EVENT for an empty queue");
    const uint64_t statusAddress = scratch + 0x3040;
    const uint8_t zeroStatus[12]{};
    Require(memory->TryWrite(statusAddress, zeroStatus, sizeof(zeroStatus)),
        "status scratch was not writable");
    context.SetReg(HLE::CpuRegister::Rdi, statusAddress);
    Require(invoke("rPo6tV8D9bM") == 0 && readU32(statusAddress) == 0,
        "sceSystemServiceGetStatus failed before any event");
    uint8_t statusBytes[12]{};
    Require(memory->TryRead(statusAddress, statusBytes, sizeof(statusBytes)) &&
            statusBytes[6] == 1,
        "sceSystemServiceGetStatus did not set is_cpu_mode7_cpu_normal");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("rPo6tV8D9bM") == errorValue(static_cast<int32_t>(0x80A10003u)),
        "sceSystemServiceGetStatus accepted a null pointer");

    // AppContentInitialize queues the Kyty entitlement-update event; no
    // reference queues it at emulator boot without that call.
    const uint64_t bootParamAddress = scratch + 0x3000;
    std::array<uint8_t, 40> bootSentinel{};
    bootSentinel.fill(0xAA);
    Require(memory->TryWrite(bootParamAddress, bootSentinel.data(), bootSentinel.size()),
        "boot param scratch was not writable");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, bootParamAddress);
    Require(invoke("R9lA82OraNs") == 0, "sceAppContentInitialize failed");
    std::array<uint8_t, 40> bootRead{};
    Require(memory->TryRead(bootParamAddress, bootRead.data(), bootRead.size()) &&
            bootRead == std::array<uint8_t, 40>{},
        "sceAppContentInitialize did not clear the 40-byte boot param");
    context.SetReg(HLE::CpuRegister::Rdi, statusAddress);
    Require(invoke("rPo6tV8D9bM") == 0 && readU32(statusAddress) == 1,
        "sceSystemServiceGetStatus did not report the queued event");
    context.SetReg(HLE::CpuRegister::Rdi, eventAddress);
    Require(invoke("656LMQSrg6U") == 0 && readU32(eventAddress) == 0x10000003u,
        "sceSystemServiceReceiveEvent did not copy event 0x10000003");
    context.SetReg(HLE::CpuRegister::Rdi, eventAddress);
    Require(invoke("656LMQSrg6U") == errorValue(static_cast<int32_t>(0x80A10004u)),
        "sceSystemServiceReceiveEvent did not pop the queued event");

    // NpCheckCallback and NetCtlCheckCallback return 0; NpPollAsync writes the
    // stored offline result and rejects a null result pointer.
    Require(invoke("3Zl8BePTh9Y") == 0, "sceNpCheckCallback did not return 0");
    Require(invoke("iQw3iQPhvUQ") == 0, "sceNetCtlCheckCallback did not return 0");
    const uint64_t pollResultAddress = scratch + 0x3100;
    writeI32(pollResultAddress, 0);
    context.SetReg(HLE::CpuRegister::Rdi, firstRequestId);
    context.SetReg(HLE::CpuRegister::Rsi, pollResultAddress);
    Require(invoke("uqcPJLWL08M") == 0 && readU32(pollResultAddress) == 0x80550006u,
        "sceNpPollAsync did not write the signed-out reachability result");
    context.SetReg(HLE::CpuRegister::Rdi, firstRequestId);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke("uqcPJLWL08M") == errorValue(static_cast<int32_t>(0x80550003u)),
        "sceNpPollAsync accepted a null result pointer");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, pollResultAddress);
    Require(invoke("uqcPJLWL08M") == errorValue(static_cast<int32_t>(0x80550003u)),
        "sceNpPollAsync accepted a non-positive request id");

    // KernelSetGPO/KernelGetGPI share the 32-bit GPO state mask.
    context.SetReg(HLE::CpuRegister::Rdi, 0xA5);
    Require(invoke("ca7v6Cxulzs") == 0, "sceKernelSetGPO failed");
    Require(invoke("4oXYe9Xmk0Q") == 0xA5, "sceKernelGetGPI did not return the GPO mask");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("ca7v6Cxulzs") == 0, "sceKernelSetGPO clear failed");

    // KernelIsAddressSanitizerEnabled always reports disabled.
    Require(manager.TryGetExport("jh+8XiK4LeE", HLE::Generation::Gen5, stub),
        "sceKernelIsAddressSanitizerEnabled was not registered");
    context.SetReg(HLE::CpuRegister::Rdi, 0x1234);
    Require(invoke("jh+8XiK4LeE") == 0,
        "sceKernelIsAddressSanitizerEnabled did not return 0");

    // PthreadAttrGetaffinity: writes a full 64-bit cpuset mask, validates args.
    const uint64_t attrAddress = scratch + 0x180;
    const uint64_t maskAddress = scratch + 0x188;
    writeU64(attrAddress, Libs::Kernel::RuntimeCompat::AllocatePthreadAttrHandle());
    writeU64(maskAddress, 0);
    context.SetReg(HLE::CpuRegister::Rdi, attrAddress);
    context.SetReg(HLE::CpuRegister::Rsi, maskAddress);
    Require(invoke("8+s5BzZjxSg") == 0 &&
            readU64(maskAddress) == (std::numeric_limits<uint64_t>::max)(),
        "PthreadAttrGetaffinity did not write a full 64-bit affinity mask");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("8+s5BzZjxSg") == errorValue(invalidArgument),
        "PthreadAttrGetaffinity accepted a null attr pointer");
    context.SetReg(HLE::CpuRegister::Rdi, attrAddress);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke("8+s5BzZjxSg") == errorValue(invalidArgument),
        "PthreadAttrGetaffinity accepted a null mask pointer");
    writeU64(attrAddress, 0);
    context.SetReg(HLE::CpuRegister::Rdi, attrAddress);
    context.SetReg(HLE::CpuRegister::Rsi, maskAddress);
    Require(invoke("8+s5BzZjxSg") == errorValue(invalidArgument),
        "PthreadAttrGetaffinity accepted an uninitialized attr");
    writeU64(attrAddress, Libs::Kernel::RuntimeCompat::AllocatePthreadAttrHandle());
    context.SetReg(HLE::CpuRegister::Rdi, attrAddress);
    context.SetReg(HLE::CpuRegister::Rsi, 0x600000000000ULL);
    Require(invoke("8+s5BzZjxSg") == errorValue(memoryFault),
        "PthreadAttrGetaffinity accepted an unwritable mask pointer");

    // scePthreadGetprio: SharpEmu validates the handle/output pointer and
    // reports the stored per-thread priority (default 700); Layra records
    // scePthreadSetprio values per handle.
    const uint64_t pthreadPriorityOut = scratch + 0x200;
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, pthreadPriorityOut);
    Require(invoke("1tKyG7RlMJo") == errorValue(invalidArgument),
        "scePthreadGetprio accepted a null thread handle");
    context.SetReg(HLE::CpuRegister::Rdi, 0x1234);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke("1tKyG7RlMJo") == errorValue(invalidArgument),
        "scePthreadGetprio accepted a null priority pointer");
    writeI32(pthreadPriorityOut, 0);
    context.SetReg(HLE::CpuRegister::Rdi, 0x1234);
    context.SetReg(HLE::CpuRegister::Rsi, pthreadPriorityOut);
    Require(invoke("1tKyG7RlMJo") == 0 && readU32(pthreadPriorityOut) == 700,
        "scePthreadGetprio did not return the default priority 700");
    context.SetReg(HLE::CpuRegister::Rdi, 0x1234);
    context.SetReg(HLE::CpuRegister::Rsi, 651);
    Require(invoke("W0Hpm2X0uPE") == 0, "scePthreadSetprio failed");
    context.SetReg(HLE::CpuRegister::Rdi, 0x1234);
    context.SetReg(HLE::CpuRegister::Rsi, pthreadPriorityOut);
    Require(invoke("1tKyG7RlMJo") == 0 && readU32(pthreadPriorityOut) == 651,
        "scePthreadGetprio did not return the stored priority");
    context.SetReg(HLE::CpuRegister::Rdi, 0x1234);
    context.SetReg(HLE::CpuRegister::Rsi, 0x600000000000ULL);
    Require(invoke("1tKyG7RlMJo") == errorValue(memoryFault),
        "scePthreadGetprio did not return memory fault for an unwritable pointer");
}

void TestAgcExports() {
    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    HLE::ModuleManager manager;
    Libs::Agc::AgcExports::RegisterExports(manager);
    manager.Freeze();
    Libs::Agc::AgcExports::ResetState();
    HLE::CpuContext context(*memory, HLE::Generation::Gen5);
    constexpr uint64_t scratch = 0x21000000;
    const auto flags = Core::Loader::ProgramHeaderFlags::Read |
        Core::Loader::ProgramHeaderFlags::Write;
    memory->Map(scratch, 0x9000, 0, nullptr, 0, flags);
    const auto invoke = [&](const char* nid) {
        HLE::ExportedFunction function;
        Require(manager.TryGetExport(nid, HLE::Generation::Gen5, function),
            std::string("missing AGC export ") + nid);
        const auto result = HLE::InvokeHleHandler(function, context);
        Require(!result.threw, std::string("AGC export threw: ") + nid);
        return result.guestRax;
    };
    const auto errorValue = [](int32_t code) {
        return static_cast<uint64_t>(static_cast<int64_t>(code));
    };
    const int32_t invalidArgument =
        static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    const int32_t memoryFault =
        static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    const auto writeBytes = [&](uint64_t address, const void* data, size_t size) {
        Require(memory->TryWrite(address, reinterpret_cast<const uint8_t*>(data), size),
            "AGC test guest write failed");
    };
    const auto readBytes = [&](uint64_t address, void* data, size_t size) {
        Require(memory->TryRead(address, reinterpret_cast<uint8_t*>(data), size),
            "AGC test guest read failed");
    };
    const auto writeU32 = [&](uint64_t address, uint32_t value) { writeBytes(address, &value, sizeof(value)); };
    const auto writeU64 = [&](uint64_t address, uint64_t value) { writeBytes(address, &value, sizeof(value)); };
    const auto writeByte = [&](uint64_t address, uint8_t value) { writeBytes(address, &value, sizeof(value)); };
    const auto readU32 = [&](uint64_t address) {
        uint32_t value = 0;
        readBytes(address, &value, sizeof(value));
        return value;
    };
    const auto readU64 = [&](uint64_t address) {
        uint64_t value = 0;
        readBytes(address, &value, sizeof(value));
        return value;
    };
    const auto readByte = [&](uint64_t address) {
        uint8_t value = 0;
        readBytes(address, &value, sizeof(value));
        return value;
    };

    for (const char* nid : {"23LRUSvYu1M", "2JtWUUiYBXs", "wRbq6ZjNop4", "BfBDZGbti7A",
                             "f3dg2CSgRKY", "dolOmWH+huQ", "D9sr1xGUriE", "dbOlWdppb4o",
                             "F0Y42t-3e18", "X-Nm5KLREeg", "W5z4eZrjEas", "UglJIZjGssM", "AhGvpITrf4M",
                             "gSRnr79F8tQ", "Yw0jKSqop+E", "B+aG9DUnTKA", "1q1titRBL6o",
                             "t1vNu082-jM", "k3GhuSNmBLU", "CtB+A9-VxO0", "j3EtxFkSIhQ",
                             "YUeqkyT7mEQ", "h9z6+0hEydk", "wr23dPKyWc0"}) {
        HLE::ExportedFunction function;
        Require(manager.TryGetExport(nid, HLE::Generation::Gen5, function),
            std::string("AGC export was not registered: ") + nid);
    }

    // sceAgcInit: success writes {version, 0} into the state; bad input fails.
    const uint64_t stateAddress = scratch + 0x100;
    context.SetReg(HLE::CpuRegister::Rdi, stateAddress);
    context.SetReg(HLE::CpuRegister::Rsi, 12);
    Require(invoke("23LRUSvYu1M") == 0, "sceAgcInit did not succeed for version 12");
    Require(readU32(stateAddress) == 12 && readU32(stateAddress + 4) == 0,
        "sceAgcInit did not write {version, 0}");
    context.SetReg(HLE::CpuRegister::Rsi, 6);
    Require(invoke("23LRUSvYu1M") == errorValue(invalidArgument),
        "sceAgcInit accepted an out-of-range version");

    // Driver context registration returns fake handles: owner starts at 2,
    // resource starts at 1.
    const uint64_t ownerOut = scratch + 0x200;
    const uint64_t ownerName = scratch + 0x300;
    const char ownerText[] = "agc-test-owner";
    writeBytes(ownerName, ownerText, sizeof(ownerText));
    context.SetReg(HLE::CpuRegister::Rdi, ownerOut);
    context.SetReg(HLE::CpuRegister::Rsi, ownerName);
    Require(invoke("X-Nm5KLREeg") == 0, "sceAgcDriverRegisterOwner failed");
    const uint32_t ownerHandle = readU32(ownerOut);
    Require(ownerHandle == 2, "first fake AGC owner handle was not 2");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("X-Nm5KLREeg") == errorValue(invalidArgument),
        "sceAgcDriverRegisterOwner accepted a null output pointer");

    const uint64_t resourceOut = scratch + 0x210;
    context.SetReg(HLE::CpuRegister::Rdi, resourceOut);
    context.SetReg(HLE::CpuRegister::Rsi, ownerHandle);
    context.SetReg(HLE::CpuRegister::Rdx, 0x50000000);
    context.SetReg(HLE::CpuRegister::Rcx, 0x10000);
    context.SetReg(HLE::CpuRegister::R8, ownerName);
    context.SetReg(HLE::CpuRegister::R9, 1);
    Require(invoke("W5z4eZrjEas") == 0, "sceAgcDriverRegisterResource failed");
    Require(readU32(resourceOut) == 1, "first fake AGC resource handle was not 1");

    // sceAgcCreateShader returns the header pointer as a fake handle.
    const uint64_t shaderOut = scratch + 0x220;
    const uint64_t header = scratch + 0x1000;
    const uint64_t shaderCode = scratch + 0x2000;
    context.SetReg(HLE::CpuRegister::Rdi, shaderOut);
    context.SetReg(HLE::CpuRegister::Rsi, header);
    context.SetReg(HLE::CpuRegister::Rdx, shaderCode);
    Require(invoke("f3dg2CSgRKY") == 0, "sceAgcCreateShader failed");
    Require(readU64(shaderOut) == header,
        "sceAgcCreateShader did not write the header pointer as the fake handle");
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke("f3dg2CSgRKY") == errorValue(invalidArgument),
        "sceAgcCreateShader accepted a null header");

    // Query shapes write guest outputs.
    const uint64_t trinityOut = scratch + 0x230;
    writeByte(trinityOut, 0x7F);
    context.SetReg(HLE::CpuRegister::Rdi, trinityOut);
    Require(invoke("BfBDZGbti7A") == 0, "sceAgcGetIsTrinityMode failed");
    Require(readByte(trinityOut) == 0, "sceAgcGetIsTrinityMode did not write 0 for base PS5");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("BfBDZGbti7A") == errorValue(memoryFault),
        "sceAgcGetIsTrinityMode accepted a null output pointer");

    context.SetReg(HLE::CpuRegister::Rdi, 12);
    const uint64_t publicDefaults = invoke("2JtWUUiYBXs");
    Require(publicDefaults != 0, "sceAgcGetRegisterDefaults2 returned null for version 12");
    uint8_t probe[8]{};
    Require(memory->TryRead(publicDefaults, probe, sizeof(probe)),
        "sceAgcGetRegisterDefaults2 returned an unreadable pointer");
    context.SetReg(HLE::CpuRegister::Rdi, 13);
    const uint64_t internalDefaults = invoke("wRbq6ZjNop4");
    Require(internalDefaults != 0 && internalDefaults != publicDefaults,
        "sceAgcGetRegisterDefaults2Internal did not return a separate placeholder chunk");
    context.SetReg(HLE::CpuRegister::Rdi, 3);
    Require(invoke("2JtWUUiYBXs") == 0,
        "sceAgcGetRegisterDefaults2 accepted an unsupported version");

    const uint64_t front = scratch + 0x3000;
    const uint64_t back = scratch + 0x3100;
    const uint64_t sizeOut = scratch + 0x240;
    writeByte(front + 0x5A, 4); // GS front half
    writeByte(back + 0x5A, 6);  // GS back half
    writeByte(back + 0x5C, 8);  // register count
    context.SetReg(HLE::CpuRegister::Rdi, sizeOut);
    context.SetReg(HLE::CpuRegister::Rsi, front);
    context.SetReg(HLE::CpuRegister::Rdx, back);
    Require(invoke("dolOmWH+huQ") == 0, "sceAgcGetFusedShaderSize failed");
    Require(readU64(sizeOut) == 64, "fused shader image size was not registerCount*8");
    Require(readU64(sizeOut + 8) == 4, "fused shader image alignment was not 4");
    writeByte(back + 0x5A, 2);
    Require(invoke("dolOmWH+huQ") == errorValue(invalidArgument),
        "sceAgcGetFusedShaderSize accepted a non-fused shader pair");

    // Create shapes write their fixed outputs without GPU work.
    const uint64_t interpolantOut = scratch + 0x4000;
    context.SetReg(HLE::CpuRegister::Rdi, interpolantOut);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    Require(invoke("dbOlWdppb4o") == 0, "sceAgcCreateInterpolantMapping2 failed");
    Require(readU32(interpolantOut) == 0x191 && readU32(interpolantOut + 4) == 0 &&
            readU32(interpolantOut + 8) == 0x192,
        "sceAgcCreateInterpolantMapping2 did not write the identity table");
    context.SetReg(HLE::CpuRegister::Rdi, scratch + 0x5000);
    context.SetReg(HLE::CpuRegister::Rsi, scratch + 0x5100);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    context.SetReg(HLE::CpuRegister::Rcx, scratch + 0x5200);
    context.SetReg(HLE::CpuRegister::R8, 2);
    Require(invoke("D9sr1xGUriE") == 0, "sceAgcCreatePrimState failed with a geometry shader");
    context.SetReg(HLE::CpuRegister::Rcx, 0);
    Require(invoke("D9sr1xGUriE") == errorValue(invalidArgument),
        "sceAgcCreatePrimState accepted a null geometry shader");

    // Submission shapes are counted no-ops returning 0.
    const uint64_t packet = scratch + 0x6000;
    writeU64(packet, scratch + 0x7000);
    writeU32(packet + 8, 12);
    writeByte(packet + 0x0C, 1);
    context.SetReg(HLE::CpuRegister::Rdi, packet);
    Require(invoke("UglJIZjGssM") == 0, "sceAgcDriverSubmitDcb failed");
    context.SetReg(HLE::CpuRegister::Rdi, packet);
    Require(invoke("AhGvpITrf4M") == 0, "sceAgcDriverAgrSubmitDcb failed");
    context.SetReg(HLE::CpuRegister::Rdi, 2);
    context.SetReg(HLE::CpuRegister::Rsi, packet);
    Require(invoke("gSRnr79F8tQ") == 0, "sceAgcDriverSubmitAcb failed");
    auto stats = Libs::Agc::AgcExports::GetStats();
    Require(stats.submissions == 3, "submit shapes were not counted");

    const uint64_t commandBuffer = scratch + 0x7000;
    context.SetReg(HLE::CpuRegister::Rdi, commandBuffer);
    context.SetReg(HLE::CpuRegister::Rsi, 3);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    Require(invoke("Yw0jKSqop+E") == 0, "sceAgcDcbDrawIndexAuto failed");
    context.SetReg(HLE::CpuRegister::Rdi, commandBuffer);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    context.SetReg(HLE::CpuRegister::Rdx, 3);
    context.SetReg(HLE::CpuRegister::Rcx, 0);
    Require(invoke("B+aG9DUnTKA") == 0, "sceAgcDcbDrawIndexOffset failed");
    context.SetReg(HLE::CpuRegister::Rdi, commandBuffer);
    context.SetReg(HLE::CpuRegister::Rsi, 16);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    Require(invoke("1q1titRBL6o") == 0, "sceAgcDcbDrawIndirect failed");
    context.SetReg(HLE::CpuRegister::Rdi, commandBuffer);
    context.SetReg(HLE::CpuRegister::Rsi, 16);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    Require(invoke("t1vNu082-jM") == 0, "sceAgcDcbDrawIndexIndirect failed");

    context.SetReg(HLE::CpuRegister::Rdi, commandBuffer);
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    context.SetReg(HLE::CpuRegister::Rdx, 2);
    context.SetReg(HLE::CpuRegister::Rcx, 3);
    context.SetReg(HLE::CpuRegister::R8, 0);
    Require(invoke("k3GhuSNmBLU") == 0, "sceAgcCbDispatch failed");
    context.SetReg(HLE::CpuRegister::Rdi, commandBuffer);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    Require(invoke("CtB+A9-VxO0") == 0, "sceAgcDcbDispatchIndirect failed");
    context.SetReg(HLE::CpuRegister::Rdi, commandBuffer);
    context.SetReg(HLE::CpuRegister::Rsi, scratch + 0x7100);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    Require(invoke("j3EtxFkSIhQ") == 0, "sceAgcAcbDispatchIndirect failed");

    context.SetReg(HLE::CpuRegister::Rdi, commandBuffer);
    context.SetReg(HLE::CpuRegister::Rsi, 0x100);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    context.SetReg(HLE::CpuRegister::Rcx, 0);
    context.SetReg(HLE::CpuRegister::R8, 0xABCD);
    Require(invoke("YUeqkyT7mEQ") == 0, "sceAgcDcbSetFlip failed");
    context.SetReg(HLE::CpuRegister::Rdi, commandBuffer);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke("h9z6+0hEydk") == 0, "sceAgcSuspendPoint failed");
    stats = Libs::Agc::AgcExports::GetStats();
    Require(stats.draws == 4 && stats.dispatches == 3 && stats.flips == 1 &&
            stats.suspendPoints == 1,
        "draw/dispatch/flip/suspend shapes were not counted");

    // Fence shape: sceAgcCbReleaseMem completes an explicit label immediately.
    const uint64_t label = scratch + 0x7200;
    const uint64_t stack = scratch + 0x8000;
    writeU64(label, 0);
    writeU64(stack + 8, 2);  // data_sel: 64-bit data write
    writeU64(stack + 16, 0x123456789ABCDEF0ULL);
    context.SetReg(HLE::CpuRegister::Rsp, stack);
    context.SetReg(HLE::CpuRegister::Rdi, commandBuffer);
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    context.SetReg(HLE::CpuRegister::Rcx, 0);
    context.SetReg(HLE::CpuRegister::R8, 0);
    context.SetReg(HLE::CpuRegister::R9, label);
    Require(invoke("wr23dPKyWc0") == 0, "sceAgcCbReleaseMem failed");
    Require(readU64(label) == 0x123456789ABCDEF0ULL,
        "sceAgcCbReleaseMem did not complete the label immediately");
    stats = Libs::Agc::AgcExports::GetStats();
    Require(stats.releaseMemCalls == 1 && stats.labelsCompleted == 1,
        "release label completion was not counted");

    // sceAgcDriverInitResourceRegistration validates its memory/owner args.
    context.SetReg(HLE::CpuRegister::Rdi, 0x27B963020ULL);
    context.SetReg(HLE::CpuRegister::Rsi, 0x200000);
    context.SetReg(HLE::CpuRegister::Rdx, 0x20);
    Require(invoke("F0Y42t-3e18") == 0,
        "sceAgcDriverInitResourceRegistration failed for the PPSA03390 arguments");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("F0Y42t-3e18") == errorValue(invalidArgument),
        "sceAgcDriverInitResourceRegistration accepted a null memory range");
    context.SetReg(HLE::CpuRegister::Rdi, 0x27B963020ULL);
    context.SetReg(HLE::CpuRegister::Rsi, 0x200000);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    Require(invoke("F0Y42t-3e18") == errorValue(invalidArgument),
        "sceAgcDriverInitResourceRegistration accepted zero owners");
    Libs::Agc::AgcExports::ResetState();
}

void TestPthreadRwlock() {
    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    HLE::ModuleManager manager;
    Libs::Kernel::KernelExports::RegisterExports(manager);
    HLE::CpuContext context(*memory, HLE::Generation::Gen5);
    constexpr uint64_t scratch = 0x24000000;
    const auto flags = Core::Loader::ProgramHeaderFlags::Read |
        Core::Loader::ProgramHeaderFlags::Write;
    memory->Map(scratch, 0x4000, 0, nullptr, 0, flags);
    const auto invokeIn = [&](HLE::CpuContext& worker, const char* nid) {
        HLE::ExportedFunction function;
        Require(manager.TryGetExport(nid, HLE::Generation::Gen5, function),
            std::string("missing rwlock export ") + nid);
        const auto result = HLE::InvokeHleHandler(function, worker);
        Require(!result.threw, std::string("rwlock export threw: ") + nid);
        return result.guestRax;
    };
    const auto invoke = [&](const char* nid) { return invokeIn(context, nid); };
    const auto errorValue = [](int32_t code) {
        return static_cast<uint64_t>(static_cast<int64_t>(code));
    };
    const uint64_t invalidArgument = errorValue(
        static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT));
    const uint64_t memoryFault = errorValue(
        static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT));
    const uint64_t notFound = errorValue(
        static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND));
    const uint64_t busy = errorValue(
        static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_BUSY));
    const uint64_t deadlock = errorValue(
        static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_DEADLOCK));
    const uint64_t permissionDenied = errorValue(
        static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_PERMISSION_DENIED));
    const auto readU64 = [&](uint64_t address) {
        uint64_t value = 0;
        Require(memory->TryRead(address, reinterpret_cast<uint8_t*>(&value), sizeof(value)),
            "rwlock guest u64 read failed");
        return value;
    };
    const uint64_t attrStorage = scratch + 0x100;
    const uint64_t storage = scratch + 0x108;
    const uint64_t storage2 = scratch + 0x110;
    const uint64_t nameAddress = scratch + 0x180;
    const char name[] = "rw-diagnostics";
    Require(memory->TryWrite(nameAddress,
            reinterpret_cast<const uint8_t*>(name), sizeof(name)),
        "rwlock name was not writable");
    const uint64_t previousThread = HLE::GuestThreadExecution::CurrentGuestThreadHandle();
    HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(1);

    // Attribute init/settype/destroy; setpshared/getpshared have no registry NID.
    context.SetReg(HLE::CpuRegister::Rdi, attrStorage);
    Require(invoke("yOfGg-I1ZII") == 0 && readU64(attrStorage) != 0,
        "scePthreadRwlockattrInit did not write an attribute handle");
    context.SetReg(HLE::CpuRegister::Rdi, attrStorage);
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    Require(invoke("h-OifiouBd8") == 0,
        "scePthreadRwlockattrSettype rejected a valid type");
    context.SetReg(HLE::CpuRegister::Rsi, 3);
    Require(invoke("h-OifiouBd8") == invalidArgument,
        "scePthreadRwlockattrSettype accepted an invalid type");
    context.SetReg(HLE::CpuRegister::Rdi, attrStorage);
    Require(invoke("i2ifZ3fS2fo") == 0 && readU64(attrStorage) == 0,
        "scePthreadRwlockattrDestroy did not clear the attribute handle");
    context.SetReg(HLE::CpuRegister::Rdi, attrStorage);
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    Require(invoke("h-OifiouBd8") == invalidArgument,
        "scePthreadRwlockattrSettype accepted a destroyed attribute");

    // Named init: scePthreadRwlockInit reads the optional third-argument name
    // for diagnostics; pthread_rwlock_init uses the same storage contract.
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    context.SetReg(HLE::CpuRegister::Rdx, nameAddress);
    Require(invoke("6ULAa0fq4jA") == invalidArgument,
        "scePthreadRwlockInit accepted a null storage pointer");
    context.SetReg(HLE::CpuRegister::Rdi, storage);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    context.SetReg(HLE::CpuRegister::Rdx, nameAddress);
    Require(invoke("6ULAa0fq4jA") == 0 && readU64(storage) != 0,
        "scePthreadRwlockInitNamed did not write an rwlock handle");

    // Two readers concurrent: the main thread holds a read lock while a second
    // thread takes tryrdlock and a blocking rdlock successfully.
    context.SetReg(HLE::CpuRegister::Rdi, storage);
    Require(invoke("Ox9i0c7L5w0") == 0, "main reader could not acquire rdlock");
    std::atomic_bool readerEntered{false};
    std::atomic_bool releaseReader{false};
    uint64_t readerTryResult = 1;
    uint64_t readerBlockingResult = 1;
    uint64_t readerUnlockResult = 1;
    std::thread reader([&] {
        HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(101);
        HLE::CpuContext worker(*memory, HLE::Generation::Gen5);
        worker.SetReg(HLE::CpuRegister::Rdi, storage);
        readerTryResult = invokeIn(worker, "XD3mDeybCnk");
        if (readerTryResult == 0) {
            worker.SetReg(HLE::CpuRegister::Rdi, storage);
            readerUnlockResult = invokeIn(worker, "+L98PIbGttk");
        }
        worker.SetReg(HLE::CpuRegister::Rdi, storage);
        readerBlockingResult = invokeIn(worker, "iGjsr1WAtI0");
        readerEntered.store(true, std::memory_order_release);
        while (!releaseReader.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        worker.SetReg(HLE::CpuRegister::Rdi, storage);
        readerUnlockResult = invokeIn(worker, "+L98PIbGttk");
        HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(0);
    });
    const auto readerDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!readerEntered.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < readerDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    Require(readerEntered.load(std::memory_order_acquire) &&
            readerTryResult == 0 && readerBlockingResult == 0,
        "second reader could not hold the rwlock concurrently");
    context.SetReg(HLE::CpuRegister::Rdi, storage);
    Require(invoke("+L98PIbGttk") == 0, "main reader unlock failed");
    releaseReader.store(true, std::memory_order_release);
    reader.join();
    Require(readerUnlockResult == 0, "second reader unlock failed");

    // Writer excludes readers: a writer blocks a blocking rdlock; tryrdlock and
    // trywrlock from another thread return BUSY; self-conflicting calls return
    // DEADLOCK; non-holder unlock returns PERMISSION_DENIED.
    context.SetReg(HLE::CpuRegister::Rdi, storage);
    Require(invoke("mqdNorrB+gI") == 0, "writer could not acquire wrlock");
    std::atomic_bool blockedReaderStarted{false};
    std::atomic_bool blockedReaderFinished{false};
    uint64_t blockedReaderResult = 1;
    std::thread blockedReader([&] {
        HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(102);
        HLE::CpuContext worker(*memory, HLE::Generation::Gen5);
        blockedReaderStarted.store(true, std::memory_order_release);
        worker.SetReg(HLE::CpuRegister::Rdi, storage);
        blockedReaderResult = invokeIn(worker, "Ox9i0c7L5w0");
        blockedReaderFinished.store(true, std::memory_order_release);
        if (blockedReaderResult == 0) {
            worker.SetReg(HLE::CpuRegister::Rdi, storage);
            invokeIn(worker, "+L98PIbGttk");
        }
        HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(0);
    });
    const auto blockedReaderDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!blockedReaderStarted.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < blockedReaderDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    Require(blockedReaderStarted.load(std::memory_order_acquire) &&
            !blockedReaderFinished.load(std::memory_order_acquire),
        "writer did not block a second reader");
    HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(2);
    context.SetReg(HLE::CpuRegister::Rdi, storage);
    Require(invoke("XD3mDeybCnk") == busy,
        "tryrdlock did not return BUSY while write-held");
    context.SetReg(HLE::CpuRegister::Rdi, storage);
    Require(invoke("bIHoZCTomsI") == busy,
        "trywrlock did not return BUSY while write-held");
    context.SetReg(HLE::CpuRegister::Rdi, storage);
    Require(invoke("+L98PIbGttk") == permissionDenied,
        "non-holder unlock of write-held rwlock did not return PERMISSION_DENIED");
    HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(1);
    context.SetReg(HLE::CpuRegister::Rdi, storage);
    Require(invoke("mqdNorrB+gI") == deadlock,
        "recursive wrlock did not return DEADLOCK");
    context.SetReg(HLE::CpuRegister::Rdi, storage);
    Require(invoke("Ox9i0c7L5w0") == deadlock,
        "writer rdlock did not return DEADLOCK");
    context.SetReg(HLE::CpuRegister::Rdi, storage);
    Require(invoke("+L98PIbGttk") == 0, "writer unlock failed");
    blockedReader.join();
    Require(blockedReaderResult == 0 &&
            blockedReaderFinished.load(std::memory_order_acquire),
        "blocked reader did not wake after writer unlock");

    // A writer blocks while a reader holds the lock, then acquires on release.
    context.SetReg(HLE::CpuRegister::Rdi, storage);
    Require(invoke("Ox9i0c7L5w0") == 0, "reader could not acquire for writer wait");
    std::atomic_bool waitingWriterStarted{false};
    std::atomic_bool waitingWriterFinished{false};
    uint64_t waitingWriterResult = 1;
    std::thread waitingWriter([&] {
        HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(103);
        HLE::CpuContext worker(*memory, HLE::Generation::Gen5);
        waitingWriterStarted.store(true, std::memory_order_release);
        worker.SetReg(HLE::CpuRegister::Rdi, storage);
        waitingWriterResult = invokeIn(worker, "sIlRvQqsN2Y");
        waitingWriterFinished.store(true, std::memory_order_release);
        if (waitingWriterResult == 0) {
            worker.SetReg(HLE::CpuRegister::Rdi, storage);
            invokeIn(worker, "EgmLo6EWgso");
        }
        HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(0);
    });
    const auto writerDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!waitingWriterStarted.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < writerDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    Require(waitingWriterStarted.load(std::memory_order_acquire) &&
            !waitingWriterFinished.load(std::memory_order_acquire),
        "writer did not wait for an existing reader");
    context.SetReg(HLE::CpuRegister::Rdi, storage);
    Require(invoke("+L98PIbGttk") == 0, "reader unlock before writer wake failed");
    waitingWriter.join();
    Require(waitingWriterResult == 0 &&
            waitingWriterFinished.load(std::memory_order_acquire),
        "waiting writer did not acquire after reader unlock");

    // Reader non-holder unlock and unlock of an unlocked rwlock.
    context.SetReg(HLE::CpuRegister::Rdi, storage);
    Require(invoke("Ox9i0c7L5w0") == 0, "reader lock before non-holder unlock failed");
    HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(2);
    context.SetReg(HLE::CpuRegister::Rdi, storage);
    Require(invoke("+L98PIbGttk") == permissionDenied,
        "non-holder reader unlock did not return PERMISSION_DENIED");
    HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(1);
    context.SetReg(HLE::CpuRegister::Rdi, storage);
    Require(invoke("+L98PIbGttk") == 0,
        "reader unlock failed after rejected non-holder unlock");
    context.SetReg(HLE::CpuRegister::Rdi, storage);
    Require(invoke("+L98PIbGttk") == permissionDenied,
        "unlock of an unlocked rwlock did not return PERMISSION_DENIED");

    // Destroy while read-held or write-held returns BUSY; destroy clears the
    // handle and a second destroy returns NOT_FOUND.
    context.SetReg(HLE::CpuRegister::Rdi, storage2);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    Require(invoke("ytQULN-nhL4") == 0, "pthread_rwlock_init failed");
    context.SetReg(HLE::CpuRegister::Rdi, storage2);
    Require(invoke("Ox9i0c7L5w0") == 0, "reader lock for destroy busy test failed");
    context.SetReg(HLE::CpuRegister::Rdi, storage2);
    Require(invoke("BB+kb08Tl9A") == busy,
        "destroy while read-held did not return BUSY");
    context.SetReg(HLE::CpuRegister::Rdi, storage2);
    Require(invoke("+L98PIbGttk") == 0, "reader unlock for destroy test failed");
    context.SetReg(HLE::CpuRegister::Rdi, storage2);
    Require(invoke("mqdNorrB+gI") == 0, "writer lock for destroy busy test failed");
    context.SetReg(HLE::CpuRegister::Rdi, storage2);
    Require(invoke("BB+kb08Tl9A") == busy,
        "destroy while write-held did not return BUSY");
    context.SetReg(HLE::CpuRegister::Rdi, storage2);
    Require(invoke("+L98PIbGttk") == 0, "writer unlock for destroy test failed");
    context.SetReg(HLE::CpuRegister::Rdi, storage2);
    Require(invoke("1471ajPzxh0") == 0 && readU64(storage2) == 0,
        "pthread_rwlock_destroy did not clear the handle");
    context.SetReg(HLE::CpuRegister::Rdi, storage2);
    Require(invoke("1471ajPzxh0") == notFound,
        "destroy of an already destroyed rwlock did not return NOT_FOUND");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("BB+kb08Tl9A") == invalidArgument,
        "destroy of null rwlock storage did not return INVALID_ARGUMENT");
    context.SetReg(HLE::CpuRegister::Rdi, 0x600000000000ULL);
    Require(invoke("BB+kb08Tl9A") == memoryFault,
        "destroy of unwritable rwlock storage did not return MEMORY_FAULT");

    HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(previousThread);
}

void TestPthreadMutexRecursion() {
    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    HLE::ModuleManager manager;
    Libs::Kernel::KernelExports::RegisterExports(manager);
    Libs::Kernel::RuntimeCompat::Register(manager);
    HLE::CpuContext context(*memory, HLE::Generation::Gen5);
    constexpr uint64_t scratch = 0x22000000;
    const auto flags = Core::Loader::ProgramHeaderFlags::Read |
        Core::Loader::ProgramHeaderFlags::Write;
    memory->Map(scratch, 0x4000, 0, nullptr, 0, flags);
    const auto invoke = [&](const char* nid) {
        HLE::ExportedFunction function;
        Require(manager.TryGetExport(nid, HLE::Generation::Gen5, function),
            std::string("missing export ") + nid);
        const auto result = HLE::InvokeHleHandler(function, context);
        Require(!result.threw, std::string("export threw: ") + nid);
        return result.guestRax;
    };
    const auto errorValue = [](int32_t code) {
        return static_cast<uint64_t>(static_cast<int64_t>(code));
    };
    const uint64_t permissionDenied = errorValue(
        static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_PERMISSION_DENIED));
    const uint64_t attrAddress = scratch + 0x100;
    const uint64_t mutexStorage = scratch + 0x110;
    const uint64_t previousThread = HLE::GuestThreadExecution::CurrentGuestThreadHandle();
    HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(1);

    context.SetReg(HLE::CpuRegister::Rdi, attrAddress);
    context.SetReg(HLE::CpuRegister::Rsi, 2); // PTHREAD_MUTEX_RECURSIVE
    Require(invoke("iMp8QpE+XO4") == 0, "scePthreadMutexattrSettype failed");
    int32_t type = 0;
    Require(memory->TryRead(attrAddress, reinterpret_cast<uint8_t*>(&type), sizeof(type)) && type == 2,
        "mutex attribute type was not stored");
    context.SetReg(HLE::CpuRegister::Rdi, mutexStorage);
    context.SetReg(HLE::CpuRegister::Rsi, attrAddress);
    Require(invoke("cmo1RIYva9o") == 0, "scePthreadMutexInit failed");
    uint64_t objectHandle = 0;
    Require(memory->TryRead(mutexStorage, reinterpret_cast<uint8_t*>(&objectHandle), sizeof(objectHandle)) &&
            objectHandle != 0,
        "scePthreadMutexInit did not write a handle");

    // Recursive depth 2: both unlocks must succeed and keep ownership until
    // the depth reaches zero, matching Kyty and SharpEmu.
    context.SetReg(HLE::CpuRegister::Rdi, mutexStorage);
    Require(invoke("9UK1vLZQft4") == 0 && invoke("9UK1vLZQft4") == 0,
        "recursive mutex lock did not nest");
    context.SetReg(HLE::CpuRegister::Rdi, mutexStorage);
    Require(invoke("tn3VlD0hG60") == 0 && invoke("tn3VlD0hG60") == 0,
        "recursive mutex unlock failed at nested depth");

    // Unlock of an unlocked mutex: Layra and Kyty return PERMISSION_DENIED.
    context.SetReg(HLE::CpuRegister::Rdi, mutexStorage);
    Require(invoke("tn3VlD0hG60") == permissionDenied,
        "unlock of an unlocked mutex did not return PERMISSION_DENIED");

    // Non-owner unlock: both Kyty and SharpEmu return PERMISSION_DENIED.
    context.SetReg(HLE::CpuRegister::Rdi, mutexStorage);
    Require(invoke("9UK1vLZQft4") == 0, "mutex lock before non-owner unlock failed");
    HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(2);
    context.SetReg(HLE::CpuRegister::Rdi, mutexStorage);
    Require(invoke("tn3VlD0hG60") == permissionDenied,
        "non-owner unlock did not return PERMISSION_DENIED");
    HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(1);
    context.SetReg(HLE::CpuRegister::Rdi, mutexStorage);
    Require(invoke("tn3VlD0hG60") == 0,
        "owner unlock failed after a rejected non-owner unlock");
    HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(previousThread);
}

void TestKernelFileExports() {
    namespace fs = std::filesystem;
    auto root = fs::temp_directory_path() /
        ("layra_hle_kernel_files_" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code ignored;
    fs::create_directories(root, ignored);
    Require(!ignored && fs::is_directory(root),
        "could not create the kernel file export test root");
    {
        std::ofstream asset(root / "data.bin", std::ios::binary);
        asset << "hello";
    }
    auto files = std::make_shared<Libs::Kernel::GuestFileSystem>();
    std::string mountError;
    Require(files->ConfigureMounts({{"/app0", root, true}}, mountError),
        "could not configure guest filesystem mounts: " + mountError);
    HLE::ModuleManager manager;
    Libs::Kernel::KernelFileExports::RegisterExports(manager, files);
    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    constexpr uint64_t scratch = 0x23000000;
    const auto flags = Core::Loader::ProgramHeaderFlags::Read |
        Core::Loader::ProgramHeaderFlags::Write;
    memory->Map(scratch, 0x4000, 0, nullptr, 0, flags);
    HLE::CpuContext context(*memory, HLE::Generation::Gen5);
    context.fsBase = scratch + 0x3000;
    const auto invoke = [&](const char* nid) {
        HLE::ExportedFunction function;
        Require(manager.TryGetExport(nid, HLE::Generation::Gen5, function),
            std::string("missing export ") + nid);
        const auto result = HLE::InvokeHleHandler(function, context);
        Require(!result.threw, std::string("export threw: ") + nid);
        return result.guestRax;
    };
    const auto readErrno = [&]() {
        int32_t value = 0;
        Require(memory->TryRead(context.fsBase + 0x40,
                reinterpret_cast<uint8_t*>(&value), sizeof(value)),
            "guest errno slot was not readable");
        return value;
    };
    const char path[] = "/app0/data.bin";
    Require(memory->TryWrite(scratch + 0x100,
            reinterpret_cast<const uint8_t*>(path), sizeof(path)),
        "guest path was not writable");
    const uint64_t openPath = scratch + 0x100;
    const uint64_t readBuffer = scratch + 0x200;
    context.SetReg(HLE::CpuRegister::Rdi, openPath);
    context.SetReg(HLE::CpuRegister::Rsi, 0); // O_RDONLY
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    const uint64_t fd = invoke("6c3rCVE-fTU");
    Require(fd > 0, "_open did not return a guest descriptor");

    context.SetReg(HLE::CpuRegister::Rdi, fd);
    context.SetReg(HLE::CpuRegister::Rsi, readBuffer);
    context.SetReg(HLE::CpuRegister::Rdx, 5);
    Require(invoke("DRuBt2pvICk") == 5, "_read did not return the byte count");
    char contents[5]{};
    Require(memory->TryRead(readBuffer, reinterpret_cast<uint8_t*>(contents), sizeof(contents)) &&
            std::memcmp(contents, "hello", sizeof(contents)) == 0,
        "_read returned the wrong file contents");

    // EOF returns 0; a zero-length read with a null buffer succeeds.
    context.SetReg(HLE::CpuRegister::Rdi, fd);
    context.SetReg(HLE::CpuRegister::Rsi, readBuffer);
    context.SetReg(HLE::CpuRegister::Rdx, 5);
    Require(invoke("DRuBt2pvICk") == 0, "_read at EOF did not return 0");

    // Open a second descriptor to prove a null buffer faults without consuming
    // data (KernelRead rolls the host position back).
    context.SetReg(HLE::CpuRegister::Rdi, openPath);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    const uint64_t secondFd = invoke("6c3rCVE-fTU");
    Require(secondFd > 0 && secondFd != fd, "_open did not return a distinct descriptor");
    context.SetReg(HLE::CpuRegister::Rdi, secondFd);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    context.SetReg(HLE::CpuRegister::Rdx, 5);
    Require(invoke("DRuBt2pvICk") == static_cast<uint64_t>(-1) && readErrno() == EFAULT,
        "_read with a null buffer did not report EFAULT");
    context.SetReg(HLE::CpuRegister::Rdi, secondFd);
    context.SetReg(HLE::CpuRegister::Rsi, readBuffer);
    context.SetReg(HLE::CpuRegister::Rdx, 5);
    Require(invoke("DRuBt2pvICk") == 5,
        "_read after a faulted write did not preserve the file position");

    context.SetReg(HLE::CpuRegister::Rdi, secondFd);
    Require(invoke("NNtFaKJbPt0") == 0, "_close failed for the second descriptor");
    context.SetReg(HLE::CpuRegister::Rdi, fd);
    Require(invoke("NNtFaKJbPt0") == 0, "_close failed for the first descriptor");
    context.SetReg(HLE::CpuRegister::Rdi, fd);
    Require(invoke("NNtFaKJbPt0") == static_cast<uint64_t>(-1) && readErrno() == EBADF,
        "_close did not reject an already-closed descriptor");

    // POSIX aliases: open (wuCroIGjt2g), read (AqBioC2vF3I), stat
    // (E6ao34wPw+U), fstat (mqQMh1zPPT8), _fstat (A0O5kF5x4LQ) and close
    // (bY-PO6JhzhQ). They share the reviewed kernel handlers and report -1 with
    // the guest errno on failure.
    context.SetReg(HLE::CpuRegister::Rdi, openPath);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    const uint64_t posixFd = invoke("wuCroIGjt2g");
    Require(posixFd > 0, "POSIX open did not return a guest descriptor");
    context.SetReg(HLE::CpuRegister::Rdi, posixFd);
    context.SetReg(HLE::CpuRegister::Rsi, readBuffer);
    context.SetReg(HLE::CpuRegister::Rdx, 5);
    Require(invoke("AqBioC2vF3I") == 5, "POSIX read did not return the byte count");
    std::memset(contents, 0, sizeof(contents));
    Require(memory->TryRead(readBuffer, reinterpret_cast<uint8_t*>(contents), sizeof(contents)) &&
            std::memcmp(contents, "hello", sizeof(contents)) == 0,
        "POSIX read returned the wrong file contents");
    const uint64_t posixStatBuffer = scratch + 0x400;
    context.SetReg(HLE::CpuRegister::Rdi, openPath);
    context.SetReg(HLE::CpuRegister::Rsi, posixStatBuffer);
    Require(invoke("E6ao34wPw+U") == 0, "POSIX stat failed for an existing file");
    context.SetReg(HLE::CpuRegister::Rdi, posixFd);
    context.SetReg(HLE::CpuRegister::Rsi, posixStatBuffer);
    Require(invoke("mqQMh1zPPT8") == 0, "POSIX fstat failed for an open descriptor");
    context.SetReg(HLE::CpuRegister::Rdi, posixFd);
    context.SetReg(HLE::CpuRegister::Rsi, posixStatBuffer);
    Require(invoke("A0O5kF5x4LQ") == 0, "POSIX _fstat failed for an open descriptor");
    context.SetReg(HLE::CpuRegister::Rdi, posixFd);
    Require(invoke("bY-PO6JhzhQ") == 0, "POSIX close failed for an open descriptor");
    context.SetReg(HLE::CpuRegister::Rdi, posixFd);
    Require(invoke("bY-PO6JhzhQ") == static_cast<uint64_t>(-1) && readErrno() == EBADF,
        "POSIX close did not reject an already-closed descriptor");
    const char missingPath[] = "/app0/missing.bin";
    Require(memory->TryWrite(scratch + 0x140,
            reinterpret_cast<const uint8_t*>(missingPath), sizeof(missingPath)),
        "guest missing path was not writable");
    context.SetReg(HLE::CpuRegister::Rdi, scratch + 0x140);
    context.SetReg(HLE::CpuRegister::Rsi, posixStatBuffer);
    Require(invoke("E6ao34wPw+U") == static_cast<uint64_t>(-1) && readErrno() == ENOENT,
        "POSIX stat did not report ENOENT for a missing file");

    // sceKernelAprResolveFilepathsToIdsAndFileSizes: resolves a mounted path
    // to a synthetic stable id and the host file size.
    const auto errorValue = [](int32_t code) {
        return static_cast<uint64_t>(static_cast<int64_t>(code));
    };
    const uint64_t aprList = scratch + 0x500;
    const uint64_t aprIds = scratch + 0x520;
    const uint64_t aprSizes = scratch + 0x530;
    const uint64_t aprErrorIndex = scratch + 0x540;
    Require(memory->TryWrite(aprList,
            reinterpret_cast<const uint8_t*>(&openPath), sizeof(openPath)),
        "APR path list was not writable");
    context.SetReg(HLE::CpuRegister::Rdi, aprList);
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    context.SetReg(HLE::CpuRegister::Rdx, aprIds);
    context.SetReg(HLE::CpuRegister::Rcx, aprSizes);
    context.SetReg(HLE::CpuRegister::R8, aprErrorIndex);
    Require(invoke("gEpBkcwxUjw") == 0, "APR resolve failed for an existing file");
    uint32_t aprId = 0xFFFFFFFFu;
    uint64_t aprSize = 0;
    Require(memory->TryRead(aprIds, reinterpret_cast<uint8_t*>(&aprId), sizeof(aprId)) &&
            aprId != 0xFFFFFFFFu,
        "APR resolve did not return a file id");
    Require(memory->TryRead(aprSizes, reinterpret_cast<uint8_t*>(&aprSize), sizeof(aprSize)) &&
            aprSize == 5,
        "APR resolve did not return the file size");
    context.SetReg(HLE::CpuRegister::Rdi, aprList);
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    context.SetReg(HLE::CpuRegister::Rdx, aprIds);
    context.SetReg(HLE::CpuRegister::Rcx, aprSizes);
    context.SetReg(HLE::CpuRegister::R8, aprErrorIndex);
    Require(invoke("gEpBkcwxUjw") == 0, "APR resolve failed on the second call");
    uint32_t secondAprId = 0;
    Require(memory->TryRead(aprIds, reinterpret_cast<uint8_t*>(&secondAprId), sizeof(secondAprId)) &&
            secondAprId == aprId,
        "APR resolve did not keep a stable file id for the same path");
    const uint64_t missingPathAddress = scratch + 0x140;
    Require(memory->TryWrite(aprList,
            reinterpret_cast<const uint8_t*>(&missingPathAddress), sizeof(missingPathAddress)),
        "APR missing path list was not writable");
    context.SetReg(HLE::CpuRegister::Rdi, aprList);
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    context.SetReg(HLE::CpuRegister::Rdx, aprIds);
    context.SetReg(HLE::CpuRegister::Rcx, aprSizes);
    context.SetReg(HLE::CpuRegister::R8, aprErrorIndex);
    Require(invoke("gEpBkcwxUjw") == static_cast<uint64_t>(-1) && readErrno() == ENOENT,
        "APR resolve did not report ENOENT for a missing path");
    uint64_t missingSize = 1;
    uint32_t missingIndex = 0xFFFFFFFFu;
    uint32_t missingId = 0;
    Require(memory->TryRead(aprSizes, reinterpret_cast<uint8_t*>(&missingSize), sizeof(missingSize)) &&
            missingSize == 0 &&
            memory->TryRead(aprErrorIndex, reinterpret_cast<uint8_t*>(&missingIndex), sizeof(missingIndex)) &&
            missingIndex == 0 &&
            memory->TryRead(aprIds, reinterpret_cast<uint8_t*>(&missingId), sizeof(missingId)) &&
            missingId == 0xFFFFFFFFu,
        "APR resolve did not write the miss shape (sentinel id, zero size, index 0)");
    context.SetReg(HLE::CpuRegister::Rdi, aprList);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke("gEpBkcwxUjw") == errorValue(static_cast<int32_t>(
            HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT)) && readErrno() == EINVAL,
        "APR resolve did not reject a zero path count");

    files->CloseHandles();
    fs::remove_all(root, ignored);
}

void TestAioAndNpExports() {
    HLE::ModuleManager manager;
    Libs::Kernel::RuntimeCompat::Register(manager);
    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    constexpr uint64_t scratch = 0x23000000;
    const auto flags = Core::Loader::ProgramHeaderFlags::Read |
        Core::Loader::ProgramHeaderFlags::Write;
    memory->Map(scratch, 0x4000, 0, nullptr, 0, flags);
    HLE::CpuContext context(*memory, HLE::Generation::Gen5);
    const auto invoke = [&](const char* nid) {
        HLE::ExportedFunction function;
        Require(manager.TryGetExport(nid, HLE::Generation::Gen5, function),
            std::string("missing export ") + nid);
        const auto result = HLE::InvokeHleHandler(function, context);
        Require(!result.threw, std::string("export threw: ") + nid);
        return result.guestRax;
    };
    const auto errorValue = [](int32_t code) {
        return static_cast<uint64_t>(static_cast<int64_t>(code));
    };
    const uint64_t invalidArgument = errorValue(
        static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT));
    const uint64_t memoryFault = errorValue(
        static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT));

    // sceKernelAioInitializeParam zeroes the 0x3C-byte init block.
    const uint64_t aioParam = scratch + 0x100;
    uint8_t aioBytes[0x3C];
    std::memset(aioBytes, 0xAA, sizeof(aioBytes));
    Require(memory->TryWrite(aioParam, aioBytes, sizeof(aioBytes)),
        "AIO parameter block was not writable");
    context.SetReg(HLE::CpuRegister::Rdi, aioParam);
    Require(invoke("nu4a0-arQis") == 0, "sceKernelAioInitializeParam failed");
    bool aioZeroed = memory->TryRead(aioParam, aioBytes, sizeof(aioBytes));
    for (const uint8_t byte : aioBytes) aioZeroed = aioZeroed && byte == 0;
    Require(aioZeroed,
        "sceKernelAioInitializeParam did not zero the 0x3C-byte init block");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("nu4a0-arQis") == invalidArgument,
        "sceKernelAioInitializeParam accepted a null parameter");
    context.SetReg(HLE::CpuRegister::Rdi, scratch + 0x8000);
    Require(invoke("nu4a0-arQis") == memoryFault,
        "sceKernelAioInitializeParam did not report an unwritable parameter");

    // sceKernelAioInitializeImpl validates (param, size=0x3C).
    context.SetReg(HLE::CpuRegister::Rdi, aioParam);
    context.SetReg(HLE::CpuRegister::Rsi, 0x3C);
    Require(invoke("vYU8P9Td2Zo") == 0,
        "sceKernelAioInitializeImpl rejected the 0x3C-byte parameter size");
    context.SetReg(HLE::CpuRegister::Rsi, 0x3B);
    Require(invoke("vYU8P9Td2Zo") == invalidArgument,
        "sceKernelAioInitializeImpl accepted a short parameter block");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, 0x3C);
    Require(invoke("vYU8P9Td2Zo") == invalidArgument,
        "sceKernelAioInitializeImpl accepted a null parameter");

    // sceNpDeleteRequest forgets a recorded async result and returns 0.
    context.SetReg(HLE::CpuRegister::Rdi, 1);
    context.SetReg(HLE::CpuRegister::Rsi, 0x10000000);
    Require(invoke("KfGZg2y73oM") != 0,
        "sceNpCheckNpReachability unexpectedly succeeded for the delete fixture");
    context.SetReg(HLE::CpuRegister::Rdi, 1);
    Require(invoke("S7QTn72PrDw") == 0,
        "sceNpDeleteRequest did not return success");
    const uint64_t pollResult = scratch + 0x200;
    context.SetReg(HLE::CpuRegister::Rdi, 1);
    context.SetReg(HLE::CpuRegister::Rsi, pollResult);
    Require(invoke("uqcPJLWL08M") == 0,
        "sceNpPollAsync failed after request deletion");
    int32_t storedResult = -1;
    Require(memory->TryRead(pollResult, reinterpret_cast<uint8_t*>(&storedResult), sizeof(storedResult)) &&
            storedResult == 0,
        "sceNpDeleteRequest did not clear the stored async request result");
}

void TestSystemServiceExport() {
    HLE::ModuleManager manager;
    Libs::SystemService::SystemServiceExports::RegisterExports(manager);
    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    HLE::CpuContext context(*memory, HLE::Generation::Gen5);
    HLE::ExportedFunction function;
    Require(manager.TryGetExport("Vo5V8KAwCmk", HLE::Generation::Gen5, function),
        "sceSystemServiceHideSplashScreen (Vo5V8KAwCmk) was not registered");
    const auto result = HLE::InvokeHleHandler(function, context);
    Require(!result.threw && result.guestRax == 0,
        "sceSystemServiceHideSplashScreen did not return 0");
}

void TestPthreadAttrGet() {
    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    HLE::ModuleManager manager;
    Libs::Kernel::RuntimeCompat::Register(manager);
    HLE::CpuContext context(*memory, HLE::Generation::Gen5);
    HLE::ExportedFunction function;
    Require(manager.TryGetExport("x1X76arYMxU", HLE::Generation::Gen5, function),
        "scePthreadAttrGet export was not registered");
    const auto invoke = [&]() {
        const auto result = HLE::InvokeHleHandler(function, context);
        Require(!result.threw, "scePthreadAttrGet threw");
        return result.guestRax;
    };
    constexpr uint64_t scratch = 0x25000000;
    memory->Map(scratch, 0x4000, 0, nullptr, 0,
        Core::Loader::ProgramHeaderFlags::Read | Core::Loader::ProgramHeaderFlags::Write);
    const auto invalidArgument = static_cast<uint64_t>(
        static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT));
    const auto memoryFault = static_cast<uint64_t>(
        static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT));

    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, scratch);
    Require(invoke() == invalidArgument, "null thread did not return INVALID_ARGUMENT");
    context.SetReg(HLE::CpuRegister::Rdi, 0x12345000);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke() == invalidArgument, "null attr pointer did not return INVALID_ARGUMENT");
    context.SetReg(HLE::CpuRegister::Rsi, 0x600000000000ULL);
    Require(invoke() == memoryFault, "unwritable attr pointer did not return MEMORY_FAULT");

    const auto previousScheduler = HLE::GuestThreadExecution::GetScheduler();
    auto scheduler = std::make_shared<PthreadAttrTestScheduler>();
    constexpr uint64_t threadHandle = 0x12345000;
    constexpr uint64_t stackBase = 0x7FFFA8000000ULL;
    constexpr uint64_t stackSize = 0x200000;
    scheduler->stackBounds[threadHandle] = {stackBase, stackSize};
    HLE::GuestThreadExecution::SetScheduler(scheduler);
    const uint64_t attrAddress = scratch + 0x100;
    const uint64_t zero = 0;
    Require(memory->TryWrite(attrAddress, reinterpret_cast<const uint8_t*>(&zero), 8),
        "attr output slot was not writable");
    context.SetReg(HLE::CpuRegister::Rdi, threadHandle);
    context.SetReg(HLE::CpuRegister::Rsi, attrAddress);
    Require(invoke() == 0, "valid scePthreadAttrGet failed with scheduler stack bounds");
    uint64_t attrHandle = 0;
    Require(memory->TryRead(attrAddress, reinterpret_cast<uint8_t*>(&attrHandle), 8) &&
            attrHandle != 0,
        "scePthreadAttrGet did not fill the guest attr handle");
    Libs::Kernel::RuntimeCompat::PthreadAttrState state;
    Require(Libs::Kernel::RuntimeCompat::TryGetPthreadAttrState(attrHandle, state),
        "scePthreadAttrGet did not publish attr state");
    Require(state.affinityMask == 0x7F && state.detachState == 0 &&
            state.stackAddress == stackBase && state.stackSize == stackSize &&
            state.guardSize == 0x1000 && state.inheritSched == 4 &&
            state.schedPolicy == 1 && state.schedPriority == 700 && state.soloSched == 0,
        "scePthreadAttrGet filled the wrong thread attributes");

    // An unknown nonzero thread without scheduler bounds keeps the defaults.
    const uint64_t defaultAttrAddress = scratch + 0x108;
    context.SetReg(HLE::CpuRegister::Rdi, 0x12345001);
    context.SetReg(HLE::CpuRegister::Rsi, defaultAttrAddress);
    Require(invoke() == 0, "scePthreadAttrGet rejected a valid nonzero thread");
    uint64_t defaultHandle = 0;
    Require(memory->TryRead(defaultAttrAddress, reinterpret_cast<uint8_t*>(&defaultHandle), 8) &&
            defaultHandle != 0 && defaultHandle != attrHandle,
        "scePthreadAttrGet reused the first synthetic attr handle");
    Require(Libs::Kernel::RuntimeCompat::TryGetPthreadAttrState(defaultHandle, state) &&
            state.stackAddress == 0 && state.stackSize == 0x100000,
        "default stack attributes were not preserved");

    // The current thread without scheduler bounds uses the bounded native stack fallback.
    HLE::GuestThreadExecution::SetScheduler(nullptr);
    const uint64_t previousCurrent = HLE::GuestThreadExecution::CurrentGuestThreadHandle();
    constexpr uint64_t currentHandle = 0x12345002;
    HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(currentHandle);
    const uint64_t fallbackAttrAddress = scratch + 0x110;
    context.SetReg(HLE::CpuRegister::Rsp, 0x7FFFF01FB000ULL);
    context.SetReg(HLE::CpuRegister::Rdi, currentHandle);
    context.SetReg(HLE::CpuRegister::Rsi, fallbackAttrAddress);
    Require(invoke() == 0, "scePthreadAttrGet current-thread fallback failed");
    uint64_t fallbackHandle = 0;
    Require(memory->TryRead(fallbackAttrAddress, reinterpret_cast<uint8_t*>(&fallbackHandle), 8) &&
            Libs::Kernel::RuntimeCompat::TryGetPthreadAttrState(fallbackHandle, state) &&
            state.stackAddress == 0x7FFFF0000000ULL && state.stackSize == 0x200000,
        "native stack fallback did not fill the expected stack bounds");
    HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(previousCurrent);
    HLE::GuestThreadExecution::SetScheduler(previousScheduler);
}

void TestTlsGetAddr() {
    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    Core::Loader::GuestTlsManager tls;
    const std::vector<uint8_t> templateData{
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    tls.RegisterModule(1, templateData, 16, 16, 0);
    auto threadA = tls.CreateThreadContext(memory);
    auto threadB = tls.CreateThreadContext(memory);

    HLE::ModuleManager manager;
    Libs::Kernel::RuntimeCompat::Register(manager);
    HLE::ExportedFunction function;
    Require(manager.TryGetExport("vNe1w4diLCs", HLE::Generation::Gen5, function),
        "__tls_get_addr NID was not registered");
    Require(function.name == "__tls_get_addr" && function.libraryName == "libKernel",
        "__tls_get_addr export identity was wrong");

    constexpr uint64_t scratch = 0x24000000;
    memory->Map(scratch, 0x2000, 0, nullptr, 0,
        Core::Loader::ProgramHeaderFlags::Read | Core::Loader::ProgramHeaderFlags::Write);
    HLE::CpuContext contextA(*memory, HLE::Generation::Gen5);
    HLE::CpuContext contextB(*memory, HLE::Generation::Gen5);
    contextA.fsBase = threadA->ThreadPointer();
    contextB.fsBase = threadB->ThreadPointer();
    contextA.tlsAddressResolver = [threadA](uint32_t id, uint64_t offset) {
        return threadA->ResolveAddress(id, offset);
    };
    contextB.tlsAddressResolver = [threadB](uint32_t id, uint64_t offset) {
        return threadB->ResolveAddress(id, offset);
    };

    const auto resolve = [&](HLE::CpuContext& context, uint64_t moduleId,
                             uint64_t offset, bool& successful) {
        const uint64_t descriptor[2]{moduleId, offset};
        Require(memory->TryWrite(scratch, reinterpret_cast<const uint8_t*>(descriptor),
                                 sizeof(descriptor)), "TLS descriptor was not writable");
        context.SetReg(HLE::CpuRegister::Rdi, scratch);
        const auto result = HLE::InvokeHleHandler(function, context);
        Require(!result.threw, "__tls_get_addr threw: " + result.error);
        successful = result.guestRax != 0;
        return result.guestRax;
    };

    bool ok = false;
    const uint64_t baseA = resolve(contextA, 1, 0, ok);
    Require(ok, "__tls_get_addr did not resolve the startup TLS module for thread A");
    const uint64_t baseB = resolve(contextB, 1, 0, ok);
    Require(ok && baseB != baseA && (baseA > baseB ? baseA - baseB : baseB - baseA) >= 16,
        "threads did not receive distinct TLS blocks");

    std::array<uint8_t, 16> dataA{}, dataB{};
    Require(memory->TryRead(baseA, dataA.data(), dataA.size()) &&
            memory->TryRead(baseB, dataB.data(), dataB.size()),
        "TLS blocks were not readable");
    for (size_t i = 0; i < templateData.size(); ++i) {
        Require(dataA[i] == templateData[i] && dataB[i] == templateData[i],
            "PT_TLS template data was not copied into both thread blocks");
    }
    for (size_t i = templateData.size(); i < dataA.size(); ++i) {
        Require(dataA[i] == 0 && dataB[i] == 0,
            "TLS zero-filled tail was not cleared in both thread blocks");
    }

    const uint64_t offsetA = resolve(contextA, 1, 4, ok);
    Require(ok && offsetA == baseA + 4, "__tls_get_addr did not apply the module offset");
    const uint64_t offsetB = resolve(contextB, 1, 4, ok);
    Require(ok && offsetB == baseB + 4, "__tls_get_addr did not apply thread B's offset");
    const uint8_t markerA = 0xAA;
    const uint8_t markerB = 0x55;
    Require(memory->TryWrite(offsetA, &markerA, 1) && memory->TryWrite(offsetB, &markerB, 1),
        "resolved TLS addresses were not writable");
    Require(memory->TryRead(baseA, dataA.data(), dataA.size()) &&
            memory->TryRead(baseB, dataB.data(), dataB.size()),
        "TLS blocks were not readable after writes");
    Require(dataA[4] == markerA && dataB[4] == markerB && dataA[5] == 0x66 && dataB[5] == 0x66,
        "TLS writes were not isolated per thread");

    const auto invalidArgument = static_cast<uint64_t>(
        static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT));
    const auto memoryFault = static_cast<uint64_t>(
        static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT));
    contextA.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(HLE::InvokeHleHandler(function, contextA).guestRax == invalidArgument,
        "null TLS descriptor did not return INVALID_ARGUMENT");
    contextA.SetReg(HLE::CpuRegister::Rdi, scratch + 0x1FFC);
    Require(HLE::InvokeHleHandler(function, contextA).guestRax == memoryFault,
        "unreadable TLS descriptor did not return MEMORY_FAULT");
    Require(resolve(contextA, 0, 0, ok) == 0 && !ok,
        "reserved TLS module id zero returned a fake pointer");
    Require(resolve(contextA, 99, 0, ok) == 0 && !ok,
        "unknown TLS module id returned a fake pointer");
    Require(resolve(contextA, 1, 16, ok) == 0 && !ok,
        "out-of-range TLS offset returned a fake pointer");

    // A module registered after the threads exist is materialized from its
    // PT_TLS image on first use in each thread context.
    const std::vector<uint8_t> lateTemplate{0xDE, 0xAD, 0xBE, 0xEF};
    tls.RegisterModule(2, lateTemplate, 16, 16, 0);
    const uint64_t lateA = resolve(contextA, 2, 0, ok);
    Require(ok, "late TLS module was not materialized for thread A");
    const uint64_t lateB = resolve(contextB, 2, 0, ok);
    Require(ok && lateA != lateB && lateA != baseA && lateB != baseB,
        "late TLS module did not allocate distinct per-thread blocks");
    std::array<uint8_t, 4> lateBytesA{}, lateBytesB{};
    Require(memory->TryRead(lateA, lateBytesA.data(), lateBytesA.size()) &&
            memory->TryRead(lateB, lateBytesB.data(), lateBytesB.size()),
        "late TLS blocks were not readable");
    for (size_t i = 0; i < lateTemplate.size(); ++i) {
        Require(lateBytesA[i] == lateTemplate[i] && lateBytesB[i] == lateTemplate[i],
            "late TLS module did not copy its PT_TLS template data");
    }
    const uint8_t lateMarkerA = 0x01;
    const uint8_t lateMarkerB = 0x02;
    Require(memory->TryWrite(lateA + 1, &lateMarkerA, 1) &&
            memory->TryWrite(lateB + 1, &lateMarkerB, 1) &&
            memory->TryRead(lateA, lateBytesA.data(), lateBytesA.size()) &&
            memory->TryRead(lateB, lateBytesB.data(), lateBytesB.size()),
        "late TLS blocks were not writable");
    Require(lateBytesA[1] == lateMarkerA && lateBytesB[1] == lateMarkerB,
        "late TLS writes were not isolated per thread");
}

void TestHleDataSymbols() {
    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    HLE::HleDataSymbols symbols;
    std::string error;
    Require(symbols.Initialize(*memory, "eboot.bin", error), "HLE data page init failed: " + error);

    uint64_t guard = 0;
    Require(symbols.TryGetAddress(HLE::HleDataSymbols::kStackGuardNid, guard),
        "stack guard symbol was not registered");
    uint64_t guardLow = 0, guardHigh = 0;
    Require(memory->TryRead(guard, reinterpret_cast<uint8_t*>(&guardLow), sizeof(guardLow)),
        "guard low word unreadable");
    Require(memory->TryRead(guard + 8, reinterpret_cast<uint8_t*>(&guardHigh), sizeof(guardHigh)),
        "guard high word unreadable");
    Require(guardLow == HLE::HleDataSymbols::kGuardValue &&
        guardHigh == HLE::HleDataSymbols::kGuardValue, "stack guard object words were not seeded");

    uint64_t locale = 0;
    Require(symbols.TryGetAddress(HLE::HleDataSymbols::kClassicLocaleNid, locale),
        "classic locale object was not registered");
    uint64_t impl = 0;
    Require(memory->TryRead(locale, reinterpret_cast<uint8_t*>(&impl), sizeof(impl)) && impl != 0,
        "classic locale did not point at a guest _Impl");
    uint64_t vtable = 0, facets = 0, facetCount = 0;
    Require(memory->TryRead(impl, reinterpret_cast<uint8_t*>(&vtable), sizeof(vtable)) && vtable != 0,
        "classic locale _Impl has no guest vtable");
    Require(memory->TryRead(impl + 0x10, reinterpret_cast<uint8_t*>(&facets), sizeof(facets)) && facets != 0,
        "classic locale _Impl has no facet vector");
    Require(memory->TryRead(impl + 0x18, reinterpret_cast<uint8_t*>(&facetCount), sizeof(facetCount)) &&
        facetCount >= 0x20, "classic locale _Impl facet vector is too small");
    uint64_t facet = 0, facetVtable = 0, ctypeTable = 0;
    Require(memory->TryRead(facets, reinterpret_cast<uint8_t*>(&facet), sizeof(facet)) && facet != 0,
        "classic locale facet slot was not seeded");
    Require(memory->TryRead(facet, reinterpret_cast<uint8_t*>(&facetVtable), sizeof(facetVtable)) &&
        facetVtable != 0, "classic locale facet has no vtable");
    Require(memory->TryRead(facet + 0x10, reinterpret_cast<uint8_t*>(&ctypeTable), sizeof(ctypeTable)) &&
        ctypeTable != 0, "ctype facet has no widen table");
    uint16_t wide = 0;
    Require(memory->TryRead(ctypeTable + ('A' * 2), reinterpret_cast<uint8_t*>(&wide), sizeof(wide)) &&
        wide == 'A', "ctype widen table is not the identity mapping");

    uint64_t increfAddress = 0, decrefAddress = 0;
    Require(memory->TryRead(vtable, reinterpret_cast<uint8_t*>(&increfAddress), sizeof(increfAddress)) &&
            memory->TryRead(vtable + 8, reinterpret_cast<uint8_t*>(&decrefAddress), sizeof(decrefAddress)),
            "classic locale vtable slots are unreadable");
    const uint64_t codeBase = HLE::HleDataSymbols::kBaseAddress +
        HLE::HleDataSymbols::kDataRegionSize;
    Require(increfAddress == codeBase + HLE::HleDataSymbols::kGuestIncrefCodeOffset &&
            decrefAddress == codeBase + HLE::HleDataSymbols::kGuestDecrefCodeOffset,
            "classic locale vtable did not point at the guest incref/decref code");
    uint8_t increfBytes[6] = {};
    uint8_t decrefBytes[12] = {};
    Require(memory->TryRead(increfAddress, increfBytes, sizeof(increfBytes)) &&
            increfBytes[0] == 0x48 && increfBytes[1] == 0x83 && increfBytes[2] == 0x47 &&
            increfBytes[3] == 0x08 && increfBytes[4] == 0x01 && increfBytes[5] == 0xC3,
            "guest incref stub bytes are not the modelled refcount increment");
    Require(memory->TryRead(decrefAddress, decrefBytes, sizeof(decrefBytes)) &&
            decrefBytes[0] == 0x48 && decrefBytes[1] == 0x83 && decrefBytes[2] == 0x6F &&
            decrefBytes[3] == 0x08 && decrefBytes[4] == 0x01 && decrefBytes[11] == 0xC3,
            "guest decref stub bytes are not the modelled refcount decrement");

#ifdef _WIN32
    constexpr uint64_t kReturnToHost = 0x7FFDC0000000ULL;
    constexpr uint64_t stackBase = 0x00007F1000000000ULL;
    memory->Map(stackBase, 0x1000, 0, nullptr, 0,
        Core::Loader::ProgramHeaderFlags::Read | Core::Loader::ProgramHeaderFlags::Write);
    Require(memory->TryWrite(stackBase + 0x800,
        reinterpret_cast<const uint8_t*>(&kReturnToHost), sizeof(kReturnToHost)),
        "could not seed the locale stub return address");
    const auto runStub = [&](uint64_t entry, uint64_t& rax) {
        HLE::CpuContext context(*memory, HLE::Generation::Gen5);
        context.rip = entry;
        context.SetReg(HLE::CpuRegister::Rsp, stackBase + 0x800);
        context.SetReg(HLE::CpuRegister::Rdi, impl);
        Core::Cpu::Recompiler::RecompilerBackend backend;
        Core::Cpu::CpuExecutionOptions options;
        options.instructionSlice = 64;
        HLE::OrbisGen2Result result{};
        Require(backend.TryExecute(context, entry, HLE::Generation::Gen5, {}, {}, options, result),
                "locale vtable stub failed: " + backend.LastError());
        Require(result == HLE::OrbisGen2Result::ORBIS_GEN2_OK,
                "locale vtable stub did not return to the host");
        rax = context.GetReg(HLE::CpuRegister::Rax);
    };
    uint64_t refcount = 0;
    Require(memory->TryRead(impl + 8, reinterpret_cast<uint8_t*>(&refcount), sizeof(refcount)) &&
            refcount == 1, "classic locale _Impl did not start with one reference");
    uint64_t rax = 0;
    runStub(increfAddress, rax);
    Require(memory->TryRead(impl + 8, reinterpret_cast<uint8_t*>(&refcount), sizeof(refcount)) &&
            refcount == 2, "guest incref stub did not raise the _Impl reference count");
    runStub(decrefAddress, rax);
    Require(memory->TryRead(impl + 8, reinterpret_cast<uint8_t*>(&refcount), sizeof(refcount)) &&
            refcount == 1 && rax == 0, "guest decref stub did not lower the reference count");
    runStub(decrefAddress, rax);
    Require(memory->TryRead(impl + 8, reinterpret_cast<uint8_t*>(&refcount), sizeof(refcount)) &&
            refcount == 0 && rax == 1, "guest decref stub did not report the final release");
#endif

    constexpr uint64_t fsBase = 0x200000;
    const auto flags = Core::Loader::ProgramHeaderFlags::Read | Core::Loader::ProgramHeaderFlags::Write;
    memory->Map(fsBase, 0x1000, 0, nullptr, 0, flags);
    Require(HLE::HleDataSymbols::SeedThreadTcb(*memory, fsBase), "per-thread TCB guard seed failed");
    uint64_t tcbGuard = 0;
    Require(memory->TryRead(fsBase + 0x28, reinterpret_cast<uint8_t*>(&tcbGuard), sizeof(tcbGuard)) &&
        tcbGuard == HLE::HleDataSymbols::kGuardValue, "fs:0x28 guard was not seeded");
    constexpr uint64_t secondFsBase = 0x201000;
    memory->Map(secondFsBase, 0x1000, 0, nullptr, 0, flags);
    Require(HLE::HleDataSymbols::SeedThreadTcb(*memory, secondFsBase),
        "second thread TCB guard seed failed");
    uint64_t secondTcbGuard = 0;
    Require(memory->TryRead(secondFsBase + 0x28, reinterpret_cast<uint8_t*>(&secondTcbGuard),
                sizeof(secondTcbGuard)) &&
        secondTcbGuard == HLE::HleDataSymbols::kGuardValue,
        "second thread fs:0x28 guard was not seeded");

    uint64_t first = 0, second = 0;
    Require(symbols.EnsureDataObject("test-object", 24, first), "zero-filled object allocation failed");
    Require(symbols.EnsureDataObject("test-object", 24, second) && second == first,
        "repeated object import was not stable");
    uint8_t zero = 1;
    Require(memory->TryRead(first, &zero, 1) && zero == 0, "new data object was not zero-filled");

    // Lifetime: shutdown must drop every address, and a fresh process load must
    // seed a new page instead of reusing the old objects.
    symbols.Shutdown();
    uint64_t stale = 0;
    Require(!symbols.TryGetAddress(HLE::HleDataSymbols::kStackGuardNid, stale),
        "shutdown left a stale data-symbol address");
    memory.reset();
    auto freshMemory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    HLE::HleDataSymbols fresh;
    Require(fresh.Initialize(*freshMemory, "eboot.bin", error),
        "reinitializing the data page failed: " + error);
    uint64_t freshGuard = 0, freshObject = 0;
    Require(fresh.TryGetAddress(HLE::HleDataSymbols::kStackGuardNid, freshGuard) &&
        freshGuard == HLE::HleDataSymbols::kBaseAddress,
        "reinitialized data page did not seed the guard at the base");
    Require(fresh.EnsureDataObject("test-object", 24, freshObject) &&
        freshObject >= HLE::HleDataSymbols::kBaseAddress + 0xA00,
        "reinitialized data page did not allocate a fresh object");
}

void TestLibcInternalServices() {
    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    HLE::HleDataSymbols symbols;
    std::string error;
    Require(symbols.Initialize(*memory, "eboot.bin", error),
        "libc-internal test data page init failed: " + error);
    HLE::HleDataSymbols::SetActive(&symbols);
    HLE::ModuleManager manager;
    Libs::LibcInternal::LibcInternalExports::RegisterExports(manager);
    Libs::Kernel::RuntimeCompat::Register(manager);
    Libs::Kernel::KernelExports::RegisterExports(manager);

    HLE::CpuContext context(*memory, HLE::Generation::Gen5);
    const auto invoke = [&](const char* nid) {
        HLE::ExportedFunction function;
        Require(manager.TryGetExport(nid, HLE::Generation::Gen5, function),
            std::string("missing export ") + nid);
        const auto result = HLE::InvokeHleHandler(function, context);
        Require(!result.threw, std::string("export threw: ") + nid);
        return result.guestRax;
    };
    const auto read16 = [&](uint64_t address) {
        int16_t value = 0;
        Require(memory->TryRead(address, reinterpret_cast<uint8_t*>(&value), sizeof(value)),
            "ctype table entry unreadable");
        return value;
    };

    const uint64_t ctype = invoke(HLE::HleDataSymbols::kGetPctypeNid);
    const uint64_t tolowerTable = invoke(HLE::HleDataSymbols::kGetPtoLowerNid);
    const uint64_t toupperTable = invoke(HLE::HleDataSymbols::kGetPtoUpperNid);
    const uint64_t tableBase = HLE::HleDataSymbols::kBaseAddress;
    Require(ctype >= tableBase && ctype < tableBase + HLE::HleDataSymbols::kDataRegionSize &&
            tolowerTable >= tableBase && tolowerTable < tableBase + HLE::HleDataSymbols::kDataRegionSize &&
            toupperTable >= tableBase && toupperTable < tableBase + HLE::HleDataSymbols::kDataRegionSize,
            "ctype accessors did not return guest-resident table addresses");
    Require(read16(ctype - 2) == 0, "ctype EOF entry is not zero");
    Require(read16(tolowerTable - 2) == -1 && read16(toupperTable - 2) == -1,
        "case-table EOF entries are not -1");
    Require(read16(tolowerTable + ('A' * 2)) == 'a' &&
            read16(toupperTable + ('a' * 2)) == 'A',
        "case tables do not map ASCII letters");
    Require((read16(ctype + ('A' * 2)) & 0x002) != 0 &&
            (read16(ctype + ('a' * 2)) & 0x010) != 0 &&
            (read16(ctype + ('0' * 2)) & 0x020) != 0 &&
            (read16(ctype + (' ' * 2)) & 0x004) != 0,
        "ctype flags are not the verified C-locale masks");
    Require(read16(tolowerTable + (0xFF * 2)) == 0xFF,
        "case table changed a non-letter byte");

    // Cross-check the table against every byte, not only the sampled ones.
    for (int byte = 0; byte < 256; ++byte) {
        const int16_t lower = read16(tolowerTable + static_cast<uint64_t>(byte) * 2);
        const int16_t upper = read16(toupperTable + static_cast<uint64_t>(byte) * 2);
        const int16_t expectedLower = (byte >= 'A' && byte <= 'Z') ? byte + 32 : byte;
        const int16_t expectedUpper = (byte >= 'a' && byte <= 'z') ? byte - 32 : byte;
        Require(lower == expectedLower && upper == expectedUpper,
            "case table mismatch at byte " + std::to_string(byte));
    }

    // C11 condition variable over the guest handle table.
    constexpr uint64_t scratch = 0x22000000;
    const auto flags = Core::Loader::ProgramHeaderFlags::Read |
        Core::Loader::ProgramHeaderFlags::Write;
    memory->Map(scratch, 0x1000, 0, nullptr, 0, flags);

    // LibcInternalExt sceLibcHeapGetTraceInfo returns guest-resident storage:
    // a 64-entry table at +0 and a u64 mask at +8 inside one zero-filled block.
    constexpr uint64_t heapTraceScratch = 0x26000000;
    memory->Map(heapTraceScratch, 0x1000, 0, nullptr, 0, flags);
    const uint64_t invalidArgument = static_cast<uint64_t>(static_cast<int64_t>(
        HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT));
    const uint64_t traceInfo = heapTraceScratch + 0x40;
    uint64_t traceInfoWords[4] = {32, 1, 0, 0};
    Require(memory->TryWrite(traceInfo,
                reinterpret_cast<const uint8_t*>(traceInfoWords), sizeof(traceInfoWords)),
        "heap trace info structure was not writable");
    context.SetReg(HLE::CpuRegister::Rdi, traceInfo);
    Require(invoke("NWtTN10cJzE") == 0, "sceLibcHeapGetTraceInfo failed");
    uint64_t traceMask = 0, traceTable = 0;
    Require(memory->TryRead(traceInfo + 16, reinterpret_cast<uint8_t*>(&traceMask), sizeof(traceMask)) &&
            memory->TryRead(traceInfo + 24, reinterpret_cast<uint8_t*>(&traceTable), sizeof(traceTable)) &&
            traceMask != 0 && traceTable == traceMask + 8 && (traceMask & 7) == 0,
        "sceLibcHeapGetTraceInfo did not return adjacent aligned guest pointers");
    std::array<uint8_t, 520> traceStorage{};
    traceStorage.fill(0xFF);
    Require(memory->TryRead(traceMask, traceStorage.data(), traceStorage.size()),
        "heap trace storage was not guest-readable for 520 bytes");
    for (uint8_t byte : traceStorage)
        Require(byte == 0, "heap trace storage was not zero-filled");
    const uint64_t traceMaskMarker = 0x1122334455667788ULL;
    const uint64_t traceTableMarker = 0x8877665544332211ULL;
    Require(memory->TryWrite(traceMask,
                reinterpret_cast<const uint8_t*>(&traceMaskMarker), sizeof(traceMaskMarker)) &&
            memory->TryWrite(traceTable + (63 * 8),
                reinterpret_cast<const uint8_t*>(&traceTableMarker), sizeof(traceTableMarker)),
        "heap trace storage was not guest-writable");
    traceInfoWords[2] = 0;
    traceInfoWords[3] = 0;
    Require(memory->TryWrite(traceInfo,
                reinterpret_cast<const uint8_t*>(traceInfoWords), sizeof(traceInfoWords)),
        "heap trace info structure was not rewritable");
    context.SetReg(HLE::CpuRegister::Rdi, traceInfo);
    Require(invoke("NWtTN10cJzE") == 0, "second sceLibcHeapGetTraceInfo call failed");
    uint64_t traceMaskAgain = 0, traceTableAgain = 0;
    uint64_t traceMaskRead = 0, traceTableRead = 0;
    Require(memory->TryRead(traceInfo + 16,
                reinterpret_cast<uint8_t*>(&traceMaskAgain), sizeof(traceMaskAgain)) &&
            memory->TryRead(traceInfo + 24,
                reinterpret_cast<uint8_t*>(&traceTableAgain), sizeof(traceTableAgain)) &&
            traceMaskAgain == traceMask && traceTableAgain == traceTable &&
            memory->TryRead(traceMaskAgain,
                reinterpret_cast<uint8_t*>(&traceMaskRead), sizeof(traceMaskRead)) &&
            memory->TryRead(traceTableAgain + (63 * 8),
                reinterpret_cast<uint8_t*>(&traceTableRead), sizeof(traceTableRead)) &&
            traceMaskRead == traceMaskMarker && traceTableRead == traceTableMarker,
        "sceLibcHeapGetTraceInfo did not preserve its guest storage across calls");
    const uint64_t badTraceInfo = heapTraceScratch + 0x100;
    const uint64_t wrongTraceSize = 31;
    Require(memory->TryWrite(badTraceInfo,
                reinterpret_cast<const uint8_t*>(&wrongTraceSize), sizeof(wrongTraceSize)),
        "bad heap trace info size was not writable");
    context.SetReg(HLE::CpuRegister::Rdi, badTraceInfo);
    Require(invoke("NWtTN10cJzE") == invalidArgument,
        "sceLibcHeapGetTraceInfo accepted a non-32-byte info structure");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("NWtTN10cJzE") == invalidArgument,
        "sceLibcHeapGetTraceInfo accepted a null info pointer");

    const uint64_t mutexSlot = scratch + 0x100;
    const uint64_t condSlot = scratch + 0x108;
    context.SetReg(HLE::CpuRegister::Rdi, mutexSlot);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke("YaHc3GS7y7g") == 0, "_Mtx_init failed");
    context.SetReg(HLE::CpuRegister::Rdi, condSlot);
    Require(invoke("SreZybSRWpU") == 0, "_Cnd_init failed");
    std::atomic_bool waiterStarted{false};
    std::atomic<int> waiterResult{1};
    std::thread waiter([&] {
        HLE::CpuContext waiterContext(*memory, HLE::Generation::Gen5);
        HLE::ExportedFunction lockExport;
        HLE::ExportedFunction waitExport;
        HLE::ExportedFunction unlockExport;
        if (!manager.TryGetExport("iS4aWbUonl0", HLE::Generation::Gen5, lockExport) ||
            !manager.TryGetExport("vEaqE-7IZYc", HLE::Generation::Gen5, waitExport) ||
            !manager.TryGetExport("gTuXQwP9rrs", HLE::Generation::Gen5, unlockExport)) {
            return;
        }
        waiterContext.SetReg(HLE::CpuRegister::Rdi, mutexSlot);
        (void)HLE::InvokeHleHandler(lockExport, waiterContext);
        waiterContext.SetReg(HLE::CpuRegister::Rdi, condSlot);
        waiterContext.SetReg(HLE::CpuRegister::Rsi, mutexSlot);
        waiterStarted.store(true, std::memory_order_release);
        const auto result = HLE::InvokeHleHandler(waitExport, waiterContext);
        waiterResult.store(result.threw ? 2 : static_cast<int>(result.guestRax),
            std::memory_order_release);
        waiterContext.SetReg(HLE::CpuRegister::Rdi, mutexSlot);
        (void)HLE::InvokeHleHandler(unlockExport, waiterContext);
    });
    while (!waiterStarted.load(std::memory_order_acquire)) std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    context.SetReg(HLE::CpuRegister::Rdi, condSlot);
    Require(invoke("0uuqgRz9qfo") == 0, "_Cnd_signal failed");
    waiter.join();
    Require(waiterResult.load(std::memory_order_acquire) == 0,
        "_Cnd_wait did not return success after the signal");
    context.SetReg(HLE::CpuRegister::Rdi, condSlot);
    Require(invoke("7yMFgcS8EPA") == 0, "_Cnd_destroy failed");
    context.SetReg(HLE::CpuRegister::Rdi, mutexSlot);
    Require(invoke("5Lf51jvohTQ") == 0, "_Mtx_destroy failed");

    context.guestThreadId = 0x1234;
    Require(invoke("np6xXcXEnXE") == 0x1234, "_Thrd_id did not return the guest identity");
    context.guestThreadId = 0;

    const char string[] = "hello world";
    const char reject[] = " wo";
    const uint64_t stringAddress = scratch + 0x200;
    const uint64_t rejectAddress = scratch + 0x300;
    Require(memory->TryWrite(stringAddress, reinterpret_cast<const uint8_t*>(string), sizeof(string)),
        "strcspn input unreadable");
    Require(memory->TryWrite(rejectAddress, reinterpret_cast<const uint8_t*>(reject), sizeof(reject)),
        "strcspn reject set unreadable");
    context.SetReg(HLE::CpuRegister::Rdi, stringAddress);
    context.SetReg(HLE::CpuRegister::Rsi, rejectAddress);
    // sprintf reads the SysV varargs registers and writes a checked guest
    // buffer. The format covers the startup/logging conversions.
    const char format[] = "%s %d %x";
    const char argument[] = "abc";
    const uint64_t formatAddress = scratch + 0x500;
    const uint64_t argumentAddress = scratch + 0x540;
    const uint64_t outputAddress = scratch + 0x580;
    Require(memory->TryWrite(formatAddress, reinterpret_cast<const uint8_t*>(format),
                sizeof(format)) &&
            memory->TryWrite(argumentAddress, reinterpret_cast<const uint8_t*>(argument),
                sizeof(argument)),
        "sprintf inputs were not writable");
    context.SetReg(HLE::CpuRegister::Rdi, outputAddress);
    context.SetReg(HLE::CpuRegister::Rsi, formatAddress);
    context.SetReg(HLE::CpuRegister::Rdx, argumentAddress);
    context.SetReg(HLE::CpuRegister::Rcx, 42);
    context.SetReg(HLE::CpuRegister::R8, 0x123);
    const uint64_t formattedLength = invoke("tcVi5SivF7Q");
    std::string formatted;
    Require(formattedLength == 10, "sprintf returned the wrong length");
    for (uint64_t index = 0; index < formattedLength; ++index) {
        uint8_t byte = 0;
        Require(memory->TryRead(outputAddress + index, &byte, 1),
            "sprintf output was not readable");
        formatted.push_back(static_cast<char>(byte));
    }
    Require(formatted == "abc 42 123", "sprintf output was '" + formatted + "'");

    // vsprintf_s reads a guest SysV va_list and enforces the destination size.
    const uint64_t vaListAddress = scratch + 0x600;
    const uint64_t registerSaveArea = scratch + 0x680;
    const uint64_t overflowArea = scratch + 0x700;
    const uint64_t vaOutputAddress = scratch + 0x780;
    const uint64_t vaFormatAddress = scratch + 0x7C0;
    const char vaFormat[] = "%s %d %x";
    Require(memory->TryWrite(vaFormatAddress, reinterpret_cast<const uint8_t*>(vaFormat),
                sizeof(vaFormat)),
        "vsprintf_s format was not writable");
    uint32_t gpOffset = 24;
    uint32_t fpOffset = 48;
    const uint64_t vaWords[] = {
        0, 0, 0, argumentAddress, 42, 0x123,
    };
    Require(memory->TryWrite(registerSaveArea, reinterpret_cast<const uint8_t*>(vaWords),
                sizeof(vaWords)),
        "vsprintf_s register save area was not writable");
    uint8_t tag[24]{};
    std::memcpy(tag + 0, &gpOffset, sizeof(gpOffset));
    std::memcpy(tag + 4, &fpOffset, sizeof(fpOffset));
    std::memcpy(tag + 8, &overflowArea, sizeof(overflowArea));
    std::memcpy(tag + 16, &registerSaveArea, sizeof(registerSaveArea));
    Require(memory->TryWrite(vaListAddress, tag, sizeof(tag)),
        "vsprintf_s va_list tag was not writable");
    context.SetReg(HLE::CpuRegister::Rdi, vaOutputAddress);
    context.SetReg(HLE::CpuRegister::Rsi, 64);
    context.SetReg(HLE::CpuRegister::Rdx, vaFormatAddress);
    context.SetReg(HLE::CpuRegister::Rcx, vaListAddress);
    const uint64_t vaLength = invoke("+qitMEbkSWk");
    std::string vaFormatted;
    for (uint64_t index = 0; index < vaLength; ++index) {
        uint8_t byte = 0;
        Require(memory->TryRead(vaOutputAddress + index, &byte, 1),
            "vsprintf_s output was not readable");
        vaFormatted.push_back(static_cast<char>(byte));
    }
    Require(vaLength == 10 && vaFormatted == "abc 42 123",
        "vsprintf_s output was '" + vaFormatted + "'");
    context.SetReg(HLE::CpuRegister::Rsi, 5);
    const int32_t truncated = static_cast<int32_t>(invoke("+qitMEbkSWk"));
    uint8_t truncatedFirst = 1;
    Require(truncated == -1 && memory->TryRead(vaOutputAddress, &truncatedFirst, 1) &&
            truncatedFirst == 0,
        "vsprintf_s did not reject an undersized destination");

    // libc++ guard protocol: acquire marks the word pending (0x100), release
    // marks it complete (1), and a second acquire reports completion. Writing
    // complete during construction makes the guest skip the constructor.
    const uint64_t guardAddress = scratch + 0x800;
    const uint64_t guardZero = 0;
    Require(memory->TryWrite(guardAddress, reinterpret_cast<const uint8_t*>(&guardZero), 8),
        "guard word was not writable");
    context.SetReg(HLE::CpuRegister::Rdi, guardAddress);
    Require(invoke("3GPpjQdAMTw") == 1, "guard acquire did not claim a fresh guard");
    uint64_t guardValue = 0;
    Require(memory->TryRead(guardAddress, reinterpret_cast<uint8_t*>(&guardValue), 8) &&
            guardValue == 0x100, "guard acquire did not write the pending state");
    Require(invoke("9rAeANT2tyE") == 0, "guard release failed");
    Require(memory->TryRead(guardAddress, reinterpret_cast<uint8_t*>(&guardValue), 8) &&
            guardValue == 1, "guard release did not write the complete state");
    Require(invoke("3GPpjQdAMTw") == 0, "guard reacquire did not report completion");
    // A pending word owned by this thread is re-entrant and must not report
    // completion for a constructor that has not run yet.
    Require(memory->TryWrite(guardAddress, reinterpret_cast<const uint8_t*>(&guardZero), 8),
        "guard word was not resettable");
    Require(invoke("3GPpjQdAMTw") == 1, "guard acquire did not claim the reset guard");
    Require(invoke("3GPpjQdAMTw") == 0, "same-thread pending guard was not re-entrant");
    Require(memory->TryRead(guardAddress, reinterpret_cast<uint8_t*>(&guardValue), 8) &&
            guardValue == 0x100, "pending guard was reported complete");
    Require(invoke("9rAeANT2tyE") == 0, "pending guard release failed");
    // Abort must clear both the guard word and its owner atomically, so the
    // next acquire can claim a fresh construction.
    Require(memory->TryWrite(guardAddress, reinterpret_cast<const uint8_t*>(&guardZero), 8),
        "guard word was not resettable for abort");
    Require(invoke("3GPpjQdAMTw") == 1, "guard acquire did not claim before abort");
    Require(invoke("2emaaluWzUw") == 0, "guard abort failed");
    Require(memory->TryRead(guardAddress, reinterpret_cast<uint8_t*>(&guardValue), 8) &&
            guardValue == 0, "guard abort did not clear the state");
    Require(invoke("3GPpjQdAMTw") == 1, "guard reacquire after abort did not claim");
    Require(invoke("9rAeANT2tyE") == 0, "guard release after abort failed");

    context.SetReg(HLE::CpuRegister::Rdi, stringAddress);
    context.SetReg(HLE::CpuRegister::Rsi, rejectAddress);
    const uint64_t strcspnLength = invoke("q0F6yS-rCms");
    // 'o' at index 4 is in the reject set, so the prefix is "hell".
    Require(strcspnLength == 4, "strcspn returned " + std::to_string(strcspnLength) +
        " instead of 4");

    // Direct memory: allocate a real pool offset and map it at a guest address.
    const uint64_t physicalSlot = scratch + 0x400;
    const uint64_t mappedSlot = scratch + 0x408;
    const uint64_t zeroValue = 0;
    Require(memory->TryWrite(physicalSlot, reinterpret_cast<const uint8_t*>(&zeroValue), 8),
        "direct-memory output slot unreadable");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, 16ull * 1024ull * 1024ull);
    context.SetReg(HLE::CpuRegister::Rdx, 0x8000);
    context.SetReg(HLE::CpuRegister::Rcx, 0x4000);
    context.SetReg(HLE::CpuRegister::R8, 3); // pool memory type
    context.SetReg(HLE::CpuRegister::R9, physicalSlot);
    Require(invoke("rTXw65xmLIA") == 0, "sceKernelAllocateDirectMemory failed");
    int64_t physical = -1;
    Require(memory->TryRead(physicalSlot, reinterpret_cast<uint8_t*>(&physical), sizeof(physical)) &&
            physical >= 0, "direct-memory allocation returned an invalid pool offset");
    const uint64_t zeroAddress = 0;
    Require(memory->TryWrite(mappedSlot, reinterpret_cast<const uint8_t*>(&zeroAddress), 8),
        "direct-memory mapped slot unreadable");
    context.SetReg(HLE::CpuRegister::Rdi, mappedSlot);
    context.SetReg(HLE::CpuRegister::Rsi, 0x8000);
    context.SetReg(HLE::CpuRegister::Rdx, 3);
    context.SetReg(HLE::CpuRegister::Rcx, 0);
    context.SetReg(HLE::CpuRegister::R8, physical);
    context.SetReg(HLE::CpuRegister::R9, 0x4000);
    context.SetReg(HLE::CpuRegister::Rsp, scratch + 0xF00);
    Require(memory->TryWrite(scratch + 0xF08, reinterpret_cast<const uint8_t*>(&zeroValue), 8),
        "direct-memory name slot unreadable");
    Require(invoke("NcaWUxfMNIQ") == 0, "sceKernelMapNamedDirectMemory failed");
    uint64_t mappedAddress = 0;
    Require(memory->TryRead(mappedSlot, reinterpret_cast<uint8_t*>(&mappedAddress), sizeof(mappedAddress)) &&
            mappedAddress != 0, "direct memory was not mapped into guest space");
    const uint8_t marker = 0x5A;
    Require(memory->TryWrite(mappedAddress, &marker, 1), "direct-memory mapping is not writable");
    uint8_t readBack = 0;
    Require(memory->TryRead(mappedAddress, &readBack, 1) && readBack == marker,
        "direct-memory mapping did not retain its data");

    // sceKernelVirtualQuery returns the complete Gen5 72-byte descriptor for
    // the containing range. A direct view reports its pool offset, protection
    // and committed state; an address outside every range returns ACCESS_DENIED.
    const uint64_t queryInfo = scratch + 0x480;
    context.SetReg(HLE::CpuRegister::Rdi, mappedAddress);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    context.SetReg(HLE::CpuRegister::Rdx, queryInfo);
    context.SetReg(HLE::CpuRegister::Rcx, 72);
    Require(invoke("rVjRvHJ0X6c") == 0, "sceKernelVirtualQuery failed");
    uint64_t queryStart = 0, queryEnd = 0, queryOffset = 0;
    int32_t queryProtection = 0, queryType = -1;
    uint8_t queryState = 0;
    Require(memory->TryRead(queryInfo + 0, reinterpret_cast<uint8_t*>(&queryStart), 8) &&
            memory->TryRead(queryInfo + 8, reinterpret_cast<uint8_t*>(&queryEnd), 8) &&
            memory->TryRead(queryInfo + 16, reinterpret_cast<uint8_t*>(&queryOffset), 8) &&
            memory->TryRead(queryInfo + 24, reinterpret_cast<uint8_t*>(&queryProtection), 4) &&
            memory->TryRead(queryInfo + 28, reinterpret_cast<uint8_t*>(&queryType), 4) &&
            memory->TryRead(queryInfo + 32, &queryState, 1),
        "sceKernelVirtualQuery descriptor was not readable");
    Require(queryStart == mappedAddress && queryEnd == mappedAddress + 0x8000,
        "sceKernelVirtualQuery returned the wrong range");
    Require(queryOffset == static_cast<uint64_t>(physical),
        "sceKernelVirtualQuery lost the direct-memory offset");
    Require(queryProtection == 3, "sceKernelVirtualQuery returned the wrong protection");
    Require(queryType == 3,
        "named direct map did not inherit the allocation memory type");
    Require((queryState & 0x12) == 0x12,
        "sceKernelVirtualQuery did not report a committed direct view");
    context.SetReg(HLE::CpuRegister::Rcx, 40);
    Require(invoke("rVjRvHJ0X6c") == 0x80020016ull,
        "sceKernelVirtualQuery accepted an undersized descriptor");
    context.SetReg(HLE::CpuRegister::Rdi, 0x600000000000ull);
    context.SetReg(HLE::CpuRegister::Rcx, 72);
    Require(invoke("rVjRvHJ0X6c") == 0x8002000Dull,
        "sceKernelVirtualQuery accepted an unbacked address");

    // A reservation has no host pages: it reports protection 0, no direct or
    // committed state, and the full reserved extent.
    const uint64_t reserveAddress = 0x700000000000ull;
    Require(memory->TryWrite(physicalSlot, reinterpret_cast<const uint8_t*>(&reserveAddress), 8),
        "reserve slot was not writable");
    context.SetReg(HLE::CpuRegister::Rdi, physicalSlot);
    context.SetReg(HLE::CpuRegister::Rsi, 0x4000);
    context.SetReg(HLE::CpuRegister::Rdx, 0x10);
    context.SetReg(HLE::CpuRegister::Rcx, 0x4000);
    Require(invoke("7oxv3PPCumo") == 0, "sceKernelReserveVirtualRange failed in the query test");
    context.SetReg(HLE::CpuRegister::Rdi, reserveAddress);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    context.SetReg(HLE::CpuRegister::Rdx, queryInfo);
    context.SetReg(HLE::CpuRegister::Rcx, 72);
    Require(invoke("rVjRvHJ0X6c") == 0, "sceKernelVirtualQuery rejected a reservation");
    Require(memory->TryRead(queryInfo + 0, reinterpret_cast<uint8_t*>(&queryStart), 8) &&
            memory->TryRead(queryInfo + 8, reinterpret_cast<uint8_t*>(&queryEnd), 8) &&
            memory->TryRead(queryInfo + 24, reinterpret_cast<uint8_t*>(&queryProtection), 4) &&
            memory->TryRead(queryInfo + 32, &queryState, 1),
        "reservation descriptor was not readable");
    Require(queryStart == reserveAddress && queryEnd == reserveAddress + 0x4000 &&
            queryProtection == 0 && (queryState & 0x10) == 0,
        "reservation descriptor did not report uncommitted protection 0");

    // A fixed map without NO_OVERWRITE replaces the overlap, as MAP_FIXED
    // does. With NO_OVERWRITE (0x80) the same map must fail instead of
    // silently replacing a live view.
    const uint64_t fixedSlot = scratch + 0x410;
    const uint64_t existingGuestAddress = mappedAddress;
    Require(memory->TryWrite(fixedSlot, reinterpret_cast<const uint8_t*>(&existingGuestAddress), 8),
        "fixed-map slot was not writable");
    context.SetReg(HLE::CpuRegister::Rdi, fixedSlot);
    context.SetReg(HLE::CpuRegister::Rsi, 0x8000);
    context.SetReg(HLE::CpuRegister::Rdx, 3);
    context.SetReg(HLE::CpuRegister::Rcx, 0x10);
    context.SetReg(HLE::CpuRegister::R8, physical);
    context.SetReg(HLE::CpuRegister::R9, 0);
    Require(invoke("L-Q3LEjIbgA") == 0,
        "fixed direct map did not replace an overlapping view");
    Require(memory->TryRead(mappedAddress, &readBack, 1) && readBack == marker,
        "replacement fixed map lost the backing contents");
    context.SetReg(HLE::CpuRegister::Rcx, 0x90);
    Require(invoke("L-Q3LEjIbgA") != 0,
        "fixed NO_OVERWRITE map replaced a live view");

    // sceKernelMapDirectMemory2 has a distinct seven-argument ABI; the
    // alignment comes from the stack, not R9.
    const uint64_t map2Address = 0x600000000000ull;
    const uint64_t map2Alignment = 0x4000;
    Require(memory->TryWrite(fixedSlot, reinterpret_cast<const uint8_t*>(&map2Address), 8),
        "MapDirectMemory2 address slot was not writable");
    Require(memory->TryWrite(scratch + 0xF08,
        reinterpret_cast<const uint8_t*>(&map2Alignment), 8),
        "MapDirectMemory2 alignment slot was not writable");
    context.SetReg(HLE::CpuRegister::Rdi, fixedSlot);
    context.SetReg(HLE::CpuRegister::Rsi, 0x4000);
    context.SetReg(HLE::CpuRegister::Rdx, 5); // pool memory type
    context.SetReg(HLE::CpuRegister::Rcx, 3);
    context.SetReg(HLE::CpuRegister::R8, 0x10);
    context.SetReg(HLE::CpuRegister::R9, physical);
    context.SetReg(HLE::CpuRegister::Rsp, scratch + 0xF00);
    const uint64_t map2Result = invoke("BQQniolj9tQ");
    Require(map2Result == 0, "sceKernelMapDirectMemory2 failed with " +
        std::to_string(map2Result));
    Require(memory->TryWrite(map2Address, &marker, 1),
        "MapDirectMemory2 mapping was not writable");
    Require(memory->TryRead(map2Address, &readBack, 1) && readBack == marker,
        "MapDirectMemory2 mapping did not retain its data");
    context.SetReg(HLE::CpuRegister::Rdi, map2Address);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    context.SetReg(HLE::CpuRegister::Rdx, queryInfo);
    context.SetReg(HLE::CpuRegister::Rcx, 72);
    Require(invoke("rVjRvHJ0X6c") == 0, "VirtualQuery rejected the Map2 view");
    Require(memory->TryRead(queryInfo + 28, reinterpret_cast<uint8_t*>(&queryType), 4) &&
            queryType == 5, "MapDirectMemory2 lost its pool memory type");

    context.SetReg(HLE::CpuRegister::Rdi, physical);
    context.SetReg(HLE::CpuRegister::Rsi, 0x8000);
    Require(invoke("hwVSPCmp5tM") == 0, "checked direct-memory release failed");
    Require(memory->TryRead(mappedAddress, &readBack, 1) && readBack == marker,
        "direct-memory release unmapped a live named view");
    Require(memory->TryRead(map2Address, &readBack, 1) && readBack == marker,
        "direct-memory release unmapped a live Map2 view");
    context.SetReg(HLE::CpuRegister::Rdi, mappedAddress);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    context.SetReg(HLE::CpuRegister::Rdx, queryInfo);
    context.SetReg(HLE::CpuRegister::Rcx, 72);
    Require(invoke("rVjRvHJ0X6c") == 0,
        "sceKernelVirtualQuery failed after direct-memory release");
    Require(memory->TryRead(queryInfo + 16, reinterpret_cast<uint8_t*>(&queryOffset), 8) &&
            memory->TryRead(queryInfo + 32, &queryState, 1),
        "released-view descriptor was not readable");
    Require(queryOffset == 0 && (queryState & 0x12) == 0x10,
        "released direct view still reported live direct tracking");
    context.SetReg(HLE::CpuRegister::Rdi, physical);
    context.SetReg(HLE::CpuRegister::Rsi, 0x8000);
    Require(invoke("hwVSPCmp5tM") != 0,
        "checked direct-memory release accepted an already released allocation");

    const auto setEnv = [](const char* name, const char* value) {
#ifdef _WIN32
        _putenv_s(name, value);
#else
        if (value == nullptr || value[0] == '\0') unsetenv(name);
        else setenv(name, value, 1);
#endif
    };

    // Diagnostic LAYRA_RELEASE_UNMAP_ALIASES=1: release must unmap every view
    // of the released physical range. The default path above kept them live.
    setEnv("LAYRA_RELEASE_UNMAP_ALIASES", "1");
    {
        const uint64_t probeZero = 0;
        context.SetReg(HLE::CpuRegister::Rdi, 0);
        context.SetReg(HLE::CpuRegister::Rsi, 0);
        context.SetReg(HLE::CpuRegister::Rdx, 0x4000);
        context.SetReg(HLE::CpuRegister::Rcx, 0x4000);
        context.SetReg(HLE::CpuRegister::R8, 3);
        context.SetReg(HLE::CpuRegister::R9, physicalSlot);
        Require(invoke("rTXw65xmLIA") == 0, "alias-release test allocation failed");
        int64_t aliasPhysical = -1;
        Require(memory->TryRead(physicalSlot, reinterpret_cast<uint8_t*>(&aliasPhysical), sizeof(aliasPhysical)) &&
                aliasPhysical >= 0, "alias-release test physical slot unreadable");
        Require(memory->TryWrite(mappedSlot, reinterpret_cast<const uint8_t*>(&probeZero), 8),
                "alias-release mapped slot was not writable");
        context.SetReg(HLE::CpuRegister::Rdi, mappedSlot);
        context.SetReg(HLE::CpuRegister::Rsi, 0x4000);
        context.SetReg(HLE::CpuRegister::Rdx, 3);
        context.SetReg(HLE::CpuRegister::Rcx, 0);
        context.SetReg(HLE::CpuRegister::R8, aliasPhysical);
        context.SetReg(HLE::CpuRegister::R9, 0x4000);
        context.SetReg(HLE::CpuRegister::Rsp, scratch + 0xF00);
        Require(memory->TryWrite(scratch + 0xF08,
                reinterpret_cast<const uint8_t*>(&probeZero), 8),
                "alias-release name slot was not writable");
        Require(invoke("NcaWUxfMNIQ") == 0, "alias-release named map failed");
        uint64_t aliasAddress = 0;
        Require(memory->TryRead(mappedSlot, reinterpret_cast<uint8_t*>(&aliasAddress), sizeof(aliasAddress)) &&
                aliasAddress != 0, "alias-release map did not return an address");
        const uint8_t aliasMarker = 0x6B;
        Require(memory->TryWrite(aliasAddress, &aliasMarker, 1),
                "alias-release view was not writable");
        context.SetReg(HLE::CpuRegister::Rdi, aliasPhysical);
        context.SetReg(HLE::CpuRegister::Rsi, 0x4000);
        Require(invoke("hwVSPCmp5tM") == 0, "alias-release release failed");
        uint8_t aliasReadBack = 0;
        Require(!memory->TryRead(aliasAddress, &aliasReadBack, 1),
                "LAYRA_RELEASE_UNMAP_ALIASES=1 left the released view mapped");
    }
    setEnv("LAYRA_RELEASE_UNMAP_ALIASES", "0");

    // Diagnostic LAYRA_DIRECT_ALLOC_NEXT_FIT=1: lowest-fit default reuses a
    // released hole, while next-fit continues from the last allocation end and
    // wraps only after searchEnd.
    const auto allocateWindow = [&](uint64_t start, uint64_t end, uint64_t length) {
        context.SetReg(HLE::CpuRegister::Rdi, start);
        context.SetReg(HLE::CpuRegister::Rsi, end);
        context.SetReg(HLE::CpuRegister::Rdx, length);
        context.SetReg(HLE::CpuRegister::Rcx, 0x4000);
        context.SetReg(HLE::CpuRegister::R8, 3);
        context.SetReg(HLE::CpuRegister::R9, physicalSlot);
        Require(invoke("rTXw65xmLIA") == 0, "window direct allocation failed");
        int64_t offset = -1;
        Require(memory->TryRead(physicalSlot, reinterpret_cast<uint8_t*>(&offset), sizeof(offset)) &&
                offset >= 0, "window allocation output was unreadable");
        return static_cast<uint64_t>(offset);
    };
    const uint64_t windowStart = 0x300000000ULL - 0x200000ULL;
    const uint64_t windowEnd = windowStart + 0x80000ULL;
    setEnv("LAYRA_DIRECT_ALLOC_NEXT_FIT", "0");
    {
        const uint64_t first = allocateWindow(windowStart, windowEnd, 0x4000);
        const uint64_t second = allocateWindow(windowStart, windowEnd, 0x4000);
        Require(first == windowStart && second == windowStart + 0x4000,
                "lowest-fit direct allocation returned unexpected offsets");
        context.SetReg(HLE::CpuRegister::Rdi, first);
        context.SetReg(HLE::CpuRegister::Rsi, 0x4000);
        Require(invoke("hwVSPCmp5tM") == 0, "lowest-fit release failed");
        const uint64_t reused = allocateWindow(windowStart, windowEnd, 0x4000);
        Require(reused == first,
                "default direct allocation did not reuse the lowest released hole");
        context.SetReg(HLE::CpuRegister::Rdi, second);
        context.SetReg(HLE::CpuRegister::Rsi, 0x4000);
        Require(invoke("hwVSPCmp5tM") == 0, "lowest-fit cleanup release failed");
        context.SetReg(HLE::CpuRegister::Rdi, reused);
        context.SetReg(HLE::CpuRegister::Rsi, 0x4000);
        Require(invoke("hwVSPCmp5tM") == 0, "lowest-fit cleanup release failed");
    }
    setEnv("LAYRA_DIRECT_ALLOC_NEXT_FIT", "1");
    {
        const uint64_t first = allocateWindow(windowStart, windowEnd, 0x4000);
        const uint64_t second = allocateWindow(windowStart, windowEnd, 0x4000);
        Require(first == windowStart && second == windowStart + 0x4000,
                "next-fit direct allocation did not start at the window base");
        context.SetReg(HLE::CpuRegister::Rdi, first);
        context.SetReg(HLE::CpuRegister::Rsi, 0x4000);
        Require(invoke("hwVSPCmp5tM") == 0, "next-fit release failed");
        const uint64_t continued = allocateWindow(windowStart, windowEnd, 0x4000);
        Require(continued == windowStart + 0x8000,
                "next-fit direct allocation reused an earlier hole before searchEnd");
        context.SetReg(HLE::CpuRegister::Rdi, second);
        context.SetReg(HLE::CpuRegister::Rsi, 0x4000);
        Require(invoke("hwVSPCmp5tM") == 0, "next-fit cleanup release failed");
        context.SetReg(HLE::CpuRegister::Rdi, continued);
        context.SetReg(HLE::CpuRegister::Rsi, 0x4000);
        Require(invoke("hwVSPCmp5tM") == 0, "next-fit cleanup release failed");
    }
    setEnv("LAYRA_DIRECT_ALLOC_NEXT_FIT", "0");

    symbols.Shutdown();
    HLE::HleDataSymbols::SetActive(nullptr);
}

void TestKernelCompatAdditions() {
    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    HLE::ModuleManager manager;
    Libs::Kernel::RuntimeCompat::Register(manager);
    HLE::CpuContext context(*memory, HLE::Generation::Gen5);
    const auto invoke = [&](const char* nid) {
        HLE::ExportedFunction function;
        Require(manager.TryGetExport(nid, HLE::Generation::Gen5, function),
            std::string("missing export ") + nid);
        const auto result = HLE::InvokeHleHandler(function, context);
        Require(!result.threw, std::string("export threw: ") + nid);
        return result.guestRax;
    };
    constexpr uint64_t scratch = 0x23000000;
    constexpr uint64_t fsScratch = 0x24000000;
    const auto flags = Core::Loader::ProgramHeaderFlags::Read |
        Core::Loader::ProgramHeaderFlags::Write;
    memory->Map(scratch, 0x4000, 0, nullptr, 0, flags);
    memory->Map(fsScratch, 0x4000, 0, nullptr, 0, flags);

    // __error returns the TLS errno slot at fsBase + 0x40.
    context.fsBase = fsScratch;
    Require(invoke("9BcDykPmo1I") == fsScratch + 0x40,
        "__error did not return fsBase + 0x40");
    context.fsBase = 0;

    // sincosf: x in XMM0, results through checked guest pointers.
    const uint64_t sinfAddress = scratch + 0x100;
    const uint64_t cosfAddress = scratch + 0x104;
    const float xf = 0.5f;
    uint32_t xfBits = 0;
    std::memcpy(&xfBits, &xf, sizeof(xfBits));
    context.SetXmmRegister(0, xfBits, 0);
    context.SetReg(HLE::CpuRegister::Rdi, sinfAddress);
    context.SetReg(HLE::CpuRegister::Rsi, cosfAddress);
    Require(invoke("pztV4AF18iI") == 0, "sincosf failed");
    float sinfValue = 0.0f, cosfValue = 0.0f;
    Require(memory->TryRead(sinfAddress, reinterpret_cast<uint8_t*>(&sinfValue), sizeof(sinfValue)) &&
            memory->TryRead(cosfAddress, reinterpret_cast<uint8_t*>(&cosfValue), sizeof(cosfValue)),
        "sincosf outputs were not readable");
    const float expectedSinf = std::sin(0.5f);
    const float expectedCosf = std::cos(0.5f);
    Require(std::memcmp(&sinfValue, &expectedSinf, sizeof(float)) == 0 &&
            std::memcmp(&cosfValue, &expectedCosf, sizeof(float)) == 0,
        "sincosf outputs do not match sinf/cosf");
    // A null cosine pointer is allowed and must not fault.
    const uint64_t sinfOnlyAddress = scratch + 0x108;
    context.SetReg(HLE::CpuRegister::Rdi, sinfOnlyAddress);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke("pztV4AF18iI") == 0, "sincosf rejected a null cosine pointer");
    float sinfOnly = 0.0f;
    Require(memory->TryRead(sinfOnlyAddress, reinterpret_cast<uint8_t*>(&sinfOnly), sizeof(sinfOnly)) &&
            std::memcmp(&sinfOnly, &expectedSinf, sizeof(float)) == 0,
        "sincosf with a null cosine pointer wrote the wrong sine");

    // sincos uses the low 64 bits of XMM0 and writes doubles.
    const uint64_t sinAddress = scratch + 0x110;
    const uint64_t cosAddress = scratch + 0x118;
    const double xd = 0.75;
    uint64_t xdBits = 0;
    std::memcpy(&xdBits, &xd, sizeof(xdBits));
    context.SetXmmRegister(0, xdBits, 0);
    context.SetReg(HLE::CpuRegister::Rdi, sinAddress);
    context.SetReg(HLE::CpuRegister::Rsi, cosAddress);
    Require(invoke("jMB7EFyu30Y") == 0, "sincos failed");
    double sinValue = 0.0, cosValue = 0.0;
    Require(memory->TryRead(sinAddress, reinterpret_cast<uint8_t*>(&sinValue), sizeof(sinValue)) &&
            memory->TryRead(cosAddress, reinterpret_cast<uint8_t*>(&cosValue), sizeof(cosValue)),
        "sincos outputs were not readable");
    const double expectedSin = std::sin(0.75);
    const double expectedCos = std::cos(0.75);
    Require(std::memcmp(&sinValue, &expectedSin, sizeof(double)) == 0 &&
            std::memcmp(&cosValue, &expectedCos, sizeof(double)) == 0,
        "sincos outputs do not match sin/cos");

    // wcscpy copies 16-bit units and the terminator; a null source yields an
    // empty destination instead of a fault.
    const uint64_t wideSource = scratch + 0x200;
    const uint64_t wideDestination = scratch + 0x240;
    const uint16_t wideInput[] = {u'P', u'S', u'5', 0};
    Require(memory->TryWrite(wideSource, reinterpret_cast<const uint8_t*>(wideInput), sizeof(wideInput)),
        "wcscpy source was not writable");
    const uint16_t poison[] = {0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF};
    Require(memory->TryWrite(wideDestination, reinterpret_cast<const uint8_t*>(poison), sizeof(poison)),
        "wcscpy destination was not writable");
    context.SetReg(HLE::CpuRegister::Rdi, wideDestination);
    context.SetReg(HLE::CpuRegister::Rsi, wideSource);
    Require(invoke("FM5NPnLqBc8") == wideDestination, "wcscpy did not return the destination");
    uint16_t wideOutput[4]{};
    Require(memory->TryRead(wideDestination, reinterpret_cast<uint8_t*>(wideOutput), sizeof(wideOutput)) &&
            wideOutput[0] == u'P' && wideOutput[1] == u'S' && wideOutput[2] == u'5' && wideOutput[3] == 0,
        "wcscpy copied the wrong wide units");
    const uint64_t nullDestination = scratch + 0x280;
    Require(memory->TryWrite(nullDestination, reinterpret_cast<const uint8_t*>(poison), sizeof(poison)),
        "wcscpy null-source destination was not writable");
    context.SetReg(HLE::CpuRegister::Rdi, nullDestination);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke("FM5NPnLqBc8") == nullDestination, "wcscpy null source failed");
    uint16_t nullOutput[2]{};
    Require(memory->TryRead(nullDestination, reinterpret_cast<uint8_t*>(nullOutput), sizeof(nullOutput)) &&
            nullOutput[0] == 0 && nullOutput[1] == 0xFFFF,
        "wcscpy null source did not write only a terminator");

    // sceKernelSetVirtualRangeName validates the name and target range.
    const uint64_t nameAddress = scratch + 0x300;
    const char rangeName[] = "pool";
    Require(memory->TryWrite(nameAddress, reinterpret_cast<const uint8_t*>(rangeName), sizeof(rangeName)),
        "range name was not writable");
    context.SetReg(HLE::CpuRegister::Rdi, scratch + 0x1000);
    context.SetReg(HLE::CpuRegister::Rsi, 0x100);
    context.SetReg(HLE::CpuRegister::Rdx, nameAddress);
    Require(invoke("DGMG3JshrZU") == 0, "sceKernelSetVirtualRangeName rejected a mapped range");
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke("DGMG3JshrZU") == 0, "sceKernelSetVirtualRangeName rejected a zero length");

    // gettimeofday writes the host real time as {tv_sec, tv_usec}.
    const uint64_t timevalAddress = scratch + 0x380;
    const uint64_t timezoneAddress = scratch + 0x3A0;
    const auto nowSeconds = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    context.SetReg(HLE::CpuRegister::Rdi, timevalAddress);
    context.SetReg(HLE::CpuRegister::Rsi, timezoneAddress);
    Require(invoke("n88vx3C5nW8") == 0, "gettimeofday failed");
    int64_t firstSec = 0, firstUsec = 0;
    int32_t tz0 = -1, tz1 = -1;
    Require(memory->TryRead(timevalAddress, reinterpret_cast<uint8_t*>(&firstSec), 8) &&
            memory->TryRead(timevalAddress + 8, reinterpret_cast<uint8_t*>(&firstUsec), 8) &&
            memory->TryRead(timezoneAddress, reinterpret_cast<uint8_t*>(&tz0), 4) &&
            memory->TryRead(timezoneAddress + 4, reinterpret_cast<uint8_t*>(&tz1), 4),
        "gettimeofday outputs were not readable");
    Require(firstSec >= nowSeconds - 5 && firstSec <= nowSeconds + 5,
        "gettimeofday did not write the current host time");
    Require(firstUsec >= 0 && firstUsec < 1000000,
        "gettimeofday wrote an invalid microsecond field");
    Require(tz0 == 0 && tz1 == 0, "gettimeofday did not zero the timezone output");
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke("n88vx3C5nW8") == 0, "gettimeofday second call failed");
    int64_t secondSec = 0, secondUsec = 0;
    Require(memory->TryRead(timevalAddress, reinterpret_cast<uint8_t*>(&secondSec), 8) &&
            memory->TryRead(timevalAddress + 8, reinterpret_cast<uint8_t*>(&secondUsec), 8),
        "second gettimeofday output was not readable");
    Require(secondSec > firstSec || (secondSec == firstSec && secondUsec > firstUsec),
        "gettimeofday time did not advance");
    // A null timeval is accepted; a non-null timezone is still zeroed.
    const uint64_t nullTimevalTz = scratch + 0x3B0;
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, nullTimevalTz);
    Require(invoke("n88vx3C5nW8") == 0, "gettimeofday rejected a null timeval pointer");
    int32_t nullTz0 = -1, nullTz1 = -1;
    Require(memory->TryRead(nullTimevalTz, reinterpret_cast<uint8_t*>(&nullTz0), 4) &&
            memory->TryRead(nullTimevalTz + 4, reinterpret_cast<uint8_t*>(&nullTz1), 4) &&
            nullTz0 == 0 && nullTz1 == 0,
        "gettimeofday with a null timeval did not zero the timezone");
    // Bad pointers return -1.
    context.SetReg(HLE::CpuRegister::Rdi, 0x600000000000ull);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke("n88vx3C5nW8") == static_cast<uint64_t>(-1),
        "gettimeofday accepted an unwritable timeval pointer");
    context.SetReg(HLE::CpuRegister::Rdi, timevalAddress);
    context.SetReg(HLE::CpuRegister::Rsi, 0x600000000000ull);
    Require(invoke("n88vx3C5nW8") == static_cast<uint64_t>(-1),
        "gettimeofday accepted an unwritable timezone pointer");

    // sceKernelMapNamedFlexibleMemory allocates from the flexible pool.
    const uint64_t flexibleNameAddress = scratch + 0x3C0;
    const char flexibleName[] = "flexible";
    Require(memory->TryWrite(flexibleNameAddress,
        reinterpret_cast<const uint8_t*>(flexibleName), sizeof(flexibleName)),
        "flexible mapping name was not writable");
    const uint64_t flexibleOut0 = scratch + 0x3E0;
    const uint64_t flexibleOut1 = scratch + 0x3E8;
    const uint64_t flexibleOut2 = scratch + 0x3F0;
    const uint64_t zero64 = 0;
    Require(memory->TryWrite(flexibleOut0, reinterpret_cast<const uint8_t*>(&zero64), 8) &&
            memory->TryWrite(flexibleOut1, reinterpret_cast<const uint8_t*>(&zero64), 8),
        "flexible out slots were not writable");
    const auto setFlexibleArgs = [&](uint64_t out, uint64_t length, uint64_t prot,
                                     uint64_t flags, uint64_t name) {
        context.SetReg(HLE::CpuRegister::Rdi, out);
        context.SetReg(HLE::CpuRegister::Rsi, length);
        context.SetReg(HLE::CpuRegister::Rdx, prot);
        context.SetReg(HLE::CpuRegister::Rcx, flags);
        context.SetReg(HLE::CpuRegister::R8, name);
    };
    namespace Flex = Layra::Libs::Kernel::RuntimeCompat::DirectV2;
    setFlexibleArgs(flexibleOut0, 0x10000, 3, 0, flexibleNameAddress);
    Require(invoke("mL8NDH86iQI") == 0, "sceKernelMapNamedFlexibleMemory failed");
    uint64_t flexibleAddress0 = 0;
    Require(memory->TryRead(flexibleOut0, reinterpret_cast<uint8_t*>(&flexibleAddress0), 8) &&
            flexibleAddress0 != 0 && (flexibleAddress0 & 0x3FFF) == 0,
        "sceKernelMapNamedFlexibleMemory returned an invalid address");
    const std::array<uint8_t, 16> flexiblePattern{
        0x10,0x21,0x32,0x43,0x54,0x65,0x76,0x87,
        0x98,0xA9,0xBA,0xCB,0xDC,0xED,0xFE,0x0F};
    std::array<uint8_t, 16> flexibleReadback{};
    Require(memory->TryWrite(flexibleAddress0, flexiblePattern.data(), flexiblePattern.size()) &&
            memory->TryRead(flexibleAddress0, flexibleReadback.data(), flexibleReadback.size()) &&
            flexibleReadback == flexiblePattern,
        "flexible mapping did not permit guest read/write");
    setFlexibleArgs(flexibleOut1, 0x10000, 3, 0, flexibleNameAddress);
    Require(invoke("mL8NDH86iQI") == 0, "second flexible mapping failed");
    uint64_t flexibleAddress1 = 0;
    Require(memory->TryRead(flexibleOut1, reinterpret_cast<uint8_t*>(&flexibleAddress1), 8) &&
            flexibleAddress1 != 0 && flexibleAddress1 != flexibleAddress0,
        "second flexible mapping reused the first address");
    // A nonzero hint is honored when the requested range is free.
    const uint64_t flexibleHint = 0x300000000000ull;
    Require(memory->TryWrite(flexibleOut2, reinterpret_cast<const uint8_t*>(&flexibleHint), 8),
        "flexible hint slot was not writable");
    setFlexibleArgs(flexibleOut2, 0x10000, 3, 0, flexibleNameAddress);
    Require(invoke("mL8NDH86iQI") == 0, "flexible mapping with a hint failed");
    uint64_t flexibleAddress2 = 0;
    Require(memory->TryRead(flexibleOut2, reinterpret_cast<uint8_t*>(&flexibleAddress2), 8) &&
            flexibleAddress2 == flexibleHint,
        "sceKernelMapNamedFlexibleMemory did not honor a free requested address");
    // Reference validation codes.
    setFlexibleArgs(0, 0x10000, 3, 0, flexibleNameAddress);
    Require(invoke("mL8NDH86iQI") == Flex::kInvalidArgument,
        "null flexible out pointer did not return INVALID_ARGUMENT");
    setFlexibleArgs(flexibleOut0, 0, 3, 0, flexibleNameAddress);
    Require(invoke("mL8NDH86iQI") == Flex::kInvalidArgument,
        "zero flexible length did not return INVALID_ARGUMENT");
    setFlexibleArgs(flexibleOut0, 0x100, 3, 0, flexibleNameAddress);
    Require(invoke("mL8NDH86iQI") == Flex::kInvalidArgument,
        "unaligned flexible length did not return INVALID_ARGUMENT");
    setFlexibleArgs(flexibleOut0, 0x10000, 0x8, 0, flexibleNameAddress);
    Require(invoke("mL8NDH86iQI") == Flex::kInvalidArgument,
        "bad flexible protection did not return INVALID_ARGUMENT");
    setFlexibleArgs(flexibleOut0, 0x10000, 3, 0x1, flexibleNameAddress);
    Require(invoke("mL8NDH86iQI") == Flex::kInvalidArgument,
        "bad flexible flags did not return INVALID_ARGUMENT");
    setFlexibleArgs(flexibleOut0, 0x10000, 3, 0, 0);
    Require(invoke("mL8NDH86iQI") == Flex::kMemoryFault,
        "null flexible name did not return MEMORY_FAULT");
    setFlexibleArgs(flexibleOut0, 0x10000, 3, 0, 0x600000000000ull);
    Require(invoke("mL8NDH86iQI") == Flex::kMemoryFault,
        "unreadable flexible name did not return MEMORY_FAULT");
    setFlexibleArgs(0x600000000000ull, 0x10000, 3, 0, flexibleNameAddress);
    Require(invoke("mL8NDH86iQI") == Flex::kMemoryFault,
        "unreadable flexible out pointer did not return MEMORY_FAULT");
    // Overlong name (no terminator within 32 bytes).
    const uint64_t overlongNameAddress = scratch + 0x300;
    std::array<uint8_t, 32> overlongName{};
    overlongName.fill(static_cast<uint8_t>('a'));
    Require(memory->TryWrite(overlongNameAddress, overlongName.data(), overlongName.size()),
        "overlong flexible name was not writable");
    setFlexibleArgs(flexibleOut0, 0x10000, 3, 0, overlongNameAddress);
    Require(invoke("mL8NDH86iQI") == Flex::kNameTooLong,
        "overlong flexible name did not return ENAMETOOLONG");
    // sceKernelMapFlexibleMemory (IWIBBdTHit4) and 4h6F1LLbTiw use the same
    // flexible-pool core without a name argument (KytyPS5 and SharpEmu).
    Require(memory->TryWrite(flexibleOut0, reinterpret_cast<const uint8_t*>(&zero64), 8) &&
            memory->TryWrite(flexibleOut1, reinterpret_cast<const uint8_t*>(&zero64), 8),
        "unnamed flexible out slots were not writable");
    setFlexibleArgs(flexibleOut0, 0x10000, 3, 0, 0);
    Require(invoke("IWIBBdTHit4") == 0, "sceKernelMapFlexibleMemory failed");
    uint64_t flexibleAddress3 = 0;
    Require(memory->TryRead(flexibleOut0, reinterpret_cast<uint8_t*>(&flexibleAddress3), 8) &&
            flexibleAddress3 != 0 && (flexibleAddress3 & 0x3FFF) == 0 &&
            flexibleAddress3 != flexibleAddress0 && flexibleAddress3 != flexibleAddress1,
        "sceKernelMapFlexibleMemory returned an invalid address");
    Require(memory->TryWrite(flexibleAddress3, flexiblePattern.data(), flexiblePattern.size()) &&
            memory->TryRead(flexibleAddress3, flexibleReadback.data(), flexibleReadback.size()) &&
            flexibleReadback == flexiblePattern,
        "unnamed flexible mapping did not permit guest read/write");
    setFlexibleArgs(flexibleOut1, 0x10000, 3, 0x8000, 0x600000000000ull);
    Require(invoke("4h6F1LLbTiw") == 0,
        "sceKernelMapNamedFlexibleMemoryInternal failed with a name-free ABI");
    uint64_t flexibleAddress4 = 0;
    Require(memory->TryRead(flexibleOut1, reinterpret_cast<uint8_t*>(&flexibleAddress4), 8) &&
            flexibleAddress4 != 0 && flexibleAddress4 != flexibleAddress3,
        "4h6F1LLbTiw returned an invalid address");
    setFlexibleArgs(flexibleOut0, 0x100, 3, 0, 0);
    Require(invoke("IWIBBdTHit4") == Flex::kInvalidArgument,
        "unnamed flexible mapping accepted an unaligned length");

    // Flexible backing reused after munmap is zeroed before the new mapping,
    // matching SharpEmu's FlexibleBackingPool clear-on-reuse.
    context.SetReg(HLE::CpuRegister::Rdi, flexibleAddress3);
    context.SetReg(HLE::CpuRegister::Rsi, 0x10000);
    Require(invoke("cQke9UuBQOk") == 0, "flexible unmap before reuse failed");
    Require(memory->TryWrite(flexibleOut0, reinterpret_cast<const uint8_t*>(&zero64), 8),
        "reused flexible out slot was not writable");
    setFlexibleArgs(flexibleOut0, 0x10000, 3, 0, 0);
    Require(invoke("IWIBBdTHit4") == 0, "reused flexible mapping failed");
    uint64_t flexibleAddress5 = 0;
    Require(memory->TryRead(flexibleOut0, reinterpret_cast<uint8_t*>(&flexibleAddress5), 8) &&
            flexibleAddress5 != 0,
        "reused flexible mapping returned an invalid address");
    std::array<uint8_t, 16> reusedReadback{};
    reusedReadback.fill(0xFF);
    Require(memory->TryRead(flexibleAddress5, reusedReadback.data(), reusedReadback.size()) &&
            reusedReadback == std::array<uint8_t, 16>{},
        "reused flexible backing was not zeroed");
}

void TestKernelRuntimeCompatExports() {
    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    HLE::ModuleManager manager;
    Libs::Kernel::KernelExports::RegisterExports(manager);
    Libs::Kernel::RuntimeCompat::Register(manager);
    HLE::CpuContext context(*memory, HLE::Generation::Gen5);
    const auto invokeOn = [&](HLE::CpuContext& target, const char* nid) {
        HLE::ExportedFunction function;
        Require(manager.TryGetExport(nid, HLE::Generation::Gen5, function),
            std::string("missing export ") + nid);
        const auto result = HLE::InvokeHleHandler(function, target);
        Require(!result.threw, std::string("export threw: ") + nid);
        return result.guestRax;
    };
    const auto invoke = [&](const char* nid) { return invokeOn(context, nid); };
    constexpr uint64_t scratch = 0x28000000;
    const auto flags = Core::Loader::ProgramHeaderFlags::Read |
        Core::Loader::ProgramHeaderFlags::Write;
    memory->Map(scratch, 0x4000, 0, nullptr, 0, flags);
    context.fsBase = scratch + 0x3000;
    const uint64_t semaphoreAddress = scratch + 0x100;

    // POSIX sem_*: init, wait, post, destroy and errno reporting.
    context.SetReg(HLE::CpuRegister::Rdi, semaphoreAddress);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    context.SetReg(HLE::CpuRegister::Rdx, 1);
    Require(invoke("pDuPEf3m4fI") == 0, "sem_init failed");
    context.SetReg(HLE::CpuRegister::Rdi, semaphoreAddress);
    Require(invoke("YCV5dGGBcCo") == 0, "sem_wait did not take the initial token");
    Require(invoke("IKP8typ0QUk") == 0, "sem_post failed");
    Require(invoke("YCV5dGGBcCo") == 0, "sem_wait after sem_post failed");
    Require(invoke("cDW233RAwWo") == 0, "sem_destroy failed");
    Require(invoke("cDW233RAwWo") == static_cast<uint64_t>(-1),
        "sem_destroy on an unknown semaphore did not return -1");
    int32_t errnoValue = 0;
    Require(memory->TryRead(context.fsBase + 0x40,
                reinterpret_cast<uint8_t*>(&errnoValue), sizeof(errnoValue)) &&
            errnoValue == 22,
        "sem_destroy failure did not set EINVAL");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rdx, 1);
    Require(invoke("pDuPEf3m4fI") == static_cast<uint64_t>(-1),
        "sem_init with a null address did not return -1");

    // Thread helpers and time exports.
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("GBUY7ywdULE") == 0, "scePthreadRename failed");
    Require(invoke("T72hz6ffq08") == 0, "scePthreadYield failed");
    const uint64_t tscFrequency = invoke("1j3S3n-tTW4");
    Require(tscFrequency > 1000000, "sceKernelGetTscFrequency returned an invalid frequency");
    Require(invoke("4J2sUJmuHZQ") != 0, "sceKernelGetProcessTime returned zero");
    context.SetReg(HLE::CpuRegister::Rdi, 4);
    context.SetReg(HLE::CpuRegister::Rsi, scratch + 0x200);
    Require(invoke("QBi7HCK03hw") == 0, "sceKernelClockGettime failed");

    // sceKernelError (AnyPS5 libkernel System/src/Error.cpp) and
    // sceKernelGetMainSocId (base PS5 value 0x840f80).
    const auto error32 = [](uint32_t code) {
        return static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(code)));
    };
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    Require(invoke("D4yla3vx4tY") == 0, "sceKernelError(0) was not zero");
    context.SetReg(HLE::CpuRegister::Rdi, 1);
    Require(invoke("D4yla3vx4tY") == error32(0x80020001u),
        "sceKernelError(EPERM) value was wrong");
    context.SetReg(HLE::CpuRegister::Rdi, 2);
    Require(invoke("D4yla3vx4tY") == error32(0x80020002u),
        "sceKernelError(ENOENT) value was wrong");
    context.SetReg(HLE::CpuRegister::Rdi, 95);
    Require(invoke("D4yla3vx4tY") == error32(0x8002005fu),
        "sceKernelError(95) value was wrong");
    context.SetReg(HLE::CpuRegister::Rdi, static_cast<uint64_t>(-1));
    Require(invoke("D4yla3vx4tY") == error32(0x8001ffffu),
        "sceKernelError(-1) value was wrong");
    context.SetReg(HLE::CpuRegister::Rdi, 0x80000000ULL);
    Require(invoke("D4yla3vx4tY") == error32(0x00020000u),
        "sceKernelError(INT_MIN) value was wrong");
    context.SetReg(HLE::CpuRegister::Rdi, 0x7FFFFFFFULL);
    Require(invoke("D4yla3vx4tY") == error32(0x0001ffffu),
        "sceKernelError(INT_MAX) value was wrong");
    Require(invoke("0vTn5IDMU9A") == 0x840f80ULL,
        "sceKernelGetMainSocId did not return the base PS5 SoC ID");

    // Fatal exception and _exit calls stop the guest entry.
    HLE::CpuContext exitContext(*memory, HLE::Generation::Gen5);
    exitContext.SetReg(HLE::CpuRegister::Rdi, 0xa0020006u);
    exitContext.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invokeOn(exitContext, "zE-wXIZjLoM") == 0xa0020006ull,
        "sceKernelDebugRaiseExceptionOnReleaseMode did not preserve the error");
    Require(exitContext.WasEntryExitRequested() &&
            exitContext.EntryExitCode() == static_cast<int32_t>(0xa0020006u),
        "sceKernelDebugRaiseExceptionOnReleaseMode did not stop the entry");

    HLE::CpuContext processExitContext(*memory, HLE::Generation::Gen5);
    processExitContext.SetReg(HLE::CpuRegister::Rdi, 7);
    Require(invokeOn(processExitContext, "6Z83sYWFlA8") == 7,
        "_exit did not preserve its status");
            Require(processExitContext.WasEntryExitRequested() &&
                processExitContext.EntryExitCode() == 7,
            "_exit did not stop the entry with its status");

    // Equeue family (SharpEmu KernelEventQueueCompatExports shapes) and
    // scePthreadSetaffinity (PPSA07837 reached both after the missing NIDs).
    const char equeueName[] = "layra-equeue";
    Require(memory->TryWrite(scratch + 0x300,
                reinterpret_cast<const uint8_t*>(equeueName), sizeof(equeueName)),
        "could not seed the equeue name");
    const uint64_t equeueOut = scratch + 0x320;
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, scratch + 0x300);
    Require(invoke("D0OdFMjp46I") == error32(0x80020003u),
        "sceKernelCreateEqueue accepted a null output pointer");
    context.SetReg(HLE::CpuRegister::Rdi, equeueOut);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke("D0OdFMjp46I") == error32(0x80020003u),
        "sceKernelCreateEqueue accepted a null name");
    context.SetReg(HLE::CpuRegister::Rdi, equeueOut);
    context.SetReg(HLE::CpuRegister::Rsi, scratch + 0x300);
    Require(invoke("D0OdFMjp46I") == 0, "sceKernelCreateEqueue failed");
    uint64_t equeueHandle = 0;
    Require(context.TryReadUInt64(equeueOut, equeueHandle) && equeueHandle != 0,
        "sceKernelCreateEqueue did not write a handle");
    const uint64_t equeueEvents = scratch + 0x400;
    const uint64_t equeueOutCount = scratch + 0x460;
    const uint64_t equeueTimeout = scratch + 0x464;
    const uint64_t equeueTimespec = scratch + 0x480;
    context.SetReg(HLE::CpuRegister::Rdi, 0x1234);
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    Require(invoke("4R6-OvI2cEA") == error32(0x80020002u),
        "sceKernelAddUserEvent accepted an unknown queue");
    context.SetReg(HLE::CpuRegister::Rdi, equeueHandle);
    context.SetReg(HLE::CpuRegister::Rsi, 0x1234);
    Require(invoke("4R6-OvI2cEA") == 0, "sceKernelAddUserEvent failed");
    context.SetReg(HLE::CpuRegister::Rdi, equeueHandle);
    context.SetReg(HLE::CpuRegister::Rsi, 0x5678);
    Require(invoke("WDszmSbWuDk") == 0, "sceKernelAddUserEventEdge failed");
    Require(context.TryWriteUInt32(equeueTimeout, 0), "could not seed the equeue timeout");
    context.SetReg(HLE::CpuRegister::Rdi, equeueHandle);
    context.SetReg(HLE::CpuRegister::Rsi, equeueEvents);
    context.SetReg(HLE::CpuRegister::Rdx, 2);
    context.SetReg(HLE::CpuRegister::Rcx, equeueOutCount);
    context.SetReg(HLE::CpuRegister::R8, equeueTimeout);
    Require(invoke("fzyMKs9kim0") == error32(0x8002003Cu),
        "sceKernelWaitEqueue poll on an empty queue did not return TIMED_OUT");
    uint32_t equeueCount = 99;
    Require(context.TryReadUInt32(equeueOutCount, equeueCount) && equeueCount == 0,
        "sceKernelWaitEqueue timeout did not write a zero count");
    context.SetReg(HLE::CpuRegister::Rdi, equeueHandle);
    context.SetReg(HLE::CpuRegister::Rsi, 0x1234);
    context.SetReg(HLE::CpuRegister::Rdx, 0x55AA55AAULL);
    Require(invoke("F6e0kwo4cnk") == 0, "sceKernelTriggerUserEvent failed");
    context.SetReg(HLE::CpuRegister::Rdi, equeueHandle);
    context.SetReg(HLE::CpuRegister::Rsi, 0x5678);
    context.SetReg(HLE::CpuRegister::Rdx, 0x9988776655443322ULL);
    Require(invoke("F6e0kwo4cnk") == 0, "sceKernelTriggerUserEvent failed for an edge event");
    context.SetReg(HLE::CpuRegister::Rdi, equeueHandle);
    context.SetReg(HLE::CpuRegister::Rsi, equeueEvents);
    context.SetReg(HLE::CpuRegister::Rdx, 2);
    context.SetReg(HLE::CpuRegister::Rcx, equeueOutCount);
    context.SetReg(HLE::CpuRegister::R8, equeueTimeout);
    Require(invoke("fzyMKs9kim0") == 0, "sceKernelWaitEqueue did not deliver pending events");
    Require(context.TryReadUInt32(equeueOutCount, equeueCount) && equeueCount == 2,
        "sceKernelWaitEqueue did not report both events");
    uint8_t firstEvent[0x20]{};
    uint8_t secondEvent[0x20]{};
    Require(memory->TryRead(equeueEvents, firstEvent, sizeof(firstEvent)) &&
            memory->TryRead(equeueEvents + 0x20, secondEvent, sizeof(secondEvent)),
        "sceKernelWaitEqueue did not write both event records");
    uint64_t firstIdent = 0, firstUserData = 0, firstData = 0;
    int16_t firstFilter = 0;
    uint16_t firstFlags = 0, secondFlags = 0;
    uint64_t secondIdent = 0, secondUserData = 0;
    std::memcpy(&firstIdent, firstEvent + 0x00, 8);
    std::memcpy(&firstFilter, firstEvent + 0x08, 2);
    std::memcpy(&firstFlags, firstEvent + 0x0A, 2);
    std::memcpy(&firstData, firstEvent + 0x10, 8);
    std::memcpy(&firstUserData, firstEvent + 0x18, 8);
    std::memcpy(&secondIdent, secondEvent + 0x00, 8);
    std::memcpy(&secondFlags, secondEvent + 0x0A, 2);
    std::memcpy(&secondUserData, secondEvent + 0x18, 8);
    Require(firstIdent == 0x1234 && firstFilter == -11 && firstFlags == 0 &&
            firstData == 0 && firstUserData == 0x55AA55AAULL,
        "level user event fields were wrong");
    Require(secondIdent == 0x5678 && secondFlags == 0x20 &&
            secondUserData == 0x9988776655443322ULL,
        "edge user event fields were wrong");
    // The edge event is consumed; the level event stays ready.
    context.SetReg(HLE::CpuRegister::Rdi, equeueHandle);
    context.SetReg(HLE::CpuRegister::Rsi, equeueEvents);
    context.SetReg(HLE::CpuRegister::Rdx, 1);
    context.SetReg(HLE::CpuRegister::Rcx, equeueOutCount);
    context.SetReg(HLE::CpuRegister::R8, equeueTimeout);
    Require(invoke("fzyMKs9kim0") == 0, "level user event was not retained");
    Require(context.TryReadUInt32(equeueOutCount, equeueCount) && equeueCount == 1,
        "level user event count was wrong");
    // Event field getters read the delivered 0x20-byte record.
    Require(context.TryWriteUInt32(equeueEvents + 0x0C, 5),
        "could not seed event fflags");
    context.SetReg(HLE::CpuRegister::Rdi, equeueEvents);
    Require(invoke("mJ7aghmgvfc") == 0x1234, "sceKernelGetEventId was wrong");
    context.SetReg(HLE::CpuRegister::Rdi, equeueEvents);
    Require(invoke("23CPPI1tyBY") == 0xFFFFFFF5ULL,
        "sceKernelGetEventFilter was wrong");
    context.SetReg(HLE::CpuRegister::Rdi, equeueEvents);
    Require(invoke("kwGyyjohI50") == 0, "sceKernelGetEventData was wrong");
    context.SetReg(HLE::CpuRegister::Rdi, equeueEvents);
    Require(invoke("vz+pg2zdopI") == 0x55AA55AAULL, "sceKernelGetEventUserData was wrong");
    context.SetReg(HLE::CpuRegister::Rdi, equeueEvents);
    Require(invoke("Q0qr9AyqJSk") == 5, "sceKernelGetEventFflags was wrong");
    context.SetReg(HLE::CpuRegister::Rdi, equeueEvents);
    Require(invoke("Uu-iDFC9aUc") == error32(0x80020005u),
        "sceKernelGetEventError was wrong");
    context.SetReg(HLE::CpuRegister::Rdi, equeueHandle);
    Require(invoke("QyrxcdBrb0M") == equeueHandle,
        "sceKernelGetKqueueFromEqueue did not return the handle");
    // DeleteUserEvent removes the registration and its pending event.
    context.SetReg(HLE::CpuRegister::Rdi, equeueHandle);
    context.SetReg(HLE::CpuRegister::Rsi, 0x1234);
    Require(invoke("LJDwdSNTnDg") == 0, "sceKernelDeleteUserEvent failed");
    Require(invoke("LJDwdSNTnDg") == error32(0x80020002u),
        "sceKernelDeleteUserEvent accepted an unregistered event");
    context.SetReg(HLE::CpuRegister::Rdi, equeueHandle);
    context.SetReg(HLE::CpuRegister::Rsi, equeueEvents);
    context.SetReg(HLE::CpuRegister::Rdx, 1);
    context.SetReg(HLE::CpuRegister::Rcx, equeueOutCount);
    context.SetReg(HLE::CpuRegister::R8, equeueTimeout);
    Require(invoke("fzyMKs9kim0") == error32(0x8002003Cu),
        "deleted user event was still delivered");
    // HR timer with a zero timespec fires on the next wait; a future timer
    // can be deleted before it fires.
    Require(context.TryWriteUInt64(equeueTimespec, 0) &&
            context.TryWriteUInt64(equeueTimespec + 8, 0),
        "could not seed the HR timer timespec");
    context.SetReg(HLE::CpuRegister::Rdi, equeueHandle);
    context.SetReg(HLE::CpuRegister::Rsi, 0x2A);
    context.SetReg(HLE::CpuRegister::Rdx, equeueTimespec);
    context.SetReg(HLE::CpuRegister::Rcx, 0xBEEF);
    Require(invoke("R74tt43xP6k") == 0, "sceKernelAddHRTimerEvent failed");
    context.SetReg(HLE::CpuRegister::Rdi, equeueHandle);
    context.SetReg(HLE::CpuRegister::Rsi, equeueEvents);
    context.SetReg(HLE::CpuRegister::Rdx, 1);
    context.SetReg(HLE::CpuRegister::Rcx, equeueOutCount);
    context.SetReg(HLE::CpuRegister::R8, equeueTimeout);
    Require(invoke("fzyMKs9kim0") == 0, "due HR timer event was not delivered");
    uint8_t timerEvent[0x20]{};
    Require(memory->TryRead(equeueEvents, timerEvent, sizeof(timerEvent)),
        "could not read the HR timer event");
    uint64_t timerIdent = 0, timerData = 0, timerUserData = 0;
    int16_t timerFilter = 0;
    uint16_t timerFlags = 0;
    std::memcpy(&timerIdent, timerEvent + 0x00, 8);
    std::memcpy(&timerFilter, timerEvent + 0x08, 2);
    std::memcpy(&timerFlags, timerEvent + 0x0A, 2);
    std::memcpy(&timerData, timerEvent + 0x10, 8);
    std::memcpy(&timerUserData, timerEvent + 0x18, 8);
    Require(timerIdent == 0x2A && timerFilter == -15 && timerFlags == 0x30 &&
            timerData == 1 && timerUserData == 0xBEEF,
        "HR timer event fields were wrong");
    context.SetReg(HLE::CpuRegister::Rdi, equeueHandle);
    Require(invoke("J+LF6LwObXU") == error32(0x80020002u),
        "sceKernelDeleteHRTimerEvent accepted a fired timer");
    Require(context.TryWriteUInt64(equeueTimespec, 60) &&
            context.TryWriteUInt64(equeueTimespec + 8, 0),
        "could not seed the future HR timer timespec");
    context.SetReg(HLE::CpuRegister::Rdi, equeueHandle);
    context.SetReg(HLE::CpuRegister::Rsi, 0x2B);
    context.SetReg(HLE::CpuRegister::Rdx, equeueTimespec);
    context.SetReg(HLE::CpuRegister::Rcx, 0xCAFE);
    Require(invoke("R74tt43xP6k") == 0, "sceKernelAddHRTimerEvent failed for a future timer");
    context.SetReg(HLE::CpuRegister::Rdi, equeueHandle);
    Require(invoke("J+LF6LwObXU") == 0, "sceKernelDeleteHRTimerEvent failed");
    context.SetReg(HLE::CpuRegister::Rdi, equeueHandle);
    context.SetReg(HLE::CpuRegister::Rsi, equeueEvents);
    context.SetReg(HLE::CpuRegister::Rdx, 1);
    context.SetReg(HLE::CpuRegister::Rcx, equeueOutCount);
    context.SetReg(HLE::CpuRegister::R8, equeueTimeout);
    Require(invoke("fzyMKs9kim0") == error32(0x8002003Cu),
        "deleted HR timer was still delivered");
    // DeleteEqueue removes the handle; a second delete reports NOT_FOUND.
    context.SetReg(HLE::CpuRegister::Rdi, equeueHandle);
    Require(invoke("jpFjmgAC5AE") == 0, "sceKernelDeleteEqueue failed");
    context.SetReg(HLE::CpuRegister::Rdi, equeueHandle);
    Require(invoke("jpFjmgAC5AE") == error32(0x80020002u),
        "sceKernelDeleteEqueue accepted an unknown handle");
    context.SetReg(HLE::CpuRegister::Rdi, equeueHandle);
    context.SetReg(HLE::CpuRegister::Rsi, equeueEvents);
    context.SetReg(HLE::CpuRegister::Rdx, 1);
    context.SetReg(HLE::CpuRegister::Rcx, equeueOutCount);
    context.SetReg(HLE::CpuRegister::R8, equeueTimeout);
    Require(invoke("fzyMKs9kim0") == error32(0x80020002u),
        "sceKernelWaitEqueue accepted a deleted handle");

    // scePthreadSetaffinity (SharpEmu KernelPthreadExtendedCompatExports.cs).
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, 0xFF);
    Require(invoke("bt3CTBKmGyI") == error32(0x80020003u),
        "scePthreadSetaffinity accepted thread handle 0");
    context.SetReg(HLE::CpuRegister::Rdi, 1);
    context.SetReg(HLE::CpuRegister::Rsi, 0x0F);
    Require(invoke("bt3CTBKmGyI") == 0, "scePthreadSetaffinity failed");
}

void TestReserveVirtualRangeOverwrite() {
    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    HLE::ModuleManager manager;
    Libs::Kernel::KernelExports::RegisterExports(manager);
    Libs::Kernel::RuntimeCompat::Register(manager);
    HLE::CpuContext context(*memory, HLE::Generation::Gen5);
    const auto invoke = [&](const char* nid) {
        HLE::ExportedFunction function;
        Require(manager.TryGetExport(nid, HLE::Generation::Gen5, function),
            std::string("missing export ") + nid);
        const auto result = HLE::InvokeHleHandler(function, context);
        Require(!result.threw, std::string("export threw: ") + nid);
        return result.guestRax;
    };
    const auto error32 = [](uint32_t code) {
        return static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(code)));
    };
    constexpr uint64_t base = 0x58000000;
    constexpr uint64_t slot = 0x59000000;
    const auto flags = Core::Loader::ProgramHeaderFlags::Read |
        Core::Loader::ProgramHeaderFlags::Write;
    memory->Map(base, 0x10000, 0, nullptr, 0, flags);
    memory->Map(slot, 0x4000, 0, nullptr, 0, flags);
    const uint64_t requested = base + 0x4000;
    Require(memory->TryWrite(slot, reinterpret_cast<const uint8_t*>(&requested), sizeof(requested)),
        "could not seed the ReserveVirtualRange hint slot");
    context.SetReg(HLE::CpuRegister::Rdi, slot);
    context.SetReg(HLE::CpuRegister::Rsi, 0x8000);
    context.SetReg(HLE::CpuRegister::Rdx, 0x400010);
    context.SetReg(HLE::CpuRegister::Rcx, 0x4000);
    Require(invoke("7oxv3PPCumo") == 0,
        "fixed ReserveVirtualRange without NO_OVERWRITE failed on an overlap");
    uint64_t selected = 0;
    Require(context.TryReadUInt64(slot, selected) && selected == requested,
        "fixed ReserveVirtualRange changed the requested base");
    bool foundReserved = false;
    for (const auto& region : memory->SnapshotRegions()) {
        if (region.virtualAddress == requested && region.memorySize == 0x8000 && region.reserved) {
            foundReserved = true;
            break;
        }
    }
    Require(foundReserved,
        "fixed ReserveVirtualRange did not replace the overlapping range with a reservation");
    // With NO_OVERWRITE (0x80) the same overlap must keep reporting NO_SPACE.
    context.SetReg(HLE::CpuRegister::Rdi, slot);
    context.SetReg(HLE::CpuRegister::Rsi, 0x4000);
    context.SetReg(HLE::CpuRegister::Rdx, 0x400090);
    context.SetReg(HLE::CpuRegister::Rcx, 0x4000);
    Require(invoke("7oxv3PPCumo") == error32(0x8002000Cu),
        "fixed ReserveVirtualRange with NO_OVERWRITE did not report NO_SPACE");
    foundReserved = false;
    for (const auto& region : memory->SnapshotRegions()) {
        if (region.virtualAddress == requested && region.memorySize == 0x8000 && region.reserved) {
            foundReserved = true;
            break;
        }
    }
    Require(foundReserved,
        "rejected NO_OVERWRITE reservation changed the existing reservation");
}

void TestAllocationLedger() {
    auto& log = Layra::Logging::Log::Instance();
    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    const auto flags = Core::Loader::ProgramHeaderFlags::Read |
        Core::Loader::ProgramHeaderFlags::Write;
    const auto findMessage = [&](const std::string& needle) {
        for (const auto& entry : log.Snapshot()) {
            if (entry.message.find(needle) != std::string::npos) return true;
        }
        return false;
    };

    // Mapping over a live range without a prior unmap logs both ranges and
    // both source calls.
    log.Clear();
    memory->MapSourced(0x5A000000, 0x8000, 0, nullptr, 0, flags, 0xF2, 0x0C, "MapDirect");
    memory->MapSourced(0x5A004000, 0x4000, 0, nullptr, 0, flags, 0xF2, 0x0C,
                       "BatchMap op=0");
    const auto overlapEntries = log.Snapshot();
    bool sawOverlap = false;
    for (const auto& entry : overlapEntries) {
        if (entry.message.find("ALLOC_OVERLAP") == std::string::npos) continue;
        sawOverlap = true;
        Require(entry.message.find("new=[start=0x5A004000 length=0x4000") != std::string::npos,
            "ALLOC_OVERLAP did not report the new range");
        Require(entry.message.find("source=BatchMap op=0") != std::string::npos,
            "ALLOC_OVERLAP did not report the new source call");
        Require(entry.message.find("live=[start=0x5A000000 length=0x8000") != std::string::npos,
            "ALLOC_OVERLAP did not report the live range");
        Require(entry.message.find("source=MapDirect") != std::string::npos,
            "ALLOC_OVERLAP did not report the live source call");
    }
    Require(sawOverlap, "overlapping live map did not log ALLOC_OVERLAP");

    // Unmapping a fully live range is quiet, and a later remap of the same
    // range must not report an overlap.
    Require(memory->UnmapSourced(0x5A000000, 0x8000, "Munmap"),
        "ledger unmap of the live range failed");
    Require(!findMessage("ALLOC_UNMAP"), "fully live unmap logged an unmap warning");
    log.Clear();
    memory->MapSourced(0x5A004000, 0x4000, 0, nullptr, 0, flags, 0xF2, 0x0C, "MapDirect");
    Require(!findMessage("ALLOC_OVERLAP"),
        "remap after unmap logged ALLOC_OVERLAP");
    bool sawVaRemap = false;
    for (const auto& entry : log.Snapshot()) {
        if (entry.message.find("ALLOC_REMAP new=[va=0x5A004000") == std::string::npos) continue;
        sawVaRemap = true;
        Require(entry.message.find(
                "offset=0x0 length=0x4000 prot=0xF2 type=0xC source=MapDirect") !=
            std::string::npos, "ALLOC_REMAP did not report the new source/offset/protection");
        Require(entry.message.find(
                "old=[va=0x5A004000 offset=0x0 length=0x4000 prot=0xF2 type=0xC source=BatchMap op=0") !=
            std::string::npos, "ALLOC_REMAP did not report the old source/offset/protection");
        Require(entry.message.find("unmappedBy=Munmap") != std::string::npos,
            "ALLOC_REMAP did not report the unmap source");
        Require(entry.message.find("sameOffset=1") != std::string::npos,
            "ALLOC_REMAP did not report sameOffset=1");
    }
    Require(sawVaRemap, "VA remap after unmap did not log ALLOC_REMAP");

    // Unmapping a range that was never live logs ALLOC_UNMAP_NOT_LIVE.
    log.Clear();
    Require(!memory->UnmapSourced(0x5B000000, 0x4000, "Munmap"),
        "unmap of a non-live range succeeded");
    Require(findMessage("ALLOC_UNMAP_NOT_LIVE"),
        "unmap of a non-live range did not log ALLOC_UNMAP_NOT_LIVE");

    // Unmapping a range that is only partly live logs ALLOC_UNMAP_PARTIAL
    // with the live source.
    memory->MapSourced(0x5C000000, 0x8000, 0, nullptr, 0, flags, 0xF2, 0x0C, "MapDirect");
    log.Clear();
    Require(!memory->UnmapSourced(0x5C004000, 0x8000, "Munmap"),
        "unmap of a partly live range succeeded");
    Require(findMessage("ALLOC_UNMAP_PARTIAL"),
        "unmap of a partly live range did not log ALLOC_UNMAP_PARTIAL");
    Require(findMessage("source=MapDirect"),
        "ALLOC_UNMAP_PARTIAL did not report the live source call");

    // Adjacent ELF load segments can share one boundary page. That expected
    // share is tagged separately instead of logging ALLOC_OVERLAP.
    log.Clear();
    memory->MapSourced(0x5E000000, 0x8000, 0, nullptr, 0, flags, 0xF2, 0x0C,
                       "SelfLoader ELF segment");
    memory->MapSourced(0x5E007000, 0x4000, 0, nullptr, 0, flags, 0xF2, 0x0C,
                       "SelfLoader ELF segment");
    Require(!findMessage("ALLOC_OVERLAP"),
        "ELF segment boundary page share logged ALLOC_OVERLAP");
    Require(findMessage("ALLOC_SHARE_EXPECTED"),
        "ELF segment boundary page share was not tagged as expected");
    Require(memory->UnmapSourced(0x5E000000, 0xB000, "Munmap"),
        "ELF boundary-share unmap failed");
    log.Clear();
    memory->MapSourced(0x5E100000, 0x8000, 0, nullptr, 0, flags, 0xF2, 0x0C,
                       "SelfLoader ELF segment");
    memory->MapSourced(0x5E105000, 0x4000, 0, nullptr, 0, flags, 0xF2, 0x0C,
                       "SelfLoader ELF segment");
    Require(findMessage("ALLOC_OVERLAP"),
        "real overlap between ELF segments was hidden as an expected share");
    Require(memory->UnmapSourced(0x5E100000, 0x9000, "Munmap"),
        "ELF real-overlap unmap failed");

    // Direct-memory physical alias ledger: mapping the same physical range at
    // a second live virtual address logs ALLOC_ALIAS with both views.
    Require(memory->InitializeDirectBacking(0x200000),
        "direct backing initialization failed");
    log.Clear();
    Require(memory->MapBackedSourced(0x5F000000, 0x4000, 0x10000, flags, 0xF2, 0x0C,
            "sceKernelMapDirectMemory", true), "first direct-backed map failed");
    Require(!findMessage("ALLOC_ALIAS"), "first direct view logged ALLOC_ALIAS");
    Require(memory->MapBackedSourced(0x5F010000, 0x4000, 0x10000, flags, 0xF2, 0x0C,
            "sceKernelBatchMap op=0", true), "second direct-backed alias map failed");
    bool sawAlias = false;
    for (const auto& entry : log.Snapshot()) {
        if (entry.message.find("ALLOC_ALIAS") == std::string::npos) continue;
        sawAlias = true;
        Require(entry.message.find(
                "new=[va=0x5F010000 offset=0x10000 length=0x4000 source=sceKernelBatchMap op=0]") !=
            std::string::npos, "ALLOC_ALIAS did not report the new view");
        Require(entry.message.find(
                "live=[va=0x5F000000 offset=0x10000 length=0x4000 source=sceKernelMapDirectMemory]") !=
            std::string::npos, "ALLOC_ALIAS did not report the live view");
        Require(entry.message.find("alias=[offset=0x10000 length=0x4000]") !=
            std::string::npos, "ALLOC_ALIAS did not report the physical range");
    }
    Require(sawAlias, "second live virtual mapping did not log ALLOC_ALIAS");
    Require(findMessage("ALLOC_ALIAS_EXPECTED expected=1"),
        "direct-memory alias was not tagged as expected");
    Require(memory->UnmapSourced(0x5F000000, 0x4000, "Munmap") &&
            memory->UnmapSourced(0x5F010000, 0x4000, "Munmap"),
        "direct alias unmap failed");
    log.Clear();
    Require(memory->MapBackedSourced(0x5F020000, 0x4000, 0x10000, flags, 0xF2, 0x0C,
            "sceKernelMapNamedDirectMemory", true), "direct remap after unmap failed");
    Require(!findMessage("ALLOC_ALIAS"), "direct remap after unmap logged ALLOC_ALIAS");
    Require(memory->UnmapSourced(0x5F020000, 0x4000, "Munmap"),
        "direct remap unmap failed");
    log.Clear();
    Require(memory->MapBacked(0x5F030000, 0x4000, 0x10000, flags) &&
            memory->MapBacked(0x5F040000, 0x4000, 0x10000, flags),
        "untracked MapBacked mapping failed");
    Require(!findMessage("ALLOC_ALIAS"),
        "untracked MapBacked mapping entered the direct physical alias ledger");
    Require(memory->UnmapSourced(0x5F030000, 0x4000, "Munmap") &&
            memory->UnmapSourced(0x5F040000, 0x4000, "Munmap"),
        "untracked MapBacked unmap failed");

    // ResetAllocationLedger clears the live entries and restarts sequences.
    memory->ResetAllocationLedger();
    Require(memory->SnapshotAllocationLedger().empty(),
        "ResetAllocationLedger did not clear the ledger");
    memory->MapSourced(0x5D000000, 0x4000, 0, nullptr, 0, flags, 0xF2, 0x0C, "MapDirect");
    const auto resetEntries = memory->SnapshotAllocationLedger();
    Require(resetEntries.size() == 1 && resetEntries[0].sequence == 1,
        "ResetAllocationLedger did not restart the sequence number");
    log.Clear();
}

void TestPthreadKeysAndTimedwait() {
    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    HLE::ModuleManager manager;
    Libs::Kernel::KernelExports::RegisterExports(manager);
    Libs::Kernel::RuntimeCompat::Register(manager);
    HLE::CpuContext context(*memory, HLE::Generation::Gen5);
    const auto invokeOn = [&](HLE::CpuContext& target, const char* nid) {
        HLE::ExportedFunction function;
        Require(manager.TryGetExport(nid, HLE::Generation::Gen5, function),
            std::string("missing export ") + nid);
        const auto result = HLE::InvokeHleHandler(function, target);
        Require(!result.threw, std::string("export threw: ") + nid);
        return result.guestRax;
    };
    const auto invoke = [&](const char* nid) { return invokeOn(context, nid); };
    constexpr uint64_t scratch = 0x29000000;
    const auto flags = Core::Loader::ProgramHeaderFlags::Read |
        Core::Loader::ProgramHeaderFlags::Write;
    memory->Map(scratch, 0x4000, 0, nullptr, 0, flags);
    const uint64_t keySlot = scratch + 0x100;
    const uint64_t attrSlot = scratch + 0x110;
    const uint64_t paramSlot = scratch + 0x120;
    const uint64_t mutexSlot = scratch + 0x130;
    const uint64_t condSlot = scratch + 0x138;
    const uint64_t timeoutSlot = scratch + 0x140;
    const uint64_t invalidArgument = static_cast<uint64_t>(static_cast<int64_t>(
        HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT));
    const uint64_t timedOut = static_cast<uint64_t>(static_cast<int64_t>(
        HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_TIMED_OUT));

    // Thread-specific keys: create, get, set, delete, and slot reuse.
    context.SetReg(HLE::CpuRegister::Rdi, keySlot);
    context.SetReg(HLE::CpuRegister::Rsi, 0x1234);
    Require(invoke("geDaqgH9lTg") == 0, "scePthreadKeyCreate failed");
    uint32_t key = 0;
    Require(memory->TryRead(keySlot, reinterpret_cast<uint8_t*>(&key), sizeof(key)) && key == 0,
        "scePthreadKeyCreate did not write key 0");
    context.SetReg(HLE::CpuRegister::Rdi, key);
    Require(invoke("eoht7mQOCmo") == 0, "scePthreadGetspecific did not start null");
    context.SetReg(HLE::CpuRegister::Rdi, key);
    context.SetReg(HLE::CpuRegister::Rsi, 0xABCDEF);
    Require(invoke("+BzXYkqYeLE") == 0, "scePthreadSetspecific failed");
    Require(invoke("eoht7mQOCmo") == 0xABCDEF, "scePthreadGetspecific lost the value");
    Require(invoke("0-KXaS70xy4") == 0xABCDEF, "pthread_getspecific lost the value");
    context.SetReg(HLE::CpuRegister::Rdi, key);
    context.SetReg(HLE::CpuRegister::Rsi, 0x55);
    Require(invoke("WrOLvHU0yQM") == 0, "pthread_setspecific failed");
    Require(invoke("eoht7mQOCmo") == 0x55, "pthread_setspecific did not store the value");
    context.SetReg(HLE::CpuRegister::Rdi, 999);
    context.SetReg(HLE::CpuRegister::Rsi, 0x55);
    Require(invoke("WrOLvHU0yQM") == 22, "pthread_setspecific did not return EINVAL");
    context.SetReg(HLE::CpuRegister::Rdi, 999);
    Require(invoke("+BzXYkqYeLE") == invalidArgument,
        "scePthreadSetspecific accepted an unknown key");

    context.SetReg(HLE::CpuRegister::Rdi, key);
    Require(invoke("PrdHuuDekhY") == 0, "scePthreadKeyDelete failed");
    context.SetReg(HLE::CpuRegister::Rdi, key);
    Require(invoke("eoht7mQOCmo") == 0, "a deleted key still returned a value");
    context.SetReg(HLE::CpuRegister::Rdi, key);
    Require(invoke("PrdHuuDekhY") == invalidArgument,
        "scePthreadKeyDelete accepted an unknown key");
    context.SetReg(HLE::CpuRegister::Rdi, key);
    context.SetReg(HLE::CpuRegister::Rsi, 0x55);
    Require(invoke("+BzXYkqYeLE") == invalidArgument,
        "scePthreadSetspecific accepted the deleted key 0");
    context.SetReg(HLE::CpuRegister::Rdi, keySlot);
    Require(invoke("mqULNdimTn0") == 0, "pthread_key_create failed");
    uint32_t recreated = 0;
    Require(memory->TryRead(keySlot, reinterpret_cast<uint8_t*>(&recreated), sizeof(recreated)) &&
            recreated == 0, "pthread_key_create did not reuse key slot 0");
    context.SetReg(HLE::CpuRegister::Rdi, recreated);
    Require(invoke("0-KXaS70xy4") == 0,
        "a recreated key exposed a value from the deleted key generation");

    // Thread id, priority and attribute exports used by the bundled libc.
    const uint64_t currentThread = static_cast<uint32_t>(
        HLE::GuestThreadExecution::CurrentGuestThreadHandle());
    Require(invoke("EI-5-jlq2dE") == currentThread,
        "scePthreadGetthreadid did not return the current thread id");
    Require(invoke("3eqs37G74-s") == currentThread,
        "pthread_getthreadid_np did not return the current thread id");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, 700);
    Require(invoke("a2P9wYGeZvc") == 22, "pthread_setprio accepted thread 0");
    context.SetReg(HLE::CpuRegister::Rdi, 5);
    Require(invoke("a2P9wYGeZvc") == 0, "pthread_setprio failed");

    context.SetReg(HLE::CpuRegister::Rdi, attrSlot);
    Require(invoke("wtkt-teR1so") == 0, "pthread_attr_init failed");
    context.SetReg(HLE::CpuRegister::Rdi, attrSlot);
    context.SetReg(HLE::CpuRegister::Rsi, paramSlot);
    Require(invoke("qlk9pSLsUmM") == 0, "pthread_attr_getschedparam failed");
    int32_t priority = 0;
    Require(memory->TryRead(paramSlot, reinterpret_cast<uint8_t*>(&priority), sizeof(priority)) &&
            priority == 700,
        "pthread_attr_getschedparam did not write the default priority");
    context.SetReg(HLE::CpuRegister::Rdi, attrSlot);
    context.SetReg(HLE::CpuRegister::Rsi, paramSlot);
    Require(invoke("euKRgm0Vn2M") == 0, "pthread_attr_setschedparam failed");
    context.SetReg(HLE::CpuRegister::Rdi, attrSlot);
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    Require(invoke("E+tyo3lp5Lw") == 0, "pthread_attr_setdetachstate failed");
    context.SetReg(HLE::CpuRegister::Rdi, attrSlot);
    context.SetReg(HLE::CpuRegister::Rsi, 0x100000);
    Require(invoke("2Q0z6rnBrTE") == 0, "pthread_attr_setstacksize failed");
    context.SetReg(HLE::CpuRegister::Rdi, attrSlot);
    Require(invoke("zHchY8ft5pk") == 0, "pthread_attr_destroy failed");

    // pthread_cond_timedwait: an expired deadline returns ETIMEDOUT (60) after
    // reacquiring the mutex, and a future deadline waits before timing out.
    context.SetReg(HLE::CpuRegister::Rdi, mutexSlot);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke("ttHNfU+qDBU") == 0, "timedwait mutex init failed");
    context.SetReg(HLE::CpuRegister::Rdi, condSlot);
    Require(invoke("0TyVk4MSLt0") == 0, "timedwait cond init failed");
    const auto writeTimeout = [&](int64_t millisFromNow) {
        const auto deadline = std::chrono::system_clock::now() +
            std::chrono::milliseconds(millisFromNow);
        const auto whole = std::chrono::duration_cast<std::chrono::seconds>(
            deadline.time_since_epoch());
        const int64_t timespec[2] = {
            static_cast<int64_t>(whole.count()),
            static_cast<int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                deadline.time_since_epoch() - whole).count())};
        Require(memory->TryWrite(timeoutSlot, reinterpret_cast<const uint8_t*>(timespec),
                    sizeof(timespec)), "could not write the timedwait deadline");
    };
    context.SetReg(HLE::CpuRegister::Rdi, mutexSlot);
    Require(invoke("7H0iTOciTLo") == 0, "timedwait mutex lock failed");
    writeTimeout(-20);
    context.SetReg(HLE::CpuRegister::Rdi, condSlot);
    context.SetReg(HLE::CpuRegister::Rsi, mutexSlot);
    context.SetReg(HLE::CpuRegister::Rdx, timeoutSlot);
    auto start = std::chrono::steady_clock::now();
    Require(invoke("27bAgiJmOh0") == 60,
        "pthread_cond_timedwait did not return ETIMEDOUT 60 for an expired deadline");
    Require(std::chrono::steady_clock::now() - start < std::chrono::seconds(1),
        "pthread_cond_timedwait blocked for an expired deadline");
    context.SetReg(HLE::CpuRegister::Rdi, mutexSlot);
    Require(invoke("2Z+PpY6CaJg") == 0,
        "pthread_cond_timedwait did not reacquire the mutex");

    context.SetReg(HLE::CpuRegister::Rdi, mutexSlot);
    Require(invoke("7H0iTOciTLo") == 0, "timedwait mutex relock failed");
    writeTimeout(25);
    context.SetReg(HLE::CpuRegister::Rdi, condSlot);
    context.SetReg(HLE::CpuRegister::Rsi, mutexSlot);
    context.SetReg(HLE::CpuRegister::Rdx, timeoutSlot);
    start = std::chrono::steady_clock::now();
    Require(invoke("27bAgiJmOh0") == 60,
        "pthread_cond_timedwait did not time out on a future deadline");
    const auto elapsed = std::chrono::steady_clock::now() - start;
    Require(elapsed >= std::chrono::milliseconds(5) && elapsed < std::chrono::seconds(2),
        "pthread_cond_timedwait did not wait for the requested duration");
    context.SetReg(HLE::CpuRegister::Rdi, mutexSlot);
    Require(invoke("2Z+PpY6CaJg") == 0, "timedwait mutex unlock failed");

    // scePthreadCondTimedwait takes relative microseconds and returns SCE codes.
    context.SetReg(HLE::CpuRegister::Rdi, mutexSlot);
    Require(invoke("7H0iTOciTLo") == 0, "sce timedwait mutex lock failed");
    context.SetReg(HLE::CpuRegister::Rdi, condSlot);
    context.SetReg(HLE::CpuRegister::Rsi, mutexSlot);
    context.SetReg(HLE::CpuRegister::Rdx, 15000);
    Require(invoke("BmMjYxmew1w") == timedOut,
        "scePthreadCondTimedwait did not return ORBIS_GEN2_ERROR_TIMED_OUT");
    context.SetReg(HLE::CpuRegister::Rdi, mutexSlot);
    Require(invoke("2Z+PpY6CaJg") == 0, "sce timedwait mutex unlock failed");

    // A signal from another thread wakes a timed wait before its deadline.
    const uint64_t wakeMutexSlot = scratch + 0x150;
    const uint64_t wakeCondSlot = scratch + 0x158;
    context.SetReg(HLE::CpuRegister::Rdi, wakeMutexSlot);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    Require(invoke("ttHNfU+qDBU") == 0, "wake mutex init failed");
    context.SetReg(HLE::CpuRegister::Rdi, wakeCondSlot);
    Require(invoke("0TyVk4MSLt0") == 0, "wake cond init failed");
    writeTimeout(3000);
    std::atomic_bool waiterLocked{false};
    uint64_t waiterWaitResult = 0xFFFFFFFFFFFFFFFFULL;
    uint64_t waiterUnlockResult = 0xFFFFFFFFFFFFFFFFULL;
    std::thread waiter([&] {
        HLE::CpuContext waiterContext(*memory, HLE::Generation::Gen5);
        waiterContext.SetReg(HLE::CpuRegister::Rdi, wakeMutexSlot);
        Require(invokeOn(waiterContext, "7H0iTOciTLo") == 0,
            "timedwait waiter could not lock its mutex");
        waiterLocked.store(true, std::memory_order_release);
        waiterContext.SetReg(HLE::CpuRegister::Rdi, wakeCondSlot);
        waiterContext.SetReg(HLE::CpuRegister::Rsi, wakeMutexSlot);
        waiterContext.SetReg(HLE::CpuRegister::Rdx, timeoutSlot);
        waiterWaitResult = invokeOn(waiterContext, "27bAgiJmOh0");
        waiterContext.SetReg(HLE::CpuRegister::Rdi, wakeMutexSlot);
        waiterUnlockResult = invokeOn(waiterContext, "2Z+PpY6CaJg");
    });
    const auto lockDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!waiterLocked.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < lockDeadline) std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    context.SetReg(HLE::CpuRegister::Rdi, wakeCondSlot);
    Require(invoke("2MOy+rUfuhQ") == 0, "pthread_cond_signal failed");
    waiter.join();
    Require(waiterWaitResult == 0, "pthread_cond_timedwait was not woken by the signal");
    Require(waiterUnlockResult == 0,
        "pthread_cond_timedwait did not reacquire the mutex after the signal");
}

void TestLogRepeatSuppression() {
    auto& log = Layra::Logging::Log::Instance();
    log.Clear();
    LOG_INFO("TEST", "log start");
    log.Clear();
    for (int i = 0; i < 8; ++i) {
        LOG_INFO("TEST", "duplicate message");
    }
    LOG_INFO("TEST", "next message");
    const auto entries = log.Snapshot();
    Require(entries.size() == 3,
        "log repeat suppression wrote an unexpected number of entries");
    Require(entries[0].message == "duplicate message",
        "first log entry was not the original message");
    Require(entries[1].category == "LOG" &&
            entries[1].message.find("7 more time") != std::string::npos,
        "log repeat summary did not report seven repeats");
    Require(entries[2].message == "next message",
        "log repeat summary was not followed by the next message");
    log.Clear();
}

void TestKernelBatchMap() {
    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    HLE::ModuleManager manager;
    Libs::Kernel::RuntimeCompat::Register(manager);
    HLE::CpuContext context(*memory, HLE::Generation::Gen5);
    const auto invoke = [&](const char* nid) {
        HLE::ExportedFunction function;
        Require(manager.TryGetExport(nid, HLE::Generation::Gen5, function),
            std::string("missing export ") + nid);
        const auto result = HLE::InvokeHleHandler(function, context);
        Require(!result.threw, std::string("export threw: ") + nid);
        return result.guestRax;
    };
    const auto flags = Core::Loader::ProgramHeaderFlags::Read |
        Core::Loader::ProgramHeaderFlags::Write;
    constexpr uint64_t scratch = 0x27000000;
    memory->Map(scratch, 0x4000, 0, nullptr, 0, flags);
    // Start this test with a fresh per-run BatchMap call counter and log.
    Libs::Kernel::RuntimeCompat::ResetProcessState();
    Layra::Logging::Log::Instance().Clear();
    constexpr uint64_t directTarget = 0x1000000000ull;
    constexpr uint64_t flexibleTarget = 0x1000100000ull;
    constexpr uint64_t directTarget2 = 0x1000200000ull;
    const uint64_t physicalSlot = scratch + 0x100;
    const uint64_t processedSlot = scratch + 0x180;
    const uint64_t entries = scratch + 0x200;
    const uint64_t info = scratch + 0x300;
    const uint64_t zero = 0;
    Require(memory->TryWrite(physicalSlot, reinterpret_cast<const uint8_t*>(&zero), 8) &&
            memory->TryWrite(processedSlot, reinterpret_cast<const uint8_t*>(&zero), 8),
        "batch-map scratch slots were not writable");
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, 16ull * 1024ull * 1024ull);
    context.SetReg(HLE::CpuRegister::Rdx, 0x20000);
    context.SetReg(HLE::CpuRegister::Rcx, 0x4000);
    context.SetReg(HLE::CpuRegister::R8, 12);
    context.SetReg(HLE::CpuRegister::R9, physicalSlot);
    Require(invoke("rTXw65xmLIA") == 0, "batch-map direct allocation failed");
    int64_t physical = -1;
    Require(memory->TryRead(physicalSlot, reinterpret_cast<uint8_t*>(&physical),
            sizeof(physical)) && physical >= 0,
        "batch-map direct allocation returned no pool offset");
    const auto writeEntry = [&](uint64_t start, uint64_t offset, uint64_t length,
                                uint8_t protection, uint8_t type, int32_t operation) {
        uint8_t raw[32]{};
        std::memcpy(raw + 0, &start, sizeof(start));
        std::memcpy(raw + 8, &offset, sizeof(offset));
        std::memcpy(raw + 16, &length, sizeof(length));
        raw[24] = protection;
        raw[25] = type;
        std::memcpy(raw + 28, &operation, sizeof(operation));
        Require(memory->TryWrite(entries, raw, sizeof(raw)),
            "batch-map entry was not writable");
    };
    const auto readU64 = [&](uint64_t address) {
        uint64_t value = 0;
        Require(memory->TryRead(address, reinterpret_cast<uint8_t*>(&value), sizeof(value)),
            "batch-map 64-bit value was not readable");
        return value;
    };
    const auto readI32 = [&](uint64_t address) {
        int32_t value = 0;
        Require(memory->TryRead(address, reinterpret_cast<uint8_t*>(&value), sizeof(value)),
            "batch-map 32-bit value was not readable");
        return value;
    };

    // BatchMap maps direct memory at the guest's fixed address, keeps the
    // requested start in the entry, and reports the processed entry count.
    writeEntry(directTarget, static_cast<uint64_t>(physical), 0x10000, 0xf2, 0x0c, 0);
    context.SetReg(HLE::CpuRegister::Rdi, entries);
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    context.SetReg(HLE::CpuRegister::Rdx, processedSlot);
    context.SetReg(HLE::CpuRegister::Rcx, 0xDEADBEEF);
    Require(invoke("2SKEx6bSq-4") == 0, "sceKernelBatchMap direct map failed");
    bool sawFirstBatchMapLog = false;
    for (const auto& entry : Layra::Logging::Log::Instance().Snapshot()) {
        if (entry.category != "BATCHMAP" || entry.message.find("call=1 ") == std::string::npos) continue;
        sawFirstBatchMapLog = true;
        Require(entry.message.find("api=sceKernelBatchMap ") != std::string::npos,
            "BatchMap decode log did not name sceKernelBatchMap");
        Require(entry.message.find("entries=1 index=0 operation=0 ") != std::string::npos,
            "BatchMap decode log did not report entry count, index and operation");
        Require(entry.message.find("address=0x1000000000 length=0x10000 ") != std::string::npos,
            "BatchMap decode log did not report address and length");
        Require(entry.message.find("protection=0xf2 type=0xc offset=0x0") != std::string::npos,
            "BatchMap decode log did not report protection, type and offset");
        Require(entry.message.find("flags=0x10 requested=0x1000000000 returned=0x1000000000 modified=0") !=
            std::string::npos,
            "BatchMap decode log did not report requested, returned and modified address state");
    }
    Require(sawFirstBatchMapLog, "first BatchMap call did not log decoded entry fields");
    Require(readU64(entries) == directTarget,
        "fixed batch map changed the requested start address");
    Require(readI32(processedSlot) == 1,
        "sceKernelBatchMap reported the wrong processed count");
    const uint8_t marker = 0x5A;
    uint8_t readBack = 0;
    Require(memory->TryWrite(directTarget, &marker, 1) &&
            memory->TryRead(directTarget, &readBack, 1) && readBack == marker,
        "batch-mapped direct memory was not writable");
    context.SetReg(HLE::CpuRegister::Rdi, directTarget);
    context.SetReg(HLE::CpuRegister::Rsi, 0);
    context.SetReg(HLE::CpuRegister::Rdx, info);
    context.SetReg(HLE::CpuRegister::Rcx, 72);
    Require(invoke("rVjRvHJ0X6c") == 0, "VirtualQuery rejected the batch map");
    uint64_t queryStart = 0, queryEnd = 0, queryOffset = 0;
    int32_t queryProtection = 0, queryType = -1;
    uint8_t queryState = 0;
    Require(memory->TryRead(info + 0, reinterpret_cast<uint8_t*>(&queryStart), 8) &&
            memory->TryRead(info + 8, reinterpret_cast<uint8_t*>(&queryEnd), 8) &&
            memory->TryRead(info + 16, reinterpret_cast<uint8_t*>(&queryOffset), 8) &&
            memory->TryRead(info + 24, reinterpret_cast<uint8_t*>(&queryProtection), 4) &&
            memory->TryRead(info + 28, reinterpret_cast<uint8_t*>(&queryType), 4) &&
            memory->TryRead(info + 32, &queryState, 1),
        "batch-map query descriptor was not readable");
    Require(queryStart == directTarget && queryEnd == directTarget + 0x10000 &&
            queryOffset == static_cast<uint64_t>(physical) && queryProtection == 3 &&
            queryType == 0x0c && (queryState & 0x12) == 0x12,
        "batch map did not publish the expected direct view");

    // Mapping the same physical range at a second fixed virtual address while
    // the first view is live logs ALLOC_ALIAS with both views and sources.
    constexpr uint64_t aliasTarget = 0x1000400000ull;
    writeEntry(aliasTarget, static_cast<uint64_t>(physical), 0x10000, 0xf2, 0x0c, 0);
    context.SetReg(HLE::CpuRegister::Rdi, entries);
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    context.SetReg(HLE::CpuRegister::Rdx, processedSlot);
    context.SetReg(HLE::CpuRegister::Rcx, 0);
    Require(invoke("2SKEx6bSq-4") == 0, "alias sceKernelBatchMap direct map failed");
    Require(readU64(entries) == aliasTarget,
        "fixed alias batch map changed the requested start address");
    bool sawBatchMapAlias = false;
    for (const auto& entry : Layra::Logging::Log::Instance().Snapshot()) {
        if (entry.message.find("ALLOC_ALIAS") == std::string::npos) continue;
        if (entry.message.find("new=[va=0x1000400000 offset=0x0 length=0x10000 source=sceKernelBatchMap op=0]") ==
                std::string::npos) continue;
        if (entry.message.find("live=[va=0x1000000000 offset=0x0 length=0x10000 source=sceKernelBatchMap op=0]") ==
                std::string::npos) continue;
        if (entry.message.find("alias=[offset=0x0 length=0x10000]") == std::string::npos) continue;
        sawBatchMapAlias = true;
        break;
    }
    Require(sawBatchMapAlias,
        "BatchMap op 0 alias did not log ALLOC_ALIAS with both live views");
    writeEntry(aliasTarget, 0, 0x10000, 0, 0, 1);
    context.SetReg(HLE::CpuRegister::Rdi, entries);
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    context.SetReg(HLE::CpuRegister::Rdx, processedSlot);
    context.SetReg(HLE::CpuRegister::Rcx, 0);
    Require(invoke("2SKEx6bSq-4") == 0, "alias batch unmap failed");
    Require(!memory->TryRead(aliasTarget, &readBack, 1),
        "alias batch unmap left the alias mapping readable");

    // Batch unmap operation 1 removes the view.
    writeEntry(directTarget, 0, 0x10000, 0, 0, 1);
    context.SetReg(HLE::CpuRegister::Rdi, entries);
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    context.SetReg(HLE::CpuRegister::Rdx, processedSlot);
    context.SetReg(HLE::CpuRegister::Rcx, 0);
    Require(invoke("2SKEx6bSq-4") == 0, "sceKernelBatchMap unmap failed");
    Require(readI32(processedSlot) == 1, "batch unmap reported the wrong count");
    Require(!memory->TryRead(directTarget, &readBack, 1),
        "batch unmap left the direct mapping readable");

    // Batch flexible map operation 3 allocates from the flexible pool, and
    // operation 1 releases it again.
    writeEntry(flexibleTarget, 0, 0x10000, 0x33, 0, 3);
    context.SetReg(HLE::CpuRegister::Rdi, entries);
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    context.SetReg(HLE::CpuRegister::Rdx, processedSlot);
    context.SetReg(HLE::CpuRegister::Rcx, 0);
    Require(invoke("2SKEx6bSq-4") == 0, "sceKernelBatchMap flexible map failed");
    Require(readU64(entries) == flexibleTarget,
        "fixed batch flexible map changed the requested start address");
    Require(readI32(processedSlot) == 1,
        "batch flexible map reported the wrong processed count");
    Require(memory->TryWrite(flexibleTarget, &marker, 1) &&
            memory->TryRead(flexibleTarget, &readBack, 1) && readBack == marker,
        "batch-mapped flexible memory was not writable");
    writeEntry(flexibleTarget, 0, 0x10000, 0, 0, 1);
    context.SetReg(HLE::CpuRegister::Rdi, entries);
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    context.SetReg(HLE::CpuRegister::Rdx, processedSlot);
    context.SetReg(HLE::CpuRegister::Rcx, 0);
    Require(invoke("2SKEx6bSq-4") == 0, "batch flexible unmap failed");
    Require(!memory->TryRead(flexibleTarget, &readBack, 1),
        "batch unmap left the flexible mapping readable");

    // BatchMap2 takes its flags from RCX. With fixed + NO_OVERWRITE (0x90)
    // the first map succeeds and a second map over the live view fails with
    // ENOMEM without counting the failed entry.
    writeEntry(directTarget2, static_cast<uint64_t>(physical) + 0x10000,
        0x10000, 0x33, 0x0c, 0);
    context.SetReg(HLE::CpuRegister::Rdi, entries);
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    context.SetReg(HLE::CpuRegister::Rdx, processedSlot);
    context.SetReg(HLE::CpuRegister::Rcx, 0x90);
    Require(invoke("kBJzF8x4SyE") == 0, "sceKernelBatchMap2 fixed map failed");
    bool sawBatchMap2Log = false;
    for (const auto& entry : Layra::Logging::Log::Instance().Snapshot()) {
        if (entry.category == "BATCHMAP" &&
            entry.message.find("api=sceKernelBatchMap2 entries=1 index=0 operation=0") !=
                std::string::npos &&
            entry.message.find("protection=0x33 type=0xc offset=0x10000") !=
                std::string::npos) {
            sawBatchMap2Log = true;
            break;
        }
    }
    Require(sawBatchMap2Log, "BatchMap2 call did not log decoded entry fields");
    Require(readI32(processedSlot) == 1,
        "sceKernelBatchMap2 reported the wrong processed count");
    Require(invoke("kBJzF8x4SyE") == 0x8002000Cull,
        "sceKernelBatchMap2 NO_OVERWRITE did not reject a live mapping");
    Require(readI32(processedSlot) == 0,
        "failed sceKernelBatchMap2 entry was counted as processed");

    // A non-fixed BatchMap2 entry asks for address 0 and the handler returns a
    // freshly allocated address, so the log reports modified=1.
    writeEntry(0, static_cast<uint64_t>(physical) + 0x10000, 0x10000, 0x33, 0x0c, 0);
    context.SetReg(HLE::CpuRegister::Rdi, entries);
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    context.SetReg(HLE::CpuRegister::Rdx, processedSlot);
    context.SetReg(HLE::CpuRegister::Rcx, 0);
    Require(invoke("kBJzF8x4SyE") == 0, "non-fixed sceKernelBatchMap2 map failed");
    const uint64_t allocatedTarget = readU64(entries);
    Require(allocatedTarget != 0, "non-fixed BatchMap2 did not return an allocated address");
    bool sawModifiedBatchLog = false;
    for (const auto& entry : Layra::Logging::Log::Instance().Snapshot()) {
        if (entry.category != "BATCHMAP") continue;
        if (entry.message.find("api=sceKernelBatchMap2 entries=1 index=0 operation=0") ==
                std::string::npos) continue;
        if (entry.message.find("requested=0x0 returned=0x") == std::string::npos) continue;
        if (entry.message.find("modified=1 ") == std::string::npos) continue;
        sawModifiedBatchLog = true;
        break;
    }
    Require(sawModifiedBatchLog,
        "BatchMap log did not report the handler-modified address (modified=1)");
    context.SetReg(HLE::CpuRegister::Rdi, allocatedTarget);
    context.SetReg(HLE::CpuRegister::Rsi, 0x10000);
    Require(invoke("cQke9UuBQOk") == 0, "non-fixed BatchMap2 cleanup unmap failed");

    // An invalid zero-length entry stops the batch and reports no progress.
    writeEntry(directTarget2, 0, 0, 0x33, 0x0c, 0);
    context.SetReg(HLE::CpuRegister::Rdi, entries);
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    context.SetReg(HLE::CpuRegister::Rdx, processedSlot);
    context.SetReg(HLE::CpuRegister::Rcx, 0);
    Require(invoke("2SKEx6bSq-4") == 0x80020016ull,
        "zero-length batch entry did not return INVALID_ARGUMENT");
    Require(readI32(processedSlot) == 0,
        "invalid batch entry was counted as processed");

    context.SetReg(HLE::CpuRegister::Rdi, directTarget2);
    context.SetReg(HLE::CpuRegister::Rsi, 0x10000);
    Require(invoke("cQke9UuBQOk") == 0, "batch-map cleanup unmap failed");

    // Calls beyond the per-entry detail limit are summarized instead of
    // silently dropped.
    for (int index = 0; index < 260; ++index) {
        context.SetReg(HLE::CpuRegister::Rdi, entries);
        context.SetReg(HLE::CpuRegister::Rsi, 0);
        context.SetReg(HLE::CpuRegister::Rdx, processedSlot);
        Require(invoke("2SKEx6bSq-4") == 0, "zero-entry BatchMap call failed");
    }
    bool sawBatchSummary = false;
    for (const auto& entry : Layra::Logging::Log::Instance().Snapshot()) {
        if (entry.category == "BATCHMAP" &&
            entry.message.find("summary=periodic") != std::string::npos &&
            entry.message.find("detail_omitted_calls=") != std::string::npos) {
            sawBatchSummary = true;
            break;
        }
    }
    Require(sawBatchSummary,
        "BatchMap calls beyond the detail limit were not summarized");
    context.SetReg(HLE::CpuRegister::Rdi, static_cast<uint64_t>(physical));
    context.SetReg(HLE::CpuRegister::Rsi, 0x20000);
    Require(invoke("hwVSPCmp5tM") == 0, "batch-map cleanup release failed");
}

void TestAbiAndGuestMemory() {
    TestMemory memory;
    const std::array<uint8_t, 1> initial{0};
    memory.Map(TestMemory::kBase, 0x1000, 0, initial.data(), initial.size(),
        Core::Loader::ProgramHeaderFlags::Read | Core::Loader::ProgramHeaderFlags::Write);
    HLE::CpuContext context(memory, HLE::Generation::Gen5);
    context.SetReg(HLE::CpuRegister::Rdi, 0x1234);
    context.SetReg(HLE::CpuRegister::Rsi, 0x1008);
    context.SetReg(HLE::CpuRegister::Rdx, 0xAABBCCDD);
    context.SetReg(HLE::CpuRegister::Rcx, 0x11223344);
    context.SetReg(HLE::CpuRegister::R8, 0x55667788);
    context.SetReg(HLE::CpuRegister::R9, 0x99AABBCC);
    context.SetXmmRegister(0, 0x3FF0000000000000ULL, 0x1122334455667788ULL);
    context.mxcsr = 0x1F80;

    HLE::ExportedFunction wideReturn{
        "abiNid", "abiExport", "libTest", HLE::Generation::Gen5,
        [](HLE::CpuContext& guest) {
            Require(guest[HLE::CpuRegister::Rdi] == 0x1234, "RDI guest argument was lost");
            Require(guest[HLE::CpuRegister::Rsi] == 0x1008, "RSI guest argument was lost");
            Require(guest[HLE::CpuRegister::Rdx] == 0xAABBCCDD, "RDX guest argument was lost");
            Require(guest[HLE::CpuRegister::Rcx] == 0x11223344, "RCX guest argument was lost");
            Require(guest[HLE::CpuRegister::R8] == 0x55667788, "R8 guest argument was lost");
            Require(guest[HLE::CpuRegister::R9] == 0x99AABBCC, "R9 guest argument was lost");
            uint64_t low = 0, high = 0;
            guest.GetXmmRegister(0, low, high);
            Require(low == 0x3FF0000000000000ULL && high == 0x1122334455667788ULL,
                "floating point argument state was lost");
            Require(guest.TryWriteUInt64(0x1008, 0xDEADBEEFCAFEBABEULL), "valid guest pointer write failed");
            guest.SetReg(HLE::CpuRegister::Rax, 0xFEDCBA9876543210ULL);
            return -1;
        }};
    auto invocation = HLE::InvokeHleHandler(wideReturn, context);
    Require(!invocation.threw, "handler unexpectedly threw");
    Require(invocation.guestRax == 0xFEDCBA9876543210ULL, "explicit 64-bit RAX was overwritten");
    uint64_t stored = 0;
    Require(context.TryReadUInt64(0x1008, stored) && stored == 0xDEADBEEFCAFEBABEULL,
        "guest pointer write did not reach guest memory");
    Require(!context.TryWriteUInt64(0x90000000, 1), "invalid guest pointer write succeeded");

    HLE::ExportedFunction fallback{
        "fallback", "fallback", "libTest", HLE::Generation::Gen5,
        [](HLE::CpuContext&) { return -7; }};
    invocation = HLE::InvokeHleHandler(fallback, context);
    Require(invocation.guestRax == static_cast<uint64_t>(static_cast<int64_t>(-7)),
        "legacy handler return fallback was not sign-extended");

    HLE::ExportedFunction throwing{
        "throwing", "throwing", "libTest", HLE::Generation::Gen5,
        [](HLE::CpuContext&) -> int { throw std::runtime_error("synthetic failure"); }};
    invocation = HLE::InvokeHleHandler(throwing, context);
    Require(invocation.threw, "handler exception was not contained");
    Require(static_cast<int32_t>(invocation.guestRax) ==
        static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_IMPLEMENTED),
        "handler exception did not return explicit unsupported error");
}

void TestVideoOutRegistry() {
    HLE::ModuleManager manager;
    Libs::VideoOut::VideoOutExports::RegisterExports(manager);
    const std::array<const char*, 10> nids{
        "Up36PTk687E", "uquVH4-Du78", "CBiu4mCE1DA", "w3BY+tAEiQY",
        "rKBUtgRrtbk", "N5KDtkIjjJ4", "U46NwOiJpys", "SbU3dwp80lQ",
        "6kPnj51T62Y", "utPrVdxio-8"};
    for (const char* nid : nids) {
        HLE::ExportedFunction function;
        Require(manager.TryGetExport(nid, HLE::Generation::Gen5, function),
            std::string("VideoOut NID was not registered: ") + nid);
        Require(function.libraryName == "libSceVideoOut",
            std::string("wrong library for VideoOut NID ") + nid);
        Require(static_cast<bool>(function.handler),
            std::string("VideoOut NID has no handler: ") + nid);
    }
    Require(manager.Count() == nids.size(), "unexpected VideoOut export count");
    HLE::ExportedFunction gen4;
    Require(!manager.TryGetExport("Up36PTk687E", HLE::Generation::Gen4, gen4),
        "VideoOut must not advertise Gen4 with Gen5-only status layouts");
}

void TestHeartbeatFormat() {
    std::vector<HLE::GuestThreadHeartbeatStatus> threads;
    for (uint64_t id = 1; id <= 20; ++id) {
        threads.push_back({id, id == 1 ? "main" : "thread-" + std::to_string(id),
            id == 2 ? "hle:sceKernelWaitOnSemaphore" : (id % 3 == 0 ? "exited" : "running"),
            0x800000000ULL + id * 0x10});
    }
    const std::string line = HLE::FormatHeartbeatLine(
        123456, 78, "sceKernelMapNamedDirectMemory", threads);
    Require(line.find("instructions=123456") != std::string::npos, "heartbeat lost instruction count");
    Require(line.find("hle_calls=78") != std::string::npos, "heartbeat lost HLE call count");
    Require(line.find("last_hle=sceKernelMapNamedDirectMemory") != std::string::npos,
        "heartbeat lost last HLE name");
    Require(line.find("threads=20") != std::string::npos, "heartbeat lost thread count");
    Require(line.find("#1 name=main state=running rip=0x800000010") != std::string::npos,
        "heartbeat lost main thread state or RIP");
    Require(line.find("#2 name=thread-2 state=hle:sceKernelWaitOnSemaphore rip=0x800000020") != std::string::npos,
        "heartbeat lost parked HLE thread state");
    Require(line.find("#16 ") != std::string::npos && line.find("#17 ") == std::string::npos,
        "heartbeat did not limit output to 16 threads");
    Require(line.find("+4 more") != std::string::npos, "heartbeat did not report omitted threads");
    const std::string none = HLE::FormatHeartbeatLine(0, 0, "", {});
    Require(none.find("last_hle=<none>") != std::string::npos &&
            none.find("threads=0") != std::string::npos,
        "heartbeat empty state formatting failed");
    threads[1].reason =
        "Decode failure at RIP 0x80802360C bytes=0f 05 reason=Unsupported guest opcode";
    const std::string frozen = HLE::FormatHeartbeatLine(
        123456, 78, "scePthreadGetspecific", threads, true, 1);
    Require(frozen.find(" frozen=1") != std::string::npos &&
            frozen.find(" failed_threads=1") != std::string::npos,
        "heartbeat did not flag a frozen instruction count or failed thread count");
    Require(frozen.find("reason=Decode_failure_at_RIP_0x80802360C_bytes=0f_05_reason=Unsupported_guest_opcode") !=
            std::string::npos,
        "heartbeat did not include the dead thread reason");
}

#ifdef _WIN32
namespace {
constexpr int32_t kVideoOutInvalidValue = static_cast<int32_t>(0x80290001);
constexpr int32_t kVideoOutInvalidAddress = static_cast<int32_t>(0x80290002);
constexpr int32_t kVideoOutBusy = static_cast<int32_t>(0x80290009);
constexpr int32_t kVideoOutSlotOccupied = static_cast<int32_t>(0x80290010);
constexpr int32_t kVideoOutInvalidIndex = static_cast<int32_t>(0x8029000A);
constexpr int32_t kVideoOutInvalidHandle = static_cast<int32_t>(0x8029000B);
constexpr int32_t kVideoOutMemoryFault = static_cast<int32_t>(0x80020101);

void WriteLe32(uint8_t* dest, uint32_t value) { std::memcpy(dest, &value, 4); }
void WriteLe64(uint8_t* dest, uint64_t value) { std::memcpy(dest, &value, 8); }

void SetVideoOutArgs(HLE::CpuContext& ctx, uint64_t rdi, uint64_t rsi = 0,
                     uint64_t rdx = 0, uint64_t rcx = 0, uint64_t r8 = 0) {
    ctx.SetReg(HLE::CpuRegister::Rdi, rdi);
    ctx.SetReg(HLE::CpuRegister::Rsi, rsi);
    ctx.SetReg(HLE::CpuRegister::Rdx, rdx);
    ctx.SetReg(HLE::CpuRegister::Rcx, rcx);
    ctx.SetReg(HLE::CpuRegister::R8, r8);
}

void FillVideoOutAttribute(uint8_t* attribute, uint32_t pixelFormat,
                           uint32_t tiling, uint32_t width, uint32_t height,
                           uint32_t pitch) {
    std::memset(attribute, 0, 0x20);
    WriteLe32(attribute + 0x00, pixelFormat);
    WriteLe32(attribute + 0x04, tiling);
    WriteLe32(attribute + 0x0C, width);
    WriteLe32(attribute + 0x10, height);
    WriteLe32(attribute + 0x14, pitch);
}

// sceVideoOutRegisterBuffers2 attribute: tiling/width/height plus the 64-bit
// pixel format at +0x20 and option at +0x18. There is no pitch field.
void FillVideoOutAttribute2(uint8_t* attribute, uint64_t pixelFormat,
                            uint32_t tiling, uint32_t width, uint32_t height) {
    std::memset(attribute, 0, 0x28);
    WriteLe32(attribute + 0x04, tiling);
    WriteLe32(attribute + 0x0C, width);
    WriteLe32(attribute + 0x10, height);
    WriteLe64(attribute + 0x20, pixelFormat);
}
} // namespace

void TestVideoOutHandlers() {
    using namespace Layra::Libs::VideoOut;
    constexpr uint64_t kFramebuffer = 0x140000000ULL;
    constexpr uint64_t kStructs = 0x141000000ULL;
    const auto flags = Core::Loader::ProgramHeaderFlags::Read |
        Core::Loader::ProgramHeaderFlags::Write;
    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    memory->Map(kFramebuffer, 0x1000, 0, nullptr, 0, flags);
    memory->Map(kStructs, 0x2000, 0, nullptr, 0, flags);
    HLE::CpuContext ctx(*memory, HLE::Generation::Gen5);
    VideoOutService::Instance().Reset();

    const uint64_t attributeAddress = kStructs + 0x100;
    const uint64_t addressesAddress = kStructs + 0x200;
    const uint64_t resolutionAddress = kStructs + 0x300;
    const uint64_t statusAddress = kStructs + 0x400;

    // 4x2 BGRA frame with an 8-pixel row pitch, so row copies must honour stride.
    std::array<uint8_t, 0x20> attribute{};
    FillVideoOutAttribute(attribute.data(), 0x80000000u, 0, 4, 2, 8);
    Require(memory->TryWrite(attributeAddress, attribute.data(), attribute.size()),
        "could not stage the buffer attribute");
    const std::array<uint64_t, 1> addresses{kFramebuffer};
    Require(memory->TryWrite(addressesAddress,
        reinterpret_cast<const uint8_t*>(addresses.data()), sizeof(uint64_t)),
        "could not stage the buffer address array");
    for (uint32_t row = 0; row < 2; ++row) {
        for (uint32_t column = 0; column < 4; ++column) {
            const uint8_t pixel[4] = {
                static_cast<uint8_t>(1 + row * 4 + column),
                static_cast<uint8_t>(2 + row * 4 + column),
                static_cast<uint8_t>(3 + row * 4 + column),
                static_cast<uint8_t>(4 + row * 4 + column)};
            Require(memory->TryWrite(kFramebuffer + row * 8 * 4 + column * 4, pixel, 4),
                "could not stage guest framebuffer pixels");
        }
    }

    SetVideoOutArgs(ctx, 7);
    Require(VideoOutExports::VideoOutOpen(ctx) == kVideoOutInvalidValue,
        "Open accepted an invalid user id");
    SetVideoOutArgs(ctx, 0, 1);
    Require(VideoOutExports::VideoOutOpen(ctx) == kVideoOutInvalidValue,
        "Open accepted a non-main bus type");
    SetVideoOutArgs(ctx, 0);
    const int handle = VideoOutExports::VideoOutOpen(ctx);
    Require(handle > 0, "Open did not return a usable handle");

    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 3);
    Require(VideoOutExports::VideoOutSetFlipRate(ctx) == kVideoOutInvalidValue,
        "SetFlipRate accepted an out-of-range rate");
    SetVideoOutArgs(ctx, 999, 0);
    Require(VideoOutExports::VideoOutSetFlipRate(ctx) == kVideoOutInvalidHandle,
        "SetFlipRate accepted an unknown handle");

    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 0, addressesAddress, 1, attributeAddress);
    Require(VideoOutExports::VideoOutRegisterBuffers(ctx) == 0,
        "RegisterBuffers rejected a valid attribute or did not return group 0");

    // The same slots are now owned by group 0; a second registration must be
    // reported as busy instead of silently replacing them.
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 0, addressesAddress, 1, attributeAddress);
    Require(VideoOutExports::VideoOutRegisterBuffers(ctx) == kVideoOutSlotOccupied,
        "RegisterBuffers overwrote an occupied buffer slot");

    // A second registration at unused slots is auto-assigned the next group.
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 4, addressesAddress, 1, attributeAddress);
    Require(VideoOutExports::VideoOutRegisterBuffers(ctx) == 0,
        "RegisterBuffers failed to auto-select a free group");

    std::array<uint8_t, 0x20> badAttribute{};
    FillVideoOutAttribute(badAttribute.data(), 0x12345678u, 0, 4, 2, 4);
    Require(memory->TryWrite(attributeAddress, badAttribute.data(), badAttribute.size()),
        "could not stage the invalid attribute");
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 8, addressesAddress, 1, attributeAddress);
    Require(VideoOutExports::VideoOutRegisterBuffers(ctx) == kVideoOutInvalidValue,
        "RegisterBuffers accepted an unknown pixel format");

    FillVideoOutAttribute(badAttribute.data(), 0x80000000u, 0, 4, 2, 4);
    Require(memory->TryWrite(attributeAddress, badAttribute.data(), badAttribute.size()),
        "could not restage a valid attribute");
    const std::array<uint64_t, 1> unmapped{kFramebuffer + 0x40000000ULL};
    Require(memory->TryWrite(addressesAddress,
        reinterpret_cast<const uint8_t*>(unmapped.data()), sizeof(uint64_t)),
        "could not stage an unmapped buffer address");
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 8, addressesAddress, 1, attributeAddress);
    Require(VideoOutExports::VideoOutRegisterBuffers(ctx) == kVideoOutMemoryFault,
        "RegisterBuffers accepted an unmapped framebuffer");

    // sceVideoOutRegisterBuffers2: 64-bit attribute, 16-byte entries and stack
    // category/option, registered into an explicit group.
    const uint64_t attribute2Address = kStructs + 0x500;
    const uint64_t entries2Address = kStructs + 0x600;
    const uint64_t stackAddress = kStructs + 0x800;
    std::array<uint8_t, 0x28> attribute2{};
    FillVideoOutAttribute2(attribute2.data(), 0x8000000000000000ULL, 0, 4, 2);
    Require(memory->TryWrite(attribute2Address, attribute2.data(), attribute2.size()),
        "could not stage the Buffers2 attribute");
    std::array<uint8_t, 0x20> entry2{};
    WriteLe64(entry2.data(), kFramebuffer);
    WriteLe64(entry2.data() + 0x08, 0);
    WriteLe64(entry2.data() + 0x10, kFramebuffer + 0x100);
    WriteLe64(entry2.data() + 0x18, 0);
    Require(memory->TryWrite(entries2Address, entry2.data(), entry2.size()),
        "could not stage the Buffers2 entry array");
    std::array<uint8_t, 0x18> stackArgs{};
    Require(memory->TryWrite(stackAddress, stackArgs.data(), stackArgs.size()),
        "could not stage the Buffers2 stack arguments");
    ctx.SetReg(HLE::CpuRegister::Rsp, stackAddress);
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 2, 8, entries2Address, 2);
    ctx.SetReg(HLE::CpuRegister::R9, attribute2Address);
    Require(VideoOutExports::VideoOutRegisterBuffers2(ctx) == 0,
        "RegisterBuffers2 did not return success for a free group");
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 2, 0, addressesAddress, 1);
    ctx.SetReg(HLE::CpuRegister::R9, attribute2Address);
    const int32_t reRegister2 = VideoOutExports::VideoOutRegisterBuffers2(ctx);
    Require(reRegister2 == kVideoOutInvalidIndex,
        "RegisterBuffers2 overwrote an occupied set (got " +
        std::to_string(reRegister2) + ")");

    // The option that matters is the 64-bit attribute's at +0x18; only 0 and 8
    // are valid. A nonzero stack option is tolerated (measured titles pass it).
    WriteLe64(attribute2.data() + 0x18, 3);
    Require(memory->TryWrite(attribute2Address, attribute2.data(), attribute2.size()),
        "could not stage the unsupported attribute option");
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 3, 12, entries2Address, 1);
    ctx.SetReg(HLE::CpuRegister::R9, attribute2Address);
    Require(VideoOutExports::VideoOutRegisterBuffers2(ctx) == kVideoOutInvalidValue,
        "RegisterBuffers2 accepted an unsupported attribute option");

    WriteLe64(attribute2.data() + 0x18, 8);
    Require(memory->TryWrite(attribute2Address, attribute2.data(), attribute2.size()),
        "could not stage option 8");
    std::array<uint8_t, 8> stackOption{};
    WriteLe64(stackOption.data(), 7);
    Require(memory->TryWrite(stackAddress + 0x10, stackOption.data(), stackOption.size()),
        "could not stage the nonzero stack option");
    Require(VideoOutExports::VideoOutRegisterBuffers2(ctx) == 0,
        "RegisterBuffers2 rejected a title's nonzero stack option");
    WriteLe64(stackOption.data(), 0);
    Require(memory->TryWrite(stackAddress + 0x10, stackOption.data(), stackOption.size()),
        "could not restore the stack option");
    WriteLe64(attribute2.data() + 0x18, 0);
    Require(memory->TryWrite(attribute2Address, attribute2.data(), attribute2.size()),
        "could not restore the attribute option");
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 3);
    Require(VideoOutExports::VideoOutUnregisterBuffers(ctx) == 0,
        "could not release the option-test group");

    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), resolutionAddress);
    Require(VideoOutExports::VideoOutGetResolutionStatus(ctx) == 0,
        "GetResolutionStatus failed for a live port");
    std::array<uint8_t, 0x30> resolution{};
    Require(memory->TryRead(resolutionAddress, resolution.data(), resolution.size()),
        "could not read the resolution status");
    int32_t resolutionClass = 0;
    uint64_t refreshCode = 0;
    std::memcpy(&resolutionClass, resolution.data(), 4);
    std::memcpy(&refreshCode, resolution.data() + 0x08, 8);
    Require(resolutionClass == 1 && refreshCode == 3,
        "resolution status did not report 1080p at the 59.94 Hz code");
    SetVideoOutArgs(ctx, 999, resolutionAddress);
    Require(VideoOutExports::VideoOutGetResolutionStatus(ctx) == kVideoOutInvalidHandle,
        "GetResolutionStatus accepted an unknown handle");
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 0);
    Require(VideoOutExports::VideoOutGetResolutionStatus(ctx) == kVideoOutInvalidAddress,
        "GetResolutionStatus accepted a null destination");
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 0x1);
    Require(VideoOutExports::VideoOutGetResolutionStatus(ctx) == kVideoOutInvalidAddress,
        "GetResolutionStatus reported the wrong error for an unwritable destination");

    const uint64_t outputStatusAddress = kStructs + 0x480;
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), outputStatusAddress);
    Require(VideoOutExports::VideoOutGetOutputStatus(ctx) == 0,
        "GetOutputStatus failed for a live port");
    std::array<uint8_t, 0x30> outputStatus{};
    Require(memory->TryRead(outputStatusAddress, outputStatus.data(), outputStatus.size()),
        "could not read the output status");
    int32_t outputResolution = 0, outputDynamicRange = 0;
    uint64_t outputRefreshCode = 0, outputFlags = ~0ULL;
    std::memcpy(&outputResolution, outputStatus.data() + 0x00, 4);
    std::memcpy(&outputDynamicRange, outputStatus.data() + 0x04, 4);
    std::memcpy(&outputRefreshCode, outputStatus.data() + 0x08, 8);
    std::memcpy(&outputFlags, outputStatus.data() + 0x10, 8);
    Require(outputResolution == 1 && outputDynamicRange == 1 &&
            outputRefreshCode == 3 && outputFlags == 0,
        "output status did not report 1080p SDR at the 59.94 Hz code");
    SetVideoOutArgs(ctx, 999, outputStatusAddress);
    Require(VideoOutExports::VideoOutGetOutputStatus(ctx) == kVideoOutInvalidHandle,
        "GetOutputStatus accepted an unknown handle");
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 0);
    Require(VideoOutExports::VideoOutGetOutputStatus(ctx) == kVideoOutInvalidAddress,
        "GetOutputStatus accepted a null destination");
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 0x1);
    Require(VideoOutExports::VideoOutGetOutputStatus(ctx) == kVideoOutMemoryFault,
        "GetOutputStatus reported the wrong error for an unwritable destination");

    std::array<uint8_t, 0x80> status{};
    uint64_t flipCount = 0;
    int64_t flipArg = 0;
    int32_t currentBuffer = -1;
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), statusAddress);
    Require(VideoOutExports::VideoOutGetFlipStatus(ctx) == 0,
        "GetFlipStatus failed before the first flip");
    Require(memory->TryRead(statusAddress, status.data(), status.size()),
        "could not read the initial flip status");
    std::memcpy(&flipCount, status.data(), 8);
    std::memcpy(&flipArg, status.data() + 0x18, 8);
    std::memcpy(&currentBuffer, status.data() + 0x38, 4);
    Require(flipCount == 0 && flipArg == -1 && currentBuffer == -1,
        "a fresh port did not report zero flips, arg -1 and no current buffer");

    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 1);
    Require(VideoOutExports::VideoOutSubmitFlip(ctx) == kVideoOutInvalidIndex,
        "SubmitFlip accepted an unregistered buffer index");
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), static_cast<uint64_t>(-2), 0, 0);
    Require(VideoOutExports::VideoOutSubmitFlip(ctx) == kVideoOutInvalidIndex,
        "SubmitFlip accepted a buffer index below -1");
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 16, 0, 0);
    Require(VideoOutExports::VideoOutSubmitFlip(ctx) == kVideoOutInvalidIndex,
        "SubmitFlip accepted a buffer index above 15");
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 0, 0, 0x1234);
    Require(VideoOutExports::VideoOutSubmitFlip(ctx) == 0,
        "SubmitFlip rejected a registered buffer");

    const auto frame = VideoOutService::Instance().LatestFrame();
    Require(frame && frame->width == 4 && frame->height == 2 && frame->sourceIsBgra,
        "the presented frame has the wrong geometry or format");
    Require(frame->pixels.size() == 32 && frame->pixels[0] == 1 && frame->pixels[1] == 2 &&
            frame->pixels[2] == 3 && frame->pixels[3] == 4,
        "the first presented pixel does not match guest memory");
    Require(frame->pixels[16] == 5 && frame->pixels[19] == 8,
        "the second row was not gathered with the guest pitch (stride)");
    Require(frame->flipCount == 1 && frame->flipArg == 0x1234,
        "the frame snapshot did not record the flip counter and argument");

    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), statusAddress);
    Require(VideoOutExports::VideoOutGetFlipStatus(ctx) == 0,
        "GetFlipStatus failed for a live port");
    Require(memory->TryRead(statusAddress, status.data(), status.size()),
        "could not read the flip status");
    std::memcpy(&flipCount, status.data(), 8);
    std::memcpy(&flipArg, status.data() + 0x18, 8);
    std::memcpy(&currentBuffer, status.data() + 0x38, 4);
    Require(flipCount == 1 && flipArg == 0x1234 && currentBuffer == 0,
        "flip status fields did not match the submitted frame");
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 0);
    Require(VideoOutExports::VideoOutUnregisterBuffers(ctx) == kVideoOutBusy,
        "UnregisterBuffers released the set holding the on-screen buffer");
    SetVideoOutArgs(ctx, 999, statusAddress);
    Require(VideoOutExports::VideoOutGetFlipStatus(ctx) == kVideoOutInvalidHandle,
        "GetFlipStatus accepted an unknown handle");
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 0);
    Require(VideoOutExports::VideoOutGetFlipStatus(ctx) == kVideoOutInvalidAddress,
        "GetFlipStatus accepted a null destination");

    // A -1 buffer index is a buffer-less flip: it advances the flip counter and
    // argument without publishing a new frame, and any flip mode is accepted.
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), static_cast<uint64_t>(-1), 7, 0x777);
    Require(VideoOutExports::VideoOutSubmitFlip(ctx) == 0,
        "SubmitFlip rejected a buffer-less (-1) flip or a valid flip mode");
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), statusAddress);
    Require(VideoOutExports::VideoOutGetFlipStatus(ctx) == 0,
        "GetFlipStatus failed after a buffer-less flip");
    Require(memory->TryRead(statusAddress, status.data(), status.size()),
        "could not re-read the flip status");
    std::memcpy(&flipCount, status.data(), 8);
    std::memcpy(&flipArg, status.data() + 0x18, 8);
    std::memcpy(&currentBuffer, status.data() + 0x38, 4);
    Require(flipCount == 2 && flipArg == 0x777 && currentBuffer == -1,
        "a buffer-less flip did not update the flip status correctly");
    Require(VideoOutService::Instance().LatestFrame()->flipCount == 1,
        "a buffer-less flip replaced the presented frame");

    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle));
    Require(VideoOutExports::VideoOutUnregisterBuffers(ctx) == 0,
        "UnregisterBuffers failed for the first group");
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle));
    Require(VideoOutExports::VideoOutUnregisterBuffers(ctx) == kVideoOutInvalidValue,
        "UnregisterBuffers accepted an already released group");

    // Slot 9 lives in the Buffers2 set; its address is the second 16-byte entry.
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 9, 0, 0x9);
    Require(VideoOutExports::VideoOutSubmitFlip(ctx) == 0,
        "SubmitFlip rejected the second Buffers2 entry (16-byte stride)");
    Require(VideoOutService::Instance().LatestFrame()->flipCount == 3,
        "the Buffers2 frame snapshot has the wrong flip count");
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), static_cast<uint64_t>(-1), 0, 0xA);
    Require(VideoOutExports::VideoOutSubmitFlip(ctx) == 0,
        "could not clear the on-screen buffer before unregistering its set");
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 2);
    Require(VideoOutExports::VideoOutUnregisterBuffers(ctx) == 0,
        "UnregisterBuffers failed for the Buffers2 group");
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 8);
    Require(VideoOutExports::VideoOutSubmitFlip(ctx) == kVideoOutInvalidIndex,
        "SubmitFlip still accepted a slot from an unregistered group");
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 3);
    Require(VideoOutExports::VideoOutUnregisterBuffers(ctx) == kVideoOutInvalidValue,
        "UnregisterBuffers accepted a never-registered group");
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 0, 0, 0);
    Require(VideoOutExports::VideoOutSubmitFlip(ctx) == kVideoOutInvalidIndex,
        "SubmitFlip still accepted a buffer after unregistration");

    // The RGBA format path must mark the snapshot as RGBA (ABGR texture) so the
    // frontend does not swap red and blue.
    Require(memory->TryWrite(addressesAddress,
        reinterpret_cast<const uint8_t*>(addresses.data()), sizeof(uint64_t)),
        "could not restage the buffer address array");
    FillVideoOutAttribute(badAttribute.data(), 0x80002200u, 0, 4, 2, 8);
    Require(memory->TryWrite(attributeAddress, badAttribute.data(), badAttribute.size()),
        "could not stage the RGBA attribute");
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 0, addressesAddress, 1, attributeAddress);
    Require(VideoOutExports::VideoOutRegisterBuffers(ctx) == 0,
        "RegisterBuffers rejected an RGBA buffer");
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 0, 0, 0x55);
    Require(VideoOutExports::VideoOutSubmitFlip(ctx) == 0,
        "SubmitFlip rejected a registered RGBA buffer");
    Require(VideoOutService::Instance().LatestFrame()->sourceIsBgra == false,
        "an RGBA buffer was reported as BGRA");

    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle));
    Require(VideoOutExports::VideoOutClose(ctx) == 0, "Close failed");
    SetVideoOutArgs(ctx, static_cast<uint64_t>(handle), 0);
    Require(VideoOutExports::VideoOutSetFlipRate(ctx) == kVideoOutInvalidHandle,
        "SetFlipRate accepted a closed handle");

    // Port count is capped at the reference's four open ports.
    for (int i = 0; i < 4; ++i) {
        SetVideoOutArgs(ctx, 0);
        Require(VideoOutExports::VideoOutOpen(ctx) > 0, "Open failed below the port cap");
    }
    SetVideoOutArgs(ctx, 0);
    Require(VideoOutExports::VideoOutOpen(ctx) == kVideoOutBusy,
        "Open ignored the port cap");

    VideoOutService::Instance().Reset();
}

void TestVideoOutGuestFrame() {
    using namespace Layra::Libs::VideoOut;
    constexpr uint64_t kCode = 0x160000000ULL;
    constexpr uint64_t kData = 0x161000000ULL;
    constexpr uint64_t kFrameBuffer = 0x162000000ULL;
    constexpr uint64_t kImports = 0x163000000ULL;
    const auto rw = Core::Loader::ProgramHeaderFlags::Read |
        Core::Loader::ProgramHeaderFlags::Write;
    const auto rwx = rw | Core::Loader::ProgramHeaderFlags::Execute;

    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    memory->Map(kCode, 0x2000, 0, nullptr, 0, rwx);
    memory->Map(kData, 0x1000, 0, nullptr, 0, rw);
    memory->Map(kFrameBuffer, 0x1000, 0, nullptr, 0, rw);

    const std::array<const char*, 5> nids{
        "Up36PTk687E", "w3BY+tAEiQY", "U46NwOiJpys",
        "SbU3dwp80lQ", "6kPnj51T62Y"};
    std::array<uint64_t, 5> importAddresses{};
    auto modules = std::make_shared<HLE::ModuleManager>();
    Libs::VideoOut::VideoOutExports::RegisterExports(*modules);
    modules->Freeze();
    const std::array<uint8_t, 2> trap{0x0F, 0x0B};
    for (size_t i = 0; i < nids.size(); ++i) {
        importAddresses[i] = kImports + i * 0x1000;
        memory->Map(importAddresses[i], 0x1000, 0, nullptr, 0, rwx);
        Require(memory->TryWrite(importAddresses[i], trap.data(), trap.size()),
            "could not install an import trap");
    }

    const uint64_t handleSlot = kData + 0x000;
    const uint64_t statusSlot = kData + 0x100;
    const uint64_t attributeSlot = kData + 0x200;
    const uint64_t addressesSlot = kData + 0x300;
    const uint64_t resolutionSlot = kData + 0x400;

    std::array<uint8_t, 0x20> attribute{};
    FillVideoOutAttribute(attribute.data(), 0x80000000u, 0, 4, 2, 4);
    Require(memory->TryWrite(attributeSlot, attribute.data(), attribute.size()),
        "could not stage the guest attribute");
    const std::array<uint64_t, 1> addresses{kFrameBuffer};
    Require(memory->TryWrite(addressesSlot,
        reinterpret_cast<const uint8_t*>(addresses.data()), sizeof(uint64_t)),
        "could not stage the guest address array");
    for (uint32_t row = 0; row < 2; ++row) {
        for (uint32_t column = 0; column < 4; ++column) {
            const uint8_t pixel[4] = {
                static_cast<uint8_t>(0x10 + row * 4 + column),
                static_cast<uint8_t>(0x30 + row * 4 + column),
                static_cast<uint8_t>(0x50 + row * 4 + column),
                static_cast<uint8_t>(0x70 + row * 4 + column)};
            Require(memory->TryWrite(kFrameBuffer + row * 4 * 4 + column * 4, pixel, 4),
                "could not stage the guest framebuffer");
        }
    }

    std::vector<uint8_t> code;
    auto emit = [&](std::initializer_list<uint8_t> bytes) {
        code.insert(code.end(), bytes.begin(), bytes.end());
    };
    auto emit32 = [&](uint32_t value) {
        const auto* p = reinterpret_cast<const uint8_t*>(&value);
        code.insert(code.end(), p, p + 4);
    };
    auto emit64 = [&](uint64_t value) {
        const auto* p = reinterpret_cast<const uint8_t*>(&value);
        code.insert(code.end(), p, p + 8);
    };
    auto movEdi = [&](uint32_t v) { emit({0xBF}); emit32(v); };
    auto movEsi = [&](uint32_t v) { emit({0xBE}); emit32(v); };
    auto movEdx = [&](uint32_t v) { emit({0xBA}); emit32(v); };
    auto movEcx = [&](uint32_t v) { emit({0xB9}); emit32(v); };
    auto movR8Abs = [&](uint64_t v) { emit({0x49, 0xB8}); emit64(v); };
    auto movRaxAbs = [&](uint64_t v) { emit({0x48, 0xB8}); emit64(v); };
    auto movRsiAbs = [&](uint64_t v) { emit({0x48, 0xBE}); emit64(v); };
    auto movR11Abs = [&](uint64_t v) { emit({0x49, 0xBB}); emit64(v); };
    auto alignedCallRax = [&]() {
        emit({0x48, 0x83, 0xEC, 0x08, 0xFF, 0xD0, 0x48, 0x83, 0xC4, 0x08});
    };

    movEdi(0); movEsi(0); movEdx(0); movEcx(0);
    movRaxAbs(importAddresses[0]);
    alignedCallRax();
    movR11Abs(handleSlot);
    emit({0x49, 0x89, 0x03}); // mov [r11], rax

    emit({0x41, 0x8B, 0x3B}); // mov edi, [r11]
    movEsi(0);
    emit({0x48, 0xBA}); emit64(addressesSlot);
    movEcx(1);
    movR8Abs(attributeSlot);
    movRaxAbs(importAddresses[1]);
    alignedCallRax();

    emit({0x41, 0x8B, 0x3B});
    movEsi(0); movEdx(0); movEcx(0x1234);
    movRaxAbs(importAddresses[2]);
    alignedCallRax();

    emit({0x41, 0x8B, 0x3B});
    movRsiAbs(statusSlot);
    movRaxAbs(importAddresses[3]);
    alignedCallRax();

    emit({0x41, 0x8B, 0x3B});
    movRsiAbs(resolutionSlot);
    movRaxAbs(importAddresses[4]);
    alignedCallRax();
    emit({0xC3});

    Require(memory->TryWrite(kCode, code.data(), code.size()),
        "could not write the synthetic guest program");

    VideoOutService::Instance().Reset();
    // VideoOut handler contracts are exercised through the production
    // recompiler so SIMD/HLE transitions are covered end to end.
    Core::Cpu::CpuDispatcher dispatcher(memory, modules);
    std::unordered_map<uint64_t, std::string> imports;
    for (size_t i = 0; i < nids.size(); ++i) {
        imports.emplace(importAddresses[i], nids[i]);
    }
    const auto result = dispatcher.DispatchFunction(kCode, HLE::Generation::Gen5, imports, {});
    Require(result == HLE::OrbisGen2Result::ORBIS_GEN2_OK,
        "synthetic VideoOut guest did not return cleanly: " + dispatcher.LastError());

    uint64_t handle = 0;
    Require(memory->TryRead(handleSlot, reinterpret_cast<uint8_t*>(&handle), sizeof(handle)) &&
            handle != 0, "guest Open did not produce a handle");

    const auto frame = VideoOutService::Instance().LatestFrame();
    Require(frame && frame->width == 4 && frame->height == 2,
        "guest SubmitFlip did not publish a frame");
    Require(frame->pixels.size() == 32 &&
            frame->pixels[0] == 0x10 && frame->pixels[1] == 0x30 &&
            frame->pixels[2] == 0x50 && frame->pixels[3] == 0x70 &&
            frame->pixels[16] == 0x14 && frame->pixels[31] == 0x77,
        "guest framebuffer bytes did not survive registration, flip and capture");

    std::array<uint8_t, 0x40> status{};
    Require(memory->TryRead(statusSlot, status.data(), status.size()),
        "guest did not receive flip status");
    uint64_t flipCount = 0;
    int64_t flipArg = 0;
    std::memcpy(&flipCount, status.data(), 8);
    std::memcpy(&flipArg, status.data() + 0x18, 8);
    Require(flipCount == 1 && flipArg == 0x1234,
        "guest-visible flip status did not match the submitted flip");

    std::array<uint8_t, 0x30> resolution{};
    Require(memory->TryRead(resolutionSlot, resolution.data(), resolution.size()),
        "guest did not receive resolution status");
    int32_t resolutionClass = 0;
    std::memcpy(&resolutionClass, resolution.data(), 4);
    Require(resolutionClass == 1, "guest resolution status was not 1080p class");

    const auto diagnostics = VideoOutService::Instance().GetDiagnostics();
    Require(diagnostics.flips >= 1, "VideoOut diagnostics did not record the flip");
    VideoOutService::Instance().Reset();
}

void TestSyntheticGuestImport() {
    constexpr uint64_t codeAddress = 0x10000000;
    constexpr uint64_t importAddress = 0x11000000;
    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();

    std::vector<uint8_t> code{0xBF, 0x34, 0x12, 0x00, 0x00, 0x48, 0xB8}; // mov edi,0x1234; movabs rax,1.0
    const uint64_t oneBits = 0x3FF0000000000000ULL;
    const auto appendU64 = [&code](uint64_t value) {
        const auto* bytes = reinterpret_cast<const uint8_t*>(&value);
        code.insert(code.end(), bytes, bytes + sizeof(value));
    };
    appendU64(oneBits);
    code.insert(code.end(), {0x66, 0x48, 0x0F, 0x6E, 0xC0, 0x48, 0xB8}); // movq xmm0,rax; movabs rax,import
    appendU64(importAddress);
    code.insert(code.end(), {0x48, 0x83, 0xEC, 0x08, 0xFF, 0xD0,
        0x48, 0x83, 0xC4, 0x08, 0x48, 0x89, 0x05}); // align, call import, restore, store RAX
    constexpr uint64_t resultAddress = codeAddress + 0x800;
    const int32_t resultDisplacement = static_cast<int32_t>(resultAddress -
        (codeAddress + code.size() + sizeof(int32_t)));
    const auto* displacementBytes = reinterpret_cast<const uint8_t*>(&resultDisplacement);
    code.insert(code.end(), displacementBytes, displacementBytes + sizeof(resultDisplacement));
    code.push_back(0xC3);
    const std::array<uint8_t, 2> trap{0x0F, 0x0B};
    const auto flags = Core::Loader::ProgramHeaderFlags::Read |
        Core::Loader::ProgramHeaderFlags::Write | Core::Loader::ProgramHeaderFlags::Execute;
    memory->Map(codeAddress, 0x1000, 0, code.data(), code.size(), flags);
    memory->Map(importAddress, 0x1000, 0, trap.data(), trap.size(), flags);

    auto modules = std::make_shared<HLE::ModuleManager>();
    modules->RegisterExport({"syntheticNid", "syntheticImport", "libSynthetic", HLE::Generation::Gen5,
        [](HLE::CpuContext& ctx) {
            if (ctx[HLE::CpuRegister::Rdi] != 0x1234) return ctx.SetReturn(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
            uint64_t low = 0, high = 0;
            ctx.GetXmmRegister(0, low, high);
            if (low != 0x3FF0000000000000ULL) return ctx.SetReturn(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
            ctx.SetReg(HLE::CpuRegister::Rax, 0xFEDCBA9876543210ULL);
            return 0;
        }});
    modules->Freeze();

    // Production recompiler path: guest code is translated and the HLE import
    // boundary runs through the same DLL-loaded stub resolution as the runtime.
    Core::Cpu::CpuDispatcher dispatcher(memory, modules);
    const auto result = dispatcher.DispatchFunction(codeAddress, HLE::Generation::Gen5,
        {{importAddress, "syntheticNid"}}, {});
    Require(result == HLE::OrbisGen2Result::ORBIS_GEN2_OK, "synthetic guest did not return to host cleanly");
    uint64_t guestRax = 0;
    Require(memory->TryRead(resultAddress, reinterpret_cast<uint8_t*>(&guestRax), sizeof(guestRax)) &&
        guestRax == 0xFEDCBA9876543210ULL,         "synthetic guest lost the HLE 64-bit return value: " +
        std::to_string(guestRax));
}

void TestDynamicHleStubGuestDispatch() {
    auto& stubs = HLE::DynamicHleStubs::Instance();
    // A registered dynamic stub must be callable by guest code. The guest
    // reaches the UD2;RET slot through an indirect call and the recompiler
    // intercepts it at the block boundary like a loader import stub.
    const uint64_t slot = HLE::DynamicHleStubs::kBaseAddress + 3 * HLE::DynamicHleStubs::kSlotStride;
    constexpr uint64_t codeAddress = 0x10000000;
    constexpr uint64_t resultAddress = codeAddress + 0x800;
    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    std::vector<uint8_t> code{0x48, 0xB8}; // movabs rax, slot
    const auto appendU64 = [](std::vector<uint8_t>& destination, uint64_t value) {
        const auto* bytes = reinterpret_cast<const uint8_t*>(&value);
        destination.insert(destination.end(), bytes, bytes + sizeof(value));
    };
    appendU64(code, slot);
    code.insert(code.end(), {0x48, 0x83, 0xEC, 0x08, 0xFF, 0xD0,
        0x48, 0x83, 0xC4, 0x08, 0x48, 0x89, 0x05});
    const int32_t resultDisplacement = static_cast<int32_t>(resultAddress -
        (codeAddress + code.size() + sizeof(int32_t)));
    const auto* displacementBytes = reinterpret_cast<const uint8_t*>(&resultDisplacement);
    code.insert(code.end(), displacementBytes, displacementBytes + sizeof(resultDisplacement));
    code.push_back(0xC3);
    const auto flags = Core::Loader::ProgramHeaderFlags::Read |
        Core::Loader::ProgramHeaderFlags::Write | Core::Loader::ProgramHeaderFlags::Execute;
    memory->Map(codeAddress, 0x1000, 0, code.data(), code.size(), flags);
    memory->Map(HLE::DynamicHleStubs::kBaseAddress, 0x1000, 0, nullptr, 0, flags);
    const uint8_t trap[] = {0x0F, 0x0B, 0xC3}; // UD2; RET
    Require(memory->TryWrite(slot, trap, sizeof(trap)), "dynamic stub bytes were not writable");
    stubs.Reset();
    Require(stubs.Register(slot, "syntheticDynamicNid"), "dynamic stub slot did not register");

    auto modules = std::make_shared<HLE::ModuleManager>();
    modules->RegisterExport({"syntheticDynamicNid", "syntheticDynamicExport", "libSynthetic",
        HLE::Generation::Gen5, [](HLE::CpuContext& ctx) {
            ctx.SetReg(HLE::CpuRegister::Rax, 0x1122334455667788ULL);
            return 0;
        }});
    modules->Freeze();
    Core::Cpu::CpuDispatcher dispatcher(memory, modules);
    const auto result = dispatcher.DispatchFunction(codeAddress, HLE::Generation::Gen5, {}, {});
    stubs.Reset();
    Require(result == HLE::OrbisGen2Result::ORBIS_GEN2_OK,
        "guest call through a dynamic HLE stub did not return cleanly");
    uint64_t guestRax = 0;
    Require(memory->TryRead(resultAddress, reinterpret_cast<uint8_t*>(&guestRax), sizeof(guestRax)) &&
            guestRax == 0x1122334455667788ULL,
        "guest call through a dynamic HLE stub returned the wrong value: " +
        std::to_string(guestRax));
}

uint64_t InvokeSync(HLE::ModuleManager& manager, const char* nid,
                    HLE::CpuContext& context) {
    HLE::ExportedFunction function;
    Require(manager.TryGetExport(nid, HLE::Generation::Gen5, function),
        std::string("missing kernel export ") + nid);
    const auto result = HLE::InvokeHleHandler(function, context);
    Require(!result.threw, std::string("kernel export threw: ") + result.error);
    return result.guestRax;
}

void TestSyncWaitCancellation() {
    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    constexpr uint64_t kSyncScratch = 0x0000600000000000ULL;
    memory->Map(kSyncScratch, 0x1000, 0, nullptr, 0,
        Core::Loader::ProgramHeaderFlags::Read |
        Core::Loader::ProgramHeaderFlags::Write);
    HLE::ModuleManager manager;
    Libs::Kernel::KernelExports::RegisterExports(manager);
    auto token = std::make_shared<std::atomic_bool>(false);
    HLE::CpuContext context(*memory, HLE::Generation::Gen5, token);
    constexpr uint64_t mutexSlot = kSyncScratch + 0x00;
    constexpr uint64_t condSlot = kSyncScratch + 0x08;
    constexpr uint64_t condMutexSlot = kSyncScratch + 0x10;
    constexpr uint64_t semaSlot = kSyncScratch + 0x18;
    constexpr uint64_t flagSlot = kSyncScratch + 0x20;
    constexpr uint64_t bitsSlot = kSyncScratch + 0x28;
    const uint64_t canceled = static_cast<uint64_t>(static_cast<int64_t>(
        HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED));

    // A contended mutex wait must observe cancellation instead of spinning forever.
    context.SetReg(HLE::CpuRegister::Rdi, mutexSlot);
    Require(InvokeSync(manager, "ttHNfU+qDBU", context) == 0, "mutex init failed");
    context.SetReg(HLE::CpuRegister::Rdi, mutexSlot);
    Require(InvokeSync(manager, "7H0iTOciTLo", context) == 0, "mutex lock failed");
    uint64_t mutexResult = 0;
    std::thread mutexWaiter([&] {
        HLE::CpuContext waiter(*memory, HLE::Generation::Gen5, token);
        waiter.SetReg(HLE::CpuRegister::Rdi, mutexSlot);
        mutexResult = InvokeSync(manager, "7H0iTOciTLo", waiter);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    token->store(true, std::memory_order_release);
    mutexWaiter.join();
    Require(mutexResult == canceled, "contended mutex wait was not canceled");
    token->store(false, std::memory_order_release);
    context.SetReg(HLE::CpuRegister::Rdi, mutexSlot);
    Require(InvokeSync(manager, "2Z+PpY6CaJg", context) == 0, "mutex unlock failed");

    // Condition wait must return CANCELED and reacquire the guest mutex so its
    // owner can still unlock it during cleanup.
    context.SetReg(HLE::CpuRegister::Rdi, condMutexSlot);
    Require(InvokeSync(manager, "ttHNfU+qDBU", context) == 0, "cond mutex init failed");
    context.SetReg(HLE::CpuRegister::Rdi, condSlot);
    Require(InvokeSync(manager, "2Tb92quprl0", context) == 0, "cond init failed");
    uint64_t condResult = 0;
    std::atomic_bool condUnlocked{false};
    std::thread condWaiter([&] {
        HLE::CpuContext waiter(*memory, HLE::Generation::Gen5, token);
        waiter.SetReg(HLE::CpuRegister::Rdi, condMutexSlot);
        Require(InvokeSync(manager, "7H0iTOciTLo", waiter) == 0,
            "cond waiter could not lock its mutex");
        waiter.SetReg(HLE::CpuRegister::Rdi, condSlot);
        waiter.SetReg(HLE::CpuRegister::Rsi, condMutexSlot);
        condResult = InvokeSync(manager, "Op8TBGY5KHg", waiter);
        waiter.SetReg(HLE::CpuRegister::Rdi, condMutexSlot);
        condUnlocked.store(InvokeSync(manager, "2Z+PpY6CaJg", waiter) == 0,
            std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    token->store(true, std::memory_order_release);
    condWaiter.join();
    Require(condResult == canceled, "condition wait was not canceled");
    Require(condUnlocked.load(std::memory_order_acquire),
        "cond waiter could not unlock after cancellation");
    token->store(false, std::memory_order_release);

    context.SetReg(HLE::CpuRegister::Rdi, semaSlot);
    context.SetReg(HLE::CpuRegister::Rcx, 0);
    context.SetReg(HLE::CpuRegister::R8, 1);
    Require(InvokeSync(manager, "188x57JYp0g", context) == 0, "sema create failed");
    token->store(true, std::memory_order_release);
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    uint64_t semaHandle = 0;
    Require(memory->TryRead(semaSlot, reinterpret_cast<uint8_t*>(&semaHandle),
                            sizeof(semaHandle)), "sema handle read failed");
    context.SetReg(HLE::CpuRegister::Rdi, semaHandle);
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    Require(InvokeSync(manager, "Zxa0VhQVTsk", context) == canceled,
        "semaphore wait was not canceled");

    context.SetReg(HLE::CpuRegister::Rdi, flagSlot);
    context.SetReg(HLE::CpuRegister::Rcx, 0);
    Require(InvokeSync(manager, "BpFoboUJoZU", context) == 0, "event flag create failed");
    uint64_t flagHandle = 0;
    Require(memory->TryRead(flagSlot, reinterpret_cast<uint8_t*>(&flagHandle),
                            sizeof(flagHandle)), "event flag handle read failed");
    context.SetReg(HLE::CpuRegister::Rdi, flagHandle);
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    context.SetReg(HLE::CpuRegister::Rdx, 1);
    context.SetReg(HLE::CpuRegister::Rcx, bitsSlot);
    Require(InvokeSync(manager, "JTvBflhYazQ", context) == canceled,
        "event flag wait was not canceled");
}

void TestCooperativeHleCancellation() {
    constexpr uint64_t codeAddress = 0x12000000;
    constexpr uint64_t importAddress = 0x13000000;
    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    const auto flags = Core::Loader::ProgramHeaderFlags::Read |
        Core::Loader::ProgramHeaderFlags::Write | Core::Loader::ProgramHeaderFlags::Execute;
    std::vector<uint8_t> code{0x48, 0x83, 0xEC, 0x08, 0x48, 0xB8}; // align guest stack; movabs rax, import
    const auto* importBytes = reinterpret_cast<const uint8_t*>(&importAddress);
    code.insert(code.end(), importBytes, importBytes + sizeof(importAddress));
    code.insert(code.end(), {0xFF, 0xD0, 0x48, 0x83, 0xC4, 0x08, 0xC3});
    const std::array<uint8_t, 2> trap{0x0F, 0x0B};
    memory->Map(codeAddress, 0x1000, 0, code.data(), code.size(), flags);
    memory->Map(importAddress, 0x1000, 0, trap.data(), trap.size(), flags);

    auto modules = std::make_shared<HLE::ModuleManager>();
    std::atomic_bool handlerEntered{false};
    Require(modules->RegisterExport({"cancelNid", "cancelBoundary", "libTest", HLE::Generation::Gen5,
        [&handlerEntered](HLE::CpuContext& context) {
            handlerEntered.store(true, std::memory_order_release);
            while (!context.IsCancellationRequested()) std::this_thread::yield();
            return context.SetReturn(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED);
        }}), "could not register cooperative cancellation test HLE");
    modules->Freeze();

    auto cancellationToken = std::make_shared<std::atomic_bool>(false);
    auto exitReason = std::make_shared<std::atomic<Core::Cpu::CpuExitReason>>(Core::Cpu::CpuExitReason::None);
    Core::Cpu::CpuExecutionOptions options;
    options.cancellationToken = cancellationToken;
    options.exitReason = exitReason;
    Core::Cpu::CpuDispatcher dispatcher(memory, modules);
    HLE::OrbisGen2Result result = HLE::OrbisGen2Result::ORBIS_GEN2_OK;
    std::thread guest([&] {
        result = dispatcher.DispatchFunction(codeAddress, HLE::Generation::Gen5,
            {{importAddress, "cancelNid"}}, {}, options);
    });

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!handlerEntered.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
    cancellationToken->store(true, std::memory_order_release);
    guest.join();
    Require(handlerEntered.load(std::memory_order_acquire), "guest never reached the HLE cancellation boundary");
    Require(result == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED,
        "cooperative HLE cancellation did not report the canceled guest result");
    Require(exitReason->load(std::memory_order_acquire) == Core::Cpu::CpuExitReason::CooperativeCancellation,
        "cooperative HLE cancellation exit reason was not preserved");
}

void TestProcessStateReset() {
    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    HLE::ModuleManager manager;
    Libs::Kernel::KernelExports::RegisterExports(manager);
    Libs::Kernel::RuntimeCompat::Register(manager);
    HLE::CpuContext context(*memory, HLE::Generation::Gen5);
    constexpr uint64_t scratch = 0x21000000;
    const auto flags = Core::Loader::ProgramHeaderFlags::Read |
        Core::Loader::ProgramHeaderFlags::Write;
    memory->Map(scratch, 0x4000, 0, nullptr, 0, flags);
    const auto invoke = [&](const char* nid) {
        HLE::ExportedFunction function;
        Require(manager.TryGetExport(nid, HLE::Generation::Gen5, function),
            std::string("missing export ") + nid);
        const auto result = HLE::InvokeHleHandler(function, context);
        Require(!result.threw, std::string("export threw: ") + nid);
        return result.guestRax;
    };
    const auto errorValue = [](int32_t code) {
        return static_cast<uint64_t>(static_cast<int64_t>(code));
    };
    Libs::Kernel::KernelExports::ResetProcessState();
    Libs::Kernel::RuntimeCompat::ResetProcessState();

    // KernelExports::ResetProcessState restarts sync handles at 1 (tested with
    // rwlockattr init) and clears condattr tracking. Condattr init now stores a
    // pointer to an 8-byte {pshared, clock id} struct, which is zeroed.
    const uint64_t attrAddress = scratch + 0x100;
    const uint64_t zero = 0;
    Require(memory->TryWrite(attrAddress, reinterpret_cast<const uint8_t*>(&zero), sizeof(zero)),
        "could not seed condattr storage");
    context.SetReg(HLE::CpuRegister::Rdi, attrAddress);
    Require(invoke("m5-2bsNfv7s") == 0, "scePthreadCondattrInit failed after reset");
    uint64_t attrPointer = 0;
    uint64_t attrStruct = ~0ULL;
    Require(memory->TryRead(attrAddress, reinterpret_cast<uint8_t*>(&attrPointer), sizeof(attrPointer)) &&
            attrPointer != 0,
        "scePthreadCondattrInit did not write a struct pointer after reset");
    Require(memory->TryRead(attrPointer, reinterpret_cast<uint8_t*>(&attrStruct), sizeof(attrStruct)) &&
            attrStruct == 0,
        "scePthreadCondattrInit did not zero the condattr struct");
    const uint64_t rwattrAddress = scratch + 0x108;
    Require(memory->TryWrite(rwattrAddress, reinterpret_cast<const uint8_t*>(&zero), sizeof(zero)),
        "could not seed rwlockattr storage");
    context.SetReg(HLE::CpuRegister::Rdi, rwattrAddress);
    Require(invoke("yOfGg-I1ZII") == 0, "scePthreadRwlockattrInit failed after reset");
    uint64_t rwattrHandle = 0;
    Require(memory->TryRead(rwattrAddress, reinterpret_cast<uint8_t*>(&rwattrHandle), sizeof(rwattrHandle)) &&
            rwattrHandle == 1, "KernelExports reset did not restart the sync handle sequence");

    // RuntimeCompat::ResetProcessState restarts the AJM context id at 1.
    const uint64_t contextAddress = scratch + 0x110;
    context.SetReg(HLE::CpuRegister::Rdi, 0x0000000300000000ULL);
    context.SetReg(HLE::CpuRegister::Rsi, contextAddress);
    Require(invoke("dl+4eHSzUu4") == 0, "sceAjmInitialize failed after reset");
    uint32_t ajmId = 0;
    Require(memory->TryRead(contextAddress, reinterpret_cast<uint8_t*>(&ajmId), sizeof(ajmId)) &&
            ajmId == 1, "RuntimeCompat reset did not restart the AJM context id at 1");
    context.SetReg(HLE::CpuRegister::Rdi, 2);
    context.SetReg(HLE::CpuRegister::Rsi, 1);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    Require(invoke("Q3dyFuwGn64") == errorValue(static_cast<int32_t>(0x80930002u)),
        "RuntimeCompat reset did not clear old AJM contexts");
    context.SetReg(HLE::CpuRegister::Rdi, ajmId);
    Require(invoke("Q3dyFuwGn64") == 0,
        "sceAjmModuleRegister failed for the reset context id 1");

    // Net pool records are cleared: a pool id created before a reset is gone.
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, 0x1000);
    context.SetReg(HLE::CpuRegister::Rdx, 0);
    const uint64_t createdIdRaw = invoke("dgJBaeJnGpo");
    Require(createdIdRaw != 0, "sceNetPoolCreate returned no pool id before reset");
    Libs::Kernel::RuntimeCompat::ResetProcessState();
    context.SetReg(HLE::CpuRegister::Rdi, createdIdRaw);
    Require(invoke("K7RlrTkI-mw") == errorValue(static_cast<int32_t>(0x80410109u)),
        "RuntimeCompat reset did not clear the net pool table");
    const uint64_t contextAfterReset = scratch + 0x118;
    context.SetReg(HLE::CpuRegister::Rdi, 0);
    context.SetReg(HLE::CpuRegister::Rsi, contextAfterReset);
    Require(invoke("dl+4eHSzUu4") == 0, "sceAjmInitialize failed after second reset");
    ajmId = 0;
    Require(memory->TryRead(contextAfterReset, reinterpret_cast<uint8_t*>(&ajmId), sizeof(ajmId)) &&
            ajmId == 1, "second RuntimeCompat reset did not restart the AJM context id at 1");
}

void TestHleTraceRing() {
    constexpr uint64_t kCode = 0x170000000ULL;
    constexpr uint64_t kImports = 0x171000000ULL;
    const auto flags = Core::Loader::ProgramHeaderFlags::Read |
        Core::Loader::ProgramHeaderFlags::Write | Core::Loader::ProgramHeaderFlags::Execute;
    auto memory = std::make_shared<Core::Memory::NativeVirtualMemory>();
    memory->Map(kCode, 0x2000, 0, nullptr, 0, flags);
    const std::array<uint64_t, 4> stubs{kImports, kImports + 0x1000, kImports + 0x2000,
        kImports + 0x3000};
    const uint8_t trap[] = {0x0F, 0x0B};
    for (uint64_t stub : stubs) {
        memory->Map(stub, 0x1000, 0, nullptr, 0, flags);
        Require(memory->TryWrite(stub, trap, sizeof(trap)), "could not install trace-ring import trap");
    }

    auto modules = std::make_shared<HLE::ModuleManager>();
    Require(modules->RegisterExport({"traceFirstNid", "TraceFirst", "libTrace", HLE::Generation::Gen5,
        [](HLE::CpuContext& context) { return context.SetReturn(0x1111); }}),
        "could not register TraceFirst");
    Require(modules->RegisterExport({"traceSecondNid", "TraceSecond", "libTrace", HLE::Generation::Gen5,
        [](HLE::CpuContext& context) { return context.SetReturn(0x2222); }}),
        "could not register TraceSecond");
    Require(modules->RegisterExport({"traceFailNid", "TraceFail", "libTrace", HLE::Generation::Gen5,
        [](HLE::CpuContext& context) { return context.SetReturn(static_cast<int32_t>(
            HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND)); }}),
        "could not register TraceFail");
    modules->Freeze();
    const std::unordered_map<uint64_t, std::string> imports{
        {stubs[0], "traceFirstNid"},
        {stubs[1], "traceSecondNid"},
        {stubs[2], "traceMissingNid"},
        {stubs[3], "traceFailNid"},
    };

    auto buildProgram = [&](bool includeUnresolved, bool faultAfter, int errorCalls = 0,
                            int unresolvedCalls = 1) {
        std::vector<uint8_t> code;
        auto emit = [&](std::initializer_list<uint8_t> bytes) {
            code.insert(code.end(), bytes.begin(), bytes.end());
        };
        auto emit32 = [&](uint32_t value) {
            const auto* bytes = reinterpret_cast<const uint8_t*>(&value);
            code.insert(code.end(), bytes, bytes + 4);
        };
        auto emit64 = [&](uint64_t value) {
            const auto* bytes = reinterpret_cast<const uint8_t*>(&value);
            code.insert(code.end(), bytes, bytes + 8);
        };
        auto movEdi = [&](uint32_t value) { emit({0xBF}); emit32(value); };
        auto movEsi = [&](uint32_t value) { emit({0xBE}); emit32(value); };
        auto movEdx = [&](uint32_t value) { emit({0xBA}); emit32(value); };
        auto movEcx = [&](uint32_t value) { emit({0xB9}); emit32(value); };
        auto movR8Abs = [&](uint64_t value) { emit({0x49, 0xB8}); emit64(value); };
        auto movR9Abs = [&](uint64_t value) { emit({0x49, 0xB9}); emit64(value); };
        auto movRaxAbs = [&](uint64_t value) { emit({0x48, 0xB8}); emit64(value); };
        auto alignedCallRax = [&]() {
            emit({0x48, 0x83, 0xEC, 0x08, 0xFF, 0xD0, 0x48, 0x83, 0xC4, 0x08});
        };
        movEdi(0x11); movEsi(0x22); movEdx(0x33); movEcx(0x44);
        movR8Abs(0x55); movR9Abs(0x66);
        movRaxAbs(stubs[0]); alignedCallRax();
        movEdi(0xAA); movEsi(0xBB);
        movRaxAbs(stubs[1]); alignedCallRax();
        if (includeUnresolved) {
            for (int index = 0; index < unresolvedCalls; ++index) {
                movEdi(0xCC);
                movRaxAbs(stubs[2]); alignedCallRax();
            }
        }
        for (int index = 0; index < errorCalls; ++index) {
            movEdi(0xDD);
            movRaxAbs(stubs[3]); alignedCallRax();
        }
        if (faultAfter) {
            emit({0x31, 0xC0});             // xor eax, eax
            emit({0x48, 0x8B, 0x00});       // mov rax, [rax]
        }
        emit({0xC3});
        return code;
    };

    auto& ring = HLE::HleTraceRing::Instance();
    auto& log = Layra::Logging::Log::Instance();
    const uint64_t previousHandle = HLE::GuestThreadExecution::CurrentGuestThreadHandle();
    struct HandleGuard {
        uint64_t previous = 0;
        ~HandleGuard() { HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(previous); }
    } handleGuard{previousHandle};
    HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(42);

    Core::Cpu::CpuDispatcher dispatcher(memory, modules);
    auto exitReason = std::make_shared<std::atomic<Core::Cpu::CpuExitReason>>(
        Core::Cpu::CpuExitReason::None);
    Core::Cpu::CpuExecutionOptions options;
    options.exitReason = exitReason;

    // Phase A: clean return. Entries are recorded in memory, never logged.
    ring.Reset();
    log.Clear();
    const auto cleanCode = buildProgram(false, false);
    Require(memory->TryWrite(kCode, cleanCode.data(), cleanCode.size()),
        "could not write clean trace-ring program");
    const auto cleanResult = dispatcher.DispatchFunction(kCode, HLE::Generation::Gen5, imports, {}, options);
    Require(cleanResult == HLE::OrbisGen2Result::ORBIS_GEN2_OK,
        "clean trace-ring guest failed: " + dispatcher.LastError());
    const auto cleanEntries = ring.LastEntries(50);
    Require(cleanEntries.size() == 2, "clean run did not record two HLE entries");
    Require(cleanEntries[0].sequence == 1 && cleanEntries[0].threadId == 42 &&
            cleanEntries[0].nid == "traceFirstNid" && cleanEntries[0].name == "TraceFirst" &&
            cleanEntries[0].libraryName == "libTrace" && !cleanEntries[0].unresolved &&
            cleanEntries[0].returnValue == 0x1111, "first trace entry fields are wrong");
    Require(cleanEntries[0].args[0] == 0x11 && cleanEntries[0].args[1] == 0x22 &&
            cleanEntries[0].args[2] == 0x33 && cleanEntries[0].args[3] == 0x44 &&
            cleanEntries[0].args[4] == 0x55 && cleanEntries[0].args[5] == 0x66,
        "first trace entry arguments are wrong");
    Require(cleanEntries[1].sequence == 2 && cleanEntries[1].name == "TraceSecond" &&
            cleanEntries[1].returnValue == 0x2222 && !cleanEntries[1].unresolved,
        "second trace entry fields are wrong");
    Require(ring.HleCallCount() == 2, "HLE call counter did not count both calls");
    bool anyTraceLog = false;
    for (const auto& entry : log.Snapshot()) {
        if (entry.category == "HLE_TRACE") anyTraceLog = true;
    }
    Require(!anyTraceLog, "trace ring logged a per-call line during a clean run");

    // Phase B: known calls, an unresolved stub hit, then a guest memory fault.
    ring.Reset();
    log.Clear();
    const auto faultCode = buildProgram(true, true);
    Require(memory->TryWrite(kCode, faultCode.data(), faultCode.size()),
        "could not write fault trace-ring program");
    const auto faultResult = dispatcher.DispatchFunction(kCode, HLE::Generation::Gen5, imports, {}, options);
    Require(faultResult == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT,
        "trace-ring guest did not fault: " + dispatcher.LastError());
    Require(dispatcher.LastExitReason() == Core::Cpu::CpuExitReason::GuestException,
        "trace-ring guest fault exit reason was wrong");
    Require(dispatcher.LastError().find("Checked guest memory access failed") != std::string::npos,
        "trace-ring guest fault diagnostic was missing");
    const auto faultEntries = ring.LastEntries(50);
    Require(faultEntries.size() == 3, "fault run did not record three entries");
    Require(faultEntries[0].sequence == 1 && faultEntries[0].name == "TraceFirst" &&
            faultEntries[0].returnValue == 0x1111 && !faultEntries[0].unresolved,
        "fault dump first entry is wrong");
    Require(faultEntries[1].sequence == 2 && faultEntries[1].name == "TraceSecond" &&
            faultEntries[1].returnValue == 0x2222 && !faultEntries[1].unresolved,
        "fault dump second entry is wrong");
    const uint64_t notFoundValue = static_cast<uint64_t>(
        static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND));
    Require(faultEntries[2].sequence == 3 && faultEntries[2].unresolved &&
            faultEntries[2].nid == "traceMissingNid" && faultEntries[2].name == "<unresolved>" &&
            faultEntries[2].returnValue == notFoundValue,
        "unresolved trace entry was not marked distinctly with NOT_FOUND");

    const auto logEntries = log.Snapshot();
    auto findTraceHeader = [&](const std::string& needle, size_t start) {
        for (size_t index = start; index < logEntries.size(); ++index) {
            if (logEntries[index].category == "HLE_TRACE" &&
                logEntries[index].message.find(needle) != std::string::npos) return index;
        }
        return logEntries.size();
    };
    const size_t unresolvedHeader = findTraceHeader(
        "HLE trace dump (unresolved trap NID 'traceMissingNid')", 0);
    Require(unresolvedHeader < logEntries.size(), "unresolved trap dump was not logged");
    const size_t faultHeader = findTraceHeader("HLE trace dump (guest fault at RIP", unresolvedHeader + 1);
    Require(faultHeader < logEntries.size(), "guest fault dump was not logged");
    Require(faultHeader + 3 < logEntries.size(), "guest fault dump did not include all entries");
    const std::string& firstLine = logEntries[faultHeader + 1].message;
    const std::string& secondLine = logEntries[faultHeader + 2].message;
    const std::string& thirdLine = logEntries[faultHeader + 3].message;
    Require(firstLine.find("#1 ") == 0 && firstLine.find("TraceFirst") != std::string::npos &&
            firstLine.find("rdi=0x11") != std::string::npos && firstLine.find("ret=0x1111") != std::string::npos,
        "fault dump first line is wrong: " + firstLine);
    Require(secondLine.find("#2 ") == 0 && secondLine.find("TraceSecond") != std::string::npos &&
            secondLine.find("ret=0x2222") != std::string::npos,
        "fault dump second line is wrong: " + secondLine);
    Require(thirdLine.find("#3 ") == 0 && thirdLine.find("UNRESOLVED") != std::string::npos &&
            thirdLine.find("traceMissingNid") != std::string::npos &&
            thirdLine.find("ret=0xffffffff80020002") != std::string::npos,
        "fault dump unresolved line is wrong: " + thirdLine);

    // Phase C: launch summary groups unresolved hits and HLE error returns.
    ring.Reset();
    log.Clear();
    const auto summaryCode = buildProgram(true, false, 2, 2);
    Require(memory->TryWrite(kCode, summaryCode.data(), summaryCode.size()),
        "could not write summary trace-ring program");
    const auto summaryResult = dispatcher.DispatchFunction(
        kCode, HLE::Generation::Gen5, imports, {}, options);
    Require(summaryResult == HLE::OrbisGen2Result::ORBIS_GEN2_OK,
        "summary trace-ring guest failed: " + dispatcher.LastError());
    Require(ring.LastEntries(50).size() == 6,
        "summary run did not record six calls");
    const std::array<uint64_t, 6> summaryArgs{};
    ring.RecordUnresolved(42, "traceKnownMissingNid", summaryArgs, notFoundValue,
        "TraceKnownMissing");
    log.Clear();
    ring.DumpLast("synthetic summary", 50);
    const auto summaryLog = log.Snapshot();
    size_t summaryHeader = summaryLog.size();
    for (size_t index = 0; index < summaryLog.size(); ++index) {
        if (summaryLog[index].category == "HLE_TRACE" &&
            summaryLog[index].message == "HLE trace dump (synthetic summary) entries=7") {
            summaryHeader = index;
            break;
        }
    }
    Require(summaryHeader < summaryLog.size(), "synthetic summary dump was not logged");
    auto findSummary = [&](const std::string& needle) {
        for (size_t index = summaryHeader + 1; index < summaryLog.size(); ++index) {
            if (summaryLog[index].category == "HLE_TRACE" &&
                summaryLog[index].message.find(needle) != std::string::npos) return index;
        }
        return summaryLog.size();
    };
    const size_t unresolvedSummary = findSummary(
        "HLE trace summary: unresolved hits=3 unique_nids=2");
    const size_t missingSummary = findSummary(
        "HLE trace summary: unresolved nid=traceMissingNid name=<unknown> count=2");
    const size_t knownSummary = findSummary(
        "HLE trace summary: unresolved nid=traceKnownMissingNid name=TraceKnownMissing count=1");
    const size_t errorSummary = findSummary(
        "HLE trace summary: HLE error returns=2 unique_exports=1");
    const size_t failSummary = findSummary(
        "HLE trace summary: HLE error name=TraceFail nid=traceFailNid lib=libTrace count=2 returns=0xffffffff80020002:2");
    Require(unresolvedSummary < summaryLog.size() && missingSummary < summaryLog.size() &&
            knownSummary < summaryLog.size() && errorSummary < summaryLog.size() &&
            failSummary < summaryLog.size(),
        "synthetic summary lines are missing");
    Require(unresolvedSummary > summaryHeader + 7 && errorSummary > unresolvedSummary &&
            missingSummary > unresolvedSummary && knownSummary > unresolvedSummary,
        "synthetic summary was not printed after the ring entries");
    Require(failSummary > errorSummary, "error detail was not printed after its summary header");

    // Ring capacity and unresolved dump dedup.
    ring.Reset();
    const std::array<uint64_t, 6> zeroArgs{};
    for (int index = 0; index < 300; ++index) {
        ring.RecordResolved(7, "libTrace", "Bulk", "bulkNid", zeroArgs,
            static_cast<uint64_t>(index));
    }
    const auto bounded = ring.LastEntries(300);
    Require(bounded.size() == HLE::HleTraceRing::kCapacity,
        "ring did not cap at 256 entries");
    Require(bounded.front().sequence == 45 && bounded.back().sequence == 300,
        "ring did not retain the newest 256 entries");
    Require(ring.MarkUnresolvedDumpOnce("dupNid") && !ring.MarkUnresolvedDumpOnce("dupNid"),
        "unresolved dump dedup failed");

    // Fatal fault dump prints the full ring capacity, not the 50-entry close sample.
    ring.Reset();
    for (int index = 0; index < 300; ++index) {
        ring.RecordResolved(7, "libTrace", "Fatal", "fatalNid", zeroArgs,
            static_cast<uint64_t>(index));
    }
    log.Clear();
    const std::vector<uint8_t> fatalCode{0x31, 0xC0, 0x48, 0x8B, 0x00, 0xC3}; // xor eax,eax; mov rax,[rax]; ret
    Require(memory->TryWrite(kCode, fatalCode.data(), fatalCode.size()),
        "could not write fatal trace-ring program");
    const std::unordered_map<uint64_t, std::string> noImports;
    const auto fatalResult = dispatcher.DispatchFunction(kCode, HLE::Generation::Gen5, noImports, {}, options);
    Require(fatalResult == HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT,
        "fatal trace-ring guest did not fault");
    const auto fatalLog = log.Snapshot();
    size_t fatalHeader = fatalLog.size();
    for (size_t index = 0; index < fatalLog.size(); ++index) {
        if (fatalLog[index].category == "HLE_TRACE" &&
            fatalLog[index].message.find("HLE trace dump (guest fault at RIP") != std::string::npos) {
            fatalHeader = index;
            break;
        }
    }
    Require(fatalHeader < fatalLog.size(), "fatal fault dump was not logged");
    size_t fatalEntryLines = 0;
    for (size_t index = fatalHeader + 1; index < fatalLog.size(); ++index) {
        if (fatalLog[index].category != "HLE_TRACE") break;
        if (fatalLog[index].message.find("HLE trace dump (") != std::string::npos) break;
        if (!fatalLog[index].message.empty() && fatalLog[index].message[0] == '#') ++fatalEntryLines;
    }
    Require(fatalEntryLines == HLE::HleTraceRing::kCapacity,
        "fatal fault dump did not print all 256 ring entries, got " +
            std::to_string(fatalEntryLines));
    ring.Reset();
}
#endif

} // namespace

int main(int argc, char** argv) {
    try {
        const std::string selected = argc > 1 ? argv[1] : "all";
        if (selected == "all" || selected == "registry") TestRegistry();
        if (selected == "all" || selected == "data-symbols") TestHleDataSymbols();
        if (selected == "all" || selected == "budget") TestDirectMemoryBudget();
        if (selected == "all" || selected == "libc-internal") TestLibcInternalServices();
        if (selected == "all" || selected == "libc-internal") TestKernelCompatAdditions();
        if (selected == "all" || selected == "exports" || selected == "batch-map")
            TestKernelBatchMap();
        if (selected == "all" || selected == "exports" || selected == "ledger")
            TestAllocationLedger();
        if (selected == "all" || selected == "exports") TestKernelRuntimeCompatExports();
        if (selected == "all" || selected == "exports") TestReserveVirtualRangeOverwrite();
        if (selected == "all" || selected == "exports" || selected == "pthread-keys")
            TestPthreadKeysAndTimedwait();
        if (selected == "all" || selected == "logging") TestLogRepeatSuppression();
        if (selected == "all" || selected == "abi") TestAbiAndGuestMemory();
        if (selected == "all" || selected == "exports") TestRegisteredExports();
        if (selected == "all" || selected == "exports") TestAioAndNpExports();
        if (selected == "all" || selected == "exports") TestSystemServiceExport();
        if (selected == "all" || selected == "exports") TestInitClusterHandlers();
        if (selected == "all" || selected == "exports") TestProcessStateReset();
        if (selected == "all" || selected == "exports") TestAgcExports();
        if (selected == "all" || selected == "exports" || selected == "rwlock") TestPthreadRwlock();
        if (selected == "all" || selected == "exports") TestPthreadMutexRecursion();
        if (selected == "all" || selected == "exports") TestKernelFileExports();
        if (selected == "all" || selected == "exports") TestPthreadAttrGet();
        if (selected == "all" || selected == "exports" || selected == "time") TestUtcLocaltimeConversion();
        if (selected == "all" || selected == "exports" || selected == "module-info") TestGetModuleInfoFromAddr();
        if (selected == "all" || selected == "exports" || selected == "kernel-module")
            TestKernelModuleInfoListMprotectDebug();
        if (selected == "all" || selected == "heartbeat") TestHeartbeatFormat();
        if (selected == "all" || selected == "dlsym") TestPsNidAndDynamicStubs();
        #ifdef _WIN32
        if (selected == "all" || selected == "dlsym") TestDynamicHleStubGuestDispatch();
        if (selected == "all" || selected == "trace-ring") TestHleTraceRing();
        #endif
        if (selected == "all" || selected == "exports" || selected == "tls") TestTlsGetAddr();
        if (selected == "all" || selected == "videoout") TestVideoOutRegistry();
        #ifdef _WIN32
        if (selected == "all" || selected == "e2e") TestSyntheticGuestImport();
        if (selected == "all" || selected == "cancellation") TestCooperativeHleCancellation();
        if (selected == "all" || selected == "sync-cancel") TestSyncWaitCancellation();
        if (selected == "all" || selected == "videoout") TestVideoOutHandlers();
        if (selected == "all" || selected == "videoout-guest") TestVideoOutGuestFrame();
        #endif
        if (selected != "all" && selected != "registry" && selected != "data-symbols" &&
            selected != "budget" && selected != "libc-internal" && selected != "abi" && selected != "exports"
            && selected != "batch-map" && selected != "ledger" && selected != "time" && selected != "module-info"
            && selected != "kernel-module" && selected != "dlsym"
            && selected != "tls" && selected != "videoout" && selected != "rwlock"
            && selected != "logging" && selected != "pthread-keys"
            && selected != "heartbeat"
            #ifdef _WIN32
            && selected != "e2e"
            && selected != "cancellation"
            && selected != "sync-cancel"
            && selected != "videoout-guest"
            && selected != "trace-ring"
            #endif
            )
            throw std::runtime_error("unknown test selection");
        std::cout << "HLE test group passed: " << selected << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "HLE test failure: " << error.what() << '\n';
        return 1;
    }
}
