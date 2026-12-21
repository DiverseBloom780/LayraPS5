// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <vector>
#include <mutex>
#include <stdexcept>
#include <span>
#include <map>
#include <unordered_set>
#include "virtual_memory_region.h"
#include "../loader/program_header.h"

namespace Layra::Core::Memory {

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
    bool MapBacked(uint64_t virtualAddress, uint64_t memorySize,
                   uint64_t backingOffset,
                   Loader::ProgramHeaderFlags protection) override;

    void Map(uint64_t virtualAddress, uint64_t memorySize,
             uint64_t fileOffset, const uint8_t* fileData, size_t fileDataSize,
             Loader::ProgramHeaderFlags protection) override;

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
