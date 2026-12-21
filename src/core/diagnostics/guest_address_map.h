// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/loader/guest_module.h"
#include "core/loader/program_header.h"
#include "core/memory/virtual_memory_region.h"

namespace Layra::Core::Diagnostics {

enum class GuestRangeKind {
    Image,
    Stack,
    Tls,
    ImportStub,
    HleData,
    SyntheticCode,
    Other,
};

struct GuestDataObject {
    std::string nid;
    uint64_t address = 0;
    uint64_t size = 0;
    bool zeroFilled = false;
};

struct GuestRange {
    uint64_t start = 0;
    uint64_t size = 0;
    uint64_t moduleBase = 0;
    std::string module;
    GuestRangeKind kind = GuestRangeKind::Other;
    Loader::ProgramHeaderFlags protection = Loader::ProgramHeaderFlags::None;
    std::string sourcePath;
};

struct GuestRelocationRef {
    uint64_t slot = 0;
    uint64_t target = 0;
    uint64_t moduleBase = 0;
    std::string module;
    std::string symbol;
    std::string library;
    std::string provider;
    Loader::ImportResolutionKind resolution = Loader::ImportResolutionKind::UnresolvedHle;
    uint32_t relocationType = 0;
    uint8_t symbolType = 0;
    uint8_t symbolBinding = 0;
    bool weak = false;
    bool required = false;
    bool zeroFilled = false;
};

struct GuestAddressDescription {
    bool mapped = false;
    GuestRangeKind kind = GuestRangeKind::Other;
    std::string module;
    uint64_t moduleOffset = 0;
    uint64_t regionStart = 0;
    uint64_t regionSize = 0;
    Loader::ProgramHeaderFlags protection = Loader::ProgramHeaderFlags::None;
    std::string permissions;
    std::vector<GuestRelocationRef> relocationsAt;
    std::vector<GuestRelocationRef> relocationsTargeting;
};

/// Immutable index of guest module ownership, synthetic runtime ranges and
/// dynamic relocations. It is built after the loader has mapped every module
/// and is safe to query from the diagnostic monitor thread.
class GuestAddressMap {
public:
    void Build(const std::vector<Loader::GuestModule>& modules,
               const std::vector<Memory::VirtualMemoryRegion>& regions,
               const std::vector<GuestDataObject>& dataObjects) {
        ranges_.clear();
        relocations_.clear();
        relocationsBySlot_.clear();
        relocationsByTarget_.clear();
        moduleBases_.clear();

        for (const auto& module : modules) {
            if (!module.image) continue;
            moduleBases_[Lower(module.name)] = module.loadBias;
            for (const auto& region : module.image->MappedRegions()) {
                AddRange({region.virtualAddress, region.memorySize, module.loadBias,
                          module.name, GuestRangeKind::Image, region.protection,
                          module.sourcePath.string()});
            }
            for (const auto& [address, nid] : module.image->ImportStubs()) {
                (void)nid;
                AddRange({address, 0x1000, 0, "HLE import stubs",
                          GuestRangeKind::ImportStub,
                          Loader::ProgramHeaderFlags::Read | Loader::ProgramHeaderFlags::Write |
                              Loader::ProgramHeaderFlags::Execute,
                          module.sourcePath.string()});
            }
            for (const auto& import : module.imports) {
                GuestRelocationRef ref;
                ref.slot = import.address;
                ref.target = import.resolvedAddress;
                ref.moduleBase = module.loadBias;
                ref.module = module.name;
                ref.symbol = import.symbolName;
                ref.library = import.libraryName;
                ref.provider = import.providerModule;
                ref.resolution = import.resolution;
                ref.relocationType = import.relocationType;
                ref.symbolType = import.symbolType;
                ref.symbolBinding = import.symbolBinding;
                ref.weak = import.weak;
                ref.required = import.required;
                ref.zeroFilled = import.zeroFilled;
                relocations_.push_back(ref);
                relocationsBySlot_[ref.slot].push_back(ref);
                if (ref.target != 0) relocationsByTarget_[ref.target].push_back(ref);
            }
        }

        for (const auto& object : dataObjects) {
            AddRange({object.address, object.size, 0, "HLE data", GuestRangeKind::HleData,
                      Loader::ProgramHeaderFlags::Read | Loader::ProgramHeaderFlags::Write,
                      object.nid});
        }

        for (const auto& region : regions) {
            if (ContainsRange(region.virtualAddress, region.memorySize)) continue;
            GuestRangeKind kind = GuestRangeKind::Other;
            std::string module;
            if (region.virtualAddress >= 0x7FFFF0000000ULL &&
                region.virtualAddress < 0x800000000000ULL) {
                kind = GuestRangeKind::Stack;
                module = "guest stack";
            } else if (region.virtualAddress >= 0x7FFE00000000ULL &&
                       region.virtualAddress < 0x7FFF00000000ULL) {
                kind = GuestRangeKind::Tls;
                module = "guest TLS";
            } else if (region.virtualAddress >= 0x0000700000000000ULL &&
                       region.virtualAddress < 0x0000701000000000ULL) {
                kind = GuestRangeKind::ImportStub;
                module = "HLE import stubs";
            } else if (region.virtualAddress >= 0x00006FFF00000000ULL &&
                       region.virtualAddress < 0x00006FFF00003000ULL) {
                kind = GuestRangeKind::HleData;
                module = "HLE data";
            } else if (region.virtualAddress >= 0x7FFDC0000000ULL &&
                       region.virtualAddress < 0x7FFDE0000000ULL) {
                kind = GuestRangeKind::SyntheticCode;
                module = "runtime stubs";
            }
            AddRange({region.virtualAddress, region.memorySize, 0, module, kind,
                      region.protection, {}});
        }

        std::sort(ranges_.begin(), ranges_.end(),
            [](const GuestRange& a, const GuestRange& b) { return a.start < b.start; });
    }

    GuestAddressDescription Describe(uint64_t address) const {
        GuestAddressDescription result;
        const GuestRange* found = nullptr;
        for (const auto& range : ranges_) {
            if (address < range.start) break;
            if (range.size == 0 || address - range.start >= range.size) continue;
            found = &range;
        }
        if (!found) return result;
        result.mapped = true;
        result.kind = found->kind;
        result.module = found->module;
        result.regionStart = found->start;
        result.regionSize = found->size;
        result.protection = found->protection;
        result.permissions = Permissions(found->protection);
        if (found->moduleBase != 0 && address >= found->moduleBase) {
            result.moduleOffset = address - found->moduleBase;
        }
        const auto at = relocationsBySlot_.find(address);
        if (at != relocationsBySlot_.end()) result.relocationsAt = at->second;
        const auto target = relocationsByTarget_.find(address);
        if (target != relocationsByTarget_.end()) result.relocationsTargeting = target->second;
        return result;
    }

    std::string Format(uint64_t address) const {
        const auto description = Describe(address);
        std::ostringstream out;
        out << "0x" << std::hex << address;
        if (description.mapped && !description.module.empty()) {
            out << " (" << description.module;
            if (description.moduleOffset != 0) out << "+0x" << std::hex << description.moduleOffset;
            out << ")";
        }
        return out.str();
    }

    std::optional<uint64_t> ResolveModuleOffset(const std::string& module,
                                                uint64_t offset) const {
        const auto found = moduleBases_.find(Lower(module));
        if (found == moduleBases_.end()) return std::nullopt;
        if (offset > UINT64_MAX - found->second) return std::nullopt;
        return found->second + offset;
    }

    std::vector<GuestRange> ExecutableRegions() const {
        std::vector<GuestRange> result;
        for (const auto& range : ranges_) {
            if (range.kind != GuestRangeKind::Image) continue;
            if ((static_cast<uint32_t>(range.protection) &
                 static_cast<uint32_t>(Loader::ProgramHeaderFlags::Execute)) == 0) continue;
            result.push_back(range);
        }
        return result;
    }

    const std::vector<GuestRelocationRef>& Relocations() const { return relocations_; }

    std::vector<GuestRelocationRef> RelocationsTargeting(uint64_t address) const {
        const auto found = relocationsByTarget_.find(address);
        return found == relocationsByTarget_.end() ? std::vector<GuestRelocationRef>{}
                                                   : found->second;
    }

    static std::string Permissions(Loader::ProgramHeaderFlags flags) {
        std::string value;
        const uint32_t raw = static_cast<uint32_t>(flags);
        value += (raw & static_cast<uint32_t>(Loader::ProgramHeaderFlags::Read)) ? 'r' : '-';
        value += (raw & static_cast<uint32_t>(Loader::ProgramHeaderFlags::Write)) ? 'w' : '-';
        value += (raw & static_cast<uint32_t>(Loader::ProgramHeaderFlags::Execute)) ? 'x' : '-';
        return value;
    }

private:
    static std::string Lower(std::string value) {
        std::transform(value.begin(), value.end(), value.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return value;
    }

    bool ContainsRange(uint64_t start, uint64_t size) const {
        if (size == 0) return true;
        for (const auto& range : ranges_) {
            if (range.size == 0 || start < range.start) continue;
            if (start - range.start < range.size && size <= range.size - (start - range.start)) {
                return true;
            }
        }
        return false;
    }

    void AddRange(GuestRange range) {
        if (range.size == 0) return;
        ranges_.push_back(std::move(range));
    }

    std::vector<GuestRange> ranges_;
    std::vector<GuestRelocationRef> relocations_;
    std::unordered_map<uint64_t, std::vector<GuestRelocationRef>> relocationsBySlot_;
    std::unordered_map<uint64_t, std::vector<GuestRelocationRef>> relocationsByTarget_;
    std::unordered_map<std::string, uint64_t> moduleBases_;
};

} // namespace Layra::Core::Diagnostics
