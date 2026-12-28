// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <unordered_map>
#include <optional>
#include "elf_relocation.h"
#include "elf_header.h"
#include "program_header.h"
#include "../memory/virtual_memory_region.h"

namespace Layra::Core::Loader {

/// Describes a dynamic relocation and how its imported symbol was resolved.
enum class ImportResolutionKind {
    GuestModule,
    HleExport,
    HleData,
    UnresolvedHle,
};

struct ImportedSymbolRelocation {
    uint64_t address;
    std::string symbolName;
    uint64_t resolvedAddress = 0;
    ImportResolutionKind resolution = ImportResolutionKind::UnresolvedHle;
    std::string libraryName;
    std::string providerModule;
    uint32_t relocationType = 0;
    uint8_t symbolType = 0;
    uint8_t symbolBinding = 0;
    bool weak = false;
    bool required = false;
    bool zeroFilled = false;
    std::string sceModule;
    std::string sceLibrary;
};

struct GuestExport {
    std::string name;
    uint64_t address = 0;
    uint64_t size = 0;
    uint8_t binding = 0;
    uint8_t type = 0;
    uint32_t tlsModuleId = 0;
    uint64_t tlsOffset = 0;
    uint64_t tlsMemorySize = 0;
    uint64_t tlsStaticOffset = 0;
};

struct GuestTlsSymbol {
    uint32_t moduleId = 0;
    uint64_t symbolOffset = 0;
    uint64_t moduleMemorySize = 0;
    uint64_t staticOffset = 0;
    uint8_t binding = 0;
    std::string providerModule;
};

/// Holds the fully loaded and relocated image of an ELF/SELF executable.
/// This is the primary output of SelfLoader::Load().
/// Ported from SharpEmu.Core.Loader.SelfImage.
class SelfImage {
public:
    SelfImage(
        bool isSelf,
        ElfHeader elfHeader,
        std::vector<ProgramHeader> programHeaders,
        std::vector<Memory::VirtualMemoryRegion> mappedRegions,
        std::unordered_map<uint64_t, std::string> importStubs = {},
        std::unordered_map<std::string, uint64_t> runtimeSymbols = {},
        std::vector<ImportedSymbolRelocation> importedRelocations = {},
        std::vector<uint64_t> preInitializerFunctions = {},
        std::vector<uint64_t> initializerFunctions = {},
        uint64_t initFunctionEntryPoint = 0,
        uint64_t imageBase = 0,
        uint64_t procParamAddress = 0,
        std::string title = {},
        std::string titleId = {},
        std::string version = {},
        uint32_t tlsModuleId = 0,
        uint64_t tlsMemorySize = 0,
        uint64_t tlsStaticOffset = 0,
        std::vector<std::string> neededLibraries = {},
        std::vector<GuestExport> exports = {},
        std::vector<uint64_t> finalizerFunctions = {},
        uint64_t tlsImageAddress = 0,
        uint64_t tlsFileSize = 0,
        uint64_t tlsAlignment = 0,
        std::vector<uint8_t> tlsImage = {},
        bool supportsPs5Pro = false)
        : isSelf_(isSelf)
        , elfHeader_(elfHeader)
        , programHeaders_(std::move(programHeaders))
        , mappedRegions_(std::move(mappedRegions))
        , importStubs_(std::move(importStubs))
        , runtimeSymbols_(std::move(runtimeSymbols))
        , importedRelocations_(std::move(importedRelocations))
        , preInitializerFunctions_(std::move(preInitializerFunctions))
        , initializerFunctions_(std::move(initializerFunctions))
        , initFunctionEntryPoint_(initFunctionEntryPoint)
        , imageBase_(imageBase)
        , procParamAddress_(procParamAddress)
        , title_(std::move(title))
        , titleId_(std::move(titleId))
        , version_(std::move(version))
        , tlsModuleId_(tlsModuleId)
        , tlsMemorySize_(tlsMemorySize)
        , tlsStaticOffset_(tlsStaticOffset)
        , neededLibraries_(std::move(neededLibraries))
        , exports_(std::move(exports))
        , finalizerFunctions_(std::move(finalizerFunctions))
        , tlsImageAddress_(tlsImageAddress)
        , tlsFileSize_(tlsFileSize)
        , tlsAlignment_(tlsAlignment)
        , tlsImage_(std::move(tlsImage))
        , supportsPs5Pro_(supportsPs5Pro)
    {}

    // --- Accessors ---

    bool IsSelf() const { return isSelf_; }
    const ElfHeader& GetElfHeader() const { return elfHeader_; }
    const std::vector<ProgramHeader>& ProgramHeaders() const { return programHeaders_; }
    const std::vector<Memory::VirtualMemoryRegion>& MappedRegions() const { return mappedRegions_; }
    const std::unordered_map<uint64_t, std::string>& ImportStubs() const { return importStubs_; }
    const std::unordered_map<std::string, uint64_t>& RuntimeSymbols() const { return runtimeSymbols_; }
    const std::vector<ImportedSymbolRelocation>& ImportedRelocations() const { return importedRelocations_; }
    const std::vector<uint64_t>& PreInitializerFunctions() const { return preInitializerFunctions_; }
    const std::vector<uint64_t>& InitializerFunctions() const { return initializerFunctions_; }
    uint64_t InitFunctionEntryPoint() const { return initFunctionEntryPoint_; }
    uint64_t ImageBase() const { return imageBase_; }

    /// Effective entry point = ELF e_entry + image base.
    uint64_t EntryPoint() const { return elfHeader_.entryPoint + imageBase_; }

    uint64_t ProcParamAddress() const { return procParamAddress_; }
    const std::string& Title() const { return title_; }
    const std::string& TitleId() const { return titleId_; }
    const std::string& Version() const { return version_; }
    bool SupportsPs5Pro() const { return supportsPs5Pro_; }
    uint32_t TlsModuleId() const { return tlsModuleId_; }
    uint64_t TlsMemorySize() const { return tlsMemorySize_; }

    /// Variant II distance from the thread pointer to this module's static TLS base.
    uint64_t TlsStaticOffset() const { return tlsStaticOffset_; }
    const std::vector<std::string>& NeededLibraries() const { return neededLibraries_; }
    const std::vector<GuestExport>& Exports() const { return exports_; }
    const std::vector<uint64_t>& FinalizerFunctions() const { return finalizerFunctions_; }
    uint64_t TlsImageAddress() const { return tlsImageAddress_; }
    uint64_t TlsFileSize() const { return tlsFileSize_; }
    uint64_t TlsAlignment() const { return tlsAlignment_; }
    const std::vector<uint8_t>& TlsImage() const { return tlsImage_; }

private:
    bool isSelf_;
    ElfHeader elfHeader_;
    std::vector<ProgramHeader> programHeaders_;
    std::vector<Memory::VirtualMemoryRegion> mappedRegions_;
    std::unordered_map<uint64_t, std::string> importStubs_;
    std::unordered_map<std::string, uint64_t> runtimeSymbols_;
    std::vector<ImportedSymbolRelocation> importedRelocations_;
    std::vector<uint64_t> preInitializerFunctions_;
    std::vector<uint64_t> initializerFunctions_;
    uint64_t initFunctionEntryPoint_;
    uint64_t imageBase_;
    uint64_t procParamAddress_;
    std::string title_;
    std::string titleId_;
    std::string version_;
    bool supportsPs5Pro_;
    uint32_t tlsModuleId_;
    uint64_t tlsMemorySize_;
    uint64_t tlsStaticOffset_;
    std::vector<std::string> neededLibraries_;
    std::vector<GuestExport> exports_;
    std::vector<uint64_t> finalizerFunctions_;
    uint64_t tlsImageAddress_;
    uint64_t tlsFileSize_;
    uint64_t tlsAlignment_;
    std::vector<uint8_t> tlsImage_;
};

} // namespace Layra::Core::Loader
