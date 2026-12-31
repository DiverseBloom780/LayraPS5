// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Diagnostic only, enabled with LAYRA_DIAG_MB3_CANARY=1.
// Watches checked guest memory accesses for the MallocBinned3 FPoolInfoLarge
// constructor canary (0x39431234) and dumps the pool page and mapping history
// when the guest reports the 0x0 -> 0x17ea5678 SetCanary failure.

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
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../../hle/cpu_context.h"
#include "../memory/virtual_memory.h"
#include "../../logging/log.h"

namespace Layra::Core::Diagnostics::Mb3Canary {

constexpr uint32_t kLargeUnassigned = 0x39431234u;
constexpr uint32_t kLargeAssigned = 0x17ea5678u;
constexpr uint64_t kSlotSize = 16;
constexpr uint64_t kWindowSize = 0x10000;
constexpr uint64_t kDirectPageSize = 0x4000;
constexpr uint64_t kSentinelPattern64 = 0x0002400100024001ULL;
constexpr uint32_t kSentinelPattern32 = 0x00024001u;

inline bool Enabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("LAYRA_DIAG_MB3_CANARY");
        return value != nullptr && value[0] == '1' && value[1] == '\0';
    }();
    return enabled;
}

inline thread_local bool t_suppress = false;
inline thread_local uint64_t t_guestThreadId = 0;
inline thread_local uint64_t t_guestPc = 0;

inline uint64_t HostThreadId() {
    return static_cast<uint64_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
}
inline uint64_t GuestThreadId() { return t_guestThreadId; }
inline void SetCurrentGuestThreadId(uint64_t value) { t_guestThreadId = value; }
inline uint64_t GuestPc() { return t_guestPc; }
inline void SetCurrentGuestPc(uint64_t value) { t_guestPc = value; }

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
inline bool MatchesSentinel(uint64_t value) {
    return value == kSentinelPattern64 ||
        static_cast<uint32_t>(value) == kSentinelPattern32 ||
        static_cast<uint32_t>(value >> 32) == kSentinelPattern32;
}
inline bool DataHasSentinel(const uint8_t* data, size_t length, uint64_t& matchedValue) {
    for (size_t offset = 0; offset + sizeof(uint64_t) <= length; ++offset) {
        const uint64_t value = LoadU64(data + offset);
        if (value == kSentinelPattern64) {
            matchedValue = value;
            return true;
        }
    }
    for (size_t offset = 0; offset + sizeof(uint32_t) <= length; ++offset) {
        const uint32_t value = LoadU32(data + offset);
        if (value == kSentinelPattern32) {
            matchedValue = value;
            return true;
        }
    }
    return false;
}
inline uint64_t ReadU64At(const Memory::IVirtualMemory& memory, uint64_t address, bool& ok) {
    uint8_t bytes[8]{};
    ok = false;
    if (t_suppress) {
        ok = memory.TryRead(address, bytes, sizeof(bytes));
    } else {
        t_suppress = true;
        ok = memory.TryRead(address, bytes, sizeof(bytes));
        t_suppress = false;
    }
    return ok ? LoadU64(bytes) : 0;
}

struct TouchEvent {
    uint64_t seq = 0;
    uint64_t address = 0;
    uint32_t length = 0;
    bool write = false;
    bool canaryWrite = false;
    uint64_t value = 0;
    uint64_t hostThread = 0;
    uint64_t guestThread = 0;
    uint64_t guestPc = 0;
};

struct CandidatePage {
    uint64_t base = 0;
    bool trackedByCanary = false;
    bool trackedByMap = false;
    uint64_t ctorWrites = 0;
    uint64_t ctorFirstSeq = 0;
    uint64_t ctorLastSeq = 0;
    uint64_t ctorMin = UINT64_MAX;
    uint64_t ctorMax = 0;
    bool ctorComplete = false;
    std::unordered_set<uint64_t> ctorSlots;
    std::deque<TouchEvent> events;
    bool snapshotTaken = false;
    bool snapshotAny = false;
    uint64_t snapshotSeq = 0;
    std::string snapshotTrigger;
    std::vector<uint8_t> snapshot;
    uint64_t writeCount = 0;
    uint64_t readCount = 0;
    uint64_t zeroReadCount = 0;
    uint64_t lastZeroReadSeq = 0;
    uint64_t lastZeroReadAddress = 0;
    uint64_t lastZeroReadPc = 0;
    uint64_t firstWriteSeq = 0;
    uint64_t firstWriteAddress = 0;
    uint32_t firstWriteLength = 0;
    uint64_t firstWriteValue = 0;
    uint64_t firstWritePc = 0;
    uint64_t lastWriteSeq = 0;
    uint64_t lastWriteAddress = 0;
    uint32_t lastWriteLength = 0;
    uint64_t lastWriteValue = 0;
    uint64_t lastWritePc = 0;
    uint64_t firstReadSeq = 0;
    uint64_t firstReadAddress = 0;
    uint32_t firstReadLength = 0;
    uint64_t firstReadValue = 0;
    uint64_t firstReadPc = 0;
    uint64_t lastReadSeq = 0;
    uint64_t lastReadAddress = 0;
    uint32_t lastReadLength = 0;
    uint64_t lastReadValue = 0;
    uint64_t lastReadPc = 0;
    uint64_t alignedSlotWrites = 0;
    uint64_t fullSlotWrites = 0;
    uint64_t partialSlotWrites = 0;
    uint64_t unalignedCanaryValueWrites = 0;
    std::array<uint64_t, (kWindowSize / kSlotSize) / 64> slotWriteMask{};
    uint64_t unwrittenNonzeroReads = 0;
    uint64_t firstUnwrittenNonzeroSeq = 0;
    uint64_t firstUnwrittenNonzeroAddress = 0;
    uint64_t firstUnwrittenNonzeroValue = 0;
    uint64_t firstUnwrittenNonzeroPc = 0;
    uint64_t sentinelPatternWrites = 0;
    uint64_t sentinelPatternReads = 0;
    uint64_t firstSentinelWriteSeq = 0;
    uint64_t firstSentinelWriteAddress = 0;
    uint64_t firstSentinelWriteValue = 0;
    uint64_t firstSentinelWritePc = 0;
    uint64_t firstSentinelReadSeq = 0;
    uint64_t firstSentinelReadAddress = 0;
    uint64_t firstSentinelReadValue = 0;
    uint64_t firstSentinelReadPc = 0;
    uint64_t freelistLikeWrites = 0;
    uint64_t freelistLikeReads = 0;
    uint64_t firstFreelistLikeWriteSeq = 0;
    uint64_t firstFreelistLikeWriteAddress = 0;
    uint64_t firstFreelistLikeWriteValue = 0;
    uint64_t firstFreelistLikeWritePc = 0;
    uint64_t firstFreelistLikeReadSeq = 0;
    uint64_t firstFreelistLikeReadAddress = 0;
    uint64_t firstFreelistLikeReadValue = 0;
    uint64_t firstFreelistLikeReadPc = 0;
    uint64_t mapSeq = 0;
    uint64_t mapLength = 0;
    bool mapBacked = false;
    std::string mapSource;
    std::unordered_map<uint32_t, uint64_t> slotValues;
};

inline bool SlotWritten(const CandidatePage& page, uint64_t slotIndex) {
    if (slotIndex >= kWindowSize / kSlotSize) return false;
    return (page.slotWriteMask[slotIndex >> 6] & (1ULL << (slotIndex & 63))) != 0;
}

inline void MarkSlotWritten(CandidatePage& page, uint64_t slotIndex) {
    if (slotIndex >= kWindowSize / kSlotSize) return;
    page.slotWriteMask[slotIndex >> 6] |= (1ULL << (slotIndex & 63));
}

inline uint64_t SlotMaskCount(const CandidatePage& page) {
    uint64_t count = 0;
    for (uint64_t word : page.slotWriteMask) {
        while (word != 0) {
            word &= word - 1;
            ++count;
        }
    }
    return count;
}

struct VmemOp {
    uint64_t seq = 0;
    std::string op;
    uint64_t va = 0;
    uint64_t length = 0;
    uint64_t offset = 0;
    uint32_t flags = 0;
    uint32_t type = 0;
    std::string source;
    uint64_t hostThread = 0;
    uint64_t guestThread = 0;
};

struct Marker {
    uint64_t seq = 0;
    std::string kind;
    uint64_t address = 0;
    uint64_t value = 0;
    uint32_t length = 0;
    uint64_t hostThread = 0;
    uint64_t guestThread = 0;
};

struct State {
    std::mutex mutex;
    uint64_t nextSeq = 1;
    std::unordered_map<uint64_t, CandidatePage> pages;
    std::deque<VmemOp> ops;
    std::deque<Marker> markers;
    uint64_t totalMemoryAccesses = 0;
    uint64_t totalWrites = 0;
    uint64_t totalCanaryWrites = 0;
    uint64_t totalUnalignedCanaryWrites = 0;
    uint64_t totalTrackedZeroReads = 0;
    uint64_t totalUntrackedZeroReads = 0;
    uint64_t totalSentinelPatternWrites = 0;
    uint64_t totalSentinelPatternReads = 0;
    uint64_t totalFreelistLikeWrites = 0;
    uint64_t totalFreelistLikeReads = 0;
    uint64_t totalVectorBroadcast128 = 0;
    uint64_t firstVectorBroadcast128Pc = 0;
    uint64_t firstVectorBroadcast128SourceLo = 0;
    uint64_t firstVectorBroadcast128SourceHi = 0;
    uint64_t firstVectorBroadcast128ResultLo = 0;
    uint64_t pageCapDrops = 0;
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
    state.ops.clear();
    state.markers.clear();
    state.totalMemoryAccesses = 0;
    state.totalWrites = 0;
    state.totalCanaryWrites = 0;
    state.totalUnalignedCanaryWrites = 0;
    state.totalTrackedZeroReads = 0;
    state.totalUntrackedZeroReads = 0;
    state.totalSentinelPatternWrites = 0;
    state.totalSentinelPatternReads = 0;
    state.totalFreelistLikeWrites = 0;
    state.totalFreelistLikeReads = 0;
    state.totalVectorBroadcast128 = 0;
    state.firstVectorBroadcast128Pc = 0;
    state.firstVectorBroadcast128SourceLo = 0;
    state.firstVectorBroadcast128SourceHi = 0;
    state.firstVectorBroadcast128ResultLo = 0;
    state.pageCapDrops = 0;
    state.dumped = false;
}

inline void AttachLatestMapLocked(State& state, CandidatePage& page) {
    if (page.base == 0) return;
    for (auto it = state.ops.rbegin(); it != state.ops.rend(); ++it) {
        const VmemOp& op = *it;
        if (op.op != "map" && op.op != "map_backed") continue;
        if (op.va == 0 || op.length == 0 || op.va > UINT64_MAX - op.length) continue;
        const uint64_t end = op.va + op.length;
        if (op.va < page.base + kWindowSize && page.base < end) {
            page.mapSeq = op.seq;
            page.mapSource = op.source;
            page.mapBacked = op.op == "map_backed";
            return;
        }
    }
}

inline void SnapshotPage(const Memory::IVirtualMemory& memory, uint64_t base,
                         uint64_t seq, const char* trigger) {
    const bool previous = t_suppress;
    t_suppress = true;
    std::vector<uint8_t> bytes(kWindowSize, 0);
    bool any = false;
    for (uint64_t offset = 0; offset < kWindowSize; offset += 0x1000) {
        if (memory.TryRead(base + offset, bytes.data() + offset, 0x1000)) any = true;
    }
    t_suppress = previous;
    auto& state = GetState();
    std::lock_guard<std::mutex> lock(state.mutex);
    auto it = state.pages.find(base);
    if (it == state.pages.end()) return;
    const auto rank = [](const std::string& value) {
        if (value == "last_slot_constructor_write") return 3;
        if (value.rfind("first_read_after_constructor", 0) == 0) return 2;
        if (value.rfind("first_read_after_map", 0) == 0) return 1;
        return 0;
    };
    if (it->second.snapshotTaken && rank(it->second.snapshotTrigger) >= rank(trigger)) return;
    it->second.snapshotTaken = true;
    it->second.snapshotAny = any;
    it->second.snapshotSeq = seq;
    it->second.snapshotTrigger = trigger;
    it->second.snapshot = std::move(bytes);
}

struct PendingSnapshot {
    uint64_t base = 0;
    uint64_t seq = 0;
    const char* trigger = nullptr;
};

inline void FlushPendingSnapshot(const Memory::IVirtualMemory& memory,
                                 const PendingSnapshot& pending) {
    if (pending.base == 0 || pending.trigger == nullptr) return;
    SnapshotPage(memory, pending.base, pending.seq, pending.trigger);
}

inline void NoteMemoryAccess(uint64_t address, size_t length, const uint8_t* data, bool write,
                             PendingSnapshot* pending = nullptr) {
    if (!Enabled() || t_suppress || length == 0 || data == nullptr) return;
    bool canaryWrite = false;
    bool canaryValueUnaligned = false;
    std::array<uint64_t, 64> canarySlots{};
    uint32_t canarySlotCount = 0;
    uint64_t canaryFirstSlot = 0;
    uint64_t canaryLastSlot = 0;
    bool canaryLastWindowSlot = false;
    if (write) {
        for (size_t offset = 0; offset + sizeof(uint32_t) <= length; ++offset) {
            if (LoadU32(data + offset) != kLargeUnassigned) continue;
            const uint64_t slotAddress = address + offset;
            if ((slotAddress & (kSlotSize - 1)) != 0) {
                canaryValueUnaligned = true;
                continue;
            }
            canaryWrite = true;
            if (canarySlotCount == 0) canaryFirstSlot = slotAddress;
            canaryLastSlot = slotAddress;
            if (canarySlotCount < canarySlots.size()) canarySlots[canarySlotCount] = slotAddress;
            ++canarySlotCount;
            if ((slotAddress & (kWindowSize - 1)) == 0xfff0) canaryLastWindowSlot = true;
        }
    }
    const bool alignedSlotRead = !write && length >= sizeof(uint32_t) &&
        (address & (kSlotSize - 1)) == 0;
    const uint32_t readValue = alignedSlotRead ? LoadU32(data) : 0;
    const bool zeroRead = alignedSlotRead && readValue == 0;
    uint64_t sentinelValue = 0;
    const bool sentinelAccess = DataHasSentinel(data, length, sentinelValue);
    const uint64_t pageBase = address & ~(kWindowSize - 1);
    const uint64_t guestPc = GuestPc();
    auto& state = GetState();
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        const uint64_t seq = state.nextSeq++;
        ++state.totalMemoryAccesses;
        if (write) ++state.totalWrites;
        if (canaryWrite) ++state.totalCanaryWrites;
        if (canaryValueUnaligned) ++state.totalUnalignedCanaryWrites;
        if (sentinelAccess) {
            if (write) ++state.totalSentinelPatternWrites;
            else ++state.totalSentinelPatternReads;
        }
        auto it = state.pages.find(pageBase);
        if ((canaryWrite || canaryValueUnaligned) && it == state.pages.end()) {
            if (state.pages.size() < 4096) {
                CandidatePage page;
                page.base = pageBase;
                AttachLatestMapLocked(state, page);
                it = state.pages.emplace(pageBase, std::move(page)).first;
            } else {
                ++state.pageCapDrops;
            }
        }
        if (it != state.pages.end()) {
            CandidatePage& page = it->second;
            auto isTrackedPoolPointer = [&](uint64_t value) {
                if ((value & (kSlotSize - 1)) != 0) return false;
                const uint64_t pointerBase = value & ~(kWindowSize - 1);
                auto pointerPage = state.pages.find(pointerBase);
                return pointerPage != state.pages.end() &&
                    value >= pointerPage->second.base &&
                    value - pointerPage->second.base < kWindowSize;
            };
            if (canaryWrite || canaryValueUnaligned) page.trackedByCanary = true;
            if (sentinelAccess) {
                if (write) {
                    page.sentinelPatternWrites += 1;
                    if (page.firstSentinelWriteSeq == 0) {
                        page.firstSentinelWriteSeq = seq;
                        page.firstSentinelWriteAddress = address;
                        page.firstSentinelWriteValue = sentinelValue;
                        page.firstSentinelWritePc = guestPc;
                    }
                } else {
                    page.sentinelPatternReads += 1;
                    if (page.firstSentinelReadSeq == 0) {
                        page.firstSentinelReadSeq = seq;
                        page.firstSentinelReadAddress = address;
                        page.firstSentinelReadValue = sentinelValue;
                        page.firstSentinelReadPc = guestPc;
                    }
                }
            }
            if (canaryWrite) {
                if (page.ctorWrites == 0) page.ctorFirstSeq = seq;
                page.ctorWrites += 1;
                page.ctorLastSeq = seq;
                page.ctorMin = (std::min)(page.ctorMin, canaryFirstSlot);
                page.ctorMax = (std::max)(page.ctorMax, canaryLastSlot);
                const uint32_t stored = (std::min)(canarySlotCount,
                    static_cast<uint32_t>(canarySlots.size()));
                for (uint32_t index = 0; index < stored; ++index) {
                    page.ctorSlots.insert(canarySlots[index]);
                }
                if (canarySlotCount > stored) page.ctorSlots.insert(canaryLastSlot);
                if (canaryLastWindowSlot) {
                    page.ctorComplete = true;
                    if (pending != nullptr) {
                        pending->base = pageBase;
                        pending->seq = seq;
                        pending->trigger = "last_slot_constructor_write";
                    }
                }
            }
            if (canaryValueUnaligned) page.unalignedCanaryValueWrites += 1;
            if (write) {
                if (page.writeCount == 0) {
                    page.firstWriteSeq = seq;
                    page.firstWriteAddress = address;
                    page.firstWriteLength = static_cast<uint32_t>(length);
                    page.firstWriteValue = length >= 8 ? LoadU64(data) : LoadU32(data);
                    page.firstWritePc = guestPc;
                }
                page.writeCount += 1;
                page.lastWriteSeq = seq;
                page.lastWriteAddress = address;
                page.lastWriteLength = static_cast<uint32_t>(length);
                page.lastWriteValue = length >= 8 ? LoadU64(data) : LoadU32(data);
                page.lastWritePc = guestPc;
                for (size_t offset = 0; offset + sizeof(uint32_t) <= length; ++offset) {
                    const uint64_t slotAddress = address + offset;
                    if ((slotAddress & (kSlotSize - 1)) != 0) continue;
                    if (slotAddress < page.base || slotAddress - page.base >= kWindowSize) continue;
                    const uint64_t slotIndex = (slotAddress - page.base) / kSlotSize;
                    MarkSlotWritten(page, slotIndex);
                    ++page.alignedSlotWrites;
                    if (length >= kSlotSize) ++page.fullSlotWrites;
                    else ++page.partialSlotWrites;
                    const uint32_t slotValue = LoadU32(data + offset);
                    auto valueIt = page.slotValues.find(slotValue);
                    if (valueIt != page.slotValues.end()) {
                        valueIt->second += 1;
                    } else if (page.slotValues.size() < 32) {
                        page.slotValues.emplace(slotValue, 1);
                    }
                    if (offset + sizeof(uint64_t) <= length) {
                        const uint64_t slotValue64 = LoadU64(data + offset);
                        if (isTrackedPoolPointer(slotValue64)) {
                            page.freelistLikeWrites += 1;
                            ++state.totalFreelistLikeWrites;
                            if (page.firstFreelistLikeWriteSeq == 0) {
                                page.firstFreelistLikeWriteSeq = seq;
                                page.firstFreelistLikeWriteAddress = slotAddress;
                                page.firstFreelistLikeWriteValue = slotValue64;
                                page.firstFreelistLikeWritePc = guestPc;
                            }
                        }
                    }
                }
            } else {
                if (page.readCount == 0) {
                    page.firstReadSeq = seq;
                    page.firstReadAddress = address;
                    page.firstReadLength = static_cast<uint32_t>(length);
                    page.firstReadValue = length >= 8 ? LoadU64(data) : LoadU32(data);
                    page.firstReadPc = guestPc;
                }
                page.readCount += 1;
                page.lastReadSeq = seq;
                page.lastReadAddress = address;
                page.lastReadLength = static_cast<uint32_t>(length);
                page.lastReadValue = length >= 8 ? LoadU64(data) : LoadU32(data);
                page.lastReadPc = guestPc;
                if (zeroRead) {
                    page.zeroReadCount += 1;
                    page.lastZeroReadSeq = seq;
                    page.lastZeroReadAddress = address;
                    page.lastZeroReadPc = guestPc;
                    ++state.totalTrackedZeroReads;
                }
                if (alignedSlotRead && address >= page.base &&
                    address - page.base < kWindowSize) {
                    const uint64_t slotIndex = (address - page.base) / kSlotSize;
                    if (readValue != 0 && !SlotWritten(page, slotIndex)) {
                        page.unwrittenNonzeroReads += 1;
                        if (page.firstUnwrittenNonzeroSeq == 0) {
                            page.firstUnwrittenNonzeroSeq = seq;
                            page.firstUnwrittenNonzeroAddress = address;
                            page.firstUnwrittenNonzeroValue = readValue;
                            page.firstUnwrittenNonzeroPc = guestPc;
                        }
                    }
                    if (length >= sizeof(uint64_t)) {
                        const uint64_t slotValue64 = LoadU64(data);
                        if (isTrackedPoolPointer(slotValue64)) {
                            page.freelistLikeReads += 1;
                            ++state.totalFreelistLikeReads;
                            if (page.firstFreelistLikeReadSeq == 0) {
                                page.firstFreelistLikeReadSeq = seq;
                                page.firstFreelistLikeReadAddress = address;
                                page.firstFreelistLikeReadValue = slotValue64;
                                page.firstFreelistLikeReadPc = guestPc;
                            }
                        }
                    }
                }
            }
            TouchEvent event;
            event.seq = seq;
            event.address = address;
            event.length = static_cast<uint32_t>(length);
            event.write = write;
            event.canaryWrite = canaryWrite;
            event.value = length >= 8 ? LoadU64(data) : LoadU32(data);
            event.hostThread = HostThreadId();
            event.guestThread = GuestThreadId();
            event.guestPc = guestPc;
            page.events.push_back(event);
            while (page.events.size() > 8192) page.events.pop_front();
            if (!write && !page.snapshotTaken && pending != nullptr) {
                if (page.ctorComplete) {
                    pending->base = pageBase;
                    pending->seq = seq;
                    pending->trigger = "first_read_after_constructor";
                } else if (page.mapSeq != 0) {
                    pending->base = pageBase;
                    pending->seq = seq;
                    pending->trigger = "first_read_after_map";
                }
            }
        } else if (zeroRead) {
            ++state.totalUntrackedZeroReads;
        }
    }
}

inline void NoteVmemOp(const char* op, uint64_t va, uint64_t length, uint64_t offset,
                       uint32_t flags, uint32_t type, const std::string& source) {
    if (!Enabled() || t_suppress) return;
    VmemOp event;
    event.seq = 0;
    event.op = op;
    event.va = va;
    event.length = length;
    event.offset = offset;
    event.flags = flags;
    event.type = type;
    event.source = source;
    event.hostThread = HostThreadId();
    event.guestThread = GuestThreadId();
    auto& state = GetState();
    std::lock_guard<std::mutex> lock(state.mutex);
    event.seq = state.nextSeq++;
    const uint64_t mapSeq = event.seq;
    state.ops.push_back(std::move(event));
    while (state.ops.size() > 4096) state.ops.pop_front();
    const std::string_view opView(op);
    const bool isMap = opView == "map_backed" || opView == "map";
    if (isMap && length != 0 && va != 0 && va <= UINT64_MAX - length) {
        const uint64_t windowBase = va & ~(kWindowSize - 1);
        const bool isPoolWindowMap = length >= 0x4000 && length <= kWindowSize &&
            (va & 0xFFF) == 0 && va - windowBase + length <= kWindowSize;
        if (isPoolWindowMap) {
            auto pageIt = state.pages.find(windowBase);
            if (pageIt == state.pages.end() && state.pages.size() < 4096) {
                CandidatePage page;
                page.base = windowBase;
                pageIt = state.pages.emplace(windowBase, std::move(page)).first;
            }
            if (pageIt != state.pages.end()) {
                CandidatePage& page = pageIt->second;
                page.trackedByMap = true;
                page.mapSeq = mapSeq;
                page.mapSource = source;
                page.mapBacked = opView == "map_backed";
                page.mapLength = length;
            }
        }
        const uint64_t end = va + length;
        for (auto& [pageBase, candidate] : state.pages) {
            if (va < pageBase + kWindowSize && pageBase < end) {
                candidate.mapSeq = mapSeq;
                candidate.mapSource = source;
                candidate.mapBacked = opView == "map_backed";
                if (candidate.mapLength == 0) candidate.mapLength = length;
            }
        }
    }
}

inline void NoteMarker(const char* kind, uint64_t address, uint64_t value,
                       uint32_t length = 0) {
    if (!Enabled() || t_suppress) return;
    Marker marker;
    marker.kind = kind;
    marker.address = address;
    marker.value = value;
    marker.length = length;
    marker.hostThread = HostThreadId();
    marker.guestThread = GuestThreadId();
    auto& state = GetState();
    std::lock_guard<std::mutex> lock(state.mutex);
    marker.seq = state.nextSeq++;
    state.markers.push_back(std::move(marker));
    while (state.markers.size() > 512) state.markers.pop_front();
}

inline void NoteGpuTracker(const char* kind, uint64_t address, uint64_t length) {
    NoteMarker(kind, address, 0, static_cast<uint32_t>(length));
}

inline void NoteVectorBroadcast128(const uint8_t* source, const uint8_t* result) {
    if (!Enabled() || t_suppress || source == nullptr || result == nullptr) return;
    auto& state = GetState();
    std::lock_guard<std::mutex> lock(state.mutex);
    const uint64_t sourceLo = LoadU64(source);
    const uint64_t sourceHi = LoadU64(source + 8);
    if (state.firstVectorBroadcast128Pc == 0 && (sourceLo != 0 || sourceHi != 0)) {
        state.firstVectorBroadcast128Pc = GuestPc();
        state.firstVectorBroadcast128SourceLo = sourceLo;
        state.firstVectorBroadcast128SourceHi = sourceHi;
        state.firstVectorBroadcast128ResultLo = LoadU64(result);
    }
    ++state.totalVectorBroadcast128;
}

inline bool ReadWindow(const Memory::IVirtualMemory& memory, uint64_t base,
                       std::vector<uint8_t>& bytes) {
    bytes.assign(kWindowSize, 0);
    bool any = false;
    for (uint64_t offset = 0; offset < kWindowSize; offset += 0x1000) {
        if (memory.TryRead(base + offset, bytes.data() + offset, 0x1000)) any = true;
    }
    return any;
}

inline bool ReadSlot(const Memory::IVirtualMemory& memory, uint64_t address,
                     std::array<uint8_t, kSlotSize>& raw) {
    raw.fill(0);
    return memory.TryRead(address, raw.data(), raw.size());
}

inline void Emit(const std::string& line) {
    LOG_INFO("MB3_CANARY", line);
}

inline void Dump(HLE::CpuContext& ctx, const char* trigger) {
    if (!Enabled()) return;
    auto& shared = GetState();
    {
        std::lock_guard<std::mutex> lock(shared.mutex);
        if (shared.dumped) return;
        shared.dumped = true;
    }
    const bool previousSuppress = t_suppress;
    t_suppress = true;
    struct RestoreSuppress {
        bool previous;
        ~RestoreSuppress() { t_suppress = previous; }
    } restore{previousSuppress};

    std::unordered_map<uint64_t, CandidatePage> pages;
    std::deque<VmemOp> ops;
    std::deque<Marker> markers;
    uint64_t totalMemoryAccesses = 0;
    uint64_t totalWrites = 0;
    uint64_t totalCanaryWrites = 0;
    uint64_t totalUnalignedCanaryWrites = 0;
    uint64_t totalTrackedZeroReads = 0;
    uint64_t totalUntrackedZeroReads = 0;
    uint64_t totalSentinelPatternWrites = 0;
    uint64_t totalSentinelPatternReads = 0;
    uint64_t totalFreelistLikeWrites = 0;
    uint64_t totalFreelistLikeReads = 0;
    uint64_t totalVectorBroadcast128 = 0;
    uint64_t firstVectorBroadcast128Pc = 0;
    uint64_t firstVectorBroadcast128SourceLo = 0;
    uint64_t firstVectorBroadcast128SourceHi = 0;
    uint64_t firstVectorBroadcast128ResultLo = 0;
    uint64_t pageCapDrops = 0;
    {
        std::lock_guard<std::mutex> lock(shared.mutex);
        pages = shared.pages;
        ops = shared.ops;
        markers = shared.markers;
        totalMemoryAccesses = shared.totalMemoryAccesses;
        totalWrites = shared.totalWrites;
        totalCanaryWrites = shared.totalCanaryWrites;
        totalUnalignedCanaryWrites = shared.totalUnalignedCanaryWrites;
        totalTrackedZeroReads = shared.totalTrackedZeroReads;
        totalUntrackedZeroReads = shared.totalUntrackedZeroReads;
        totalSentinelPatternWrites = shared.totalSentinelPatternWrites;
        totalSentinelPatternReads = shared.totalSentinelPatternReads;
        totalFreelistLikeWrites = shared.totalFreelistLikeWrites;
        totalFreelistLikeReads = shared.totalFreelistLikeReads;
        totalVectorBroadcast128 = shared.totalVectorBroadcast128;
        firstVectorBroadcast128Pc = shared.firstVectorBroadcast128Pc;
        firstVectorBroadcast128SourceLo = shared.firstVectorBroadcast128SourceLo;
        firstVectorBroadcast128SourceHi = shared.firstVectorBroadcast128SourceHi;
        firstVectorBroadcast128ResultLo = shared.firstVectorBroadcast128ResultLo;
        pageCapDrops = shared.pageCapDrops;
    }
    Memory::IVirtualMemory& memory = ctx.Memory();
    const auto regions = memory.SnapshotRegions();
    uint64_t trackedCanaryPages = 0;
    uint64_t trackedMapPages = 0;
    for (const auto& [base, candidate] : pages) {
        (void)base;
        if (candidate.trackedByCanary) ++trackedCanaryPages;
        if (candidate.trackedByMap) ++trackedMapPages;
    }

    Emit("begin trigger=" + std::string(trigger) +
         " guest_thread=" + Hex(ctx.guestThreadId) +
         " diagnostic_thread=" + Hex(ctx.diagnosticThreadId) +
         " host_thread=" + Hex(HostThreadId()) +
         " candidate_pages=" + std::to_string(pages.size()) +
         " tracked_canary_pages=" + std::to_string(trackedCanaryPages) +
         " tracked_map_pages=" + std::to_string(trackedMapPages) +
         " total_memory_accesses=" + std::to_string(totalMemoryAccesses) +
         " total_writes=" + std::to_string(totalWrites) +
         " total_canary_writes=" + std::to_string(totalCanaryWrites) +
         " total_unaligned_canary_writes=" + std::to_string(totalUnalignedCanaryWrites) +
         " tracked_zero_reads=" + std::to_string(totalTrackedZeroReads) +
         " untracked_zero_reads=" + std::to_string(totalUntrackedZeroReads) +
         " sentinel_pattern_writes=" + std::to_string(totalSentinelPatternWrites) +
         " sentinel_pattern_reads=" + std::to_string(totalSentinelPatternReads) +
         " freelist_like_writes=" + std::to_string(totalFreelistLikeWrites) +
         " freelist_like_reads=" + std::to_string(totalFreelistLikeReads) +
         " page_cap_drops=" + std::to_string(pageCapDrops));
    Emit("vector_broadcast128 ops=" + std::to_string(totalVectorBroadcast128) +
         " first_pc=" + Hex(firstVectorBroadcast128Pc) +
         " first_source_lo=" + Hex(firstVectorBroadcast128SourceLo) +
         " first_source_hi=" + Hex(firstVectorBroadcast128SourceHi) +
         " first_result_lo=" + Hex(firstVectorBroadcast128ResultLo));

    const uint64_t guestRsp = ctx.GetReg(HLE::CpuRegister::Rsp);
    const uint64_t stackPage = guestRsp & ~(kWindowSize - 1);
    std::vector<uint64_t> rejectedPages;
    auto rejectIfStack = [&](uint64_t base) {
        if (base == stackPage) {
            rejectedPages.push_back(base);
            return true;
        }
        return false;
    };

    // Choose only a tracked pool-lifecycle page: a page that saw canary
    // constructor writes, or a mapped 64 KiB page with the complete pool-array
    // fill signature (all 4096 slots written by full-width stores, then a
    // zero canary read). Never choose an arbitrary mapped zero read, the
    // guest stack page, or a page with only partial/incidental writes.
    uint64_t chosenBase = 0;
    uint64_t suspectSlot = 0;
    std::string chosenSource = "none";
    auto isPoolPageSignature = [](const CandidatePage& candidate) {
        const uint64_t slotCount = kWindowSize / kSlotSize;
        return candidate.trackedByMap &&
            SlotMaskCount(candidate) == slotCount &&
            candidate.fullSlotWrites >= slotCount &&
            candidate.zeroReadCount > 0;
    };
    uint64_t bestZeroSeq = 0;
    for (const auto& [base, candidate] : pages) {
        if (!candidate.trackedByCanary) continue;
        if (rejectIfStack(base)) continue;
        if (candidate.lastZeroReadSeq > bestZeroSeq &&
            (candidate.lastZeroReadAddress & (kSlotSize - 1)) == 0) {
            bestZeroSeq = candidate.lastZeroReadSeq;
            chosenBase = base;
            suspectSlot = candidate.lastZeroReadAddress;
            chosenSource = "canary_page_zero_read";
        }
    }
    if (chosenBase == 0) {
        bestZeroSeq = 0;
        for (const auto& [base, candidate] : pages) {
            if (rejectIfStack(base)) continue;
            if (!isPoolPageSignature(candidate)) continue;
            if (candidate.lastZeroReadSeq > bestZeroSeq &&
                (candidate.lastZeroReadAddress & (kSlotSize - 1)) == 0) {
                bestZeroSeq = candidate.lastZeroReadSeq;
                chosenBase = base;
                suspectSlot = candidate.lastZeroReadAddress;
                chosenSource = "pool_page_signature";
            }
        }
    }

    CandidatePage page;
    bool havePage = false;
    if (chosenBase != 0) {
        auto it = pages.find(chosenBase);
        if (it != pages.end()) {
            page = it->second;
            havePage = true;
        }
    }
    if (suspectSlot == 0 && havePage && page.lastZeroReadAddress != 0) {
        suspectSlot = page.lastZeroReadAddress;
    }

    // Locate SetCanary's zero read from the candidate page's event ring.
    if (havePage && suspectSlot == 0) {
        for (auto it = page.events.rbegin(); it != page.events.rend(); ++it) {
            if (it->write) continue;
            if (it->length < 4) continue;
            if ((it->address & (kSlotSize - 1)) != 0) continue;
            if ((it->value & 0xffffffffull) == 0) {
                suspectSlot = it->address;
                break;
            }
        }
    }
    if (havePage && suspectSlot == 0 && page.firstUnwrittenNonzeroAddress != 0) {
        suspectSlot = page.firstUnwrittenNonzeroAddress;
    }

    uint64_t firstPool = chosenBase;
    std::string firstPoolSource = chosenBase != 0 ? chosenSource : "none";
    if (havePage) {
        if (page.mapSeq != 0) {
            firstPool = page.base;
            firstPoolSource = "mapped_page_base";
        } else if (page.ctorWrites != 0 && page.ctorMin != UINT64_MAX) {
            firstPool = page.ctorMin;
            firstPoolSource = "ctor_min";
        } else {
            firstPool = page.base;
            firstPoolSource = "page_base";
        }
    }

    // Candidate page summary and explicit fallback/rejection output.
    {
        auto emitCandidatePage = [&](const CandidatePage& candidate) {
            Emit("candidate_page base=" + Hex(candidate.base) +
                 " tracked_by_canary=" + (candidate.trackedByCanary ? "1" : "0") +
                 " tracked_by_map=" + (candidate.trackedByMap ? "1" : "0") +
                 " map_seq=" + std::to_string(candidate.mapSeq) +
                 " map_source=" + (candidate.mapSource.empty() ? std::string("none") : candidate.mapSource) +
                 " ctor_writes=" + std::to_string(candidate.ctorWrites) +
                 " write_count=" + std::to_string(candidate.writeCount) +
                 " aligned_slot_writes=" + std::to_string(candidate.alignedSlotWrites) +
                 " full_slot_writes=" + std::to_string(candidate.fullSlotWrites) +
                 " partial_slot_writes=" + std::to_string(candidate.partialSlotWrites) +
                 " slot_write_mask_bits=" + std::to_string(SlotMaskCount(candidate)) +
                 " zero_read_count=" + std::to_string(candidate.zeroReadCount) +
                 " last_zero_read_seq=" + std::to_string(candidate.lastZeroReadSeq) +
                 " sentinel_pattern_writes=" + std::to_string(candidate.sentinelPatternWrites) +
                 " sentinel_pattern_reads=" + std::to_string(candidate.sentinelPatternReads) +
                 " freelist_like_writes=" + std::to_string(candidate.freelistLikeWrites) +
                 " freelist_like_reads=" + std::to_string(candidate.freelistLikeReads) +
                 " snapshot=" + (candidate.snapshotTaken ? candidate.snapshotTrigger : std::string("none")));
        };
        std::vector<std::pair<uint64_t, const CandidatePage*>> ordered;
        ordered.reserve(pages.size());
        for (const auto& [base, candidate] : pages) {
            const uint64_t score = (std::max)({candidate.lastZeroReadSeq,
                candidate.ctorLastSeq, candidate.lastWriteSeq, candidate.mapSeq});
            ordered.emplace_back(score, &candidate);
        }
        std::sort(ordered.begin(), ordered.end(),
            [](const auto& left, const auto& right) { return left.first > right.first; });
        size_t shownCandidates = 0;
        bool shownChosen = false;
        for (const auto& entry : ordered) {
            if (shownCandidates >= 16) break;
            const CandidatePage& candidate = *entry.second;
            emitCandidatePage(candidate);
            if (candidate.base == chosenBase) shownChosen = true;
            ++shownCandidates;
        }
        if (havePage && !shownChosen) emitCandidatePage(page);
        if (chosenBase == 0) {
            Emit("fallback status=no_candidate firstpool=none poolindex=unknown"
                 " selected_source=none rejected_stack_pages=" +
                 std::to_string(rejectedPages.size()) + " candidate_pages=" +
                 std::to_string(pages.size()));
        } else {
            Emit("fallback status=selected selected=" + Hex(chosenBase) +
                 " selected_source=" + chosenSource + " rejected_stack_pages=" +
                 std::to_string(rejectedPages.size()));
        }
        if (rejectedPages.empty()) {
            const auto it = pages.find(stackPage);
            Emit("rejected_page base=" + Hex(stackPage) + " reason=stack_pointer_page" +
                 " candidate_present=" + (it != pages.end() ? "1" : "0") +
                 " ctor_writes=" + (it != pages.end() ? std::to_string(it->second.ctorWrites) : std::string("0")) +
                 " write_count=" + (it != pages.end() ? std::to_string(it->second.writeCount) : std::string("0")) +
                 " zero_read_count=" + (it != pages.end() ? std::to_string(it->second.zeroReadCount) : std::string("0")));
        } else {
            std::sort(rejectedPages.begin(), rejectedPages.end());
            rejectedPages.erase(std::unique(rejectedPages.begin(), rejectedPages.end()),
                                rejectedPages.end());
            for (uint64_t base : rejectedPages) {
                const auto it = pages.find(base);
                Emit("rejected_page base=" + Hex(base) + " reason=stack_page" +
                     " candidate_present=" + (it != pages.end() ? "1" : "0") +
                     " ctor_writes=" + (it != pages.end() ? std::to_string(it->second.ctorWrites) : std::string("0")) +
                     " write_count=" + (it != pages.end() ? std::to_string(it->second.writeCount) : std::string("0")) +
                     " zero_read_count=" + (it != pages.end() ? std::to_string(it->second.zeroReadCount) : std::string("0")));
            }
        }
    }

    // If no read ring gave the slot, inspect registers and the guest stack for
    // aligned pointers into the target page.
    if (havePage && suspectSlot == 0 && firstPool != 0) {
        std::unordered_set<uint64_t> candidates;
        for (int reg = 0; reg < HLE::kCpuRegisterCount; ++reg) {
            const uint64_t value = ctx.GetReg(static_cast<HLE::CpuRegister>(reg));
            if (value >= firstPool && value < firstPool + kWindowSize &&
                (value & (kSlotSize - 1)) == 0) candidates.insert(value);
        }
        for (uint64_t offset = 0; offset < kWindowSize; offset += 8) {
            bool ok = false;
            const uint64_t value = ReadU64At(memory, guestRsp + offset, ok);
            if (!ok) break;
            if (value >= firstPool && value < firstPool + kWindowSize &&
                (value & (kSlotSize - 1)) == 0) candidates.insert(value);
        }
        if (candidates.size() == 1) suspectSlot = *candidates.begin();
    }

    std::vector<uint8_t> current;
    bool currentAny = false;
    if (chosenBase != 0) currentAny = ReadWindow(memory, chosenBase, current);

    uint64_t slot = suspectSlot;
    if (slot == 0 && currentAny && chosenBase != 0) {
        uint64_t scanBase = firstPool >= chosenBase && firstPool < chosenBase + kWindowSize
            ? firstPool : chosenBase;
        std::vector<uint64_t> zeroSlots;
        for (uint64_t address = scanBase;
             address + kSlotSize <= chosenBase + kWindowSize;
             address += kSlotSize) {
            const uint64_t offset = address - chosenBase;
            if (offset + kSlotSize > current.size()) break;
            if (LoadU32(current.data() + offset) == 0) zeroSlots.push_back(address);
        }
        if (zeroSlots.size() == 1) {
            slot = zeroSlots.front();
        } else if (!zeroSlots.empty()) {
            Emit("zero_slot_candidates count=" + std::to_string(zeroSlots.size()) +
                 " first=" + Hex(zeroSlots.front()) +
                 " last=" + Hex(zeroSlots.back()));
        }
    }

    uint64_t poolIndex = 0;
    bool havePoolIndex = false;
    if (firstPool != 0 && slot >= firstPool && slot - firstPool < kWindowSize &&
        ((slot - firstPool) % kSlotSize) == 0) {
        poolIndex = (slot - firstPool) / kSlotSize;
        havePoolIndex = true;
    }

    const uint64_t displayBase = firstPool != 0 ? firstPool : chosenBase;
    const uint64_t slotMaskBits = havePage ? SlotMaskCount(page) : 0;
    const std::string firstPoolText = firstPool != 0 ? Hex(firstPool) : std::string("none");
    const std::string slotText = slot != 0 ? Hex(slot) : std::string("unknown");
    const std::string arrayRegionText = displayBase != 0 ? Hex(displayBase) : std::string("none");
    Emit("target firstpool=" + firstPoolText +
         " slot=" + slotText +
         " poolindex=" + (havePoolIndex ? std::to_string(poolIndex) : std::string("unknown")) +
         " poolindex_hex=" + (havePoolIndex ? Hex(poolIndex) : std::string("unknown")) +
         " array_region=" + arrayRegionText +
         " firstpool_source=" + firstPoolSource +
         " write_count=" + std::to_string(havePage ? page.writeCount : 0) +
         " read_count=" + std::to_string(havePage ? page.readCount : 0) +
         " zero_read_count=" + std::to_string(havePage ? page.zeroReadCount : 0) +
         " last_zero_read_seq=" + std::to_string(havePage ? page.lastZeroReadSeq : 0) +
         " last_zero_read_addr=" + Hex(havePage ? page.lastZeroReadAddress : 0) +
         " last_zero_read_pc=" + Hex(havePage ? page.lastZeroReadPc : 0) +
         " map_seq=" + std::to_string(havePage ? page.mapSeq : 0) +
         " map_length=" + std::to_string(havePage ? page.mapLength : 0) +
         " map_source=" + (havePage ? page.mapSource : std::string("none")) +
         " tracked_by_canary=" + (havePage && page.trackedByCanary ? "1" : "0") +
         " tracked_by_map=" + (havePage && page.trackedByMap ? "1" : "0"));
    Emit("page_summary base=" + (havePage ? Hex(page.base) : std::string("none")) +
         " canary_writes=" + std::to_string(havePage ? page.ctorWrites : 0) +
         " aligned_slot_writes=" + std::to_string(havePage ? page.alignedSlotWrites : 0) +
         " full_slot_writes=" + std::to_string(havePage ? page.fullSlotWrites : 0) +
         " partial_slot_writes=" + std::to_string(havePage ? page.partialSlotWrites : 0) +
         " slot_write_mask_bits=" + std::to_string(slotMaskBits) +
         " unaligned_canary_value_writes=" + std::to_string(havePage ? page.unalignedCanaryValueWrites : 0) +
         " unwritten_nonzero_reads=" + std::to_string(havePage ? page.unwrittenNonzeroReads : 0) +
         " first_unwritten_nonzero_seq=" + std::to_string(havePage ? page.firstUnwrittenNonzeroSeq : 0) +
         " first_unwritten_nonzero_addr=" + Hex(havePage ? page.firstUnwrittenNonzeroAddress : 0) +
         " first_unwritten_nonzero_value=" + Hex(havePage ? page.firstUnwrittenNonzeroValue : 0) +
         " first_unwritten_nonzero_pc=" + Hex(havePage ? page.firstUnwrittenNonzeroPc : 0) +
         " sentinel_pattern_writes=" + std::to_string(havePage ? page.sentinelPatternWrites : 0) +
         " sentinel_pattern_reads=" + std::to_string(havePage ? page.sentinelPatternReads : 0) +
         " first_sentinel_write_seq=" + std::to_string(havePage ? page.firstSentinelWriteSeq : 0) +
         " first_sentinel_write_addr=" + Hex(havePage ? page.firstSentinelWriteAddress : 0) +
         " first_sentinel_write_value=" + Hex(havePage ? page.firstSentinelWriteValue : 0) +
         " first_sentinel_write_pc=" + Hex(havePage ? page.firstSentinelWritePc : 0) +
         " first_sentinel_read_seq=" + std::to_string(havePage ? page.firstSentinelReadSeq : 0) +
         " first_sentinel_read_addr=" + Hex(havePage ? page.firstSentinelReadAddress : 0) +
         " first_sentinel_read_value=" + Hex(havePage ? page.firstSentinelReadValue : 0) +
         " first_sentinel_read_pc=" + Hex(havePage ? page.firstSentinelReadPc : 0) +
         " freelist_like_writes=" + std::to_string(havePage ? page.freelistLikeWrites : 0) +
         " freelist_like_reads=" + std::to_string(havePage ? page.freelistLikeReads : 0) +
         " first_freelist_like_write_seq=" + std::to_string(havePage ? page.firstFreelistLikeWriteSeq : 0) +
         " first_freelist_like_write_addr=" + Hex(havePage ? page.firstFreelistLikeWriteAddress : 0) +
         " first_freelist_like_write_value=" + Hex(havePage ? page.firstFreelistLikeWriteValue : 0) +
         " first_freelist_like_write_pc=" + Hex(havePage ? page.firstFreelistLikeWritePc : 0) +
         " first_freelist_like_read_seq=" + std::to_string(havePage ? page.firstFreelistLikeReadSeq : 0) +
         " first_freelist_like_read_addr=" + Hex(havePage ? page.firstFreelistLikeReadAddress : 0) +
         " first_freelist_like_read_value=" + Hex(havePage ? page.firstFreelistLikeReadValue : 0) +
         " first_freelist_like_read_pc=" + Hex(havePage ? page.firstFreelistLikeReadPc : 0) +
         " first_write_pc=" + Hex(havePage ? page.firstWritePc : 0) +
         " last_write_pc=" + Hex(havePage ? page.lastWritePc : 0) +
         " first_read_seq=" + std::to_string(havePage ? page.firstReadSeq : 0) +
         " first_read_addr=" + Hex(havePage ? page.firstReadAddress : 0) +
         " first_read_value=" + Hex(havePage ? page.firstReadValue : 0) +
         " first_read_pc=" + Hex(havePage ? page.firstReadPc : 0) +
         " last_read_seq=" + std::to_string(havePage ? page.lastReadSeq : 0) +
         " last_read_addr=" + Hex(havePage ? page.lastReadAddress : 0) +
         " last_read_value=" + Hex(havePage ? page.lastReadValue : 0) +
         " last_read_pc=" + Hex(havePage ? page.lastReadPc : 0));

    auto isTrackedPoolPointerValue = [&](uint64_t value) {
        if ((value & (kSlotSize - 1)) != 0) return false;
        const uint64_t pointerBase = value & ~(kWindowSize - 1);
        auto pointerPage = pages.find(pointerBase);
        return pointerPage != pages.end() && value >= pointerPage->second.base &&
            value - pointerPage->second.base < kWindowSize;
    };
    auto slotHasSentinel = [](const uint8_t* raw) {
        if (LoadU64(raw) == kSentinelPattern64 || LoadU64(raw + 8) == kSentinelPattern64)
            return true;
        for (uint64_t offset = 0; offset < kSlotSize; offset += 4) {
            if (LoadU32(raw + offset) == kSentinelPattern32) return true;
        }
        return false;
    };
    auto slotHasPoolPointer = [&](const uint8_t* raw) {
        for (uint64_t offset = 0; offset <= 8; offset += 4) {
            if (isTrackedPoolPointerValue(LoadU64(raw + offset))) return true;
        }
        return false;
    };
    uint64_t ptrSentinelMatches = 0;
    uint64_t ptrPoolMatches = 0;
    uint64_t ptrRecycledHeadMatches = 0;
    std::string firstPtrSentinelSource = "none";
    uint64_t firstPtrSentinelValue = 0;
    std::string firstPtrPoolSource = "none";
    uint64_t firstPtrPoolValue = 0;
    std::string firstPtrRecycledSource = "none";
    uint64_t firstPtrRecycledPointer = 0;
    uint64_t firstPtrRecycledSlotValue = 0;
    auto auditCandidateValue = [&](uint64_t value, const char* kind, uint64_t slotIndex) {
        const std::string source = std::string(kind) + ":" + std::to_string(slotIndex);
        if (MatchesSentinel(value)) {
            if (ptrSentinelMatches == 0) {
                firstPtrSentinelSource = source;
                firstPtrSentinelValue = value;
            }
            ++ptrSentinelMatches;
        }
        if (isTrackedPoolPointerValue(value)) {
            if (ptrPoolMatches == 0) {
                firstPtrPoolSource = source;
                firstPtrPoolValue = value;
            }
            ++ptrPoolMatches;
            std::array<uint8_t, kSlotSize> raw{};
            if (ReadSlot(memory, value, raw)) {
                uint64_t recycledValue = 0;
                bool recycled = false;
                for (uint64_t offset = 0; offset <= 8; offset += 4) {
                    const uint64_t slotWord = LoadU64(raw.data() + offset);
                    if (MatchesSentinel(slotWord) || isTrackedPoolPointerValue(slotWord)) {
                        recycled = true;
                        recycledValue = slotWord;
                        break;
                    }
                }
                if (!recycled && slotHasSentinel(raw.data())) {
                    recycled = true;
                    recycledValue = LoadU64(raw.data());
                }
                if (recycled) {
                    if (ptrRecycledHeadMatches == 0) {
                        firstPtrRecycledSource = source;
                        firstPtrRecycledPointer = value;
                        firstPtrRecycledSlotValue = recycledValue;
                    }
                    ++ptrRecycledHeadMatches;
                }
            }
        }
    };
    for (int reg = 0; reg < HLE::kCpuRegisterCount; ++reg) {
        auditCandidateValue(ctx.GetReg(static_cast<HLE::CpuRegister>(reg)), "gpr",
            static_cast<uint64_t>(reg));
    }
    for (uint64_t offset = 0; offset < kWindowSize; offset += 8) {
        bool ok = false;
        const uint64_t value = ReadU64At(memory, guestRsp + offset, ok);
        if (!ok) break;
        auditCandidateValue(value, "stack", offset);
    }
    Emit("pointer_audit sentinel_pattern=" + Hex(kSentinelPattern64) +
         " sentinel_matches=" + std::to_string(ptrSentinelMatches) +
         " first_sentinel_source=" + firstPtrSentinelSource +
         " first_sentinel_value=" + Hex(firstPtrSentinelValue) +
         " pool_pointer_matches=" + std::to_string(ptrPoolMatches) +
         " first_pool_pointer=" + Hex(firstPtrPoolValue) +
         " first_pool_source=" + firstPtrPoolSource +
         " recycled_head_matches=" + std::to_string(ptrRecycledHeadMatches) +
         " first_recycled_pointer=" + Hex(firstPtrRecycledPointer) +
         " first_recycled_slot_value=" + Hex(firstPtrRecycledSlotValue) +
         " first_recycled_source=" + firstPtrRecycledSource);

    // Current canary counts and 16-byte slot dumps.
    if (displayBase != 0) {
        std::vector<uint8_t> window;
        if (ReadWindow(memory, displayBase, window)) {
            uint64_t unassigned = 0, assigned = 0, zero = 0, other = 0, mappedSlots = 0;
            uint64_t nonzeroUnwritten = 0, sentinelSlots = 0, freelistPointerSlots = 0;
            for (uint64_t index = 0; index < kWindowSize / kSlotSize; ++index) {
                const uint8_t* rawSlot = window.data() + index * kSlotSize;
                const uint32_t canary = LoadU32(rawSlot);
                if (canary == kLargeUnassigned) ++unassigned;
                else if (canary == kLargeAssigned) ++assigned;
                else if (canary == 0) ++zero;
                else ++other;
                if (canary != 0 && (!havePage || !SlotWritten(page, index))) ++nonzeroUnwritten;
                if (slotHasSentinel(rawSlot)) ++sentinelSlots;
                if (slotHasPoolPointer(rawSlot)) ++freelistPointerSlots;
                ++mappedSlots;
            }
            Emit("page_now base=" + Hex(displayBase) +
                 " slots=" + std::to_string(mappedSlots) +
                 " unassigned=" + std::to_string(unassigned) +
                 " assigned=" + std::to_string(assigned) +
                 " zero=" + std::to_string(zero) +
                 " other=" + std::to_string(other) +
                 " sentinel_slots=" + std::to_string(sentinelSlots) +
                 " freelist_pointer_slots=" + std::to_string(freelistPointerSlots) +
                 " slot_write_mask_bits=" + std::to_string(slotMaskBits) +
                 " nonzero_unwritten_slots=" + std::to_string(nonzeroUnwritten));
            for (uint64_t index = 0; index < 4; ++index) {
                std::array<uint8_t, kSlotSize> raw{};
                const uint64_t address = displayBase + index * kSlotSize;
                const bool ok = ReadSlot(memory, address, raw);
                char line[320]{};
                std::snprintf(line, sizeof(line),
                    "slot index=%llu addr=0x%llx ok=%d canary=0x%x alloc=0x%x vmdiv=0x%x commit=0x%x raw=%016llx%016llx",
                    static_cast<unsigned long long>(index),
                    static_cast<unsigned long long>(address), ok ? 1 : 0,
                    LoadU32(raw.data()), LoadU32(raw.data() + 4),
                    LoadU32(raw.data() + 8), LoadU32(raw.data() + 12),
                    static_cast<unsigned long long>(LoadU64(raw.data() + 8)),
                    static_cast<unsigned long long>(LoadU64(raw.data())));
                Emit(line);
            }
            if (slot != 0) {
                const int64_t centerIndex = havePoolIndex ? static_cast<int64_t>(poolIndex) : -1;
                if (centerIndex >= 0) {
                    for (int delta = -2; delta <= 2; ++delta) {
                        const int64_t index = centerIndex + delta;
                        if (index < 0 || index >= static_cast<int64_t>(kWindowSize / kSlotSize))
                            continue;
                        std::array<uint8_t, kSlotSize> raw{};
                        const uint64_t address = firstPool + static_cast<uint64_t>(index) * kSlotSize;
                        const bool ok = ReadSlot(memory, address, raw);
                        char line[320]{};
                        std::snprintf(line, sizeof(line),
                            "neighbor index=%lld addr=0x%llx ok=%d canary=0x%x alloc=0x%x vmdiv=0x%x commit=0x%x",
                            static_cast<long long>(index),
                            static_cast<unsigned long long>(address), ok ? 1 : 0,
                            LoadU32(raw.data()), LoadU32(raw.data() + 4),
                            LoadU32(raw.data() + 8), LoadU32(raw.data() + 12));
                        Emit(line);
                    }
                }
            }
        }
    }

    Emit("ctor_trace writes=" + std::to_string(havePage ? page.ctorWrites : 0) +
         " distinct_slots=" + std::to_string(havePage ? page.ctorSlots.size() : 0) +
         " min=" + Hex(havePage && page.ctorMin != UINT64_MAX ? page.ctorMin : 0) +
         " max=" + Hex(havePage ? page.ctorMax : 0) +
         " first_seq=" + std::to_string(havePage ? page.ctorFirstSeq : 0) +
         " last_seq=" + std::to_string(havePage ? page.ctorLastSeq : 0) +
         " target_slot_seen=" +
         (havePage && slot != 0 && page.ctorSlots.find(slot) != page.ctorSlots.end() ? "1" : "0"));
    if (havePage) {
        Emit("page_write_trace total=" + std::to_string(page.writeCount) +
             " first_seq=" + std::to_string(page.firstWriteSeq) +
             " first_addr=" + Hex(page.firstWriteAddress) +
             " first_len=" + std::to_string(page.firstWriteLength) +
             " first_value=" + Hex(page.firstWriteValue) +
             " first_pc=" + Hex(page.firstWritePc) +
             " last_seq=" + std::to_string(page.lastWriteSeq) +
             " last_addr=" + Hex(page.lastWriteAddress) +
             " last_len=" + std::to_string(page.lastWriteLength) +
             " last_value=" + Hex(page.lastWriteValue) +
             " last_pc=" + Hex(page.lastWritePc));
        std::vector<std::pair<uint32_t, uint64_t>> values(page.slotValues.begin(),
            page.slotValues.end());
        std::sort(values.begin(), values.end(),
            [](const auto& a, const auto& b) { return a.second > b.second; });
        std::string slotValues;
        for (size_t i = 0; i < values.size() && i < 10; ++i) {
            if (!slotValues.empty()) slotValues += ",";
            slotValues += Hex(values[i].first) + "x" + std::to_string(values[i].second);
        }
        Emit("page_slot_values count=" + std::to_string(page.slotValues.size()) +
             " values=" + (slotValues.empty() ? std::string("none") : slotValues));
    }

    if (havePage && page.snapshotTaken) {
        uint32_t snapCanary = 0;
        uint64_t snapsUnassigned = 0, snapsAssigned = 0, snapsZero = 0, snapsOther = 0;
        uint64_t snapsNonzeroUnwritten = 0, snapsSentinelSlots = 0, snapsFreelistPointerSlots = 0;
        const uint64_t snapOffset = (slot != 0 && firstPool != 0 && slot >= firstPool &&
            slot - firstPool < kWindowSize) ? slot - firstPool : UINT64_MAX;
        for (uint64_t index = 0; index < page.snapshot.size() / kSlotSize; ++index) {
            const uint8_t* rawSlot = page.snapshot.data() + index * kSlotSize;
            const uint32_t canary = LoadU32(rawSlot);
            if (canary == kLargeUnassigned) ++snapsUnassigned;
            else if (canary == kLargeAssigned) ++snapsAssigned;
            else if (canary == 0) ++snapsZero;
            else ++snapsOther;
            if (canary != 0 && !SlotWritten(page, index)) ++snapsNonzeroUnwritten;
            if (slotHasSentinel(rawSlot)) ++snapsSentinelSlots;
            if (slotHasPoolPointer(rawSlot)) ++snapsFreelistPointerSlots;
            if (snapOffset != UINT64_MAX && index * kSlotSize == snapOffset) snapCanary = canary;
        }
        Emit("post_ctor_snapshot available=1 any=" + std::to_string(page.snapshotAny ? 1 : 0) +
             " seq=" + std::to_string(page.snapshotSeq) +
             " trigger=" + page.snapshotTrigger +
             " slot_canary=" + Hex(snapCanary) +
             " unassigned=" + std::to_string(snapsUnassigned) +
             " assigned=" + std::to_string(snapsAssigned) +
             " zero=" + std::to_string(snapsZero) +
             " other=" + std::to_string(snapsOther) +
             " sentinel_slots=" + std::to_string(snapsSentinelSlots) +
             " freelist_pointer_slots=" + std::to_string(snapsFreelistPointerSlots) +
             " slot_write_mask_bits=" + std::to_string(slotMaskBits) +
             " nonzero_unwritten_slots=" + std::to_string(snapsNonzeroUnwritten));
    } else {
        Emit("post_ctor_snapshot available=0");
    }

    // Page touch events after the constructor finished.
    if (havePage) {
        const uint64_t ctorStart = page.ctorFirstSeq != 0 ? page.ctorFirstSeq : page.firstWriteSeq;
        const uint64_t ctorEnd = page.snapshotTaken && page.snapshotSeq != 0
            ? page.snapshotSeq : page.lastWriteSeq;
        uint64_t shown = 0, afterCtor = 0;
        for (const auto& event : page.events) {
            if (event.seq > ctorEnd) ++afterCtor;
        }
        Emit("page_events_after_ctor count=" + std::to_string(afterCtor) +
             " ctor_start_seq=" + std::to_string(ctorStart) +
             " ctor_end_seq=" + std::to_string(ctorEnd));
        for (const auto& event : page.events) {
            if (event.seq <= ctorEnd) continue;
            if (shown >= 48) break;
            char line[420]{};
            std::snprintf(line, sizeof(line),
                "page_event seq=%llu rw=%s addr=0x%llx len=%u value=0x%llx canary_write=%d guest_pc=0x%llx host_thread=0x%llx guest_thread=0x%llx",
                static_cast<unsigned long long>(event.seq), event.write ? "write" : "read",
                static_cast<unsigned long long>(event.address), event.length,
                static_cast<unsigned long long>(event.value),
                event.canaryWrite ? 1 : 0,
                static_cast<unsigned long long>(event.guestPc),
                static_cast<unsigned long long>(event.hostThread),
                static_cast<unsigned long long>(event.guestThread));
            Emit(line);
            ++shown;
        }
        if (shown == 0) {
            // Show the earliest available writes when the ring only has construction traffic.
            uint64_t shownWrites = 0;
            for (const auto& event : page.events) {
                if (event.seq < ctorStart) continue;
                if (shownWrites >= 16) break;
                char line[400]{};
                std::snprintf(line, sizeof(line),
                    "page_write_event seq=%llu rw=%s addr=0x%llx len=%u value=0x%llx canary_write=%d guest_pc=0x%llx",
                    static_cast<unsigned long long>(event.seq), event.write ? "write" : "read",
                    static_cast<unsigned long long>(event.address), event.length,
                    static_cast<unsigned long long>(event.value),
                    event.canaryWrite ? 1 : 0,
                    static_cast<unsigned long long>(event.guestPc));
                Emit(line);
                ++shownWrites;
            }
        }
        // Events at the target slot itself, including constructor and zeroing.
        if (slot != 0) {
            uint64_t shownSlot = 0;
            for (const auto& event : page.events) {
                if (slot < event.address || slot >= event.address + event.length) continue;
                if (shownSlot >= 24) break;
                char line[400]{};
                std::snprintf(line, sizeof(line),
                    "target_slot_event seq=%llu rw=%s len=%u value=0x%llx canary_write=%d guest_pc=0x%llx host_thread=0x%llx guest_thread=0x%llx",
                    static_cast<unsigned long long>(event.seq), event.write ? "write" : "read",
                    event.length, static_cast<unsigned long long>(event.value),
                    event.canaryWrite ? 1 : 0,
                    static_cast<unsigned long long>(event.guestPc),
                    static_cast<unsigned long long>(event.hostThread),
                    static_cast<unsigned long long>(event.guestThread));
                Emit(line);
                ++shownSlot;
            }
        }
    } else {
        Emit("page_events_after_ctor count=0");
    }

    // Mapping and alias information for the page containing the target slot.
    uint64_t targetSlot = slot != 0 ? slot : displayBase;
    const uint64_t targetPage = targetSlot & ~(kDirectPageSize - 1);
    const uint64_t targetPage4k = targetSlot & ~0xFFFull;
    const Memory::VirtualMemoryRegion* targetRegion = nullptr;
    if (targetSlot != 0) {
        for (const auto& region : regions) {
            if (!region.reserved && targetSlot >= region.virtualAddress &&
                targetSlot - region.virtualAddress < region.memorySize) {
                targetRegion = &region;
                break;
            }
        }
    }
    uint64_t targetBacking = 0;
    bool haveBacking = false;
    if (targetRegion != nullptr && targetRegion->directBacked) {
        targetBacking = targetRegion->backingOffset + (targetSlot - targetRegion->virtualAddress);
        haveBacking = true;
    }
    if (targetRegion != nullptr) {
        char line[400]{};
        std::snprintf(line, sizeof(line),
            "target_region va=0x%llx size=0x%llx prot=0x%x reserved=%d direct=%d backing=0x%llx target_backing=0x%llx target_page=0x%llx target_page4k=0x%llx",
            static_cast<unsigned long long>(targetRegion->virtualAddress),
            static_cast<unsigned long long>(targetRegion->memorySize),
            static_cast<uint32_t>(targetRegion->protection),
            targetRegion->reserved ? 1 : 0, targetRegion->directBacked ? 1 : 0,
            static_cast<unsigned long long>(targetRegion->backingOffset),
            static_cast<unsigned long long>(targetBacking),
            static_cast<unsigned long long>(targetPage),
            static_cast<unsigned long long>(targetPage4k));
        Emit(line);
    } else {
        Emit("target_region va=none target_page=" + Hex(targetPage) +
             " target_page4k=" + Hex(targetPage4k));
    }

    uint64_t aliasCount = 0;
    if (haveBacking) {
        const uint64_t backingSpan = targetBacking & ~(kDirectPageSize - 1);
        const uint64_t backingSpan4k = targetBacking & ~0xFFFull;
        for (const auto& region : regions) {
            if (!region.directBacked || region.reserved || region.memorySize == 0) continue;
            if (region.virtualAddress > UINT64_MAX - region.memorySize) continue;
            if (region.backingOffset > UINT64_MAX - region.memorySize) continue;
            const uint64_t start = region.backingOffset;
            const uint64_t end = start + region.memorySize;
            const bool overlaps = start < backingSpan + kDirectPageSize && backingSpan < end;
            const bool overlaps4k = start < backingSpan4k + 0x1000 && backingSpan4k < end;
            if (!overlaps && !overlaps4k) continue;
            ++aliasCount;
            char line[380]{};
            std::snprintf(line, sizeof(line),
                "active_view va=0x%llx size=0x%llx prot=0x%x backing=0x%llx alias=%d same_target_region=%d",
                static_cast<unsigned long long>(region.virtualAddress),
                static_cast<unsigned long long>(region.memorySize),
                static_cast<uint32_t>(region.protection),
                static_cast<unsigned long long>(region.backingOffset),
                (targetRegion != nullptr && region.virtualAddress == targetRegion->virtualAddress)
                    ? 0 : 1,
                (targetRegion != nullptr && region.virtualAddress == targetRegion->virtualAddress)
                    ? 1 : 0);
            Emit(line);
        }
    }
    Emit("alias_scan target_backing=" + (haveBacking ? Hex(targetBacking) : std::string("none")) +
         " active_views=" + std::to_string(aliasCount));

    // Recent emulator VM operations overlapping the target VA page or backing page.
    const uint64_t ctorStart = havePage
        ? (page.ctorFirstSeq != 0 ? page.ctorFirstSeq : page.firstWriteSeq) : 0;
    uint64_t opCount = 0, mapOps = 0, unmapOps = 0, protectOps = 0, commitOps = 0;
    for (const auto& op : ops) {
        bool matches = false;
        if (op.va != 0 && op.length != 0 && op.va <= UINT64_MAX - op.length) {
            const uint64_t opEnd = op.va + op.length;
            const uint64_t pageEnd = targetPage + kDirectPageSize;
            if (op.va < pageEnd && targetPage < opEnd) matches = true;
            if (op.va < targetPage4k + 0x1000 && targetPage4k < opEnd) matches = true;
        }
        if (!matches && haveBacking && op.length != 0 && op.va == 0 &&
            (op.op == "commit" || op.op == "map_backed")) {
            const uint64_t opStart = op.offset;
            const uint64_t opEnd = opStart + op.length;
            const uint64_t backingStart = targetBacking & ~(kDirectPageSize - 1);
            if (opStart < backingStart + kDirectPageSize && backingStart < opEnd) matches = true;
            const uint64_t backingStart4k = targetBacking & ~0xFFFull;
            if (opStart < backingStart4k + 0x1000 && backingStart4k < opEnd) matches = true;
        }
        if (!matches) continue;
        ++opCount;
        if (op.seq >= ctorStart) {
            if (op.op == "map" || op.op == "map_backed" || op.op == "reserve") ++mapOps;
            else if (op.op == "unmap") ++unmapOps;
            else if (op.op == "protect") ++protectOps;
            else if (op.op == "commit") ++commitOps;
        }
    }
    Emit("vmem_ops_covering count=" + std::to_string(opCount));
    uint64_t shownOps = 0;
    for (auto it = ops.rbegin(); it != ops.rend(); ++it) {
        const auto& op = *it;
        bool matches = false;
        if (op.va != 0 && op.length != 0 && op.va <= UINT64_MAX - op.length) {
            const uint64_t opEnd = op.va + op.length;
            const uint64_t pageEnd = targetPage + kDirectPageSize;
            if (op.va < pageEnd && targetPage < opEnd) matches = true;
            if (op.va < targetPage4k + 0x1000 && targetPage4k < opEnd) matches = true;
        }
        if (!matches && haveBacking && op.length != 0 && op.va == 0 &&
            (op.op == "commit" || op.op == "map_backed")) {
            const uint64_t opStart = op.offset;
            const uint64_t opEnd = opStart + op.length;
            const uint64_t backingStart = targetBacking & ~(kDirectPageSize - 1);
            if (opStart < backingStart + kDirectPageSize && backingStart < opEnd) matches = true;
            const uint64_t backingStart4k = targetBacking & ~0xFFFull;
            if (opStart < backingStart4k + 0x1000 && backingStart4k < opEnd) matches = true;
        }
        if (!matches) continue;
        if (shownOps >= 48) break;
        char line[500]{};
        std::snprintf(line, sizeof(line),
            "vmem_op seq=%llu op=%s va=0x%llx len=0x%llx offset=0x%llx flags=0x%x type=0x%x source=%s guest_thread=0x%llx host_thread=0x%llx",
            static_cast<unsigned long long>(op.seq), op.op.c_str(),
            static_cast<unsigned long long>(op.va),
            static_cast<unsigned long long>(op.length),
            static_cast<unsigned long long>(op.offset), op.flags, op.type,
            op.source.c_str(), static_cast<unsigned long long>(op.guestThread),
            static_cast<unsigned long long>(op.hostThread));
        Emit(line);
        ++shownOps;
    }

    uint64_t markerCount = 0, exceptionCount = 0, gpuCount = 0;
    for (const auto& marker : markers) {
        if (marker.seq < ctorStart) continue;
        const bool isGpu = marker.kind.rfind("gpu_", 0) == 0;
        const bool isException = marker.kind == "guest_exception_handler";
        const bool overlapsPage = marker.address != 0 && marker.address < targetPage + kDirectPageSize &&
            targetPage < marker.address + (std::max)(uint64_t{marker.length}, uint64_t{1});
        if (!isException && !(isGpu && overlapsPage)) continue;
        ++markerCount;
        if (isException) ++exceptionCount;
        if (isGpu) ++gpuCount;
    }
    Emit("marker_events_after_ctor count=" + std::to_string(markerCount) +
         " exception_handlers=" + std::to_string(exceptionCount) +
         " gpu_tracker_page_touches=" + std::to_string(gpuCount));
    uint64_t shownMarkers = 0;
    for (const auto& marker : markers) {
        if (marker.seq < ctorStart) continue;
        const bool isGpu = marker.kind.rfind("gpu_", 0) == 0;
        const bool isException = marker.kind == "guest_exception_handler";
        const bool overlapsPage = marker.address != 0 && marker.address < targetPage + kDirectPageSize &&
            targetPage < marker.address + (std::max)(uint64_t{marker.length}, uint64_t{1});
        if (!isException && !(isGpu && overlapsPage)) continue;
        if (shownMarkers >= 24) break;
        char line[380]{};
        std::snprintf(line, sizeof(line),
            "marker seq=%llu kind=%s addr=0x%llx value=0x%llx len=%u guest_thread=0x%llx host_thread=0x%llx",
            static_cast<unsigned long long>(marker.seq), marker.kind.c_str(),
            static_cast<unsigned long long>(marker.address),
            static_cast<unsigned long long>(marker.value), marker.length,
            static_cast<unsigned long long>(marker.guestThread),
            static_cast<unsigned long long>(marker.hostThread));
        Emit(line);
        ++shownMarkers;
    }

    Emit("summary window_start_seq=" + std::to_string(ctorStart) +
         " map_ops=" + std::to_string(mapOps) +
         " unmap_ops=" + std::to_string(unmapOps) +
         " protect_ops=" + std::to_string(protectOps) +
         " commit_ops=" + std::to_string(commitOps) +
         " exception_handlers=" + std::to_string(exceptionCount) +
         " gpu_tracker_page_touches=" + std::to_string(gpuCount) +
         " active_alias_views=" + std::to_string(haveBacking ? aliasCount : 0) +
         " total_memory_accesses=" + std::to_string(totalMemoryAccesses) +
         " total_writes=" + std::to_string(totalWrites) +
         " total_canary_writes=" + std::to_string(totalCanaryWrites) +
         " total_unaligned_canary_writes=" + std::to_string(totalUnalignedCanaryWrites) +
         " tracked_zero_reads=" + std::to_string(totalTrackedZeroReads) +
         " untracked_zero_reads=" + std::to_string(totalUntrackedZeroReads) +
         " sentinel_pattern_writes=" + std::to_string(totalSentinelPatternWrites) +
         " sentinel_pattern_reads=" + std::to_string(totalSentinelPatternReads) +
         " freelist_like_writes=" + std::to_string(totalFreelistLikeWrites) +
         " freelist_like_reads=" + std::to_string(totalFreelistLikeReads) +
         " page_cap_drops=" + std::to_string(pageCapDrops));
    Emit("end");
}

} // namespace Layra::Core::Diagnostics::Mb3Canary
