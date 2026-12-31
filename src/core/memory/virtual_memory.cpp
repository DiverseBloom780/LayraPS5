// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "virtual_memory.h"
#include "../diagnostics/mb3_canary_diag.h"
#include "../diagnostics/mb3_canary_trap.h"
#include "../../logging/log.h"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <thread>
#include <iomanip>
#include <sstream>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace Layra::Core::Memory {

namespace {
constexpr uint64_t kPageSize = 0x1000;
uint64_t AlignDown(uint64_t value, uint64_t alignment) {
    return value & ~(alignment - 1);
}

uint64_t AlignUp(uint64_t value, uint64_t alignment) {
    if (value > UINT64_MAX - (alignment - 1)) {
        throw std::overflow_error("Virtual memory range overflow.");
    }
    return (value + alignment - 1) & ~(alignment - 1);
}

bool HasFlag(Loader::ProgramHeaderFlags value, Loader::ProgramHeaderFlags flag) {
    return (static_cast<uint32_t>(value) & static_cast<uint32_t>(flag)) != 0;
}

#ifdef _WIN32
constexpr uint64_t kAllocationGranularity = 0x10000;

// Per-access VirtualQuery was the dominant cost on commercial workloads.
// Keep it as an opt-in validation check instead of the normal path.
bool ValidateNativeAccess() {
    static const bool enabled = [] {
        const char* value = std::getenv("LAYRA_VM_VALIDATE");
        return value != nullptr && value[0] != '\0' && value[0] != '0';
    }();
    return enabled;
}

bool HasNativeAccess(uint64_t address, size_t length, bool writeAccess) {
    if (length == 0) return true;
    const uint64_t end = address + length;
    uint64_t current = address;
    while (current < end) {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<const void*>(current), &info, sizeof(info)) == 0 ||
            info.State != MEM_COMMIT || (info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
            return false;
        }

        const DWORD protection = info.Protect & 0xFF;
        const bool readable = protection == PAGE_READONLY || protection == PAGE_READWRITE ||
            protection == PAGE_WRITECOPY || protection == PAGE_EXECUTE_READ ||
            protection == PAGE_EXECUTE_READWRITE || protection == PAGE_EXECUTE_WRITECOPY;
        const bool writable = protection == PAGE_READWRITE || protection == PAGE_WRITECOPY ||
            protection == PAGE_EXECUTE_READWRITE || protection == PAGE_EXECUTE_WRITECOPY;
        if (writeAccess ? !writable : !readable) return false;

        const uint64_t regionBase = reinterpret_cast<uint64_t>(info.BaseAddress);
        if (info.RegionSize > UINT64_MAX - regionBase) return false;
        const uint64_t regionEnd = regionBase + info.RegionSize;
        if (regionEnd <= current) return false;
        current = (std::min)(end, regionEnd);
    }
    return true;
}
#endif

std::string Hex(uint64_t value) {
    std::ostringstream stream;
    stream << std::hex << std::uppercase << value;
    return stream.str();
}
}

static uint32_t GetWindowsProtection(Loader::ProgramHeaderFlags flags) {
#ifdef _WIN32
    bool r = (flags & Loader::ProgramHeaderFlags::Read) != Loader::ProgramHeaderFlags::None;
    bool w = (flags & Loader::ProgramHeaderFlags::Write) != Loader::ProgramHeaderFlags::None;
    bool x = (flags & Loader::ProgramHeaderFlags::Execute) != Loader::ProgramHeaderFlags::None;

    if (x && w && r) return PAGE_EXECUTE_READWRITE;
    if (x && w) return PAGE_EXECUTE_READWRITE;
    if (x && r) return PAGE_EXECUTE_READ;
    // The recompiler reads guest code through the host mapping. PAGE_EXECUTE
    // forbids those reads even though instruction fetch works, so execute-only
    // guest segments are mapped readable as well.
    if (x) return PAGE_EXECUTE_READ;
    if (w && r) return PAGE_READWRITE;
    if (w) return PAGE_READWRITE;
    if (r) return PAGE_READONLY;
    return PAGE_NOACCESS;
#else
    (void)flags;
    return 0;
#endif
}

/// Pages cannot carry two protections. ELF load segments routinely share a
/// page when a writable tail is followed by a read-only segment starting just
/// past it; downgrading the whole page would make the writable bytes fault.
/// Keep the union of host-visible permissions on a page that is already
/// committed, so the later read-only mapping does not revoke the earlier one.
static uint32_t MergePageProtection(uint32_t current, uint32_t desired) {
#ifdef _WIN32
    const uint32_t currentBase = current & 0xFF;
    const bool currentWrite = currentBase == PAGE_READWRITE ||
        currentBase == PAGE_WRITECOPY || currentBase == PAGE_EXECUTE_READWRITE ||
        currentBase == PAGE_EXECUTE_WRITECOPY;
    const bool desiredWrite = desired == PAGE_READWRITE || desired == PAGE_WRITECOPY ||
        desired == PAGE_EXECUTE_READWRITE || desired == PAGE_EXECUTE_WRITECOPY;
    const bool currentExecute = currentBase == PAGE_EXECUTE ||
        currentBase == PAGE_EXECUTE_READ || currentBase == PAGE_EXECUTE_READWRITE ||
        currentBase == PAGE_EXECUTE_WRITECOPY;
    const bool desiredExecute = desired == PAGE_EXECUTE ||
        desired == PAGE_EXECUTE_READ || desired == PAGE_EXECUTE_READWRITE ||
        desired == PAGE_EXECUTE_WRITECOPY;
    if (currentWrite && !desiredWrite) {
        return (currentExecute || desiredExecute) ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE;
    }
    if (currentExecute && !currentWrite && desiredWrite && !desiredExecute) {
        return PAGE_EXECUTE_READWRITE;
    }
    return desired;
#else
    (void)current;
    return desired;
#endif
}

NativeVirtualMemory::~NativeVirtualMemory() {
    Clear();
}

#ifdef _WIN32
bool NativeVirtualMemory::IsGranuleReserved(uint64_t granule) const {
    auto it = fixedGranuleReservations_.upper_bound(granule);
    if (it == fixedGranuleReservations_.begin()) return false;
    --it;
    return granule >= it->first && granule - it->first < it->second;
}
#endif

void NativeVirtualMemory::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
#ifdef _WIN32
    if (directBacking_ != nullptr) {
        VirtualFree(directBacking_, 0, MEM_RELEASE);
        directBacking_ = nullptr;
    }
    directBackingSize_ = 0;
    committedBacking_.clear();

    // Guest regions are committed pages inside the granule reservations;
    // MEM_RELEASE must target the reservation base, not each page mapping.
    // Reservations are stored as ranges, so a failed multi-gigabyte mapping is
    // usually one entry rather than millions. Keep a time bound as a guard for
    // unusual fragmented address spaces.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    for (auto reservation = fixedGranuleReservations_.begin();
         reservation != fixedGranuleReservations_.end();) {
        if (std::chrono::steady_clock::now() >= deadline) {
            LOG_INFO("MEMORY", "Guest-memory clear reached its 500 ms bound; " +
                      std::to_string(fixedGranuleReservations_.size()) +
                      " reservations remain tracked for process exit.");
            break;
        }
        const uint64_t address = reservation->first;
        if (VirtualFree(reinterpret_cast<void*>(address), 0, MEM_RELEASE)) {
            reservation = fixedGranuleReservations_.erase(reservation);
        } else {
            LOG_ERROR("MEMORY", "Could not release Windows guest-memory reservation at 0x" +
                      Hex(address) + " error=" + Hex(GetLastError()));
            ++reservation;
        }
    }
#endif
    regions_.clear();
    ResetLedgerLocked();
    ::Layra::Core::Diagnostics::Mb3Canary::Reset();
    ::Layra::Core::Diagnostics::Mb3CanaryTrap::Reset();
}

const VirtualMemoryRegion* NativeVirtualMemory::FindRegionLocked(uint64_t virtualAddress,
                                                                 size_t length) const {
    if (length == 0) return nullptr;
    if (length > UINT64_MAX - virtualAddress) return nullptr;
    auto it = regions_.upper_bound(virtualAddress);
    if (it == regions_.begin()) return nullptr;
    --it;
    const VirtualMemoryRegion& region = it->second.region;
    if (virtualAddress < region.virtualAddress) return nullptr;
    const uint64_t offset = virtualAddress - region.virtualAddress;
    if (offset > region.memorySize || length > region.memorySize - offset) return nullptr;
    return &region;
}

bool NativeVirtualMemory::IsAddressInRegions(uint64_t virtualAddress, size_t length) const {
    return FindRegionLocked(virtualAddress, length) != nullptr;
}

void NativeVirtualMemory::RemoveRangeLocked(uint64_t start, uint64_t rangeEnd) {
    if (rangeEnd <= start) return;
    std::vector<VirtualMemoryRegion> pieces;
    auto it = regions_.lower_bound(start);
    if (it != regions_.begin()) {
        auto previous = std::prev(it);
        if (previous->first + previous->second.region.memorySize > start) it = previous;
    }
    while (it != regions_.end() && it->first < rangeEnd) {
        const VirtualMemoryRegion region = it->second.region;
        const uint64_t regionStart = region.virtualAddress;
        const uint64_t regionEnd = regionStart + region.memorySize;
        if (regionEnd <= start) {
            ++it;
            continue;
        }
        if (regionStart < start) {
            VirtualMemoryRegion left = region;
            left.memorySize = start - regionStart;
            pieces.push_back(left);
        }
        if (regionEnd > rangeEnd) {
            VirtualMemoryRegion right = region;
            const uint64_t shift = rangeEnd - regionStart;
            right.virtualAddress = rangeEnd;
            right.memorySize = regionEnd - rangeEnd;
            right.fileOffset = region.fileOffset > UINT64_MAX - shift
                ? region.fileOffset : region.fileOffset + shift;
            right.fileSize = region.fileSize > shift ? region.fileSize - shift : 0;
            if (region.directBacked) right.backingOffset = region.backingOffset + shift;
            pieces.push_back(right);
        }
        it = regions_.erase(it);
    }
    for (const auto& piece : pieces) {
        regions_.insert_or_assign(piece.virtualAddress, MappedRegion{piece});
    }
}

void NativeVirtualMemory::RemoveReservedRangeLocked(uint64_t start, uint64_t rangeEnd) {
    if (rangeEnd <= start) return;
    std::vector<VirtualMemoryRegion> pieces;
    auto it = regions_.lower_bound(start);
    if (it != regions_.begin()) {
        auto previous = std::prev(it);
        if (previous->first + previous->second.region.memorySize > start) it = previous;
    }
    while (it != regions_.end() && it->first < rangeEnd) {
        const VirtualMemoryRegion region = it->second.region;
        if (!region.reserved) {
            ++it;
            continue;
        }
        const uint64_t regionStart = region.virtualAddress;
        const uint64_t regionEnd = regionStart + region.memorySize;
        if (regionEnd <= start) {
            ++it;
            continue;
        }
        if (regionStart < start) {
            VirtualMemoryRegion left = region;
            left.memorySize = start - regionStart;
            pieces.push_back(left);
        }
        if (regionEnd > rangeEnd) {
            VirtualMemoryRegion right = region;
            const uint64_t shift = rangeEnd - regionStart;
            right.virtualAddress = rangeEnd;
            right.memorySize = regionEnd - rangeEnd;
            right.fileOffset = region.fileOffset > UINT64_MAX - shift
                ? region.fileOffset : region.fileOffset + shift;
            right.fileSize = region.fileSize > shift ? region.fileSize - shift : 0;
            pieces.push_back(right);
        }
        it = regions_.erase(it);
    }
    for (const auto& piece : pieces) {
        regions_.insert_or_assign(piece.virtualAddress, MappedRegion{piece});
    }
}

void NativeVirtualMemory::ApplyProtectionLocked(uint64_t start, uint64_t rangeEnd,
                                                Loader::ProgramHeaderFlags protection,
                                                bool updateHostPages) {
    if (rangeEnd <= start) return;
    std::vector<VirtualMemoryRegion> pieces;
    auto it = regions_.lower_bound(start);
    if (it != regions_.begin()) {
        auto previous = std::prev(it);
        if (previous->first + previous->second.region.memorySize > start) it = previous;
    }
    while (it != regions_.end() && it->first < rangeEnd) {
        const VirtualMemoryRegion region = it->second.region;
        const uint64_t regionStart = region.virtualAddress;
        const uint64_t regionEnd = regionStart + region.memorySize;
        if (regionEnd <= start) {
            ++it;
            continue;
        }
        if (regionStart < start) {
            VirtualMemoryRegion left = region;
            left.memorySize = start - regionStart;
            pieces.push_back(left);
        }
        VirtualMemoryRegion changed = region;
        changed.virtualAddress = (std::max)(start, regionStart);
        const uint64_t changedEnd = (std::min)(rangeEnd, regionEnd);
        changed.memorySize = changedEnd - changed.virtualAddress;
        const uint64_t shift = changed.virtualAddress - regionStart;
        changed.fileOffset = region.fileOffset > UINT64_MAX - shift
            ? region.fileOffset : region.fileOffset + shift;
        changed.fileSize = region.fileSize > shift ? region.fileSize - shift : 0;
        if (region.directBacked) changed.backingOffset = region.backingOffset + shift;
        changed.protection = protection;
        pieces.push_back(changed);
#ifdef _WIN32
        if (updateHostPages && !region.reserved && !region.directBacked) {
            DWORD oldProtect = 0;
            if (!VirtualProtect(reinterpret_cast<void*>(changed.virtualAddress),
                                changed.memorySize, GetWindowsProtection(protection),
                                &oldProtect)) {
                throw std::runtime_error("VirtualProtect failed.");
            }
        }
#endif
        if (regionEnd > rangeEnd) {
            VirtualMemoryRegion right = region;
            const uint64_t rightShift = rangeEnd - regionStart;
            right.virtualAddress = rangeEnd;
            right.memorySize = regionEnd - rangeEnd;
            right.fileOffset = region.fileOffset > UINT64_MAX - rightShift
                ? region.fileOffset : region.fileOffset + rightShift;
            right.fileSize = region.fileSize > rightShift ? region.fileSize - rightShift : 0;
            if (region.directBacked) right.backingOffset = region.backingOffset + rightShift;
            pieces.push_back(right);
        }
        it = regions_.erase(it);
    }
    for (const auto& piece : pieces) {
        regions_.insert_or_assign(piece.virtualAddress, MappedRegion{piece});
    }
}

bool NativeVirtualMemory::Reserve(uint64_t virtualAddress, uint64_t memorySize) {
    return ReserveSourced(virtualAddress, memorySize, "Reserve");
}

bool NativeVirtualMemory::ReserveSourced(uint64_t virtualAddress, uint64_t memorySize,
                                         const std::string& source) {
    if (memorySize == 0 || memorySize > UINT64_MAX - virtualAddress) return false;
    const uint64_t start = AlignDown(virtualAddress, kPageSize);
    const uint64_t end = AlignUp(virtualAddress + memorySize, kPageSize);
    if (end <= start) return false;
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = regions_.lower_bound(start);
    if (it != regions_.end() && it->first < end) return false;
    if (it != regions_.begin()) {
        auto previous = std::prev(it);
        if (previous->first + previous->second.region.memorySize > start) return false;
    }

    VirtualMemoryRegion region(start, end - start, 0, 0,
        Loader::ProgramHeaderFlags::None, true);
    regions_.insert_or_assign(start, MappedRegion{region});

    // Coalesce adjacent reservations. A reservation never merges with a
    // committed or direct-backed region because those have host semantics.
    auto current = regions_.find(start);
    if (current != regions_.begin()) {
        auto previous = std::prev(current);
        if (previous->second.region.reserved &&
            previous->first + previous->second.region.memorySize == current->first) {
            VirtualMemoryRegion merged = previous->second.region;
            merged.memorySize += current->second.region.memorySize;
            regions_.erase(previous);
            regions_.erase(current);
            regions_.insert_or_assign(merged.virtualAddress, MappedRegion{merged});
        }
    }
    current = regions_.upper_bound(start);
    if (current != regions_.end()) {
        auto previous = std::prev(current);
        if (previous->second.region.reserved && current->second.region.reserved &&
            previous->first + previous->second.region.memorySize == current->first) {
            VirtualMemoryRegion merged = previous->second.region;
            merged.memorySize += current->second.region.memorySize;
            regions_.erase(previous);
            regions_.erase(current);
            regions_.insert_or_assign(merged.virtualAddress, MappedRegion{merged});
        }
    }
    RecordMapLocked(start, end - start, 0, 0, 0, true, source);
    ::Layra::Core::Diagnostics::Mb3Canary::NoteVmemOp(
        "reserve", start, end - start, 0, 0, 0, source);
    return true;
}

bool NativeVirtualMemory::InitializeDirectBacking(uint64_t memorySize) {
    if (memorySize == 0) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (directBacking_ != nullptr) return directBackingSize_ >= memorySize;
#ifdef _WIN32
    const uint64_t size = AlignUp(memorySize, kAllocationGranularity);
    void* base = VirtualAlloc(nullptr, static_cast<SIZE_T>(size), MEM_RESERVE, PAGE_READWRITE);
    if (base == nullptr) {
        LOG_ERROR("MEMORY", "Direct backing reserve failed size=0x" + Hex(size) +
                  " error=" + Hex(GetLastError()));
        return false;
    }
    directBacking_ = static_cast<uint8_t*>(base);
    directBackingSize_ = size;
    return true;
#else
    (void)memorySize;
    return false;
#endif
}

bool NativeVirtualMemory::ClearBacking(uint64_t offset, size_t length) {
    if (length == 0) return true;
    if (length > UINT64_MAX - offset) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!EnsureBackingCommittedLocked(offset, length)) return false;
    std::memset(directBacking_ + offset, 0, length);
    return true;
}

bool NativeVirtualMemory::EnsureBackingCommittedLocked(uint64_t offset, size_t length) const {
    if (length == 0) return true;
    if (directBacking_ == nullptr || length > directBackingSize_ ||
        offset > directBackingSize_ - length) return false;
#ifdef _WIN32
    const uint64_t start = AlignDown(offset, kAllocationGranularity);
    const uint64_t end = AlignUp(offset + length, kAllocationGranularity);
    auto it = committedBacking_.upper_bound(start);
    if (it != committedBacking_.begin()) --it;
    uint64_t coveredEnd = start;
    for (; it != committedBacking_.end() && it->first < end; ++it) {
        if (it->first <= coveredEnd) coveredEnd = (std::max)(coveredEnd, it->first + it->second);
    }
    if (coveredEnd >= end) return true;
    uint64_t commitStart = coveredEnd;
    // Commit every uncovered 64 KiB chunk. A commit covers the whole
    // reservation piece and does not need a null-terminated array.
    while (commitStart < end) {
        const uint64_t chunkEnd = (std::min)(end, commitStart + kAllocationGranularity);
        void* result = VirtualAlloc(directBacking_ + commitStart,
                                    static_cast<SIZE_T>(chunkEnd - commitStart),
                                    MEM_COMMIT, PAGE_READWRITE);
        if (result == nullptr) {
            LOG_ERROR("MEMORY", "Direct backing commit failed offset=0x" + Hex(commitStart) +
                      " size=0x" + Hex(chunkEnd - commitStart) +
                      " error=" + Hex(GetLastError()));
            return false;
        }
        ::Layra::Core::Diagnostics::Mb3Canary::NoteVmemOp(
            "commit", 0, chunkEnd - commitStart, commitStart, 0, 0, "DirectBacking");
        commitStart = chunkEnd;
    }
    // Merge the newly committed span into the interval map.
    uint64_t mergedStart = start;
    uint64_t mergedEnd = end;
    auto mergeIt = committedBacking_.lower_bound(mergedStart);
    if (mergeIt != committedBacking_.begin()) {
        auto previous = std::prev(mergeIt);
        if (previous->first + previous->second >= mergedStart) {
            mergedStart = previous->first;
            mergedEnd = (std::max)(mergedEnd, previous->first + previous->second);
            committedBacking_.erase(previous);
        }
    }
    while (mergeIt != committedBacking_.end() && mergeIt->first <= mergedEnd) {
        mergedEnd = (std::max)(mergedEnd, mergeIt->first + mergeIt->second);
        mergeIt = committedBacking_.erase(mergeIt);
    }
    committedBacking_[mergedStart] = mergedEnd - mergedStart;
    return true;
#else
    (void)offset;
    return false;
#endif
}

bool NativeVirtualMemory::MapBacked(uint64_t virtualAddress, uint64_t memorySize,
                                    uint64_t backingOffset,
                                    Loader::ProgramHeaderFlags protection) {
    return MapBackedSourced(virtualAddress, memorySize, backingOffset, protection,
                            static_cast<uint32_t>(protection), 0, "MapBacked", false);
}

bool NativeVirtualMemory::MapBackedSourced(uint64_t virtualAddress, uint64_t memorySize,
                                           uint64_t backingOffset,
                                           Loader::ProgramHeaderFlags protection,
                                           uint32_t protectionValue, uint32_t memoryType,
                                           const std::string& source,
                                           bool trackPhysicalAlias) {
    if (memorySize == 0 || memorySize > UINT64_MAX - virtualAddress ||
        backingOffset > UINT64_MAX - memorySize) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (directBacking_ == nullptr || backingOffset + memorySize > directBackingSize_) return false;
    const uint64_t requestStart = AlignDown(virtualAddress, kPageSize);
    const uint64_t requestEnd = AlignUp(virtualAddress + memorySize, kPageSize);
    uint64_t start = requestStart;
    uint64_t end = requestEnd;
    uint64_t regionBacking = backingOffset - (virtualAddress - start);
    const uint64_t requestPhysical = regionBacking;
    RemoveRangeLocked(start, end);

    // Sequential direct mappings are common (the guest maps a 16 KiB tail and
    // then the rest). Merge physically contiguous aliases so a checked write
    // can cross the old boundary; otherwise FindRegionLocked rejects a chunk
    // that spans two otherwise identical mappings.
    auto previous = regions_.lower_bound(start);
    if (previous != regions_.begin()) {
        auto candidate = std::prev(previous);
        const auto& region = candidate->second.region;
        if (region.directBacked && region.protection == protection &&
            region.virtualAddress + region.memorySize == start &&
            region.backingOffset + region.memorySize == regionBacking) {
            start = region.virtualAddress;
            regionBacking = region.backingOffset;
            regions_.erase(candidate);
        }
    }
    auto next = regions_.lower_bound(end);
    if (next != regions_.end()) {
        const auto& region = next->second.region;
        if (region.directBacked && region.protection == protection &&
            region.virtualAddress == end &&
            region.backingOffset == regionBacking + (end - start)) {
            end = region.virtualAddress + region.memorySize;
            regions_.erase(next);
        }
    }
    VirtualMemoryRegion region(start, end - start, 0, 0, protection, false, true,
                               regionBacking);
    regions_.insert_or_assign(start, MappedRegion{region});
    RecordMapLocked(requestStart, requestEnd - requestStart, requestPhysical,
                    protectionValue, memoryType, false, source);
    ::Layra::Core::Diagnostics::Mb3Canary::NoteVmemOp(
        "map_backed", requestStart, requestEnd - requestStart, requestPhysical,
        protectionValue, memoryType, source);
    // A remap at the same virtual address replaces its previous view and is
    // not an alias. Trim that view first so only other live virtual addresses
    // can produce ALLOC_ALIAS.
    TrimPhysicalLedgerLocked(requestStart, requestEnd);
    if (trackPhysicalAlias) {
        RecordPhysicalAliasLocked(requestStart, requestEnd - requestStart,
                                  requestPhysical, source);
    }
    return true;
}

#ifdef _WIN32
void NativeVirtualMemory::ReserveGapLocked(uint64_t start, uint64_t end) {
    if (end <= start) return;
    const uint64_t span = end - start;
    constexpr int kReserveAttempts = 3;
    for (int attempt = 1; attempt <= kReserveAttempts; ++attempt) {
        void* reservation = VirtualAlloc(reinterpret_cast<void*>(start), span,
                                         MEM_RESERVE, PAGE_READWRITE);
        if (reservation == reinterpret_cast<void*>(start)) {
            fixedGranuleReservations_[start] = span;
            return;
        }
        const DWORD error = GetLastError();
        if (reservation != nullptr) VirtualFree(reservation, 0, MEM_RELEASE);
        if (attempt < kReserveAttempts) {
            std::this_thread::yield();
            continue;
        }
        LOG_ERROR("MEMORY", "VirtualAlloc reserve failed for addr 0x" + Hex(start) +
                  " size=0x" + Hex(span) + " error=" + Hex(error) +
                  " regions=" + std::to_string(regions_.size()) +
                  " reservedRanges=" + std::to_string(fixedGranuleReservations_.size()) +
                  " attempts=" + std::to_string(kReserveAttempts));
        throw std::runtime_error("VirtualAlloc reserve failed.");
    }
}
#endif

bool NativeVirtualMemory::Unmap(uint64_t virtualAddress, uint64_t memorySize) {
    return UnmapSourced(virtualAddress, memorySize, "Unmap");
}

bool NativeVirtualMemory::UnmapSourced(uint64_t virtualAddress, uint64_t memorySize,
                                       const std::string& source) {
    if (memorySize == 0 || memorySize > UINT64_MAX - virtualAddress ||
        (virtualAddress & (kPageSize - 1)) != 0 || (memorySize & (kPageSize - 1)) != 0) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    CheckUnmapCoverageLocked(virtualAddress, memorySize, source);
    const VirtualMemoryRegion* found = FindRegionLocked(virtualAddress, memorySize);
    if (found == nullptr) return false;
    if (found->reserved || found->directBacked) {
        RemoveRangeLocked(virtualAddress, virtualAddress + memorySize);
        TrimLedgerLocked(virtualAddress, virtualAddress + memorySize);
        TrimPhysicalLedgerLocked(virtualAddress, virtualAddress + memorySize);
        RecordHistoryUnmapLocked(virtualAddress, memorySize, source);
        ::Layra::Core::Diagnostics::Mb3Canary::NoteVmemOp(
            "unmap", virtualAddress, memorySize, 0, 0, 0, source);
        return true;
    }
#ifdef _WIN32
    const uint64_t end = virtualAddress + memorySize;
    uint64_t unmappedEnd = virtualAddress;
    for (uint64_t granule = AlignDown(virtualAddress, kAllocationGranularity);
         granule < end; granule += kAllocationGranularity) {
        const uint64_t decommitStart = (std::max)(virtualAddress, granule);
        const uint64_t decommitEnd = (std::min)(end, granule + kAllocationGranularity);
        if (decommitStart < decommitEnd &&
            !VirtualFree(reinterpret_cast<void*>(decommitStart),
                         static_cast<SIZE_T>(decommitEnd - decommitStart), MEM_DECOMMIT)) {
            LOG_ERROR("MEMORY", "VirtualFree decommit failed for addr 0x" + Hex(decommitStart) +
                      " size=0x" + Hex(decommitEnd - decommitStart) +
                      " error=" + Hex(GetLastError()));
            break;
        }
        unmappedEnd = decommitEnd;
    }
    if (unmappedEnd == virtualAddress) return false;
    RemoveRangeLocked(virtualAddress, unmappedEnd);
    TrimLedgerLocked(virtualAddress, unmappedEnd);
    TrimPhysicalLedgerLocked(virtualAddress, unmappedEnd);
    RecordHistoryUnmapLocked(virtualAddress, unmappedEnd - virtualAddress, source);
    ::Layra::Core::Diagnostics::Mb3Canary::NoteVmemOp(
        "unmap", virtualAddress, unmappedEnd - virtualAddress, 0, 0, 0, source);
    // Release complete reservations that no longer back any region.
    for (auto reservation = fixedGranuleReservations_.begin();
         reservation != fixedGranuleReservations_.end();) {
        const uint64_t base = reservation->first;
        const uint64_t reservationEnd = base + reservation->second;
        if (reservationEnd <= virtualAddress || base >= unmappedEnd) {
            ++reservation;
            continue;
        }
        bool stillUsed = false;
        for (const auto& [regionStart, region] : regions_) {
            const uint64_t regionEnd = regionStart + region.region.memorySize;
            if (regionStart < reservationEnd && base < regionEnd) {
                stillUsed = true;
                break;
            }
        }
        if (!stillUsed) {
            if (VirtualFree(reinterpret_cast<void*>(base), 0, MEM_RELEASE)) {
                reservation = fixedGranuleReservations_.erase(reservation);
                continue;
            }
            LOG_ERROR("MEMORY", "Could not release unused Windows guest-memory reservation at 0x" +
                      Hex(base) + " error=" + Hex(GetLastError()));
        }
        ++reservation;
    }
    return unmappedEnd == end;
#else
    return false;
#endif
}

void NativeVirtualMemory::Map(uint64_t virtualAddress, uint64_t memorySize,
                              uint64_t fileOffset, const uint8_t* fileData, size_t fileDataSize,
                              Loader::ProgramHeaderFlags protection)
{
    MapSourced(virtualAddress, memorySize, fileOffset, fileData, fileDataSize,
               protection, static_cast<uint32_t>(protection), 0, "Map");
}

void NativeVirtualMemory::MapSourced(uint64_t virtualAddress, uint64_t memorySize,
                                     uint64_t fileOffset, const uint8_t* fileData,
                                     size_t fileDataSize,
                                     Loader::ProgramHeaderFlags protection,
                                     uint32_t protectionValue, uint32_t memoryType,
                                     const std::string& source)
{
    if (memorySize == 0) return;

    if (memorySize > UINT64_MAX - virtualAddress) {
        throw std::overflow_error("Guest mapping address range overflows.");
    }
    if (fileDataSize > 0 && fileData == nullptr) {
        throw std::invalid_argument("File data pointer is null for a non-empty mapping.");
    }

    std::lock_guard<std::mutex> lock(mutex_);

    if (fileDataSize > memorySize) {
        throw std::invalid_argument("File data is larger than the mapped memory region.");
    }

    const uint64_t mapStart = AlignDown(virtualAddress, kPageSize);
    const uint64_t unalignedEnd = virtualAddress + memorySize;
    const uint64_t mapEnd = AlignUp(unalignedEnd, kPageSize);

    // A sparse reservation is only a guest address-space entry. Mapping a
    // subrange removes that reservation first so the new host pages are not
    // merged back into a reserved or direct-backed record.
    RemoveReservedRangeLocked(mapStart, mapEnd);

    auto overlap = regions_.lower_bound(mapStart);
    if (overlap != regions_.begin()) {
        auto previous = std::prev(overlap);
        if (previous->first + previous->second.region.memorySize > mapStart) overlap = previous;
    }
    for (auto it = overlap; it != regions_.end() && it->first < mapEnd; ++it) {
        const auto& region = it->second.region;
        if (region.directBacked && region.virtualAddress < mapEnd &&
            mapStart < region.virtualAddress + region.memorySize) {
            throw std::runtime_error("Guest mapping overlaps a direct-memory view.");
        }
    }

    uint32_t winProtect = GetWindowsProtection(protection);

#ifdef _WIN32
    const uint64_t granuleStart = AlignDown(mapStart, kAllocationGranularity);
    const uint64_t granuleEnd = AlignUp(mapEnd, kAllocationGranularity);

    // Reserve only the gaps that are not already covered. A large mapping that
    // shares one edge with an existing region must not fall back to one
    // VirtualAlloc per 64 KiB granule.
    {
        uint64_t cursor = granuleStart;
        auto it = fixedGranuleReservations_.lower_bound(granuleStart);
        if (it != fixedGranuleReservations_.begin()) {
            auto previous = std::prev(it);
            if (previous->first + previous->second > granuleStart) it = previous;
        }
        for (; it != fixedGranuleReservations_.end() && it->first < granuleEnd; ++it) {
            const uint64_t base = it->first;
            const uint64_t reservationEnd = base + it->second;
            if (reservationEnd <= cursor) continue;
            if (base > cursor) ReserveGapLocked(cursor, base);
            cursor = (std::max)(cursor, reservationEnd);
        }
        if (cursor < granuleEnd) ReserveGapLocked(cursor, granuleEnd);
    }

    // Commit each reservation piece once, not once per 64 KiB granule.
    {
        uint64_t cursor = mapStart;
        auto it = fixedGranuleReservations_.lower_bound(granuleStart);
        if (it != fixedGranuleReservations_.begin()) {
            auto previous = std::prev(it);
            if (previous->first + previous->second > granuleStart) it = previous;
        }
        for (; it != fixedGranuleReservations_.end() && it->first < granuleEnd; ++it) {
            const uint64_t base = it->first;
            const uint64_t reservationEnd = base + it->second;
            const uint64_t commitStart = (std::max)(mapStart, (std::max)(cursor, base));
            const uint64_t commitEnd = (std::min)(mapEnd, reservationEnd);
            if (commitStart >= commitEnd) {
                cursor = (std::max)(cursor, reservationEnd);
                continue;
            }
            void* result = VirtualAlloc(reinterpret_cast<void*>(commitStart),
                                        static_cast<SIZE_T>(commitEnd - commitStart),
                                        MEM_COMMIT, PAGE_READWRITE);
            if (result == nullptr) {
                const DWORD error = GetLastError();
                LOG_ERROR("MEMORY", "VirtualAlloc commit failed for addr 0x" + Hex(commitStart) +
                          " requested=0x" + Hex(virtualAddress) +
                          " size=0x" + Hex(commitEnd - commitStart) +
                          " error=" + Hex(error) +
                          " regions=" + std::to_string(regions_.size()) +
                          " reservedRanges=" + std::to_string(fixedGranuleReservations_.size()));
                throw std::runtime_error("VirtualAlloc commit failed.");
            }
            cursor = (std::max)(cursor, commitEnd);
        }
    }

    // A later ELF load segment may share one or more pages with an earlier
    // segment. Stage the range writable while loading, then set the final
    // protection below.
    for (uint64_t granule = granuleStart; granule < granuleEnd; granule += kAllocationGranularity) {
        const uint64_t stageStart = (std::max)(mapStart, granule);
        const uint64_t stageEnd = (std::min)(mapEnd, granule + kAllocationGranularity);
        if (stageStart >= stageEnd) continue;

        DWORD oldStageProtect = 0;
        if (!VirtualProtect(reinterpret_cast<void*>(stageStart), stageEnd - stageStart,
                            PAGE_READWRITE, &oldStageProtect)) {
            const DWORD error = GetLastError();
            LOG_ERROR("MEMORY", "VirtualProtect staging failed for addr 0x" + Hex(stageStart) +
                      " size=0x" + Hex(stageEnd - stageStart) + " error=" + Hex(error));
            throw std::runtime_error("VirtualProtect staging failed.");
        }
    }

    if (fileData && fileDataSize > 0) {
        std::memcpy(reinterpret_cast<void*>(virtualAddress),
                    fileData, fileDataSize);
    }

    for (uint64_t granule = granuleStart; granule < granuleEnd; granule += kAllocationGranularity) {
        const uint64_t protectStart = (std::max)(mapStart, granule);
        const uint64_t protectEnd = (std::min)(mapEnd, granule + kAllocationGranularity);
        if (protectStart >= protectEnd) continue;

        const uint64_t pageStart = AlignDown(protectStart, kPageSize);
        const bool sharesFirstPage = (virtualAddress & (kPageSize - 1)) != 0 &&
            pageStart == mapStart;
        const bool sharesLastPage = (unalignedEnd & (kPageSize - 1)) != 0 &&
            pageStart == AlignDown(unalignedEnd, kPageSize);
        DWORD finalProtect = winProtect;
        MEMORY_BASIC_INFORMATION existing{};
        if ((sharesFirstPage || sharesLastPage) &&
            VirtualQuery(reinterpret_cast<const void*>(protectStart), &existing,
                         sizeof(existing)) != 0 && existing.State == MEM_COMMIT) {
            finalProtect = MergePageProtection(existing.Protect, winProtect);
        }
        DWORD oldProtect;
        if (!VirtualProtect(reinterpret_cast<void*>(protectStart),
                            protectEnd - protectStart, finalProtect, &oldProtect)) {
            throw std::runtime_error("VirtualProtect failed.");
        }
    }
#else
    (void)fileOffset;
    (void)protection;
    throw std::runtime_error("Native guest memory mapping is currently supported only on Windows.");
#endif

    // Coalesce overlapping or adjacent normal regions. Never merge a
    // reservation or a direct-backed view into a normal mapping.
    uint64_t mergedStart = mapStart;
    uint64_t mergedEnd = mapEnd;
    Loader::ProgramHeaderFlags mergedProtection = protection;
    auto first = regions_.lower_bound(mapStart);
    if (first != regions_.begin()) {
        auto previous = std::prev(first);
        if (previous->second.region.reserved || previous->second.region.directBacked) {
            first = regions_.lower_bound(mapStart);
        } else if (previous->first + previous->second.region.memorySize >= mapStart) {
            first = previous;
        }
    }

    auto current = first;
    while (current != regions_.end() && current->first <= mergedEnd) {
        const uint64_t currentEnd = current->first + current->second.region.memorySize;
        if (currentEnd < mergedStart || current->second.region.reserved ||
            current->second.region.directBacked) {
            ++current;
            continue;
        }
        mergedStart = (std::min)(mergedStart, current->first);
        mergedEnd = (std::max)(mergedEnd, currentEnd);
        mergedProtection = mergedProtection | current->second.region.protection;
        current = regions_.erase(current);
    }

    VirtualMemoryRegion region(mergedStart, mergedEnd - mergedStart,
                               fileOffset, fileDataSize, mergedProtection);
    regions_.insert_or_assign(mergedStart, MappedRegion{region});
    RecordMapLocked(mapStart, mapEnd - mapStart, fileOffset, protectionValue,
                    memoryType, false, source);
    ::Layra::Core::Diagnostics::Mb3Canary::NoteVmemOp(
        "map", mapStart, mapEnd - mapStart, fileOffset, protectionValue,
        memoryType, source);
}

std::vector<VirtualMemoryRegion> NativeVirtualMemory::SnapshotRegions() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<VirtualMemoryRegion> snapshot;
    snapshot.reserve(regions_.size());
    for (const auto& [addr, r] : regions_) {
        (void)addr;
        snapshot.push_back(r.region);
    }
    return snapshot;
}

bool NativeVirtualMemory::TryRead(uint64_t virtualAddress, uint8_t* dest, size_t length) const {
    if (length == 0) return true;
    if (dest == nullptr) return false;
    ::Layra::Core::Diagnostics::Mb3Canary::PendingSnapshot pending;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const VirtualMemoryRegion* region = FindRegionLocked(virtualAddress, length);
        if (region == nullptr || region->reserved) return false;
        if (!HasFlag(region->protection, Loader::ProgramHeaderFlags::Read) &&
            !HasFlag(region->protection, Loader::ProgramHeaderFlags::Execute)) return false;
#ifdef _WIN32
        if (ValidateNativeAccess() && !region->directBacked &&
            !HasNativeAccess(virtualAddress, length, false)) return false;
#endif
        if (region->directBacked) {
            const uint64_t offset = region->backingOffset + (virtualAddress - region->virtualAddress);
            if (!EnsureBackingCommittedLocked(offset, length)) return false;
            std::memcpy(dest, directBacking_ + offset, length);
        } else {
            std::memcpy(dest, reinterpret_cast<const void*>(virtualAddress), length);
        }
        ::Layra::Core::Diagnostics::Mb3Canary::NoteMemoryAccess(
            virtualAddress, length, dest, false, &pending);
        ::Layra::Core::Diagnostics::Mb3CanaryTrap::NoteRead(virtualAddress, length, dest);
    }
    ::Layra::Core::Diagnostics::Mb3Canary::FlushPendingSnapshot(*this, pending);
    return true;
}

bool NativeVirtualMemory::TryWrite(uint64_t virtualAddress, const uint8_t* src, size_t length) {
    if (length == 0) return true;
    if (src == nullptr) return false;
    ::Layra::Core::Diagnostics::Mb3Canary::PendingSnapshot pending;
    ::Layra::Core::Diagnostics::Mb3CanaryTrap::PendingWrite trapPending;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const VirtualMemoryRegion* region = FindRegionLocked(virtualAddress, length);
        if (region == nullptr || region->reserved) return false;
        if (!HasFlag(region->protection, Loader::ProgramHeaderFlags::Write)) return false;
#ifdef _WIN32
        if (ValidateNativeAccess() && !region->directBacked &&
            !HasNativeAccess(virtualAddress, length, true)) return false;
#endif
        if (region->directBacked) {
            const uint64_t offset = region->backingOffset + (virtualAddress - region->virtualAddress);
            if (!EnsureBackingCommittedLocked(offset, length)) return false;
            std::memcpy(directBacking_ + offset, src, length);
        } else {
            std::memcpy(reinterpret_cast<void*>(virtualAddress), src, length);
        }
        ::Layra::Core::Diagnostics::Mb3Canary::NoteMemoryAccess(
            virtualAddress, length, src, true, &pending);
        ::Layra::Core::Diagnostics::Mb3CanaryTrap::NoteWrite(
            virtualAddress, length, src, &trapPending);
    }
    ::Layra::Core::Diagnostics::Mb3Canary::FlushPendingSnapshot(*this, pending);
    ::Layra::Core::Diagnostics::Mb3CanaryTrap::FlushWrite(*this, trapPending);
    return true;
}

bool NativeVirtualMemory::TryGetHostPointer(uint64_t virtualAddress, size_t length,
                                            bool writeAccess, uint8_t*& hostPointer) const {
    hostPointer = nullptr;
    if (length == 0) return false;
    if (length > UINT64_MAX - virtualAddress) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    const VirtualMemoryRegion* region = FindRegionLocked(virtualAddress, length);
    if (region == nullptr || region->reserved) return false;
    if (writeAccess) {
        if (!HasFlag(region->protection, Loader::ProgramHeaderFlags::Write)) return false;
    } else if (!HasFlag(region->protection, Loader::ProgramHeaderFlags::Read) &&
               !HasFlag(region->protection, Loader::ProgramHeaderFlags::Execute)) {
        return false;
    }
#ifdef _WIN32
    if (ValidateNativeAccess() && !region->directBacked &&
        !HasNativeAccess(virtualAddress, length, writeAccess)) return false;
#endif
    if (region->directBacked) {
        const uint64_t offset = region->backingOffset + (virtualAddress - region->virtualAddress);
        if (!EnsureBackingCommittedLocked(offset, length)) return false;
        hostPointer = directBacking_ + offset;
        return true;
    }
    hostPointer = reinterpret_cast<uint8_t*>(virtualAddress);
    return true;
}

std::string NativeVirtualMemory::DescribeNativeProtection(uint64_t virtualAddress) const {
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(reinterpret_cast<const void*>(virtualAddress), &info, sizeof(info)) == 0) {
        return "VirtualQuery failed";
    }
    std::ostringstream stream;
    stream << "state=0x" << std::hex << info.State << " protect=0x" << info.Protect
           << " base=0x" << reinterpret_cast<uint64_t>(info.BaseAddress)
           << " size=0x" << info.RegionSize;
    return stream.str();
#else
    (void)virtualAddress;
    return "unsupported";
#endif
}

bool NativeVirtualMemory::Protect(uint64_t virtualAddress, size_t size,
                                  Loader::ProgramHeaderFlags protection) {
    if (size == 0 || size > UINT64_MAX - virtualAddress) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    const uint64_t start = AlignDown(virtualAddress, kPageSize);
    const uint64_t end = AlignUp(virtualAddress + size, kPageSize);
    for (uint64_t page = start; page < end;) {
        const VirtualMemoryRegion* region = FindRegionLocked(page, 1);
        if (region == nullptr || region->reserved) return false;
        page = region->virtualAddress + region->memorySize;
    }
    ApplyProtectionLocked(start, end, protection, true);
    ::Layra::Core::Diagnostics::Mb3Canary::NoteVmemOp(
        "protect", start, end - start, 0, static_cast<uint32_t>(protection), 0, "Protect");
    return true;
}

uint64_t NativeVirtualMemory::CommittedBackingBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    uint64_t total = 0;
    for (const auto& [offset, size] : committedBacking_) {
        (void)offset;
        total += size;
    }
    return total;
}

void NativeVirtualMemory::ResetAllocationLedger() {
    std::lock_guard<std::mutex> lock(mutex_);
    ResetLedgerLocked();
}

std::vector<AllocationLedgerEntry> NativeVirtualMemory::SnapshotAllocationLedger() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return allocationLedger_;
}

void NativeVirtualMemory::ResetLedgerLocked() {
    allocationLedger_.clear();
    physicalLedger_.clear();
    rangeHistory_.clear();
    loggedExpectedAliases_.clear();
    nextLedgerSequence_ = 0;
    nextHistorySequence_ = 0;
}

void NativeVirtualMemory::RecordHistoryMapLocked(uint64_t start, uint64_t length,
                                                 uint64_t offset, uint32_t protection,
                                                 uint32_t memoryType, bool reserved,
                                                 const std::string& source) {
    if (length == 0 || start > UINT64_MAX - length) return;
    const uint64_t end = start + length;
    const uint64_t sequence = ++nextHistorySequence_;
    std::vector<std::pair<uint64_t, VirtualRangeHistoryEntry>> overlaps;
    auto it = rangeHistory_.lower_bound(start);
    if (it != rangeHistory_.begin()) {
        auto previous = std::prev(it);
        if (previous->first + previous->second.length > start) it = previous;
    }
    while (it != rangeHistory_.end() && it->first < end) {
        if (it->first + it->second.length > start) overlaps.push_back(*it);
        ++it;
    }
    for (const auto& overlap : overlaps) rangeHistory_.erase(overlap.first);
    for (const auto& [entryStart, entry] : overlaps) {
        const uint64_t entryEnd = entryStart + entry.length;
        if (entryStart < start) {
            VirtualRangeHistoryEntry left = entry;
            left.length = start - entryStart;
            rangeHistory_[entryStart] = std::move(left);
        }
        if (entryEnd > end) {
            VirtualRangeHistoryEntry right = entry;
            right.start = end;
            right.length = entryEnd - end;
            right.offset += end - entryStart;
            rangeHistory_[end] = std::move(right);
        }
        const uint64_t overlapStart = (std::max)(entryStart, start);
        const uint64_t overlapEnd = (std::min)(entryEnd, end);
        if (overlapEnd <= overlapStart) continue;
        if (!reserved && !entry.reserved && !entry.live) {
            const uint64_t oldOffset = entry.offset + (overlapStart - entryStart);
            const uint64_t newOffset = offset + (overlapStart - start);
            LOG_INFO("MEMORY",
                "ALLOC_REMAP new=[va=0x" + Hex(overlapStart) +
                " offset=0x" + Hex(newOffset) +
                " length=0x" + Hex(overlapEnd - overlapStart) +
                " prot=0x" + Hex(protection) +
                " type=0x" + Hex(memoryType) +
                " source=" + source +
                " seq=" + std::to_string(sequence) +
                "] old=[va=0x" + Hex(overlapStart) +
                " offset=0x" + Hex(oldOffset) +
                " length=0x" + Hex(overlapEnd - overlapStart) +
                " prot=0x" + Hex(entry.protection) +
                " type=0x" + Hex(entry.memoryType) +
                " source=" + entry.source +
                " seq=" + std::to_string(entry.sequence) +
                " unmappedBy=" + entry.unmapSource +
                " unmapSeq=" + std::to_string(entry.unmapSequence) +
                "] sameOffset=" + (oldOffset == newOffset ? "1" : "0"));
        }
    }
    VirtualRangeHistoryEntry mapped;
    mapped.start = start;
    mapped.length = length;
    mapped.offset = offset;
    mapped.protection = protection;
    mapped.memoryType = memoryType;
    mapped.sequence = sequence;
    mapped.live = true;
    mapped.reserved = reserved;
    mapped.source = source;
    rangeHistory_[start] = std::move(mapped);
}

void NativeVirtualMemory::RecordHistoryUnmapLocked(uint64_t start, uint64_t length,
                                                   const std::string& source) {
    if (length == 0 || start > UINT64_MAX - length) return;
    const uint64_t end = start + length;
    const uint64_t sequence = ++nextHistorySequence_;
    std::vector<std::pair<uint64_t, VirtualRangeHistoryEntry>> overlaps;
    auto it = rangeHistory_.lower_bound(start);
    if (it != rangeHistory_.begin()) {
        auto previous = std::prev(it);
        if (previous->first + previous->second.length > start) it = previous;
    }
    while (it != rangeHistory_.end() && it->first < end) {
        if (it->first + it->second.length > start) overlaps.push_back(*it);
        ++it;
    }
    for (const auto& overlap : overlaps) rangeHistory_.erase(overlap.first);
    for (const auto& [entryStart, entry] : overlaps) {
        const uint64_t entryEnd = entryStart + entry.length;
        if (entryStart < start) {
            VirtualRangeHistoryEntry left = entry;
            left.length = start - entryStart;
            rangeHistory_[entryStart] = std::move(left);
        }
        if (entryEnd > end) {
            VirtualRangeHistoryEntry right = entry;
            right.start = end;
            right.length = entryEnd - end;
            right.offset += end - entryStart;
            rangeHistory_[end] = std::move(right);
        }
        const uint64_t overlapStart = (std::max)(entryStart, start);
        const uint64_t overlapEnd = (std::min)(entryEnd, end);
        if (overlapEnd <= overlapStart) continue;
        VirtualRangeHistoryEntry unmapped = entry;
        unmapped.start = overlapStart;
        unmapped.length = overlapEnd - overlapStart;
        unmapped.offset = entry.offset + (overlapStart - entryStart);
        unmapped.live = false;
        unmapped.unmapSequence = sequence;
        unmapped.unmapSource = source;
        rangeHistory_[unmapped.start] = std::move(unmapped);
    }
}

void NativeVirtualMemory::TrimLedgerLocked(uint64_t start, uint64_t end) {
    if (start >= end) return;
    std::vector<AllocationLedgerEntry> kept;
    kept.reserve(allocationLedger_.size() + 1);
    for (const auto& entry : allocationLedger_) {
        const uint64_t entryStart = entry.start;
        const uint64_t entryEnd = entryStart > UINT64_MAX - entry.length
            ? UINT64_MAX : entryStart + entry.length;
        if (entryEnd <= start || entryStart >= end) {
            kept.push_back(entry);
            continue;
        }
        if (entryStart < start) {
            AllocationLedgerEntry left = entry;
            left.length = start - entryStart;
            kept.push_back(std::move(left));
        }
        if (entryEnd > end) {
            AllocationLedgerEntry right = entry;
            right.start = end;
            right.length = entryEnd - end;
            kept.push_back(std::move(right));
        }
    }
    allocationLedger_.swap(kept);
}

void NativeVirtualMemory::TrimPhysicalLedgerLocked(uint64_t virtualStart,
                                                    uint64_t virtualEnd) {
    if (virtualStart >= virtualEnd) return;
    std::vector<PhysicalAliasLedgerEntry> kept;
    kept.reserve(physicalLedger_.size() + 1);
    for (const auto& entry : physicalLedger_) {
        const uint64_t entryStart = entry.virtualAddress;
        const uint64_t entryEnd = entryStart > UINT64_MAX - entry.virtualLength
            ? UINT64_MAX : entryStart + entry.virtualLength;
        if (entryEnd <= virtualStart || entryStart >= virtualEnd) {
            kept.push_back(entry);
            continue;
        }
        if (entryStart < virtualStart) {
            PhysicalAliasLedgerEntry left = entry;
            left.virtualLength = virtualStart - entryStart;
            kept.push_back(std::move(left));
        }
        if (entryEnd > virtualEnd) {
            PhysicalAliasLedgerEntry right = entry;
            right.virtualAddress = virtualEnd;
            right.virtualLength = entryEnd - virtualEnd;
            right.physicalOffset = entry.physicalOffset + (virtualEnd - entryStart);
            kept.push_back(std::move(right));
        }
    }
    physicalLedger_.swap(kept);
}

void NativeVirtualMemory::RecordPhysicalAliasLocked(uint64_t virtualAddress,
                                                     uint64_t virtualLength,
                                                     uint64_t physicalOffset,
                                                     const std::string& source) {
    if (virtualLength == 0 || physicalOffset > UINT64_MAX - virtualLength) return;
    const uint64_t physicalEnd = physicalOffset + virtualLength;
    for (const auto& live : physicalLedger_) {
        if (live.virtualAddress == virtualAddress) continue;
        const uint64_t liveEnd = live.physicalOffset > UINT64_MAX - live.virtualLength
            ? UINT64_MAX : live.physicalOffset + live.virtualLength;
        if (liveEnd <= physicalOffset || live.physicalOffset >= physicalEnd) continue;
        const uint64_t aliasStart = (std::max)(live.physicalOffset, physicalOffset);
        const uint64_t aliasEnd = (std::min)(liveEnd, physicalEnd);
        // Kyty maps one direct-memory physical range at several virtual
        // addresses (and tests that aliasing). Treat direct-memory aliases as
        // expected: log one tagged INFO line per unique view pair, then keep
        // the warning suppressed instead of flooding the log.
        const std::string key = Hex(live.virtualAddress) + ":" +
            Hex(virtualAddress) + ":" + Hex(aliasStart) + ":" + Hex(aliasEnd - aliasStart);
        if (loggedExpectedAliases_.insert(key).second) {
            LOG_INFO("MEMORY",
                "ALLOC_ALIAS_EXPECTED expected=1 new=[va=0x" + Hex(virtualAddress) +
                " offset=0x" + Hex(physicalOffset) +
                " length=0x" + Hex(virtualLength) +
                " source=" + source + "] live=[va=0x" + Hex(live.virtualAddress) +
                " offset=0x" + Hex(live.physicalOffset) +
                " length=0x" + Hex(live.virtualLength) +
                " source=" + live.source + "] alias=[offset=0x" + Hex(aliasStart) +
                " length=0x" + Hex(aliasEnd - aliasStart) + "]");
        }
    }
    PhysicalAliasLedgerEntry entry;
    entry.virtualAddress = virtualAddress;
    entry.virtualLength = virtualLength;
    entry.physicalOffset = physicalOffset;
    entry.source = source;
    physicalLedger_.push_back(std::move(entry));
}

void NativeVirtualMemory::RecordMapLocked(uint64_t start, uint64_t length,
                                          uint64_t offset, uint32_t protection,
                                          uint32_t memoryType, bool reserved,
                                          const std::string& source) {
    if (length == 0 || start > UINT64_MAX - length) return;
    const uint64_t end = start + length;
    RecordHistoryMapLocked(start, length, offset, protection, memoryType,
                           reserved, source);
    const uint64_t sequence = ++nextLedgerSequence_;
    for (const auto& live : allocationLedger_) {
        const uint64_t liveEnd = live.start > UINT64_MAX - live.length
            ? UINT64_MAX : live.start + live.length;
        if (liveEnd <= start || live.start >= end) continue;
        // Committing a reservation consumes it; it is not an overlap.
        if (!reserved && live.reserved) continue;
        const uint64_t overlapStart = (std::max)(start, live.start);
        const uint64_t overlapEnd = (std::min)(end, liveEnd);
        const uint64_t overlapLength = overlapEnd > overlapStart
            ? overlapEnd - overlapStart : 0;
        // Adjacent ELF load segments can round into the same boundary page.
        // Tag that known share separately so real allocator overlaps stand out.
        const bool elfSegments = source.rfind("SelfLoader ELF segment", 0) == 0 &&
            live.source.rfind("SelfLoader ELF segment", 0) == 0;
        const bool expectedBoundaryShare = elfSegments && overlapLength == kPageSize &&
            ((liveEnd >= kPageSize && start == liveEnd - kPageSize) ||
             (end >= kPageSize && live.start == end - kPageSize));
        if (expectedBoundaryShare) {
            LOG_INFO("MEMORY",
                "ALLOC_SHARE_EXPECTED new=[start=0x" + Hex(start) +
                " length=0x" + Hex(length) +
                " prot=0x" + Hex(protection) +
                " type=0x" + Hex(memoryType) +
                " source=" + source +
                " seq=" + std::to_string(sequence) + " live=[start=0x" +
                Hex(live.start) + " length=0x" + Hex(live.length) +
                " prot=0x" + Hex(live.protection) +
                " type=0x" + Hex(live.memoryType) +
                " source=" + live.source +
                " seq=" + std::to_string(live.sequence) +
                "] overlap=0x" + Hex(overlapLength) + " boundary=page]");
            continue;
        }
        LOG_WARNING("MEMORY",
            "ALLOC_OVERLAP new=[start=0x" + Hex(start) +
            " length=0x" + Hex(length) +
            " prot=0x" + Hex(protection) +
            " type=0x" + Hex(memoryType) +
            " source=" + source +
            " seq=" + std::to_string(sequence) + " live=[start=0x" +
            Hex(live.start) + " length=0x" + Hex(live.length) +
            " prot=0x" + Hex(live.protection) +
            " type=0x" + Hex(live.memoryType) +
            " source=" + live.source +
            " seq=" + std::to_string(live.sequence) + "]]");
    }
    TrimLedgerLocked(start, end);
    AllocationLedgerEntry entry;
    entry.start = start;
    entry.length = length;
    entry.protection = protection;
    entry.memoryType = memoryType;
    entry.source = source;
    entry.sequence = sequence;
    entry.reserved = reserved;
    allocationLedger_.push_back(std::move(entry));
}

void NativeVirtualMemory::CheckUnmapCoverageLocked(uint64_t start, uint64_t length,
                                                    const std::string& source) {
    if (length == 0 || start > UINT64_MAX - length) return;
    const uint64_t end = start + length;
    std::vector<std::pair<uint64_t, uint64_t>> spans;
    std::string liveText;
    for (const auto& entry : allocationLedger_) {
        const uint64_t entryEnd = entry.start > UINT64_MAX - entry.length
            ? UINT64_MAX : entry.start + entry.length;
        if (entryEnd <= start || entry.start >= end) continue;
        const uint64_t overlapStart = (std::max)(entry.start, start);
        const uint64_t overlapEnd = (std::min)(entryEnd, end);
        if (overlapEnd > overlapStart) spans.emplace_back(overlapStart, overlapEnd);
        if (!liveText.empty()) liveText += "; ";
        liveText += "start=0x" + Hex(entry.start) +
            " length=0x" + Hex(entry.length) +
            " prot=0x" + Hex(entry.protection) +
            " type=0x" + Hex(entry.memoryType) +
            " source=" + entry.source +
            " seq=" + std::to_string(entry.sequence);
    }
    const std::string request = "start=0x" + Hex(start) +
        " length=0x" + Hex(length) + " source=" + source;
    if (spans.empty()) {
        LOG_WARNING("MEMORY", "ALLOC_UNMAP_NOT_LIVE request=[" + request + "]");
        return;
    }
    std::sort(spans.begin(), spans.end());
    uint64_t covered = 0;
    uint64_t coveredEnd = 0;
    bool haveSpan = false;
    for (const auto& [spanStart, spanEnd] : spans) {
        if (!haveSpan || spanStart > coveredEnd) {
            covered += spanEnd - spanStart;
            coveredEnd = spanEnd;
            haveSpan = true;
        } else if (spanEnd > coveredEnd) {
            covered += spanEnd - coveredEnd;
            coveredEnd = spanEnd;
        }
    }
    if (covered < length) {
        LOG_WARNING("MEMORY", "ALLOC_UNMAP_PARTIAL request=[" + request +
            "] live=[" + liveText + "]");
    }
}

} // namespace Layra::Core::Memory
