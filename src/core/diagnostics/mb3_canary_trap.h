// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Diagnostic only, enabled with LAYRA_DIAG_CANARY_TRAP=1.
// Watches checked guest stores for MallocBinned3 FPoolInfoLarge pool pages.
// When the guest reports a MallocBinned3 Corruption Canary failure, this dumps
// the bad header, a 256-byte hex window around it, and the last 64 guest stores
// to that page. It also logs the first write to a pool metadata page from a
// guest PC outside the pool-fill code. This header never changes emulator
// behavior.

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <Zydis/Zydis.h>

#include "mb3_canary_diag.h"
#include "../../hle/cpu_context.h"
#include "../../logging/log.h"
#include "../memory/virtual_memory.h"

namespace Layra::Core::Diagnostics::Mb3CanaryTrap {

constexpr uint64_t kWindowSize = 0x10000;
constexpr uint64_t kSlotSize = 16;
constexpr uint64_t kSlotCount = kWindowSize / kSlotSize;
constexpr size_t kSlotMaskWords = static_cast<size_t>(kSlotCount / 64);
constexpr size_t kRingSize = 64;
constexpr size_t kMaxPages = 1024;
constexpr size_t kMaxWriterPcs = 64;
constexpr size_t kMaxHits = 8;
constexpr uint32_t kLargeUnassigned = 0x39431234u;
constexpr uint32_t kLargeAssigned = 0x17ea5678u;

inline bool Enabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("LAYRA_DIAG_CANARY_TRAP");
        return value != nullptr && value[0] == '1' && value[1] == '\0';
    }();
    return enabled;
}

inline thread_local bool t_suppress = false;

inline std::string Hex(uint64_t value) {
    char text[32]{};
    std::snprintf(text, sizeof(text), "0x%llx", static_cast<unsigned long long>(value));
    return text;
}

inline uint32_t LoadU32(const uint8_t* data) {
    uint32_t value = 0;
    std::memcpy(&value, data, sizeof(value));
    return value;
}

inline uint64_t LoadU64(const uint8_t* data) {
    uint64_t value = 0;
    std::memcpy(&value, data, sizeof(value));
    return value;
}

inline std::string HexBytes(const uint8_t* data, size_t length) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string text;
    text.reserve(length * 2);
    for (size_t index = 0; index < length; ++index) {
        text.push_back(kDigits[data[index] >> 4]);
        text.push_back(kDigits[data[index] & 0x0f]);
    }
    return text;
}

inline void Emit(const std::string& line) {
    LOG_INFO("CANARY_TRAP", line);
}

struct SuppressGuard {
    bool trap;
    bool mb3;
    SuppressGuard() : trap(t_suppress), mb3(Mb3Canary::t_suppress) {
        t_suppress = true;
        Mb3Canary::t_suppress = true;
    }
    ~SuppressGuard() {
        t_suppress = trap;
        Mb3Canary::t_suppress = mb3;
    }
};

struct StoreRecord {
    uint64_t seq = 0;
    uint64_t guestPc = 0;
    uint64_t address = 0;
    uint64_t value = 0;
    uint32_t width = 0;
};

struct TrapHit {
    uint64_t seq = 0;
    uint64_t guestPc = 0;
    uint64_t address = 0;
    uint64_t value = 0;
    uint64_t pageBase = 0;
    uint32_t width = 0;
};

struct PageState {
    uint64_t base = 0;
    std::array<StoreRecord, kRingSize> ring{};
    size_t ringHead = 0;
    size_t ringCount = 0;
    uint64_t totalStores = 0;
    uint64_t totalReads = 0;
    std::array<uint64_t, kSlotMaskWords> fullSlotMask{};
    std::array<uint64_t, kSlotMaskWords> canarySlotMask{};
    uint64_t fullSlotWrites = 0;
    bool poolPage = false;
    std::unordered_set<uint64_t> allocatorPcs;
    std::unordered_set<uint64_t> foreignPcs;
    uint64_t lastZeroReadSeq = 0;
    uint64_t lastZeroReadAddress = 0;
    uint64_t lastZeroReadPc = 0;
};

struct PendingWrite {
    bool newPoolPage = false;
    uint64_t newPoolBase = 0;
    uint64_t newPoolStores = 0;
    size_t newPoolWriterPcs = 0;
    bool hasHit = false;
    size_t hitIndex = 0;
    TrapHit hit;
};

struct State {
    std::mutex mutex;
    uint64_t nextSeq = 1;
    std::unordered_map<uint64_t, PageState> pages;
    std::deque<uint64_t> pageOrder;
    std::array<TrapHit, kMaxHits> hits{};
    size_t hitCount = 0;
    uint64_t droppedPages = 0;
    uint64_t droppedHits = 0;
    uint64_t poolPageCount = 0;
    bool dumped = false;
};

inline State& GetState() {
    static State state;
    return state;
}

inline void Reset() {
    auto& state = GetState();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.nextSeq = 1;
    state.pages.clear();
    state.pageOrder.clear();
    state.hits = {};
    state.hitCount = 0;
    state.droppedPages = 0;
    state.droppedHits = 0;
    state.poolPageCount = 0;
    state.dumped = false;
}

inline bool SlotMaskBit(const std::array<uint64_t, kSlotMaskWords>& mask, uint64_t slot) {
    return slot < kSlotCount && (mask[slot >> 6] & (1ULL << (slot & 63))) != 0;
}

inline void SetSlotMaskBit(std::array<uint64_t, kSlotMaskWords>& mask, uint64_t slot) {
    if (slot < kSlotCount) mask[slot >> 6] |= (1ULL << (slot & 63));
}

inline uint64_t SlotMaskCount(const std::array<uint64_t, kSlotMaskWords>& mask) {
    uint64_t count = 0;
    for (uint64_t word : mask) {
        while (word != 0) {
            word &= word - 1;
            ++count;
        }
    }
    return count;
}

inline PageState* GetOrCreatePageLocked(State& state, uint64_t base) {
    auto found = state.pages.find(base);
    if (found != state.pages.end()) return &found->second;
    if (state.pages.size() >= kMaxPages && !state.pageOrder.empty()) {
        const uint64_t evicted = state.pageOrder.front();
        state.pageOrder.pop_front();
        auto old = state.pages.find(evicted);
        if (old != state.pages.end()) {
            if (old->second.poolPage && state.poolPageCount != 0) --state.poolPageCount;
            state.pages.erase(old);
        }
        ++state.droppedPages;
    }
    PageState page;
    page.base = base;
    auto inserted = state.pages.emplace(base, std::move(page));
    state.pageOrder.push_back(base);
    return &inserted.first->second;
}

inline void NoteRead(uint64_t address, size_t length, const uint8_t* data) {
    if (!Enabled() || t_suppress || data == nullptr || length < sizeof(uint32_t)) return;
    if ((address & (kSlotSize - 1)) != 0) return;
    if (LoadU32(data) != 0) return;
    auto& state = GetState();
    std::lock_guard<std::mutex> lock(state.mutex);
    const uint64_t pageBase = address & ~(kWindowSize - 1);
    auto found = state.pages.find(pageBase);
    if (found == state.pages.end()) return;
    PageState& page = found->second;
    const uint64_t seq = state.nextSeq++;
    ++page.totalReads;
    page.lastZeroReadSeq = seq;
    page.lastZeroReadAddress = address;
    page.lastZeroReadPc = Mb3Canary::GuestPc();
}

inline void NoteWrite(uint64_t address, size_t length, const uint8_t* data,
                      PendingWrite* pending) {
    if (!Enabled() || t_suppress || data == nullptr || length == 0) return;
    const uint64_t pageBase = address & ~(kWindowSize - 1);
    const uint64_t guestPc = Mb3Canary::GuestPc();
    uint64_t value = 0;
    std::memcpy(&value, data, (std::min)(length, sizeof(value)));
    auto& state = GetState();
    std::lock_guard<std::mutex> lock(state.mutex);
    PageState& page = *GetOrCreatePageLocked(state, pageBase);
    const uint64_t seq = state.nextSeq++;

    StoreRecord record;
    record.seq = seq;
    record.guestPc = guestPc;
    record.address = address;
    record.value = value;
    record.width = static_cast<uint32_t>(
        (std::min)(length, static_cast<size_t>(UINT32_MAX)));
    page.ring[page.ringHead] = record;
    page.ringHead = (page.ringHead + 1) % kRingSize;
    if (page.ringCount < kRingSize) ++page.ringCount;
    ++page.totalStores;

    const bool wasPool = page.poolPage;
    bool hasCanary = false;
    uint64_t slotAddress = (address + (kSlotSize - 1)) & ~(kSlotSize - 1);
    for (;;) {
        if (slotAddress < address) break;
        const uint64_t offset = slotAddress - address;
        if (offset + sizeof(uint32_t) > length) break;
        if (slotAddress >= pageBase && slotAddress - pageBase < kWindowSize) {
            const uint64_t slotIndex = (slotAddress - pageBase) / kSlotSize;
            const uint32_t canary = LoadU32(data + offset);
            if (canary == kLargeUnassigned || canary == kLargeAssigned) {
                hasCanary = true;
                if (SlotMaskBit(page.canarySlotMask, slotIndex)) {
                    // Already marked.
                } else {
                    SetSlotMaskBit(page.canarySlotMask, slotIndex);
                }
            }
            if (!wasPool && offset + kSlotSize <= length) {
                SetSlotMaskBit(page.fullSlotMask, slotIndex);
                ++page.fullSlotWrites;
            }
        }
        if (slotAddress > UINT64_MAX - kSlotSize) break;
        slotAddress += kSlotSize;
    }

    if (!wasPool) {
        if (page.allocatorPcs.size() < kMaxWriterPcs) page.allocatorPcs.insert(guestPc);
        const bool fullCoverage =
            SlotMaskCount(page.fullSlotMask) == kSlotCount &&
            page.fullSlotWrites >= kSlotCount;
        const bool canaryCoverage = SlotMaskCount(page.canarySlotMask) == kSlotCount;
        if (fullCoverage || canaryCoverage) {
            page.poolPage = true;
            ++state.poolPageCount;
            if (pending != nullptr) {
                pending->newPoolPage = true;
                pending->newPoolBase = pageBase;
                pending->newPoolStores = page.totalStores;
                pending->newPoolWriterPcs = page.allocatorPcs.size();
            }
        }
    } else if (hasCanary) {
        if (page.allocatorPcs.find(guestPc) == page.allocatorPcs.end() &&
            page.allocatorPcs.size() < kMaxWriterPcs) {
            page.allocatorPcs.insert(guestPc);
        }
    } else if (page.allocatorPcs.find(guestPc) == page.allocatorPcs.end() &&
               page.foreignPcs.find(guestPc) == page.foreignPcs.end()) {
        page.foreignPcs.insert(guestPc);
        TrapHit hit;
        hit.seq = seq;
        hit.guestPc = guestPc;
        hit.address = address;
        hit.value = value;
        hit.pageBase = pageBase;
        hit.width = record.width;
        if (state.hitCount < kMaxHits) {
            const size_t hitIndex = state.hitCount;
            state.hits[state.hitCount++] = hit;
            if (pending != nullptr) {
                pending->hasHit = true;
                pending->hitIndex = hitIndex;
                pending->hit = hit;
            }
        } else {
            ++state.droppedHits;
        }
    }
}

inline std::string DecodeInstruction(const Memory::IVirtualMemory& memory, uint64_t pc) {
    if (pc == 0) return "unknown";
    uint8_t bytes[15]{};
    bool readable = false;
    {
        SuppressGuard guard;
        readable = memory.TryRead(pc, bytes, sizeof(bytes));
    }
    if (!readable) return "unreadable";
    ZydisDecoder decoder{};
    ZydisFormatter formatter{};
    if (!ZYAN_SUCCESS(ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64,
                                       ZYDIS_STACK_WIDTH_64)) ||
        !ZYAN_SUCCESS(ZydisFormatterInit(&formatter, ZYDIS_FORMATTER_STYLE_INTEL))) {
        return "decode_failed";
    }
    ZydisDecodedInstruction instruction{};
    ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT]{};
    if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, bytes, sizeof(bytes),
                                             &instruction, operands))) {
        return "decode_failed";
    }
    char text[192]{};
    if (!ZYAN_SUCCESS(ZydisFormatterFormatInstruction(&formatter, &instruction, operands,
            instruction.operand_count_visible, text, sizeof(text), pc, nullptr))) {
        return "format_failed";
    }
    return text;
}

inline void FlushWrite(const Memory::IVirtualMemory& memory, const PendingWrite& pending) {
    if (!Enabled()) return;
    if (pending.newPoolPage) {
        Emit("watch_trap pool_page_detected base=" + Hex(pending.newPoolBase) +
             " total_stores=" + std::to_string(pending.newPoolStores) +
             " writer_pcs=" + std::to_string(pending.newPoolWriterPcs));
    }
    if (pending.hasHit) {
        const std::string instruction = DecodeInstruction(memory, pending.hit.guestPc);
        Emit(std::string(pending.hitIndex == 0 ? "watch_trap first_foreign_write"
                                                : "watch_trap foreign_write") +
             " index=" + std::to_string(pending.hitIndex) +
             " seq=" + std::to_string(pending.hit.seq) +
             " guest_pc=" + Hex(pending.hit.guestPc) +
             " instruction=\"" + instruction + "\"" +
             " width=" + std::to_string(pending.hit.width) +
             " address=" + Hex(pending.hit.address) +
             " value=" + Hex(pending.hit.value) +
             " page=" + Hex(pending.hit.pageBase));
    }
}

inline bool ReadWindow(const Memory::IVirtualMemory& memory, uint64_t base,
                       std::vector<uint8_t>& bytes) {
    bytes.assign(static_cast<size_t>(kWindowSize), 0);
    bool any = false;
    SuppressGuard guard;
    for (uint64_t offset = 0; offset < kWindowSize; offset += 0x1000) {
        if (memory.TryRead(base + offset, bytes.data() + offset, 0x1000)) any = true;
    }
    return any;
}

inline bool ReadBytes(const Memory::IVirtualMemory& memory, uint64_t address,
                      uint8_t* out, size_t length) {
    SuppressGuard guard;
    return memory.TryRead(address, out, length);
}

inline uint64_t ParseHexValue(std::string_view text, size_t pos) {
    uint64_t value = 0;
    for (; pos < text.size(); ++pos) {
        const char c = text[pos];
        uint64_t digit = 0;
        if (c >= '0' && c <= '9') digit = static_cast<uint64_t>(c - '0');
        else if (c >= 'a' && c <= 'f') digit = static_cast<uint64_t>(10 + c - 'a');
        else if (c >= 'A' && c <= 'F') digit = static_cast<uint64_t>(10 + c - 'A');
        else break;
        value = (value << 4) | digit;
    }
    return value;
}

inline void OnFailure(HLE::CpuContext& ctx, uint64_t actual, uint64_t expected) {
    if (!Enabled()) return;
    auto& state = GetState();
    PageState page;
    bool havePage = false;
    std::array<TrapHit, kMaxHits> hits{};
    size_t hitCount = 0;
    uint64_t poolPageCount = 0;
    uint64_t droppedPages = 0;
    uint64_t droppedHits = 0;
    uint64_t pageCount = 0;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.dumped) return;
        state.dumped = true;
        poolPageCount = state.poolPageCount;
        droppedPages = state.droppedPages;
        droppedHits = state.droppedHits;
        pageCount = state.pages.size();
        hitCount = state.hitCount;
        hits = state.hits;
        bool haveBest = false;
        std::tuple<int, uint64_t, uint64_t> bestKey{};
        for (const auto& entry : state.pages) {
            const PageState& candidate = entry.second;
            const auto key = std::make_tuple(candidate.poolPage ? 1 : 0,
                candidate.lastZeroReadSeq, candidate.totalStores);
            if (!haveBest || key > bestKey) {
                haveBest = true;
                bestKey = key;
                page = candidate;
                havePage = true;
            }
        }
    }

    Memory::IVirtualMemory& memory = ctx.Memory();
    Emit("canary_trap begin trigger=guest_canary_message actual=" + Hex(actual) +
         " expected=" + Hex(expected) +
         " pages=" + std::to_string(pageCount) +
         " pool_pages=" + std::to_string(poolPageCount) +
         " watch_hits=" + std::to_string(hitCount) +
         " dropped_pages=" + std::to_string(droppedPages) +
         " dropped_hits=" + std::to_string(droppedHits) +
         " guest_pc=" + Hex(Mb3Canary::GuestPc()));
    if (!havePage) {
        Emit("canary_trap header bad_header=none page=none expected=" + Hex(expected) +
             " actual=" + Hex(actual) + " alloc_size=0x0 vm_size_div=0x0 commit_size=0x0"
             " bin_size=unknown hex=unavailable");
        Emit("canary_trap end");
        return;
    }

    std::vector<uint8_t> window;
    const bool windowAny = ReadWindow(memory, page.base, window);
    uint64_t badHeader = 0;
    if (page.lastZeroReadAddress >= page.base &&
        page.lastZeroReadAddress - page.base < kWindowSize &&
        (page.lastZeroReadAddress & (kSlotSize - 1)) == 0) {
        badHeader = page.lastZeroReadAddress;
    }
    uint64_t matchCount = 0;
    uint64_t firstMatch = 0;
    if (windowAny) {
        for (uint64_t index = 0; index < kSlotCount; ++index) {
            const uint64_t offset = index * kSlotSize;
            if (LoadU32(window.data() + offset) == actual) {
                if (matchCount == 0) firstMatch = page.base + offset;
                ++matchCount;
            }
        }
    }
    const auto headerMatchesActual = [&](uint64_t headerAddress) {
        if (!windowAny || headerAddress < page.base) return false;
        const uint64_t offset = headerAddress - page.base;
        return offset + sizeof(uint32_t) <= kWindowSize &&
            LoadU32(window.data() + offset) == actual;
    };
    if (badHeader == 0 || (windowAny && !headerMatchesActual(badHeader))) {
        if (matchCount == 1) badHeader = firstMatch;
        else if (badHeader == 0 && matchCount != 0) badHeader = firstMatch;
    }
    if (badHeader == 0) badHeader = page.base;

    uint32_t canaryNow = 0;
    uint32_t allocSize = 0;
    uint32_t vmSizeDiv = 0;
    uint32_t commitSize = 0;
    bool headerReadable = false;
    if (windowAny && badHeader >= page.base &&
        badHeader - page.base + kSlotSize <= kWindowSize) {
        const uint8_t* raw = window.data() + (badHeader - page.base);
        canaryNow = LoadU32(raw);
        allocSize = LoadU32(raw + 4);
        vmSizeDiv = LoadU32(raw + 8);
        commitSize = LoadU32(raw + 12);
        headerReadable = true;
    } else {
        uint8_t raw[kSlotSize]{};
        headerReadable = ReadBytes(memory, badHeader, raw, sizeof(raw));
        if (headerReadable) {
            canaryNow = LoadU32(raw);
            allocSize = LoadU32(raw + 4);
            vmSizeDiv = LoadU32(raw + 8);
            commitSize = LoadU32(raw + 12);
        }
    }
    const bool havePoolIndex = badHeader >= page.base &&
        badHeader - page.base < kWindowSize &&
        ((badHeader - page.base) % kSlotSize) == 0;
    const uint64_t poolIndex = havePoolIndex ? (badHeader - page.base) / kSlotSize : 0;
    // FPoolInfoLarge is 16 bytes: Canary(+0), AllocSize(+4),
    // VMSizeDivVirtualSizeAlignment(+8), CommitSize(+12). It has no bin-size
    // field; bin size lives in FPoolTable, so this logs the header sizes and
    // reports bin_size as unknown.
    Emit("canary_trap header bad_header=" + Hex(badHeader) +
         " page=" + Hex(page.base) +
         " pool_index=" + (havePoolIndex ? std::to_string(poolIndex) : std::string("unknown")) +
         " expected=" + Hex(expected) +
         " actual=" + Hex(actual) +
         " canary_now=" + Hex(canaryNow) +
         " header_readable=" + (headerReadable ? "1" : "0") +
         " alloc_size=" + Hex(allocSize) +
         " vm_size_div=" + Hex(vmSizeDiv) +
         " commit_size=" + Hex(commitSize) +
         " bin_size=unknown");

    uint64_t dumpStart = badHeader;
    if (dumpStart > page.base + kWindowSize - 256) dumpStart = page.base + kWindowSize - 256;
    if (dumpStart >= page.base + 128) dumpStart -= 128;
    else dumpStart = page.base;
    dumpStart &= ~uint64_t{0x0f};
    if (dumpStart + 256 > page.base + kWindowSize) dumpStart = page.base + kWindowSize - 256;
    for (uint64_t offset = 0; offset < 256; offset += 16) {
        const uint64_t address = dumpStart + offset;
        uint8_t row[16]{};
        bool ok = false;
        if (windowAny && address >= page.base && address - page.base + 16 <= kWindowSize) {
            std::memcpy(row, window.data() + (address - page.base), sizeof(row));
            ok = true;
        } else {
            ok = ReadBytes(memory, address, row, sizeof(row));
        }
        if (ok) {
            Emit("canary_trap hex addr=" + Hex(address) + " bytes=" + HexBytes(row, 16));
        } else {
            Emit("canary_trap hex addr=" + Hex(address) + " unreadable=1");
        }
    }

    Emit("canary_trap ring count=" + std::to_string(page.ringCount) +
         " total_stores=" + std::to_string(page.totalStores) +
         " page=" + Hex(page.base));
    std::unordered_map<uint64_t, std::string> decoded;
    const size_t oldest = (page.ringHead + kRingSize - page.ringCount) % kRingSize;
    for (size_t index = 0; index < page.ringCount; ++index) {
        const StoreRecord& record = page.ring[(oldest + index) % kRingSize];
        std::string instruction;
        auto cached = decoded.find(record.guestPc);
        if (cached != decoded.end()) {
            instruction = cached->second;
        } else {
            instruction = DecodeInstruction(memory, record.guestPc);
            decoded.emplace(record.guestPc, instruction);
        }
        Emit("canary_trap store seq=" + std::to_string(record.seq) +
             " guest_pc=" + Hex(record.guestPc) +
             " instruction=\"" + instruction + "\"" +
             " width=" + std::to_string(record.width) +
             " address=" + Hex(record.address) +
             " value=" + Hex(record.value));
    }

    for (size_t index = 0; index < hitCount; ++index) {
        const TrapHit& hit = hits[index];
        const std::string instruction = DecodeInstruction(memory, hit.guestPc);
        Emit("canary_trap foreign_write index=" + std::to_string(index) +
             " seq=" + std::to_string(hit.seq) +
             " guest_pc=" + Hex(hit.guestPc) +
             " instruction=\"" + instruction + "\"" +
             " width=" + std::to_string(hit.width) +
             " address=" + Hex(hit.address) +
             " value=" + Hex(hit.value) +
             " page=" + Hex(hit.pageBase));
    }
    Emit("canary_trap end");
}

inline void CheckCanaryMessage(HLE::CpuContext& ctx, const uint8_t* data, size_t length) {
    if (!Enabled() || data == nullptr || length == 0) return;
    const std::string_view text(reinterpret_cast<const char*>(data), length);
    constexpr std::string_view kNeedle = "MallocBinned3 Corruption Canary was 0x";
    const size_t position = text.find(kNeedle);
    if (position == std::string_view::npos) return;
    const size_t valuePosition = position + kNeedle.size();
    const uint64_t actual = ParseHexValue(text, valuePosition);
    uint64_t expected = 0;
    const size_t willPosition = text.find("will be 0x", valuePosition);
    if (willPosition != std::string_view::npos) {
        expected = ParseHexValue(text, willPosition + 10);
    } else {
        const size_t shouldPosition = text.find("should be 0x", valuePosition);
        if (shouldPosition != std::string_view::npos) {
            expected = ParseHexValue(text, shouldPosition + 12);
        }
    }
    OnFailure(ctx, actual, expected);
}

} // namespace Layra::Core::Diagnostics::Mb3CanaryTrap
