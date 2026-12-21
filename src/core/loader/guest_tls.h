// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "../memory/virtual_memory.h"

namespace Layra::Core::Loader {

struct GuestTlsModule {
    uint32_t moduleId = 0;
    uint64_t memorySize = 0;
    uint64_t alignment = 1;
    uint64_t alignmentBias = 0;
    uint64_t staticOffset = 0;
    bool dynamic = false;
    std::vector<uint8_t> initializationImage;
};

struct GuestTlsBlock {
    uint64_t baseAddress = 0;
    uint64_t memorySize = 0;
};

struct GuestTlsSnapshot {
    uint32_t generation = 0;
    uint32_t maximumModuleId = 0;
    uint64_t staticSize = 0;
    std::map<uint32_t, GuestTlsModule> modules;
};

/// Startup-loaded static TLS templates and independent guest-address-space contexts.
/// This implements the AMD64 Variant II layout used by the current SharpEmu reference;
/// it is not evidence that all PS5 TLS ABI details match FreeBSD/Linux.
///
/// Modules registered before the first thread context use the unchanged static
/// Variant II layout. Modules registered afterwards are late/dynamic modules:
/// each context allocates their block lazily from a bounded per-thread arena and
/// publishes it through the guest DTV. No dlopen/retail-loader claim is implied.
class GuestTlsManager {
public:
    static constexpr uint64_t MaximumModuleSize = 16ULL * 1024 * 1024;
    static constexpr uint64_t MaximumAlignment = 1ULL * 1024 * 1024;
    static constexpr uint64_t TlsAddressBase = 0x7FFE00000000ULL;
    static constexpr uint64_t ThreadPrefixSize = 0x20000ULL;
    static constexpr uint64_t DynamicAreaSize = 1ULL * 1024 * 1024;
    static constexpr uint32_t MaximumModuleId = 1024;
    // Synthetic per-thread DTV layout: generation at +0, maximum module id at
    // +8, then one block pointer per module id starting at +16. The TCB word at
    // TP+8 points at this array. This is an emulator-defined layout, not a
    // verified retail PS5/FreeBSD DTV ABI.
    static constexpr uint64_t DtvStorageOffset = 0x80;
    static constexpr uint64_t DtvHeaderSize = 16;
    static constexpr uint64_t DtvStorageSize = DtvStorageOffset + DtvHeaderSize +
        (static_cast<uint64_t>(MaximumModuleId) + 1) * sizeof(uint64_t);

    uint64_t RegisterModule(uint32_t moduleId, const std::vector<uint8_t>& initializationImage,
                            uint64_t memorySize, uint64_t alignment, uint64_t alignmentBias);
    uint64_t StaticSize() const noexcept { return staticSize_; }
    uint64_t MaximumModuleAlignment() const noexcept { return maximumAlignment_; }
    uint32_t Generation() const;
    bool HasDynamicModules() const;
    GuestTlsSnapshot Snapshot() const;
    const std::map<uint32_t, GuestTlsModule>& Modules() const noexcept { return modules_; }

    std::shared_ptr<class GuestTlsContext> CreateThreadContext(
        const std::shared_ptr<Memory::IVirtualMemory>& memory);

    static uint64_t CalculateStaticOffset(uint64_t previousEnd, uint64_t memorySize,
                                          uint64_t alignment, uint64_t alignmentBias);

private:
    mutable std::mutex mutex_;
    std::map<uint32_t, GuestTlsModule> modules_;
    uint64_t staticSize_ = 0;
    uint64_t maximumAlignment_ = 1;
    uint64_t nextContextOffset_ = 0;
    uint32_t generation_ = 0;
    uint64_t contextsCreated_ = 0;
    bool hasDynamicModules_ = false;
};

class GuestTlsContext {
public:
    GuestTlsContext(std::shared_ptr<Memory::IVirtualMemory> memory, uint64_t mappingBase,
                    uint64_t mappingSize, uint64_t threadPointer,
                    GuestTlsManager* manager, uint64_t dynamicArenaBase,
                    uint64_t dynamicArenaSize, std::map<uint32_t, GuestTlsBlock> tlsBlocks);
    ~GuestTlsContext();
    GuestTlsContext(const GuestTlsContext&) = delete;
    GuestTlsContext& operator=(const GuestTlsContext&) = delete;

    uint64_t ThreadPointer() const noexcept { return threadPointer_; }
    uint64_t MappingBase() const noexcept { return mappingBase_; }
    uint64_t MappingSize() const noexcept { return mappingSize_; }
    uint64_t DtvAddress() const noexcept { return dtvAddress_; }
    /// Resolve a TLS variable, lazily materializing a late module block and
    /// refreshing the guest-visible DTV when the manager generation changes.
    /// This is an emulator-internal operation, not a guest TCB/DTV ABI.
    uint64_t ResolveAddress(uint32_t moduleId, uint64_t moduleOffset) const;

private:
    void EnsureDtv() const;
    GuestTlsBlock EnsureBlock(uint32_t moduleId, const GuestTlsModule& module) const;
    bool PublishDtvEntry(uint32_t moduleId, uint64_t blockAddress) const;

    std::shared_ptr<Memory::IVirtualMemory> memory_;
    uint64_t mappingBase_ = 0;
    uint64_t mappingSize_ = 0;
    uint64_t threadPointer_ = 0;
    GuestTlsManager* manager_ = nullptr;
    uint64_t dynamicArenaBase_ = 0;
    uint64_t dynamicArenaSize_ = 0;
    mutable uint64_t dynamicUsed_ = 0;
    mutable uint32_t dtvGeneration_ = UINT32_MAX;
    uint64_t dtvAddress_ = 0;
    mutable std::mutex mutex_;
    mutable std::map<uint32_t, GuestTlsBlock> tlsBlocks_;
};

} // namespace Layra::Core::Loader
