// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <vector>
#include <string>
#include <memory>
#include <span>
#include <unordered_map>
#include <optional>
#include "self_image.h"
#include "self_header.h"
#include "elf_relocation.h"
#include "param_loader.h"
#include "../memory/virtual_memory.h"
#include "../../hle/module_manager.h"
#include "../../hle/hle_data_symbols.h"
#include "../../hle/filesystem.h"

namespace Layra::Core::Loader {

/// The main loader for ELF and fSELF executables.
/// Ported from SharpEmu.Core.Loader.SelfLoader.
class SelfLoader {
public:
    explicit SelfLoader(HLE::HleDataSymbols* dataSymbols = nullptr)
        : dataSymbols_(dataSymbols) {}

    void SetHleDataSymbols(HLE::HleDataSymbols* dataSymbols) {
        dataSymbols_ = dataSymbols;
    }

    /// Bounded, read-only relocation-target diagnostic. The range is relative
    /// to the named module's load bias and is resolved when that module is
    /// relocated. An empty module keeps the environment-variable fallback.
    void SetRelocationWatch(std::string module, uint64_t offset, uint64_t size) {
        relocationWatchModule_ = std::move(module);
        relocationWatchOffset_ = offset;
        relocationWatchSize_ = size;
    }

    /// Load an image into the given virtual memory space.
    std::shared_ptr<SelfImage> Load(
        const std::span<const uint8_t>& imageData,
        Memory::IVirtualMemory& virtualMemory,
        HLE::ModuleManager& moduleManager,
        const HLE::IFileSystem* fs = nullptr,
        const std::string& mountRoot = "");

    /// Load an additional module (e.g. prx) into the existing virtual memory space.
    std::shared_ptr<SelfImage> LoadAdditional(
        const std::span<const uint8_t>& imageData,
        Memory::IVirtualMemory& virtualMemory,
        HLE::ModuleManager& moduleManager,
        const HLE::IFileSystem* fs = nullptr,
        const std::string& mountRoot = "",
        const std::unordered_map<std::string, uint64_t>& guestSymbols = {},
        const std::unordered_map<std::string, std::string>& guestSymbolProviders = {},
        const std::string& moduleName = "",
        const std::unordered_map<std::string, GuestTlsSymbol>& guestTlsSymbols = {});

    /// Load the process main image after its dependencies have been mapped.
    std::shared_ptr<SelfImage> LoadMainIntoExisting(
        const std::span<const uint8_t>& imageData,
        Memory::IVirtualMemory& virtualMemory,
        HLE::ModuleManager& moduleManager,
        const HLE::IFileSystem* fs,
        const std::string& mountRoot,
        const std::unordered_map<std::string, uint64_t>& guestSymbols,
        const std::unordered_map<std::string, std::string>& guestSymbolProviders,
        const std::string& moduleName,
        const std::unordered_map<std::string, GuestTlsSymbol>& guestTlsSymbols = {});

    /// Read only the supported DT_NEEDED and observed SCE needed-module names.
    /// This preflight runs before any dependency is mapped.
    std::vector<std::string> DiscoverNeededLibraries(
        const std::span<const uint8_t>& imageData);
    void BeginProcessLoad(Memory::IVirtualMemory& virtualMemory);

    /// Reserves the main image's virtual-address range before dependencies are
    /// mapped. Large PS5 main images extend past the module search start; without
    /// this reservation a dependency can be placed where the main image will
    /// later overwrite its code.
    void ReserveMainImage(const std::span<const uint8_t>& imageData,
                          Memory::IVirtualMemory& virtualMemory);

    /// Releases the reservation made by ReserveMainImage so the main image can
    /// be mapped into that range.
    void ReleaseMainImage(Memory::IVirtualMemory& virtualMemory);

private:
    struct LoadContext {
        bool isSelf;
        uint64_t elfOffset;
        uint64_t selfFileSize;
        std::vector<SelfSegment> segments;
    };

    struct DynamicInfo {
        uint64_t strTabOffset = 0;
        uint64_t strTabSize = 0;
        uint64_t symTabOffset = 0;
        uint64_t symTabSize = 0;
        uint64_t symEntrySize = sizeof(Elf64Sym);
        uint64_t hashOffset = 0;
        uint64_t relaOffset = 0;
        uint64_t relaSize = 0;
        uint64_t relaEntrySize = sizeof(Elf64Rela);
        uint64_t jmpRelOffset = 0;
        uint64_t jmpRelSize = 0;
        uint64_t pltRelType = 7; // DT_RELA
        uint64_t pltGotOffset = 0;
        uint64_t initFunction = 0;
        uint64_t preInitArray = 0;
        uint64_t preInitArraySize = 0;
        uint64_t initArray = 0;
        uint64_t initArraySize = 0;
        uint64_t finiFunction = 0;
        uint64_t finiArray = 0;
        uint64_t finiArraySize = 0;
        std::vector<uint64_t> neededStringOffsets;
        bool hasImportMetadata = false;
    };

    struct ModuleTlsInfo {
        uint64_t imageAddress = 0;
        uint64_t fileSize = 0;
        uint64_t memorySize = 0;
        uint64_t alignment = 0;
        uint64_t staticOffset = 0;
        uint64_t alignmentBias = 0;
    };

    std::shared_ptr<SelfImage> LoadCore(
        const std::span<const uint8_t>& imageData,
        Memory::IVirtualMemory& virtualMemory,
        HLE::ModuleManager& moduleManager,
        const HLE::IFileSystem* fs,
        const std::string& mountRoot,
        bool clearVirtualMemory,
        bool readParamJson,
        bool isMainImage,
        const std::unordered_map<std::string, uint64_t>& guestSymbols,
        const std::unordered_map<std::string, std::string>& guestSymbolProviders,
        const std::unordered_map<std::string, GuestTlsSymbol>& guestTlsSymbols,
        const std::string& moduleName);

    std::optional<ParamInfo> TryLoadParamJson(
        const HLE::IFileSystem* fs,
        const std::string& mountRoot);

    LoadContext ParseLayout(const std::span<const uint8_t>& imageData);

    void ValidateElfHeader(const ElfHeader& header);

    std::vector<ProgramHeader> ParseProgramHeaders(
        const std::span<const uint8_t>& imageData,
        const LoadContext& loadContext,
        const ElfHeader& elfHeader);

    uint64_t CalculateTotalImageSize(const std::vector<ProgramHeader>& programHeaders);

    uint64_t DetermineRequestedImageBase(
        Memory::IVirtualMemory& virtualMemory,
        uint64_t totalImageSize,
        bool isNextGen,
        bool clearVirtualMemory);

    DynamicInfo ReadDynamicInfo(
        const std::vector<ProgramHeader>& programHeaders,
        Memory::IVirtualMemory& virtualMemory,
        uint64_t imageBase);

    void MapLoadSegments(
        const std::span<const uint8_t>& imageData,
        const LoadContext& loadContext,
        const std::vector<ProgramHeader>& programHeaders,
        Memory::IVirtualMemory& virtualMemory,
        uint64_t imageBase);

    uint64_t ResolvePhysicalSegmentOffset(
        size_t imageLength,
        const LoadContext& loadContext,
        const ProgramHeader& header,
        int headerIndex);

    uint64_t ResolveProcParamAddress(
        const std::vector<ProgramHeader>& programHeaders,
        uint64_t imageBase);

    ModuleTlsInfo InspectModuleTls(const std::vector<ProgramHeader>& programHeaders);

    std::vector<std::string> ReadNeededLibraries(
        const std::vector<ProgramHeader>& programHeaders,
        Memory::IVirtualMemory& virtualMemory,
        uint64_t imageBase);

    std::unordered_map<uint64_t, std::string> ResolveAndPatchImportStubs(
        const std::vector<ProgramHeader>& programHeaders,
        Memory::IVirtualMemory& virtualMemory,
        uint64_t imageBase,
        HLE::ModuleManager& moduleManager,
        uint32_t tlsModuleId,
        uint64_t tlsStaticOffset,
        uint64_t tlsMemorySize,
        std::vector<ImportedSymbolRelocation>& importedRelocations,
        const std::unordered_map<std::string, uint64_t>& guestSymbols,
        const std::unordered_map<std::string, std::string>& guestSymbolProviders,
        const std::unordered_map<std::string, GuestTlsSymbol>& guestTlsSymbols,
        const std::string& moduleName);

    void RegisterRuntimeSymbolsAndHooks(
        const std::span<const uint8_t>& imageData,
        const LoadContext& loadContext,
        const std::vector<ProgramHeader>& programHeaders,
        const ElfHeader& elfHeader,
        Memory::IVirtualMemory& virtualMemory,
        uint64_t imageBase,
        const std::unordered_map<uint64_t, std::string>& importStubs,
        std::unordered_map<std::string, uint64_t>& runtimeSymbols,
        std::vector<GuestExport>& exports,
        uint32_t tlsModuleId,
        uint64_t tlsMemorySize,
        uint64_t tlsStaticOffset);

    void CollectInitializerFunctions(
        const std::vector<ProgramHeader>& programHeaders,
        Memory::IVirtualMemory& virtualMemory,
        uint64_t imageBase,
        bool isMainImage,
        uint64_t& initFunctionEntryPoint,
        std::vector<uint64_t>& preInitializerFunctions,
        std::vector<uint64_t>& initializerFunctions,
        std::vector<uint64_t>& finalizerFunctions);

    void EnsureRange(size_t imageLength, uint64_t offset, uint64_t length);

    template<typename T>
    T ReadUnmanaged(const std::span<const uint8_t>& data, uint64_t offset) {
        EnsureRange(data.size(), offset, sizeof(T));
        T value;
        std::memcpy(&value, data.data() + offset, sizeof(T));
        return value;
    }

    uint32_t nextTlsModuleId_ = 1;
    uint64_t nextTlsStaticSize_ = 0;
    uint64_t nextImportStubAddress_ = 0x0000700000000000ULL;
    HLE::HleDataSymbols* dataSymbols_ = nullptr;
    uint64_t reservedMainBase_ = 0;
    uint64_t reservedMainSize_ = 0;
    std::string relocationWatchModule_;
    uint64_t relocationWatchOffset_ = 0;
    uint64_t relocationWatchSize_ = 0;
};

} // namespace Layra::Core::Loader
