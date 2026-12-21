// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "guest_tls.h"

#include <algorithm>
#include <limits>
#include <string>
#include <stdexcept>

namespace Layra::Core::Loader {
namespace {
constexpr uint64_t kPageSize = 0x1000;
constexpr uint64_t kAllocationGranularity = 0x10000;

uint64_t AlignUp(uint64_t value, uint64_t alignment) {
    if (alignment == 0 || (alignment & (alignment - 1)) != 0)
        throw std::invalid_argument("TLS alignment must be a nonzero power of two.");
    if (value > std::numeric_limits<uint64_t>::max() - (alignment - 1))
        throw std::overflow_error("TLS layout arithmetic overflowed.");
    return (value + alignment - 1) & ~(alignment - 1);
}

bool WriteWord(Memory::IVirtualMemory& memory, uint64_t address, uint64_t value) {
    return memory.TryWrite(address, reinterpret_cast<const uint8_t*>(&value), sizeof(value));
}
}

uint64_t GuestTlsManager::CalculateStaticOffset(uint64_t previousEnd, uint64_t memorySize,
                                                uint64_t alignment, uint64_t alignmentBias) {
    alignment = (std::max)(alignment, uint64_t{1});
    if ((alignment & (alignment - 1)) != 0)
        throw std::invalid_argument("PT_TLS alignment is not a power of two.");
    if (alignmentBias >= alignment)
        throw std::invalid_argument("PT_TLS alignment bias is outside its alignment.");
    if (memorySize > std::numeric_limits<uint64_t>::max() - previousEnd)
        throw std::overflow_error("TLS module layout size overflowed.");
    const uint64_t end = previousEnd + memorySize;
    const uint64_t residue = (alignment - alignmentBias) & (alignment - 1);
    const uint64_t alignedBase = end & ~(alignment - 1);
    if (alignedBase > std::numeric_limits<uint64_t>::max() - residue)
        throw std::overflow_error("TLS module alignment overflowed.");
    uint64_t offset = alignedBase + residue;
    if (offset < end) {
        if (offset > std::numeric_limits<uint64_t>::max() - alignment)
            throw std::overflow_error("TLS module alignment overflowed.");
        offset += alignment;
    }
    return offset;
}

uint64_t GuestTlsManager::RegisterModule(uint32_t moduleId,
                                         const std::vector<uint8_t>& initializationImage,
                                         uint64_t memorySize, uint64_t alignment,
                                         uint64_t alignmentBias) {
    if (moduleId == 0) throw std::invalid_argument("TLS module identifier zero is reserved.");
    if (moduleId > MaximumModuleId)
        throw std::invalid_argument("TLS module identifier exceeds the supported DTV capacity.");
    alignment = (std::max)(alignment, uint64_t{1});
    if (memorySize > MaximumModuleSize || initializationImage.size() > memorySize)
        throw std::invalid_argument("PT_TLS file image must fit its supported memory size.");
    if (alignment > MaximumAlignment || (alignment & (alignment - 1)) != 0)
        throw std::invalid_argument("PT_TLS alignment is malformed or exceeds the supported limit.");
    if (alignmentBias >= alignment)
        throw std::invalid_argument("PT_TLS alignment bias is malformed.");

    std::lock_guard<std::mutex> lock(mutex_);
    auto existing = modules_.find(moduleId);
    if (existing != modules_.end()) {
        const auto& item = existing->second;
        if (item.memorySize != memorySize || item.alignment != alignment ||
            item.alignmentBias != alignmentBias || item.initializationImage != initializationImage)
            throw std::invalid_argument("TLS module ID was registered with conflicting metadata.");
        return item.staticOffset;
    }

    const bool late = contextsCreated_ != 0;
    uint64_t offset = 0;
    if (!late) {
        offset = CalculateStaticOffset(staticSize_, memorySize, alignment, alignmentBias);
        if (offset > ThreadPrefixSize)
            throw std::invalid_argument("Startup static TLS exceeds the reserved per-thread TLS prefix.");
    }
    GuestTlsModule module{moduleId, memorySize, alignment, alignmentBias, offset, late,
                          initializationImage};
    modules_.emplace(moduleId, std::move(module));
    if (!late) {
        staticSize_ = offset;
    } else {
        hasDynamicModules_ = true;
    }
    maximumAlignment_ = (std::max)(maximumAlignment_, alignment);
    ++generation_;
    if (generation_ == 0) ++generation_;
    return offset;
}

uint32_t GuestTlsManager::Generation() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return generation_;
}

bool GuestTlsManager::HasDynamicModules() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return hasDynamicModules_;
}

GuestTlsSnapshot GuestTlsManager::Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    GuestTlsSnapshot snapshot;
    snapshot.generation = generation_;
    snapshot.staticSize = staticSize_;
    snapshot.modules = modules_;
    if (!modules_.empty()) snapshot.maximumModuleId = modules_.rbegin()->first;
    return snapshot;
}

std::shared_ptr<GuestTlsContext> GuestTlsManager::CreateThreadContext(
    const std::shared_ptr<Memory::IVirtualMemory>& memory) {
    if (!memory) throw std::invalid_argument("Guest TLS requires a live guest memory object.");
    GuestTlsSnapshot snapshot;
    uint64_t stride = 0;
    uint64_t mappingBase = 0;
    uint64_t mappingSize = 0;
    uint64_t threadSpan = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot.generation = generation_;
        snapshot.staticSize = staticSize_;
        snapshot.modules = modules_;
        if (!modules_.empty()) snapshot.maximumModuleId = modules_.rbegin()->first;

        // Reserve the synthetic DTV array above TP before the dynamic arena;
        // otherwise a late module block could overwrite the DTV.
        threadSpan = AlignUp((std::max)((std::max)(staticSize_, kPageSize),
                                        GuestTlsManager::DtvStorageSize), kPageSize);
        mappingSize = ThreadPrefixSize + threadSpan + DynamicAreaSize;
        stride = AlignUp(mappingSize, (std::max)(kAllocationGranularity, maximumAlignment_));
        if (nextContextOffset_ > std::numeric_limits<uint64_t>::max() - TlsAddressBase ||
            TlsAddressBase + nextContextOffset_ > std::numeric_limits<uint64_t>::max() - stride)
            throw std::overflow_error("Guest TLS address-space allocator overflowed.");
        mappingBase = TlsAddressBase + nextContextOffset_;
        nextContextOffset_ += stride;
    }

    const uint64_t threadPointer = mappingBase + ThreadPrefixSize;
    const uint64_t dynamicArenaBase = mappingBase + ThreadPrefixSize + threadSpan;
    memory->Map(mappingBase, mappingSize, 0, nullptr, 0,
        ProgramHeaderFlags::Read | ProgramHeaderFlags::Write);
    std::map<uint32_t, GuestTlsBlock> tlsBlocks;
    try {
        for (const auto& [id, module] : snapshot.modules) {
            if (module.dynamic) continue;
            const uint64_t blockAddress = threadPointer - module.staticOffset;
            tlsBlocks.emplace(id, GuestTlsBlock{blockAddress, module.memorySize});
            if (!module.initializationImage.empty() &&
                !memory->TryWrite(blockAddress, module.initializationImage.data(), module.initializationImage.size()))
                throw std::runtime_error("Could not copy PT_TLS initialization bytes into guest memory.");
        }

        // Compatibility TCB seed also used by SharpEmu. The precise PS5 TCB
        // offsets and magic are not independently verified in this project.
        if (!WriteWord(*memory, threadPointer, threadPointer) ||
            !WriteWord(*memory, threadPointer + 0x10, threadPointer) ||
            !WriteWord(*memory, threadPointer + 0x28, 0xC0DEC0DECAFEBA00ULL) ||
            !WriteWord(*memory, threadPointer + 0x800, 0xC0DEC0DECAFEBA00ULL) ||
            !WriteWord(*memory, threadPointer + 0x810, 0xC0DEC0DECAFEBA00ULL) ||
            !WriteWord(*memory, threadPointer + 0x60, threadPointer))
            throw std::runtime_error("Could not initialize the guest TLS control block.");
    } catch (...) {
        memory->Unmap(mappingBase, mappingSize);
        throw;
    }

    auto context = std::make_shared<GuestTlsContext>(
        memory, mappingBase, mappingSize, threadPointer, this, dynamicArenaBase,
        DynamicAreaSize, std::move(tlsBlocks));
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++contextsCreated_;
    }
    return context;
}

GuestTlsContext::GuestTlsContext(std::shared_ptr<Memory::IVirtualMemory> memory,
                                 uint64_t mappingBase, uint64_t mappingSize,
                                 uint64_t threadPointer, GuestTlsManager* manager,
                                 uint64_t dynamicArenaBase, uint64_t dynamicArenaSize,
                                 std::map<uint32_t, GuestTlsBlock> tlsBlocks)
    : memory_(std::move(memory)), mappingBase_(mappingBase), mappingSize_(mappingSize),
      threadPointer_(threadPointer), manager_(manager),
      dynamicArenaBase_(dynamicArenaBase), dynamicArenaSize_(dynamicArenaSize),
      dtvAddress_(threadPointer + GuestTlsManager::DtvStorageOffset),
      tlsBlocks_(std::move(tlsBlocks)) {
    EnsureDtv();
}

void GuestTlsContext::EnsureDtv() const {
    if (!manager_) return;
    GuestTlsSnapshot snapshot = manager_->Snapshot();
    std::lock_guard<std::mutex> lock(mutex_);
    if (dtvGeneration_ == snapshot.generation) return;
    const uint64_t header = dtvAddress_;
    if (header > std::numeric_limits<uint64_t>::max() - GuestTlsManager::DtvHeaderSize)
        throw std::overflow_error("Guest DTV address overflowed.");
    if (!WriteWord(*memory_, header, snapshot.generation) ||
        !WriteWord(*memory_, header + 8, snapshot.maximumModuleId))
        throw std::runtime_error("Could not write the guest DTV header.");
    for (const auto& [id, module] : snapshot.modules) {
        auto block = tlsBlocks_.find(id);
        const uint64_t blockAddress = block == tlsBlocks_.end() ? 0 : block->second.baseAddress;
        const uint64_t entry = header + GuestTlsManager::DtvHeaderSize +
            static_cast<uint64_t>(id) * sizeof(uint64_t);
        if (entry < header || entry > header + GuestTlsManager::DtvHeaderSize +
                static_cast<uint64_t>(GuestTlsManager::MaximumModuleId) * sizeof(uint64_t))
            throw std::overflow_error("Guest DTV entry address overflowed.");
        if (!WriteWord(*memory_, entry, blockAddress))
            throw std::runtime_error("Could not publish a guest DTV block pointer.");
    }
    if (!WriteWord(*memory_, threadPointer_ + 8, dtvAddress_))
        throw std::runtime_error("Could not install the guest DTV pointer at TP+8.");
    dtvGeneration_ = snapshot.generation;
}

bool GuestTlsContext::PublishDtvEntry(uint32_t moduleId, uint64_t blockAddress) const {
    if (!manager_ || moduleId > GuestTlsManager::MaximumModuleId) return false;
    const uint64_t entry = dtvAddress_ + GuestTlsManager::DtvHeaderSize +
        static_cast<uint64_t>(moduleId) * sizeof(uint64_t);
    return WriteWord(*memory_, entry, blockAddress);
}

GuestTlsBlock GuestTlsContext::EnsureBlock(uint32_t moduleId, const GuestTlsModule& module) const {
    auto found = tlsBlocks_.find(moduleId);
    if (found != tlsBlocks_.end()) return found->second;
    if (!module.dynamic)
        throw std::runtime_error("Static TLS module is missing from this thread context.");
    const uint64_t alignedBase = AlignUp(dynamicArenaBase_ + dynamicUsed_,
                                         (std::max)(module.alignment, uint64_t{1}));
    if (alignedBase < dynamicArenaBase_ || module.memorySize > dynamicArenaSize_ ||
        alignedBase - dynamicArenaBase_ > dynamicArenaSize_ - module.memorySize)
        throw std::runtime_error("Per-thread dynamic TLS area is exhausted.");
    if (!module.initializationImage.empty() &&
        !memory_->TryWrite(alignedBase, module.initializationImage.data(),
                           module.initializationImage.size()))
        throw std::runtime_error("Could not copy late TLS initialization bytes into guest memory.");
    GuestTlsBlock block{alignedBase, module.memorySize};
    dynamicUsed_ = alignedBase - dynamicArenaBase_ + module.memorySize;
    tlsBlocks_.emplace(moduleId, block);
    return block;
}

uint64_t GuestTlsContext::ResolveAddress(uint32_t moduleId, uint64_t moduleOffset) const {
    if (moduleId == 0 || moduleId > GuestTlsManager::MaximumModuleId)
        throw std::invalid_argument("TLS module ID is outside the supported DTV range.");
    EnsureDtv();
    GuestTlsSnapshot snapshot = manager_ ? manager_->Snapshot() : GuestTlsSnapshot{};
    const auto module = snapshot.modules.find(moduleId);
    if (module == snapshot.modules.end())
        throw std::invalid_argument("TLS module ID " + std::to_string(moduleId) +
                                    " is not registered in this context.");
    if (moduleOffset >= module->second.memorySize)
        throw std::out_of_range("TLS module-relative offset exceeds the registered module block.");

    std::lock_guard<std::mutex> lock(mutex_);
    GuestTlsBlock block = EnsureBlock(moduleId, module->second);
    if (!PublishDtvEntry(moduleId, block.baseAddress))
        throw std::runtime_error("Could not publish a lazily allocated TLS block pointer.");
    if (moduleOffset > std::numeric_limits<uint64_t>::max() - block.baseAddress)
        throw std::overflow_error("TLS module-relative address overflowed.");
    const uint64_t address = block.baseAddress + moduleOffset;
    if (address < mappingBase_ || address >= mappingBase_ + mappingSize_)
        throw std::runtime_error("Resolved TLS address lies outside its logical thread mapping.");
    uint8_t probe = 0;
    if (!memory_ || !memory_->TryRead(address, &probe, sizeof(probe)))
        throw std::runtime_error("Resolved TLS address is not backed by guest memory.");
    return address;
}

GuestTlsContext::~GuestTlsContext() {
    if (memory_ && mappingSize_ != 0) memory_->Unmap(mappingBase_, mappingSize_);
}

} // namespace Layra::Core::Loader
