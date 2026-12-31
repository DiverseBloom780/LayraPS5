// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <vector>
#include <mutex>
#include <stdexcept>
#include <span>
#include <map>
#include <string>
#include <unordered_set>
#include "virtual_memory_region.h"
#include "../loader/program_header.h"

namespace Layra::Core::Memory {

/// One live allocation from the guest virtual-memory ledger. Entries keep the
/// call that created them even when the native region tracker coalesces or
/// splits host regions.
struct AllocationLedgerEntry {
    uint64_t start = 0;
    uint64_t length = 0;
    uint32_t protection = 0;
    uint32_t memoryType = 0;
    std::string source;
    uint64_t sequence = 0;
    bool reserved = false;
};

/// One live direct-backed virtual view tracked by physical offset. Used to
/// report ALLOC_ALIAS when the same direct memory range is mapped at a second
/// virtual address while the first view is still live.
struct PhysicalAliasLedgerEntry {
    uint64_t virtualAddress = 0;
    uint64_t virtualLength = 0;
    uint64_t physicalOffset = 0;
    std::string source;
};

/// One non-overlapping interval of the per-run VA mapping history. Entries
/// survive unmap so a later map over the same virtual range can be tagged as
/// ALLOC_REMAP with the old source, offset and protection.
struct VirtualRangeHistoryEntry {
    uint64_t start = 0;
    uint64_t length = 0;
    uint64_t offset = 0;
    uint32_t protection = 0;
    uint32_t memoryType = 0;
    uint64_t sequence = 0;
    uint64_t unmapSequence = 0;
    bool live = false;
    bool reserved = false;
    std::string source;
    std::string unmapSource;
};

/// Interface for guest virtual memory operations.
class IVirtualMemory {
public:
    virtual ~IVirtualMemory() = default;

    virtual void Clear() = 0;
    /// Release an exact guest mapping when the backend can do so safely.
    /// Implementations that cannot partially release mappings may return false.
    virtual bool Unmap(uint64_t virtualAddress, uint64_t memorySize) { (void)virtualAddress; (void)memorySize; return false; }
    virtual void Map(uint64_t virtualAddress, uint64_t memorySize,
                     uint64_t fileOffset, const uint8_t* fileData, size_t fileDataSize,
                     Loader::ProgramHeaderFlags protection) = 0;
    /// Map with the original guest protection value, memory type and source
    /// call recorded in the allocation ledger. Backends without a ledger
    /// forward to Map.
    virtual void MapSourced(uint64_t virtualAddress, uint64_t memorySize,
                            uint64_t fileOffset, const uint8_t* fileData, size_t fileDataSize,
                            Loader::ProgramHeaderFlags protection, uint32_t protectionValue,
                            uint32_t memoryType, const std::string& source) {
        (void)protectionValue; (void)memoryType; (void)source;
        Map(virtualAddress, memorySize, fileOffset, fileData, fileDataSize, protection);
    }
    /// Unmap and record the source call in the allocation ledger.
    virtual bool UnmapSourced(uint64_t virtualAddress, uint64_t memorySize,
                              const std::string& source) {
        (void)source;
        return Unmap(virtualAddress, memorySize);
    }
    /// Reserve with the source call recorded in the allocation ledger.
    virtual bool ReserveSourced(uint64_t virtualAddress, uint64_t memorySize,
                                const std::string& source) {
        (void)source;
        return Reserve(virtualAddress, memorySize);
    }
    /// Map a direct-backed view with its original guest protection, memory
    /// type and source call recorded in the allocation ledger.
    virtual bool MapBackedSourced(uint64_t virtualAddress, uint64_t memorySize,
                                  uint64_t backingOffset,
                                  Loader::ProgramHeaderFlags protection,
                                  uint32_t protectionValue, uint32_t memoryType,
                                  const std::string& source,
                                  bool trackPhysicalAlias = false) {
        (void)protectionValue; (void)memoryType; (void)source;
        (void)trackPhysicalAlias;
        return MapBacked(virtualAddress, memorySize, backingOffset, protection);
    }
    /// Drop the per-run allocation ledger and restart its sequence numbers.
    virtual void ResetAllocationLedger() {}
    /// Reserve guest address space without host pages. A later Map of a
    /// subrange commits only that subrange. The default declines, so callers
    /// that need the optimization must fall back to Map.
    virtual bool Reserve(uint64_t virtualAddress, uint64_t memorySize) {
        (void)virtualAddress; (void)memorySize; return false;
    }
    /// Prepare the direct-memory backing store. Bytes are committed lazily.
    virtual bool InitializeDirectBacking(uint64_t memorySize) {
        (void)memorySize; return false;
    }
    /// Zero a range of the direct backing store after committing it. Used to
    /// clear flexible backing that a previous mapping released.
    virtual bool ClearBacking(uint64_t offset, size_t length) {
        (void)offset; (void)length; return false;
    }
    /// Map a guest range that aliases bytes in the direct backing store.
    virtual bool MapBacked(uint64_t virtualAddress, uint64_t memorySize,
                           uint64_t backingOffset,
                           Loader::ProgramHeaderFlags protection) {
        (void)virtualAddress; (void)memorySize; (void)backingOffset; (void)protection;
        return false;
    }
    virtual std::vector<VirtualMemoryRegion> SnapshotRegions() const = 0;
    virtual bool TryRead(uint64_t virtualAddress, uint8_t* dest, size_t length) const = 0;
    virtual bool TryWrite(uint64_t virtualAddress, const uint8_t* src, size_t length) = 0;
    /// Change protection of an already mapped guest range. Backends without a
    /// native protection model decline, and relocation writes fall back to the
    /// normal checked write.
    virtual bool Protect(uint64_t virtualAddress, size_t size,
                         Loader::ProgramHeaderFlags protection) {
        (void)virtualAddress; (void)size; (void)protection;
        return false;
    }
    /// Human-readable native page state used by fault diagnostics.
    virtual std::string DescribeNativeProtection(uint64_t virtualAddress) const {
        (void)virtualAddress;
        return "unknown";
    }
    /// Resolve a checked guest range to the host address used by atomic
    /// helpers. The default implementation declines, forcing the caller to use
    /// the striped checked-load/store fallback.
    virtual bool TryGetHostPointer(uint64_t virtualAddress, size_t length,
                                   bool writeAccess, uint8_t*& hostPointer) const {
        (void)virtualAddress; (void)length; (void)writeAccess; (void)hostPointer;
        return false;
    }
};

/// Native Virtual Memory implementation using OS VirtualAlloc.
/// This allows the guest code to be directly executed on the host.
class NativeVirtualMemory : public IVirtualMemory {
public:
    NativeVirtualMemory() = default;
    ~NativeVirtualMemory() override;

    // Non-copyable, movable.
    NativeVirtualMemory(const NativeVirtualMemory&) = delete;
    NativeVirtualMemory& operator=(const NativeVirtualMemory&) = delete;
    NativeVirtualMemory(NativeVirtualMemory&&) = delete;
    NativeVirtualMemory& operator=(NativeVirtualMemory&&) = delete;

    void Clear() override;
    bool Unmap(uint64_t virtualAddress, uint64_t memorySize) override;
    bool Reserve(uint64_t virtualAddress, uint64_t memorySize) override;
    bool InitializeDirectBacking(uint64_t memorySize) override;
    bool ClearBacking(uint64_t offset, size_t length) override;
    bool MapBacked(uint64_t virtualAddress, uint64_t memorySize,
                   uint64_t backingOffset,
                   Loader::ProgramHeaderFlags protection) override;

    void Map(uint64_t virtualAddress, uint64_t memorySize,
             uint64_t fileOffset, const uint8_t* fileData, size_t fileDataSize,
             Loader::ProgramHeaderFlags protection) override;
    void MapSourced(uint64_t virtualAddress, uint64_t memorySize,
                    uint64_t fileOffset, const uint8_t* fileData, size_t fileDataSize,
                    Loader::ProgramHeaderFlags protection, uint32_t protectionValue,
                    uint32_t memoryType, const std::string& source) override;
    bool UnmapSourced(uint64_t virtualAddress, uint64_t memorySize,
                      const std::string& source) override;
    bool ReserveSourced(uint64_t virtualAddress, uint64_t memorySize,
                        const std::string& source) override;
    bool MapBackedSourced(uint64_t virtualAddress, uint64_t memorySize,
                          uint64_t backingOffset,
                          Loader::ProgramHeaderFlags protection,
                          uint32_t protectionValue, uint32_t memoryType,
                          const std::string& source,
                          bool trackPhysicalAlias = false) override;
    void ResetAllocationLedger() override;
    std::vector<AllocationLedgerEntry> SnapshotAllocationLedger() const;

    std::vector<VirtualMemoryRegion> SnapshotRegions() const override;

    bool TryRead(uint64_t virtualAddress, uint8_t* dest, size_t length) const override;
    bool TryWrite(uint64_t virtualAddress, const uint8_t* src, size_t length) override;
    bool TryGetHostPointer(uint64_t virtualAddress, size_t length,
                           bool writeAccess, uint8_t*& hostPointer) const override;

    /// Change protection of an already mapped region.
    bool Protect(uint64_t virtualAddress, size_t size, Loader::ProgramHeaderFlags protection) override;
    std::string DescribeNativeProtection(uint64_t virtualAddress) const override;

    /// Number of host bytes currently committed for the direct backing store.
    uint64_t CommittedBackingBytes() const;

private:
    struct MappedRegion {
        VirtualMemoryRegion region;
    };

    mutable std::mutex mutex_;
    std::map<uint64_t, MappedRegion> regions_; // key is virtualAddress

    const VirtualMemoryRegion* FindRegionLocked(uint64_t virtualAddress, size_t length) const;
    void RemoveRangeLocked(uint64_t start, uint64_t end);
    void RemoveReservedRangeLocked(uint64_t start, uint64_t end);
    void ApplyProtectionLocked(uint64_t start, uint64_t end,
                               Loader::ProgramHeaderFlags protection,
                               bool updateHostPages);
    bool EnsureBackingCommittedLocked(uint64_t offset, size_t length) const;

    // Per-call ledger of live guest mappings. It never merges entries, so the
    // source call and sequence number stay attached to each mapped range.
    std::vector<AllocationLedgerEntry> allocationLedger_;
    std::vector<PhysicalAliasLedgerEntry> physicalLedger_;
    std::map<uint64_t, VirtualRangeHistoryEntry> rangeHistory_;
    std::unordered_set<std::string> loggedExpectedAliases_;
    uint64_t nextLedgerSequence_ = 0;
    uint64_t nextHistorySequence_ = 0;
    void ResetLedgerLocked();
    void TrimLedgerLocked(uint64_t start, uint64_t end);
    void TrimPhysicalLedgerLocked(uint64_t virtualStart, uint64_t virtualEnd);
    void RecordPhysicalAliasLocked(uint64_t virtualAddress, uint64_t virtualLength,
                                   uint64_t physicalOffset, const std::string& source);
    void RecordMapLocked(uint64_t start, uint64_t length, uint64_t offset,
                         uint32_t protection, uint32_t memoryType, bool reserved,
                         const std::string& source);
    void RecordHistoryMapLocked(uint64_t start, uint64_t length, uint64_t offset,
                                uint32_t protection, uint32_t memoryType, bool reserved,
                                const std::string& source);
    void RecordHistoryUnmapLocked(uint64_t start, uint64_t length,
                                  const std::string& source);
    void CheckUnmapCoverageLocked(uint64_t start, uint64_t length,
                                  const std::string& source);

    // A pagefile-free lazily committed arena shared by every direct-memory
    // alias. Only touched 64 KiB chunks consume host commit charge.
    mutable uint8_t* directBacking_ = nullptr;
    mutable uint64_t directBackingSize_ = 0;
    mutable std::map<uint64_t, uint64_t> committedBacking_; // offset -> size

#ifdef _WIN32
    // Windows reserves address space in 64 KiB allocation granules, while
    // guest mappings are page based. Each entry is a reservation base mapped
    // to its byte size; adjacent granules are normally covered by one large
    // reservation so a failed multi-gigabyte mapping does not create millions
    // of individually tracked granules.
    std::map<uint64_t, uint64_t> fixedGranuleReservations_;
    bool IsGranuleReserved(uint64_t granule) const;
    void ReserveGapLocked(uint64_t start, uint64_t end);
#endif

    bool IsAddressInRegions(uint64_t virtualAddress, size_t length) const;
};

} // namespace Layra::Core::Memory
