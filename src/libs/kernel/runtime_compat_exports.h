// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Compatibility exports for the C/C++ runtime services used by retail PS5
// startup code. NIDs and behavior follow SharpEmu's verified HLE tables; the
// implementations are written against LayraPS5's checked guest-memory API.

#pragma once

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <deque>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../../hle/cpu_context.h"
#include "../../hle/guest_thread_execution.h"
#include "../../hle/hle_data_symbols.h"
#include "../../hle/generic_tls_resolver.h"
#include "../../hle/hle_diagnostics.h"
#include "../../hle/module_manager.h"
#include "../../hle/orbis_result.h"
#include "../../hle/generation.h"
#include "../../core/loader/module_registry.h"
#include "../../logging/log.h"
#ifndef _WIN32
#include <sys/time.h>
extern "C" long timezone;
#endif

namespace Layra::Libs::Kernel::RuntimeCompat {

using namespace HLE;

namespace Detail {
constexpr size_t kChunk = 64 * 1024;
constexpr uint64_t kMaxString = 16ull * 1024ull * 1024ull;

struct CxaDestructor {
    uint64_t function = 0;
    uint64_t argument = 0;
    uint64_t module = 0;
};

inline std::mutex& CxaMutex() {
    static std::mutex value;
    return value;
}
inline std::vector<CxaDestructor>& CxaDestructors() {
    static std::vector<CxaDestructor> value;
    return value;
}
inline std::mutex& GuestRangeMutex() {
    static std::mutex value;
    return value;
}
inline uint64_t& GuestRangeNext() {
    static uint64_t value = 0;
    return value;
}

inline int Invalid(CpuContext& ctx) {
    ctx.SetReg(CpuRegister::Rax, 0);
    return static_cast<int>(OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
}

inline int MemoryFault(CpuContext& ctx) {
    ctx.SetReg(CpuRegister::Rax, 0);
    return static_cast<int>(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
}

constexpr uint64_t kPosixErrnoOffset = 0x40;
inline void SetPosixErrno(CpuContext& ctx, int value) {
    if (ctx.fsBase == 0 ||
        ctx.fsBase > std::numeric_limits<uint64_t>::max() - kPosixErrnoOffset) return;
    const int32_t error = value;
    (void)ctx.Memory().TryWrite(ctx.fsBase + kPosixErrnoOffset,
        reinterpret_cast<const uint8_t*>(&error), sizeof(error));
}

inline bool Read(CpuContext& ctx, uint64_t address, void* destination, size_t size) {
    return size == 0 || ctx.Memory().TryRead(
        address, static_cast<uint8_t*>(destination), size);
}
inline bool Write(CpuContext& ctx, uint64_t address, const void* source, size_t size) {
    return size == 0 || ctx.Memory().TryWrite(
        address, static_cast<const uint8_t*>(source), size);
}

inline bool Bounded(uint64_t address, uint64_t length) {
    return length <= std::numeric_limits<uint64_t>::max() - address;
}

constexpr int32_t kErrorEsrch = static_cast<int32_t>(0x80020003u);
constexpr int32_t kErrorEfault = static_cast<int32_t>(0x8002000Eu);
constexpr int32_t kErrorEinval = static_cast<int32_t>(0x80020016u);

inline int KernelError(CpuContext& ctx, int32_t code) {
    ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(static_cast<int64_t>(code)));
    return code;
}

inline bool RangeWritable(CpuContext& ctx, uint64_t address, size_t size) {
    if (address == 0 || size == 0 || size > std::numeric_limits<uint64_t>::max() - address) {
        return false;
    }
    auto regions = ctx.Memory().SnapshotRegions();
    if (!regions.empty()) {
        std::sort(regions.begin(), regions.end(),
            [](const auto& left, const auto& right) {
                return left.virtualAddress < right.virtualAddress;
            });
        const uint64_t end = address + size;
        uint64_t cursor = address;
        for (const auto& region : regions) {
            if (region.reserved || region.memorySize == 0 ||
                region.virtualAddress > std::numeric_limits<uint64_t>::max() - region.memorySize) {
                continue;
            }
            if ((static_cast<uint32_t>(region.protection) &
                 static_cast<uint32_t>(Layra::Core::Loader::ProgramHeaderFlags::Write)) == 0) {
                continue;
            }
            const uint64_t regionStart = region.virtualAddress;
            const uint64_t regionEnd = regionStart + region.memorySize;
            if (regionEnd <= cursor) continue;
            if (regionStart > cursor) break;
            cursor = (std::max)(cursor, regionEnd);
            if (cursor >= end) return true;
        }
        return false;
    }
    // Synthetic test memory does not expose its regions; probe both ends.
    uint8_t probe = 0;
    return ctx.Memory().TryRead(address, &probe, 1) &&
        ctx.Memory().TryRead(address + size - 1, &probe, 1);
}

struct HostTimezone {
    int32_t standardEastSeconds = 0;
    int32_t dstSeconds = 0;
};

inline bool HostTimezoneAtUtc(int64_t utcSeconds, HostTimezone& zone) {
#ifdef _WIN32
    _tzset();
    __time64_t value = static_cast<__time64_t>(utcSeconds);
    std::tm local{};
    if (_localtime64_s(&local, &value) != 0) return false;
    std::tm asUtc = local;
    asUtc.tm_isdst = 0;
    const int64_t localAsUtc = static_cast<int64_t>(_mkgmtime64(&asUtc));
    const int64_t totalEast = localAsUtc - utcSeconds;
    const int64_t standardEast = -static_cast<int64_t>(_timezone);
    int64_t dstSeconds = local.tm_isdst > 0 ? totalEast - standardEast : 0;
    if (dstSeconds < 0) dstSeconds = 0;
    zone.standardEastSeconds = static_cast<int32_t>(standardEast);
    zone.dstSeconds = static_cast<int32_t>(dstSeconds);
    return true;
#else
    tzset();
    const std::time_t value = static_cast<std::time_t>(utcSeconds);
    std::tm local{};
    if (localtime_r(&value, &local) == nullptr) return false;
    const int64_t totalEast = static_cast<int64_t>(local.tm_gmtoff);
    const int64_t standardEast = -static_cast<int64_t>(timezone);
    int64_t dstSeconds = local.tm_isdst > 0 ? totalEast - standardEast : 0;
    if (dstSeconds < 0) dstSeconds = 0;
    zone.standardEastSeconds = static_cast<int32_t>(standardEast);
    zone.dstSeconds = static_cast<int32_t>(dstSeconds);
    return true;
#endif
}

inline bool HostUtcFromLocal(int64_t localSeconds, int64_t& utcSeconds) {
#ifdef _WIN32
    _tzset();
    __time64_t wall = static_cast<__time64_t>(localSeconds);
    std::tm local{};
    if (_gmtime64_s(&local, &wall) != 0) return false;
    local.tm_isdst = -1;
    utcSeconds = static_cast<int64_t>(_mktime64(&local));
    return true;
#else
    tzset();
    const std::time_t value = static_cast<std::time_t>(localSeconds);
    std::tm local{};
    if (gmtime_r(&value, &local) == nullptr) return false;
    local.tm_isdst = -1;
    utcSeconds = static_cast<int64_t>(std::mktime(&local));
    return true;
#endif
}

struct GuestTimesec {
    int64_t t = 0;
    uint32_t westSec = 0;
    uint32_t dstSec = 0;
};
static_assert(sizeof(GuestTimesec) == 16, "Orbis timesec must be 16 bytes");

inline void FillTimesec(int64_t baseSeconds, const HostTimezone& zone, GuestTimesec& out) {
    out.t = baseSeconds;
    out.westSec = static_cast<uint32_t>(zone.standardEastSeconds);
    out.dstSec = static_cast<uint32_t>(zone.dstSeconds);
}

inline int64_t UtcToLocalWithZone(int64_t utcSeconds, const HostTimezone& zone) {
    const uint64_t result = static_cast<uint64_t>(utcSeconds) +
        static_cast<uint64_t>(static_cast<int64_t>(zone.standardEastSeconds)) +
        static_cast<uint64_t>(static_cast<int64_t>(zone.dstSeconds));
    return static_cast<int64_t>(result);
}

inline int64_t LocalToUtcWithZone(int64_t localSeconds, const HostTimezone& zone) {
    const uint64_t result = static_cast<uint64_t>(localSeconds) -
        static_cast<uint64_t>(static_cast<int64_t>(zone.standardEastSeconds)) -
        static_cast<uint64_t>(static_cast<int64_t>(zone.dstSeconds));
    return static_cast<int64_t>(result);
}

inline bool ModuleExtent(const Layra::Core::Loader::LoadedModule& module,
                         uint64_t& base, uint64_t& size) {
    base = module.imageBase;
    size = 0;
    uint64_t minBase = std::numeric_limits<uint64_t>::max();
    uint64_t maxEnd = 0;
    if (module.image) {
        for (const auto& region : module.image->MappedRegions()) {
            if (region.memorySize == 0 ||
                region.virtualAddress > std::numeric_limits<uint64_t>::max() - region.memorySize) {
                continue;
            }
            minBase = (std::min)(minBase, region.virtualAddress);
            maxEnd = (std::max)(maxEnd, region.virtualAddress + region.memorySize);
        }
    }
    if (minBase == std::numeric_limits<uint64_t>::max() || maxEnd <= minBase) {
        return base != 0;
    }
    if (base == 0 || maxEnd <= base) base = minBase;
    size = maxEnd - base;
    return true;
}

inline std::string ModuleLocationText(uint64_t address) {
    Layra::Core::Loader::LoadedModule module;
    if (!Layra::Core::Loader::ModuleRegistry::Instance().TryGetModuleByAddress(address, module)) {
        return "unmapped";
    }
    uint64_t base = 0, size = 0;
    ModuleExtent(module, base, size);
    if (base == 0 || address < base) return module.name;
    char text[320]{};
    std::snprintf(text, sizeof(text), "%s+0x%llx", module.name.c_str(),
        static_cast<unsigned long long>(address - base));
    return text;
}

constexpr uint64_t kDirectTracePhysical = 0xc0100000ull;
constexpr uint64_t kDirectTraceLength = 0x10000ull;

inline bool RangesOverlap(uint64_t leftAddress, uint64_t leftLength,
                          uint64_t rightAddress, uint64_t rightLength) {
    if (leftLength == 0 || rightLength == 0) return false;
    if (leftAddress > std::numeric_limits<uint64_t>::max() - leftLength ||
        rightAddress > std::numeric_limits<uint64_t>::max() - rightLength) return false;
    return leftAddress < rightAddress + rightLength &&
        rightAddress < leftAddress + leftLength;
}

inline bool DirectTraceEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("LAYRA_HLE_TRACE");
        return value != nullptr && value[0] == '1';
    }();
    return enabled;
}

inline std::atomic<uint64_t>& BatchMapCallCount() {
    static std::atomic<uint64_t> count{0};
    return count;
}

struct BatchMapStats {
    std::atomic<uint64_t> entries{0};
    std::atomic<uint64_t> processed{0};
    std::atomic<uint64_t> failedCalls{0};
    std::atomic<uint64_t> mapOps{0};
    std::atomic<uint64_t> unmapOps{0};
    std::atomic<uint64_t> protectOps{0};
    std::atomic<uint64_t> flexibleOps{0};
    std::atomic<uint64_t> typeProtectOps{0};
    std::atomic<uint64_t> omittedDetailCalls{0};
};

inline BatchMapStats& BatchMapStatsState() {
    static BatchMapStats value;
    return value;
}

inline void ResetBatchMapStats() {
    auto& stats = BatchMapStatsState();
    stats.entries.store(0, std::memory_order_relaxed);
    stats.processed.store(0, std::memory_order_relaxed);
    stats.failedCalls.store(0, std::memory_order_relaxed);
    stats.mapOps.store(0, std::memory_order_relaxed);
    stats.unmapOps.store(0, std::memory_order_relaxed);
    stats.protectOps.store(0, std::memory_order_relaxed);
    stats.flexibleOps.store(0, std::memory_order_relaxed);
    stats.typeProtectOps.store(0, std::memory_order_relaxed);
    stats.omittedDetailCalls.store(0, std::memory_order_relaxed);
}

inline std::string BatchMapSummaryText(const char* label, uint64_t callNumber) {
    const auto& stats = BatchMapStatsState();
    char line[512]{};
    std::snprintf(line, sizeof(line),
        "summary=%s call=%llu total_calls=%llu entries=%llu processed=%llu "
        "map=%llu unmap=%llu protect=%llu flexible=%llu type_protect=%llu "
        "failed_calls=%llu detail_omitted_calls=%llu",
        label,
        static_cast<unsigned long long>(callNumber),
        static_cast<unsigned long long>(BatchMapCallCount().load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(stats.entries.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(stats.processed.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(stats.mapOps.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(stats.unmapOps.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(stats.protectOps.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(stats.flexibleOps.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(stats.typeProtectOps.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(stats.failedCalls.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(stats.omittedDetailCalls.load(std::memory_order_relaxed)));
    return line;
}

inline void TraceDirectCall(CpuContext& ctx, const char* operation,
                            const std::string& args, const std::string& result) {
    if (!DirectTraceEnabled()) return;
    static std::atomic<uint64_t> sequence{0};
    const uint64_t seq = sequence.fetch_add(1, std::memory_order_relaxed) + 1;
    uint64_t caller = 0;
    (void)ctx.TryReadUInt64(ctx[CpuRegister::Rsp], caller);
    const std::string location = ModuleLocationText(caller);
    const uint64_t thread = ctx.guestThreadId != 0
        ? ctx.guestThreadId : GuestThreadExecution::CurrentGuestThreadHandle();
    std::fprintf(stderr,
        "[DIRECT_TRACE] seq=%llu op=%s thread=%llu caller=0x%llx (%s) args={%s} result={%s}\n",
        static_cast<unsigned long long>(seq), operation,
        static_cast<unsigned long long>(thread),
        static_cast<unsigned long long>(caller), location.c_str(),
        args.c_str(), result.c_str());
    std::fflush(stderr);
}
} // namespace Detail

inline int StackCheckGuard(CpuContext& ctx) {
    HleDataSymbols* symbols = HleDataSymbols::Active();
    uint64_t address = 0;
    if (symbols && symbols->TryGetAddress(HleDataSymbols::kStackGuardNid, address)) {
        // Refresh every TLS copy so the object and the TCB canary agree even
        // when a module initializes its own guard from an imported object.
        if (!HleDataSymbols::SeedThreadTcb(ctx.Memory(), ctx.fsBase)) {
            return Detail::MemoryFault(ctx);
        }
    } else {
        address = ctx.fsBase != 0 ? ctx.fsBase + 0x800 : 0;
    }
    if (address == 0) return Detail::MemoryFault(ctx);
    ctx.SetReg(CpuRegister::Rax, address);
    return static_cast<int>(OrbisGen2Result::ORBIS_GEN2_OK);
}

inline std::string HexText(uint64_t value) {
    char text[40]{};
    std::snprintf(text, sizeof(text), "0x%llx",
        static_cast<unsigned long long>(value));
    return std::string(text);
}

inline int StackCheckFail(CpuContext& ctx) {
    const uint64_t rsp = ctx[CpuRegister::Rsp];
    uint64_t returnAddress = 0;
    uint64_t stack0 = 0, stack1 = 0, stack2 = 0;
    uint64_t tcb28 = 0, tcb800 = 0, tcb810 = 0;
    uint64_t guardObject = 0, guardAtRbx = 0, savedCanary = 0;
    const uint64_t rbp = ctx[CpuRegister::Rbp];
    const uint64_t rbx = ctx[CpuRegister::Rbx];
    const uint64_t rax = ctx[CpuRegister::Rax];
    ctx.TryReadUInt64(rbp - 0x20, savedCanary);
    if (rbx != 0) ctx.TryReadUInt64(rbx, guardAtRbx);
    ctx.TryReadUInt64(rsp, returnAddress);
    ctx.TryReadUInt64(rsp + 8, stack0);
    ctx.TryReadUInt64(rsp + 16, stack1);
    ctx.TryReadUInt64(rsp + 24, stack2);
    if (ctx.fsBase != 0) {
        ctx.TryReadUInt64(ctx.fsBase + 0x28, tcb28);
        ctx.TryReadUInt64(ctx.fsBase + 0x800, tcb800);
        ctx.TryReadUInt64(ctx.fsBase + 0x810, tcb810);
    }
    ctx.Memory().TryRead(HleDataSymbols::StackGuardObjectAddress(),
        reinterpret_cast<uint8_t*>(&guardObject), sizeof(guardObject));
    HLE::HleDiagnostics::Write(HLE::HleDiagnostic::HandlerFailure,
        "guest __stack_chk_fail stub=" + HexText(ctx.rip) +
        " caller=" + HexText(returnAddress) +
        " rsp=" + HexText(rsp) +
        " fs=" + HexText(ctx.fsBase) +
        " stack=[" + HexText(stack0) + "," + HexText(stack1) + "," +
        HexText(stack2) + "] tcb=[" + HexText(tcb28) + "," +
        HexText(tcb800) + "," + HexText(tcb810) + "] guard=" +
        HexText(guardObject) + " rax=" + HexText(rax) + " rbx=" +
        HexText(rbx) + " [rbx]=" + HexText(guardAtRbx) + " rbp=" +
        HexText(rbp) + " saved=" + HexText(savedCanary) +
        "; failing closed.", true);
    // Return a failure code; the guest initializer must observe it. We never
    // skip the trap or rewrite the failing return address.
    ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP);
    return static_cast<int>(OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP);
}

inline int Atexit(CpuContext& ctx) {
    const uint64_t function = ctx[CpuRegister::Rdi];
    if (function == 0) return Detail::Invalid(ctx);
    std::lock_guard<std::mutex> lock(Detail::CxaMutex());
    Detail::CxaDestructors().push_back({function, 0, 0});
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int CxaAtexit(CpuContext& ctx) {
    const uint64_t function = ctx[CpuRegister::Rdi];
    if (function == 0) {
        ctx.SetReg(CpuRegister::Rax, 0);
        return 0;
    }
    std::lock_guard<std::mutex> lock(Detail::CxaMutex());
    Detail::CxaDestructors().push_back(
        {function, ctx[CpuRegister::Rsi], ctx[CpuRegister::Rdx]});
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int CxaFinalize(CpuContext& ctx) {
    const uint64_t module = ctx[CpuRegister::Rdi];
    std::lock_guard<std::mutex> lock(Detail::CxaMutex());
    auto& entries = Detail::CxaDestructors();
    if (module == 0) {
        entries.clear();
    } else {
        entries.erase(std::remove_if(entries.begin(), entries.end(),
            [module](const Detail::CxaDestructor& entry) {
                return entry.module == module;
            }), entries.end());
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int Memset(CpuContext& ctx) {
    const uint64_t destination = ctx[CpuRegister::Rdi];
    const int value = static_cast<int>(ctx[CpuRegister::Rsi] & 0xFF);
    const uint64_t length = ctx[CpuRegister::Rdx];
    if (length == 0) {
        ctx.SetReg(CpuRegister::Rax, destination);
        return 0;
    }
    if (destination == 0 || !Detail::Bounded(destination, length)) {
        return Detail::Invalid(ctx);
    }
    std::vector<uint8_t> chunk(Detail::kChunk, static_cast<uint8_t>(value));
    uint64_t offset = 0;
    while (offset < length) {
        const size_t count = static_cast<size_t>(
            (std::min)(length - offset, static_cast<uint64_t>(chunk.size())));
        if (!Detail::Write(ctx, destination + offset, chunk.data(), count)) {
            return Detail::MemoryFault(ctx);
        }
        offset += count;
    }
    ctx.SetReg(CpuRegister::Rax, destination);
    return 0;
}

inline int Memcpy(CpuContext& ctx) {
    const uint64_t destination = ctx[CpuRegister::Rdi];
    const uint64_t source = ctx[CpuRegister::Rsi];
    const uint64_t length = ctx[CpuRegister::Rdx];
    if (length == 0) {
        ctx.SetReg(CpuRegister::Rax, destination);
        return 0;
    }
    if (destination == 0 || source == 0 ||
        !Detail::Bounded(destination, length) || !Detail::Bounded(source, length)) {
        return Detail::Invalid(ctx);
    }
    // A guest memcpy must still behave deterministically on overlap; using the
    // memmove path is safe and preserves both ranges.
    std::vector<uint8_t> buffer(Detail::kChunk);
    if (destination <= source || destination >= source + length) {
        uint64_t offset = 0;
        while (offset < length) {
            const size_t count = static_cast<size_t>(
                (std::min)(length - offset, static_cast<uint64_t>(buffer.size())));
            if (!Detail::Read(ctx, source + offset, buffer.data(), count) ||
                !Detail::Write(ctx, destination + offset, buffer.data(), count)) {
                return Detail::MemoryFault(ctx);
            }
            offset += count;
        }
    } else {
        uint64_t remaining = length;
        while (remaining != 0) {
            const size_t count = static_cast<size_t>(
                (std::min)(remaining, static_cast<uint64_t>(buffer.size())));
            const uint64_t offset = remaining - count;
            if (!Detail::Read(ctx, source + offset, buffer.data(), count) ||
                !Detail::Write(ctx, destination + offset, buffer.data(), count)) {
                return Detail::MemoryFault(ctx);
            }
            remaining = offset;
        }
    }
    ctx.SetReg(CpuRegister::Rax, destination);
    return 0;
}

inline int Memmove(CpuContext& ctx) {
    return Memcpy(ctx);
}

inline int Memcmp(CpuContext& ctx) {
    const uint64_t lhs = ctx[CpuRegister::Rdi];
    const uint64_t rhs = ctx[CpuRegister::Rsi];
    const uint64_t length = ctx[CpuRegister::Rdx];
    if (length == 0) {
        ctx.SetReg(CpuRegister::Rax, 0);
        return 0;
    }
    if (lhs == 0 || rhs == 0 ||
        !Detail::Bounded(lhs, length) || !Detail::Bounded(rhs, length)) {
        return Detail::Invalid(ctx);
    }
    std::vector<uint8_t> a(Detail::kChunk), b(Detail::kChunk);
    uint64_t offset = 0;
    while (offset < length) {
        const size_t count = static_cast<size_t>(
            (std::min)(length - offset, static_cast<uint64_t>(a.size())));
        if (!Detail::Read(ctx, lhs + offset, a.data(), count) ||
            !Detail::Read(ctx, rhs + offset, b.data(), count)) {
            return Detail::MemoryFault(ctx);
        }
        const int comparison = std::memcmp(a.data(), b.data(), count);
        if (comparison != 0) {
            ctx.SetReg(CpuRegister::Rax,
                static_cast<uint64_t>(static_cast<int64_t>(comparison)));
            return 0;
        }
        offset += count;
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int Memchr(CpuContext& ctx) {
    const uint64_t address = ctx[CpuRegister::Rdi];
    const uint8_t needle = static_cast<uint8_t>(ctx[CpuRegister::Rsi] & 0xFF);
    const uint64_t length = ctx[CpuRegister::Rdx];
    if (length == 0 || address == 0) {
        ctx.SetReg(CpuRegister::Rax, 0);
        return length == 0 ? 0 : static_cast<int>(
            OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }
    std::vector<uint8_t> buffer(Detail::kChunk);
    uint64_t offset = 0;
    while (offset < length) {
        const size_t count = static_cast<size_t>(
            (std::min)(length - offset, static_cast<uint64_t>(buffer.size())));
        if (!Detail::Read(ctx, address + offset, buffer.data(), count)) {
            return Detail::MemoryFault(ctx);
        }
        if (const void* found = std::memchr(buffer.data(), needle, count)) {
            const auto index = static_cast<uint64_t>(
                static_cast<const uint8_t*>(found) - buffer.data());
            ctx.SetReg(CpuRegister::Rax, address + offset + index);
            return 0;
        }
        offset += count;
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int Strlen(CpuContext& ctx) {
    const uint64_t address = ctx[CpuRegister::Rdi];
    if (address == 0) return Detail::Invalid(ctx);
    uint64_t length = 0;
    uint8_t byte = 0;
    while (length < Detail::kMaxString) {
        if (!ctx.Memory().TryRead(address + length, &byte, 1)) {
            return Detail::MemoryFault(ctx);
        }
        if (byte == 0) {
            ctx.SetReg(CpuRegister::Rax, length);
            return 0;
        }
        ++length;
    }
    return Detail::Invalid(ctx);
}

inline int Strnlen(CpuContext& ctx) {
    const uint64_t address = ctx[CpuRegister::Rdi];
    const uint64_t maximum = ctx[CpuRegister::Rsi];
    if (address == 0) return Detail::Invalid(ctx);
    uint64_t length = 0;
    uint8_t byte = 0;
    while (length < maximum) {
        if (!ctx.Memory().TryRead(address + length, &byte, 1)) {
            return Detail::MemoryFault(ctx);
        }
        if (byte == 0) break;
        ++length;
    }
    ctx.SetReg(CpuRegister::Rax, length);
    return 0;
}

inline int StrlenCore(CpuContext& ctx, uint64_t address, uint64_t& length) {
    length = 0;
    if (address == 0) return -1;
    uint8_t byte = 0;
    while (length < Detail::kMaxString) {
        if (!ctx.Memory().TryRead(address + length, &byte, 1)) return -2;
        if (byte == 0) return 0;
        ++length;
    }
    return -3;
}

inline int Strcmp(CpuContext& ctx) {
    const uint64_t lhs = ctx[CpuRegister::Rdi];
    const uint64_t rhs = ctx[CpuRegister::Rsi];
    uint64_t index = 0;
    for (; index < Detail::kMaxString; ++index) {
        uint8_t a = 0, b = 0;
        if (!ctx.Memory().TryRead(lhs + index, &a, 1) ||
            !ctx.Memory().TryRead(rhs + index, &b, 1)) {
            return Detail::MemoryFault(ctx);
        }
        if (a != b || a == 0) {
            ctx.SetReg(CpuRegister::Rax,
                static_cast<uint64_t>(static_cast<int64_t>(a) - static_cast<int64_t>(b)));
            return 0;
        }
    }
    return Detail::Invalid(ctx);
}

inline int Strncmp(CpuContext& ctx) {
    const uint64_t lhs = ctx[CpuRegister::Rdi];
    const uint64_t rhs = ctx[CpuRegister::Rsi];
    const uint64_t maximum = ctx[CpuRegister::Rdx];
    for (uint64_t index = 0; index < maximum; ++index) {
        uint8_t a = 0, b = 0;
        if (!ctx.Memory().TryRead(lhs + index, &a, 1) ||
            !ctx.Memory().TryRead(rhs + index, &b, 1)) {
            return Detail::MemoryFault(ctx);
        }
        if (a != b || a == 0) {
            ctx.SetReg(CpuRegister::Rax,
                static_cast<uint64_t>(static_cast<int64_t>(a) - static_cast<int64_t>(b)));
            return 0;
        }
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int Strcasecmp(CpuContext& ctx) {
    const uint64_t lhs = ctx[CpuRegister::Rdi];
    const uint64_t rhs = ctx[CpuRegister::Rsi];
    for (uint64_t index = 0; index < Detail::kMaxString; ++index) {
        uint8_t a = 0, b = 0;
        if (!ctx.Memory().TryRead(lhs + index, &a, 1) ||
            !ctx.Memory().TryRead(rhs + index, &b, 1)) {
            return Detail::MemoryFault(ctx);
        }
        const auto lower = [](uint8_t value) {
            return value >= 'A' && value <= 'Z' ? static_cast<uint8_t>(value + 32) : value;
        };
        const uint8_t foldedA = lower(a), foldedB = lower(b);
        if (foldedA != foldedB || a == 0) {
            ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(
                static_cast<int64_t>(foldedA) - static_cast<int64_t>(foldedB)));
            return 0;
        }
    }
    return Detail::Invalid(ctx);
}

inline int Strcpy(CpuContext& ctx) {
    const uint64_t destination = ctx[CpuRegister::Rdi];
    const uint64_t source = ctx[CpuRegister::Rsi];
    if (destination == 0 || source == 0) return Detail::Invalid(ctx);
    for (uint64_t index = 0; index < Detail::kMaxString; ++index) {
        uint8_t byte = 0;
        if (!ctx.Memory().TryRead(source + index, &byte, 1) ||
            !ctx.Memory().TryWrite(destination + index, &byte, 1)) {
            return Detail::MemoryFault(ctx);
        }
        if (byte == 0) {
            ctx.SetReg(CpuRegister::Rax, destination);
            return 0;
        }
    }
    return Detail::Invalid(ctx);
}

inline int Strncpy(CpuContext& ctx) {
    const uint64_t destination = ctx[CpuRegister::Rdi];
    const uint64_t source = ctx[CpuRegister::Rsi];
    const uint64_t maximum = ctx[CpuRegister::Rdx];
    if (destination == 0 || source == 0) return Detail::Invalid(ctx);
    uint64_t index = 0;
    for (; index < maximum; ++index) {
        uint8_t byte = 0;
        if (!ctx.Memory().TryRead(source + index, &byte, 1) ||
            !ctx.Memory().TryWrite(destination + index, &byte, 1)) {
            return Detail::MemoryFault(ctx);
        }
        if (byte == 0) break;
    }
    for (; index < maximum; ++index) {
        const uint8_t zero = 0;
        if (!ctx.Memory().TryWrite(destination + index, &zero, 1)) {
            return Detail::MemoryFault(ctx);
        }
    }
    ctx.SetReg(CpuRegister::Rax, destination);
    return 0;
}

inline int Strchr(CpuContext& ctx) {
    const uint64_t address = ctx[CpuRegister::Rdi];
    const uint8_t needle = static_cast<uint8_t>(ctx[CpuRegister::Rsi] & 0xFF);
    if (address == 0) return Detail::Invalid(ctx);
    for (uint64_t index = 0; index < Detail::kMaxString; ++index) {
        uint8_t byte = 0;
        if (!ctx.Memory().TryRead(address + index, &byte, 1)) {
            return Detail::MemoryFault(ctx);
        }
        if (byte == needle) {
            ctx.SetReg(CpuRegister::Rax, address + index);
            return 0;
        }
        if (byte == 0) break;
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int Strrchr(CpuContext& ctx) {
    const uint64_t address = ctx[CpuRegister::Rdi];
    const uint8_t needle = static_cast<uint8_t>(ctx[CpuRegister::Rsi] & 0xFF);
    if (address == 0) return Detail::Invalid(ctx);
    uint64_t found = 0;
    for (uint64_t index = 0; index < Detail::kMaxString; ++index) {
        uint8_t byte = 0;
        if (!ctx.Memory().TryRead(address + index, &byte, 1)) {
            return Detail::MemoryFault(ctx);
        }
        if (byte == needle) found = address + index;
        if (byte == 0) break;
    }
    ctx.SetReg(CpuRegister::Rax, found);
    return 0;
}

inline int Strstr(CpuContext& ctx) {
    const uint64_t haystack = ctx[CpuRegister::Rdi];
    const uint64_t needle = ctx[CpuRegister::Rsi];
    uint64_t needleLength = 0;
    const int needleStatus = StrlenCore(ctx, needle, needleLength);
    if (needleStatus == -1) return Detail::Invalid(ctx);
    if (needleStatus == -2) return Detail::MemoryFault(ctx);
    if (needleStatus != 0) return Detail::Invalid(ctx);
    uint64_t haystackLength = 0;
    const int haystackStatus = StrlenCore(ctx, haystack, haystackLength);
    if (haystackStatus == -1) return Detail::Invalid(ctx);
    if (haystackStatus == -2) return Detail::MemoryFault(ctx);
    if (haystackStatus != 0) return Detail::Invalid(ctx);
    if (needleLength == 0) {
        ctx.SetReg(CpuRegister::Rax, haystack);
        return 0;
    }
    if (needleLength > haystackLength) {
        ctx.SetReg(CpuRegister::Rax, 0);
        return 0;
    }
    for (uint64_t offset = 0; offset + needleLength <= haystackLength; ++offset) {
        bool match = true;
        for (uint64_t index = 0; index < needleLength; ++index) {
            uint8_t a = 0, b = 0;
            if (!ctx.Memory().TryRead(haystack + offset + index, &a, 1) ||
                !ctx.Memory().TryRead(needle + index, &b, 1)) {
                return Detail::MemoryFault(ctx);
            }
            if (a != b) { match = false; break; }
        }
        if (match) {
            ctx.SetReg(CpuRegister::Rax, haystack + offset);
            return 0;
        }
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int Strncat(CpuContext& ctx) {
    const uint64_t destination = ctx[CpuRegister::Rdi];
    const uint64_t source = ctx[CpuRegister::Rsi];
    const uint64_t maximum = ctx[CpuRegister::Rdx];
    uint64_t destinationLength = 0;
    const int status = StrlenCore(ctx, destination, destinationLength);
    if (status == -1) return Detail::Invalid(ctx);
    if (status == -2) return Detail::MemoryFault(ctx);
    if (status != 0) return Detail::Invalid(ctx);
    for (uint64_t index = 0; index < maximum; ++index) {
        uint8_t byte = 0;
        if (!ctx.Memory().TryRead(source + index, &byte, 1) ||
            !ctx.Memory().TryWrite(destination + destinationLength + index, &byte, 1)) {
            return Detail::MemoryFault(ctx);
        }
        if (byte == 0) {
            ctx.SetReg(CpuRegister::Rax, destination);
            return 0;
        }
    }
    const uint8_t zero = 0;
    if (!ctx.Memory().TryWrite(destination + destinationLength + maximum, &zero, 1)) {
        return Detail::MemoryFault(ctx);
    }
    ctx.SetReg(CpuRegister::Rax, destination);
    return 0;
}

inline int Strcat(CpuContext& ctx) {
    const uint64_t destination = ctx[CpuRegister::Rdi];
    const uint64_t source = ctx[CpuRegister::Rsi];
    uint64_t destinationLength = 0;
    const int status = StrlenCore(ctx, destination, destinationLength);
    if (status == -1) return Detail::Invalid(ctx);
    if (status == -2) return Detail::MemoryFault(ctx);
    if (status != 0) return Detail::Invalid(ctx);
    for (uint64_t index = 0; index < Detail::kMaxString; ++index) {
        uint8_t byte = 0;
        if (!ctx.Memory().TryRead(source + index, &byte, 1) ||
            !ctx.Memory().TryWrite(destination + destinationLength + index, &byte, 1)) {
            return Detail::MemoryFault(ctx);
        }
        if (byte == 0) {
            ctx.SetReg(CpuRegister::Rax, destination);
            return 0;
        }
    }
    return Detail::Invalid(ctx);
}

namespace Detail {

// Guest-side libc heap. SharpEmu can hand out host pointers because its guest
// executes natively; LayraPS5 must keep every pointer inside mapped guest
// memory. A dedicated 2 GiB arena is mapped in chunks on demand and managed
// with a host-side first-fit allocator. The arena is far away from the image,
// stacks and the HLE data page so a guest allocation can never shadow a load
// segment or executable mapping.
struct LibcHeap {
    static constexpr uint64_t kBase = 0x0000700000000000ULL;
    static constexpr uint64_t kChunk = 16ULL * 1024ULL * 1024ULL;
    static constexpr uint64_t kLimit = 2ULL * 1024ULL * 1024ULL * 1024ULL;

    std::mutex mutex;
    Core::Memory::IVirtualMemory* memory = nullptr;
    uint64_t mapped = 0;
    uint64_t highWater = 0;
    std::map<uint64_t, uint64_t> freeBlocks;
    std::map<uint64_t, uint64_t> allocations;

    void Reset(Core::Memory::IVirtualMemory& newMemory) {
        memory = &newMemory;
        mapped = 0;
        highWater = 0;
        freeBlocks.clear();
        allocations.clear();
    }

    bool Ensure(uint64_t end, std::string& error) {
        if (end > kLimit) {
            error = "libc heap limit exceeded";
            return false;
        }
        while (mapped < end) {
            const uint64_t chunk = (std::min)(kChunk, end - mapped);
            try {
                memory->Map(kBase + mapped, chunk, 0, nullptr, 0,
                    Core::Loader::ProgramHeaderFlags::Read |
                    Core::Loader::ProgramHeaderFlags::Write);
            } catch (const std::exception& exception) {
                error = std::string("libc heap mapping failed: ") + exception.what();
                mapped = 0;
                return false;
            }
            mapped += chunk;
        }
        return true;
    }

    uint64_t Allocate(CpuContext& ctx, uint64_t size, uint64_t alignment) {
        if (alignment < 16) alignment = 16;
        if (alignment > 0x10000 || (alignment & (alignment - 1)) != 0) return 0;
        if (size == 0) size = 1;
        if (size > kLimit) return 0;
        std::lock_guard<std::mutex> lock(mutex);
        if (memory != &ctx.Memory()) Reset(ctx.Memory());

        for (auto block = freeBlocks.begin(); block != freeBlocks.end(); ++block) {
            const uint64_t blockStart = block->first;
            const uint64_t blockSize = block->second;
            const uint64_t aligned = (blockStart + alignment - 1) & ~(alignment - 1);
            if (aligned < blockStart || aligned - blockStart > blockSize) continue;
            const uint64_t leading = aligned - blockStart;
            if (blockSize - leading < size) continue;

            const uint64_t trailing = blockSize - leading - size;
            freeBlocks.erase(block);
            if (leading != 0) freeBlocks.emplace(blockStart, leading);
            if (trailing != 0) freeBlocks.emplace(aligned + size, trailing);
            allocations.emplace(aligned, size);
            return kBase + aligned;
        }

        const uint64_t aligned = (highWater + alignment - 1) & ~(alignment - 1);
        if (aligned < highWater || aligned > kLimit || size > kLimit - aligned) {
            return 0;
        }
        std::string error;
        if (!Ensure(aligned + size, error)) {
            HLE::HleDiagnostics::Write(HLE::HleDiagnostic::HandlerFailure,
                "libc malloc size=" + HexText(size) + " alignment=" +
                HexText(alignment) + " failed: " + error, true);
            return 0;
        }
        allocations.emplace(aligned, size);
        highWater = aligned + size;
        return kBase + aligned;
    }

    bool Release(CpuContext& ctx, uint64_t address) {
        if (address == 0) return true;
        std::lock_guard<std::mutex> lock(mutex);
        if (memory != &ctx.Memory()) Reset(ctx.Memory());
        if (address < kBase) return false;
        const uint64_t offset = address - kBase;
        const auto allocation = allocations.find(offset);
        if (allocation == allocations.end()) return false;
        const uint64_t size = allocation->second;
        allocations.erase(allocation);
        auto next = freeBlocks.emplace(offset, size).first;
        if (next != freeBlocks.begin()) {
            auto previous = std::prev(next);
            if (previous->first + previous->second == next->first) {
                previous->second += next->second;
                freeBlocks.erase(next);
                next = previous;
            }
        }
        auto after = std::next(next);
        if (after != freeBlocks.end() && next->first + next->second == after->first) {
            next->second += after->second;
            freeBlocks.erase(after);
        }
        return true;
    }

    bool TryGetSize(CpuContext& ctx, uint64_t address, uint64_t& size) {
        std::lock_guard<std::mutex> lock(mutex);
        if (memory != &ctx.Memory()) Reset(ctx.Memory());
        if (address < kBase) return false;
        const auto allocation = allocations.find(address - kBase);
        if (allocation == allocations.end()) return false;
        size = allocation->second;
        return true;
    }
};

inline LibcHeap& Heap() {
    static LibcHeap heap;
    return heap;
}

inline bool ZeroGuest(CpuContext& ctx, uint64_t address, uint64_t size) {
    std::vector<uint8_t> zeros(static_cast<size_t>((std::min)(size, kChunk)));
    uint64_t offset = 0;
    while (offset < size) {
        const size_t count = static_cast<size_t>((std::min)(
            size - offset, static_cast<uint64_t>(zeros.size())));
        if (!Write(ctx, address + offset, zeros.data(), count)) return false;
        offset += count;
    }
    return true;
}

} // namespace Detail

inline int Malloc(CpuContext& ctx) {
    const uint64_t address = Detail::Heap().Allocate(
        ctx, ctx[CpuRegister::Rdi], 16);
    ctx.SetReg(CpuRegister::Rax, address);
    return 0;
}

inline int Free(CpuContext& ctx) {
    Detail::Heap().Release(ctx, ctx[CpuRegister::Rdi]);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int Calloc(CpuContext& ctx) {
    const uint64_t count = ctx[CpuRegister::Rdi];
    const uint64_t size = ctx[CpuRegister::Rsi];
    if (count != 0 && size > std::numeric_limits<uint64_t>::max() / count) {
        ctx.SetReg(CpuRegister::Rax, 0);
        return static_cast<int>(OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }
    const uint64_t total = count * size;
    const uint64_t address = Detail::Heap().Allocate(ctx, total, 16);
    if (address != 0 && !Detail::ZeroGuest(ctx, address, total)) {
        Detail::Heap().Release(ctx, address);
        return Detail::MemoryFault(ctx);
    }
    ctx.SetReg(CpuRegister::Rax, address);
    return 0;
}

inline int Realloc(CpuContext& ctx) {
    const uint64_t oldAddress = ctx[CpuRegister::Rdi];
    const uint64_t requested = ctx[CpuRegister::Rsi];
    if (oldAddress == 0) {
        ctx.SetReg(CpuRegister::Rdi, requested);
        return Malloc(ctx);
    }
    if (requested == 0) {
        Detail::Heap().Release(ctx, oldAddress);
        ctx.SetReg(CpuRegister::Rax, 0);
        return 0;
    }
    uint64_t oldSize = 0;
    if (!Detail::Heap().TryGetSize(ctx, oldAddress, oldSize)) {
        ctx.SetReg(CpuRegister::Rax, 0);
        return 0;
    }
    const uint64_t newAddress = Detail::Heap().Allocate(ctx, requested, 16);
    if (newAddress == 0) {
        ctx.SetReg(CpuRegister::Rax, 0);
        return 0;
    }
    std::vector<uint8_t> buffer(static_cast<size_t>((std::min)(
        (std::min)(oldSize, requested), static_cast<uint64_t>(Detail::kChunk))));
    uint64_t copied = 0;
    const uint64_t copySize = (std::min)(oldSize, requested);
    while (copied < copySize) {
        const size_t count = static_cast<size_t>((std::min)(
            copySize - copied, static_cast<uint64_t>(buffer.size())));
        if (!Detail::Read(ctx, oldAddress + copied, buffer.data(), count) ||
            !Detail::Write(ctx, newAddress + copied, buffer.data(), count)) {
            Detail::Heap().Release(ctx, newAddress);
            return Detail::MemoryFault(ctx);
        }
        copied += count;
    }
    Detail::Heap().Release(ctx, oldAddress);
    ctx.SetReg(CpuRegister::Rax, newAddress);
    return 0;
}

inline int Memalign(CpuContext& ctx) {
    const uint64_t alignment = ctx[CpuRegister::Rdi];
    const uint64_t size = ctx[CpuRegister::Rsi];
    const uint64_t address = Detail::Heap().Allocate(ctx, size, alignment);
    ctx.SetReg(CpuRegister::Rax, address);
    return address == 0 ? static_cast<int>(
        OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT) : 0;
}

inline int AlignedAlloc(CpuContext& ctx) {
    return Memalign(ctx);
}

inline int PosixMemalign(CpuContext& ctx) {
    const uint64_t pointerAddress = ctx[CpuRegister::Rdi];
    const uint64_t alignment = ctx[CpuRegister::Rsi];
    const uint64_t size = ctx[CpuRegister::Rdx];
    if (pointerAddress == 0) return Detail::Invalid(ctx);
    const uint64_t address = Detail::Heap().Allocate(ctx, size, alignment);
    if (address == 0) {
        ctx.SetReg(CpuRegister::Rax, 22); // EINVAL
        return 0;
    }
    if (!Detail::Write(ctx, pointerAddress, &address, sizeof(address))) {
        Detail::Heap().Release(ctx, address);
        return Detail::MemoryFault(ctx);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

namespace Detail {
struct DinkumwareMutex {
    std::recursive_mutex native;
    int32_t type = 0;
};

inline std::mutex& MtxTableMutex() {
    static std::mutex value;
    return value;
}
inline std::map<uint64_t, std::unique_ptr<DinkumwareMutex>>& MtxTable() {
    static std::map<uint64_t, std::unique_ptr<DinkumwareMutex>> value;
    return value;
}
inline uint64_t& NextMtxId() {
    static uint64_t value = 1;
    return value;
}

inline DinkumwareMutex* FindMtx(uint64_t id) {
    std::lock_guard<std::mutex> lock(MtxTableMutex());
    const auto found = MtxTable().find(id);
    return found == MtxTable().end() ? nullptr : found->second.get();
}
} // namespace Detail

inline int MtxInit(CpuContext& ctx) {
    const uint64_t handle = ctx[CpuRegister::Rdi];
    if (handle == 0) return Detail::Invalid(ctx);
    auto state = std::make_unique<Detail::DinkumwareMutex>();
    state->type = static_cast<int32_t>(ctx[CpuRegister::Rsi]);
    uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(Detail::MtxTableMutex());
        id = Detail::NextMtxId()++;
        Detail::MtxTable()[id] = std::move(state);
    }
    if (!Detail::Write(ctx, handle, &id, sizeof(id))) {
        std::lock_guard<std::mutex> lock(Detail::MtxTableMutex());
        Detail::MtxTable().erase(id);
        return Detail::MemoryFault(ctx);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int MtxLock(CpuContext& ctx) {
    const uint64_t handle = ctx[CpuRegister::Rdi];
    if (handle == 0) return Detail::Invalid(ctx);
    uint64_t id = 0;
    if (!Detail::Read(ctx, handle, &id, sizeof(id))) return Detail::MemoryFault(ctx);
    Detail::DinkumwareMutex* state = Detail::FindMtx(id);
    if (state == nullptr) return Detail::Invalid(ctx);
    // A recursive_mutex::lock() cannot be interrupted, so a shutdown that
    // races a blocked guest thread would never join it. Poll instead and
    // report cancellation through the C11 error path.
    while (!state->native.try_lock()) {
        if (ctx.IsCancellationRequested()) {
            ctx.SetReg(CpuRegister::Rax, 0);
            return static_cast<int>(OrbisGen2Result::ORBIS_GEN2_ERROR_TRY_AGAIN);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int MtxUnlock(CpuContext& ctx) {
    const uint64_t handle = ctx[CpuRegister::Rdi];
    if (handle == 0) return Detail::Invalid(ctx);
    uint64_t id = 0;
    if (!Detail::Read(ctx, handle, &id, sizeof(id))) return Detail::MemoryFault(ctx);
    if (Detail::DinkumwareMutex* state = Detail::FindMtx(id)) state->native.unlock();
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int MtxDestroy(CpuContext& ctx) {
    const uint64_t handle = ctx[CpuRegister::Rdi];
    if (handle == 0) return Detail::Invalid(ctx);
    uint64_t id = 0;
    if (!Detail::Read(ctx, handle, &id, sizeof(id))) return Detail::MemoryFault(ctx);
    {
        std::lock_guard<std::mutex> lock(Detail::MtxTableMutex());
        Detail::MtxTable().erase(id);
    }
    const uint64_t zero = 0;
    if (!Detail::Write(ctx, handle, &zero, sizeof(zero))) return Detail::MemoryFault(ctx);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

namespace Detail {
struct DinkumwareCondition {
    std::condition_variable native;
    std::mutex gate;
    std::atomic<uint64_t> signals{0};
    std::atomic<uint64_t> broadcasts{0};
};

inline std::mutex& CndTableMutex() {
    static std::mutex value;
    return value;
}
inline std::map<uint64_t, std::unique_ptr<DinkumwareCondition>>& CndTable() {
    static std::map<uint64_t, std::unique_ptr<DinkumwareCondition>> value;
    return value;
}
inline uint64_t& NextCndId() {
    static uint64_t value = 1;
    return value;
}

inline DinkumwareCondition* FindCnd(uint64_t id) {
    std::lock_guard<std::mutex> lock(CndTableMutex());
    const auto found = CndTable().find(id);
    return found == CndTable().end() ? nullptr : found->second.get();
}
} // namespace Detail

inline int CndInit(CpuContext& ctx) {
    const uint64_t handle = ctx[CpuRegister::Rdi];
    if (handle == 0) return Detail::Invalid(ctx);
    auto state = std::make_unique<Detail::DinkumwareCondition>();
    uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(Detail::CndTableMutex());
        id = Detail::NextCndId()++;
        Detail::CndTable()[id] = std::move(state);
    }
    if (!Detail::Write(ctx, handle, &id, sizeof(id))) {
        std::lock_guard<std::mutex> lock(Detail::CndTableMutex());
        Detail::CndTable().erase(id);
        return Detail::MemoryFault(ctx);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int CndSignal(CpuContext& ctx) {
    const uint64_t handle = ctx[CpuRegister::Rdi];
    if (handle == 0) return Detail::Invalid(ctx);
    uint64_t id = 0;
    if (!Detail::Read(ctx, handle, &id, sizeof(id))) return Detail::MemoryFault(ctx);
    Detail::DinkumwareCondition* state = Detail::FindCnd(id);
    if (state == nullptr) return Detail::Invalid(ctx);
    {
        std::lock_guard<std::mutex> lock(state->gate);
        state->signals.fetch_add(1, std::memory_order_release);
    }
    state->native.notify_one();
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int CndBroadcast(CpuContext& ctx) {
    const uint64_t handle = ctx[CpuRegister::Rdi];
    if (handle == 0) return Detail::Invalid(ctx);
    uint64_t id = 0;
    if (!Detail::Read(ctx, handle, &id, sizeof(id))) return Detail::MemoryFault(ctx);
    Detail::DinkumwareCondition* state = Detail::FindCnd(id);
    if (state == nullptr) return Detail::Invalid(ctx);
    {
        std::lock_guard<std::mutex> lock(state->gate);
        state->broadcasts.fetch_add(1, std::memory_order_release);
    }
    state->native.notify_all();
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int CndWait(CpuContext& ctx) {
    const uint64_t conditionHandle = ctx[CpuRegister::Rdi];
    const uint64_t mutexHandle = ctx[CpuRegister::Rsi];
    if (conditionHandle == 0 || mutexHandle == 0) return Detail::Invalid(ctx);
    uint64_t conditionId = 0, mutexId = 0;
    if (!Detail::Read(ctx, conditionHandle, &conditionId, sizeof(conditionId)) ||
        !Detail::Read(ctx, mutexHandle, &mutexId, sizeof(mutexId))) {
        return Detail::MemoryFault(ctx);
    }
    Detail::DinkumwareCondition* condition = Detail::FindCnd(conditionId);
    Detail::DinkumwareMutex* mutex = Detail::FindMtx(mutexId);
    if (condition == nullptr || mutex == nullptr) return Detail::Invalid(ctx);
    const uint64_t startSignals = condition->signals.load(std::memory_order_acquire);
    const uint64_t startBroadcasts = condition->broadcasts.load(std::memory_order_acquire);
    // C11 _Cnd_wait must release the caller's mutex while it waits and return
    // with it locked. A separate gate mutex avoids condition_variable_any's
    // recursive-lock ownership ambiguity.
    mutex->native.unlock();
    {
        std::unique_lock<std::mutex> lock(condition->gate);
        while (condition->signals.load(std::memory_order_acquire) == startSignals &&
               condition->broadcasts.load(std::memory_order_acquire) == startBroadcasts) {
            if (ctx.IsCancellationRequested()) {
                lock.unlock();
                mutex->native.lock();
                ctx.SetReg(CpuRegister::Rax, 0);
                return static_cast<int>(OrbisGen2Result::ORBIS_GEN2_ERROR_TRY_AGAIN);
            }
            condition->native.wait_for(lock, std::chrono::milliseconds(2));
        }
    }
    mutex->native.lock();
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int CndDestroy(CpuContext& ctx) {
    const uint64_t handle = ctx[CpuRegister::Rdi];
    if (handle == 0) return Detail::Invalid(ctx);
    uint64_t id = 0;
    if (!Detail::Read(ctx, handle, &id, sizeof(id))) return Detail::MemoryFault(ctx);
    {
        std::lock_guard<std::mutex> lock(Detail::CndTableMutex());
        Detail::CndTable().erase(id);
    }
    const uint64_t zero = 0;
    if (!Detail::Write(ctx, handle, &zero, sizeof(zero))) return Detail::MemoryFault(ctx);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline uint64_t CurrentThreadId(CpuContext& ctx) {
    if (ctx.guestThreadId != 0) return ctx.guestThreadId;
    return static_cast<uint64_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
}

inline int ThrdId(CpuContext& ctx) {
    ctx.SetReg(CpuRegister::Rax, static_cast<uint32_t>(CurrentThreadId(ctx)));
    return 0;
}

inline int ThrdCurrent(CpuContext& ctx) {
    // The guest thread handle is the scheduler's opaque identity. It is a
    // guest-side value, not a host pointer, and is never dereferenced here.
    ctx.SetReg(CpuRegister::Rax, CurrentThreadId(ctx));
    return 0;
}

inline int ThrdYield(CpuContext& ctx) {
    std::this_thread::yield();
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int ThrdEqual(CpuContext& ctx) {
    const uint64_t left = ctx[CpuRegister::Rdi];
    const uint64_t right = ctx[CpuRegister::Rsi];
    ctx.SetReg(CpuRegister::Rax, left == right ? 1 : 0);
    return 0;
}

inline int CxaThreadAtexit(CpuContext& ctx) {
    // The scheduler cannot yet re-enter guest code from its host worker at
    // thread exit, so reporting success without running the destructor would
    // be a placeholder. Fail explicitly and keep the entry visible to the
    // guest; the caller must treat registration as unsupported.
    ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_IMPLEMENTED);
    return static_cast<int>(OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_IMPLEMENTED);
}

inline bool ReadBoundedCString(CpuContext& ctx, uint64_t address, std::string& out) {
    out.clear();
    if (address == 0) return false;
    for (uint64_t index = 0; index < Detail::kMaxString; ++index) {
        uint8_t byte = 0;
        if (!ctx.Memory().TryRead(address + index, &byte, 1)) return false;
        if (byte == 0) return true;
        out.push_back(static_cast<char>(byte));
    }
    return false;
}

inline int Strcspn(CpuContext& ctx) {
    const uint64_t stringAddress = ctx[CpuRegister::Rdi];
    const uint64_t rejectAddress = ctx[CpuRegister::Rsi];
    std::string string, reject;
    if (!ReadBoundedCString(ctx, stringAddress, string)) return Detail::MemoryFault(ctx);
    if (!ReadBoundedCString(ctx, rejectAddress, reject)) return Detail::MemoryFault(ctx);
    size_t length = 0;
    for (; length < string.size(); ++length) {
        if (reject.find(string[length]) != std::string::npos) break;
    }
    ctx.SetReg(CpuRegister::Rax, length);
    return 0;
}

inline int Time(CpuContext& ctx) {
    const uint64_t outAddress = ctx[CpuRegister::Rdi];
    const std::time_t now = std::time(nullptr);
    if (outAddress != 0) {
        const int64_t value = static_cast<int64_t>(now);
        if (!Detail::Write(ctx, outAddress, &value, sizeof(value))) {
            return Detail::MemoryFault(ctx);
        }
    }
    ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(now));
    return 0;
}

inline int ClockGettime(CpuContext& ctx) {
    const uint32_t clockId = static_cast<uint32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t outAddress = ctx[CpuRegister::Rsi];
    const auto fail = [&](int error) {
        Detail::SetPosixErrno(ctx, error);
        ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(-1));
        return -1;
    };
    if (outAddress == 0 || outAddress > std::numeric_limits<uint64_t>::max() - 16) {
        return fail(EFAULT);
    }
    bool realtime = false;
    bool monotonic = false;
    switch (clockId) {
    case 0:  // ORBIS_CLOCK_REALTIME
    case 9:  // ORBIS_CLOCK_REALTIME_PRECISE
    case 10: // ORBIS_CLOCK_REALTIME_FAST
    case 13: // ORBIS_CLOCK_SECOND
        realtime = true;
        break;
    case 4:  // ORBIS_CLOCK_MONOTONIC
    case 5:  // ORBIS_CLOCK_UPTIME
    case 6:
    case 7:  // ORBIS_CLOCK_UPTIME_PRECISE
    case 8:  // ORBIS_CLOCK_UPTIME_FAST
    case 11: // ORBIS_CLOCK_MONOTONIC_PRECISE
    case 12: // ORBIS_CLOCK_MONOTONIC_FAST
        monotonic = true;
        break;
    default:
        return fail(EINVAL);
    }
    int64_t seconds = 0;
    int64_t nanoseconds = 0;
    if (realtime) {
        const auto elapsed = std::chrono::system_clock::now().time_since_epoch();
        const auto whole = std::chrono::duration_cast<std::chrono::seconds>(elapsed);
        seconds = static_cast<int64_t>(whole.count());
        nanoseconds = static_cast<int64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed - whole).count());
    } else {
        const auto elapsed = std::chrono::steady_clock::now().time_since_epoch();
        const auto whole = std::chrono::duration_cast<std::chrono::seconds>(elapsed);
        seconds = static_cast<int64_t>(whole.count());
        nanoseconds = static_cast<int64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed - whole).count());
    }
    struct GuestTimespec {
        int64_t tv_sec;
        int64_t tv_nsec;
    };
    const GuestTimespec value{seconds, nanoseconds};
    if (!Detail::Write(ctx, outAddress, &value, sizeof(value))) {
        return fail(EFAULT);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int Srand(CpuContext& ctx) {
    static std::mutex mutex;
    static std::mt19937 generator;
    const uint32_t seed = static_cast<uint32_t>(ctx[CpuRegister::Rdi]);
    std::lock_guard<std::mutex> lock(mutex);
    generator.seed(seed);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int GetProcessTimeCounter(CpuContext& ctx) {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const uint64_t ticks = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
    ctx.SetReg(CpuRegister::Rax, ticks);
    return 0;
}

inline int GetProcessTimeCounterFrequency(CpuContext& ctx) {
    ctx.SetReg(CpuRegister::Rax, 1000000000ull);
    return 0;
}

/// sceKernelGetProcessTime returns process time in microseconds. Layra's
/// process time counter runs on steady_clock nanoseconds, so divide by 1000.
inline int GetProcessTime(CpuContext& ctx) {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const uint64_t micros = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(now).count());
    ctx.SetReg(CpuRegister::Rax, micros);
    return 0;
}

inline int Bcmp(CpuContext& ctx) {
    const uint64_t left = ctx[CpuRegister::Rdi];
    const uint64_t right = ctx[CpuRegister::Rsi];
    const uint64_t length = ctx[CpuRegister::Rdx];
    if (length > (1ULL << 26)) return Detail::Invalid(ctx);
    std::vector<uint8_t> a(static_cast<size_t>(length));
    std::vector<uint8_t> b(static_cast<size_t>(length));
    if (length != 0 &&
        (!Detail::Read(ctx, left, a.data(), a.size()) ||
         !Detail::Read(ctx, right, b.data(), b.size()))) {
        return Detail::MemoryFault(ctx);
    }
    int result = 0;
    for (size_t index = 0; index < a.size(); ++index) {
        if (a[index] != b[index]) {
            result = a[index] < b[index] ? -1 : 1;
            break;
        }
    }
    ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(static_cast<int64_t>(result)));
    return 0;
}

// There is no guest FILE table behind libc's FILE* until an opener succeeds.
// A failed open returns null, so fgetc on it reports EOF exactly as the CRT
// does; it must not return a service error that a byte loop reads as data.
inline int Fgetc(CpuContext& ctx) {
    (void)ctx;
    ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(-1));
    return 0;
}

inline int Fiopen(CpuContext& ctx) {
    (void)ctx;
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int SysLock(CpuContext& ctx) {
    (void)ctx;
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int XtimeGetTicks(CpuContext& ctx) {
    const auto now = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(now));
    return 0;
}

inline int ThrowCError(CpuContext& ctx) {
    (void)ctx;
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int OperatorNew(CpuContext& ctx) { return Malloc(ctx); }
inline int OperatorDelete(CpuContext& ctx) { return Free(ctx); }

inline std::mutex& GuardOwnerMutex() {
    static std::mutex value;
    return value;
}

inline std::unordered_map<uint64_t, std::thread::id>& GuardOwners() {
    static std::unordered_map<uint64_t, std::thread::id> value;
    return value;
}

inline int CxaGuardAcquire(CpuContext& ctx) {
    // libc++ guard words use 0x100 while the constructor runs and 1 once it is
    // complete. Writing 1 during construction makes the inline fast path skip
    // the constructor and use an uninitialized global. A pending word owned by
    // another thread must wait, not report completion; only the owning thread
    // may re-enter without deadlocking.
    constexpr uint64_t kGuardComplete = 1;
    constexpr uint64_t kGuardPending = 0x100;
    constexpr uint64_t kGuardStateMask = 0xFFFF;
    const uint64_t guard = ctx[CpuRegister::Rdi];
    if (guard == 0) return Detail::Invalid(ctx);
    uint64_t state = 0;
    if (!Detail::Read(ctx, guard, &state, sizeof(state))) return Detail::MemoryFault(ctx);
    const std::thread::id current = std::this_thread::get_id();
    for (;;) {
        std::unique_lock<std::mutex> lock(GuardOwnerMutex());
        // Read and claim under the owner lock so two threads cannot both
        // observe zero and run the same constructor.
        if (!Detail::Read(ctx, guard, &state, sizeof(state))) {
            return Detail::MemoryFault(ctx);
        }
        const uint64_t low = state & kGuardStateMask;
        if (low == kGuardComplete) {
            ctx.SetReg(CpuRegister::Rax, 0);
            return 0;
        }
        if (low == kGuardPending) {
            const auto found = GuardOwners().find(guard);
            if (found != GuardOwners().end()) {
                if (found->second == current) {
                    ctx.SetReg(CpuRegister::Rax, 0);
                    return 0;
                }
                // Another thread is constructing. Yield and re-check instead of
                // reporting a fabricated completion for an uninitialized object.
                lock.unlock();
                std::this_thread::yield();
                continue;
            }
        }
        state = kGuardPending;
        if (!Detail::Write(ctx, guard, &state, sizeof(state))) return Detail::MemoryFault(ctx);
        GuardOwners()[guard] = current;
        ctx.SetReg(CpuRegister::Rax, 1);
        return 0;
    }
}

inline int CxaGuardRelease(CpuContext& ctx) {
    const uint64_t guard = ctx[CpuRegister::Rdi];
    if (guard == 0) return Detail::Invalid(ctx);
    // Keep the state transition and owner removal under the same lock so a
    // waiter cannot observe the new state between them.
    std::lock_guard<std::mutex> lock(GuardOwnerMutex());
    const uint64_t state = 1;
    if (!Detail::Write(ctx, guard, &state, sizeof(state))) return Detail::MemoryFault(ctx);
    GuardOwners().erase(guard);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int CxaGuardAbort(CpuContext& ctx) {
    const uint64_t guard = ctx[CpuRegister::Rdi];
    if (guard == 0) return Detail::Invalid(ctx);
    // The abort's zero write and owner removal are one transition. Otherwise a
    // waiter could claim the guard after the zero write and have its ownership
    // erased by this abort.
    std::lock_guard<std::mutex> lock(GuardOwnerMutex());
    const uint64_t state = 0;
    if (!Detail::Write(ctx, guard, &state, sizeof(state))) return Detail::MemoryFault(ctx);
    GuardOwners().erase(guard);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

constexpr int32_t kNetCtlErrorInvalidAddress = static_cast<int32_t>(0x80412107u);
constexpr int32_t kNetCtlErrorCallbackMax = static_cast<int32_t>(0x80412103u);
constexpr int32_t kNpErrorInvalidArgument = static_cast<int32_t>(0x80550003u);
constexpr int32_t kNpErrorSignedOut = static_cast<int32_t>(0x80550006u);
constexpr int32_t kNpErrorInvalidSize = static_cast<int32_t>(0x80550011u);
constexpr int32_t kNetErrorBadFileDescriptor = static_cast<int32_t>(0x80410109u);
constexpr int32_t kNetErrorFault = static_cast<int32_t>(0x8041010Eu);
constexpr int32_t kNetErrorInvalidArgument = static_cast<int32_t>(0x80410116u);
constexpr int32_t kSslErrorOutOfSize = static_cast<int32_t>(0x8095F008u);
constexpr int32_t kHttpErrorInvalidId = static_cast<int32_t>(0x80431100u);
constexpr int32_t kHttpErrorInvalidValue = static_cast<int32_t>(0x804311FEu);
constexpr int32_t kHttp2ErrorInvalidValue = static_cast<int32_t>(0x817B11FEu);
constexpr int32_t kNpWebApi2ErrorInvalidArgument = static_cast<int32_t>(0x80553402u);
constexpr int32_t kUserServiceErrorInvalidArgument = static_cast<int32_t>(0x80960005u);
constexpr int32_t kNpEntitlementErrorParameter = static_cast<int32_t>(0x817D0002u);
constexpr int32_t kSystemServiceErrorParameter = static_cast<int32_t>(0x80A10003u);
constexpr int32_t kSystemServiceErrorNoEvent = static_cast<int32_t>(0x80A10004u);
constexpr int32_t kSystemServiceEventEntitlementUpdate = 0x10000003;
constexpr size_t kSystemServiceEventSize = 4 + 8192;
constexpr int kNetCtlCallbackMax = 8;

struct NetCtlCallbackRecord {
    uint64_t function = 0;
    uint64_t argument = 0;
};

inline std::mutex& NetCtlCallbackMutex() {
    static std::mutex value;
    return value;
}

inline NetCtlCallbackRecord* NetCtlCallbacks() {
    static NetCtlCallbackRecord value[kNetCtlCallbackMax]{};
    return value;
}

inline int SaveDataInitialize3(CpuContext& ctx) {
    // Kyty and SharpEmu accept a null or non-null init pointer and return 0.
    (void)ctx[CpuRegister::Rdi];
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int KernelAioInitializeParam(CpuContext& ctx) {
    // SharpEmu KernelRuntimeCompatExports.cs: zero the 0x3C-byte init block.
    // KytyPS5 KernelAioInitializeParam is a logging no-op returning void.
    constexpr size_t kAioInitializeParamSize = 0x3C;
    const uint64_t paramAddress = ctx[CpuRegister::Rdi];
    if (paramAddress == 0)
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    uint8_t zero[kAioInitializeParamSize]{};
    if (!Detail::Write(ctx, paramAddress, zero, sizeof(zero)))
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int KernelAioInitializeImpl(CpuContext& ctx) {
    // SharpEmu validates the 0x3C-byte parameter block; KytyPS5 returns OK.
    constexpr int32_t kAioInitializeParamSize = 0x3C;
    const uint64_t paramAddress = ctx[CpuRegister::Rdi];
    const int32_t size = static_cast<int32_t>(ctx[CpuRegister::Rsi]);
    if (paramAddress == 0 || size < kAioInitializeParamSize)
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int RtcGetCurrentTick(CpuContext& ctx) {
    constexpr uint64_t kUnixEpochTicks = 0xDCBFFEFF2BC000ULL;
    constexpr int32_t kRtcErrorInvalidPointer = static_cast<int32_t>(0x80B50002u);
    const uint64_t tickAddress = ctx[CpuRegister::Rdi];
    if (tickAddress == 0) return ctx.SetReturn(kRtcErrorInvalidPointer);
    // Kyty and SharpEmu write UTC microseconds since 0001-01-01.
    const int64_t unixMicroseconds = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const uint64_t tick = kUnixEpochTicks + static_cast<uint64_t>(unixMicroseconds);
    if (!Detail::Write(ctx, tickAddress, &tick, sizeof(tick)))
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int RtcGetCurrentClockLocalTime(CpuContext& ctx) {
    constexpr int32_t kRtcErrorInvalidPointer = static_cast<int32_t>(0x80B50002u);
    constexpr int32_t kRtcErrorInvalidValue = static_cast<int32_t>(0x80B50003u);
    const uint64_t timeAddress = ctx[CpuRegister::Rdi];
    if (timeAddress == 0) return ctx.SetReturn(kRtcErrorInvalidPointer);
    // Kyty and SharpEmu write the 16-byte local calendar time:
    // u16 year, month, day, hour, minute, second; u32 microsecond.
    const auto now = std::chrono::system_clock::now();
    const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
    std::tm local{};
#ifdef _WIN32
    __time64_t value = static_cast<__time64_t>(seconds);
    if (_localtime64_s(&local, &value) != 0) return ctx.SetReturn(kRtcErrorInvalidValue);
#else
    if (localtime_r(&seconds, &local) == nullptr) return ctx.SetReturn(kRtcErrorInvalidValue);
#endif
    struct RtcDateTime {
        uint16_t year;
        uint16_t month;
        uint16_t day;
        uint16_t hour;
        uint16_t minute;
        uint16_t second;
        uint32_t microsecond;
    };
    static_assert(sizeof(RtcDateTime) == 16, "RTC date time must be 16 bytes");
    const auto sinceEpoch = std::chrono::duration_cast<std::chrono::microseconds>(
        now.time_since_epoch()).count();
    const auto wholeSeconds = std::chrono::duration_cast<std::chrono::seconds>(
        now.time_since_epoch()).count();
    RtcDateTime time{};
    time.year = static_cast<uint16_t>(local.tm_year + 1900);
    time.month = static_cast<uint16_t>(local.tm_mon + 1);
    time.day = static_cast<uint16_t>(local.tm_mday);
    time.hour = static_cast<uint16_t>(local.tm_hour);
    time.minute = static_cast<uint16_t>(local.tm_min);
    time.second = static_cast<uint16_t>(local.tm_sec);
    time.microsecond = static_cast<uint32_t>(sinceEpoch - wholeSeconds * 1000000LL);
    if (!Detail::Write(ctx, timeAddress, &time, sizeof(time)))
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int RtcGetTick(CpuContext& ctx) {
    // KytyPS5, shadPS4 and SharpEmu share this validation order and these
    // error codes. SharpEmu/Kyty convert the 16-byte calendar date to
    // microseconds since 0001-01-01 without modifying the input struct.
    constexpr int32_t kRtcErrorInvalidPointer = static_cast<int32_t>(0x80B50002u);
    constexpr int32_t kRtcErrorInvalidYear = static_cast<int32_t>(0x80B50008u);
    constexpr int32_t kRtcErrorInvalidMonth = static_cast<int32_t>(0x80B50009u);
    constexpr int32_t kRtcErrorInvalidDay = static_cast<int32_t>(0x80B5000Au);
    constexpr int32_t kRtcErrorInvalidHour = static_cast<int32_t>(0x80B5000Bu);
    constexpr int32_t kRtcErrorInvalidMinute = static_cast<int32_t>(0x80B5000Cu);
    constexpr int32_t kRtcErrorInvalidSecond = static_cast<int32_t>(0x80B5000Du);
    constexpr int32_t kRtcErrorInvalidMicrosecond = static_cast<int32_t>(0x80B5000Eu);
    const uint64_t timeAddress = ctx[CpuRegister::Rdi];
    const uint64_t tickAddress = ctx[CpuRegister::Rsi];
    if (timeAddress == 0 || tickAddress == 0) return ctx.SetReturn(kRtcErrorInvalidPointer);
    struct RtcDateTime {
        uint16_t year;
        uint16_t month;
        uint16_t day;
        uint16_t hour;
        uint16_t minute;
        uint16_t second;
        uint32_t microsecond;
    };
    static_assert(sizeof(RtcDateTime) == 16, "RTC date time must be 16 bytes");
    RtcDateTime time{};
    if (!Detail::Read(ctx, timeAddress, &time, sizeof(time)))
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    if (time.year == 0 || time.year > 9999) return ctx.SetReturn(kRtcErrorInvalidYear);
    if (time.month == 0 || time.month > 12) return ctx.SetReturn(kRtcErrorInvalidMonth);
    static constexpr uint16_t kDaysInMonth[12] = {
        31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    uint16_t maxDay = kDaysInMonth[time.month - 1];
    const bool leap = time.year % 4 == 0 && (time.year % 100 != 0 || time.year % 400 == 0);
    if (time.month == 2 && leap) maxDay = 29;
    if (time.day == 0 || time.day > maxDay) return ctx.SetReturn(kRtcErrorInvalidDay);
    if (time.hour >= 24) return ctx.SetReturn(kRtcErrorInvalidHour);
    if (time.minute >= 60) return ctx.SetReturn(kRtcErrorInvalidMinute);
    if (time.second >= 60) return ctx.SetReturn(kRtcErrorInvalidSecond);
    if (time.microsecond >= 1000000) return ctx.SetReturn(kRtcErrorInvalidMicrosecond);
    uint64_t year = time.year;
    uint64_t month = time.month;
    if (month > 2) {
        month -= 3;
    } else {
        month += 9;
        year -= 1;
    }
    const uint64_t century = year / 100;
    const uint64_t yearOfCentury = year - 100 * century;
    uint64_t days = ((146097ull * century) >> 2) +
        ((1461ull * yearOfCentury) >> 2) + (153ull * month + 2ull) / 5ull + time.day;
    days -= 307ull;
    days *= 86400000000ull;
    const uint64_t usec = static_cast<uint64_t>(time.hour) * 3600000000ull +
        static_cast<uint64_t>(time.minute) * 60000000ull +
        static_cast<uint64_t>(time.second) * 1000000ull + time.microsecond;
    const uint64_t tick = days + usec;
    if (!Detail::Write(ctx, tickAddress, &tick, sizeof(tick)))
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int RtcSetTick(CpuContext& ctx) {
    // KytyPS5, shadPS4 and SharpEmu share this inverse conversion from
    // microseconds since 0001-01-01 into the 16-byte calendar date. KytyPS5
    // returns INVALID_VALUE when the converted year is outside 1..9999.
    constexpr int32_t kRtcErrorInvalidPointer = static_cast<int32_t>(0x80B50002u);
    constexpr int32_t kRtcErrorInvalidValue = static_cast<int32_t>(0x80B50003u);
    const uint64_t timeAddress = ctx[CpuRegister::Rdi];
    const uint64_t tickAddress = ctx[CpuRegister::Rsi];
    if (timeAddress == 0 || tickAddress == 0) return ctx.SetReturn(kRtcErrorInvalidPointer);
    uint64_t tick = 0;
    if (!Detail::Read(ctx, tickAddress, &tick, sizeof(tick)))
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    uint64_t days = tick / 86400000000ull;
    uint64_t usec = tick % 86400000000ull;
    days += 307;
    uint64_t j = (days << 2) - 1;
    uint64_t ly = j / 146097;
    j -= 146097 * ly;
    uint64_t ld = j >> 2;
    j = ((ld << 2) + 3) / 1461;
    ld = (((ld << 2) + 7) - 1461 * j) >> 2;
    uint64_t lm = (5 * ld - 3) / 153;
    ld = (5 * ld + 2 - 153 * lm) / 5;
    ly = 100 * ly + j;
    if (lm < 10) {
        lm += 3;
    } else {
        lm -= 9;
        ly += 1;
    }
    if (ly == 0 || ly > 9999) return ctx.SetReturn(kRtcErrorInvalidValue);
    struct RtcDateTime {
        uint16_t year;
        uint16_t month;
        uint16_t day;
        uint16_t hour;
        uint16_t minute;
        uint16_t second;
        uint32_t microsecond;
    };
    static_assert(sizeof(RtcDateTime) == 16, "RTC date time must be 16 bytes");
    RtcDateTime time{};
    time.year = static_cast<uint16_t>(ly);
    time.month = static_cast<uint16_t>(lm);
    time.day = static_cast<uint16_t>(ld);
    time.hour = static_cast<uint16_t>(usec / 3600000000ull);
    usec %= 3600000000ull;
    time.minute = static_cast<uint16_t>(usec / 60000000ull);
    usec %= 60000000ull;
    time.second = static_cast<uint16_t>(usec / 1000000ull);
    time.microsecond = static_cast<uint32_t>(usec % 1000000ull);
    if (!Detail::Write(ctx, timeAddress, &time, sizeof(time)))
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int UltInitialize(CpuContext& ctx) {
    // SharpEmu and KytyPS5 take no arguments and return 0; Wild Hearts passes
    // stale register values, so every argument register is ignored.
    (void)ctx[CpuRegister::Rdi];
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int UserServiceInitialize(CpuContext& ctx) {
    // Kyty and SharpEmu accept a null or non-null parameter pointer.
    (void)ctx[CpuRegister::Rdi];
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int NpGameIntentInitialize(CpuContext& ctx) {
    // Kyty and SharpEmu log/accept the optional init parameter and return 0.
    (void)ctx[CpuRegister::Rdi];
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int CommonDialogInitialize(CpuContext& ctx) {
    // No arguments; idempotent in SharpEmu so repeated subsystem init succeeds.
    (void)ctx;
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int NetCtlRegisterCallback(CpuContext& ctx) {
    const uint64_t function = ctx[CpuRegister::Rdi];
    const uint64_t argument = ctx[CpuRegister::Rsi];
    const uint64_t callbackIdAddress = ctx[CpuRegister::Rdx];
    if (function == 0 || callbackIdAddress == 0)
        return ctx.SetReturn(kNetCtlErrorInvalidAddress);
    std::lock_guard<std::mutex> lock(NetCtlCallbackMutex());
    NetCtlCallbackRecord* callbacks = NetCtlCallbacks();
    int callbackId = -1;
    for (int index = 0; index < kNetCtlCallbackMax; ++index) {
        if (callbacks[index].function == 0) {
            callbackId = index;
            break;
        }
    }
    if (callbackId < 0) return ctx.SetReturn(kNetCtlErrorCallbackMax);
    const uint32_t serializedId = static_cast<uint32_t>(callbackId);
    if (!Detail::Write(ctx, callbackIdAddress, &serializedId, sizeof(serializedId)))
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    callbacks[callbackId].function = function;
    callbacks[callbackId].argument = argument;
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int NpEntitlementAccessGetSkuFlag(CpuContext& ctx) {
    const uint64_t skuFlagAddress = ctx[CpuRegister::Rdi];
    if (skuFlagAddress == 0) return ctx.SetReturn(kNpEntitlementErrorParameter);
    // Kyty and SharpEmu both report NP_ENTITLEMENT_ACCESS_SKU_FLAG_FULL (3).
    const uint32_t skuFlag = 3;
    if (!Detail::Write(ctx, skuFlagAddress, &skuFlag, sizeof(skuFlag)))
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int NpCreateAsyncRequest(CpuContext& ctx) {
    const uint64_t parameterAddress = ctx[CpuRegister::Rdi];
    if (parameterAddress == 0) return ctx.SetReturn(kNpErrorInvalidArgument);
    uint64_t parameterSize = 0;
    if (!Detail::Read(ctx, parameterAddress, &parameterSize, sizeof(parameterSize)))
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    // sizeof(NpCreateAsyncRequestParameter) = 24 bytes (Kyty network.cpp).
    if (parameterSize < 24) return ctx.SetReturn(kNpErrorInvalidSize);
    static std::atomic<int32_t> nextRequestId{1};
    const int32_t requestId = nextRequestId.fetch_add(1, std::memory_order_relaxed);
    ctx.SetReg(CpuRegister::Rax,
        static_cast<uint64_t>(static_cast<uint32_t>(requestId)));
    return 0;
}

inline std::mutex& NpRequestResultMutex() {
    static std::mutex value;
    return value;
}

inline std::map<int32_t, int32_t>& NpRequestResults() {
    static std::map<int32_t, int32_t> value;
    return value;
}

inline int NpCheckNpReachability(CpuContext& ctx) {
    const int32_t requestId = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const int32_t userId = static_cast<int32_t>(ctx[CpuRegister::Rsi]);
    if (requestId <= 0) return ctx.SetReturn(kNpErrorInvalidArgument);
    // SharpEmu offline profile: the account is signed out, so reachability
    // completes with SIGNED_OUT and records that result for sceNpPollAsync.
    {
        std::lock_guard<std::mutex> lock(NpRequestResultMutex());
        NpRequestResults()[requestId] = kNpErrorSignedOut;
    }
    HleDiagnostics::WriteInfo(HleDiagnostic::ImportResolution,
        "sceNpCheckNpReachability request_id=" + std::to_string(requestId) +
        " user_id=0x" + [&] {
            char text[16]{};
            std::snprintf(text, sizeof(text), "%x", static_cast<uint32_t>(userId));
            return std::string(text);
        }() + " -> signed_out");
    return ctx.SetReturn(kNpErrorSignedOut);
}

inline int UserServiceGetInitialUser(CpuContext& ctx) {
    const uint64_t outUserIdAddress = ctx[CpuRegister::Rdi];
    if (outUserIdAddress == 0) return ctx.SetReturn(kUserServiceErrorInvalidArgument);
    // SharpEmu UserServiceExports.cs PrimaryUserId: retail user ids encode the
    // local slot in 0x10000000 (slot 0); small emulator-local ids break Unity.
    const int32_t userId = 0x10000000;
    if (!Detail::Write(ctx, outUserIdAddress, &userId, sizeof(userId)))
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    HleDiagnostics::WriteInfo(HleDiagnostic::ImportResolution,
        "sceUserServiceGetInitialUser -> 0x10000000");
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

struct NetPoolInfo {
    std::string name;
    int32_t size = 0;
    int32_t flags = 0;
};

inline std::mutex& NetPoolMutex() {
    static std::mutex value;
    return value;
}

inline std::map<int32_t, NetPoolInfo>& NetPools() {
    static std::map<int32_t, NetPoolInfo> value;
    return value;
}

inline int NetPoolCreate(CpuContext& ctx) {
    const uint64_t nameAddress = ctx[CpuRegister::Rdi];
    const int32_t size = static_cast<int32_t>(ctx[CpuRegister::Rsi]);
    const int32_t flags = static_cast<int32_t>(ctx[CpuRegister::Rdx]);
    if (size <= 0) return ctx.SetReturn(kNetErrorInvalidArgument);
    std::string name;
    if (nameAddress != 0 && !ctx.TryReadNullTerminatedUtf8(nameAddress, 256, name)) {
        name.clear();
    }
    static std::atomic<int32_t> nextPoolId{0};
    int32_t poolId = nextPoolId.fetch_add(1, std::memory_order_relaxed) + 1;
    if (poolId <= 0) poolId = nextPoolId.fetch_add(1, std::memory_order_relaxed) + 1;
    {
        std::lock_guard<std::mutex> lock(NetPoolMutex());
        NetPools()[poolId] = {name, size, flags};
    }
    HleDiagnostics::WriteInfo(HleDiagnostic::ImportResolution,
        "sceNetPoolCreate name='" + name + "' size=0x" + [&] {
            char text[16]{};
            std::snprintf(text, sizeof(text), "%x", static_cast<uint32_t>(size));
            return std::string(text);
        }() + " flags=0x" + [&] {
            char text[16]{};
            std::snprintf(text, sizeof(text), "%x", static_cast<uint32_t>(flags));
            return std::string(text);
        }() + " -> id=" + std::to_string(poolId));
    ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(static_cast<uint32_t>(poolId)));
    return 0;
}

inline int NetPoolDestroy(CpuContext& ctx) {
    const int32_t poolId = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    {
        std::lock_guard<std::mutex> lock(NetPoolMutex());
        auto& pools = NetPools();
        auto it = pools.find(poolId);
        if (it == pools.end()) return ctx.SetReturn(kNetErrorBadFileDescriptor);
        pools.erase(it);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int NetGetMemoryPoolStats(CpuContext& ctx) {
    const int32_t poolId = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t statsAddress = ctx[CpuRegister::Rsi];
    int32_t poolSize = 0;
    {
        std::lock_guard<std::mutex> lock(NetPoolMutex());
        auto& pools = NetPools();
        auto it = pools.find(poolId);
        if (it == pools.end()) return ctx.SetReturn(kNetErrorBadFileDescriptor);
        poolSize = it->second.size;
    }
    if (statsAddress == 0) return ctx.SetReturn(kNetErrorInvalidArgument);
    // 32-byte SceNetMemoryPoolStats: pool_size at offset 0, peak/current zero.
    uint8_t stats[32]{};
    const uint64_t poolSize64 = static_cast<uint64_t>(poolSize);
    std::memcpy(stats, &poolSize64, sizeof(poolSize64));
    if (!Detail::Write(ctx, statsAddress, stats, sizeof(stats)))
        return ctx.SetReturn(kNetErrorFault);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline std::mutex& SslContextMutex() {
    static std::mutex value;
    return value;
}

inline std::map<int32_t, uint64_t>& SslContexts() {
    static std::map<int32_t, uint64_t> value;
    return value;
}

inline int SslInit(CpuContext& ctx) {
    const uint64_t poolSize = ctx[CpuRegister::Rdi];
    if (poolSize == 0) return ctx.SetReturn(kSslErrorOutOfSize);
    static std::atomic<int32_t> nextContextId{0};
    int32_t contextId = nextContextId.fetch_add(1, std::memory_order_relaxed) + 1;
    if (contextId <= 0) contextId = nextContextId.fetch_add(1, std::memory_order_relaxed) + 1;
    {
        std::lock_guard<std::mutex> lock(SslContextMutex());
        SslContexts()[contextId] = poolSize;
    }
    HleDiagnostics::WriteInfo(HleDiagnostic::ImportResolution,
        "sceSslInit pool_size=" + std::to_string(poolSize) +
        " -> id=" + std::to_string(contextId));
    ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(static_cast<uint32_t>(contextId)));
    return 0;
}

inline std::mutex& Http2ContextMutex() {
    static std::mutex value;
    return value;
}

inline std::map<int32_t, uint64_t>& Http2Contexts() {
    static std::map<int32_t, uint64_t> value;
    return value;
}

inline int Http2Init(CpuContext& ctx) {
    const int32_t netId = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const int32_t sslId = static_cast<int32_t>(ctx[CpuRegister::Rsi]);
    const uint64_t poolSize = ctx[CpuRegister::Rdx];
    const int32_t maxRequests = static_cast<int32_t>(ctx[CpuRegister::Rcx]);
    if (poolSize == 0 || maxRequests <= 0) return ctx.SetReturn(kHttp2ErrorInvalidValue);
    static std::atomic<int32_t> nextContextId{0};
    int32_t contextId = nextContextId.fetch_add(1, std::memory_order_relaxed) + 1;
    if (contextId <= 0) contextId = nextContextId.fetch_add(1, std::memory_order_relaxed) + 1;
    {
        std::lock_guard<std::mutex> lock(Http2ContextMutex());
        Http2Contexts()[contextId] = poolSize;
    }
    HleDiagnostics::WriteInfo(HleDiagnostic::ImportResolution,
        "sceHttp2Init net_id=" + std::to_string(netId) +
        " ssl_id=" + std::to_string(sslId) +
        " pool_size=" + std::to_string(poolSize) +
        " max_requests=" + std::to_string(maxRequests) +
        " -> id=" + std::to_string(contextId));
    ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(static_cast<uint32_t>(contextId)));
    return 0;
}

inline std::mutex& NpWebApi2ContextMutex() {
    static std::mutex value;
    return value;
}

inline std::map<int32_t, uint64_t>& NpWebApi2Contexts() {
    static std::map<int32_t, uint64_t> value;
    return value;
}

inline int NpWebApi2Initialize(CpuContext& ctx) {
    const int32_t httpContextId = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t poolSize = ctx[CpuRegister::Rsi];
    if (httpContextId <= 0 || poolSize == 0) {
        return ctx.SetReturn(kNpWebApi2ErrorInvalidArgument);
    }
    static std::atomic<int32_t> nextContextId{0};
    int32_t contextId = nextContextId.fetch_add(1, std::memory_order_relaxed) + 1;
    if (contextId <= 0) contextId = nextContextId.fetch_add(1, std::memory_order_relaxed) + 1;
    {
        std::lock_guard<std::mutex> lock(NpWebApi2ContextMutex());
        NpWebApi2Contexts()[contextId] = poolSize;
    }
    HleDiagnostics::WriteInfo(HleDiagnostic::ImportResolution,
        "sceNpWebApi2Initialize http_context_id=" + std::to_string(httpContextId) +
        " pool_size=" + std::to_string(poolSize) +
        " -> id=" + std::to_string(contextId));
    ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(static_cast<uint32_t>(contextId)));
    return 0;
}

inline int NpSessionSignalingInitialize(CpuContext& ctx) {
    // SharpEmu NpSessionSignalingExports.cs returns OK unconditionally;
    // Kyty only rejects a duplicate init without real signaling traffic.
    (void)ctx[CpuRegister::Rdi];
    HleDiagnostics::WriteInfo(HleDiagnostic::ImportResolution,
        "sceNpSessionSignalingInitialize -> 0");
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

struct HttpContextState {
    int32_t netMemoryId = 0;
    int32_t sslContextId = 0;
    uint64_t poolSize = 0;
};

struct HttpTemplateState {
    int32_t contextId = 0;
    uint64_t userAgentAddress = 0;
    int32_t httpVersion = 0;
    bool autoProxyConfig = false;
};

inline std::mutex& HttpContextMutex() {
    static std::mutex value;
    return value;
}

inline std::map<int32_t, HttpContextState>& HttpContexts() {
    static std::map<int32_t, HttpContextState> value;
    return value;
}

inline std::map<int32_t, HttpTemplateState>& HttpTemplates() {
    static std::map<int32_t, HttpTemplateState> value;
    return value;
}

inline int HttpInit(CpuContext& ctx) {
    const int32_t netMemoryId = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const int32_t sslContextId = static_cast<int32_t>(ctx[CpuRegister::Rsi]);
    const uint64_t poolSize = ctx[CpuRegister::Rdx];
    if (poolSize == 0) return ctx.SetReturn(kHttpErrorInvalidValue);
    static std::atomic<int32_t> nextContextId{0};
    int32_t contextId = nextContextId.fetch_add(1, std::memory_order_relaxed) + 1;
    if (contextId <= 0) contextId = nextContextId.fetch_add(1, std::memory_order_relaxed) + 1;
    {
        std::lock_guard<std::mutex> lock(HttpContextMutex());
        HttpContexts()[contextId] = {netMemoryId, sslContextId, poolSize};
    }
    HleDiagnostics::WriteInfo(HleDiagnostic::ImportResolution,
        "sceHttpInit net_mem_id=" + std::to_string(netMemoryId) +
        " ssl_ctx_id=" + std::to_string(sslContextId) +
        " pool_size=" + std::to_string(poolSize) +
        " -> id=" + std::to_string(contextId));
    ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(static_cast<uint32_t>(contextId)));
    return 0;
}

inline int HttpCreateTemplate(CpuContext& ctx) {
    const int32_t contextId = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    {
        std::lock_guard<std::mutex> lock(HttpContextMutex());
        if (HttpContexts().find(contextId) == HttpContexts().end()) {
            return ctx.SetReturn(kHttpErrorInvalidId);
        }
    }
    const uint64_t userAgentAddress = ctx[CpuRegister::Rsi];
    const int32_t httpVersion = static_cast<int32_t>(ctx[CpuRegister::Rdx]);
    const bool autoProxyConfig = ctx[CpuRegister::Rcx] != 0;
    static std::atomic<int32_t> nextTemplateId{0x0FFF};
    int32_t templateId = nextTemplateId.fetch_add(1, std::memory_order_relaxed) + 1;
    if (templateId <= 0) templateId = nextTemplateId.fetch_add(1, std::memory_order_relaxed) + 1;
    {
        std::lock_guard<std::mutex> lock(HttpContextMutex());
        HttpTemplates()[templateId] = {contextId, userAgentAddress, httpVersion, autoProxyConfig};
    }
    HleDiagnostics::WriteInfo(HleDiagnostic::ImportResolution,
        "sceHttpCreateTemplate http_ctx_id=" + std::to_string(contextId) +
        " http_ver=" + std::to_string(httpVersion) +
        " auto_proxy=" + std::string(autoProxyConfig ? "1" : "0") +
        " -> id=" + std::to_string(templateId));
    ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(static_cast<uint32_t>(templateId)));
    return 0;
}

inline std::mutex& JsonInitializerMutex() {
    static std::mutex value;
    return value;
}

inline std::map<uint64_t, uint64_t>& JsonInitializerStates() {
    static std::map<uint64_t, uint64_t> value;
    return value;
}

inline int JsonInitializerInitializeV1(CpuContext& ctx) {
    const uint64_t self = ctx[CpuRegister::Rdi];
    const uint64_t initParameter = ctx[CpuRegister::Rsi];
    if (self == 0) return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    {
        std::lock_guard<std::mutex> lock(JsonInitializerMutex());
        JsonInitializerStates()[self] = initParameter;
    }
    HleDiagnostics::WriteInfo(HleDiagnostic::ImportResolution,
        "sceJsonJsonInitializerInitializeV1 self=" + std::to_string(self) +
        " init_param=" + std::to_string(initParameter) + " -> 0");
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int JsonInitializerInitialize2(CpuContext& ctx) {
    const uint64_t self = ctx[CpuRegister::Rdi];
    const uint64_t initParameter = ctx[CpuRegister::Rsi];
    if (self == 0 || initParameter == 0)
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    {
        std::lock_guard<std::mutex> lock(JsonInitializerMutex());
        JsonInitializerStates()[self] = initParameter;
    }
    HleDiagnostics::WriteInfo(HleDiagnostic::ImportResolution,
        "sceJsonJsonInitializerInitialize2 self=" + std::to_string(self) +
        " init_param=" + std::to_string(initParameter) + " -> 0");
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline std::mutex& NpWebApi2PushHandleMutex() {
    static std::mutex value;
    return value;
}

inline std::map<int32_t, int32_t>& NpWebApi2PushHandles() {
    static std::map<int32_t, int32_t> value;
    return value;
}

inline int NpWebApi2PushEventCreateHandle(CpuContext& ctx) {
    const int32_t libContextId = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    {
        std::lock_guard<std::mutex> lock(NpWebApi2ContextMutex());
        if (libContextId <= 0 || NpWebApi2Contexts().find(libContextId) == NpWebApi2Contexts().end()) {
            return ctx.SetReturn(kNpWebApi2ErrorInvalidArgument);
        }
    }
    static std::atomic<int32_t> nextPushHandle{0};
    int32_t handle = nextPushHandle.fetch_add(1, std::memory_order_relaxed) + 1;
    if (handle <= 0) handle = nextPushHandle.fetch_add(1, std::memory_order_relaxed) + 1;
    {
        std::lock_guard<std::mutex> lock(NpWebApi2PushHandleMutex());
        NpWebApi2PushHandles()[handle] = libContextId;
    }
    HleDiagnostics::WriteInfo(HleDiagnostic::ImportResolution,
        "sceNpWebApi2PushEventCreateHandle lib_ctx_id=" + std::to_string(libContextId) +
        " -> handle=" + std::to_string(handle));
    ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(static_cast<uint32_t>(handle)));
    return 0;
}

struct VoiceQoSState {
    bool initialized = false;
    uint64_t memBlock = 0;
    uint32_t memSize = 0;
    int32_t appType = 0;
};

inline std::mutex& VoiceQoSStateMutex() {
    static std::mutex value;
    return value;
}

inline VoiceQoSState& VoiceQoSStateValue() {
    static VoiceQoSState value;
    return value;
}

inline int VoiceQoSInit(CpuContext& ctx) {
    const uint64_t memBlock = ctx[CpuRegister::Rdi];
    const uint32_t memSize = static_cast<uint32_t>(ctx[CpuRegister::Rsi]);
    const int32_t appType = static_cast<int32_t>(ctx[CpuRegister::Rdx]);
    {
        std::lock_guard<std::mutex> lock(VoiceQoSStateMutex());
        VoiceQoSStateValue() = {true, memBlock, memSize, appType};
    }
    HleDiagnostics::WriteInfo(HleDiagnostic::ImportResolution,
        "sceVoiceQoSInit mem_block=" + std::to_string(memBlock) +
        " mem_size=" + std::to_string(memSize) +
        " app_type=" + std::to_string(appType) + " -> 0");
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

struct ShareState {
    bool initialized = false;
    uint64_t heapSize = 0;
    int32_t threadPriority = 0;
    uint64_t affinityMask = 0;
};

inline std::mutex& ShareStateMutex() {
    static std::mutex value;
    return value;
}

inline ShareState& ShareStateValue() {
    static ShareState value;
    return value;
}

inline int ShareInitialize(CpuContext& ctx) {
    const uint64_t heapSize = ctx[CpuRegister::Rdi];
    const int32_t threadPriority = static_cast<int32_t>(ctx[CpuRegister::Rsi]);
    const uint64_t affinityMask = ctx[CpuRegister::Rdx];
    if (heapSize == 0)
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    {
        std::lock_guard<std::mutex> lock(ShareStateMutex());
        ShareStateValue() = {true, heapSize, threadPriority, affinityMask};
    }
    HleDiagnostics::WriteInfo(HleDiagnostic::ImportResolution,
        "sceShareInitialize heap_size=" + std::to_string(heapSize) +
        " priority=" + std::to_string(threadPriority) +
        " affinity=0x" + [&] {
            char text[32]{};
            std::snprintf(text, sizeof(text), "%llx", static_cast<unsigned long long>(affinityMask));
            return std::string(text);
        }() + " -> 0");
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

struct NetResolverState {
    std::string name;
    int32_t poolId = 0;
    int32_t flags = 0;
};

inline std::mutex& NetResolverMutex() {
    static std::mutex value;
    return value;
}

inline std::map<int32_t, NetResolverState>& NetResolvers() {
    static std::map<int32_t, NetResolverState> value;
    return value;
}

inline int NetResolverCreate(CpuContext& ctx) {
    const uint64_t nameAddress = ctx[CpuRegister::Rdi];
    const int32_t poolId = static_cast<int32_t>(ctx[CpuRegister::Rsi]);
    const int32_t flags = static_cast<int32_t>(ctx[CpuRegister::Rdx]);
    if (flags != 0) return ctx.SetReturn(kNetErrorInvalidArgument);
    std::string name;
    if (nameAddress != 0 && !ctx.TryReadNullTerminatedUtf8(nameAddress, 256, name)) {
        name.clear();
    }
    static std::atomic<int32_t> nextResolverId{0};
    int32_t resolverId = nextResolverId.fetch_add(1, std::memory_order_relaxed) + 1;
    if (resolverId <= 0) resolverId = nextResolverId.fetch_add(1, std::memory_order_relaxed) + 1;
    {
        std::lock_guard<std::mutex> lock(NetResolverMutex());
        NetResolvers()[resolverId] = {name, poolId, flags};
    }
    HleDiagnostics::WriteInfo(HleDiagnostic::ImportResolution,
        "sceNetResolverCreate name='" + name + "' memid=" + std::to_string(poolId) +
        " flags=" + std::to_string(flags) + " -> id=" + std::to_string(resolverId));
    ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(static_cast<uint32_t>(resolverId)));
    return 0;
}

inline std::mutex& SystemServiceEventMutex() {
    static std::mutex value;
    return value;
}

inline std::deque<std::array<uint8_t, kSystemServiceEventSize>>& SystemServiceEvents() {
    static std::deque<std::array<uint8_t, kSystemServiceEventSize>> value;
    return value;
}

inline std::atomic<uint32_t>& GpoStateBits() {
    static std::atomic<uint32_t> value{0};
    return value;
}

inline void PushSystemServiceEvent(int32_t eventType) {
    std::array<uint8_t, kSystemServiceEventSize> event{};
    std::memcpy(event.data(), &eventType, sizeof(eventType));
    std::lock_guard<std::mutex> lock(SystemServiceEventMutex());
    SystemServiceEvents().push_back(event);
}

inline int SystemServiceReceiveEvent(CpuContext& ctx) {
    const uint64_t eventAddress = ctx[CpuRegister::Rdi];
    if (eventAddress == 0) return ctx.SetReturn(kSystemServiceErrorParameter);
    std::array<uint8_t, kSystemServiceEventSize> event{};
    {
        std::lock_guard<std::mutex> lock(SystemServiceEventMutex());
        if (SystemServiceEvents().empty()) return ctx.SetReturn(kSystemServiceErrorNoEvent);
        event = SystemServiceEvents().front();
        SystemServiceEvents().pop_front();
    }
    if (!Detail::Write(ctx, eventAddress, event.data(), event.size()))
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int SystemServiceGetStatus(CpuContext& ctx) {
    const uint64_t statusAddress = ctx[CpuRegister::Rdi];
    if (statusAddress == 0) return ctx.SetReturn(kSystemServiceErrorParameter);
    std::array<uint8_t, 12> status{};
    uint32_t eventCount = 0;
    {
        std::lock_guard<std::mutex> lock(SystemServiceEventMutex());
        eventCount = static_cast<uint32_t>((std::min)(
            SystemServiceEvents().size(), size_t{0x7FFFFFFFu}));
    }
    std::memcpy(status.data(), &eventCount, sizeof(eventCount));
    status[6] = 1; // is_cpu_mode7_cpu_normal (shadPS4/SharpEmu shape)
    if (!Detail::Write(ctx, statusAddress, status.data(), status.size()))
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int AppContentInitialize(CpuContext& ctx) {
    const uint64_t bootParamAddress = ctx[CpuRegister::Rsi];
    if (bootParamAddress != 0) {
        const std::array<uint8_t, 40> bootParam{}; // Kyty/SharpEmu 40-byte shape
        if (!Detail::Write(ctx, bootParamAddress, bootParam.data(), bootParam.size()))
            return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    // Kyty queues ENTITLEMENT_UPDATE when sceAppContentInitialize runs.
    // SharpEmu queues nothing; no reference queues it at emulator boot.
    PushSystemServiceEvent(kSystemServiceEventEntitlementUpdate);
    HleDiagnostics::WriteInfo(HleDiagnostic::ImportResolution,
        "sceAppContentInitialize queued system service event 0x10000003");
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int NpCheckCallback(CpuContext& ctx) {
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int NetCtlCheckCallback(CpuContext& ctx) {
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int NpPollAsync(CpuContext& ctx) {
    const int32_t requestId = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t resultAddress = ctx[CpuRegister::Rsi];
    if (requestId <= 0 || resultAddress == 0) return ctx.SetReturn(kNpErrorInvalidArgument);
    int32_t result = 0; // SharpEmu default for a request without a stored result.
    {
        std::lock_guard<std::mutex> lock(NpRequestResultMutex());
        const auto found = NpRequestResults().find(requestId);
        if (found != NpRequestResults().end()) result = found->second;
    }
    if (!Detail::Write(ctx, resultAddress, &result, sizeof(result)))
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int NpDeleteRequest(CpuContext& ctx) {
    // SharpEmu NpManagerExports.cs: forget any stored async result and report
    // success even for an unknown request id. KytyPS5 and shadPS4 return
    // REQUEST_NOT_FOUND for ids they never created; the guest reaches this
    // right after Layra's synthetic NpCreateAsyncRequest ids.
    const int32_t requestId = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    {
        std::lock_guard<std::mutex> lock(NpRequestResultMutex());
        NpRequestResults().erase(requestId);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int KernelSetGPO(CpuContext& ctx) {
    GpoStateBits().store(static_cast<uint32_t>(ctx[CpuRegister::Rdi]),
        std::memory_order_relaxed);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int KernelGetGPI(CpuContext& ctx) {
    ctx.SetReg(CpuRegister::Rax,
        static_cast<uint64_t>(GpoStateBits().load(std::memory_order_relaxed)));
    return 0;
}

inline int SystemServiceParamGetInt(CpuContext& ctx) {
    const int32_t paramId = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t valueAddress = ctx[CpuRegister::Rsi];
    if (valueAddress == 0) return ctx.SetReturn(kSystemServiceErrorParameter);
    // Reference-observed values from Kyty, not documented public defaults:
    // param 1 -> 1, param 4 -> 180, param 5 -> 0; unknown params -> 0.
    int32_t value = 0;
    switch (paramId) {
    case 1: value = 1; break;
    case 4: value = 180; break;
    case 5: value = 0; break;
    default: value = 0; break;
    }
    if (!Detail::Write(ctx, valueAddress, &value, sizeof(value)))
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    static std::mutex loggedMutex;
    static std::map<int32_t, bool> loggedIds;
    bool firstRequest = false;
    {
        std::lock_guard<std::mutex> lock(loggedMutex);
        firstRequest = loggedIds.emplace(paramId, true).second;
    }
    if (firstRequest) {
        HleDiagnostics::WriteInfo(HleDiagnostic::ImportResolution,
            "sceSystemServiceParamGetInt param_id=" + std::to_string(paramId) +
            " -> " + std::to_string(value) + " (reference-observed)");
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int PthreadAttrGetaffinity(CpuContext& ctx) {
    const uint64_t attrAddress = ctx[CpuRegister::Rdi];
    const uint64_t outMaskAddress = ctx[CpuRegister::Rsi];
    if (attrAddress == 0 || outMaskAddress == 0)
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    uint64_t attrHandle = 0;
    if (!Detail::Read(ctx, attrAddress, &attrHandle, sizeof(attrHandle)))
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    if (attrHandle == 0)
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    // KernelCpumask is a 64-bit mask (Kyty pthread.h). An attribute without a
    // narrowed CPU set reports all CPUs in that 8-byte cpuset.
    const uint64_t mask = (std::numeric_limits<uint64_t>::max)();
    if (!Detail::Write(ctx, outMaskAddress, &mask, sizeof(mask)))
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int PthreadMutexattrInit(CpuContext& ctx) {
    const uint64_t address = ctx[CpuRegister::Rdi];
    if (address == 0) return Detail::Invalid(ctx);
    const int32_t kind = 0;
    if (!Detail::Write(ctx, address, &kind, sizeof(kind))) {
        return Detail::MemoryFault(ctx);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int PthreadMutexattrDestroy(CpuContext& ctx) {
    const uint64_t address = ctx[CpuRegister::Rdi];
    if (address == 0) return Detail::Invalid(ctx);
    const int32_t zero = 0;
    if (!Detail::Write(ctx, address, &zero, sizeof(zero))) {
        return Detail::MemoryFault(ctx);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int PthreadMutexattrSettype(CpuContext& ctx) {
    const uint64_t address = ctx[CpuRegister::Rdi];
    const int32_t kind = static_cast<int32_t>(ctx[CpuRegister::Rsi]);
    if (address == 0) return Detail::Invalid(ctx);
    if (kind < 0 || kind > 2) return Detail::Invalid(ctx);
    if (!Detail::Write(ctx, address, &kind, sizeof(kind))) {
        return Detail::MemoryFault(ctx);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int PthreadMutexattrSetprotocol(CpuContext& ctx) {
    (void)ctx;
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int PthreadAttrInit(CpuContext& ctx) {
    const uint64_t address = ctx[CpuRegister::Rdi];
    if (address == 0) return Detail::Invalid(ctx);
    const uint64_t zero = 0;
    if (!Detail::Write(ctx, address, &zero, sizeof(zero))) {
        return Detail::MemoryFault(ctx);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int PthreadAttrDestroy(CpuContext& ctx) {
    const uint64_t address = ctx[CpuRegister::Rdi];
    if (address == 0) return Detail::Invalid(ctx);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int PthreadAttrSetValue(CpuContext& ctx) {
    const uint64_t address = ctx[CpuRegister::Rdi];
    if (address == 0) return Detail::Invalid(ctx);
    // Attr fields are opaque to the guest. Preserve the 64-bit value in the
    // first word so a subsequent query sees the requested setting.
    const uint64_t value = ctx[CpuRegister::Rsi];
    if (!Detail::Write(ctx, address, &value, sizeof(value))) {
        return Detail::MemoryFault(ctx);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

/// pthread_attr_getschedparam / scePthreadAttrGetschedparam. Layra's attribute
/// object stores one opaque word, so the getter reports the default PS5
/// priority (700) that the title's libc pthread_create wrapper expects.
inline int PthreadAttrGetSchedParam(CpuContext& ctx) {
    const uint64_t attrAddress = ctx[CpuRegister::Rdi];
    const uint64_t outParameterAddress = ctx[CpuRegister::Rsi];
    if (attrAddress == 0 || outParameterAddress == 0) return Detail::Invalid(ctx);
    uint64_t attrValue = 0;
    if (!Detail::Read(ctx, attrAddress, &attrValue, sizeof(attrValue))) {
        return Detail::MemoryFault(ctx);
    }
    // sched_param contains a single int sched_priority field.
    const int32_t priority = 700;
    if (!Detail::Write(ctx, outParameterAddress, &priority, sizeof(priority))) {
        return Detail::MemoryFault(ctx);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

/// pthread_attr_setschedparam. Records the caller's sched_priority value in
/// the attribute's opaque word. Layra has no host scheduler policy to apply,
/// so the value is only kept for later attribute queries.
inline int PthreadAttrSetSchedParam(CpuContext& ctx) {
    const uint64_t attrAddress = ctx[CpuRegister::Rdi];
    const uint64_t parameterAddress = ctx[CpuRegister::Rsi];
    if (attrAddress == 0 || parameterAddress == 0) return Detail::Invalid(ctx);
    int32_t priority = 0;
    if (!Detail::Read(ctx, parameterAddress, &priority, sizeof(priority))) {
        return Detail::MemoryFault(ctx);
    }
    const uint64_t stored = static_cast<uint32_t>(priority);
    if (!Detail::Write(ctx, attrAddress, &stored, sizeof(stored))) {
        return Detail::MemoryFault(ctx);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

struct PthreadAttrState {
    uint64_t affinityMask = 0x7F;
    int32_t detachState = 0;
    uint64_t stackAddress = 0;
    uint64_t stackSize = 0x100000;
    uint64_t guardSize = 0x1000;
    int32_t inheritSched = 4;
    int32_t schedPolicy = 1;
    int32_t schedPriority = 700;
    int32_t soloSched = 0;
};

inline std::mutex& PthreadAttrStateMutex() {
    static std::mutex value;
    return value;
}

inline std::map<uint64_t, PthreadAttrState>& PthreadAttrStateTable() {
    static std::map<uint64_t, PthreadAttrState> value;
    return value;
}

inline bool TryGetPthreadAttrState(uint64_t attrHandle, PthreadAttrState& outState) {
    if (attrHandle == 0) return false;
    std::lock_guard<std::mutex> lock(PthreadAttrStateMutex());
    const auto found = PthreadAttrStateTable().find(attrHandle);
    if (found == PthreadAttrStateTable().end()) return false;
    outState = found->second;
    return true;
}

inline uint64_t AllocatePthreadAttrHandle() {
    constexpr uint64_t kSyntheticPthreadAttrHandleBase = 0x0000600400000000ULL;
    static std::atomic<uint64_t> nextId{0};
    const uint64_t id = nextId.fetch_add(1, std::memory_order_relaxed) + 1;
    return kSyntheticPthreadAttrHandleBase + (id << 4);
}

inline bool TryInferNativeGuestStack(uint64_t stackPointer, uint64_t& outStackAddress) {
    constexpr uint64_t kNativeGuestStackSize = 0x200000ULL;
    constexpr uint64_t kNativeGuestStackStride = 0x1000000ULL;
#ifdef _WIN32
    constexpr uint64_t kHighestStack = 0x00007FFFF0000000ULL;
#else
    constexpr uint64_t kHighestStack = 0x00006FFFF0000000ULL;
#endif
    const uint64_t candidate = stackPointer & ~(kNativeGuestStackStride - 1);
    if (stackPointer - candidate >= kNativeGuestStackSize) return false;
    const uint64_t lowestStack = kHighestStack - 63 * kNativeGuestStackStride;
    if (candidate < lowestStack || candidate > kHighestStack) return false;
    outStackAddress = candidate;
    return true;
}

inline int PthreadAttrGet(CpuContext& ctx) {
    const uint64_t thread = ctx[CpuRegister::Rdi];
    const uint64_t outAttrAddress = ctx[CpuRegister::Rsi];
    if (thread == 0 || outAttrAddress == 0) {
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }

    PthreadAttrState state;
    uint64_t stackAddress = 0;
    uint64_t stackSize = 0;
    auto scheduler = GuestThreadExecution::GetScheduler();
    if (scheduler &&
        scheduler->TryGetGuestThreadStackBounds(thread, stackAddress, stackSize) &&
        stackAddress != 0 && stackSize != 0 &&
        stackAddress <= std::numeric_limits<uint64_t>::max() - stackSize) {
        state.stackAddress = stackAddress;
        state.stackSize = stackSize;
    } else if (thread == GuestThreadExecution::CurrentGuestThreadHandle() &&
               TryInferNativeGuestStack(ctx[CpuRegister::Rsp], stackAddress)) {
        state.stackAddress = stackAddress;
        state.stackSize = 0x200000;
    }

    const uint64_t attrHandle = AllocatePthreadAttrHandle();
    if (!Detail::Write(ctx, outAttrAddress, &attrHandle, sizeof(attrHandle))) {
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    {
        std::lock_guard<std::mutex> lock(PthreadAttrStateMutex());
        PthreadAttrStateTable()[outAttrAddress] = state;
        PthreadAttrStateTable()[attrHandle] = state;
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int Wcslen(CpuContext& ctx) {
    const uint64_t address = ctx[CpuRegister::Rdi];
    if (address == 0) return Detail::Invalid(ctx);
    for (uint64_t length = 0; length < Detail::kMaxString; ++length) {
        uint8_t raw[2]{};
        if (!ctx.Memory().TryRead(address + length * 2, raw, sizeof(raw))) {
            return Detail::MemoryFault(ctx);
        }
        uint16_t unit = 0;
        std::memcpy(&unit, raw, sizeof(unit));
        if (unit == 0) {
            ctx.SetReg(CpuRegister::Rax, length);
            return 0;
        }
    }
    return Detail::Invalid(ctx);
}

inline int Wcsncpy(CpuContext& ctx) {
    const uint64_t destination = ctx[CpuRegister::Rdi];
    const uint64_t source = ctx[CpuRegister::Rsi];
    const uint64_t maximum = ctx[CpuRegister::Rdx];
    if (destination == 0 || source == 0) return Detail::Invalid(ctx);
    for (uint64_t index = 0; index < maximum; ++index) {
        uint8_t raw[2]{};
        if (!ctx.Memory().TryRead(source + index * 2, raw, sizeof(raw))) {
            return Detail::MemoryFault(ctx);
        }
        uint16_t unit = 0;
        std::memcpy(&unit, raw, sizeof(unit));
        if (!ctx.Memory().TryWrite(destination + index * 2, raw, sizeof(raw))) {
            return Detail::MemoryFault(ctx);
        }
        if (unit == 0) {
            // C wcsncpy pads the remainder of the destination with null units.
            const uint8_t zero[2]{};
            for (++index; index < maximum; ++index) {
                if (!ctx.Memory().TryWrite(destination + index * 2, zero, sizeof(zero))) {
                    return Detail::MemoryFault(ctx);
                }
            }
            break;
        }
    }
    ctx.SetReg(CpuRegister::Rax, destination);
    return 0;
}

/// libc `__error` returns the address of the calling thread's errno slot.
/// Layra keeps errno at fsBase + 0x40, the same slot the file HLE writes
/// (SharpEmu `KernelRuntimeCompatExports.ErrorAddress`, NID 9BcDykPmo1I).
inline int ErrorAddress(CpuContext& ctx) {
    constexpr uint64_t kTlsErrnoOffset = 0x40;
    if (ctx.fsBase == 0 || ctx.fsBase > std::numeric_limits<uint64_t>::max() - kTlsErrnoOffset) {
        return Detail::Invalid(ctx);
    }
    ctx.SetReg(CpuRegister::Rax, ctx.fsBase + kTlsErrnoOffset);
    return 0;
}

/// libc `wcscpy` copies a 16-bit wide string including its terminator. The
/// null-source recovery matches SharpEmu: some titles call wcscpy with a null
/// source and expect an empty destination, not a fault.
inline int Wcscpy(CpuContext& ctx) {
    const uint64_t destination = ctx[CpuRegister::Rdi];
    const uint64_t source = ctx[CpuRegister::Rsi];
    if (destination == 0) return Detail::Invalid(ctx);
    if (source == 0) {
        const uint16_t terminator = 0;
        if (!Detail::Write(ctx, destination, &terminator, sizeof(terminator))) {
            return Detail::MemoryFault(ctx);
        }
        ctx.SetReg(CpuRegister::Rax, destination);
        return 0;
    }
    for (uint64_t index = 0; index < Detail::kMaxString; ++index) {
        uint16_t unit = 0;
        if (!Detail::Read(ctx, source + index * 2, &unit, sizeof(unit)) ||
            !Detail::Write(ctx, destination + index * 2, &unit, sizeof(unit))) {
            return Detail::MemoryFault(ctx);
        }
        if (unit == 0) {
            ctx.SetReg(CpuRegister::Rax, destination);
            return 0;
        }
    }
    return Detail::Invalid(ctx);
}

/// libSceLibcInternal `sincosf(float x, float* sinp, float* cosp)`: x arrives
/// in the low 32 bits of XMM0 and each non-null guest pointer receives its
/// result through checked guest memory (KytyPS5 libC.cpp `sincosf`, NID
/// pztV4AF18iI). The function returns void.
inline int Sincosf(CpuContext& ctx) {
    uint64_t low = 0, high = 0;
    ctx.GetXmmRegister(0, low, high);
    const uint32_t bits = static_cast<uint32_t>(low);
    float x = 0.0f;
    std::memcpy(&x, &bits, sizeof(x));
    const float sine = std::sin(x);
    const float cosine = std::cos(x);
    const uint64_t sinAddress = ctx[CpuRegister::Rdi];
    const uint64_t cosAddress = ctx[CpuRegister::Rsi];
    if (sinAddress != 0 && !Detail::Write(ctx, sinAddress, &sine, sizeof(sine))) {
        return Detail::MemoryFault(ctx);
    }
    if (cosAddress != 0 && !Detail::Write(ctx, cosAddress, &cosine, sizeof(cosine))) {
        return Detail::MemoryFault(ctx);
    }
    return 0;
}

/// libSceLibcInternal `sincos(double x, double* sinp, double* cosp)`; the hot
/// 32-bit variant above is preferred by most titles (NID jMB7EFyu30Y).
inline int Sincos(CpuContext& ctx) {
    uint64_t low = 0, high = 0;
    ctx.GetXmmRegister(0, low, high);
    double x = 0.0;
    std::memcpy(&x, &low, sizeof(x));
    const double sine = std::sin(x);
    const double cosine = std::cos(x);
    const uint64_t sinAddress = ctx[CpuRegister::Rdi];
    const uint64_t cosAddress = ctx[CpuRegister::Rsi];
    if (sinAddress != 0 && !Detail::Write(ctx, sinAddress, &sine, sizeof(sine))) {
        return Detail::MemoryFault(ctx);
    }
    if (cosAddress != 0 && !Detail::Write(ctx, cosAddress, &cosine, sizeof(cosine))) {
        return Detail::MemoryFault(ctx);
    }
    return 0;
}

/// sceKernelSetVirtualRangeName(addr, len, name) validates a name of at most
/// 31 characters and the target range, then accepts the rename. Layra's
/// region tracker has no per-region name field, so the name is validated but
/// not stored. A zero length is accepted, as in KytyPS5 RenameVirtualRange.
inline int SetVirtualRangeName(CpuContext& ctx) {
    constexpr uint64_t kMaxNameBytes = 32; // includes the terminator
    const uint64_t address = ctx[CpuRegister::Rdi];
    const uint64_t length = ctx[CpuRegister::Rsi];
    const uint64_t nameAddress = ctx[CpuRegister::Rdx];
    if (nameAddress == 0) return Detail::MemoryFault(ctx);
    if (address == 0 || length > std::numeric_limits<uint64_t>::max() - address) {
        return Detail::Invalid(ctx);
    }
    uint64_t nameLength = 0;
    for (; nameLength < kMaxNameBytes; ++nameLength) {
        uint8_t byte = 0;
        if (!Detail::Read(ctx, nameAddress + nameLength, &byte, 1)) {
            return Detail::MemoryFault(ctx);
        }
        if (byte == 0) break;
    }
    if (nameLength == 0 || nameLength >= kMaxNameBytes) return Detail::Invalid(ctx);
    if (length != 0) {
        bool insideRegion = false;
        for (const auto& region : ctx.Memory().SnapshotRegions()) {
            if (address >= region.virtualAddress &&
                address - region.virtualAddress < region.memorySize &&
                length <= region.memorySize - (address - region.virtualAddress)) {
                insideRegion = true;
                break;
            }
        }
        if (!insideRegion) return Detail::Invalid(ctx);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

/// sceKernelDebugRaiseException(error, reserved) terminates the current guest
/// entry with the reported error. SharpEmu treats a nonzero second argument as
/// INVALID_ARGUMENT; otherwise the call is fatal and never returns to guest
/// code (callers commonly place UD2 immediately after the call).
inline int DebugRaiseExceptionCore(CpuContext& ctx, const char* exportName) {
    const uint32_t error = static_cast<uint32_t>(ctx[CpuRegister::Rdi]);
    if (ctx[CpuRegister::Rsi] != 0) {
        return static_cast<int>(OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }
    HleDiagnostics::Write(HleDiagnostic::HandlerFailure,
        std::string(exportName) + ": fatal error=" + HexText(error), true);
    ctx.RequestEntryExit(static_cast<int32_t>(error));
    ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(error));
    return 0;
}

inline int DebugRaiseException(CpuContext& ctx) {
    return DebugRaiseExceptionCore(ctx, "sceKernelDebugRaiseException");
}

/// libc _Exit calls this release-mode variant before libKernel _exit. It uses
/// the same fatal entry-exit path and error argument as the debug variant.
inline int DebugRaiseExceptionOnReleaseMode(CpuContext& ctx) {
    return DebugRaiseExceptionCore(ctx, "sceKernelDebugRaiseExceptionOnReleaseMode");
}

/// libKernel _exit(status) ends the current guest entry with the low 32-bit
/// status. The call never returns; guest callers place UD2 after the call, so
/// stop the entry instead of falling through into that trap.
inline int ExitProcess(CpuContext& ctx) {
    const uint32_t status = static_cast<uint32_t>(ctx[CpuRegister::Rdi]);
    HleDiagnostics::Write(HleDiagnostic::ThreadLifecycle,
        "_exit called with status " + HexText(status) + "; ending guest entry.", status != 0);
    ctx.RequestEntryExit(static_cast<int32_t>(status));
    ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(status));
    return 0;
}

/// POSIX gettimeofday(tv, tz) writes the host real time as a 16-byte timeval
/// {int64 tv_sec, int64 tv_usec}. A null timeval pointer is accepted; a
/// non-null timezone pointer is written as two zeroed int32 values, matching
/// SharpEmu's PosixGettimeofday. Invalid pointers return -1.
inline int GetTimeOfDay(CpuContext& ctx) {
    const uint64_t timeAddress = ctx[CpuRegister::Rdi];
    const uint64_t timezoneAddress = ctx[CpuRegister::Rsi];
    const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const int64_t seconds = static_cast<int64_t>(micros / 1000000);
    int64_t useconds = static_cast<int64_t>(micros % 1000000);
    if (useconds < 0) useconds += 1000000;
    if (timeAddress != 0) {
        const int64_t timeval[2] = {seconds, useconds};
        if (!Detail::Write(ctx, timeAddress, timeval, sizeof(timeval))) {
            ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(-1));
            return -1;
        }
    }
    if (timezoneAddress != 0) {
        const int32_t timezone[2] = {0, 0};
        if (!Detail::Write(ctx, timezoneAddress, timezone, sizeof(timezone))) {
            ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(-1));
            return -1;
        }
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

/// sceKernelConvertUtcToLocaltime(utc, local_time*, timesec*, dst_seconds*)
/// converts an absolute UTC second count using the host timezone rules at that
/// instant. Output is {int64 t; uint32 west_sec; uint32 dst_sec} where west_sec
/// is the standard offset seconds east of UTC and dst_sec is the DST adjustment
/// in effect. Required outputs are validated before any write; rcx is optional
/// because the retail libc caller passes zero there.
inline int ConvertUtcToLocaltime(CpuContext& ctx) {
    const int64_t utcSeconds = static_cast<int64_t>(ctx[CpuRegister::Rdi]);
    const uint64_t localTimeAddress = ctx[CpuRegister::Rsi];
    const uint64_t timesecAddress = ctx[CpuRegister::Rdx];
    const uint64_t dstSecondsAddress = ctx[CpuRegister::Rcx];
    if (localTimeAddress == 0 || timesecAddress == 0 ||
        !Detail::RangeWritable(ctx, localTimeAddress, sizeof(int64_t)) ||
        !Detail::RangeWritable(ctx, timesecAddress, sizeof(Detail::GuestTimesec)) ||
        (dstSecondsAddress != 0 &&
         !Detail::RangeWritable(ctx, dstSecondsAddress, sizeof(uint64_t)))) {
        return Detail::KernelError(ctx, Detail::kErrorEfault);
    }
    Detail::HostTimezone zone{};
    if (!Detail::HostTimezoneAtUtc(utcSeconds, zone)) {
        return Detail::KernelError(ctx, Detail::kErrorEinval);
    }
    const int64_t localSeconds = Detail::UtcToLocalWithZone(utcSeconds, zone);
    Detail::GuestTimesec timesec{};
    Detail::FillTimesec(utcSeconds, zone, timesec);
    const uint64_t dstOut = static_cast<uint64_t>(static_cast<int64_t>(zone.dstSeconds));
    if (!Detail::Write(ctx, localTimeAddress, &localSeconds, sizeof(localSeconds)) ||
        !Detail::Write(ctx, timesecAddress, &timesec, sizeof(timesec)) ||
        (dstSecondsAddress != 0 &&
         !Detail::Write(ctx, dstSecondsAddress, &dstOut, sizeof(dstOut)))) {
        return Detail::KernelError(ctx, Detail::kErrorEfault);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

/// sceKernelConvertLocaltimeToUtc(local_time, reserved, utc_time*,
/// timesec*, dst_seconds*). The inverse resolves the local wall time through
/// host timezone rules, then reports the UTC instant and the offsets in effect
/// at that instant.
inline int ConvertLocaltimeToUtc(CpuContext& ctx) {
    const int64_t localSeconds = static_cast<int64_t>(ctx[CpuRegister::Rdi]);
    const uint64_t utcTimeAddress = ctx[CpuRegister::Rdx];
    const uint64_t timeResultAddress = ctx[CpuRegister::Rcx];
    const uint64_t dstSecondsAddress = ctx[CpuRegister::R8];
    if (utcTimeAddress == 0 || timeResultAddress == 0 ||
        !Detail::RangeWritable(ctx, utcTimeAddress, sizeof(int64_t)) ||
        !Detail::RangeWritable(ctx, timeResultAddress, sizeof(Detail::GuestTimesec)) ||
        (dstSecondsAddress != 0 &&
         !Detail::RangeWritable(ctx, dstSecondsAddress, sizeof(int32_t)))) {
        return Detail::KernelError(ctx, Detail::kErrorEfault);
    }
    int64_t utcSeconds = 0;
    if (!Detail::HostUtcFromLocal(localSeconds, utcSeconds)) {
        return Detail::KernelError(ctx, Detail::kErrorEinval);
    }
    Detail::HostTimezone zone{};
    if (!Detail::HostTimezoneAtUtc(utcSeconds, zone)) {
        return Detail::KernelError(ctx, Detail::kErrorEinval);
    }
    Detail::GuestTimesec timesec{};
    Detail::FillTimesec(utcSeconds, zone, timesec);
    const int32_t dstOut = zone.dstSeconds;
    if (!Detail::Write(ctx, utcTimeAddress, &utcSeconds, sizeof(utcSeconds)) ||
        !Detail::Write(ctx, timeResultAddress, &timesec, sizeof(timesec)) ||
        (dstSecondsAddress != 0 &&
         !Detail::Write(ctx, dstSecondsAddress, &dstOut, sizeof(dstOut)))) {
        return Detail::KernelError(ctx, Detail::kErrorEfault);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

/// Minimal-real sceKernelGetModuleInfoFromAddr. Writes the 0x1A8-byte module
/// info buffer with st_size, name, stable handle id, one {base,size} segment
/// and segment_count=1; all other bytes stay zero. Flags 1 accepts any module,
/// flags 2 refuses system modules. Failures clear the caller's buffer.
inline int GetModuleInfoFromAddr(CpuContext& ctx) {
    constexpr size_t kModuleInfoSize = 0x1A8;
    constexpr size_t kNameOffset = 0x08;
    constexpr size_t kNameMaxBytes = 256;
    constexpr size_t kIdOffset = 0x108;
    constexpr size_t kSegmentOffset = 0x160;
    constexpr size_t kSegmentCountOffset = 0x1A0;
    const uint64_t queriedAddress = ctx[CpuRegister::Rdi];
    const int64_t flags = static_cast<int64_t>(ctx[CpuRegister::Rsi]);
    const uint64_t infoAddress = ctx[CpuRegister::Rdx];
    if (infoAddress == 0) {
        return Detail::KernelError(ctx, Detail::kErrorEfault);
    }
    if (!Detail::RangeWritable(ctx, infoAddress, kModuleInfoSize)) {
        return Detail::KernelError(ctx, Detail::kErrorEfault);
    }
    const auto clearInfo = [&]() {
        uint8_t zeros[kModuleInfoSize]{};
        (void)ctx.Memory().TryWrite(infoAddress, zeros, sizeof(zeros));
    };
    if (flags != 1 && flags != 2) {
        clearInfo();
        return Detail::KernelError(ctx, Detail::kErrorEinval);
    }
    Layra::Core::Loader::LoadedModule module;
    if (!Layra::Core::Loader::ModuleRegistry::Instance().TryGetModuleByAddress(
            queriedAddress, module) ||
        (flags == 2 && module.isSystemModule)) {
        clearInfo();
        return Detail::KernelError(ctx, Detail::kErrorEsrch);
    }
    uint8_t payload[kModuleInfoSize]{};
    const uint64_t structSize = kModuleInfoSize;
    std::memcpy(payload + 0, &structSize, sizeof(structSize));
    const size_t nameLength = (std::min)(module.name.size(), kNameMaxBytes - 1);
    if (nameLength != 0) {
        std::memcpy(payload + kNameOffset, module.name.data(), nameLength);
    }
    const int32_t id = module.handle;
    std::memcpy(payload + kIdOffset, &id, sizeof(id));
    uint64_t base = 0, size = 0;
    (void)Detail::ModuleExtent(module, base, size);
    const uint32_t segmentSize = static_cast<uint32_t>((std::min)(
        size, static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())));
    std::memcpy(payload + kSegmentOffset, &base, sizeof(base));
    std::memcpy(payload + kSegmentOffset + 8, &segmentSize, sizeof(segmentSize));
    const uint32_t segmentCount = 1;
    std::memcpy(payload + kSegmentCountOffset, &segmentCount, sizeof(segmentCount));
    if (!ctx.Memory().TryWrite(infoAddress, payload, sizeof(payload))) {
        clearInfo();
        return Detail::KernelError(ctx, Detail::kErrorEfault);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

/// Dinkumware's internal wide-character classifier. The guest ctype table
/// exposes the classic C locale, so ASCII classification is exact here.
inline int Iswctype(CpuContext& ctx) {
    const uint32_t character = static_cast<uint32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t type = ctx[CpuRegister::Rsi];
    if (type == 0) {
        ctx.SetReg(CpuRegister::Rax, 0);
        return 0;
    }
    const bool ascii = character < 0x80;
    const bool upper = ascii && character >= 'A' && character <= 'Z';
    const bool lower = ascii && character >= 'a' && character <= 'z';
    const bool digit = ascii && character >= '0' && character <= '9';
    const bool alpha = upper || lower;
    const bool alnum = alpha || digit;
    const bool space = ascii && (character == ' ' || (character >= 0x09 && character <= 0x0D));
    const bool control = ascii && (character < 0x20 || character == 0x7F);
    const bool punct = ascii && character > 0x20 && character < 0x7F && !alnum;
    const bool hex = digit || (ascii && ((character >= 'a' && character <= 'f') ||
                                         (character >= 'A' && character <= 'F')));
    bool result = false;
    switch (type) {
    case 1: result = alnum; break;
    case 2: result = alpha; break;
    case 3: result = control; break;
    case 4: result = digit; break;
    case 5: result = ascii && character >= 0x21 && character < 0x7F; break;
    case 6: result = lower; break;
    case 7: result = ascii && character >= 0x20 && character < 0x7F; break;
    case 8: result = punct; break;
    case 9: result = space; break;
    case 10: result = upper; break;
    case 11: result = hex; break;
    case 12: result = character == ' ' || character == '\t'; break;
    default:
        return Detail::Invalid(ctx);
    }
    ctx.SetReg(CpuRegister::Rax, result ? 1 : 0);
    return 0;
}

struct SysVVarArgs {
    uint32_t gpOffset = 0;
    uint32_t fpOffset = 0;
    uint64_t overflow = 0;
    uint64_t registerSave = 0;
};

inline bool ReadVarArgs(CpuContext& ctx, uint64_t address, SysVVarArgs& state) {
    uint8_t raw[24]{};
    if (address == 0 || !ctx.Memory().TryRead(address, raw, sizeof(raw))) return false;
    std::memcpy(&state.gpOffset, raw, 4);
    std::memcpy(&state.fpOffset, raw + 4, 4);
    std::memcpy(&state.overflow, raw + 8, 8);
    std::memcpy(&state.registerSave, raw + 16, 8);
    return true;
}

inline uint64_t NextIntegerVarArg(CpuContext& ctx, SysVVarArgs& state) {
    uint64_t value = 0;
    uint8_t raw[8]{};
    if (state.gpOffset <= 40 && state.registerSave != 0) {
        if (ctx.Memory().TryRead(state.registerSave + state.gpOffset, raw, sizeof(raw))) {
            std::memcpy(&value, raw, sizeof(value));
            state.gpOffset += 8;
            return value;
        }
    }
    if (ctx.Memory().TryRead(state.overflow, raw, sizeof(raw))) {
        std::memcpy(&value, raw, sizeof(value));
        state.overflow += 8;
    }
    return value;
}

inline double NextFloatVarArg(CpuContext& ctx, SysVVarArgs& state) {
    double value = 0.0;
    uint8_t raw[8]{};
    if (state.fpOffset >= 48 && state.fpOffset <= 160 && state.registerSave != 0) {
        if (ctx.Memory().TryRead(state.registerSave + state.fpOffset, raw, sizeof(raw))) {
            std::memcpy(&value, raw, sizeof(value));
            state.fpOffset += 16;
            return value;
        }
    }
    if (ctx.Memory().TryRead(state.overflow, raw, sizeof(raw))) {
        std::memcpy(&value, raw, sizeof(value));
        state.overflow += 8;
    }
    return value;
}

inline bool ReadWideString(CpuContext& ctx, uint64_t address, std::u16string& out) {
    out.clear();
    if (address == 0) return false;
    for (uint64_t index = 0; index < Detail::kMaxString; ++index) {
        uint8_t raw[2]{};
        if (!ctx.Memory().TryRead(address + index * 2, raw, sizeof(raw))) return false;
        uint16_t unit = 0;
        std::memcpy(&unit, raw, sizeof(unit));
        if (unit == 0) return true;
        out.push_back(static_cast<char16_t>(unit));
    }
    return false;
}

inline bool ReadUtf8String(CpuContext& ctx, uint64_t address, std::u16string& out) {
    out.clear();
    if (address == 0) return false;
    for (uint64_t index = 0; index < Detail::kMaxString; ++index) {
        uint8_t byte = 0;
        if (!ctx.Memory().TryRead(address + index, &byte, 1)) return false;
        if (byte == 0) return true;
        out.push_back(static_cast<char16_t>(byte));
    }
    return false;
}

inline std::u16string FormatInteger(uint64_t value, bool negative, bool isSigned, char conversion,
                                     unsigned width, bool leftAlign, bool zeroPad, int precision) {
    char buffer[96]{};
    const char* spec = conversion == 'X' ? "%llX" : (conversion == 'x' ? "%llx" :
        (conversion == 'o' ? "%llo" : "%llu"));
    if (isSigned) {
        std::snprintf(buffer, sizeof(buffer), spec,
            static_cast<unsigned long long>(negative ? 0ull - value : value));
    } else {
        std::snprintf(buffer, sizeof(buffer), spec, static_cast<unsigned long long>(value));
    }
    std::string digits = buffer;
    if (isSigned && negative) digits.insert(digits.begin(), '-');
    if (precision >= 0) {
        const size_t sign = (!digits.empty() && digits[0] == '-') ? 1 : 0;
        while (digits.size() - sign < static_cast<size_t>(precision)) digits.insert(digits.begin() + sign, '0');
    }
    if (width > digits.size()) {
        const char fill = zeroPad && !leftAlign ? '0' : ' ';
        const size_t padding = width - digits.size();
        if (leftAlign) digits.append(padding, fill);
        else if (fill == '0' && !digits.empty() && digits[0] == '-')
            digits = "-" + std::string(padding, '0') + digits.substr(1);
        else digits = std::string(padding, fill) + digits;
    }
    return std::u16string(digits.begin(), digits.end());
}

inline int Vswprintf(CpuContext& ctx) {
    const uint64_t destination = ctx[CpuRegister::Rdi];
    const uint64_t capacity = ctx[CpuRegister::Rsi];
    const uint64_t formatAddress = ctx[CpuRegister::Rdx];
    const uint64_t vaListAddress = ctx[CpuRegister::Rcx];
    std::u16string format;
    if (!ReadWideString(ctx, formatAddress, format)) return Detail::MemoryFault(ctx);
    SysVVarArgs args;
    const bool haveArgs = ReadVarArgs(ctx, vaListAddress, args);
    std::u16string rendered;
    for (size_t i = 0; i < format.size(); ++i) {
        char16_t unit = format[i];
        if (unit != u'%' || i + 1 >= format.size()) {
            rendered.push_back(unit);
            continue;
        }
        if (format[i + 1] == u'%') {
            rendered.push_back(u'%');
            ++i;
            continue;
        }
        size_t cursor = i + 1;
        bool leftAlign = false, zeroPad = false, alternate = false, plusSign = false;
        while (cursor < format.size()) {
            if (format[cursor] == u'-') leftAlign = true;
            else if (format[cursor] == u'0') zeroPad = true;
            else if (format[cursor] == u'#') alternate = true;
            else if (format[cursor] == u'+') plusSign = true;
            else break;
            ++cursor;
        }
        unsigned width = 0;
        if (cursor < format.size() && format[cursor] == u'*') {
            width = static_cast<unsigned>(NextIntegerVarArg(ctx, args));
            ++cursor;
        } else {
            while (cursor < format.size() && format[cursor] >= u'0' && format[cursor] <= u'9') {
                width = width * 10 + static_cast<unsigned>(format[cursor] - u'0');
                ++cursor;
            }
        }
        int precision = -1;
        if (cursor < format.size() && format[cursor] == u'.') {
            ++cursor;
            precision = 0;
            if (cursor < format.size() && format[cursor] == u'*') {
                precision = static_cast<int>(NextIntegerVarArg(ctx, args));
                ++cursor;
            } else {
                while (cursor < format.size() && format[cursor] >= u'0' && format[cursor] <= u'9') {
                    precision = precision * 10 + static_cast<int>(format[cursor] - u'0');
                    ++cursor;
                }
            }
        }
        bool wideString = false, longLong = false, longValue = false;
        while (cursor < format.size()) {
            const char16_t length = format[cursor];
            if (length == u'l') {
                longValue = true;
                if (cursor + 1 < format.size() && format[cursor + 1] == u'l') {
                    longLong = true;
                    ++cursor;
                }
                ++cursor;
            } else if (length == u'h' || length == u'z' || length == u'j' || length == u't' || length == u'L') {
                ++cursor;
            } else break;
        }
        if (cursor >= format.size()) break;
        const char16_t conversion = format[cursor];
        i = cursor;
        if (conversion == u's') {
            wideString = longValue;
            std::u16string text;
            const uint64_t address = NextIntegerVarArg(ctx, args);
            const bool ok = wideString ? ReadWideString(ctx, address, text) : ReadUtf8String(ctx, address, text);
            if (!ok) text = u"(null)";
            if (precision >= 0 && text.size() > static_cast<size_t>(precision)) text.resize(precision);
            if (width > text.size()) {
                const size_t padding = width - text.size();
                if (leftAlign) text.append(padding, u' ');
                else text.insert(text.begin(), padding, u' ');
            }
            rendered += text;
        } else if (conversion == u'c') {
            rendered.push_back(static_cast<char16_t>(NextIntegerVarArg(ctx, args) & 0xFFFFu));
        } else if (conversion == u'd' || conversion == u'i' || conversion == u'u' ||
                   conversion == u'x' || conversion == u'X' || conversion == u'o' ||
                   conversion == u'p') {
            uint64_t value = NextIntegerVarArg(ctx, args);
            const bool signedConversion = conversion == u'd' || conversion == u'i';
            bool negative = false;
            if (signedConversion) {
                const uint64_t mask = longLong ? ~0ull : 0xFFFFFFFFull;
                const uint64_t signBit = longLong ? (1ull << 63) : (1ull << 31);
                value &= mask;
                if (value & signBit) {
                    negative = true;
                    value = (~value + 1) & mask;
                }
            }
            if (conversion == u'p') {
                char pointer[32]{};
                std::snprintf(pointer, sizeof(pointer), "0x%llx",
                    static_cast<unsigned long long>(value));
                rendered += std::u16string(pointer, pointer + std::strlen(pointer));
                continue;
            }
            std::u16string digits = FormatInteger(value, negative, signedConversion,
                static_cast<char>(conversion), width, leftAlign, zeroPad, precision);
            if (alternate && (conversion == u'x' || conversion == u'X') && value != 0) {
                digits.insert(digits.begin(), conversion == u'x' ? u'x' : u'X');
                digits.insert(digits.begin(), u'0');
            }
            rendered += digits;
        } else if (conversion == u'f' || conversion == u'F' || conversion == u'e' ||
                   conversion == u'E' || conversion == u'g' || conversion == u'G') {
            char buffer[128]{};
            const double value = NextFloatVarArg(ctx, args);
            std::snprintf(buffer, sizeof(buffer), "%f", value);
            rendered += std::u16string(buffer, buffer + std::strlen(buffer));
        } else {
            rendered.push_back(u'%');
            rendered.push_back(conversion);
        }
    }
    if (destination != 0 && capacity != 0) {
        const size_t copyLength = std::min<size_t>(capacity - 1, rendered.size());
        for (size_t index = 0; index < copyLength; ++index) {
            const uint8_t raw[2] = {static_cast<uint8_t>(rendered[index] & 0xFF),
                                    static_cast<uint8_t>((rendered[index] >> 8) & 0xFF)};
            if (!ctx.Memory().TryWrite(destination + index * 2, raw, sizeof(raw))) {
                return Detail::MemoryFault(ctx);
            }
        }
        const uint8_t zero[2]{};
        if (!ctx.Memory().TryWrite(destination + copyLength * 2, zero, sizeof(zero))) {
            return Detail::MemoryFault(ctx);
        }
    }
    ctx.SetReg(CpuRegister::Rax, rendered.size());
    return 0;
}

inline bool ReadCString(CpuContext& ctx, uint64_t address, std::string& out) {
    out.clear();
    if (address == 0) return false;
    for (uint64_t index = 0; index < Detail::kMaxString; ++index) {
        uint8_t byte = 0;
        if (!ctx.Memory().TryRead(address + index, &byte, 1)) return false;
        if (byte == 0) return true;
        out.push_back(static_cast<char>(byte));
    }
    return false;
}

/// Narrow sprintf with checked guest writes. It supports the conversion set
/// the retail CRT startup/logging paths use; unsupported conversions are
/// copied literally instead of being guessed or dropped.
inline int Sprintf(CpuContext& ctx) {
    const uint64_t destination = ctx[CpuRegister::Rdi];
    const uint64_t formatAddress = ctx[CpuRegister::Rsi];
    if (destination == 0) return Detail::Invalid(ctx);
    std::string format;
    if (!ReadCString(ctx, formatAddress, format)) return Detail::MemoryFault(ctx);
    const CpuRegister integerRegisters[] = {
        CpuRegister::Rdx, CpuRegister::Rcx, CpuRegister::R8, CpuRegister::R9,
    };
    size_t integerIndex = 0;
    size_t vectorIndex = 0;
    size_t stackIndex = 0;
    const uint64_t stackPointer = ctx[CpuRegister::Rsp];
    auto nextInteger = [&]() -> uint64_t {
        if (integerIndex < std::size(integerRegisters)) {
            return ctx[integerRegisters[integerIndex++]];
        }
        uint8_t raw[8]{};
        if (!ctx.Memory().TryRead(stackPointer + 8 + stackIndex++ * 8, raw, sizeof(raw))) return 0;
        uint64_t value = 0;
        std::memcpy(&value, raw, sizeof(value));
        return value;
    };
    auto nextDouble = [&]() -> double {
        uint64_t low = 0, high = 0;
        if (vectorIndex < 8) {
            ctx.GetXmmRegister(static_cast<int>(vectorIndex++), low, high);
        } else {
            uint8_t raw[8]{};
            if (!ctx.Memory().TryRead(stackPointer + 8 + stackIndex++ * 8, raw, sizeof(raw))) return 0.0;
            std::memcpy(&low, raw, sizeof(low));
        }
        double value = 0.0;
        std::memcpy(&value, &low, sizeof(value));
        return value;
    };

    std::string rendered;
    for (size_t index = 0; index < format.size(); ++index) {
        if (format[index] != '%' || index + 1 >= format.size()) {
            rendered.push_back(format[index]);
            continue;
        }
        if (format[index + 1] == '%') {
            rendered.push_back('%');
            ++index;
            continue;
        }
        size_t cursor = index + 1;
        std::string flags;
        bool leftAlign = false;
        while (cursor < format.size()) {
            const char flag = format[cursor];
            if (flag == '-' || flag == '0' || flag == '#' || flag == '+' || flag == ' ') {
                flags.push_back(flag);
                if (flag == '-') leftAlign = true;
                ++cursor;
            } else break;
        }
        int width = 0;
        if (cursor < format.size() && format[cursor] == '*') {
            width = static_cast<int>(nextInteger());
            if (width < 0) { leftAlign = true; width = -width; }
            ++cursor;
        } else {
            while (cursor < format.size() && format[cursor] >= '0' && format[cursor] <= '9') {
                width = width * 10 + (format[cursor] - '0');
                ++cursor;
            }
        }
        int precision = -1;
        if (cursor < format.size() && format[cursor] == '.') {
            ++cursor;
            precision = 0;
            if (cursor < format.size() && format[cursor] == '*') {
                precision = static_cast<int>(nextInteger());
                ++cursor;
            } else {
                while (cursor < format.size() && format[cursor] >= '0' && format[cursor] <= '9') {
                    precision = precision * 10 + (format[cursor] - '0');
                    ++cursor;
                }
            }
        }
        std::string length;
        while (cursor < format.size()) {
            const char unit = format[cursor];
            if (unit == 'l' || unit == 'h' || unit == 'z' || unit == 'j' || unit == 't' || unit == 'L') {
                length.push_back(unit);
                ++cursor;
            } else break;
        }
        if (cursor >= format.size()) break;
        const char conversion = format[cursor];
        index = cursor;
        if (conversion == 's') {
            std::string text;
            if (!ReadBoundedCString(ctx, nextInteger(), text)) text = "(null)";
            if (precision >= 0 && text.size() > static_cast<size_t>(precision)) {
                text.resize(static_cast<size_t>(precision));
            }
            if (width > static_cast<int>(text.size())) {
                const size_t padding = static_cast<size_t>(width) - text.size();
                if (leftAlign) text.append(padding, ' ');
                else text.insert(0, padding, ' ');
            }
            rendered += text;
            continue;
        }
        if (conversion == 'c') {
            rendered.push_back(static_cast<char>(nextInteger() & 0xFF));
            continue;
        }
        if (conversion == 'p') {
            char buffer[64]{};
            std::snprintf(buffer, sizeof(buffer), "0x%llx",
                static_cast<unsigned long long>(nextInteger()));
            rendered += buffer;
            continue;
        }
        if (conversion == 'd' || conversion == 'i' || conversion == 'u' ||
            conversion == 'x' || conversion == 'X' || conversion == 'o') {
            const bool isSigned = conversion == 'd' || conversion == 'i';
            const bool wideArgument = length == "l" || length == "ll" || length == "z" ||
                length == "j" || length == "t";
            const uint64_t raw = nextInteger();
            const long long value = isSigned
                ? (wideArgument ? static_cast<long long>(raw)
                                : static_cast<long long>(static_cast<int32_t>(raw)))
                : 0;
            std::string spec = "%";
            spec += flags;
            if (width > 0) spec += std::to_string(width);
            if (precision >= 0) spec += "." + std::to_string(precision);
            spec += "ll";
            spec.push_back(conversion);
            char buffer[128]{};
            if (isSigned) {
                std::snprintf(buffer, sizeof(buffer), spec.c_str(), value);
            } else {
                std::snprintf(buffer, sizeof(buffer), spec.c_str(),
                    static_cast<unsigned long long>(raw));
            }
            rendered += buffer;
            continue;
        }
        if (conversion == 'f' || conversion == 'F' || conversion == 'e' ||
            conversion == 'E' || conversion == 'g' || conversion == 'G') {
            std::string spec = "%";
            spec += flags;
            if (width > 0) spec += std::to_string(width);
            if (precision >= 0) spec += "." + std::to_string(precision);
            spec.push_back(conversion);
            char buffer[256]{};
            std::snprintf(buffer, sizeof(buffer), spec.c_str(), nextDouble());
            rendered += buffer;
            continue;
        }
        rendered.push_back('%');
        rendered += length;
        rendered.push_back(conversion);
    }

    // sprintf has no capacity argument. Bound the write to a diagnostic-safe
    // maximum and fail closed on the first unwritable guest byte.
    constexpr size_t kMaxSprintfBytes = 1ull << 20;
    if (rendered.size() > kMaxSprintfBytes) return Detail::Invalid(ctx);
    for (size_t index = 0; index < rendered.size(); ++index) {
        const uint8_t byte = static_cast<uint8_t>(rendered[index]);
        if (!ctx.Memory().TryWrite(destination + index, &byte, 1)) {
            return Detail::MemoryFault(ctx);
        }
    }
    const uint8_t zero = 0;
    if (!ctx.Memory().TryWrite(destination + rendered.size(), &zero, 1)) {
        return Detail::MemoryFault(ctx);
    }
    ctx.SetReg(CpuRegister::Rax, rendered.size());
    return 0;
}

/// Bounded C11 vsprintf_s. The guest va_list is the SysV x86-64
/// __va_list_tag array: gp_offset, fp_offset, overflow_arg_area and
/// reg_save_area. Arguments are read from the guest save area; no host
/// va_list or host pointer is exposed.
inline int VsprintfS(CpuContext& ctx) {
    const uint64_t destination = ctx[CpuRegister::Rdi];
    const uint64_t destinationSize = ctx[CpuRegister::Rsi];
    const uint64_t formatAddress = ctx[CpuRegister::Rdx];
    const uint64_t vaListAddress = ctx[CpuRegister::Rcx];
    if (destination == 0 || destinationSize == 0 || formatAddress == 0 ||
        vaListAddress == 0) {
        return Detail::Invalid(ctx);
    }
    std::string format;
    if (!ReadCString(ctx, formatAddress, format)) return Detail::MemoryFault(ctx);

    uint8_t tag[24]{};
    if (!ctx.Memory().TryRead(vaListAddress, tag, sizeof(tag))) {
        return Detail::MemoryFault(ctx);
    }
    uint32_t gpOffset = 0;
    uint32_t fpOffset = 0;
    uint64_t overflowArea = 0;
    uint64_t registerSaveArea = 0;
    std::memcpy(&gpOffset, tag + 0, sizeof(gpOffset));
    std::memcpy(&fpOffset, tag + 4, sizeof(fpOffset));
    std::memcpy(&overflowArea, tag + 8, sizeof(overflowArea));
    std::memcpy(&registerSaveArea, tag + 16, sizeof(registerSaveArea));

    auto readWord = [&](uint64_t address, uint64_t& value) {
        return ctx.Memory().TryRead(address, reinterpret_cast<uint8_t*>(&value), sizeof(value));
    };
    auto nextInteger = [&]() -> uint64_t {
        uint64_t value = 0;
        if (gpOffset < 48 && registerSaveArea != 0) {
            const uint64_t address = registerSaveArea + gpOffset;
            gpOffset += 8;
            if (readWord(address, value)) return value;
        } else if (overflowArea != 0) {
            const uint64_t address = overflowArea;
            overflowArea += 8;
            if (readWord(address, value)) return value;
        }
        return 0;
    };
    auto nextDouble = [&]() -> double {
        uint64_t bits = 0;
        if (fpOffset < 176 && registerSaveArea != 0) {
            const uint64_t address = registerSaveArea + fpOffset;
            fpOffset += 16;
            if (!readWord(address, bits)) return 0.0;
        } else if (overflowArea != 0) {
            const uint64_t address = overflowArea;
            overflowArea += 8;
            if (!readWord(address, bits)) return 0.0;
        }
        double value = 0.0;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    };

    std::string rendered;
    for (size_t index = 0; index < format.size(); ++index) {
        if (format[index] != '%' || index + 1 >= format.size()) {
            rendered.push_back(format[index]);
            continue;
        }
        if (format[index + 1] == '%') {
            rendered.push_back('%');
            ++index;
            continue;
        }
        size_t cursor = index + 1;
        std::string flags;
        bool leftAlign = false;
        while (cursor < format.size()) {
            const char flag = format[cursor];
            if (flag == '-' || flag == '0' || flag == '#' || flag == '+' || flag == ' ') {
                flags.push_back(flag);
                if (flag == '-') leftAlign = true;
                ++cursor;
            } else break;
        }
        int width = 0;
        if (cursor < format.size() && format[cursor] == '*') {
            width = static_cast<int>(nextInteger());
            if (width < 0) { leftAlign = true; width = -width; }
            ++cursor;
        } else {
            while (cursor < format.size() && format[cursor] >= '0' && format[cursor] <= '9') {
                width = width * 10 + (format[cursor] - '0');
                ++cursor;
            }
        }
        int precision = -1;
        if (cursor < format.size() && format[cursor] == '.') {
            ++cursor;
            precision = 0;
            if (cursor < format.size() && format[cursor] == '*') {
                precision = static_cast<int>(nextInteger());
                ++cursor;
            } else {
                while (cursor < format.size() && format[cursor] >= '0' && format[cursor] <= '9') {
                    precision = precision * 10 + (format[cursor] - '0');
                    ++cursor;
                }
            }
        }
        std::string length;
        while (cursor < format.size()) {
            const char unit = format[cursor];
            if (unit == 'l' || unit == 'h' || unit == 'z' || unit == 'j' || unit == 't' || unit == 'L') {
                length.push_back(unit);
                ++cursor;
            } else break;
        }
        if (cursor >= format.size()) break;
        const char conversion = format[cursor];
        index = cursor;
        if (conversion == 's') {
            std::string text;
            if (!ReadBoundedCString(ctx, nextInteger(), text)) text = "(null)";
            if (precision >= 0 && text.size() > static_cast<size_t>(precision)) {
                text.resize(static_cast<size_t>(precision));
            }
            if (width > static_cast<int>(text.size())) {
                const size_t padding = static_cast<size_t>(width) - text.size();
                if (leftAlign) text.append(padding, ' ');
                else text.insert(0, padding, ' ');
            }
            rendered += text;
            continue;
        }
        if (conversion == 'c') {
            rendered.push_back(static_cast<char>(nextInteger() & 0xFF));
            continue;
        }
        if (conversion == 'p') {
            char buffer[64]{};
            std::snprintf(buffer, sizeof(buffer), "0x%llx",
                static_cast<unsigned long long>(nextInteger()));
            rendered += buffer;
            continue;
        }
        if (conversion == 'd' || conversion == 'i' || conversion == 'u' ||
            conversion == 'x' || conversion == 'X' || conversion == 'o') {
            const bool isSigned = conversion == 'd' || conversion == 'i';
            const bool wideArgument = length == "l" || length == "ll" || length == "z" ||
                length == "j" || length == "t";
            const uint64_t raw = nextInteger();
            const long long value = isSigned
                ? (wideArgument ? static_cast<long long>(raw)
                                : static_cast<long long>(static_cast<int32_t>(raw)))
                : 0;
            std::string spec = "%";
            spec += flags;
            if (width > 0) spec += std::to_string(width);
            if (precision >= 0) spec += "." + std::to_string(precision);
            spec += "ll";
            spec.push_back(conversion);
            char buffer[128]{};
            if (isSigned) std::snprintf(buffer, sizeof(buffer), spec.c_str(), value);
            else std::snprintf(buffer, sizeof(buffer), spec.c_str(),
                static_cast<unsigned long long>(raw));
            rendered += buffer;
            continue;
        }
        if (conversion == 'f' || conversion == 'F' || conversion == 'e' ||
            conversion == 'E' || conversion == 'g' || conversion == 'G') {
            std::string spec = "%";
            spec += flags;
            if (width > 0) spec += std::to_string(width);
            if (precision >= 0) spec += "." + std::to_string(precision);
            spec.push_back(conversion);
            char buffer[256]{};
            std::snprintf(buffer, sizeof(buffer), spec.c_str(), nextDouble());
            rendered += buffer;
            continue;
        }
        rendered.push_back('%');
        rendered += length;
        rendered.push_back(conversion);
    }

    if (rendered.size() + 1 > destinationSize) {
        const uint8_t zero = 0;
        (void)ctx.Memory().TryWrite(destination, &zero, 1);
        ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(-1));
        return -1;
    }
    for (size_t index = 0; index < rendered.size(); ++index) {
        const uint8_t byte = static_cast<uint8_t>(rendered[index]);
        if (!ctx.Memory().TryWrite(destination + index, &byte, 1)) {
            return Detail::MemoryFault(ctx);
        }
    }
    const uint8_t zero = 0;
    if (!ctx.Memory().TryWrite(destination + rendered.size(), &zero, 1)) {
        return Detail::MemoryFault(ctx);
    }
    ctx.SetReg(CpuRegister::Rax, rendered.size());
    return 0;
}

inline int Printf(CpuContext& ctx) {
    std::string format;
    if (!ReadCString(ctx, ctx[CpuRegister::Rdi], format)) return Detail::MemoryFault(ctx);
    const CpuRegister integerRegisters[] = {
        CpuRegister::Rsi, CpuRegister::Rdx, CpuRegister::Rcx,
        CpuRegister::R8, CpuRegister::R9,
    };
    size_t registerIndex = 0;
    size_t stackIndex = 0;
    const uint64_t stackPointer = ctx[CpuRegister::Rsp];
    auto nextInteger = [&]() -> uint64_t {
        if (registerIndex < std::size(integerRegisters)) {
            return ctx[integerRegisters[registerIndex++]];
        }
        uint8_t raw[8]{};
        const uint64_t address = stackPointer + 8 + stackIndex++ * 8;
        if (!ctx.Memory().TryRead(address, raw, sizeof(raw))) return 0;
        uint64_t value = 0;
        std::memcpy(&value, raw, sizeof(value));
        return value;
    };
    std::string rendered;
    for (size_t index = 0; index < format.size(); ++index) {
        if (format[index] != '%' || index + 1 >= format.size()) {
            rendered.push_back(format[index]);
            continue;
        }
        if (format[index + 1] == '%') {
            rendered.push_back('%');
            ++index;
            continue;
        }
        size_t cursor = index + 1;
        bool leftAlign = false, zeroPad = false, alternate = false;
        while (cursor < format.size()) {
            if (format[cursor] == '-') leftAlign = true;
            else if (format[cursor] == '0') zeroPad = true;
            else if (format[cursor] == '#') alternate = true;
            else if (format[cursor] == '+' || format[cursor] == ' ') {}
            else break;
            ++cursor;
        }
        unsigned width = 0;
        while (cursor < format.size() && format[cursor] >= '0' && format[cursor] <= '9') {
            width = width * 10 + static_cast<unsigned>(format[cursor] - '0');
            ++cursor;
        }
        int precision = -1;
        if (cursor < format.size() && format[cursor] == '.') {
            ++cursor;
            precision = 0;
            while (cursor < format.size() && format[cursor] >= '0' && format[cursor] <= '9') {
                precision = precision * 10 + static_cast<int>(format[cursor] - '0');
                ++cursor;
            }
        }
        bool longLong = false;
        while (cursor < format.size() &&
               (format[cursor] == 'l' || format[cursor] == 'h' || format[cursor] == 'z' ||
                format[cursor] == 'j' || format[cursor] == 't')) {
            if (format[cursor] == 'l' && cursor + 1 < format.size() && format[cursor + 1] == 'l') {
                longLong = true;
                ++cursor;
            }
            ++cursor;
        }
        if (cursor >= format.size()) break;
        const char conversion = format[cursor];
        index = cursor;
        if (conversion == 's') {
            std::string text;
            if (!ReadCString(ctx, nextInteger(), text)) text = "(null)";
            if (precision >= 0 && text.size() > static_cast<size_t>(precision)) text.resize(precision);
            if (width > text.size()) {
                const size_t padding = width - text.size();
                if (leftAlign) text.append(padding, ' ');
                else text.insert(text.begin(), padding, ' ');
            }
            rendered += text;
        } else if (conversion == 'c') {
            rendered.push_back(static_cast<char>(nextInteger() & 0xFF));
        } else if (conversion == 'd' || conversion == 'i' || conversion == 'u' ||
                   conversion == 'x' || conversion == 'X' || conversion == 'o' || conversion == 'p') {
            uint64_t value = nextInteger();
            char buffer[96]{};
            if (conversion == 'd' || conversion == 'i') {
                const int64_t signedValue = longLong ? static_cast<int64_t>(value)
                    : static_cast<int64_t>(static_cast<int32_t>(value));
                std::snprintf(buffer, sizeof(buffer), "%lld", static_cast<long long>(signedValue));
            } else if (conversion == 'p') {
                std::snprintf(buffer, sizeof(buffer), "0x%llx", static_cast<unsigned long long>(value));
            } else if (conversion == 'o') {
                std::snprintf(buffer, sizeof(buffer), "%llo", static_cast<unsigned long long>(value));
            } else if (conversion == 'X') {
                std::snprintf(buffer, sizeof(buffer), "%llX", static_cast<unsigned long long>(value));
            } else if (conversion == 'x') {
                std::snprintf(buffer, sizeof(buffer), "%llx", static_cast<unsigned long long>(value));
            } else {
                std::snprintf(buffer, sizeof(buffer), "%llu", static_cast<unsigned long long>(value));
            }
            std::string digits = buffer;
            if (alternate && (conversion == 'x' || conversion == 'X') && digits != "0") {
                digits.insert(digits.begin(), conversion);
                digits.insert(digits.begin(), '0');
            }
            if (width > digits.size()) {
                const char fill = zeroPad && !leftAlign ? '0' : ' ';
                const size_t padding = width - digits.size();
                if (leftAlign) digits.append(padding, fill);
                else digits = std::string(padding, fill) + digits;
            }
            rendered += digits;
        } else {
            rendered.push_back('%');
            rendered.push_back(conversion);
        }
    }
    std::fwrite(rendered.data(), 1, rendered.size(), stdout);
    std::fflush(stdout);
    ctx.SetReg(CpuRegister::Rax, rendered.size());
    return 0;
}

inline uint64_t FindFreeGuestRange(CpuContext& ctx, uint64_t requested,
                                   uint64_t length, uint64_t alignment) {
    if (length == 0 || alignment == 0 || (alignment & (alignment - 1)) != 0) return 0;
    constexpr uint64_t kSparseBase = 0x4000000000ull;
    constexpr uint64_t kLimit = 0xFC00000000ull;
    uint64_t candidate = (std::max)(requested, kSparseBase);
    if (candidate > kLimit || length > kLimit - candidate) return 0;
    candidate = (candidate + alignment - 1) & ~(alignment - 1);
    if (candidate == 0 || candidate > kLimit || length > kLimit - candidate) return 0;

    auto regions = ctx.Memory().SnapshotRegions();
    std::sort(regions.begin(), regions.end(),
        [](const auto& left, const auto& right) {
            return left.virtualAddress < right.virtualAddress;
        });
    for (const auto& region : regions) {
        if (region.memorySize == 0 || region.virtualAddress > UINT64_MAX - region.memorySize) continue;
        const uint64_t regionEnd = region.virtualAddress + region.memorySize;
        if (regionEnd <= candidate) continue;
        if (region.virtualAddress >= candidate + length) break;
        if (regionEnd > kLimit) return 0;
        candidate = (regionEnd + alignment - 1) & ~(alignment - 1);
        if (candidate == 0 || candidate > kLimit || length > kLimit - candidate) return 0;
    }
    return candidate;
}

inline int ReserveVirtualRange(CpuContext& ctx) {
    const uint64_t pointer = ctx[CpuRegister::Rdi];
    const uint64_t length = ctx[CpuRegister::Rsi];
    const uint64_t flags = ctx[CpuRegister::Rdx];
    uint64_t alignment = ctx[CpuRegister::Rcx];
    if (pointer == 0 || length == 0) return Detail::Invalid(ctx);
    uint8_t raw[8]{};
    if (!ctx.Memory().TryRead(pointer, raw, sizeof(raw))) return Detail::MemoryFault(ctx);
    uint64_t requested = 0;
    std::memcpy(&requested, raw, sizeof(requested));
    if (alignment == 0) alignment = 0x4000;
    if (alignment < 0x4000) alignment = 0x4000;
    const bool fixed = (flags & 0x0010u) != 0;
    const bool noOverwrite = (flags & 0x0080u) != 0;
    uint64_t selected = 0;
    if (fixed) {
        if (requested == 0 || (requested & (alignment - 1)) != 0 ||
            length > UINT64_MAX - requested) return Detail::Invalid(ctx);
        selected = requested;
        if (!noOverwrite) {
            // A fixed reservation without SCE_KERNEL_MAP_NO_OVERWRITE (0x80)
            // replaces overlapping guest regions. SharpEmu
            // BackedMappings.cs:648-695, Kyty memory.cpp:2517-2570 and shadPS4
            // vm_map.cpp:292-309 all allow the replacement.
            const uint64_t selectedEnd = selected + length;
            const auto regions = ctx.Memory().SnapshotRegions();
            for (const auto& region : regions) {
                if (region.memorySize == 0 || region.virtualAddress > UINT64_MAX - region.memorySize) continue;
                const uint64_t regionStart = region.virtualAddress;
                const uint64_t regionEnd = regionStart + region.memorySize;
                if (regionEnd <= selected || regionStart >= selectedEnd) continue;
                const uint64_t overlapStart = (std::max)(regionStart, selected);
                const uint64_t overlapEnd = (std::min)(regionEnd, selectedEnd);
                if (overlapEnd > overlapStart &&
                    !ctx.Memory().UnmapSourced(overlapStart, overlapEnd - overlapStart,
                                               "ReserveVirtualRange")) {
                    return ctx.SetReturn(static_cast<int>(static_cast<int32_t>(0x8002000C)));
                }
            }
        }
    } else {
        selected = FindFreeGuestRange(ctx, requested, length, alignment);
        if (selected == 0) {
            return ctx.SetReturn(static_cast<int>(static_cast<int32_t>(0x8002000C)));
        }
    }
    try {
        // A guest reservation is address space only. Do not commit host pages
        // and never fall back to an eager Map: some titles reserve hundreds of
        // GiB that they map in small pieces later.
        if (!ctx.Memory().ReserveSourced(selected, length, "ReserveVirtualRange")) {
            return ctx.SetReturn(static_cast<int>(static_cast<int32_t>(0x8002000C)));
        }
    } catch (const std::exception&) {
        return ctx.SetReturn(static_cast<int>(static_cast<int32_t>(0x8002000C)));
    }
    std::memcpy(raw, &selected, sizeof(selected));
    if (!ctx.Memory().TryWrite(pointer, raw, sizeof(raw))) return Detail::MemoryFault(ctx);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

// Diagnostic wrapper: records the hint before the handler runs and the
// selected base after it, together with the guest caller location.
inline int TracedReserveVirtualRange(CpuContext& ctx) {
    const uint64_t pointer = ctx.GetReg(CpuRegister::Rdi);
    const uint64_t length = ctx.GetReg(CpuRegister::Rsi);
    const uint64_t flags = ctx.GetReg(CpuRegister::Rdx);
    const uint64_t alignment = ctx.GetReg(CpuRegister::Rcx);
    uint64_t before = 0;
    const bool beforeValid = pointer != 0 && ctx.TryReadUInt64(pointer, before);
    const int result = ReserveVirtualRange(ctx);
    if (Detail::DirectTraceEnabled()) {
        uint64_t after = 0;
        const bool afterValid = pointer != 0 && ctx.TryReadUInt64(pointer, after);
        char args[256]{};
        char outcome[200]{};
        std::snprintf(args, sizeof(args),
            "requested=0x%llx requestedValid=%d length=0x%llx flags=0x%llx alignment=0x%llx",
            static_cast<unsigned long long>(before), beforeValid ? 1 : 0,
            static_cast<unsigned long long>(length),
            static_cast<unsigned long long>(flags),
            static_cast<unsigned long long>(alignment));
        std::snprintf(outcome, sizeof(outcome),
            "ret=0x%llx selected=0x%llx selectedValid=%d",
            static_cast<unsigned long long>(ctx[CpuRegister::Rax]),
            static_cast<unsigned long long>(after), afterValid ? 1 : 0);
        Detail::TraceDirectCall(ctx, "sceKernelReserveVirtualRange", args, outcome);
    }
    return result;
}

inline uint64_t AllocateGuestRange(CpuContext& ctx, uint64_t length, uint64_t alignment,
                                   uint64_t base, uint64_t limit) {
    if (length == 0) return 0;
    if (alignment == 0) alignment = 0x4000;
    if (alignment < 0x1000) alignment = 0x1000;
    std::lock_guard<std::mutex> lock(Detail::GuestRangeMutex());
    uint64_t& next = Detail::GuestRangeNext();
    if (next == 0) next = base;
    uint64_t selected = (next + alignment - 1) & ~(alignment - 1);
    if (selected < base || selected > limit || length > limit - selected) return 0;
    try {
        const auto flags = Layra::Core::Loader::ProgramHeaderFlags::Read |
            Layra::Core::Loader::ProgramHeaderFlags::Write;
        ctx.Memory().MapSourced(selected, length, 0, nullptr, 0, flags,
                                static_cast<uint32_t>(flags), 0, "MapDirect");
    } catch (const std::exception&) {
        return 0;
    }
    next = selected + length;
    return selected;
}

inline int AllocateMainDirectMemory(CpuContext& ctx) {
    const uint64_t length = ctx[CpuRegister::Rdi];
    const uint64_t alignment = ctx[CpuRegister::Rsi];
    const uint64_t outAddress = ctx[CpuRegister::Rcx];
    if (outAddress == 0 || length == 0) return Detail::Invalid(ctx);
    // Match the reference hint-less mapping base (Kyty GUEST_DEFAULT_MAP_BASE);
    // Sony libc expects direct-memory heap mappings at or above this address.
    constexpr uint64_t kDirectBase = 0x0000000200000000ull;
    constexpr uint64_t kDirectLimit = 0x0000000600000000ull;
    const uint64_t selected = AllocateGuestRange(ctx, length, alignment, kDirectBase, kDirectLimit);
    if (selected == 0) {
        ctx.SetReg(CpuRegister::Rax, 0);
        return static_cast<int>(OrbisGen2Result::ORBIS_GEN2_ERROR_TRY_AGAIN);
    }
    if (!Detail::Write(ctx, outAddress, &selected, sizeof(selected))) {
        return Detail::MemoryFault(ctx);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline bool RangeMapped(CpuContext& ctx, uint64_t address, uint64_t length) {
    for (const auto& region : ctx.Memory().SnapshotRegions()) {
        if (address >= region.virtualAddress &&
            address - region.virtualAddress < region.memorySize &&
            length <= region.memorySize - (address - region.virtualAddress)) return true;
    }
    return false;
}

inline int MapDirectMemory(CpuContext& ctx) {
    const uint64_t pointer = ctx[CpuRegister::Rdi];
    const uint64_t length = ctx[CpuRegister::Rsi];
    const uint64_t flags = ctx[CpuRegister::Rcx];
    if (pointer == 0 || length == 0) return Detail::Invalid(ctx);
    uint8_t raw[8]{};
    if (!ctx.Memory().TryRead(pointer, raw, sizeof(raw))) return Detail::MemoryFault(ctx);
    uint64_t requested = 0;
    std::memcpy(&requested, raw, sizeof(requested));
    constexpr uint64_t kDirectBase = 0x0000000200000000ull;
    constexpr uint64_t kDirectLimit = 0x0000000600000000ull;
    uint64_t selected = requested;
    if (selected == 0 || (flags & 0x0010u) == 0) {
        // A non-fixed hint is advisory; use the requested address when it is
        // free, otherwise allocate from the direct-memory aperture.
        if (selected == 0 || RangeMapped(ctx, selected, length)) {
            const uint64_t allocated = AllocateGuestRange(
                ctx, length, ctx[CpuRegister::R9], kDirectBase, kDirectLimit);
            if (allocated != 0) selected = allocated;
        }
    }
    if (selected == 0 || length > UINT64_MAX - selected) return Detail::Invalid(ctx);
    if (!RangeMapped(ctx, selected, length)) {
        try {
            const auto mappingFlags = Layra::Core::Loader::ProgramHeaderFlags::Read |
                Layra::Core::Loader::ProgramHeaderFlags::Write;
            ctx.Memory().MapSourced(selected, length, 0, nullptr, 0, mappingFlags,
                                    static_cast<uint32_t>(mappingFlags), 0, "MapDirect");
        } catch (const std::exception&) {
            return static_cast<int>(static_cast<int32_t>(0x8002000C));
        }
    }
    std::memcpy(raw, &selected, sizeof(selected));
    if (!ctx.Memory().TryWrite(pointer, raw, sizeof(raw))) return Detail::MemoryFault(ctx);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int GetDirectMemorySize(CpuContext& ctx) {
    // The guest-visible direct memory window is fixed by the emulator's
    // address-space layout; SharpEmu reports the same 16 MiB window. Startup
    // code derives heap and zero-fill lengths from this value and treats a
    // failure return as a negative length.
    constexpr uint64_t kDirectMemoryBytes = 16ull * 1024ull * 1024ull;
    ctx.SetReg(CpuRegister::Rax, kDirectMemoryBytes);
    return 0;
}

namespace Detail {
constexpr uint64_t kDirectMemoryBytes = 16ull * 1024ull * 1024ull;
constexpr uint64_t kDirectVirtualBase = 0x0000000200000000ull;
constexpr uint64_t kDirectVirtualLimit = 0x0000000600000000ull;

struct DirectAllocation {
    uint64_t physical = 0;
    uint64_t length = 0;
    uint64_t virtualAddress = 0;
    uint64_t virtualLength = 0;
    bool mapped = false;
};

inline std::mutex& DirectMutex() {
    static std::mutex value;
    return value;
}
inline std::vector<DirectAllocation>& DirectAllocations() {
    static std::vector<DirectAllocation> value;
    return value;
}
inline uint64_t& DirectNextPhysical() {
    static uint64_t value = 0;
    return value;
}
} // namespace Detail

/// Allocates an offset in the emulator's 16 MiB direct-memory pool. The value
/// is a real offset into that pool, not a host or guest pointer. The matching
/// sceKernelMapNamedDirectMemory call binds it to a guest virtual range.
inline int AllocateDirectMemory(CpuContext& ctx) {
    const int64_t searchStart = static_cast<int64_t>(ctx[CpuRegister::Rdi]);
    const int64_t searchEnd = static_cast<int64_t>(ctx[CpuRegister::Rsi]);
    const uint64_t length = ctx[CpuRegister::Rdx];
    uint64_t alignment = ctx[CpuRegister::Rcx];
    const uint64_t outAddress = ctx[CpuRegister::R9];
    if (length == 0 || outAddress == 0 || searchStart < 0) return Detail::Invalid(ctx);
    if (alignment == 0) alignment = 0x4000;
    if (alignment < 0x1000) alignment = 0x1000;
    const uint64_t limit = (searchEnd > 0 && static_cast<uint64_t>(searchEnd) < Detail::kDirectMemoryBytes)
        ? static_cast<uint64_t>(searchEnd) : Detail::kDirectMemoryBytes;
    uint64_t selected = 0;
    {
        std::lock_guard<std::mutex> lock(Detail::DirectMutex());
        std::vector<std::pair<uint64_t, uint64_t>> used;
        for (const auto& allocation : Detail::DirectAllocations()) {
            used.push_back({allocation.physical, allocation.physical + allocation.length});
        }
        std::sort(used.begin(), used.end());
        const uint64_t start = static_cast<uint64_t>(searchStart);
        if (start > UINT64_MAX - (alignment - 1)) {
            ctx.SetReg(CpuRegister::Rax, 0);
            return static_cast<int>(OrbisGen2Result::ORBIS_GEN2_ERROR_TRY_AGAIN);
        }
        selected = (start + alignment - 1) & ~(alignment - 1);
        for (const auto& [begin, end] : used) {
            if (end <= selected) continue;
            if (selected > UINT64_MAX - length) break;
            if (selected + length <= begin) break;
            if (end > UINT64_MAX - (alignment - 1)) {
                selected = UINT64_MAX;
                break;
            }
            selected = (end + alignment - 1) & ~(alignment - 1);
        }
        if (selected < start || selected > limit || length > limit - selected) {
            ctx.SetReg(CpuRegister::Rax, 0);
            return static_cast<int>(OrbisGen2Result::ORBIS_GEN2_ERROR_TRY_AGAIN);
        }
        Detail::DirectNextPhysical() = (std::max)(Detail::DirectNextPhysical(),
            selected + length);
        Detail::DirectAllocations().push_back({selected, length, 0, 0, false});
    }
    const int64_t physical = static_cast<int64_t>(selected);
    if (!Detail::Write(ctx, outAddress, &physical, sizeof(physical))) {
        return Detail::MemoryFault(ctx);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int AvailableDirectMemorySize(CpuContext& ctx) {
    const uint64_t searchEnd = ctx[CpuRegister::Rsi];
    const uint64_t outAddress = ctx[CpuRegister::Rcx];
    const uint64_t outSize = ctx[CpuRegister::R8];
    if (outAddress == 0 || outSize == 0) return Detail::Invalid(ctx);
    const uint64_t limit = (searchEnd != 0 && searchEnd < Detail::kDirectMemoryBytes)
        ? searchEnd : Detail::kDirectMemoryBytes;
    uint64_t next = 0;
    {
        std::lock_guard<std::mutex> lock(Detail::DirectMutex());
        next = Detail::DirectNextPhysical();
    }
    if (next > limit) next = limit;
    const uint64_t available = limit - next;
    const int64_t offset = static_cast<int64_t>(next);
    if (!Detail::Write(ctx, outAddress, &offset, sizeof(offset)) ||
        !Detail::Write(ctx, outSize, &available, sizeof(available))) {
        return Detail::MemoryFault(ctx);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int MapNamedDirectMemory(CpuContext& ctx) {
    const uint64_t resultPointer = ctx[CpuRegister::Rdi];
    const uint64_t length = ctx[CpuRegister::Rsi];
    const uint64_t protection = ctx[CpuRegister::Rdx];
    const uint64_t flags = ctx[CpuRegister::Rcx];
    const int64_t physical = static_cast<int64_t>(ctx[CpuRegister::R8]);
    uint64_t alignment = ctx[CpuRegister::R9];
    if (resultPointer == 0 || length == 0 || physical < 0) return Detail::Invalid(ctx);
    if (alignment == 0) alignment = 0x4000;
    if (alignment < 0x1000) alignment = 0x1000;
    {
        std::lock_guard<std::mutex> lock(Detail::DirectMutex());
        bool found = false;
        for (auto& allocation : Detail::DirectAllocations()) {
            if (allocation.physical == static_cast<uint64_t>(physical) &&
                length <= allocation.length) {
                allocation.mapped = true;
                allocation.virtualAddress = 0;
                allocation.virtualLength = length;
                found = true;
                break;
            }
        }
        if (!found) {
            ctx.SetReg(CpuRegister::Rax, 0);
            return static_cast<int>(OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
        }
    }
    uint8_t raw[8]{};
    if (!Detail::Read(ctx, resultPointer, raw, sizeof(raw))) return Detail::MemoryFault(ctx);
    uint64_t requested = 0;
    std::memcpy(&requested, raw, sizeof(requested));
    const bool fixed = (flags & 0x0010u) != 0;
    uint64_t selected = requested;
    if (selected == 0 || !fixed) {
        const uint64_t allocated = AllocateGuestRange(ctx, length, alignment,
            Detail::kDirectVirtualBase, Detail::kDirectVirtualLimit);
        if (allocated != 0) selected = allocated;
    }
    if (selected == 0) {
        ctx.SetReg(CpuRegister::Rax, 0);
        return static_cast<int>(OrbisGen2Result::ORBIS_GEN2_ERROR_TRY_AGAIN);
    }
    if (!RangeMapped(ctx, selected, length)) {
        auto mappingFlags = Layra::Core::Loader::ProgramHeaderFlags::Read |
            Layra::Core::Loader::ProgramHeaderFlags::Write;
        if ((protection & 0x4) != 0) mappingFlags = mappingFlags |
            Layra::Core::Loader::ProgramHeaderFlags::Execute;
        try {
            ctx.Memory().MapSourced(selected, length, 0, nullptr, 0, mappingFlags,
                                    static_cast<uint32_t>(mappingFlags), 0, "MapDirect");
        } catch (const std::exception&) {
            ctx.SetReg(CpuRegister::Rax, 0);
            return static_cast<int>(static_cast<int32_t>(0x8002000C));
        }
    }
    std::memcpy(raw, &selected, sizeof(selected));
    if (!Detail::Write(ctx, resultPointer, raw, sizeof(raw))) return Detail::MemoryFault(ctx);
    {
        std::lock_guard<std::mutex> lock(Detail::DirectMutex());
        for (auto& allocation : Detail::DirectAllocations()) {
            if (allocation.physical == static_cast<uint64_t>(physical) &&
                length <= allocation.length) {
                allocation.virtualAddress = selected;
                allocation.virtualLength = length;
                break;
            }
        }
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int ReleaseDirectMemoryImpl(CpuContext& ctx, bool checked) {
    const int64_t physical = static_cast<int64_t>(ctx[CpuRegister::Rdi]);
    const uint64_t length = ctx[CpuRegister::Rsi];
    if (physical < 0 || length == 0) return Detail::Invalid(ctx);
    uint64_t released = 0;
    {
        std::lock_guard<std::mutex> lock(Detail::DirectMutex());
        auto& allocations = Detail::DirectAllocations();
        const auto found = std::find_if(allocations.begin(), allocations.end(),
            [&](const Detail::DirectAllocation& allocation) {
                return allocation.physical == static_cast<uint64_t>(physical) &&
                    (!checked || allocation.length == length);
            });
        if (found == allocations.end()) {
            return static_cast<int>(OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
        }
        released = found->length;
        // Legacy path: a direct release removes the allocation but leaves
        // already-mapped virtual views readable until sceKernelMunmap.
        allocations.erase(found);
    }
    (void)released;
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int ReleaseDirectMemory(CpuContext& ctx) {
    return ReleaseDirectMemoryImpl(ctx, false);
}

inline int CheckedReleaseDirectMemory(CpuContext& ctx) {
    return ReleaseDirectMemoryImpl(ctx, true);
}

inline int Munmap(CpuContext& ctx) {
    const uint64_t address = ctx[CpuRegister::Rdi];
    const uint64_t length = ctx[CpuRegister::Rsi];
    if (address == 0 || length == 0 || (address & 0xFFF) != 0 || (length & 0xFFF) != 0) {
        return Detail::Invalid(ctx);
    }
    if (!ctx.Memory().UnmapSourced(address, length, "Munmap")) {
        ctx.SetReg(CpuRegister::Rax, 0);
        return static_cast<int>(OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }
    {
        std::lock_guard<std::mutex> lock(Detail::DirectMutex());
        for (auto& allocation : Detail::DirectAllocations()) {
            if (allocation.virtualAddress == address) {
                allocation.virtualAddress = 0;
                allocation.virtualLength = 0;
                allocation.mapped = false;
            }
        }
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int AvailableFlexibleMemorySize(CpuContext& ctx) {
    // No flexible-memory pool is mapped by this runtime. Report zero free bytes
    // rather than a made-up capacity; the caller can choose another pool.
    const uint64_t outAddress = ctx[CpuRegister::Rdi];
    if (outAddress == 0) return Detail::Invalid(ctx);
    const uint64_t available = 0;
    if (!Detail::Write(ctx, outAddress, &available, sizeof(available))) {
        return Detail::MemoryFault(ctx);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

namespace DirectV2 {

// Reference layout (SharpEmu GuestMemoryLayout.TitleMemoryBudget): the base
// PS5 title budget is 12,288 MiB direct memory after the 448 MiB flexible
// reserve and the 64 MiB system reservation. PS5 Pro-enhanced titles add
// 1,216 MiB when sce_sys/param.json attribute3 has the Pro Enhanced flag
// (0x00400000). LAYRA_DIRECT_MEMORY_SIZE is a diagnostic-only override
// (bytes, decimal or 0x hex); when unset or invalid the title budget applies.
constexpr uint64_t kBaseDirectBytes = 12288ull * 1024ull * 1024ull;
constexpr uint64_t kProExtraBytes = 1216ull * 1024ull * 1024ull;
constexpr uint64_t kFlexibleBytes = 448ull * 1024ull * 1024ull;
inline uint64_t ParseDirectBytes(uint64_t fallback) {
    const char* text = std::getenv("LAYRA_DIRECT_MEMORY_SIZE");
    if (text == nullptr || text[0] == '\0') return fallback;
    errno = 0;
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(text, &end, 0);
    if (errno != 0 || end == text || *end != '\0' || parsed == 0 ||
        parsed > (std::numeric_limits<uint64_t>::max)() - kFlexibleBytes) {
        return fallback;
    }
    return static_cast<uint64_t>(parsed);
}
inline std::atomic<uint64_t>& DirectBudgetBytes() {
    static std::atomic<uint64_t> value{ParseDirectBytes(kBaseDirectBytes)};
    return value;
}
inline uint64_t DirectBytes() {
    return DirectBudgetBytes().load(std::memory_order_relaxed);
}
inline uint64_t BackingBytes() {
    return DirectBytes() + kFlexibleBytes;
}
constexpr uint64_t kPage = 0x4000;
constexpr uint64_t kVirtualBase = 0x0000000200000000ull;
constexpr uint64_t kVirtualLimit = 0x0000000600000000ull;
constexpr uint64_t kFixed = 0x0010u;
constexpr uint64_t kProtCpuRead = 0x01;
constexpr uint64_t kProtCpuWrite = 0x02;
constexpr uint64_t kProtCpuExec = 0x04;
constexpr uint64_t kProtGpuRead = 0x10;
constexpr uint64_t kProtGpuWrite = 0x20;
constexpr uint64_t kInvalidArgument = 0x80020016ull;
constexpr uint64_t kNoSpace = 0x8002000Cull;
constexpr uint64_t kMemoryFault = 0x8002000Eull;
constexpr uint64_t kNameTooLong = 0x8002003Full;

inline int Fail(CpuContext& ctx, uint64_t code) {
    ctx.SetReg(CpuRegister::Rax, code);
    return 0;
}

struct Allocation {
    uint64_t start = 0;
    uint64_t length = 0;
    int32_t memoryType = 0;
    std::string source;
};

struct ReleasedDirectRange {
    uint64_t start = 0;
    uint64_t length = 0;
    int32_t memoryType = 0;
    uint64_t releaseSequence = 0;
    std::string releaseSource;
    std::string allocationSource;
};

struct View {
    uint64_t virtualAddress = 0;
    uint64_t length = 0;
    uint64_t physical = 0;
    int32_t memoryType = 0;
};

struct FlexibleRegion {
    uint64_t virtualAddress = 0;
    uint64_t length = 0;
    uint64_t backingOffset = 0; // relative to DirectBytes()
};

inline bool EnvFlagEnabled(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}
inline bool ReleaseUnmapAliasesEnabled() {
    return EnvFlagEnabled("LAYRA_RELEASE_UNMAP_ALIASES");
}
inline bool DirectAllocNextFitEnabled() {
    return EnvFlagEnabled("LAYRA_DIRECT_ALLOC_NEXT_FIT");
}

struct Pool {
    std::vector<Allocation> allocations; // sorted by start
    std::vector<std::pair<uint64_t, uint64_t>> freeRanges;
    std::vector<View> views;
    std::vector<FlexibleRegion> flexibleRegions;
    std::vector<std::pair<uint64_t, uint64_t>> flexibleFree;
    // Parts of the flexible backing that no mapping has used yet. They are
    // zero from MEM_COMMIT and need no clear on their first mapping.
    std::vector<std::pair<uint64_t, uint64_t>> flexibleNeverMapped;
    std::vector<ReleasedDirectRange> releasedRanges;
    uint64_t flexibleUsed = 0;
    uint64_t nextFitCursor = 0; // diagnostic next-fit search position
    uint64_t nextReleaseSequence = 0;

    Pool() {
        freeRanges.push_back({0, DirectBytes()});
        flexibleFree.push_back({0, kFlexibleBytes});
        flexibleNeverMapped.push_back({0, kFlexibleBytes});
    }
};

inline std::mutex& PoolMutex() {
    static std::mutex value;
    return value;
}

inline Pool& PoolState() {
    static Pool value;
    return value;
}

inline uint64_t& NextVirtual() {
    static uint64_t value = kVirtualBase;
    return value;
}

inline void ResetDirectMemoryBudget() {
    const uint64_t budget = ParseDirectBytes(kBaseDirectBytes);
    std::lock_guard<std::mutex> lock(PoolMutex());
    DirectBudgetBytes().store(budget, std::memory_order_relaxed);
    PoolState() = Pool();
    NextVirtual() = kVirtualBase;
}

inline void ConfigureTitleBudget(bool supportsPs5Pro) {
    const uint64_t preferred = kBaseDirectBytes + (supportsPs5Pro ? kProExtraBytes : 0);
    const uint64_t budget = ParseDirectBytes(preferred);
    {
        std::lock_guard<std::mutex> lock(PoolMutex());
        DirectBudgetBytes().store(budget, std::memory_order_relaxed);
        PoolState() = Pool();
        NextVirtual() = kVirtualBase;
    }
    LOG_INFO("KERNEL", "Direct memory budget: " +
        std::to_string(budget / (1024ull * 1024ull)) + " MiB (" +
        (supportsPs5Pro ? "PS5 Pro title" : "PS5 base title") + ")");
}

inline bool IsAligned(uint64_t value, uint64_t alignment) {
    return alignment != 0 && (value & (alignment - 1)) == 0;
}

inline bool IsPowerOfTwo(uint64_t value) {
    return value != 0 && (value & (value - 1)) == 0;
}

inline bool AlignUpChecked(uint64_t value, uint64_t alignment, uint64_t& result) {
    if (!IsPowerOfTwo(alignment) || value > UINT64_MAX - (alignment - 1)) return false;
    result = (value + alignment - 1) & ~(alignment - 1);
    return true;
}

inline void AddFreeLocked(uint64_t start, uint64_t length) {
    if (length == 0) return;
    auto& pool = PoolState();
    auto it = pool.freeRanges.begin();
    while (it != pool.freeRanges.end() && it->first < start) ++it;
    if (it != pool.freeRanges.begin()) {
        auto previous = std::prev(it);
        if (previous->first + previous->second == start) {
            start = previous->first;
            length += previous->second;
            it = pool.freeRanges.erase(previous);
        }
    }
    if (it != pool.freeRanges.end() && start + length == it->first) {
        length += it->second;
        it = pool.freeRanges.erase(it);
    }
    pool.freeRanges.insert(it, {start, length});
}

inline void AddFlexibleFreeLocked(uint64_t start, uint64_t length) {
    if (length == 0) return;
    auto& free = PoolState().flexibleFree;
    auto it = free.begin();
    while (it != free.end() && it->first < start) ++it;
    if (it != free.begin()) {
        auto previous = std::prev(it);
        if (previous->first + previous->second == start) {
            start = previous->first;
            length += previous->second;
            it = free.erase(previous);
        }
    }
    if (it != free.end() && start + length == it->first) {
        length += it->second;
        it = free.erase(it);
    }
    free.insert(it, {start, length});
}

// Clear the previously mapped parts of a flexible allocation before it is
// mapped again. Never-mapped parts stay zero from MEM_COMMIT and are skipped.
// Shape follows SharpEmu's FlexibleBackingPool.ClearMappedBefore.
inline bool ClearFlexibleBackingBeforeMapLocked(
    Layra::Core::Memory::IVirtualMemory& memory, uint64_t backingBase,
    uint64_t start, uint64_t size) {
    auto& pool = PoolState();
    const uint64_t end = start + size;
    uint64_t cursor = start;
    for (const auto& range : pool.flexibleNeverMapped) {
        const uint64_t neverStart = range.first;
        const uint64_t neverSize = range.second;
        if (neverSize == 0) continue;
        const uint64_t neverEnd = neverStart + neverSize;
        if (neverEnd <= cursor) continue;
        if (neverStart >= end) break;
        if (neverStart > cursor) {
            if (!memory.ClearBacking(backingBase + cursor, neverStart - cursor)) return false;
        }
        cursor = neverEnd;
        if (cursor >= end) return true;
    }
    if (cursor < end &&
        !memory.ClearBacking(backingBase + cursor, end - cursor)) return false;
    return true;
}

inline void RemoveFlexibleNeverMappedLocked(uint64_t start, uint64_t size) {
    auto& never = PoolState().flexibleNeverMapped;
    const uint64_t end = start + size;
    std::vector<std::pair<uint64_t, uint64_t>> kept;
    kept.reserve(never.size() + 2);
    for (const auto& range : never) {
        const uint64_t rangeStart = range.first;
        const uint64_t rangeEnd = rangeStart + range.second;
        if (rangeEnd <= start || rangeStart >= end) {
            kept.push_back(range);
            continue;
        }
        if (rangeStart < start) kept.push_back({rangeStart, start - rangeStart});
        if (rangeEnd > end) kept.push_back({end, rangeEnd - end});
    }
    never.swap(kept);
}

inline bool TryAllocateFlexibleLocked(uint64_t length, uint64_t& offset) {
    auto& pool = PoolState();
    if (length == 0) return false;
    for (auto it = pool.flexibleFree.begin(); it != pool.flexibleFree.end(); ++it) {
        const uint64_t rangeStart = it->first;
        const uint64_t rangeEnd = rangeStart + it->second;
        uint64_t candidate = 0;
        if (!AlignUpChecked(rangeStart, kPage, candidate)) continue;
        if (candidate > rangeEnd || length > rangeEnd - candidate) continue;
        it = pool.flexibleFree.erase(it);
        if (rangeStart < candidate)
            pool.flexibleFree.insert(it, {rangeStart, candidate - rangeStart});
        if (candidate + length < rangeEnd)
            pool.flexibleFree.insert(it, {candidate + length, rangeEnd - candidate - length});
        pool.flexibleUsed += length;
        offset = candidate;
        return true;
    }
    return false;
}

inline void FreeFlexibleBackingLocked(uint64_t offset, uint64_t length) {
    auto& pool = PoolState();
    if (pool.flexibleUsed >= length) pool.flexibleUsed -= length;
    AddFlexibleFreeLocked(offset, length);
}

inline bool ReleaseFlexibleLocked(uint64_t virtualAddress) {
    auto& pool = PoolState();
    for (auto it = pool.flexibleRegions.begin(); it != pool.flexibleRegions.end(); ++it) {
        if (it->virtualAddress != virtualAddress) continue;
        const FlexibleRegion region = *it;
        pool.flexibleRegions.erase(it);
        FreeFlexibleBackingLocked(region.backingOffset, region.length);
        return true;
    }
    return false;
}

inline bool TryAllocateLocked(uint64_t searchStart, uint64_t searchEnd,
                              uint64_t length, uint64_t alignment,
                              int32_t memoryType, uint64_t& selected,
                              const char* source = nullptr) {
    auto& pool = PoolState();
    if (length == 0 || searchStart >= searchEnd) return false;
    const auto tryWindow = [&](uint64_t windowStart, uint64_t windowEnd) -> bool {
        if (windowStart >= windowEnd) return false;
        for (auto it = pool.freeRanges.begin(); it != pool.freeRanges.end(); ++it) {
            const uint64_t rangeStart = (std::max)(windowStart, it->first);
            const uint64_t rangeEnd = (std::min)(windowEnd, it->first + it->second);
            if (rangeEnd <= rangeStart) continue;
            uint64_t candidate = 0;
            if (!AlignUpChecked(rangeStart, alignment, candidate)) continue;
            if (candidate > rangeEnd || length > rangeEnd - candidate) continue;

            const uint64_t originalStart = it->first;
            const uint64_t originalEnd = originalStart + it->second;
            it = pool.freeRanges.erase(it);
            if (originalStart < candidate) pool.freeRanges.insert(it, {originalStart, candidate - originalStart});
            if (candidate + length < originalEnd) {
                pool.freeRanges.insert(it, {candidate + length, originalEnd - candidate - length});
            }

            Allocation allocation{candidate, length, memoryType,
                source != nullptr ? source : ""};
            auto position = std::lower_bound(pool.allocations.begin(), pool.allocations.end(), candidate,
                [](const Allocation& value, uint64_t address) { return value.start < address; });
            pool.allocations.insert(position, allocation);
            selected = candidate;
            return true;
        }
        return false;
    };
    if (!DirectAllocNextFitEnabled()) {
        return tryWindow(searchStart, searchEnd);
    }
    // Diagnostic next-fit: start at the end of the previous allocation and
    // scan to searchEnd; wrap to searchStart only after searchEnd is reached.
    // A free range before the cursor is reused only after that single wrap.
    const uint64_t cursor = pool.nextFitCursor;
    bool allocated = false;
    if (cursor >= searchStart && cursor < searchEnd) {
        allocated = tryWindow(cursor, searchEnd);
        if (!allocated) allocated = tryWindow(searchStart, cursor);
    } else {
        allocated = tryWindow(searchStart, searchEnd);
    }
    if (!allocated) return false;
    pool.nextFitCursor = selected + length;
    return true;
}

inline bool CoveredLocked(uint64_t start, uint64_t length) {
    const uint64_t directBytes = DirectBytes();
    if (length == 0 || start > directBytes || length > directBytes - start) return false;
    auto& allocations = PoolState().allocations;
    uint64_t current = start;
    const uint64_t end = start + length;
    while (current < end) {
        auto it = std::upper_bound(allocations.begin(), allocations.end(), current,
            [](uint64_t address, const Allocation& value) { return address < value.start; });
        if (it == allocations.begin()) return false;
        --it;
        if (it->start > current || it->start + it->length <= current) return false;
        current = (std::min)(end, it->start + it->length);
    }
    return true;
}

inline void RecordReleasedDirectLocked(uint64_t start, uint64_t length,
                                       const std::string& source) {
    if (length == 0 || start > UINT64_MAX - length) return;
    auto& pool = PoolState();
    const uint64_t end = start + length;
    const uint64_t sequence = ++pool.nextReleaseSequence;
    for (const auto& allocation : pool.allocations) {
        if (allocation.start > UINT64_MAX - allocation.length) continue;
        const uint64_t allocationEnd = allocation.start + allocation.length;
        const uint64_t overlapStart = (std::max)(allocation.start, start);
        const uint64_t overlapEnd = (std::min)(allocationEnd, end);
        if (overlapEnd <= overlapStart) continue;
        ReleasedDirectRange released;
        released.start = overlapStart;
        released.length = overlapEnd - overlapStart;
        released.memoryType = allocation.memoryType;
        released.releaseSequence = sequence;
        released.releaseSource = source;
        released.allocationSource = allocation.source;
        pool.releasedRanges.push_back(std::move(released));
    }
}

inline std::vector<std::string> ConsumeReleasedDirectLocked(uint64_t start,
                                                             uint64_t length,
                                                             int32_t newMemoryType,
                                                             const char* newSource) {
    std::vector<std::string> events;
    if (length == 0 || start > UINT64_MAX - length) return events;
    auto& pool = PoolState();
    const uint64_t end = start + length;
    std::vector<ReleasedDirectRange> kept;
    kept.reserve(pool.releasedRanges.size() + 1);
    for (const auto& released : pool.releasedRanges) {
        if (released.length == 0 || released.start > UINT64_MAX - released.length) continue;
        const uint64_t releasedEnd = released.start + released.length;
        const uint64_t overlapStart = (std::max)(released.start, start);
        const uint64_t overlapEnd = (std::min)(releasedEnd, end);
        if (releasedEnd <= start || released.start >= end) {
            kept.push_back(released);
            continue;
        }
        if (released.start < start) {
            ReleasedDirectRange left = released;
            left.length = start - released.start;
            kept.push_back(std::move(left));
        }
        if (releasedEnd > end) {
            ReleasedDirectRange right = released;
            right.start = end;
            right.length = releasedEnd - end;
            kept.push_back(std::move(right));
        }
        if (overlapEnd <= overlapStart) continue;
        const uint32_t newType = static_cast<uint32_t>(newMemoryType);
        std::ostringstream out;
        out << "ALLOC_REMAP kind=direct overlap=[offset=0x" << std::hex << overlapStart
            << " length=0x" << (overlapEnd - overlapStart) << "] old=[physical=0x"
            << released.start << " length=0x" << released.length
            << " type=0x" << static_cast<uint32_t>(released.memoryType)
            << " source=" << released.releaseSource
            << " allocationSource=" << released.allocationSource
            << " releaseSeq=" << std::dec << released.releaseSequence
            << "] new=[physical=0x" << std::hex << overlapStart
            << " length=0x" << (overlapEnd - overlapStart)
            << " type=0x" << newType << " source=" << newSource << "]";
        events.push_back(out.str());
    }
    pool.releasedRanges.swap(kept);
    return events;
}

inline void RemoveAllocationPiecesLocked(uint64_t start, uint64_t length) {
    auto& allocations = PoolState().allocations;
    std::vector<Allocation> pieces;
    const uint64_t end = start + length;
    auto it = allocations.begin();
    while (it != allocations.end()) {
        const uint64_t allocationStart = it->start;
        const uint64_t allocationEnd = allocationStart + it->length;
        if (allocationEnd <= start) {
            ++it;
            continue;
        }
        if (allocationStart >= end) break;
        if (allocationStart < start) {
            Allocation left = *it;
            left.length = start - allocationStart;
            pieces.push_back(left);
        }
        if (allocationEnd > end) {
            Allocation right = *it;
            right.start = end;
            right.length = allocationEnd - end;
            pieces.push_back(right);
        }
        it = allocations.erase(it);
    }
    for (const auto& piece : pieces) {
        auto position = std::lower_bound(allocations.begin(), allocations.end(), piece.start,
            [](const Allocation& value, uint64_t address) { return value.start < address; });
        allocations.insert(position, piece);
    }
}

inline uint64_t TotalFreeLocked() {
    uint64_t total = 0;
    for (const auto& [start, length] : PoolState().freeRanges) {
        (void)start;
        total += length;
    }
    return total;
}

struct FreePoolStats {
    uint64_t freeBytes = 0;
    uint64_t largestRange = 0;
};

inline FreePoolStats SnapshotFreePoolLocked() {
    FreePoolStats stats;
    for (const auto& [start, length] : PoolState().freeRanges) {
        (void)start;
        stats.freeBytes += length;
        if (length > stats.largestRange) stats.largestRange = length;
    }
    return stats;
}

inline void LogMainDirectAllocation(const char* stage, uint64_t size,
                                    uint64_t alignment, uint64_t effectiveAlignment,
                                    int32_t memoryType, uint64_t outAddress,
                                    uint32_t result, uint64_t selected,
                                    const FreePoolStats& before,
                                    const FreePoolStats& after) {
    char message[512]{};
    std::snprintf(message, sizeof(message),
        "sceKernelAllocateMainDirectMemory stage=%s size=0x%llx alignment=0x%llx "
        "effectiveAlignment=0x%llx memoryType=0x%x out=0x%llx result=0x%x "
        "selected=0x%llx poolFreeBefore=0x%llx poolFreeAfter=0x%llx "
        "largestFreeBefore=0x%llx largestFreeAfter=0x%llx",
        stage,
        static_cast<unsigned long long>(size),
        static_cast<unsigned long long>(alignment),
        static_cast<unsigned long long>(effectiveAlignment),
        static_cast<unsigned>(memoryType & 0xffffffffu),
        static_cast<unsigned long long>(outAddress),
        static_cast<unsigned>(result),
        static_cast<unsigned long long>(selected),
        static_cast<unsigned long long>(before.freeBytes),
        static_cast<unsigned long long>(after.freeBytes),
        static_cast<unsigned long long>(before.largestRange),
        static_cast<unsigned long long>(after.largestRange));
    LOG_INFO("KERNEL", message);
}

inline bool FindAvailableLocked(uint64_t searchStart, uint64_t searchEnd,
                                uint64_t alignment, uint64_t& address, uint64_t& length) {
    address = 0;
    length = 0;
    for (const auto& [start, size] : PoolState().freeRanges) {
        const uint64_t rangeStart = (std::max)(searchStart, start);
        const uint64_t rangeEnd = (std::min)(searchEnd, start + size);
        if (rangeEnd <= rangeStart) continue;
        uint64_t candidate = 0;
        if (!AlignUpChecked(rangeStart, alignment, candidate)) continue;
        if (candidate > rangeEnd) continue;
        const uint64_t available = rangeEnd - candidate;
        if (available > length) {
            address = candidate;
            length = available;
        }
    }
    return length != 0;
}

inline bool DecodeProtection(uint64_t protection, Layra::Core::Loader::ProgramHeaderFlags& flags) {
    // Reference validation: only the low Orbis permission bits participate;
    // titles also pass GPU/cache bits (for example 0xC2) that must be ignored.
    if (protection == 0 || (protection & 0x37) == 0) return false;
    if ((protection & kProtCpuExec) != 0) return false; // direct memory is not executable
    flags = Layra::Core::Loader::ProgramHeaderFlags::None;
    if ((protection & (kProtCpuRead | kProtGpuRead)) != 0)
        flags = flags | Layra::Core::Loader::ProgramHeaderFlags::Read;
    if ((protection & (kProtCpuWrite | kProtGpuWrite)) != 0)
        flags = flags | Layra::Core::Loader::ProgramHeaderFlags::Read |
            Layra::Core::Loader::ProgramHeaderFlags::Write;
    return flags != Layra::Core::Loader::ProgramHeaderFlags::None;
}

inline bool DecodeFlexibleProtection(uint64_t protection,
                                     Layra::Core::Loader::ProgramHeaderFlags& flags) {
    // Reference validation: only the low Orbis permission bits participate;
    // titles also pass GPU/cache bits that must be ignored. Flexible memory may
    // be executable, unlike the direct pool.
    if (protection != 0 && (protection & 0x37) == 0) return false;
    flags = Layra::Core::Loader::ProgramHeaderFlags::None;
    if ((protection & (kProtCpuRead | kProtGpuRead)) != 0)
        flags = flags | Layra::Core::Loader::ProgramHeaderFlags::Read;
    if ((protection & (kProtCpuWrite | kProtGpuWrite)) != 0)
        flags = flags | Layra::Core::Loader::ProgramHeaderFlags::Read |
            Layra::Core::Loader::ProgramHeaderFlags::Write;
    if ((protection & kProtCpuExec) != 0)
        flags = flags | Layra::Core::Loader::ProgramHeaderFlags::Execute;
    return true;
}

inline bool RangeMapped(CpuContext& ctx, uint64_t address, uint64_t length) {
    for (const auto& region : ctx.Memory().SnapshotRegions()) {
        if (address >= region.virtualAddress &&
            address - region.virtualAddress < region.memorySize &&
            length <= region.memorySize - (address - region.virtualAddress)) return true;
    }
    return false;
}

// A fixed direct map with NO_OVERWRITE may replace only untouched address
// space; reservations are not committed and a no-overwrite map over one fails.
inline bool IsFreeRange(CpuContext& ctx, uint64_t address, uint64_t length) {
    if (length == 0 || address > UINT64_MAX - length) return false;
    const uint64_t end = address + length;
    for (const auto& region : ctx.Memory().SnapshotRegions()) {
        if (region.memorySize == 0 || region.virtualAddress > UINT64_MAX - region.memorySize)
            return false;
        if (region.virtualAddress < end && address < region.virtualAddress + region.memorySize)
            return false;
    }
    return true;
}

// A fixed direct map without NO_OVERWRITE may replace any overlap. This helper
// remains for the reservation-aware checks used by non-fixed maps.
inline bool IsFreeOrReserved(CpuContext& ctx, uint64_t address, uint64_t length) {
    if (length == 0 || address > UINT64_MAX - length) return false;
    auto regions = ctx.Memory().SnapshotRegions();
    std::sort(regions.begin(), regions.end(),
        [](const auto& left, const auto& right) {
            return left.virtualAddress < right.virtualAddress;
        });
    const uint64_t end = address + length;
    uint64_t current = address;
    bool overlap = false;
    for (const auto& region : regions) {
        if (region.virtualAddress >= end) break;
        if (region.memorySize == 0 || region.virtualAddress > UINT64_MAX - region.memorySize) return false;
        const uint64_t regionEnd = region.virtualAddress + region.memorySize;
        if (regionEnd <= current) continue;
        overlap = true;
        if (!region.reserved || region.virtualAddress > current) return false;
        current = (std::max)(current, regionEnd);
        if (current >= end) return true;
    }
    return !overlap;
}

inline int GetSize(CpuContext& ctx) {
    ctx.SetReg(CpuRegister::Rax, DirectBytes());
    return 0;
}

inline int AllocateImpl(CpuContext& ctx, const char* operation, uint64_t length,
                        uint64_t alignment, int32_t memoryType, uint64_t outAddress,
                        uint64_t searchStart, uint64_t searchEnd) {
    const bool logMain = operation != nullptr &&
        std::strcmp(operation, "sceKernelAllocateMainDirectMemory") == 0;
    const uint64_t requestedAlignment = alignment;
    if (alignment == 0) alignment = kPage;
    if (length == 0 || outAddress == 0 ||
        !IsPowerOfTwo(alignment) || alignment < 0x1000) {
        if (logMain) {
            FreePoolStats stats{};
            {
                std::lock_guard<std::mutex> lock(PoolMutex());
                stats = SnapshotFreePoolLocked();
            }
            LogMainDirectAllocation("invalid", length, requestedAlignment, alignment,
                memoryType, outAddress, static_cast<uint32_t>(kInvalidArgument), 0,
                stats, stats);
        }
        return Fail(ctx, kInvalidArgument);
    }
    const uint64_t directBytes = DirectBytes();
    if (searchEnd == 0 || searchEnd > directBytes) searchEnd = directBytes;
    if (searchStart >= searchEnd) searchStart = 0;
    uint64_t selected = 0;
    FreePoolStats beforeStats{};
    FreePoolStats afterStats{};
    bool allocated = false;
    std::vector<std::string> reuseEvents;
    {
        std::lock_guard<std::mutex> lock(PoolMutex());
        beforeStats = SnapshotFreePoolLocked();
        allocated = TryAllocateLocked(searchStart, searchEnd, length, alignment,
            memoryType, selected, operation);
        if (allocated) {
            reuseEvents = ConsumeReleasedDirectLocked(selected, length, memoryType,
                operation);
        }
        afterStats = SnapshotFreePoolLocked();
    }
    if (!allocated) {
        // SharpEmu, shadPS4 and Kyty report TRY_AGAIN when the direct
        // memory pool has no fitting range, not NO_SPACE.
        const auto result = static_cast<uint32_t>(
            OrbisGen2Result::ORBIS_GEN2_ERROR_TRY_AGAIN);
        if (logMain) {
            LogMainDirectAllocation("no-space", length, requestedAlignment, alignment,
                memoryType, outAddress, result, 0, beforeStats, afterStats);
        }
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_TRY_AGAIN);
    }
    const bool trace = Detail::DirectTraceEnabled();
    char args[256]{};
    if (trace) {
        std::snprintf(args, sizeof(args),
            "searchStart=0x%llx searchEnd=0x%llx length=0x%llx alignment=0x%llx "
            "memoryType=0x%x out=0x%llx",
            static_cast<unsigned long long>(searchStart),
            static_cast<unsigned long long>(searchEnd),
            static_cast<unsigned long long>(length),
            static_cast<unsigned long long>(alignment),
            static_cast<unsigned>(memoryType & 0xffffffffu),
            static_cast<unsigned long long>(outAddress));
    }
    const int64_t physical = static_cast<int64_t>(selected);
    if (!Detail::Write(ctx, outAddress, &physical, sizeof(physical))) {
        {
            std::lock_guard<std::mutex> lock(PoolMutex());
            RemoveAllocationPiecesLocked(selected, length);
            AddFreeLocked(selected, length);
            afterStats = SnapshotFreePoolLocked();
        }
        Fail(ctx, kMemoryFault);
        if (logMain) {
            LogMainDirectAllocation("write-fault", length, requestedAlignment, alignment,
                memoryType, outAddress, static_cast<uint32_t>(kMemoryFault), selected,
                beforeStats, afterStats);
        }
        if (trace) {
            char result[200]{};
            std::snprintf(result, sizeof(result),
                "ret=0x%llx physical=0x%llx rolled_back=1",
                static_cast<unsigned long long>(ctx[CpuRegister::Rax]),
                static_cast<unsigned long long>(selected));
            Detail::TraceDirectCall(ctx, operation, args, result);
        }
        return 0;
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    if (logMain) {
        LogMainDirectAllocation("ok", length, requestedAlignment, alignment,
            memoryType, outAddress, 0, selected, beforeStats, afterStats);
    }
    for (const auto& event : reuseEvents) LOG_INFO("MEMORY", event);
    if (trace) {
        char result[200]{};
        std::snprintf(result, sizeof(result), "ret=0x0 physical=0x%llx",
            static_cast<unsigned long long>(selected));
        Detail::TraceDirectCall(ctx, operation, args, result);
    }
    return 0;
}

inline int Allocate(CpuContext& ctx) {
    const int64_t searchStart = static_cast<int64_t>(ctx[CpuRegister::Rdi]);
    const int64_t searchEnd = static_cast<int64_t>(ctx[CpuRegister::Rsi]);
    const uint64_t length = ctx[CpuRegister::Rdx];
    const uint64_t alignment = ctx[CpuRegister::Rcx];
    const int32_t memoryType = static_cast<int32_t>(ctx[CpuRegister::R8]);
    const uint64_t outAddress = ctx[CpuRegister::R9];
    const uint64_t start = searchStart < 0 ? 0 : static_cast<uint64_t>(searchStart);
    const uint64_t end = searchEnd <= 0 ? DirectBytes() : static_cast<uint64_t>(searchEnd);
    return AllocateImpl(ctx, "sceKernelAllocateDirectMemory", length, alignment,
        memoryType, outAddress, start, end);
}

inline int AllocateMain(CpuContext& ctx) {
    const uint64_t length = ctx[CpuRegister::Rdi];
    const uint64_t alignment = ctx[CpuRegister::Rsi];
    const int32_t memoryType = static_cast<int32_t>(ctx[CpuRegister::Rdx]);
    const uint64_t outAddress = ctx[CpuRegister::Rcx];
    return AllocateImpl(ctx, "sceKernelAllocateMainDirectMemory", length, alignment,
        memoryType, outAddress, 0, DirectBytes());
}

inline int Available(CpuContext& ctx) {
    const uint64_t arg0 = ctx[CpuRegister::Rdi];
    const uint64_t arg1 = ctx[CpuRegister::Rsi];
    const uint64_t arg2 = ctx[CpuRegister::Rdx];
    const uint64_t arg3 = ctx[CpuRegister::Rcx];
    const uint64_t arg4 = ctx[CpuRegister::R8];
    if (arg1 != 0 || arg2 != 0 || arg3 != 0 || arg4 != 0) {
        const int64_t searchStartRaw = static_cast<int64_t>(arg0);
        const int64_t searchEndRaw = static_cast<int64_t>(arg1);
        const uint64_t alignment = arg2 == 0 ? 0x1000 : arg2;
        const uint64_t outAddress = arg3;
        const uint64_t outSize = arg4;
        if (outAddress == 0 || outSize == 0) return Fail(ctx, kInvalidArgument);
        const uint64_t zero = 0;
        if (!Detail::Write(ctx, outAddress, &zero, sizeof(zero)) ||
            !Detail::Write(ctx, outSize, &zero, sizeof(zero))) return Fail(ctx, kMemoryFault);
        if (searchStartRaw < 0 || searchEndRaw < 0) return Fail(ctx, kInvalidArgument);
        const uint64_t searchStart = static_cast<uint64_t>(searchStartRaw);
        const uint64_t searchEnd = (std::min)(static_cast<uint64_t>(searchEndRaw), DirectBytes());
        if (searchStart >= searchEnd) return Fail(ctx, kNoSpace);
        uint64_t address = 0, length = 0;
        {
            std::lock_guard<std::mutex> lock(PoolMutex());
            FindAvailableLocked(searchStart, searchEnd, alignment, address, length);
        }
        if (length == 0) return Fail(ctx, kNoSpace);
        if (!Detail::Write(ctx, outAddress, &address, sizeof(address)) ||
            !Detail::Write(ctx, outSize, &length, sizeof(length))) return Fail(ctx, kMemoryFault);
        ctx.SetReg(CpuRegister::Rax, 0);
        return 0;
    }
    if (arg0 == 0) return Fail(ctx, kInvalidArgument);
    uint64_t total = 0;
    {
        std::lock_guard<std::mutex> lock(PoolMutex());
        total = TotalFreeLocked();
    }
    if (!Detail::Write(ctx, arg0, &total, sizeof(total))) return Fail(ctx, kMemoryFault);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int MapImpl(CpuContext& ctx, uint64_t outPointer, uint64_t length,
                   uint64_t protectionValue, uint64_t flags, uint64_t physical,
                   uint64_t alignment, int32_t memoryType, bool inheritType,
                   const std::string& source) {
    const uint64_t directBytes = DirectBytes();
    if (outPointer == 0 || length == 0 || (length & (kPage - 1)) != 0 ||
        (physical & (kPage - 1)) != 0 || physical > directBytes ||
        length > directBytes - physical) return Fail(ctx, kInvalidArgument);
    if (alignment == 0) alignment = kPage;
    if (!IsPowerOfTwo(alignment) || alignment < 0x1000) return Fail(ctx, kInvalidArgument);
    Layra::Core::Loader::ProgramHeaderFlags protection = Layra::Core::Loader::ProgramHeaderFlags::None;
    if (!DecodeProtection(protectionValue, protection)) return Fail(ctx, kInvalidArgument);
    {
        std::lock_guard<std::mutex> lock(PoolMutex());
        if (!CoveredLocked(physical, length)) return Fail(ctx, kInvalidArgument);
        if (inheritType) {
            memoryType = 0;
            for (const auto& allocation : PoolState().allocations) {
                if (physical >= allocation.start &&
                    physical - allocation.start < allocation.length) {
                    memoryType = allocation.memoryType;
                    break;
                }
            }
        }
    }
    uint8_t raw[8]{};
    if (!Detail::Read(ctx, outPointer, raw, sizeof(raw))) return Fail(ctx, kMemoryFault);
    uint64_t requested = 0;
    std::memcpy(&requested, raw, sizeof(requested));
    const bool fixed = (flags & kFixed) != 0;
    const bool noOverwrite = (flags & 0x80u) != 0;
    uint64_t selected = 0;
    if (fixed) {
        if (requested == 0 || !IsAligned(requested, alignment) ||
            requested > UINT64_MAX - length) return Fail(ctx, kInvalidArgument);
        // A fixed map without NO_OVERWRITE replaces the overlap, as MAP_FIXED
        // does. NO_OVERWRITE accepts only untouched address space; a reserved
        // page is not free and fails rather than being replaced.
        if (noOverwrite && !IsFreeRange(ctx, requested, length)) return Fail(ctx, kNoSpace);
        selected = requested;
    } else {
        std::lock_guard<std::mutex> lock(PoolMutex());
        if (requested != 0 && IsAligned(requested, alignment) &&
            IsFreeOrReserved(ctx, requested, length)) {
            selected = requested;
        } else {
            uint64_t candidate = 0;
            if (!AlignUpChecked(NextVirtual(), alignment, candidate) ||
                candidate > kVirtualLimit || length > kVirtualLimit - candidate) {
                return Fail(ctx, kNoSpace);
            }
            selected = candidate;
            NextVirtual() = candidate + length;
        }
    }
    if (!ctx.Memory().InitializeDirectBacking(BackingBytes())) return Fail(ctx, kNoSpace);
    if (!ctx.Memory().MapBackedSourced(selected, length, physical, protection,
            static_cast<uint32_t>(protectionValue), static_cast<uint32_t>(memoryType),
            source, true)) return Fail(ctx, kNoSpace);
    {
        std::lock_guard<std::mutex> lock(PoolMutex());
        PoolState().views.push_back({selected, length, physical, memoryType});
    }
    std::memcpy(raw, &selected, sizeof(selected));
    if (!Detail::Write(ctx, outPointer, raw, sizeof(raw))) {
        (void)ctx.Memory().UnmapSourced(selected, length, source);
        std::lock_guard<std::mutex> lock(PoolMutex());
        auto& views = PoolState().views;
        views.erase(std::remove_if(views.begin(), views.end(),
            [&](const View& view) { return view.virtualAddress == selected && view.length == length;             }),
            views.end());
        return Fail(ctx, kMemoryFault);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int Map(CpuContext& ctx) {
    const uint64_t outPointer = ctx[CpuRegister::Rdi];
    const uint64_t length = ctx[CpuRegister::Rsi];
    const uint64_t protection = ctx[CpuRegister::Rdx];
    const uint64_t flags = ctx[CpuRegister::Rcx];
    const uint64_t physical = ctx[CpuRegister::R8];
    const uint64_t alignment = ctx[CpuRegister::R9];
    uint64_t requested = 0;
    const bool requestedValid = outPointer != 0 &&
        Detail::Read(ctx, outPointer, &requested, sizeof(requested));
    // Named mapping has no type argument; inherit the allocation's type.
    const int result = MapImpl(ctx, outPointer, length, protection, flags,
        physical, alignment, 0, true, "sceKernelMapDirectMemory");
    if (Detail::DirectTraceEnabled()) {
        uint64_t selected = 0;
        const bool selectedValid = ctx[CpuRegister::Rax] == 0 && outPointer != 0 &&
            Detail::Read(ctx, outPointer, &selected, sizeof(selected));
        char args[320]{};
        char outcome[200]{};
        std::snprintf(args, sizeof(args),
            "out=0x%llx length=0x%llx prot=0x%llx flags=0x%llx physical=0x%llx "
            "alignment=0x%llx requested=0x%llx requestedValid=%d",
            static_cast<unsigned long long>(outPointer),
            static_cast<unsigned long long>(length),
            static_cast<unsigned long long>(protection),
            static_cast<unsigned long long>(flags),
            static_cast<unsigned long long>(physical),
            static_cast<unsigned long long>(alignment),
            static_cast<unsigned long long>(requested), requestedValid ? 1 : 0);
        std::snprintf(outcome, sizeof(outcome),
            "ret=0x%llx selected=0x%llx selectedValid=%d",
            static_cast<unsigned long long>(ctx[CpuRegister::Rax]),
            static_cast<unsigned long long>(selected), selectedValid ? 1 : 0);
        Detail::TraceDirectCall(ctx, "sceKernelMapDirectMemory", args, outcome);
    }
    return result;
}

// Gen5 sceKernelVirtualQuery writes a 72-byte descriptor for the region that
// contains the queried address. The loader and the direct-memory pool share
// one tracked region list, so reserved ranges report their full extent with
// protection 0 and committed direct views report their pool memory type.
inline int VirtualQuery(CpuContext& ctx) {
    constexpr uint64_t kInfoSize = 72;
    const uint64_t queryAddress = ctx[CpuRegister::Rdi];
    const uint64_t flags = ctx[CpuRegister::Rsi];
    const uint64_t infoAddress = ctx[CpuRegister::Rdx];
    const uint64_t infoSize = ctx[CpuRegister::Rcx];
    if (infoAddress == 0 || infoSize != kInfoSize || (flags & ~1ull) != 0) {
        return Fail(ctx, kInvalidArgument);
    }

    auto regions = ctx.Memory().SnapshotRegions();
    const Layra::Core::Memory::VirtualMemoryRegion* found = nullptr;
    for (const auto& region : regions) {
        if (queryAddress >= region.virtualAddress &&
            queryAddress - region.virtualAddress < region.memorySize) {
            found = &region;
            break;
        }
    }
    if (found == nullptr && (flags & 1u) != 0) {
        for (const auto& region : regions) {
            if (region.virtualAddress >= queryAddress) {
                found = &region;
                break;
            }
        }
    }
    if (found == nullptr) return Fail(ctx, 0x8002000Dull);

    uint8_t payload[kInfoSize]{};
    const uint64_t end = found->virtualAddress + found->memorySize;
    const auto protectionBits = static_cast<uint32_t>(found->protection);
    int32_t protection = 0;
    if ((protectionBits & static_cast<uint32_t>(Layra::Core::Loader::ProgramHeaderFlags::Read)) != 0)
        protection |= 0x1;
    if ((protectionBits & static_cast<uint32_t>(Layra::Core::Loader::ProgramHeaderFlags::Write)) != 0)
        protection |= 0x2;
    if ((protectionBits & static_cast<uint32_t>(Layra::Core::Loader::ProgramHeaderFlags::Execute)) != 0)
        protection |= 0x4;

    int32_t memoryType = 0;
    bool directTracked = false;
    uint64_t directOffset = 0;
    if (found->directBacked) {
        std::lock_guard<std::mutex> lock(PoolMutex());
        if (CoveredLocked(found->backingOffset, found->memorySize)) {
            directTracked = true;
            directOffset = found->backingOffset;
            bool typeFound = false;
            for (const auto& view : PoolState().views) {
                if (view.virtualAddress == found->virtualAddress) {
                    memoryType = view.memoryType;
                    typeFound = true;
                    break;
                }
            }
            if (!typeFound) {
                for (const auto& allocation : PoolState().allocations) {
                    if (directOffset >= allocation.start &&
                        directOffset - allocation.start < allocation.length) {
                        memoryType = allocation.memoryType;
                        break;
                    }
                }
            }
        }
    }

    uint8_t state = 0;
    if (directTracked) state |= 0x02;
    if (!found->reserved) state |= 0x10;
    std::memcpy(payload + 0, &found->virtualAddress, sizeof(uint64_t));
    std::memcpy(payload + 8, &end, sizeof(uint64_t));
    std::memcpy(payload + 16, &directOffset, sizeof(uint64_t));
    std::memcpy(payload + 24, &protection, sizeof(int32_t));
    std::memcpy(payload + 28, &memoryType, sizeof(int32_t));
    payload[32] = state;
    const char* name = directTracked ? "direct" : "";
    std::memcpy(payload + 33, name, std::strlen(name) + 1);
    if (!Detail::Write(ctx, infoAddress, payload, sizeof(payload))) {
        return Fail(ctx, kMemoryFault);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int MapNamed(CpuContext& ctx) {
    const uint64_t outPointer = ctx[CpuRegister::Rdi];
    const uint64_t length = ctx[CpuRegister::Rsi];
    const uint64_t protection = ctx[CpuRegister::Rdx];
    const uint64_t flags = ctx[CpuRegister::Rcx];
    const uint64_t physical = ctx[CpuRegister::R8];
    const uint64_t alignment = ctx[CpuRegister::R9];
    const bool trace = Detail::DirectTraceEnabled();
    uint64_t requested = 0;
    const bool requestedValid = outPointer != 0 &&
        Detail::Read(ctx, outPointer, &requested, sizeof(requested));
    const int result = MapImpl(ctx, outPointer, length, protection, flags,
        physical, alignment, 0, true, "sceKernelMapNamedDirectMemory");
    const uint64_t resultRax = ctx[CpuRegister::Rax];
    if (trace) {
        uint64_t selected = 0;
        const bool selectedValid = resultRax == 0 && outPointer != 0 &&
            Detail::Read(ctx, outPointer, &selected, sizeof(selected));
        char args[256]{};
        std::snprintf(args, sizeof(args),
            "out=0x%llx length=0x%llx prot=0x%llx flags=0x%llx physical=0x%llx "
            "alignment=0x%llx requested=0x%llx requestedValid=%d",
            static_cast<unsigned long long>(outPointer),
            static_cast<unsigned long long>(length),
            static_cast<unsigned long long>(protection),
            static_cast<unsigned long long>(flags),
            static_cast<unsigned long long>(physical),
            static_cast<unsigned long long>(alignment),
            static_cast<unsigned long long>(requested), requestedValid ? 1 : 0);
        char resultText[200]{};
        std::snprintf(resultText, sizeof(resultText),
            "ret=0x%llx selected=0x%llx selectedValid=%d",
            static_cast<unsigned long long>(resultRax),
            static_cast<unsigned long long>(selected), selectedValid ? 1 : 0);
        Detail::TraceDirectCall(ctx, "sceKernelMapNamedDirectMemory", args, resultText);
    }
    return result;
}

inline int Map2(CpuContext& ctx) {
    uint64_t alignment = 0;
    uint64_t stackValue = 0;
    if (!ctx.TryReadUInt64(ctx[CpuRegister::Rsp] + sizeof(uint64_t), stackValue)) {
        return Fail(ctx, kMemoryFault);
    }
    alignment = stackValue;
    const uint64_t outPointer = ctx[CpuRegister::Rdi];
    const uint64_t length = ctx[CpuRegister::Rsi];
    const uint64_t memoryType = ctx[CpuRegister::Rdx];
    const uint64_t protection = ctx[CpuRegister::Rcx];
    const uint64_t flags = ctx[CpuRegister::R8];
    const uint64_t physical = ctx[CpuRegister::R9];
    uint64_t requested = 0;
    const bool requestedValid = outPointer != 0 &&
        Detail::Read(ctx, outPointer, &requested, sizeof(requested));
    // MapDirectMemory2 ABI: Rdx is the pool memory type, Rcx protection,
    // R8 flags, R9 physical offset, and alignment is the seventh stack argument.
    const int result = MapImpl(ctx, outPointer, length, protection, flags, physical,
        alignment, static_cast<int32_t>(memoryType), false, "sceKernelMapDirectMemory2");
    if (Detail::DirectTraceEnabled()) {
        uint64_t selected = 0;
        const bool selectedValid = ctx[CpuRegister::Rax] == 0 && outPointer != 0 &&
            Detail::Read(ctx, outPointer, &selected, sizeof(selected));
        char args[320]{};
        char outcome[200]{};
        std::snprintf(args, sizeof(args),
            "out=0x%llx length=0x%llx memoryType=0x%llx prot=0x%llx flags=0x%llx "
            "physical=0x%llx alignment=0x%llx requested=0x%llx requestedValid=%d",
            static_cast<unsigned long long>(outPointer),
            static_cast<unsigned long long>(length),
            static_cast<unsigned long long>(memoryType),
            static_cast<unsigned long long>(protection),
            static_cast<unsigned long long>(flags),
            static_cast<unsigned long long>(physical),
            static_cast<unsigned long long>(alignment),
            static_cast<unsigned long long>(requested), requestedValid ? 1 : 0);
        std::snprintf(outcome, sizeof(outcome),
            "ret=0x%llx selected=0x%llx selectedValid=%d",
            static_cast<unsigned long long>(ctx[CpuRegister::Rax]),
            static_cast<unsigned long long>(selected), selectedValid ? 1 : 0);
        Detail::TraceDirectCall(ctx, "sceKernelMapDirectMemory2", args, outcome);
    }
    return result;
}

// sceKernelMapNamedFlexibleMemory(addr_in_out, len, prot, flags, name).
// Allocations come from the flexible half of the shared direct/flexible
// backing store. The region tracker has no per-region name field, so the name
// is validated but not persisted (same limitation as SetVirtualRangeName).
inline int MapFlexibleMemoryCore(CpuContext& ctx, uint64_t outPointer, uint64_t length,
                                 uint64_t protectionValue, uint32_t flags,
                                 uint64_t nameAddress, bool requireName,
                                 uint32_t memoryType = 0,
                                 const std::string& source = "MapFlexible") {
    if (outPointer == 0) return Fail(ctx, kInvalidArgument);
    if (length == 0 || (length & (kPage - 1)) != 0) return Fail(ctx, kInvalidArgument);
    const uint32_t shift = (flags >> 24) & 0xFFu;
    if ((flags & ~0xFF408490u) != 0 || (shift != 0 && (shift < 14 || shift > 31))) {
        return Fail(ctx, kInvalidArgument);
    }
    Layra::Core::Loader::ProgramHeaderFlags protection =
        Layra::Core::Loader::ProgramHeaderFlags::None;
    if (!DecodeFlexibleProtection(protectionValue, protection)) {
        return Fail(ctx, kInvalidArgument);
    }
    if (requireName) {
        if (nameAddress == 0) return Fail(ctx, kMemoryFault);
        uint64_t nameLength = 0;
        for (; nameLength < 32; ++nameLength) {
            uint8_t byte = 0;
            if (!Detail::Read(ctx, nameAddress + nameLength, &byte, 1)) {
                return Fail(ctx, kMemoryFault);
            }
            if (byte == 0) break;
        }
        if (nameLength >= 32) return Fail(ctx, kNameTooLong);
    }

    uint64_t requested = 0;
    if (!Detail::Read(ctx, outPointer, &requested, sizeof(requested))) {
        return Fail(ctx, kMemoryFault);
    }
    const uint64_t alignment = shift == 0 ? kPage : (1ull << shift);
    const bool fixed = (flags & static_cast<uint32_t>(kFixed)) != 0;
    const bool noOverwrite = (flags & 0x80u) != 0;
    if (fixed && (requested == 0 || !IsAligned(requested, alignment) ||
        requested > UINT64_MAX - length)) {
        return Fail(ctx, kInvalidArgument);
    }
    if (fixed && noOverwrite && !IsFreeRange(ctx, requested, length)) {
        return Fail(ctx, kNoSpace);
    }

    uint64_t selected = 0;
    if (fixed) {
        selected = requested;
    } else {
        std::lock_guard<std::mutex> lock(PoolMutex());
        if (requested != 0 && IsAligned(requested, alignment) &&
            IsFreeOrReserved(ctx, requested, length)) {
            selected = requested;
        } else {
            uint64_t candidate = 0;
            if (!AlignUpChecked(NextVirtual(), alignment, candidate) ||
                candidate > kVirtualLimit || length > kVirtualLimit - candidate) {
                return Fail(ctx, kNoSpace);
            }
            selected = candidate;
            NextVirtual() = candidate + length;
        }
    }

    uint64_t backingOffset = 0;
    {
        std::lock_guard<std::mutex> lock(PoolMutex());
        if (!TryAllocateFlexibleLocked(length, backingOffset)) return Fail(ctx, kNoSpace);
    }
    const auto rollbackBacking = [&]() {
        std::lock_guard<std::mutex> lock(PoolMutex());
        FreeFlexibleBackingLocked(backingOffset, length);
    };
    if (!ctx.Memory().InitializeDirectBacking(BackingBytes())) {
        rollbackBacking();
        return Fail(ctx, kNoSpace);
    }
    {
        std::lock_guard<std::mutex> lock(PoolMutex());
        if (!ClearFlexibleBackingBeforeMapLocked(ctx.Memory(), DirectBytes(),
                backingOffset, length)) {
            FreeFlexibleBackingLocked(backingOffset, length);
            return Fail(ctx, kNoSpace);
        }
    }
    if (!ctx.Memory().MapBackedSourced(selected, length, DirectBytes() + backingOffset,
            protection, static_cast<uint32_t>(protectionValue), memoryType, source)) {
        rollbackBacking();
        return Fail(ctx, kNoSpace);
    }
    {
        std::lock_guard<std::mutex> lock(PoolMutex());
        RemoveFlexibleNeverMappedLocked(backingOffset, length);
        PoolState().flexibleRegions.push_back({selected, length, backingOffset});
    }
    if (!Detail::Write(ctx, outPointer, &selected, sizeof(selected))) {
        (void)ctx.Memory().UnmapSourced(selected, length, source);
        std::lock_guard<std::mutex> lock(PoolMutex());
        ReleaseFlexibleLocked(selected);
        return Fail(ctx, kMemoryFault);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int MapNamedFlexibleMemory(CpuContext& ctx) {
    return MapFlexibleMemoryCore(ctx, ctx[CpuRegister::Rdi], ctx[CpuRegister::Rsi],
        ctx[CpuRegister::Rdx], static_cast<uint32_t>(ctx[CpuRegister::Rcx]),
        ctx[CpuRegister::R8], true);
}

// sceKernelMapFlexibleMemory (IWIBBdTHit4): four-argument form without a name.
// KytyPS5 maps IWIBBdTHit4 and 4h6F1LLbTiw to Memory::KernelMapFlexibleMemory;
// SharpEmu maps them to the same flexible-pool core without reading a name.
inline int MapFlexibleMemory(CpuContext& ctx) {
    return MapFlexibleMemoryCore(ctx, ctx[CpuRegister::Rdi], ctx[CpuRegister::Rsi],
        ctx[CpuRegister::Rdx], static_cast<uint32_t>(ctx[CpuRegister::Rcx]),
        0, false);
}

inline void RemoveViewsForPhysical(uint64_t physical, uint64_t length,
                                   std::vector<View>& removed) {
    auto& views = PoolState().views;
    const uint64_t end = physical + length;
    for (auto it = views.begin(); it != views.end();) {
        const uint64_t viewEnd = it->physical + it->length;
        if (viewEnd <= physical || it->physical >= end) {
            ++it;
            continue;
        }
        removed.push_back(*it);
        it = views.erase(it);
    }
}

inline int Release(CpuContext& ctx, bool checked) {
    const int64_t startRaw = static_cast<int64_t>(ctx[CpuRegister::Rdi]);
    const uint64_t length = ctx[CpuRegister::Rsi];
    const bool tracesTarget = startRaw >= 0 && Detail::RangesOverlap(
        static_cast<uint64_t>(startRaw), length,
        Detail::kDirectTracePhysical, Detail::kDirectTraceLength);
    const char* operation = checked
        ? "sceKernelCheckedReleaseDirectMemory" : "sceKernelReleaseDirectMemory";
    char args[200]{};
    if (tracesTarget) {
        std::snprintf(args, sizeof(args),
            "physical=0x%llx length=0x%llx checked=%d",
            static_cast<unsigned long long>(startRaw),
            static_cast<unsigned long long>(length), checked ? 1 : 0);
    }
    if (startRaw < 0 || (length & (kPage - 1)) != 0 ||
        (static_cast<uint64_t>(startRaw) & (kPage - 1)) != 0) {
        Fail(ctx, kInvalidArgument);
        if (tracesTarget) {
            char result[96]{};
            std::snprintf(result, sizeof(result), "ret=0x%llx released=0 invalid=1",
                static_cast<unsigned long long>(ctx[CpuRegister::Rax]));
            Detail::TraceDirectCall(ctx, operation, args, result);
        }
        return 0;
    }
    if (length == 0) {
        ctx.SetReg(CpuRegister::Rax, 0);
        return 0;
    }
    const uint64_t start = static_cast<uint64_t>(startRaw);
    std::vector<View> removed;
    bool released = false;
    {
        std::lock_guard<std::mutex> lock(PoolMutex());
        if (CoveredLocked(start, length)) {
            RecordReleasedDirectLocked(start, length, operation);
            RemoveAllocationPiecesLocked(start, length);
            AddFreeLocked(start, length);
            RemoveViewsForPhysical(start, length, removed);
            released = true;
        }
    }
    // A released direct allocation loses its physical backing and its direct
    // bookkeeping, but by default existing virtual views stay mapped until the
    // guest unmaps them. Titles read those views after release; unmapping them
    // here creates a fault that the console does not produce. The in-tree
    // AnyPS5 release rule (docs/SHARPEMU_REFERENCE.md, PR #686) matches this;
    // note SharpEmu's TryReleaseDirectMemoryRangeLocked unmaps aliases.
    // Diagnostic flag LAYRA_RELEASE_UNMAP_ALIASES=1 unmaps every recorded
    // virtual view overlapping the released physical range.
    size_t aliasesUnmapped = 0;
    if (ReleaseUnmapAliasesEnabled()) {
        for (const auto& view : removed) {
            if (ctx.Memory().UnmapSourced(view.virtualAddress, view.length,
                                          "ReleaseDirectMemory")) ++aliasesUnmapped;
        }
    }
    if (checked && !released) {
        // Keep the failure visible in guest RAX; InvokeHleHandler preserves an
        // explicit RAX write instead of the handler's int return.
        ctx.SetReg(CpuRegister::Rax, 0x80020002);
    } else {
        ctx.SetReg(CpuRegister::Rax, 0);
    }
    if (tracesTarget) {
        char head[220]{};
        std::snprintf(head, sizeof(head),
            "ret=0x%llx released=%d view_records_removed=%zu aliases_unmapped=%zu",
            static_cast<unsigned long long>(ctx[CpuRegister::Rax]),
            released ? 1 : 0, removed.size(), aliasesUnmapped);
        std::string result = head;
        if (!removed.empty()) {
            result += " removed=[";
            for (size_t i = 0; i < removed.size(); ++i) {
                char item[140]{};
                std::snprintf(item, sizeof(item),
                    "%s0x%llx->phys=0x%llx len=0x%llx", i == 0 ? "" : ";",
                    static_cast<unsigned long long>(removed[i].virtualAddress),
                    static_cast<unsigned long long>(removed[i].physical),
                    static_cast<unsigned long long>(removed[i].length));
                result += item;
            }
            result += "]";
        }
        Detail::TraceDirectCall(ctx, operation, args, result);
    }
    return 0;
}

inline int ReleaseUnchecked(CpuContext& ctx) { return Release(ctx, false); }
inline int CheckedRelease(CpuContext& ctx) { return Release(ctx, true); }

inline int MunmapImpl(CpuContext& ctx, uint64_t address, uint64_t length,
                      const std::string& source = "Munmap") {
    if (address == 0 || length == 0 || (address & 0xFFF) != 0 || (length & 0xFFF) != 0) {
        return Fail(ctx, kInvalidArgument);
    }
    bool touchesTarget = false;
    bool backingRegionMatched = false;
    std::vector<View> matchedViews;
    if (Detail::Bounded(address, length)) {
        const auto regions = ctx.Memory().SnapshotRegions();
        for (const auto& region : regions) {
            if (!region.directBacked || region.reserved || region.memorySize == 0) continue;
            if (!Detail::RangesOverlap(region.virtualAddress, region.memorySize,
                    address, length)) continue;
            if (Detail::RangesOverlap(region.backingOffset, region.memorySize,
                    Detail::kDirectTracePhysical, Detail::kDirectTraceLength)) {
                touchesTarget = true;
                backingRegionMatched = true;
            }
        }
        std::lock_guard<std::mutex> lock(PoolMutex());
        for (const auto& view : PoolState().views) {
            if (!Detail::RangesOverlap(view.virtualAddress, view.length, address, length)) continue;
            if (!Detail::RangesOverlap(view.physical, view.length,
                    Detail::kDirectTracePhysical, Detail::kDirectTraceLength)) continue;
            touchesTarget = true;
            matchedViews.push_back(view);
        }
    }
    char args[160]{};
    if (touchesTarget) {
        std::snprintf(args, sizeof(args), "address=0x%llx length=0x%llx",
            static_cast<unsigned long long>(address),
            static_cast<unsigned long long>(length));
    }
    const auto viewListText = [&]() {
        std::string text = "[";
        for (size_t i = 0; i < matchedViews.size(); ++i) {
            char item[140]{};
            std::snprintf(item, sizeof(item),
                "%s0x%llx->phys=0x%llx len=0x%llx", i == 0 ? "" : ";",
                static_cast<unsigned long long>(matchedViews[i].virtualAddress),
                static_cast<unsigned long long>(matchedViews[i].physical),
                static_cast<unsigned long long>(matchedViews[i].length));
            text += item;
        }
        text += "]";
        return text;
    };
    if (!ctx.Memory().UnmapSourced(address, length, source)) {
        Fail(ctx, 0x80020002ull);
        if (touchesTarget) {
            char head[240]{};
            std::snprintf(head, sizeof(head),
                "ret=0x%llx erased_views=0 matched_views=%zu direct_region=%d",
                static_cast<unsigned long long>(ctx[CpuRegister::Rax]),
                matchedViews.size(), backingRegionMatched ? 1 : 0);
            Detail::TraceDirectCall(ctx, "sceKernelMunmap", args,
                std::string(head) + " views=" + viewListText());
        }
        return 0;
    }
    size_t erasedViews = 0;
    {
        std::lock_guard<std::mutex> lock(PoolMutex());
        auto& views = PoolState().views;
        const size_t before = views.size();
        views.erase(std::remove_if(views.begin(), views.end(),
            [&](const View& view) { return view.virtualAddress == address; }), views.end());
        erasedViews = before - views.size();
        ReleaseFlexibleLocked(address);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    if (touchesTarget) {
        char head[240]{};
        std::snprintf(head, sizeof(head),
            "ret=0x0 erased_views=%zu matched_views=%zu direct_region=%d",
            erasedViews, matchedViews.size(), backingRegionMatched ? 1 : 0);
        Detail::TraceDirectCall(ctx, "sceKernelMunmap", args,
            std::string(head) + " views=" + viewListText());
    }
    return 0;
}

inline int Munmap(CpuContext& ctx) {
    return MunmapImpl(ctx, ctx[CpuRegister::Rdi], ctx[CpuRegister::Rsi]);
}

inline int ProtectMappedRange(CpuContext& ctx, uint64_t address, uint64_t length,
                              uint64_t protectionValue, int32_t memoryType,
                              bool updateType) {
    if (address == 0 || length == 0 || address > UINT64_MAX - length) {
        return Fail(ctx, kInvalidArgument);
    }
    Layra::Core::Loader::ProgramHeaderFlags protection =
        Layra::Core::Loader::ProgramHeaderFlags::None;
    if (!DecodeFlexibleProtection(protectionValue, protection)) {
        return Fail(ctx, kInvalidArgument);
    }
    if (!ctx.Memory().Protect(address, static_cast<size_t>(length), protection)) {
        return Fail(ctx, 0x80020002ull);
    }
    if (updateType) {
        std::lock_guard<std::mutex> lock(PoolMutex());
        auto& pool = PoolState();
        const uint64_t end = address + length;
        for (auto& view : pool.views) {
            if (end <= view.virtualAddress ||
                view.virtualAddress + view.length <= address) continue;
            view.memoryType = memoryType;
            for (auto& allocation : pool.allocations) {
                if (view.physical >= allocation.start &&
                    view.physical - allocation.start < allocation.length) {
                    allocation.memoryType = memoryType;
                    break;
                }
            }
        }
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline uint64_t OperationResult(CpuContext& ctx, int returned) {
    return returned != 0
        ? static_cast<uint64_t>(static_cast<int64_t>(returned))
        : ctx[CpuRegister::Rax];
}

// sceKernelBatchMap(entries, num_entries, num_entries_out) and
// sceKernelBatchMap2(entries, num_entries, num_entries_out, flags). Each
// entry is 32 bytes: start (in/out), direct offset, length, protection byte,
// type byte, two reserved bytes, and operation. Operations are direct map (0),
// unmap (1), protect (2), flexible map (3), and type-protect (4). BatchMap
// supplies the fixed flag 0x10; BatchMap2 takes flags from RCX.
inline int BatchMapCore(CpuContext& ctx, uint32_t flags, const char* apiName) {
    constexpr uint64_t kEntrySize = 32;
    constexpr uint64_t kDetailLimit = 256;
    const uint64_t entriesAddress = ctx[CpuRegister::Rdi];
    const int32_t entryCount =
        static_cast<int32_t>(static_cast<uint32_t>(ctx[CpuRegister::Rsi]));
    const uint64_t processedOut = ctx[CpuRegister::Rdx];
    const uint64_t callNumber = Detail::BatchMapCallCount().fetch_add(
        1, std::memory_order_relaxed) + 1;
    const bool detailRequested = callNumber <= kDetailLimit;
    int32_t processed = 0;
    uint64_t result = 0;
    uint64_t mapOps = 0, unmapOps = 0, protectOps = 0;
    uint64_t flexibleOps = 0, typeProtectOps = 0;
    if (entriesAddress == 0 || entryCount < 0) {
        result = kInvalidArgument;
    } else {
        for (int32_t index = 0; index < entryCount; ++index) {
            const uint64_t entryAddress =
                entriesAddress + static_cast<uint64_t>(index) * kEntrySize;
            uint8_t raw[kEntrySize]{};
            if (!Detail::Read(ctx, entryAddress, raw, sizeof(raw))) {
                result = kMemoryFault;
                break;
            }
            uint64_t start = 0, offset = 0, length = 0;
            int32_t operation = 0;
            std::memcpy(&start, raw + 0, sizeof(start));
            std::memcpy(&offset, raw + 8, sizeof(offset));
            std::memcpy(&length, raw + 16, sizeof(length));
            const uint8_t protection = raw[24];
            const uint8_t memoryType = raw[25];
            std::memcpy(&operation, raw + 28, sizeof(operation));
            const uint64_t requestedStart = start;
            if (length == 0 || operation < 0 || operation > 4) {
                result = kInvalidArgument;
            } else {
                switch (operation) {
                    case 0:
                        ++mapOps;
                        result = OperationResult(ctx, MapImpl(ctx, entryAddress, length,
                            protection, static_cast<uint64_t>(flags), offset, 0,
                            static_cast<int32_t>(memoryType), memoryType == 0,
                            std::string(apiName) + " op=0"));
                        break;
                    case 1:
                        ++unmapOps;
                        result = OperationResult(ctx, MunmapImpl(ctx, start, length,
                            std::string(apiName) + " op=1"));
                        break;
                    case 2:
                        ++protectOps;
                        result = OperationResult(ctx,
                            ProtectMappedRange(ctx, start, length, protection, 0, false));
                        break;
                    case 3:
                        ++flexibleOps;
                        result = OperationResult(ctx, MapFlexibleMemoryCore(ctx, entryAddress,
                            length, protection, flags, 0, false, memoryType,
                            std::string(apiName) + " op=3"));
                        break;
                    case 4:
                        ++typeProtectOps;
                        result = OperationResult(ctx, ProtectMappedRange(ctx, start, length,
                            protection, static_cast<int32_t>(memoryType), true));
                        break;
                    default:
                        result = kInvalidArgument;
                        break;
                }
            }
            if (detailRequested || result != 0) {
                // start is in/out. Read it back after the handler so the log shows
                // whether the address was the fixed requested value, a value
                // returned by the allocator, or modified in place by the handler.
                uint64_t returnedStart = requestedStart;
                uint8_t updated[kEntrySize]{};
                if (Detail::Read(ctx, entryAddress, updated, sizeof(updated))) {
                    std::memcpy(&returnedStart, updated, sizeof(returnedStart));
                }
                char line[420]{};
                std::snprintf(line, sizeof(line),
                    "call=%llu api=%s entries=%d index=%d operation=%d address=0x%llx "
                    "length=0x%llx protection=0x%x type=0x%x offset=0x%llx flags=0x%llx "
                    "requested=0x%llx returned=0x%llx modified=%d result=0x%llx",
                    static_cast<unsigned long long>(callNumber), apiName, entryCount, index,
                    operation, static_cast<unsigned long long>(requestedStart),
                    static_cast<unsigned long long>(length),
                    static_cast<unsigned>(protection), static_cast<unsigned>(memoryType),
                    static_cast<unsigned long long>(offset),
                    static_cast<unsigned long long>(flags),
                    static_cast<unsigned long long>(requestedStart),
                    static_cast<unsigned long long>(returnedStart),
                    returnedStart != requestedStart ? 1 : 0,
                    static_cast<unsigned long long>(result));
                LOG_INFO("BATCHMAP", line);
            }
            if (result != 0) break;
            ++processed;
        }
    }
    if (processedOut != 0 &&
        !Detail::Write(ctx, processedOut, &processed, sizeof(processed))) {
        result = kMemoryFault;
    }
    auto& stats = Detail::BatchMapStatsState();
    if (entryCount > 0) stats.entries.fetch_add(static_cast<uint64_t>(entryCount),
        std::memory_order_relaxed);
    stats.processed.fetch_add(static_cast<uint64_t>(processed),
        std::memory_order_relaxed);
    stats.mapOps.fetch_add(mapOps, std::memory_order_relaxed);
    stats.unmapOps.fetch_add(unmapOps, std::memory_order_relaxed);
    stats.protectOps.fetch_add(protectOps, std::memory_order_relaxed);
    stats.flexibleOps.fetch_add(flexibleOps, std::memory_order_relaxed);
    stats.typeProtectOps.fetch_add(typeProtectOps, std::memory_order_relaxed);
    if (result != 0) stats.failedCalls.fetch_add(1, std::memory_order_relaxed);
    if (!detailRequested) {
        stats.omittedDetailCalls.fetch_add(1, std::memory_order_relaxed);
        if (callNumber == kDetailLimit + 1 ||
            (callNumber - kDetailLimit) % 64 == 0 || result != 0) {
            LOG_INFO("BATCHMAP", Detail::BatchMapSummaryText("periodic", callNumber));
        }
    }
    return Fail(ctx, result);
}

inline int BatchMap(CpuContext& ctx) {
    return BatchMapCore(ctx, static_cast<uint32_t>(kFixed), "sceKernelBatchMap");
}

inline int BatchMap2(CpuContext& ctx) {
    return BatchMapCore(ctx, static_cast<uint32_t>(ctx[CpuRegister::Rcx]),
                        "sceKernelBatchMap2");
}

inline int AvailableFlexible(CpuContext& ctx) {
    const uint64_t outAddress = ctx[CpuRegister::Rdi];
    if (outAddress == 0) return Fail(ctx, kInvalidArgument);
    uint64_t used = 0;
    {
        std::lock_guard<std::mutex> lock(PoolMutex());
        used = PoolState().flexibleUsed;
    }
    const uint64_t available = used >= kFlexibleBytes ? 0 : kFlexibleBytes - used;
    if (!Detail::Write(ctx, outAddress, &available, sizeof(available))) return Fail(ctx, kMemoryFault);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int ConfiguredFlexible(CpuContext& ctx) {
    const uint64_t outAddress = ctx[CpuRegister::Rdi];
    if (outAddress == 0) return Fail(ctx, kInvalidArgument);
    const uint64_t configured = kFlexibleBytes;
    if (!Detail::Write(ctx, outAddress, &configured, sizeof(configured))) return Fail(ctx, kMemoryFault);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

} // namespace DirectV2

/// sceKernelGetModuleInfo(handle, info). Fills the 0x160-byte by-handle module
/// info: st_size u64@0, name[256]@0x08, one {base u64, size u32, protection
/// i32} segment@0x108, and segmentCount u32@0x148. A caller that pre-fills
/// st_size must pass 0x160; zero is accepted and overwritten.
inline int GetModuleInfo(CpuContext& ctx) {
    constexpr size_t kModuleInfoSize = 0x160;
    constexpr size_t kNameOffset = 0x08;
    constexpr size_t kNameMaxBytes = 256;
    constexpr size_t kSegmentOffset = 0x108;
    constexpr size_t kSegmentCountOffset = 0x148;
    const int32_t handle = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t infoAddress = ctx[CpuRegister::Rsi];
    if (infoAddress == 0) {
        return Detail::KernelError(ctx, Detail::kErrorEinval);
    }
    Layra::Core::Loader::LoadedModule module;
    if (!Layra::Core::Loader::ModuleRegistry::Instance().TryGetModule(handle, module)) {
        return Detail::KernelError(ctx, Detail::kErrorEsrch);
    }
    if (!Detail::RangeWritable(ctx, infoAddress, kModuleInfoSize)) {
        return Detail::KernelError(ctx, Detail::kErrorEfault);
    }
    uint64_t callerSize = 0;
    if (!Detail::Read(ctx, infoAddress, &callerSize, sizeof(callerSize))) {
        return Detail::KernelError(ctx, Detail::kErrorEfault);
    }
    if (callerSize != 0 && callerSize != kModuleInfoSize) {
        return Detail::KernelError(ctx, Detail::kErrorEinval);
    }
    uint8_t payload[kModuleInfoSize]{};
    const uint64_t structSize = kModuleInfoSize;
    std::memcpy(payload + 0, &structSize, sizeof(structSize));
    const size_t nameLength = (std::min)(module.name.size(), kNameMaxBytes - 1);
    if (nameLength != 0) {
        std::memcpy(payload + kNameOffset, module.name.data(), nameLength);
    }
    uint64_t base = 0, size = 0;
    (void)Detail::ModuleExtent(module, base, size);
    const uint32_t segmentSize = static_cast<uint32_t>((std::min)(
        size, static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())));
    std::memcpy(payload + kSegmentOffset, &base, sizeof(base));
    std::memcpy(payload + kSegmentOffset + 8, &segmentSize, sizeof(segmentSize));
    // Loaded images are exposed as one aggregate readable+executable range,
    // matching sceKernelGetModuleInfoFromAddr and the SharpEmu reference.
    const int32_t segmentProtection = 5;
    std::memcpy(payload + kSegmentOffset + 12, &segmentProtection,
        sizeof(segmentProtection));
    const uint32_t segmentCount = 1;
    std::memcpy(payload + kSegmentCountOffset, &segmentCount, sizeof(segmentCount));
    if (!ctx.Memory().TryWrite(infoAddress, payload, sizeof(payload))) {
        return Detail::KernelError(ctx, Detail::kErrorEfault);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

/// sceKernelGetModuleList(handles, capacity, outCount) writes the loaded module
/// count as a 64-bit value and up to capacity int32 handles in ascending order.
/// When more handles exist than capacity, the count and capacity entries are
/// written first and the call returns INVALID_ARGUMENT.
inline int GetModuleList(CpuContext& ctx) {
    const uint64_t handlesAddress = ctx[CpuRegister::Rdi];
    const uint64_t capacity = ctx[CpuRegister::Rsi];
    const uint64_t countAddress = ctx[CpuRegister::Rdx];
    if (countAddress == 0) {
        return Detail::KernelError(ctx, Detail::kErrorEinval);
    }
    const auto modules = Layra::Core::Loader::ModuleRegistry::Instance().GetAllModules();
    std::vector<int32_t> handles;
    handles.reserve(modules.size());
    for (const auto& module : modules) handles.push_back(module.handle);
    std::sort(handles.begin(), handles.end());
    const uint64_t total = static_cast<uint64_t>(handles.size());
    if (!Detail::Write(ctx, countAddress, &total, sizeof(total))) {
        return Detail::KernelError(ctx, Detail::kErrorEfault);
    }
    if (handlesAddress == 0 || capacity == 0 || handles.empty()) {
        ctx.SetReg(CpuRegister::Rax, 0);
        return 0;
    }
    const size_t writable = static_cast<size_t>((std::min)(capacity,
        static_cast<uint64_t>(handles.size())));
    for (size_t i = 0; i < writable; ++i) {
        if (!Detail::Write(ctx, handlesAddress + i * sizeof(int32_t),
                &handles[i], sizeof(int32_t))) {
            return Detail::KernelError(ctx, Detail::kErrorEfault);
        }
    }
    if (handles.size() > capacity) {
        return Detail::KernelError(ctx, Detail::kErrorEinval);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

/// sceKernelMprotect(address, length, protection) updates both the tracked
/// guest-region protection and the host page protection through the shared
/// DirectV2 protect path. The first call logs its decoded arguments once.
inline int Mprotect(CpuContext& ctx) {
    const uint64_t address = ctx[CpuRegister::Rdi];
    const uint64_t length = ctx[CpuRegister::Rsi];
    const uint64_t protection = static_cast<uint32_t>(ctx[CpuRegister::Rdx]);
    static std::once_flag firstCall;
    std::call_once(firstCall, [address, length, protection]() {
        LOG_INFO("KERNEL", "sceKernelMprotect first call: address=" +
            HexText(address) + " length=" + HexText(length) +
            " prot=" + HexText(protection));
    });
    return DirectV2::ProtectMappedRange(ctx, address, length, protection, 0, false);
}

/// sceKernelDebugOutText(channel, text) logs the guest's null-terminated debug
/// string and returns success. A null or unreadable string returns
/// INVALID_ARGUMENT without writing an entry.
inline int DebugOutText(CpuContext& ctx) {
    const int32_t channel = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t textAddress = ctx[CpuRegister::Rsi];
    std::string text;
    if (textAddress == 0 ||
        !ctx.TryReadNullTerminatedUtf8(textAddress, 4096, text)) {
        return Detail::KernelError(ctx, Detail::kErrorEinval);
    }
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
        text.pop_back();
    }
    LOG_INFO("KERNEL", "sceKernelDebugOutText: channel=" + std::to_string(channel) +
        " text=" + text);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

/// sceKernelError converts a POSIX errno into the SCE_KERNEL_ERROR_* value:
/// zero stays zero and every other value adds 0x80020000 as a 32-bit wrap.
/// AnyPS5 libkernel System/src/Error.cpp and core/libs/tests/KernelError.cpp
/// pin 1 -> 0x80020001, 95 -> 0x8002005f, -1 -> 0x8001ffff and
/// INT_MIN -> 0x20000.
inline int KernelError(CpuContext& ctx) {
    const uint32_t posixError = static_cast<uint32_t>(ctx[CpuRegister::Rdi]);
    const int32_t converted = posixError == 0
        ? 0 : static_cast<int32_t>(posixError + 0x80020000u);
    ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(static_cast<int64_t>(converted)));
    return 0;
}

/// sceKernelGetMainSocId returns the main SoC ID. A base PS5 payload on
/// firmware 13.60 measured 0x840f80 (AnyPS5 docs/dev/debt/libkernel.md); the
/// PS5 Pro reports 0x840fd0 and is not modeled here. libSceAgc compares
/// (id & ~0x1f) with 0x840fc0 to detect a Pro console.
inline int GetMainSocId(CpuContext& ctx) {
    constexpr uint32_t kBasePs5MainSocId = 0x840f80u;
    ctx.SetReg(CpuRegister::Rax, kBasePs5MainSocId);
    return 0;
}

constexpr int32_t kAmprErrorBusy = static_cast<int32_t>(0x80020010u);
constexpr int32_t kAjmErrorInvalidArgument = static_cast<int32_t>(0x806A0001u);
constexpr int32_t kAjmErrorInvalidContext = static_cast<int32_t>(0x80930002u);
constexpr int32_t kAjmErrorInvalidParameter = static_cast<int32_t>(0x80930005u);
constexpr int32_t kAjmErrorCodecNotSupported = static_cast<int32_t>(0x80930008u);

inline int AudioOut2Initialize(CpuContext& ctx) {
    // SharpEmu AudioOut2Exports.cs and Kyty libAudio2.cpp both return 0 for any
    // argument; libSceAudioOut2 initialize has no output writes.
    (void)ctx[CpuRegister::Rdi];
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline std::atomic<uint32_t>& AjmNextContextId() {
    static std::atomic<uint32_t> value{1};
    return value;
}

inline std::mutex& AjmContextMutex() {
    static std::mutex mutex;
    return mutex;
}

inline std::unordered_map<uint32_t, bool>& AjmLiveContexts() {
    static std::unordered_map<uint32_t, bool> contexts;
    return contexts;
}

inline bool AjmCodecValid(uint32_t codec) {
    // Kyty ajm.cpp AjmCodecIsValid: Gen5 accepts these codec ids.
    switch (codec) {
    case 0: case 1: case 2: case 3: case 4: case 12: case 13: case 14:
    case 22: case 23: case 24:
        return true;
    default:
        return false;
    }
}

inline bool AjmCodecSupported(uint32_t codec) {
    // Kyty ajm.cpp AjmCodecIsSupported: AT9, AAC, CELP families.
    switch (codec) {
    case 0: case 1: case 2: case 14: case 24:
        return true;
    default:
        return false;
    }
}

inline int AjmInitialize(CpuContext& ctx) {
    // Gen5 allows a nonzero reserved/options slot (SharpEmu AjmExports.cs).
    // Kyty returns 1 as the first context id; SharpEmu counts from 1 too.
    (void)ctx[CpuRegister::Rdi];
    const uint64_t contextAddress = ctx[CpuRegister::Rsi];
    if (contextAddress == 0) return ctx.SetReturn(kAjmErrorInvalidArgument);
    const uint32_t contextId = AjmNextContextId().fetch_add(1, std::memory_order_relaxed);
    if (!Detail::Write(ctx, contextAddress, &contextId, sizeof(contextId)))
        return ctx.SetReturn(kAjmErrorInvalidArgument);
    {
        std::lock_guard<std::mutex> lock(AjmContextMutex());
        AjmLiveContexts()[contextId] = true;
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int AjmModuleRegister(CpuContext& ctx) {
    // Kyty ajm.cpp AjmModuleRegister shape: the context must be live, the
    // codec id must be known, then it must be supported. Kyty ignores the
    // reserved word. shadPS4/SharpEmu add duplicate/already-registered
    // errors and reject nonzero reserved; Kyty is the PS5 reference.
    const uint32_t contextId = static_cast<uint32_t>(ctx[CpuRegister::Rdi]);
    const uint32_t codec = static_cast<uint32_t>(ctx[CpuRegister::Rsi]);
    (void)ctx[CpuRegister::Rdx];
    bool live = false;
    {
        std::lock_guard<std::mutex> lock(AjmContextMutex());
        live = AjmLiveContexts().find(contextId) != AjmLiveContexts().end();
    }
    if (!live) return ctx.SetReturn(kAjmErrorInvalidContext);
    if (!AjmCodecValid(codec)) return ctx.SetReturn(kAjmErrorInvalidParameter);
    if (!AjmCodecSupported(codec)) return ctx.SetReturn(kAjmErrorCodecNotSupported);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int AjmModuleUnregister(CpuContext& ctx) {
    // Kyty ajm.cpp AjmModuleUnregister returns 0 for every call. shadPS4
    // validates the codec bound and tracks registration (0x8093000A).
    (void)ctx[CpuRegister::Rdi];
    (void)ctx[CpuRegister::Rsi];
    (void)ctx[CpuRegister::Rdx];
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int AjmFinalize(CpuContext& ctx) {
    // Kyty ajm.cpp AjmFinalize returns 0. Drop the context so later register
    // calls report INVALID_CONTEXT.
    const uint32_t contextId = static_cast<uint32_t>(ctx[CpuRegister::Rdi]);
    {
        std::lock_guard<std::mutex> lock(AjmContextMutex());
        AjmLiveContexts().erase(contextId);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int AjmBatchInitialize(CpuContext& ctx) {
    // SharpEmu AjmExports.cs AjmBatchInitialize: write the 40-byte batch info
    // block {buffer@0, offset@8, size@16, last_good_job@24,
    // last_good_job_ra@32}. Null buffer or info returns INVALID_PARAMETER.
    const uint64_t bufferAddress = ctx[CpuRegister::Rdi];
    const uint64_t bufferSize = ctx[CpuRegister::Rsi];
    const uint64_t infoAddress = ctx[CpuRegister::Rdx];
    if (bufferAddress == 0 || infoAddress == 0)
        return ctx.SetReturn(kAjmErrorInvalidParameter);
    uint8_t info[40]{};
    std::memcpy(info, &bufferAddress, sizeof(bufferAddress));
    std::memcpy(info + 16, &bufferSize, sizeof(bufferSize));
    if (!Detail::Write(ctx, infoAddress, info, sizeof(info)))
        return ctx.SetReturn(kAjmErrorInvalidParameter);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int AmprCommandBufferConstructor(CpuContext& ctx) {
    // SharpEmu AmprExports.cs: clear the 0x18-byte command buffer header.
    const uint64_t commandBuffer = ctx[CpuRegister::Rdi];
    if (commandBuffer == 0) {
        ctx.SetReg(CpuRegister::Rax, 0);
        return 0;
    }
    uint8_t header[0x18]{};
    if (!Detail::Write(ctx, commandBuffer, header, sizeof(header)))
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    HleDiagnostics::WriteInfo(HleDiagnostic::ImportResolution,
        "sceAmprCommandBufferConstructor command_buffer=0x" + HexText(commandBuffer) + " -> 0");
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int AmprAprCommandBufferConstructor(CpuContext& ctx) {
    // SharpEmu AmprExports.cs: zero the two reserved-state u64 slots (or the
    // caller-supplied addresses) and return the command buffer in RAX.
    const uint64_t commandBuffer = ctx[CpuRegister::Rdi];
    const uint64_t aux0 = ctx[CpuRegister::Rsi];
    const uint64_t aux1 = ctx[CpuRegister::Rdx];
    if (commandBuffer == 0) {
        ctx.SetReg(CpuRegister::Rax, 0);
        return 0;
    }
    const uint64_t reserved0 = aux0 != 0 ? aux0 : commandBuffer + 0x18;
    const uint64_t reserved1 = aux1 != 0 ? aux1 : commandBuffer + 0x20;
    const uint64_t zero = 0;
    if (!Detail::Write(ctx, reserved0, &zero, sizeof(zero)) ||
        (reserved1 != reserved0 && !Detail::Write(ctx, reserved1, &zero, sizeof(zero)))) {
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    HleDiagnostics::WriteInfo(HleDiagnostic::ImportResolution,
        "sceAmprAprCommandBufferConstructor command_buffer=0x" + HexText(commandBuffer) +
        " aux0=0x" + HexText(aux0) + " aux1=0x" + HexText(aux1) + " -> 0");
    ctx.SetReg(CpuRegister::Rax, commandBuffer);
    return 0;
}

inline int AmprCommandBufferSetBuffer(CpuContext& ctx) {
    // SharpEmu AmprExports.cs: attach a buffer to an empty command buffer.
    // A nonzero data pointer means a buffer is already attached -> EBUSY.
    const uint64_t commandBuffer = ctx[CpuRegister::Rdi];
    const uint64_t buffer = ctx[CpuRegister::Rsi];
    const uint64_t size = ctx[CpuRegister::Rdx];
    if (commandBuffer == 0)
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    uint64_t attached = 0;
    if (!Detail::Read(ctx, commandBuffer + 0x10, &attached, sizeof(attached)))
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    if (attached != 0) return ctx.SetReturn(kAmprErrorBusy);
    if (size > 0xFFFFFFFFull)
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    const uint32_t size32 = static_cast<uint32_t>(size);
    const uint32_t zero = 0;
    if (!Detail::Write(ctx, commandBuffer + 0x0C, &size32, sizeof(size32)) ||
        !Detail::Write(ctx, commandBuffer + 0x10, &buffer, sizeof(buffer)) ||
        !Detail::Write(ctx, commandBuffer + 0x04, &zero, sizeof(zero)) ||
        !Detail::Write(ctx, commandBuffer + 0x08, &zero, sizeof(zero))) {
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    HleDiagnostics::WriteInfo(HleDiagnostic::ImportResolution,
        "sceAmprCommandBufferSetBuffer command_buffer=0x" + HexText(commandBuffer) +
        " buffer=0x" + HexText(buffer) + " size=0x" + HexText(size) + " -> 0");
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int NpGetState(CpuContext& ctx) {
    // SharpEmu NpManagerExports.cs: offline profile reports state 1 (online).
    const uint64_t stateAddress = ctx[CpuRegister::Rsi];
    if (stateAddress == 0) return ctx.SetReturn(kNpErrorInvalidArgument);
    const uint32_t state = 1;
    if (!Detail::Write(ctx, stateAddress, &state, sizeof(state)))
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

inline int NpGetAccountCountryA(CpuContext& ctx) {
    // Kyty offline profile: zero the 4-byte country code and report signed out.
    // SharpEmu instead returns "US" and 0. shadPS4 returns SIGNED_OUT without
    // touching the country bytes; zeroing is safer for guest buffers and Kyty
    // is the PS5 reference, so the Kyty shape is kept.
    const int32_t userId = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t countryAddress = ctx[CpuRegister::Rsi];
    if (userId == -1 || countryAddress == 0) return ctx.SetReturn(kNpErrorInvalidArgument);
    const uint32_t country = 0;
    if (!Detail::Write(ctx, countryAddress, &country, sizeof(country)))
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    return ctx.SetReturn(kNpErrorSignedOut);
}

/// Clears every process-wide per-run pool, handle table and service state owned
/// by the runtime-compat exports. Called at run start and shutdown, with no
/// guest thread running.
inline void ResetProcessState() {
    {
        std::lock_guard<std::mutex> lock(Detail::CxaMutex());
        Detail::CxaDestructors().clear();
    }
    {
        std::lock_guard<std::mutex> lock(GuardOwnerMutex());
        GuardOwners().clear();
    }
    {
        std::lock_guard<std::mutex> lock(NetCtlCallbackMutex());
        NetCtlCallbackRecord* callbacks = NetCtlCallbacks();
        for (int index = 0; index < kNetCtlCallbackMax; ++index) callbacks[index] = {};
    }
    {
        std::lock_guard<std::mutex> lock(SystemServiceEventMutex());
        SystemServiceEvents().clear();
    }
    GpoStateBits().store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(Detail::Heap().mutex);
        Detail::Heap().memory = nullptr;
        Detail::Heap().mapped = 0;
        Detail::Heap().highWater = 0;
        Detail::Heap().freeBlocks.clear();
        Detail::Heap().allocations.clear();
    }
    {
        std::lock_guard<std::mutex> lock(Detail::MtxTableMutex());
        Detail::MtxTable().clear();
        Detail::NextMtxId() = 1;
    }
    {
        std::lock_guard<std::mutex> lock(Detail::CndTableMutex());
        Detail::CndTable().clear();
        Detail::NextCndId() = 1;
    }
    {
        std::lock_guard<std::mutex> lock(NpRequestResultMutex());
        NpRequestResults().clear();
    }
    {
        std::lock_guard<std::mutex> lock(NetPoolMutex());
        NetPools().clear();
    }
    {
        std::lock_guard<std::mutex> lock(SslContextMutex());
        SslContexts().clear();
    }
    {
        std::lock_guard<std::mutex> lock(Http2ContextMutex());
        Http2Contexts().clear();
    }
    {
        std::lock_guard<std::mutex> lock(NpWebApi2ContextMutex());
        NpWebApi2Contexts().clear();
    }
    {
        std::lock_guard<std::mutex> lock(HttpContextMutex());
        HttpContexts().clear();
        HttpTemplates().clear();
    }
    {
        std::lock_guard<std::mutex> lock(JsonInitializerMutex());
        JsonInitializerStates().clear();
    }
    {
        std::lock_guard<std::mutex> lock(NpWebApi2PushHandleMutex());
        NpWebApi2PushHandles().clear();
    }
    {
        std::lock_guard<std::mutex> lock(VoiceQoSStateMutex());
        VoiceQoSStateValue() = {};
    }
    {
        std::lock_guard<std::mutex> lock(ShareStateMutex());
        ShareStateValue() = {};
    }
    {
        std::lock_guard<std::mutex> lock(NetResolverMutex());
        NetResolvers().clear();
    }
    {
        std::lock_guard<std::mutex> lock(PthreadAttrStateMutex());
        PthreadAttrStateTable().clear();
    }
    {
        std::lock_guard<std::mutex> lock(Detail::DirectMutex());
        Detail::DirectAllocations().clear();
        Detail::DirectNextPhysical() = 0;
    }
    {
        std::lock_guard<std::mutex> lock(Detail::GuestRangeMutex());
        Detail::GuestRangeNext() = 0;
    }
    const uint64_t batchMapCalls = Detail::BatchMapCallCount().load(std::memory_order_relaxed);
    if (batchMapCalls != 0) {
        LOG_INFO("BATCHMAP", Detail::BatchMapSummaryText("run_end", batchMapCalls));
    }
    Detail::BatchMapCallCount().store(0, std::memory_order_relaxed);
    Detail::ResetBatchMapStats();
    DirectV2::ResetDirectMemoryBudget();
    {
        std::lock_guard<std::mutex> lock(AjmContextMutex());
        AjmLiveContexts().clear();
    }
    AjmNextContextId().store(1, std::memory_order_relaxed);
}

inline void Register(ModuleManager& manager) {
    const auto gen = Generation::Gen4 | Generation::Gen5;
    manager.RegisterExport({HleDataSymbols::kStackGuardNid, "__stack_chk_guard",
        "libKernel", gen, StackCheckGuard});
    manager.RegisterExport({"Ou3iL1abvng", "__stack_chk_fail",
        "libKernel", gen, StackCheckFail});
    manager.RegisterExport({"8G2LB+A3rzg", "atexit", "libc", gen, Atexit});
    manager.RegisterExport({"tsvEmnenz48", "__cxa_atexit", "libc", gen, CxaAtexit});
    manager.RegisterExport({"H2e8t5ScQGc", "__cxa_finalize", "libc", gen, CxaFinalize});

    manager.RegisterExport({"8zTFvBIAIN8", "memset", "libc", gen, Memset});
    manager.RegisterExport({"Q3VBxCXhUHs", "memcpy", "libc", gen, Memcpy});
    manager.RegisterExport({"+P6FRGH4LfA", "memmove", "libc", gen, Memmove});
    manager.RegisterExport({"DfivPArhucg", "memcmp", "libc", gen, Memcmp});
    manager.RegisterExport({"8u8lPzUEq+U", "memchr", "libc", gen, Memchr});
    manager.RegisterExport({"j4ViWNHEgww", "strlen", "libc", gen, Strlen});
    manager.RegisterExport({"5jNubw4vlAA", "strnlen", "libc", gen, Strnlen});
    manager.RegisterExport({"Ovb2dSJOAuE", "strcmp", "libc", gen, Strcmp});
    manager.RegisterExport({"aesyjrHVWy4", "strncmp", "libc", gen, Strncmp});
    manager.RegisterExport({"AV6ipCNa4Rw", "strcasecmp", "libc", gen, Strcasecmp});
    manager.RegisterExport({"kiZSXIWd9vg", "strcpy", "libc", gen, Strcpy});
    manager.RegisterExport({"6sJWiWSRuqk", "strncpy", "libc", gen, Strncpy});
    manager.RegisterExport({"ob5xAW4ln-0", "strchr", "libc", gen, Strchr});
    manager.RegisterExport({"9yDWMxEFdJU", "strrchr", "libc", gen, Strrchr});
    manager.RegisterExport({"viiwFMaNamA", "strstr", "libc", gen, Strstr});
    manager.RegisterExport({"kHg45qPC6f0", "strncat", "libc", gen, Strncat});
    manager.RegisterExport({"Ls4tzzhimqQ", "strcat", "libc", gen, Strcat});
    manager.RegisterExport({"gQX+4GDQjpM", "malloc", "libc", gen, Malloc});
    manager.RegisterExport({"tIhsqj0qsFE", "free", "libc", gen, Free});
    manager.RegisterExport({"2X5agFjKxMc", "calloc", "libc", gen, Calloc});
    manager.RegisterExport({"Y7aJ1uydPMo", "realloc", "libc", gen, Realloc});
    manager.RegisterExport({"Ujf3KzMvRmI", "memalign", "libc", gen, Memalign});
    manager.RegisterExport({"2Btkg8k24Zg", "aligned_alloc", "libc", gen, AlignedAlloc});
    manager.RegisterExport({"cVSk9y8URbc", "posix_memalign", "libc", gen, PosixMemalign});
    manager.RegisterExport({"fJnpuVVBbKk", "_Znwm", "libc", gen, OperatorNew});
    manager.RegisterExport({"hdm0YfMa7TQ", "_Znam", "libc", gen, OperatorNew});
    manager.RegisterExport({"MLWl90SFWNE", "_ZdaPv", "libc", gen, OperatorDelete});
    manager.RegisterExport({"3GPpjQdAMTw", "__cxa_guard_acquire", "libc", gen, CxaGuardAcquire});
    manager.RegisterExport({"9rAeANT2tyE", "__cxa_guard_release", "libc", gen, CxaGuardRelease});
    manager.RegisterExport({"2emaaluWzUw", "__cxa_guard_abort", "libc", gen, CxaGuardAbort});
    manager.RegisterExport({"YaHc3GS7y7g", "_Mtx_init", "libc", gen, MtxInit});
    manager.RegisterExport({"iS4aWbUonl0", "_Mtx_lock", "libc", gen, MtxLock});
    manager.RegisterExport({"gTuXQwP9rrs", "_Mtx_unlock", "libc", gen, MtxUnlock});
    manager.RegisterExport({"5Lf51jvohTQ", "_Mtx_destroy", "libc", gen, MtxDestroy});
    manager.RegisterExport({"SreZybSRWpU", "_Cnd_init", "libc", gen, CndInit});
    manager.RegisterExport({"0uuqgRz9qfo", "_Cnd_signal", "libc", gen, CndSignal});
    manager.RegisterExport({"VsP3daJgmVA", "_Cnd_broadcast", "libc", gen, CndBroadcast});
    manager.RegisterExport({"vEaqE-7IZYc", "_Cnd_wait", "libc", gen, CndWait});
    manager.RegisterExport({"7yMFgcS8EPA", "_Cnd_destroy", "libc", gen, CndDestroy});
    manager.RegisterExport({"np6xXcXEnXE", "_Thrd_id", "libc", gen, ThrdId});
    manager.RegisterExport({"n2-b3O8qvqk", "_Thrd_current", "libc", gen, ThrdCurrent});
    manager.RegisterExport({"exNzzCAQuWM", "_Thrd_yield", "libc", gen, ThrdYield});
    manager.RegisterExport({"BnV7WrHdPLU", "_Thrd_equal", "libc", gen, ThrdEqual});
    manager.RegisterExport({"BKSCW2bCACA", "__cxa_thread_atexit", "libc", gen, CxaThreadAtexit});
    manager.RegisterExport({"q0F6yS-rCms", "strcspn", "libc", gen, Strcspn});
    manager.RegisterExport({"wLlFkwG9UcQ", "time", "libc", gen, Time});
    manager.RegisterExport({"lLMT9vJAck0", "clock_gettime", "libKernel", gen, ClockGettime});
    manager.RegisterExport({"QBi7HCK03hw", "sceKernelClockGettime", "libKernel", gen, ClockGettime});
    manager.RegisterExport({"VPbJwTCgME0", "srand", "libc", gen, Srand});
    manager.RegisterExport({"9BcDykPmo1I", "__error", "libKernel", gen, ErrorAddress});
    manager.RegisterExport({"vNe1w4diLCs", "__tls_get_addr", "libKernel", gen, HLE::TlsGetAddr});
    manager.RegisterExport({"DGMG3JshrZU", "sceKernelSetVirtualRangeName", "libKernel", gen,
        SetVirtualRangeName});
    manager.RegisterExport({"FM5NPnLqBc8", "wcscpy", "libc", gen, Wcscpy});
    manager.RegisterExport({"pztV4AF18iI", "sincosf", "libSceLibcInternal", gen, Sincosf});
    manager.RegisterExport({"jMB7EFyu30Y", "sincos", "libSceLibcInternal", gen, Sincos});
    manager.RegisterExport({"fgxnMeTNUtY", "sceKernelGetProcessTimeCounter", "libKernel", gen,
        GetProcessTimeCounter});
    manager.RegisterExport({"4J2sUJmuHZQ", "sceKernelGetProcessTime", "libKernel", gen,
        GetProcessTime});
    manager.RegisterExport({"D4yla3vx4tY", "sceKernelError", "libKernel", gen, KernelError});
    manager.RegisterExport({"0vTn5IDMU9A", "sceKernelGetMainSocId", "libKernel", gen, GetMainSocId});
    manager.RegisterExport({"BNowx2l588E", "sceKernelGetProcessTimeCounterFrequency", "libKernel", gen,
        GetProcessTimeCounterFrequency});
    manager.RegisterExport({"bRujIheWlB0", "_ZSt14_Throw_C_errori", "libc", gen, ThrowCError});
    manager.RegisterExport({"5TjaJwkLWxE", "bcmp", "libc", gen, Bcmp});
    manager.RegisterExport({"AEuF3F2f8TA", "fgetc", "libc", gen, Fgetc});
    manager.RegisterExport({"vYWK2Pz8vGE", "_ZSt7_FiopenPKcNSt5_IosbIiE9_OpenmodeEi",
        "libc", gen, Fiopen});
    manager.RegisterExport({"kALvdgEv5ME", "_Locksyslock", "libc", gen, SysLock});
    manager.RegisterExport({"9nf8joUTSaQ", "_Unlocksyslock", "libc", gen, SysLock});
    manager.RegisterExport({"vZkmJmvqueY", "_Lockfilelock", "libc", gen, SysLock});
    manager.RegisterExport({"Cj+Fw5q1tUo", "_Xtime_get_ticks", "libc", gen, XtimeGetTicks});
    manager.RegisterExport({"pO96TwzOm5E", "sceKernelGetDirectMemorySize", "libKernel", gen,
        DirectV2::GetSize});
    manager.RegisterExport({"rTXw65xmLIA", "sceKernelAllocateDirectMemory", "libKernel", gen,
        DirectV2::Allocate});
    manager.RegisterExport({"C0f7TJcbfac", "sceKernelAvailableDirectMemorySize", "libKernel", gen,
        DirectV2::Available});
    manager.RegisterExport({"NcaWUxfMNIQ", "sceKernelMapNamedDirectMemory", "libKernel", gen,
        DirectV2::MapNamed});
    manager.RegisterExport({"BQQniolj9tQ", "sceKernelMapDirectMemory2", "libKernel", gen,
        DirectV2::Map2});
    manager.RegisterExport({"MBuItvba6z8", "sceKernelReleaseDirectMemory", "libKernel", gen,
        DirectV2::ReleaseUnchecked});
    manager.RegisterExport({"hwVSPCmp5tM", "sceKernelCheckedReleaseDirectMemory", "libKernel", gen,
        DirectV2::CheckedRelease});
    manager.RegisterExport({"cQke9UuBQOk", "sceKernelMunmap", "libKernel", gen, DirectV2::Munmap});
    manager.RegisterExport({"UqDGjXA5yUM", "munmap", "libScePosix", gen, DirectV2::Munmap});
    manager.RegisterExport({"aNz11fnnzi4", "sceKernelAvailableFlexibleMemorySize", "libKernel", gen,
        DirectV2::AvailableFlexible});
    manager.RegisterExport({"n1-v6FgU7MQ", "sceKernelConfiguredFlexibleMemorySize", "libKernel", gen,
        DirectV2::ConfiguredFlexible});
    manager.RegisterExport({"mL8NDH86iQI", "sceKernelMapNamedFlexibleMemory", "libKernel", gen,
        DirectV2::MapNamedFlexibleMemory});
    manager.RegisterExport({"IWIBBdTHit4", "sceKernelMapFlexibleMemory", "libKernel", gen,
        DirectV2::MapFlexibleMemory});
    manager.RegisterExport({"4h6F1LLbTiw", "sceKernelMapNamedFlexibleMemoryInternal", "libKernel", gen,
        DirectV2::MapFlexibleMemory});
    manager.RegisterExport({"OMDRKKAZ8I4", "sceKernelDebugRaiseException", "libKernel", gen,
        DebugRaiseException});
    manager.RegisterExport({"zE-wXIZjLoM", "sceKernelDebugRaiseExceptionOnReleaseMode", "libKernel", gen,
        DebugRaiseExceptionOnReleaseMode});
    manager.RegisterExport({"6Z83sYWFlA8", "_exit", "libKernel", gen, ExitProcess});
    manager.RegisterExport({"n88vx3C5nW8", "gettimeofday", "libKernel", gen, GetTimeOfDay});
    manager.RegisterExport({"-o5uEDpN+oY", "sceKernelConvertUtcToLocaltime", "libKernel", gen,
        ConvertUtcToLocaltime});
    manager.RegisterExport({"0NTHN1NKONI", "sceKernelConvertLocaltimeToUtc", "libKernel", gen,
        ConvertLocaltimeToUtc});
    manager.RegisterExport({"f7KBOafysXo", "sceKernelGetModuleInfoFromAddr", "libKernel", gen,
        GetModuleInfoFromAddr});
    manager.RegisterExport({"kUpgrXIrz7Q", "sceKernelGetModuleInfo", "libKernel", gen,
        GetModuleInfo});
    manager.RegisterExport({"IuxnUuXk6Bg", "sceKernelGetModuleList", "libKernel", gen,
        GetModuleList});
    manager.RegisterExport({"vSMAm3cxYTY", "sceKernelMprotect", "libKernel", gen,
        Mprotect});
    manager.RegisterExport({"9JYNqN6jAKI", "sceKernelDebugOutText", "libKernel", gen,
        DebugOutText});
    manager.RegisterExport({"WkkeywLJcgU", "wcslen", "libc", gen, Wcslen});
    manager.RegisterExport({"0nV21JjYCH8", "wcsncpy", "libc", gen, Wcsncpy});
    manager.RegisterExport({"CyXs2l-1kNA", "_Iswctype", "libc", gen, Iswctype});
    manager.RegisterExport({"u0XOsuOmOzc", "vswprintf", "libc", gen, Vswprintf});
    manager.RegisterExport({"hcuQgD53UxM", "printf", "libc", gen, Printf});
    manager.RegisterExport({"tcVi5SivF7Q", "sprintf", "libc", gen, Sprintf});
    manager.RegisterExport({"+qitMEbkSWk", "vsprintf_s", "libc", gen, VsprintfS});
    manager.RegisterExport({"7oxv3PPCumo", "sceKernelReserveVirtualRange", "libKernel", gen,
        TracedReserveVirtualRange});
    manager.RegisterExport({"B+vc2AO2Zrc", "sceKernelAllocateMainDirectMemory", "libKernel", gen,
        DirectV2::AllocateMain});
    manager.RegisterExport({"L-Q3LEjIbgA", "sceKernelMapDirectMemory", "libKernel", gen,
        DirectV2::Map});
    manager.RegisterExport({"rVjRvHJ0X6c", "sceKernelVirtualQuery", "libKernel", gen,
        DirectV2::VirtualQuery});
    manager.RegisterExport({"2SKEx6bSq-4", "sceKernelBatchMap", "libKernel", gen,
        DirectV2::BatchMap});
    manager.RegisterExport({"kBJzF8x4SyE", "sceKernelBatchMap2", "libKernel", gen,
        DirectV2::BatchMap2});

    manager.RegisterExport({"F8bUHwAG284", "scePthreadMutexattrInit", "libKernel", gen, PthreadMutexattrInit});
    manager.RegisterExport({"smWEktiyyG0", "scePthreadMutexattrDestroy", "libKernel", gen, PthreadMutexattrDestroy});
    manager.RegisterExport({"iMp8QpE+XO4", "scePthreadMutexattrSettype", "libKernel", gen, PthreadMutexattrSettype});
    manager.RegisterExport({"1FGvU0i9saQ", "scePthreadMutexattrSetprotocol", "libKernel", gen, PthreadMutexattrSetprotocol});
    manager.RegisterExport({"dQHWEsJtoE4", "pthread_mutexattr_init", "libKernel", gen, PthreadMutexattrInit});
    manager.RegisterExport({"HF7lK46xzjY", "pthread_mutexattr_destroy", "libKernel", gen, PthreadMutexattrDestroy});
    manager.RegisterExport({"mDmgMOGVUqg", "pthread_mutexattr_settype", "libKernel", gen, PthreadMutexattrSettype});
    manager.RegisterExport({"5txKfcMUAok", "pthread_mutexattr_setprotocol", "libKernel", gen, PthreadMutexattrSetprotocol});
    manager.RegisterExport({"nsYoNRywwNg", "scePthreadAttrInit", "libKernel", gen, PthreadAttrInit});
    manager.RegisterExport({"62KCwEMmzcM", "scePthreadAttrDestroy", "libKernel", gen, PthreadAttrDestroy});
    manager.RegisterExport({"x1X76arYMxU", "scePthreadAttrGet", "libKernel", gen, PthreadAttrGet});
    manager.RegisterExport({"UTXzJbWhhTE", "scePthreadAttrSetstacksize", "libKernel", gen, PthreadAttrSetValue});
    manager.RegisterExport({"eXbUSpEaTsA", "scePthreadAttrSetinheritsched", "libKernel", gen, PthreadAttrSetValue});
    manager.RegisterExport({"4+h9EzwKF4I", "scePthreadAttrSetschedpolicy", "libKernel", gen, PthreadAttrSetValue});
    manager.RegisterExport({"DzES9hQF4f4", "scePthreadAttrSetschedparam", "libKernel", gen, PthreadAttrSetValue});
    manager.RegisterExport({"3qxgM4ezETA", "scePthreadAttrSetaffinity", "libKernel", gen, PthreadAttrSetValue});
    manager.RegisterExport({"-Wreprtu0Qs", "scePthreadAttrSetdetachstate", "libKernel", gen, PthreadAttrSetValue});
    manager.RegisterExport({"8+s5BzZjxSg", "scePthreadAttrGetaffinity", "libKernel", gen, PthreadAttrGetaffinity});
    manager.RegisterExport({"FXPWHNk8Of0", "scePthreadAttrGetschedparam", "libKernel", gen, PthreadAttrGetSchedParam});
    manager.RegisterExport({"wtkt-teR1so", "pthread_attr_init", "libKernel", gen, PthreadAttrInit});
    manager.RegisterExport({"zHchY8ft5pk", "pthread_attr_destroy", "libKernel", gen, PthreadAttrDestroy});
    manager.RegisterExport({"E+tyo3lp5Lw", "pthread_attr_setdetachstate", "libKernel", gen, PthreadAttrSetValue});
    manager.RegisterExport({"2Q0z6rnBrTE", "pthread_attr_setstacksize", "libKernel", gen, PthreadAttrSetValue});
    manager.RegisterExport({"euKRgm0Vn2M", "pthread_attr_setschedparam", "libKernel", gen, PthreadAttrSetSchedParam});
    manager.RegisterExport({"qlk9pSLsUmM", "pthread_attr_getschedparam", "libKernel", gen, PthreadAttrGetSchedParam});

    manager.RegisterExport({"TywrFKCoLGY", "sceSaveDataInitialize3", "libSceSaveData", gen, SaveDataInitialize3});
    manager.RegisterExport({"j3YMu1MVNNo", "sceUserServiceInitialize", "libSceUserService", gen, UserServiceInitialize});
    manager.RegisterExport({"m87BHxt-H60", "sceNpGameIntentInitialize", "libSceNpGameIntent", gen, NpGameIntentInitialize});
    manager.RegisterExport({"uoUpLGNkygk", "sceCommonDialogInitialize", "libSceCommonDialog", gen, CommonDialogInitialize});
    manager.RegisterExport({"UJ+Z7Q+4ck0", "sceNetCtlRegisterCallback", "libSceNetCtl", gen, NetCtlRegisterCallback});
    manager.RegisterExport({"dgJBaeJnGpo", "sceNetPoolCreate", "libSceNet", gen, NetPoolCreate});
    manager.RegisterExport({"K7RlrTkI-mw", "sceNetPoolDestroy", "libSceNet", gen, NetPoolDestroy});
    manager.RegisterExport({"rMyh97BU5pY", "sceNetGetMemoryPoolStats", "libSceNet", gen, NetGetMemoryPoolStats});
    manager.RegisterExport({"hdpVEUDFW3s", "sceSslInit", "libSceSsl", gen, SslInit});
    manager.RegisterExport({"3JCe3lCbQ8A", "sceHttp2Init", "libSceHttp2", gen, Http2Init});
    manager.RegisterExport({"+o9816YQhqQ", "sceNpWebApi2Initialize", "libSceNpWebApi2", gen, NpWebApi2Initialize});
    manager.RegisterExport({"ysmw6J-P8Ak", "sceNpSessionSignalingInitialize", "libSceNpSessionSignaling", gen, NpSessionSignalingInitialize});
    manager.RegisterExport({"CdWp0oHWGr0", "sceUserServiceGetInitialUser", "libSceUserService", gen, UserServiceGetInitialUser});
    manager.RegisterExport({"lPDO62PpJIA", "sceNpEntitlementAccessGetSkuFlag", "libSceNpEntitlementAccess", gen, NpEntitlementAccessGetSkuFlag});
    manager.RegisterExport({"eiqMCt9UshI", "sceNpCreateAsyncRequest", "libSceNpManager", gen, NpCreateAsyncRequest});
    manager.RegisterExport({"KfGZg2y73oM", "sceNpCheckNpReachability", "libSceNpManager", gen, NpCheckNpReachability});
    // NP startup chain shapes only; real UDS data, entitlement lists and HTTP
    // request/template connection semantics remain deferred.
    manager.RegisterExport({"A9cVMUtEp4Y", "sceHttpInit", "libSceHttp", gen, HttpInit});
    manager.RegisterExport({"0gYjPTR-6cY", "sceHttpCreateTemplate", "libSceHttp", gen, HttpCreateTemplate});
    manager.RegisterExport({"Cxwy7wHq4J0", "sceJsonInitializerInitializeV1", "libSceJson2", gen, JsonInitializerInitializeV1});
    manager.RegisterExport({"IXW-z8pggfg", "sceJsonInitializerInitialize2", "libSceJson2", Generation::Gen5, JsonInitializerInitialize2});
    manager.RegisterExport({"WV1GwM32NgY", "sceNpWebApi2PushEventCreateHandle", "libSceNpWebApi2", gen, NpWebApi2PushEventCreateHandle});
    manager.RegisterExport({"U8IfNl6-Css", "sceVoiceQoSInit", "libSceVoiceQos", gen, VoiceQoSInit});
    manager.RegisterExport({"nBDD66kiFW8", "sceShareInitialize", "libSceShareUtility", gen, ShareInitialize});
    manager.RegisterExport({"C4UgDHHPvdw", "sceNetResolverCreate", "libSceNet", gen, NetResolverCreate});
    manager.RegisterExport({"fZo48un7LK4", "sceSystemServiceParamGetInt", "libSceSystemService", gen, SystemServiceParamGetInt});
    manager.RegisterExport({"656LMQSrg6U", "sceSystemServiceReceiveEvent", "libSceSystemService", gen, SystemServiceReceiveEvent});
    manager.RegisterExport({"rPo6tV8D9bM", "sceSystemServiceGetStatus", "libSceSystemService", gen, SystemServiceGetStatus});
    manager.RegisterExport({"R9lA82OraNs", "sceAppContentInitialize", "libSceAppContent", gen, AppContentInitialize});
    manager.RegisterExport({"3Zl8BePTh9Y", "sceNpCheckCallback", "libSceNpManager", gen, NpCheckCallback});
    manager.RegisterExport({"iQw3iQPhvUQ", "sceNetCtlCheckCallback", "libSceNetCtl", gen, NetCtlCheckCallback});
    manager.RegisterExport({"uqcPJLWL08M", "sceNpPollAsync", "libSceNpManager", gen, NpPollAsync});
    manager.RegisterExport({"4oXYe9Xmk0Q", "sceKernelGetGPI", "libKernel", gen, KernelGetGPI});
    manager.RegisterExport({"ca7v6Cxulzs", "sceKernelSetGPO", "libKernel", gen, KernelSetGPO});

    // Reached PS5-only exports from the last rerun log. Shapes come from
    // SharpEmu and KytyPS5 only.
    manager.RegisterExport({"g2tViFIohHE", "sceAudioOut2Initialize", "libSceAudioOut2", Generation::Gen5, AudioOut2Initialize});
    manager.RegisterExport({"dl+4eHSzUu4", "sceAjmInitialize", "libSceAjm", Generation::Gen5, AjmInitialize});
    manager.RegisterExport({"Q3dyFuwGn64", "sceAjmModuleRegister", "libSceAjm", Generation::Gen5, AjmModuleRegister});
    manager.RegisterExport({"Wi7DtlLV+KI", "sceAjmModuleUnregister", "libSceAjm", Generation::Gen5, AjmModuleUnregister});
    manager.RegisterExport({"MHur6qCsUus", "sceAjmFinalize", "libSceAjm", Generation::Gen5, AjmFinalize});
    manager.RegisterExport({"MmpF1XsQiHw", "sceAjmBatchInitialize", "libSceAjm", Generation::Gen5, AjmBatchInitialize});
    manager.RegisterExport({"8aI7R7WaOlc", "sceAmprCommandBufferConstructor", "libSceAmpr", Generation::Gen5, AmprCommandBufferConstructor});
    manager.RegisterExport({"a8uLzYY--tM", "sceAmprAprCommandBufferConstructor", "libSceAmpr", Generation::Gen5, AmprAprCommandBufferConstructor});
    manager.RegisterExport({"N-FSPA4S3nI", "sceAmprCommandBufferSetBuffer", "libSceAmpr", Generation::Gen5, AmprCommandBufferSetBuffer});
    manager.RegisterExport({"18B2NS1y9UU", "sceRtcGetCurrentTick", "libSceRtc", gen, RtcGetCurrentTick});
    manager.RegisterExport({"ZPD1YOKI+Kw", "sceRtcGetCurrentClockLocalTime", "libSceRtc", gen, RtcGetCurrentClockLocalTime});
    manager.RegisterExport({"8w-H19ip48I", "sceRtcGetTick", "libSceRtc", gen, RtcGetTick});
    manager.RegisterExport({"ueega6v3GUw", "sceRtcSetTick", "libSceRtc", gen, RtcSetTick});
    manager.RegisterExport({"hZIg1EWGsHM", "sceUltInitialize", "libSceUlt", gen, UltInitialize});
    // NP signed-out/offline shapes.
    manager.RegisterExport({"eQH7nWPcAgc", "sceNpGetState", "libSceNpManager", gen, NpGetState});
    manager.RegisterExport({"JT+t00a3TxA", "sceNpGetAccountCountryA", "libSceNpManager", gen, NpGetAccountCountryA});
    manager.RegisterExport({"S7QTn72PrDw", "sceNpDeleteRequest", "libSceNpManager", gen, NpDeleteRequest});
    // Reached AIO init pair from PPSA07426 and PPSA02113.
    manager.RegisterExport({"nu4a0-arQis", "sceKernelAioInitializeParam", "libKernel", gen, KernelAioInitializeParam});
    manager.RegisterExport({"vYU8P9Td2Zo", "sceKernelAioInitializeImpl", "libKernel", gen, KernelAioInitializeImpl});
}

} // namespace Layra::Libs::Kernel::RuntimeCompat
