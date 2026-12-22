// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "libc_internal_exports.h"

#include "../../core/loader/program_header.h"
#include "../../hle/hle_data_symbols.h"
#include "../../logging/log.h"

#include <iomanip>
#include <limits>
#include <mutex>
#include <sstream>

namespace Layra::Libs::LibcInternal {

using namespace HLE;

namespace {

constexpr uint64_t kHeapTraceInfoSize = 32;
constexpr uint64_t kHeapTraceTableEntryCount = 64;
constexpr uint64_t kHeapTraceMaskOffset = 0;
constexpr uint64_t kHeapTraceTableOffset = kHeapTraceMaskOffset + sizeof(uint64_t);
constexpr uint64_t kHeapTraceStorageSize =
    kHeapTraceTableOffset + kHeapTraceTableEntryCount * sizeof(uint64_t);
constexpr uint64_t kHeapTraceArenaBase = 0x00006FFE10000000ULL;
constexpr uint64_t kHeapTraceArenaChunk = 0x10000ULL;

std::mutex g_heapTraceMutex;
Core::Memory::IVirtualMemory* g_heapTraceMemory = nullptr;
uint64_t g_heapTraceStorage = 0;

int SetError(CpuContext& ctx, OrbisGen2Result result) {
    return ctx.SetReturn(result);
}

bool EnsureHeapTraceStorage(CpuContext& ctx, uint64_t& storageAddress) {
    std::lock_guard<std::mutex> lock(g_heapTraceMutex);
    Core::Memory::IVirtualMemory& memory = ctx.Memory();
    if (g_heapTraceMemory == &memory && g_heapTraceStorage != 0) {
        uint64_t probe = 0;
        if (memory.TryRead(g_heapTraceStorage,
                reinterpret_cast<uint8_t*>(&probe), sizeof(probe))) {
            storageAddress = g_heapTraceStorage;
            return true;
        }
    }
    try {
        memory.Map(kHeapTraceArenaBase, kHeapTraceArenaChunk, 0, nullptr, 0,
            Core::Loader::ProgramHeaderFlags::Read |
                Core::Loader::ProgramHeaderFlags::Write);
    } catch (const std::exception&) {
        g_heapTraceMemory = nullptr;
        g_heapTraceStorage = 0;
        return false;
    }
    uint8_t zeroes[kHeapTraceStorageSize]{};
    if (!memory.TryWrite(kHeapTraceArenaBase, zeroes, sizeof(zeroes))) {
        g_heapTraceMemory = nullptr;
        g_heapTraceStorage = 0;
        return false;
    }
    g_heapTraceMemory = &memory;
    g_heapTraceStorage = kHeapTraceArenaBase;
    storageAddress = g_heapTraceStorage;
    return true;
}

int ReturnCtypeTable(CpuContext& ctx, HleDataSymbols::LibcCtypeTable table) {
    // The tables live in the runtime's guest data page. Returning a host
    // pointer here would make every guest index dereference host memory.
    if (HleDataSymbols::Active() == nullptr) {
        LOG_ERROR("LIBC_INTERNAL", "ctype accessor called without an active HLE data page");
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    }
    const uint64_t address = HleDataSymbols::LibcCtypeTableAddress(table);
    std::ostringstream addressText;
    addressText << "0x" << std::hex << address;
    LOG_INFO("LIBC_INTERNAL", std::string("ctype accessor ") +
        (table == HleDataSymbols::LibcCtypeTable::Ctype ? "_Getpctype" :
         table == HleDataSymbols::LibcCtypeTable::ToLower ? "_Getptolower" :
         "_Getptoupper") + " -> " + addressText.str());
    ctx.SetReg(CpuRegister::Rax, address);
    return 0;
}

} // namespace

void LibcInternalExports::RegisterExports(ModuleManager& manager) {
    const auto gen = Generation::Gen4 | Generation::Gen5;
    manager.RegisterExport({HleDataSymbols::kGetPctypeNid, "_Getpctype",
        "libSceLibcInternal", gen, GetPctype});
    manager.RegisterExport({HleDataSymbols::kGetPtoLowerNid, "_Getptolower",
        "libSceLibcInternal", gen, GetPtoLower});
    manager.RegisterExport({HleDataSymbols::kGetPtoUpperNid, "_Getptoupper",
        "libSceLibcInternal", gen, GetPtoUpper});
    manager.RegisterExport({"NWtTN10cJzE", "sceLibcHeapGetTraceInfo",
        "LibcInternalExt", gen, HeapGetTraceInfo});
    LOG_INFO("LIBC_INTERNAL", "Registered libSceLibcInternal C-locale ctype accessors and LibcInternalExt heap trace info.");
}

int LibcInternalExports::GetPctype(CpuContext& ctx) {
    return ReturnCtypeTable(ctx, HleDataSymbols::LibcCtypeTable::Ctype);
}

int LibcInternalExports::GetPtoLower(CpuContext& ctx) {
    return ReturnCtypeTable(ctx, HleDataSymbols::LibcCtypeTable::ToLower);
}

int LibcInternalExports::GetPtoUpper(CpuContext& ctx) {
    return ReturnCtypeTable(ctx, HleDataSymbols::LibcCtypeTable::ToUpper);
}

int LibcInternalExports::HeapGetTraceInfo(CpuContext& ctx) {
    const uint64_t infoAddress = ctx[CpuRegister::Rdi];
    if (infoAddress == 0)
        return SetError(ctx, OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    uint64_t infoSize = 0;
    if (!ctx.TryReadUInt64(infoAddress, infoSize) ||
        infoSize != kHeapTraceInfoSize) {
        return SetError(ctx, OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }
    if (infoAddress > (std::numeric_limits<uint64_t>::max)() - 24)
        return SetError(ctx, OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    uint64_t storageAddress = 0;
    if (!EnsureHeapTraceStorage(ctx, storageAddress))
        return SetError(ctx, OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    const uint64_t maskAddress = storageAddress + kHeapTraceMaskOffset;
    const uint64_t tableAddress = storageAddress + kHeapTraceTableOffset;
    if (!ctx.TryWriteUInt64(infoAddress + 16, maskAddress) ||
        !ctx.TryWriteUInt64(infoAddress + 24, tableAddress)) {
        return SetError(ctx, OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return static_cast<int>(OrbisGen2Result::ORBIS_GEN2_OK);
}

} // namespace Layra::Libs::LibcInternal
