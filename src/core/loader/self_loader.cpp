// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "self_loader.h"
#include "guest_tls.h"
#include "self_header.h"
#include "elf_relocation.h"
#include "param_loader.h"
#include "../../logging/log.h"
#include <stdexcept>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <unordered_set>

namespace Layra::Core::Loader {

namespace {
std::string HexValue(uint64_t value) {
    char buffer[32]{};
    std::snprintf(buffer, sizeof(buffer), "0x%llx",
        static_cast<unsigned long long>(value));
    return buffer;
}
} // namespace

// Constants
constexpr uint64_t kPs5MainImageBase = 0x0000000800000000ULL;
constexpr uint64_t kPs4MainImageBase = 0x0000000000400000ULL;
constexpr uint64_t kPs5ModuleSearchStart = 0x0000000804000000ULL;
constexpr uint64_t kPs5ModuleSearchEnd = 0x0000000900000000ULL;
constexpr uint64_t kPs4ModuleSearchStart = 0x0000000804000000ULL; // placeholder
constexpr uint64_t kPs4ModuleSearchEnd = 0x0000000900000000ULL;   // placeholder
constexpr uint64_t kModulePlacementStep = 0x00200000ULL;

constexpr uint64_t kImportStubBaseAddress = 0x0000700000000000ULL;
constexpr uint64_t kImportStubAddressStride = 0x0000000001000000ULL;
constexpr uint64_t kImportStubSlotSize = 0x10;

std::shared_ptr<SelfImage> SelfLoader::Load(
    const std::span<const uint8_t>& imageData,
    Memory::IVirtualMemory& virtualMemory,
    HLE::ModuleManager& moduleManager,
    const HLE::IFileSystem* fs,
    const std::string& mountRoot)
{
    return LoadCore(imageData, virtualMemory, moduleManager, fs, mountRoot, true, true, true, {}, {}, {}, "");
}

std::shared_ptr<SelfImage> SelfLoader::LoadAdditional(
    const std::span<const uint8_t>& imageData,
    Memory::IVirtualMemory& virtualMemory,
    HLE::ModuleManager& moduleManager,
    const HLE::IFileSystem* fs,
    const std::string& mountRoot,
    const std::unordered_map<std::string, uint64_t>& guestSymbols,
    const std::unordered_map<std::string, std::string>& guestSymbolProviders,
    const std::string& moduleName,
    const std::unordered_map<std::string, GuestTlsSymbol>& guestTlsSymbols)
{
    return LoadCore(imageData, virtualMemory, moduleManager, fs, mountRoot, false, false, false,
        guestSymbols, guestSymbolProviders, guestTlsSymbols, moduleName);
}

std::shared_ptr<SelfImage> SelfLoader::LoadMainIntoExisting(
    const std::span<const uint8_t>& imageData,
    Memory::IVirtualMemory& virtualMemory,
    HLE::ModuleManager& moduleManager,
    const HLE::IFileSystem* fs,
    const std::string& mountRoot,
    const std::unordered_map<std::string, uint64_t>& guestSymbols,
    const std::unordered_map<std::string, std::string>& guestSymbolProviders,
    const std::string& moduleName,
    const std::unordered_map<std::string, GuestTlsSymbol>& guestTlsSymbols)
{
    return LoadCore(imageData, virtualMemory, moduleManager, fs, mountRoot, false, true, true,
        guestSymbols, guestSymbolProviders, guestTlsSymbols, moduleName);
}

std::vector<std::string> SelfLoader::DiscoverNeededLibraries(
    const std::span<const uint8_t>& imageData)
{
    if (imageData.empty()) throw std::invalid_argument("Input image is empty while discovering dependencies.");
    const auto loadContext = ParseLayout(imageData);
    const auto elfHeader = ReadUnmanaged<ElfHeader>(imageData, loadContext.elfOffset);
    ValidateElfHeader(elfHeader);
    const auto headers = ParseProgramHeaders(imageData, loadContext, elfHeader);
    const ProgramHeader* dynamic = nullptr;
    for (const auto& header : headers) {
        if (header.HeaderType() == ProgramHeaderType::Dynamic) { dynamic = &header; break; }
    }
    if (!dynamic || dynamic->memorySize == 0) return {};

    auto fileOffsetForVirtual = [&](uint64_t address, uint64_t size) -> uint64_t {
        for (size_t index = 0; index < headers.size(); ++index) {
            const auto& load = headers[index];
            if (load.HeaderType() != ProgramHeaderType::Load || address < load.virtualAddress ||
                load.fileSize > UINT64_MAX - load.virtualAddress) continue;
            const uint64_t delta = address - load.virtualAddress;
            if (delta > load.fileSize || size > load.fileSize - delta) continue;
            const uint64_t segmentOffset = ResolvePhysicalSegmentOffset(
                imageData.size(), loadContext, load, static_cast<int>(index));
            if (segmentOffset > UINT64_MAX - delta) throw std::overflow_error("Dependency metadata file offset overflows.");
            const uint64_t result = segmentOffset + delta;
            EnsureRange(imageData.size(), result, size);
            return result;
        }
        throw std::invalid_argument("Dependency metadata is not backed by file data in a PT_LOAD segment.");
    };

    if (dynamic->memorySize > 16ULL * 1024ULL * 1024ULL || dynamic->memorySize % sizeof(ElfDynamicEntry) != 0) {
        throw std::invalid_argument("PT_DYNAMIC size is invalid for dependency discovery.");
    }
    const uint64_t dynamicOffset = fileOffsetForVirtual(dynamic->virtualAddress, dynamic->memorySize);
    uint64_t stringTableAddress = 0;
    uint64_t stringTableSize = 0;
    std::vector<uint64_t> nameOffsets;
    bool terminated = false;
    for (uint64_t offset = 0; offset < dynamic->memorySize; offset += sizeof(ElfDynamicEntry)) {
        const auto entry = ReadUnmanaged<ElfDynamicEntry>(imageData, dynamicOffset + offset);
        if (entry.tag == DT_NULL_TAG) { terminated = true; break; }
        if (entry.tag == DT_STRTAB_TAG || entry.tag == DT_SCE_STRTAB_TAG) stringTableAddress = entry.val;
        else if (entry.tag == DT_STRSZ_TAG || entry.tag == DT_SCE_STRSZ_TAG) stringTableSize = entry.val;
        else if (entry.tag == DT_NEEDED_TAG) nameOffsets.push_back(entry.val);
        else if (IsSceNeededModuleTag(entry.tag)) {
            // Module id/version live in the high 32 bits; only the low half is
            // a DT_STRTAB offset. Comparing the packed value with DT_STRSZ was
            // rejecting valid PS5 dependencies.
            nameOffsets.push_back(SceNeededModuleNameOffset(entry.val));
        }
    }
    if (!terminated) throw std::invalid_argument("PT_DYNAMIC is missing DT_NULL during dependency discovery.");
    if (nameOffsets.empty()) return {};
    if (!stringTableAddress || !stringTableSize || stringTableSize > 64ULL * 1024ULL * 1024ULL) {
        throw std::invalid_argument("Dependency names require a bounded DT_STRTAB.");
    }
    const uint64_t stringTableOffset = fileOffsetForVirtual(stringTableAddress, stringTableSize);
    std::vector<std::string> names;
    std::unordered_set<std::string> seen;
    for (const auto nameOffset : nameOffsets) {
        if (nameOffset >= stringTableSize) throw std::invalid_argument("Dependency name offset exceeds DT_STRTAB.");
        std::string name;
        bool foundTerminator = false;
        for (uint64_t index = nameOffset; index < stringTableSize && name.size() < 4096; ++index) {
            const char character = static_cast<char>(imageData[static_cast<size_t>(stringTableOffset + index)]);
            if (character == '\0') { foundTerminator = true; break; }
            name.push_back(character);
        }
        if (!foundTerminator || name.empty()) throw std::invalid_argument("Dependency name is empty or unterminated.");
        if (seen.insert(name).second) names.push_back(std::move(name));
    }
    return names;
}

std::shared_ptr<SelfImage> SelfLoader::LoadCore(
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
    const std::string& moduleName)
{
    if (imageData.empty()) {
        throw std::invalid_argument("Input image is empty.");
    }

    std::optional<ParamInfo> paramInfo;
    if (readParamJson) {
        paramInfo = TryLoadParamJson(fs, mountRoot);
    }

    if (clearVirtualMemory) {
        BeginProcessLoad(virtualMemory);
        // GuestTlsTemplate.Reset() equivalent would go here
    }

    auto loadContext = ParseLayout(imageData);
    auto elfHeader = ReadUnmanaged<ElfHeader>(imageData, loadContext.elfOffset);
    ValidateElfHeader(elfHeader);

    auto programHeaders = ParseProgramHeaders(imageData, loadContext, elfHeader);

    bool hasTlsSegment = false;
    for (const auto& ph : programHeaders) {
        if (ph.HeaderType() == ProgramHeaderType::Tls && ph.memorySize != 0) {
            hasTlsSegment = true;
            break;
        }
    }

    uint32_t tlsModuleId = hasTlsSegment ? (nextTlsModuleId_ == 0 ? 1 : nextTlsModuleId_) : 0;

    LOG_INFO("LOADER", "TLS load_start clear=" + std::to_string(clearVirtualMemory) +
                       " next=" + std::to_string(nextTlsModuleId_) +
                       " assigned=" + std::to_string(tlsModuleId) +
                       " has_pt_tls=" + std::to_string(hasTlsSegment));

    uint64_t totalImageSize = CalculateTotalImageSize(programHeaders);
    if (totalImageSize == 0) {
        throw std::invalid_argument("ELF contains no non-empty loadable segments.");
    }
    LOG_INFO("LOADER", "Mapping image size=0x" + std::to_string(totalImageSize));
    bool isNextGen = elfHeader.AbiVersion() == 2;
    uint64_t imageBase = DetermineRequestedImageBase(virtualMemory, totalImageSize, isNextGen,
        clearVirtualMemory || isMainImage);

    if (elfHeader.entryPoint > UINT64_MAX - imageBase) {
        throw std::overflow_error("ELF entry point overflows the selected image base.");
    }
    const uint64_t entryPoint = imageBase + elfHeader.entryPoint;
    bool entryIsExecutable = false;
    for (const auto& header : programHeaders) {
        if (header.HeaderType() != ProgramHeaderType::Load ||
            (header.flags & static_cast<uint32_t>(ProgramHeaderFlags::Execute)) == 0 ||
            header.memorySize > UINT64_MAX - header.virtualAddress) {
            continue;
        }
        if (elfHeader.entryPoint >= header.virtualAddress &&
            elfHeader.entryPoint < header.virtualAddress + header.memorySize) {
            entryIsExecutable = true;
            break;
        }
    }
    if (!entryIsExecutable) {
        throw std::invalid_argument("ELF entry point is outside executable loadable memory.");
    }

    MapLoadSegments(imageData, loadContext, programHeaders, virtualMemory, imageBase);
    LOG_INFO("LOADER", "Image segments mapped.");

    ModuleTlsInfo tlsInfo = InspectModuleTls(programHeaders);
    if (tlsModuleId != 0) {
        tlsInfo.staticOffset = GuestTlsManager::CalculateStaticOffset(
            nextTlsStaticSize_, tlsInfo.memorySize, tlsInfo.alignment, tlsInfo.alignmentBias);
        if (tlsInfo.staticOffset > GuestTlsManager::ThreadPrefixSize) {
            throw std::invalid_argument("Startup PT_TLS layout exceeds the supported thread-prefix reservation.");
        }
        nextTlsStaticSize_ = tlsInfo.staticOffset;
    }
    if (tlsInfo.fileSize != 0) {
        if (tlsInfo.imageAddress > UINT64_MAX - imageBase) {
            throw std::overflow_error("PT_TLS initialization image address overflows the load bias.");
        }
        tlsInfo.imageAddress += imageBase;
    }
    LOG_INFO("LOADER", "TLS template registered.");

    std::vector<ImportedSymbolRelocation> importedRelocations;
    std::unordered_map<std::string, uint64_t> runtimeSymbols;
    std::vector<GuestExport> exports;
    RegisterRuntimeSymbolsAndHooks(
        imageData, loadContext, programHeaders, elfHeader, virtualMemory, imageBase,
        {}, runtimeSymbols, exports, tlsModuleId, tlsInfo.memorySize, tlsInfo.staticOffset);

    auto importStubs = ResolveAndPatchImportStubs(
        programHeaders, virtualMemory, imageBase,
        moduleManager, tlsModuleId, tlsInfo.staticOffset, tlsInfo.memorySize, importedRelocations,
        guestSymbols, guestSymbolProviders, guestTlsSymbols, moduleName);

    uint64_t initFunctionEntryPoint = 0;
    std::vector<uint64_t> preInitializerFunctions;
    std::vector<uint64_t> initializerFunctions;
    std::vector<uint64_t> finalizerFunctions;
    CollectInitializerFunctions(
        programHeaders, virtualMemory, imageBase,
        isMainImage,
        initFunctionEntryPoint, preInitializerFunctions, initializerFunctions, finalizerFunctions);

    auto neededLibraries = ReadNeededLibraries(programHeaders, virtualMemory, imageBase);

    std::vector<uint8_t> tlsImage;
    if (tlsInfo.fileSize != 0) {
        if (tlsInfo.fileSize > std::numeric_limits<size_t>::max()) {
            throw std::invalid_argument("PT_TLS initialization image exceeds host size limits.");
        }
        tlsImage.resize(static_cast<size_t>(tlsInfo.fileSize));
        if (!virtualMemory.TryRead(tlsInfo.imageAddress, tlsImage.data(), tlsImage.size())) {
            throw std::runtime_error("Could not capture PT_TLS initialization image.");
        }
    }

    uint64_t procParamAddress = ResolveProcParamAddress(programHeaders, imageBase);

    LOG_INFO("LOADER", "ELF e_entry: 0x" + std::to_string(elfHeader.entryPoint));
    LOG_INFO("LOADER", "Generation: " + std::string(isNextGen ? "Gen5 (PS5)" : "Gen4 (PS4)"));
    LOG_INFO("LOADER", "Using image base: 0x" + std::to_string(imageBase));
    LOG_INFO("LOADER", "Final entry point: 0x" + std::to_string(entryPoint));

    if (procParamAddress != 0) {
        LOG_INFO("LOADER", "ProcParam: 0x" + std::to_string(procParamAddress));
    }

    if (tlsModuleId != 0 && nextTlsModuleId_ == tlsModuleId && nextTlsModuleId_ < UINT32_MAX) {
        nextTlsModuleId_++;
    }

    std::string title = paramInfo ? paramInfo->title : "";
    std::string titleId = paramInfo ? paramInfo->titleId : "";
    std::string version = paramInfo ? paramInfo->version : "";

    std::vector<Memory::VirtualMemoryRegion> imageRegions;
    for (const auto& region : virtualMemory.SnapshotRegions()) {
        bool belongsToImage = false;
        if (region.memorySize <= UINT64_MAX - region.virtualAddress) {
            const uint64_t regionEnd = region.virtualAddress + region.memorySize;
            for (const auto& header : programHeaders) {
                if (header.HeaderType() != ProgramHeaderType::Load || header.virtualAddress > UINT64_MAX - imageBase ||
                    header.memorySize > UINT64_MAX - (imageBase + header.virtualAddress)) continue;
                const uint64_t segmentStart = imageBase + header.virtualAddress;
                const uint64_t segmentEnd = segmentStart + header.memorySize;
                if (region.virtualAddress < segmentEnd && segmentStart < regionEnd) {
                    belongsToImage = true;
                    break;
                }
            }
            if (!belongsToImage) {
                for (const auto& [stubAddress, nid] : importStubs) {
                    (void)nid;
                    if (stubAddress >= region.virtualAddress && stubAddress < regionEnd) {
                        belongsToImage = true;
                        break;
                    }
                }
            }
        }
        if (belongsToImage) imageRegions.push_back(region);
    }

    return std::make_shared<SelfImage>(
        loadContext.isSelf,
        elfHeader,
        std::move(programHeaders),
        std::move(imageRegions),
        std::move(importStubs),
        std::move(runtimeSymbols),
        std::move(importedRelocations),
        std::move(preInitializerFunctions),
        std::move(initializerFunctions),
        initFunctionEntryPoint,
        imageBase,
        procParamAddress,
        title,
        titleId,
        version,
        tlsModuleId,
        tlsInfo.memorySize,
        tlsInfo.staticOffset,
        std::move(neededLibraries),
        std::move(exports),
        std::move(finalizerFunctions),
        tlsInfo.imageAddress,
        tlsInfo.fileSize,
        tlsInfo.alignment,
        std::move(tlsImage),
        paramInfo && paramInfo->supportsPs5Pro
    );
}

void SelfLoader::BeginProcessLoad(Memory::IVirtualMemory& virtualMemory) {
    virtualMemory.Clear();
    nextTlsModuleId_ = 1;
    nextTlsStaticSize_ = 0;
    nextImportStubAddress_ = kImportStubBaseAddress;
    reservedMainBase_ = 0;
    reservedMainSize_ = 0;
}

void SelfLoader::ReserveMainImage(const std::span<const uint8_t>& imageData,
                                  Memory::IVirtualMemory& virtualMemory) {
    if (reservedMainSize_ != 0) return;
    const auto loadContext = ParseLayout(imageData);
    const auto elfHeader = ReadUnmanaged<ElfHeader>(imageData, loadContext.elfOffset);
    ValidateElfHeader(elfHeader);
    const auto programHeaders = ParseProgramHeaders(imageData, loadContext, elfHeader);
    const uint64_t totalImageSize = CalculateTotalImageSize(programHeaders);
    if (totalImageSize == 0) return;
    const bool isNextGen = elfHeader.AbiVersion() == 2;
    const uint64_t base = DetermineRequestedImageBase(virtualMemory, totalImageSize,
        isNextGen, true);
    // Reserve only the guest address range. Segments are committed later when
    // they are loaded; a 20+ GiB image span must not consume host commit charge
    // up front. A backend that cannot reserve sparsely falls back to Map.
    if (!virtualMemory.Reserve(base, totalImageSize)) {
        virtualMemory.Map(base, totalImageSize, 0, nullptr, 0,
            ProgramHeaderFlags::Read | ProgramHeaderFlags::Write);
    }
    reservedMainBase_ = base;
    reservedMainSize_ = totalImageSize;
    LOG_INFO("LOADER", "Reserved main image range base=0x" +
        std::to_string(base) + " size=0x" + std::to_string(totalImageSize));
}

void SelfLoader::ReleaseMainImage(Memory::IVirtualMemory& virtualMemory) {
    if (reservedMainSize_ == 0) return;
    if (!virtualMemory.Unmap(reservedMainBase_, reservedMainSize_)) {
        throw std::runtime_error("Could not release the reserved main-image range.");
    }
    reservedMainBase_ = 0;
    reservedMainSize_ = 0;
}

std::optional<ParamInfo> SelfLoader::TryLoadParamJson(
    const HLE::IFileSystem* fs,
    const std::string& mountRoot)
{
    if (!fs) {
        LOG_INFO("LOADER", "param.json not found (no filesystem provided).");
        return std::nullopt;
    }

    std::vector<std::string> possiblePaths;
    if (mountRoot.empty()) {
        possiblePaths = { "sce_sys/param.json", "param.json" };
    } else {
        possiblePaths = { mountRoot + "/sce_sys/param.json", mountRoot + "/param.json" };
    }

    for (const auto& path : possiblePaths) {
        if (fs->Exists(path)) {
            LOG_INFO("LOADER", "Loading param.json at " + path);
            auto info = Ps5ParamJsonReader::TryReadPs5Param(*fs, path);
            if (info) {
                LOG_INFO("LOADER", "Title: " + info->title + ", TitleId: " + info->titleId +
                    ", Version: " + info->version + (info->supportsPs5Pro ? ", PS5 Pro Enhanced" : ""));
            }
            return info;
        }
    }

    LOG_INFO("LOADER", "param.json not found (no root path / unknown layout).");
    return std::nullopt;
}

void SelfLoader::EnsureRange(size_t imageLength, uint64_t offset, uint64_t length) {
    if (offset > imageLength || length > static_cast<uint64_t>(imageLength) - offset) {
        throw std::out_of_range("Offset and length out of range for image data.");
    }
}

SelfLoader::LoadContext SelfLoader::ParseLayout(const std::span<const uint8_t>& imageData) {
    if (imageData.size() < sizeof(ElfHeader)) {
        throw std::invalid_argument("Input image is too small to contain an ELF header.");
    }

    uint32_t magic = 0;
    if (imageData.size() >= sizeof(uint32_t)) {
        // Read magic as big-endian
        magic = (imageData[0] << 24) | (imageData[1] << 16) | (imageData[2] << 8) | imageData[3];
    }

    if (magic == kSelfMagic || magic == kPs5SelfMagic) {
        auto selfHeader = ReadUnmanaged<SelfHeader>(imageData, 0);
        if (!selfHeader.HasKnownLayout() || selfHeader.unknown != 0x22) {
            throw std::invalid_argument("SELF header signature is not recognized.");
        }

        const uint64_t segmentTableSize = static_cast<uint64_t>(selfHeader.segmentCount) * sizeof(SelfSegment);
        if (segmentTableSize > UINT64_MAX - sizeof(SelfHeader)) {
            throw std::overflow_error("SELF segment table size overflows.");
        }
        uint64_t elfOffset = sizeof(SelfHeader) + segmentTableSize;
        EnsureRange(imageData.size(), elfOffset, sizeof(ElfHeader));

        std::vector<SelfSegment> segments;
        for (int i = 0; i < selfHeader.segmentCount; i++) {
            uint64_t segmentOffset = sizeof(SelfHeader) + (i * sizeof(SelfSegment));
            segments.push_back(ReadUnmanaged<SelfSegment>(imageData, segmentOffset));
        }

        return {true, elfOffset, selfHeader.fileSize, std::move(segments)};
    }

    constexpr uint32_t kElfMagicBigEndian = 0x7F454C46;
    if (magic != kElfMagicBigEndian) {
        throw std::invalid_argument("Image is neither a decrypted ELF nor a recognized fake-signed SELF.");
    }

    return {false, 0, 0, {}};
}

void SelfLoader::ValidateElfHeader(const ElfHeader& header) {
    if (!header.HasElfMagic()) throw std::invalid_argument("Invalid ELF magic.");
    if (!header.Is64Bit()) throw std::invalid_argument("Only 64-bit ELF images are supported.");
    if (!header.IsLittleEndian()) throw std::invalid_argument("Only little-endian ELF images are supported.");
    if (header.machine != 0x3E) throw std::invalid_argument("Only x86-64 ELF images are supported."); // EM_X86_64 = 62
    if (header.headerSize != sizeof(ElfHeader)) throw std::invalid_argument("ELF header size is invalid.");
    if (header.programHeaderCount != 0 && header.programHeaderEntrySize < sizeof(ProgramHeader)) {
        throw std::invalid_argument("ELF program-header entry size is too small.");
    }
}

std::vector<ProgramHeader> SelfLoader::ParseProgramHeaders(
    const std::span<const uint8_t>& imageData,
    const LoadContext& loadContext,
    const ElfHeader& elfHeader)
{
    if (elfHeader.programHeaderCount == 0) return {};

    if (elfHeader.programHeaderOffset > UINT64_MAX - loadContext.elfOffset) {
        throw std::overflow_error("ELF program-header table offset overflows.");
    }
    const uint64_t tableOffset = loadContext.elfOffset + elfHeader.programHeaderOffset;
    const uint64_t tableSize = static_cast<uint64_t>(elfHeader.programHeaderCount) * elfHeader.programHeaderEntrySize;
    EnsureRange(imageData.size(), tableOffset, tableSize);

    std::vector<ProgramHeader> headers;
    for (int i = 0; i < elfHeader.programHeaderCount; i++) {
        const uint64_t entryOffset = tableOffset +
            static_cast<uint64_t>(i) * elfHeader.programHeaderEntrySize;
        headers.push_back(ReadUnmanaged<ProgramHeader>(imageData, entryOffset));
    }
    return headers;
}

uint64_t SelfLoader::CalculateTotalImageSize(const std::vector<ProgramHeader>& programHeaders) {
    uint64_t minAddress = UINT64_MAX;
    uint64_t maxAddress = 0;

    for (const auto& ph : programHeaders) {
        if (ph.HeaderType() != ProgramHeaderType::Load) continue;
        if (ph.fileSize > ph.memorySize) {
            throw std::invalid_argument("ELF load segment file size exceeds its memory size.");
        }
        if (ph.memorySize > UINT64_MAX - ph.virtualAddress) {
            throw std::overflow_error("ELF load segment virtual-address range overflows.");
        }
        if (ph.alignment > 1 && (ph.alignment & (ph.alignment - 1)) != 0) {
            throw std::invalid_argument("ELF load segment alignment is not a power of two.");
        }
        if (ph.alignment > 1 && (ph.virtualAddress % ph.alignment) != (ph.offset % ph.alignment)) {
            throw std::invalid_argument("ELF load segment address and file offset are incongruent.");
        }
        if (ph.virtualAddress < minAddress) minAddress = ph.virtualAddress;
        if (ph.virtualAddress + ph.memorySize > maxAddress) maxAddress = ph.virtualAddress + ph.memorySize;
    }

    if (minAddress == UINT64_MAX) return 0;

    // Page align up (0x4000 = 16KB pages typically for PS5, but let's align to 0x4000)
    uint64_t size = maxAddress - minAddress;
    uint64_t align = 0x4000;
    if (size > UINT64_MAX - (align - 1)) throw std::overflow_error("ELF image size alignment overflows.");
    return (size + align - 1) & ~(align - 1);
}

uint64_t SelfLoader::DetermineRequestedImageBase(
    Memory::IVirtualMemory& virtualMemory,
    uint64_t totalImageSize,
    bool isNextGen,
    bool clearVirtualMemory)
{
    if (clearVirtualMemory) {
        return isNextGen ? kPs5MainImageBase : kPs4MainImageBase;
    }

    // Attempt to place in module range
    uint64_t start = isNextGen ? kPs5ModuleSearchStart : kPs4ModuleSearchStart;
    uint64_t end = isNextGen ? kPs5ModuleSearchEnd : kPs4ModuleSearchEnd;

    // A real implementation would scan the virtual memory to find a free gap.
    // For now, let's just do a simple search or return the start.
    // Assuming virtualMemory gives us regions, we can find a free spot.
    auto regions = virtualMemory.SnapshotRegions();
    uint64_t candidate = start;

    while (candidate <= end && totalImageSize <= end - candidate) {
        bool conflict = false;
        for (const auto& r : regions) {
            if (r.memorySize > UINT64_MAX - r.virtualAddress) {
                throw std::overflow_error("Existing guest region has an overflowing address range.");
            }
            if (candidate < r.virtualAddress + r.memorySize &&
                totalImageSize > r.virtualAddress - (std::min)(candidate, r.virtualAddress)) {
                conflict = true;
                candidate = r.virtualAddress + r.memorySize;
                if (candidate > UINT64_MAX - 0x3FFF) throw std::overflow_error("Module placement address overflows.");
                // Align to 0x4000
                candidate = (candidate + 0x3FFF) & ~0x3FFFULL;
                break;
            }
        }
        if (!conflict) return candidate;
    }

    throw std::runtime_error("No free guest address range is available for the image.");
}

SelfLoader::DynamicInfo SelfLoader::ReadDynamicInfo(
    const std::vector<ProgramHeader>& programHeaders,
    Memory::IVirtualMemory& virtualMemory,
    uint64_t imageBase)
{
    DynamicInfo info;
    const ProgramHeader* dynamic = nullptr;
    for (const auto& header : programHeaders) {
        if (header.HeaderType() == ProgramHeaderType::Dynamic) {
            dynamic = &header;
            break;
        }
    }
    if (!dynamic || dynamic->memorySize == 0) return info;
    if ((dynamic->flags & static_cast<uint32_t>(ProgramHeaderFlags::Read)) == 0) {
        throw std::invalid_argument("PT_DYNAMIC lacks read permission; dynamic metadata cannot be parsed safely.");
    }
    if (dynamic->virtualAddress > UINT64_MAX - imageBase ||
        dynamic->memorySize > UINT64_MAX - (dynamic->virtualAddress + imageBase)) {
        throw std::overflow_error("PT_DYNAMIC address range overflows.");
    }

    // Retail SELF dumps commonly carry flags=0 on the PT_LOAD that holds
    // PT_DYNAMIC even though the bytes are file-backed and mapped. Require the
    // range to be file-backed rather than checking the advisory flags; every
    // entry below is still read through TryRead and fails explicitly if the
    // mapping is not actually readable.
    bool containedByFileBackedLoad = false;
    for (const auto& header : programHeaders) {
        if (header.HeaderType() != ProgramHeaderType::Load || header.fileSize == 0 ||
            header.virtualAddress > UINT64_MAX - header.fileSize ||
            dynamic->virtualAddress < header.virtualAddress ||
            dynamic->virtualAddress > header.virtualAddress + header.fileSize) {
            continue;
        }
        const uint64_t offset = dynamic->virtualAddress - header.virtualAddress;
        if (dynamic->memorySize <= header.fileSize - offset) {
            containedByFileBackedLoad = true;
            break;
        }
    }
    if (!containedByFileBackedLoad) {
        std::string diagnostic = "PT_DYNAMIC range [" + std::to_string(dynamic->virtualAddress) + ", " +
            std::to_string(dynamic->virtualAddress + dynamic->memorySize) +
            ") is not contained in a file-backed PT_LOAD segment. PT_LOAD ranges:";
        for (const auto& header : programHeaders) {
            if (header.HeaderType() == ProgramHeaderType::Load) {
                diagnostic += " [" + std::to_string(header.virtualAddress) + ", " +
                    std::to_string(header.virtualAddress + header.memorySize) + ") file_size=" +
                    std::to_string(header.fileSize) + " flags=" +
                    std::to_string(header.flags);
            }
        }
        throw std::invalid_argument(diagnostic);
    }

    const uint64_t start = imageBase + dynamic->virtualAddress;
    constexpr uint64_t kDynamicEntrySize = sizeof(ElfDynamicEntry);
    constexpr uint64_t kMaximumDynamicBytes = 16ULL * 1024ULL * 1024ULL;
    if (dynamic->memorySize > kMaximumDynamicBytes) {
        throw std::invalid_argument("PT_DYNAMIC exceeds the supported metadata size.");
    }

    bool terminated = false;
    for (uint64_t offset = 0; offset <= dynamic->memorySize &&
         dynamic->memorySize - offset >= kDynamicEntrySize; offset += kDynamicEntrySize) {
        ElfDynamicEntry entry{};
        if (!virtualMemory.TryRead(start + offset, reinterpret_cast<uint8_t*>(&entry), sizeof(entry))) {
            throw std::runtime_error("Could not read PT_DYNAMIC entry at guest address " + std::to_string(start + offset) + ".");
        }
        switch (entry.tag) {
        case DT_NULL_TAG:
            terminated = true;
            break;
        case 4: info.hashOffset = entry.val; break; // DT_HASH
        case DT_STRTAB_TAG: case DT_SCE_STRTAB_TAG: info.strTabOffset = entry.val; break;
        case DT_STRSZ_TAG: case DT_SCE_STRSZ_TAG: info.strTabSize = entry.val; break;
        case DT_SYMTAB_TAG: case DT_SCE_SYMTAB_TAG: info.symTabOffset = entry.val; break;
        case DT_SYMENT_TAG: info.symEntrySize = entry.val; break;
        case DT_SCE_SYMTABSZ_TAG: info.symTabSize = entry.val; break;
        case DT_RELA_TAG: case DT_SCE_RELA_TAG: info.relaOffset = entry.val; break;
        case DT_RELASZ_TAG: case DT_SCE_RELASZ_TAG: info.relaSize = entry.val; break;
        case DT_RELAENT_TAG: info.relaEntrySize = entry.val; break;
        case DT_JMPREL_TAG: case DT_SCE_JMPREL_TAG: info.jmpRelOffset = entry.val; break;
        case DT_PLTRELSZ_TAG: case DT_SCE_PLTRELSZ_TAG: info.jmpRelSize = entry.val; break;
        case DT_PLTREL_TAG: info.pltRelType = entry.val; break;
        case DT_PLTGOT_TAG: info.pltGotOffset = entry.val; break;
        case DT_INIT_TAG: info.initFunction = entry.val; break;
        case DT_FINI_TAG: info.finiFunction = entry.val; break;
        case DT_NEEDED_TAG: info.neededStringOffsets.push_back(entry.val); break;
        case DT_PREINIT_ARRAY_TAG: info.preInitArray = entry.val; break;
        case DT_PREINIT_ARRAYSZ_TAG: info.preInitArraySize = entry.val; break;
        case DT_INIT_ARRAY_TAG: info.initArray = entry.val; break;
        case DT_INIT_ARRAYSZ_TAG: info.initArraySize = entry.val; break;
        case DT_FINI_ARRAY_TAG: info.finiArray = entry.val; break;
        case DT_FINI_ARRAYSZ_TAG: info.finiArraySize = entry.val; break;
        case DT_SCE_NEEDED_MODULE_TAG:
        case DT_SCE_NEEDED_MODULE_NEXT_TAG:
            info.neededStringOffsets.push_back(SceNeededModuleNameOffset(entry.val));
            break;
        default: break;
        }
        if (terminated) break;
    }
    if (!terminated) throw std::invalid_argument("PT_DYNAMIC is missing a DT_NULL terminator.");

    info.hasImportMetadata = info.strTabOffset != 0 || info.symTabOffset != 0 ||
        info.relaOffset != 0 || info.jmpRelOffset != 0;
    if ((info.relaSize != 0 || info.jmpRelSize != 0) && info.relaEntrySize != sizeof(Elf64Rela)) {
        throw std::invalid_argument("ELF RELA entry size does not match the supported x86-64 ABI size.");
    }
    if (info.symTabSize != 0 && info.symEntrySize != sizeof(Elf64Sym)) {
        throw std::invalid_argument("ELF symbol entry size does not match the supported x86-64 ABI size.");
    }
    if (info.jmpRelSize != 0 && info.pltRelType != 7) {
        throw std::invalid_argument("ELF PLT relocations are not RELA entries.");
    }
    return info;
}

void SelfLoader::MapLoadSegments(
    const std::span<const uint8_t>& imageData,
    const LoadContext& loadContext,
    const std::vector<ProgramHeader>& programHeaders,
    Memory::IVirtualMemory& virtualMemory,
    uint64_t imageBase)
{
    for (size_t index = 0; index < programHeaders.size(); index++) {
        const auto& header = programHeaders[index];
        if (header.HeaderType() != ProgramHeaderType::Load || header.memorySize == 0) continue;

        if (header.virtualAddress > UINT64_MAX - imageBase) {
            throw std::overflow_error("ELF load segment address overflows the selected image base.");
        }
        if (header.fileSize > std::numeric_limits<size_t>::max()) {
            throw std::invalid_argument("ELF load segment is too large for the host address space.");
        }
        uint64_t sourceOffset = header.fileSize == 0 ? 0 : ResolvePhysicalSegmentOffset(imageData.size(), loadContext, header, static_cast<int>(index));
        uint64_t virtualAddress = header.virtualAddress + imageBase;
        LOG_INFO("LOADER", "Load segment " + std::to_string(index) + " base=0x" +
            std::to_string(virtualAddress) + " filesz=0x" + std::to_string(header.fileSize) +
            " memsz=0x" + std::to_string(header.memorySize) + " flags=" +
            std::to_string(static_cast<uint32_t>(header.Flags())));

        const uint8_t* fileData = nullptr;
        if (header.fileSize != 0) {
            EnsureRange(imageData.size(), sourceOffset, header.fileSize);
            fileData = imageData.data() + sourceOffset;
        }

        // PS5 SELF dumps use flags=0 for file-backed metadata segments (the
        // segment holding PT_DYNAMIC is one). A NOACCESS mapping makes that
        // metadata unreadable even though its bytes are present; map such
        // segments read-only instead.
        const ProgramHeaderFlags protection =
            header.Flags() == ProgramHeaderFlags::None && header.fileSize != 0
                ? ProgramHeaderFlags::Read
                : header.Flags();
        virtualMemory.MapSourced(virtualAddress, header.memorySize, sourceOffset, fileData,
                                 header.fileSize, protection, static_cast<uint32_t>(protection), 0,
                                 "SelfLoader ELF segment");
    }
}

uint64_t SelfLoader::ResolvePhysicalSegmentOffset(
    size_t imageLength,
    const LoadContext& loadContext,
    const ProgramHeader& header,
    int headerIndex)
{
    if (!loadContext.isSelf) {
        return header.offset;
    }

    for (const auto& seg : loadContext.segments) {
        if (!seg.IsBlocked() || seg.ProgramHeaderId() != static_cast<uint64_t>(headerIndex)) {
            continue;
        }
        const uint64_t end = seg.offset + header.fileSize;
        if (end >= seg.offset && end <= imageLength) return seg.offset;
        if (seg.IsEncrypted() || seg.IsCompressed()) {
            throw std::runtime_error("SELF segment is encrypted or compressed and no dumped payload was found. Runtime decryption is not implemented.");
        }
        throw std::runtime_error("SELF segment mapping could not be resolved.");
    }

    // For SELF files, ELF program-header offsets are already offsets into the
    // container's payload.  Prefer the advertised raw offset; only use the
    // ELF-header-relative form as a compatibility fallback.
    if (header.offset + header.fileSize >= header.offset &&
        header.offset + header.fileSize <= imageLength) {
        return header.offset;
    }
    if (header.offset > UINT64_MAX - loadContext.elfOffset) {
        throw std::overflow_error("SELF segment file offset overflows.");
    }
    return header.offset + loadContext.elfOffset;
}

uint64_t SelfLoader::ResolveProcParamAddress(
    const std::vector<ProgramHeader>& programHeaders,
    uint64_t imageBase)
{
    for (const auto& header : programHeaders) {
        if (header.HeaderType() == ProgramHeaderType::SceProcParam) {
            if (header.virtualAddress > UINT64_MAX - imageBase) {
                throw std::overflow_error("SceProcParam address overflows the image base.");
            }
            return header.virtualAddress + imageBase;
        }
    }
    return 0;
}

SelfLoader::ModuleTlsInfo SelfLoader::InspectModuleTls(const std::vector<ProgramHeader>& programHeaders)
{
    for (const auto& header : programHeaders) {
        if (header.HeaderType() == ProgramHeaderType::Tls && header.memorySize != 0) {
            if (header.fileSize > header.memorySize) {
                throw std::invalid_argument("PT_TLS file size exceeds its memory size.");
            }
            if (header.alignment > 1 && (header.alignment & (header.alignment - 1)) != 0) {
                throw std::invalid_argument("PT_TLS alignment is not a power of two.");
            }
            const uint64_t alignment = (std::max)(header.alignment, uint64_t{1});
            return {header.virtualAddress, header.fileSize, header.memorySize,
                alignment, 0, header.virtualAddress % alignment};
        }
    }
    return {};
}

std::vector<std::string> SelfLoader::ReadNeededLibraries(
    const std::vector<ProgramHeader>& programHeaders,
    Memory::IVirtualMemory& virtualMemory,
    uint64_t imageBase)
{
    const DynamicInfo dynamic = ReadDynamicInfo(programHeaders, virtualMemory, imageBase);
    if (dynamic.neededStringOffsets.empty()) return {};
    if (dynamic.strTabOffset == 0 || dynamic.strTabSize == 0) {
        throw std::invalid_argument("Dynamic dependency names are present without a usable string table.");
    }
    if (dynamic.strTabOffset > UINT64_MAX - imageBase && dynamic.strTabOffset < imageBase) {
        throw std::overflow_error("Dynamic dependency string-table address overflows.");
    }
    const uint64_t strtab = dynamic.strTabOffset >= imageBase
        ? dynamic.strTabOffset : imageBase + dynamic.strTabOffset;
    std::vector<std::string> names;
    std::unordered_set<std::string> seen;
    for (const uint64_t rawOffset : dynamic.neededStringOffsets) {
        if (rawOffset > UINT32_MAX || rawOffset >= dynamic.strTabSize) {
            throw std::invalid_argument("Dynamic dependency name offset is outside DT_STRTAB.");
        }
        std::string name;
        bool terminated = false;
        for (uint64_t offset = rawOffset; offset < dynamic.strTabSize && name.size() < 4096; ++offset) {
            if (offset > UINT64_MAX - strtab) throw std::overflow_error("Dynamic dependency string address overflows.");
            char character = 0;
            if (!virtualMemory.TryRead(strtab + offset, reinterpret_cast<uint8_t*>(&character), 1)) {
                throw std::runtime_error("Could not read dynamic dependency name.");
            }
            if (character == '\0') { terminated = true; break; }
            name.push_back(character);
        }
        if (!terminated || name.empty()) throw std::invalid_argument("Dynamic dependency name is empty or unterminated.");
        if (seen.insert(name).second) names.push_back(std::move(name));
    }
    return names;
}

std::unordered_map<uint64_t, std::string> SelfLoader::ResolveAndPatchImportStubs(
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
    const std::string& moduleName)
{
    std::unordered_map<uint64_t, std::string> importStubs;
    LOG_INFO("LOADER", "Starting dynamic relocation scan.");
    // Opt-in, bounded relocation-target diagnostic. It does not change any
    // relocation result; it answers whether a specific global is patched.
    uint64_t relocationWatchStart = 0;
    uint64_t relocationWatchEnd = 0;
    bool relocationWatch = false;
    if (!relocationWatchModule_.empty() && _stricmp(relocationWatchModule_.c_str(), moduleName.c_str()) == 0 &&
        relocationWatchSize_ != 0 && relocationWatchOffset_ <= UINT64_MAX - imageBase) {
        relocationWatchStart = imageBase + relocationWatchOffset_;
        relocationWatchEnd = relocationWatchStart + relocationWatchSize_;
        relocationWatch = relocationWatchEnd > relocationWatchStart;
    } else if (const char* watchText = std::getenv("LAYRA_RELOC_WATCH")) {
        const std::string spec(watchText);
        const auto dash = spec.find('-');
        if (dash != std::string::npos) {
            relocationWatchStart = std::strtoull(spec.c_str(), nullptr, 0);
            relocationWatchEnd = std::strtoull(spec.c_str() + dash + 1, nullptr, 0);
            relocationWatch = relocationWatchEnd > relocationWatchStart;
        } else {
            relocationWatchStart = std::strtoull(spec.c_str(), nullptr, 0);
            relocationWatchEnd = relocationWatchStart + 8;
            relocationWatch = relocationWatchStart != 0;
        }
    }
    uint64_t relocationWatchMatches = 0;
    constexpr uint64_t kRelocationWatchLimit = 64;

    const DynamicInfo dynamic = ReadDynamicInfo(programHeaders, virtualMemory, imageBase);
    if (!dynamic.hasImportMetadata) return importStubs;

    auto read = [&](uint64_t address, void* dst, size_t size) {
        return virtualMemory.TryRead(address, reinterpret_cast<uint8_t*>(dst), size);
    };
    // Segments can share a host page with a read-only neighbor (libScePfs
    // places its dynamic segment in such a page). Relocations target the
    // writable segment, so promote the page before writing and leave it
    // writable; the guest range is already mapped.
    auto writeRelocation = [&](uint64_t address, const uint8_t* data, size_t size) {
        if (virtualMemory.TryWrite(address, data, size)) return true;
        if (!virtualMemory.Protect(address, size,
                ProgramHeaderFlags::Read | ProgramHeaderFlags::Write)) return false;
        return virtualMemory.TryWrite(address, data, size);
    };
    auto writeU64 = [&](uint64_t address, uint64_t value) {
        return writeRelocation(address, reinterpret_cast<const uint8_t*>(&value), sizeof(value));
    };
    auto writeU32 = [&](uint64_t address, uint32_t value) {
        return writeRelocation(address, reinterpret_cast<const uint8_t*>(&value), sizeof(value));
    };

    // Some dumped PS5 images expose dynamic pointers as ET_DYN-relative
    // values, while a few tooling paths have already rebased them. Accept
    // both forms; blindly adding imageBase to an absolute pointer corrupts
    // every subsequent table lookup.
    auto runtimeAddress = [&](uint64_t value) {
        if (value >= imageBase) return value;
        if (value > UINT64_MAX - imageBase) throw std::overflow_error("Dynamic pointer overflows the image base.");
        return imageBase + value;
    };
    auto addSigned = [](uint64_t base, int64_t addend) -> uint64_t {
        if (addend >= 0) {
            const uint64_t positive = static_cast<uint64_t>(addend);
            if (positive > UINT64_MAX - base) throw std::overflow_error("TLS relocation addend overflowed.");
            return base + positive;
        }
        const uint64_t magnitude = static_cast<uint64_t>(-(addend + 1)) + 1;
        if (magnitude > base) throw std::overflow_error("TLS relocation addend underflowed.");
        return base - magnitude;
    };
    const uint64_t strtab = dynamic.strTabOffset ? runtimeAddress(dynamic.strTabOffset) : 0;
    const uint64_t strsz = dynamic.strTabSize;
    const uint64_t symtab = dynamic.symTabOffset ? runtimeAddress(dynamic.symTabOffset) : 0;
    const uint64_t rela = dynamic.relaOffset ? runtimeAddress(dynamic.relaOffset) : 0;
    const uint64_t relasz = dynamic.relaSize;
    const uint64_t jmprel = dynamic.jmpRelOffset ? runtimeAddress(dynamic.jmpRelOffset) : 0;
    const uint64_t jmplen = dynamic.jmpRelSize;

    LOG_INFO("LOADER", "Dynamic tables str=0x" + std::to_string(strtab) +
        " sym=0x" + std::to_string(symtab) + " rela=0x" + std::to_string(rela) +
        " relasz=" + std::to_string(relasz) + " jmprel=0x" +
        std::to_string(jmprel) + " jmplen=" + std::to_string(jmplen));

    std::vector<Elf64Rela> relocations;
    auto collect = [&](uint64_t address, uint64_t size) {
        constexpr uint64_t kMaximumRelocationBytes = 256ULL * 1024ULL * 1024ULL;
        if (size > kMaximumRelocationBytes || size % sizeof(Elf64Rela) != 0) {
            throw std::invalid_argument("ELF relocation table size is invalid or exceeds the supported limit.");
        }
        if (!address || size == 0) return;
        // Read a large table in one checked operation. The per-entry path cost
        // 1.9 million virtual-memory calls on a 46.5 MB Wukong table.
        const size_t firstIndex = relocations.size();
        const size_t count = static_cast<size_t>(size / sizeof(Elf64Rela));
        const size_t tableBytes = count * sizeof(Elf64Rela);
        relocations.resize(firstIndex + count);
        if (tableBytes == size && read(address, relocations.data() + firstIndex, tableBytes)) return;
        relocations.resize(firstIndex);
        for (uint64_t offset = 0; offset < size; offset += sizeof(Elf64Rela)) {
            if (offset > UINT64_MAX - address) throw std::overflow_error("ELF relocation table address overflows.");
            Elf64Rela r{};
            if (!read(address + offset, &r, sizeof(r))) {
                throw std::runtime_error("Could not read ELF relocation entry at guest address " + std::to_string(address + offset) + ".");
            }
            relocations.push_back(r);
        }
    };
    collect(rela, relasz);
    collect(jmprel, jmplen);
    LOG_INFO("LOADER", "Collected relocations=" + std::to_string(relocations.size()));
    if (relocations.empty()) return importStubs;

    auto readString = [&](uint32_t offset) -> std::string {
        if (!strtab || offset >= strsz) return {};
        std::string value;
        for (uint64_t i = offset; i < strsz && value.size() <= 4096; ++i) {
            if (i > UINT64_MAX - strtab) throw std::overflow_error("ELF string-table address overflows.");
            char c = 0;
            if (!read(strtab + i, &c, 1)) {
                throw std::runtime_error("Could not read ELF string-table entry.");
            }
            if (c == '\0') return value;
            value.push_back(c);
        }
        throw std::invalid_argument("ELF symbol name is unterminated or exceeds 4096 bytes.");
    };
    std::unordered_map<std::string, uint64_t> stubByNid;
    stubByNid.reserve(4096);
    auto makeStub = [&](const std::string& nid) -> uint64_t {
        const auto existingStub = stubByNid.find(nid);
        if (existingStub != stubByNid.end()) return existingStub->second;
        if (nextImportStubAddress_ > UINT64_MAX - kImportStubAddressStride) {
            throw std::overflow_error("HLE import stub address space is exhausted.");
        }
        const uint64_t address = nextImportStubAddress_;
        nextImportStubAddress_ += kImportStubAddressStride;
        try {
            virtualMemory.Map(address, 0x1000, 0, nullptr, 0,
                ProgramHeaderFlags::Read | ProgramHeaderFlags::Write | ProgramHeaderFlags::Execute);
            // UD2 is caught by DirectExecutionBackend and dispatched by NID.
            const uint8_t code[] = { 0x0F, 0x0B, 0xC3 };
            if (!virtualMemory.TryWrite(address, code, sizeof(code))) {
                throw std::runtime_error("Could not write HLE import stub.");
            }
        } catch (const std::exception& error) {
            throw std::runtime_error(std::string("Could not map HLE import stub: ") + error.what());
        }
        importStubs[address] = nid;
        stubByNid[nid] = address;
        return address;
    };

    struct CachedSymbol {
        uint64_t value = 0;
        uint64_t size = 0;
        uint16_t section = 0;
        uint8_t type = 0;
        uint8_t binding = 0;
        bool weak = false;
        std::string nid;
        std::string module;
        std::string library;
    };
    std::unordered_map<uint32_t, CachedSymbol> symbolCache;
    symbolCache.reserve(8192);
    std::unordered_map<uint32_t, std::string> stringCache;
    stringCache.reserve(16384);
    std::unordered_map<std::string, uint64_t> unresolvedCounts;
    unresolvedCounts.reserve(1024);
    auto readStringCached = [&](uint32_t offset) -> std::string {
        const auto found = stringCache.find(offset);
        if (found != stringCache.end()) return found->second;
        std::string value = readString(offset);
        stringCache.emplace(offset, value);
        return value;
    };

    for (const auto& r : relocations) {
        const uint32_t type = r.Type();
        const uint32_t symbolIndex = r.SymbolIndex();
        const uint64_t target = runtimeAddress(r.offset);
        uint64_t symbolValue = 0;
        uint64_t symbolSize = 0;
        uint16_t symbolSection = 0;
        uint8_t symbolType = 0;
        uint8_t symbolBinding = 0;
        bool symbolWeak = false;
        std::string nid;
        std::string sceModule;
        std::string sceLibrary;
        if (symbolIndex != 0 && symtab) {
            auto cached = symbolCache.find(symbolIndex);
            if (cached == symbolCache.end()) {
                if (symbolIndex > UINT64_MAX / sizeof(Elf64Sym)) throw std::overflow_error("ELF symbol index overflows.");
                const uint64_t symbolOffset = static_cast<uint64_t>(symbolIndex) * sizeof(Elf64Sym);
                if (symbolOffset > UINT64_MAX - symtab) throw std::overflow_error("ELF symbol-table address overflows.");
                Elf64Sym symbol{};
                if (!read(symtab + symbolOffset, &symbol, sizeof(symbol))) {
                    throw std::runtime_error("Could not read ELF symbol " + std::to_string(symbolIndex) + ".");
                }
                CachedSymbol value;
                value.value = symbol.value;
                value.size = symbol.size;
                value.section = symbol.shndx;
                value.type = symbol.Type();
                value.binding = symbol.Binding();
                value.weak = symbol.IsWeak();
                const std::string rawName = readStringCached(symbol.name);
                value.nid = ExtractSceNid(rawName);
                value.module = ExtractSceModule(rawName);
                value.library = ExtractSceLibrary(rawName);
                if (value.section == 0 && value.nid.empty()) {
                    throw std::invalid_argument("Undefined ELF symbol has no usable import name.");
                }
                cached = symbolCache.emplace(symbolIndex, std::move(value)).first;
            }
            const CachedSymbol& symbol = cached->second;
            symbolValue = symbol.value;
            symbolSize = symbol.size;
            symbolSection = symbol.section;
            symbolType = symbol.type;
            symbolBinding = symbol.binding;
            symbolWeak = symbol.weak;
            nid = symbol.nid;
            sceModule = symbol.module;
            sceLibrary = symbol.library;
        }

        uint64_t value = 0;
        if (type == R_X86_64_NONE) continue;
        if (type == R_X86_64_RELATIVE || type == R_X86_64_RELATIVE64) {
            value = imageBase + static_cast<uint64_t>(r.addend);
        } else if (type == R_X86_64_DTPMOD64) {
            if (symbolIndex == 0) {
                if (tlsModuleId == 0) throw std::invalid_argument("DTPMOD64 symbol-index-zero relocation has no local TLS module identity.");
                value = tlsModuleId;
            } else if (symbolSection != 0) {
                if (symbolType != 6 || tlsModuleId == 0)
                    throw std::invalid_argument("DTPMOD64 definition is not a local ELF TLS symbol.");
                value = tlsModuleId;
            } else {
                const auto provider = guestTlsSymbols.find(nid);
                if (provider == guestTlsSymbols.end())
                    throw std::invalid_argument("DTPMOD64 unresolved TLS provider '" + nid + "' was not found in the guest dependency scope.");
                value = provider->second.moduleId;
                LOG_INFO("LOADER", "Resolved TLS provider '" + nid + "' module_id=" +
                    std::to_string(value) + " module='" + provider->second.providerModule + "'.");
            }
        } else if (type == R_X86_64_DTPOFF64 || type == R_X86_64_TPOFF64) {
            uint64_t baseOffset = 0;
            uint64_t providerSize = 0;
            uint64_t providerStaticOffset = 0;
            if (symbolIndex == 0) {
                if (tlsModuleId == 0) throw std::invalid_argument("TLS symbol-index-zero relocation has no local PT_TLS module.");
                providerSize = tlsMemorySize;
                providerStaticOffset = tlsStaticOffset;
            } else if (symbolSection != 0) {
                if (symbolType != 6 || tlsModuleId == 0)
                    throw std::invalid_argument("TLS offset relocation definition is not a local ELF TLS symbol.");
                baseOffset = symbolValue;
                providerSize = tlsMemorySize;
                providerStaticOffset = tlsStaticOffset;
            } else {
                const auto provider = guestTlsSymbols.find(nid);
                if (provider == guestTlsSymbols.end())
                    throw std::invalid_argument("TLS offset unresolved provider '" + nid + "' was not found in the guest dependency scope.");
                baseOffset = provider->second.symbolOffset;
                providerSize = provider->second.moduleMemorySize;
                providerStaticOffset = provider->second.staticOffset;
                if (provider->second.moduleId == 0)
                    throw std::invalid_argument("TLS provider '" + nid + "' has an invalid module ID.");
                LOG_INFO("LOADER", "Resolved TLS offset provider '" + nid + "' module_id=" +
                    std::to_string(provider->second.moduleId) + " offset=" +
                    std::to_string(baseOffset) + " module='" + provider->second.providerModule + "'.");
            }
            const uint64_t moduleOffset = addSigned(baseOffset, r.addend);
            if (moduleOffset >= providerSize)
                throw std::invalid_argument("TLS relocation symbol offset exceeds its provider PT_TLS module block.");
            if (type == R_X86_64_DTPOFF64) {
                value = moduleOffset;
            } else if (moduleOffset >= providerStaticOffset) {
                const uint64_t positive = moduleOffset - providerStaticOffset;
                if (positive > static_cast<uint64_t>(INT64_MAX))
                    throw std::overflow_error("TPOFF64 result exceeds the supported signed range.");
                value = static_cast<uint64_t>(static_cast<int64_t>(positive));
            } else {
                const uint64_t negative = providerStaticOffset - moduleOffset;
                if (negative > static_cast<uint64_t>(INT64_MAX) + 1)
                    throw std::overflow_error("TPOFF64 result exceeds the supported signed range.");
                value = negative == static_cast<uint64_t>(INT64_MAX) + 1
                    ? (uint64_t{1} << 63) : static_cast<uint64_t>(-static_cast<int64_t>(negative));
            }
        } else {
            if (symbolIndex != 0 && symbolType == 6) {
                throw std::invalid_argument("ELF TLS symbol '" + nid +
                    "' cannot be resolved as an ordinary function or data address.");
            }
            if (symbolSection != 0) {
                value = symbolSection == 0xFFF1 ? symbolValue : runtimeAddress(symbolValue);
            } else if (!nid.empty()) {
                const auto guest = guestSymbols.find(nid);
                if (guest != guestSymbols.end()) {
                    value = guest->second;
                    LOG_INFO("LOADER", "Resolved guest import '" + nid + "' at 0x" + std::to_string(value) + ".");
                    const auto provider = guestSymbolProviders.find(nid);
                    importedRelocations.push_back({target, nid, value, ImportResolutionKind::GuestModule,
                        {}, provider == guestSymbolProviders.end() ? std::string{} : provider->second,
                        type, symbolType, symbolBinding, symbolWeak, !symbolWeak, false,
                        sceModule, sceLibrary});
                } else {
                    uint64_t dataAddress = 0;
                    // STT_OBJECT imports carried in a data relocation must be
                    // patched with the object address, never an executable
                    // HLE stub. Known runtime data NIDs are accepted even when
                    // a stripped dump loses the symbol type, but a JUMP_SLOT
                    // remains a callable function stub so the kernel's
                    // __stack_chk_guard fallback stays usable.
                    const bool dataSymbolKnown = dataSymbols_ &&
                        dataSymbols_->TryGetAddress(nid, dataAddress);
                    // A JUMP_SLOT is a call site even when the symbol table
                    // says STT_OBJECT: the kernel's __stack_chk_guard fallback
                    // calls the export, so it must stay a callable stub.
                    const bool dataRelocation = dataSymbolKnown &&
                        (type == R_X86_64_GLOB_DAT || type == R_X86_64_64 ||
                         type == R_X86_64_32 || type == R_X86_64_32S ||
                         (symbolType == 1 && type != R_X86_64_JUMP_SLOT));
                    // An undefined STT_OBJECT has no callable body. Binding it
                    // to a UD2 import stub makes the guest dereference the
                    // stub bytes as a vtable/object. Give every such object a
                    // real guest address instead; known objects above get
                    // their modelled contents, the rest start zero-filled.
                    const bool objectRelocation = !dataRelocation &&
                        symbolType == 1 &&
                        (type == R_X86_64_GLOB_DAT || type == R_X86_64_64 ||
                         type == R_X86_64_32 || type == R_X86_64_32S);
                    const bool unknownObject = objectRelocation && dataSymbols_ &&
                        dataSymbols_->EnsureDataObject(nid, symbolSize, dataAddress);
                    if (objectRelocation && !unknownObject) {
                        throw std::runtime_error("HLE data object page is exhausted for '" + nid +
                            "' in module '" + moduleName + "'.");
                    }
                    if (dataRelocation || unknownObject) {
                        value = dataAddress;
                        importedRelocations.push_back({target, nid, value,
                            ImportResolutionKind::HleData, "libc", {}, type, symbolType,
                            symbolBinding, symbolWeak, !symbolWeak, unknownObject,
                            sceModule, sceLibrary});
                        LOG_INFO("LOADER", "Rebound HLE data import '" + nid +
                            "' in module '" + moduleName + "' to 0x" +
                            std::to_string(value) +
                            (unknownObject ? " (zero-filled object)." : "."));
                    } else {
                        value = makeStub(nid);
                        HLE::ExportedFunction resolvedExport;
                        if (moduleManager.TryGetExport(nid, resolvedExport)) {
                            importedRelocations.push_back({target, nid, value, ImportResolutionKind::HleExport,
                                resolvedExport.libraryName, {}, type, symbolType, symbolBinding,
                                symbolWeak, !symbolWeak, false, sceModule, sceLibrary});
                        } else {
                            importedRelocations.push_back({target, nid, value, ImportResolutionKind::UnresolvedHle,
                                sceLibrary, {}, type, symbolType, symbolBinding, symbolWeak,
                                !symbolWeak, false, sceModule, sceLibrary});
                            // Dedupe by module (this call resolves one module) and NID:
                            // one setup warning per run per module+NID, separate from hits.
                            const uint64_t occurrence = ++unresolvedCounts[nid];
                            if (occurrence == 1) {
                                LOG_WARNING("LOADER", "Import setup warning: module '" + moduleName + "' NID '" + nid +
                                    "' has no registered HLE export and uses guest stub 0x" + std::to_string(value) +
                                    ". This is a setup warning, not an unresolved import hit.");
                            }
                        }
                    }
                }
            }

            switch (type) {
            case R_X86_64_64:
                value += static_cast<uint64_t>(r.addend);
                break;
            case R_X86_64_PC32:
            case R_X86_64_PLT32:
            case R_X86_64_PC64:
                value = value - target + static_cast<uint64_t>(r.addend);
                break;
            case R_X86_64_GLOB_DAT:
            case R_X86_64_JUMP_SLOT:
                break;
            case R_X86_64_32:
            case R_X86_64_32S:
                value += static_cast<uint64_t>(r.addend);
                break;
            case R_X86_64_SIZE32:
            case R_X86_64_SIZE64:
                value = symbolSize + static_cast<uint64_t>(r.addend);
                break;
            default:
                throw std::runtime_error("Unsupported x86-64 relocation type " + std::to_string(type) + ".");
            }
        }

        if (relocationWatch && target >= relocationWatchStart &&
            target < relocationWatchEnd && relocationWatchMatches < kRelocationWatchLimit) {
            LOG_INFO("LOADER", "RELOC target=" + HexValue(target) +
                " module='" + moduleName + "' type=" + std::to_string(type) +
                " nid='" + nid + "' symbol=" + HexValue(symbolValue) +
                " addend=" + std::to_string(r.addend) + " value=" + HexValue(value));
        }
        if (relocationWatch && target >= relocationWatchStart && target < relocationWatchEnd) {
            ++relocationWatchMatches;
        }
        bool ok = false;
        if (type == R_X86_64_PC32 || type == R_X86_64_PLT32 || type == R_X86_64_32 ||
            type == R_X86_64_32S || type == R_X86_64_SIZE32) {
            const uint32_t narrowValue = static_cast<uint32_t>(value);
            if ((type == R_X86_64_PC32 || type == R_X86_64_PLT32 || type == R_X86_64_32S) &&
                static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(narrowValue))) != value) {
                throw std::overflow_error("Signed 32-bit ELF relocation value is out of range.");
            }
            if ((type == R_X86_64_32 || type == R_X86_64_SIZE32) && value > UINT32_MAX) {
                throw std::overflow_error("Unsigned 32-bit ELF relocation value is out of range.");
            }
            ok = writeU32(target, narrowValue);
        } else {
            ok = writeU64(target, value);
        }
        if (!ok) {
            throw std::runtime_error("Could not apply ELF relocation at guest address " +
                std::to_string(target) + " in module '" + moduleName + "'.");
        }
    }

    if (relocationWatch) {
        LOG_INFO("LOADER", "Relocation watch [" + HexValue(relocationWatchStart) +
            "," + HexValue(relocationWatchEnd) + ") matches=" +
            std::to_string(relocationWatchMatches));
    }
    if (!unresolvedCounts.empty()) {
        uint64_t total = 0;
        for (const auto& [key, count] : unresolvedCounts) {
            (void)key;
            total += count;
        }
        LOG_WARNING("LOADER", "Import setup summary: " + std::to_string(total) + " unresolved relocation(s), " +
            std::to_string(unresolvedCounts.size()) + " unique NID(s), " +
            std::to_string(symbolCache.size()) + " symbol(s) cached.");
    }

    return importStubs;
}

void SelfLoader::RegisterRuntimeSymbolsAndHooks(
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
    uint64_t tlsStaticOffset)
{
    (void)imageData;
    (void)loadContext;
    (void)elfHeader;
    (void)importStubs;

    const DynamicInfo dynamic = ReadDynamicInfo(programHeaders, virtualMemory, imageBase);
    if (!dynamic.symTabOffset || !dynamic.strTabOffset || dynamic.strTabSize == 0) return;

    auto runtimeAddress = [&](uint64_t value) {
        if (value >= imageBase) return value;
        if (value > UINT64_MAX - imageBase) throw std::overflow_error("Dynamic symbol pointer overflows the image base.");
        return imageBase + value;
    };
    const uint64_t symtab = runtimeAddress(dynamic.symTabOffset);
    const uint64_t strtab = runtimeAddress(dynamic.strTabOffset);
    uint64_t symbolCount = 0;

    if (dynamic.symTabSize != 0) {
        if (dynamic.symTabSize % sizeof(Elf64Sym) != 0) {
            throw std::invalid_argument("DT_SCE_SYMTABSZ is not a multiple of the ELF symbol size.");
        }
        symbolCount = dynamic.symTabSize / sizeof(Elf64Sym);
    } else if (dynamic.hashOffset != 0) {
        const uint64_t hashAddress = runtimeAddress(dynamic.hashOffset);
        uint32_t hashHeader[2]{};
        if (!virtualMemory.TryRead(hashAddress, reinterpret_cast<uint8_t*>(hashHeader), sizeof(hashHeader))) {
            throw std::runtime_error("Could not read the ELF hash table symbol count.");
        }
        symbolCount = hashHeader[1]; // nchain is the dynsym entry count.
    } else {
        // When a stripped image omits DT_SCE_SYMTABSZ and DT_HASH, bound the
        // table by the largest symbol referenced by its relocation tables.
        const uint64_t relocationTables[][2] = {
            { dynamic.relaOffset ? runtimeAddress(dynamic.relaOffset) : 0, dynamic.relaSize },
            { dynamic.jmpRelOffset ? runtimeAddress(dynamic.jmpRelOffset) : 0, dynamic.jmpRelSize }
        };
        uint64_t maxSymbolIndex = 0;
        for (const auto& table : relocationTables) {
            if (table[1] > 256ULL * 1024ULL * 1024ULL || table[1] % sizeof(Elf64Rela) != 0) {
                throw std::invalid_argument("ELF relocation table size is invalid while sizing dynsym.");
            }
            for (uint64_t offset = 0; table[0] && offset < table[1]; offset += sizeof(Elf64Rela)) {
                if (offset > UINT64_MAX - table[0]) throw std::overflow_error("ELF relocation table address overflows.");
                Elf64Rela relocation{};
                if (!virtualMemory.TryRead(table[0] + offset, reinterpret_cast<uint8_t*>(&relocation), sizeof(relocation))) {
                    throw std::runtime_error("Could not read ELF relocation while sizing dynsym.");
                }
                maxSymbolIndex = (std::max)(maxSymbolIndex, static_cast<uint64_t>(relocation.SymbolIndex()));
            }
        }
        symbolCount = maxSymbolIndex + 1;
    }

    constexpr uint64_t kMaximumDynamicSymbols = 1'000'000;
    if (symbolCount > kMaximumDynamicSymbols) {
        throw std::invalid_argument("ELF dynamic symbol table exceeds the supported entry limit.");
    }

    auto readString = [&](uint32_t offset) {
        if (offset >= dynamic.strTabSize) throw std::invalid_argument("ELF symbol name offset is outside DT_STRTAB.");
        std::string name;
        for (uint64_t index = offset; index < dynamic.strTabSize && name.size() <= 4096; ++index) {
            if (index > UINT64_MAX - strtab) throw std::overflow_error("ELF string-table address overflows.");
            char character = 0;
            if (!virtualMemory.TryRead(strtab + index, reinterpret_cast<uint8_t*>(&character), 1)) {
                throw std::runtime_error("Could not read ELF dynamic symbol name.");
            }
            if (character == '\0') return name;
            name.push_back(character);
        }
        throw std::invalid_argument("ELF dynamic symbol name is unterminated or exceeds 4096 bytes.");
    };

    for (uint64_t index = 0; index < symbolCount; ++index) {
        if (index > (UINT64_MAX - symtab) / sizeof(Elf64Sym)) {
            throw std::overflow_error("ELF dynamic symbol table address overflows.");
        }
        Elf64Sym symbol{};
        if (!virtualMemory.TryRead(symtab + index * sizeof(Elf64Sym), reinterpret_cast<uint8_t*>(&symbol), sizeof(symbol))) {
            throw std::runtime_error("Could not read ELF dynamic symbol " + std::to_string(index) + ".");
        }
        if (symbol.shndx == 0 || (symbol.Binding() != 1 && symbol.Binding() != 2) || symbol.name == 0) continue;

        std::string name = ExtractSceNid(readString(symbol.name));
        if (name.empty()) continue;
        uint64_t address = symbol.value;
        if (symbol.shndx != 0xFFF1) address = runtimeAddress(address); // SHN_ABS is already absolute.
        GuestExport exported{name, address, symbol.size, symbol.Binding()};
        exported.type = symbol.Type();
        if (symbol.Type() == 6) {
            exported.tlsModuleId = tlsModuleId;
            exported.tlsOffset = symbol.value;
            exported.tlsMemorySize = tlsMemorySize;
            exported.tlsStaticOffset = tlsStaticOffset;
            if (tlsModuleId == 0 || symbol.value >= tlsMemorySize ||
                symbol.size > tlsMemorySize - symbol.value) {
                throw std::invalid_argument("Exported TLS symbol '" + name +
                    "' is outside its PT_TLS module template.");
            }
        }
        exports.push_back(std::move(exported));
        auto [it, inserted] = runtimeSymbols.emplace(name, address);
        if (!inserted && symbol.Binding() == 1) it->second = address; // Prefer a global definition over a weak one.
    }
}

void SelfLoader::CollectInitializerFunctions(
    const std::vector<ProgramHeader>& programHeaders,
    Memory::IVirtualMemory& virtualMemory,
    uint64_t imageBase,
    bool isMainImage,
    uint64_t& initFunctionEntryPoint,
    std::vector<uint64_t>& preInitializerFunctions,
    std::vector<uint64_t>& initializerFunctions,
    std::vector<uint64_t>& finalizerFunctions)
{
    initFunctionEntryPoint = 0;
    preInitializerFunctions.clear();
    initializerFunctions.clear();
    finalizerFunctions.clear();

    const DynamicInfo dynamic = ReadDynamicInfo(programHeaders, virtualMemory, imageBase);
    auto runtimeAddress = [&](uint64_t value) {
        if (value >= imageBase) return value;
        if (value > UINT64_MAX - imageBase) throw std::overflow_error("Initializer address overflows the image base.");
        return imageBase + value;
    };
    auto isExecutableAddress = [&](uint64_t address) {
        for (const auto& header : programHeaders) {
            if (header.HeaderType() != ProgramHeaderType::Load ||
                (header.flags & static_cast<uint32_t>(ProgramHeaderFlags::Execute)) == 0 ||
                header.virtualAddress > UINT64_MAX - imageBase ||
                header.memorySize > UINT64_MAX - (header.virtualAddress + imageBase)) {
                continue;
            }
            const uint64_t start = imageBase + header.virtualAddress;
            const uint64_t end = start + header.memorySize;
            if (address >= start && address < end) return true;
        }
        return false;
    };
    auto normalizeFunction = [&](uint64_t value) -> uint64_t {
        if (value == 0 || value == UINT64_MAX) return 0;
        const uint64_t address = runtimeAddress(value);
        if (!isExecutableAddress(address)) {
            throw std::invalid_argument("ELF initializer points outside executable loadable memory: " + std::to_string(address) + ".");
        }
        return address;
    };
    auto readFunctionArray = [&](uint64_t pointer, uint64_t size, std::vector<uint64_t>& functions) {
        if (size == 0) return;
        if (pointer == 0 || size % sizeof(uint64_t) != 0 || size > 16ULL * 1024ULL * 1024ULL) {
            throw std::invalid_argument("ELF initializer array has an invalid address or size.");
        }
        const uint64_t address = runtimeAddress(pointer);
        if (size > UINT64_MAX - address) throw std::overflow_error("ELF initializer array range overflows.");
        for (uint64_t offset = 0; offset < size; offset += sizeof(uint64_t)) {
            uint64_t rawFunction = 0;
            if (!virtualMemory.TryRead(address + offset, reinterpret_cast<uint8_t*>(&rawFunction), sizeof(rawFunction))) {
                throw std::runtime_error("Could not read ELF initializer array entry at " + std::to_string(address + offset) + ".");
            }
            const uint64_t function = normalizeFunction(rawFunction);
            if (function != 0) functions.push_back(function);
        }
    };

    if (dynamic.initFunction != 0) {
        initFunctionEntryPoint = normalizeFunction(dynamic.initFunction);
    }
    if (isMainImage) {
        readFunctionArray(dynamic.preInitArray, dynamic.preInitArraySize, preInitializerFunctions);
    } else if (dynamic.preInitArraySize != 0) {
        LOG_WARNING("LOADER", "Ignoring DT_PREINIT_ARRAY on a non-main image.");
    }
    readFunctionArray(dynamic.initArray, dynamic.initArraySize, initializerFunctions);
    if (dynamic.finiArraySize != 0) {
        readFunctionArray(dynamic.finiArray, dynamic.finiArraySize, finalizerFunctions);
        std::reverse(finalizerFunctions.begin(), finalizerFunctions.end());
    }
    if (dynamic.finiFunction != 0) finalizerFunctions.push_back(normalizeFunction(dynamic.finiFunction));

    LOG_INFO("LOADER", "Initializer metadata: preinit=" + std::to_string(preInitializerFunctions.size()) +
        " init=" + std::to_string(initFunctionEntryPoint != 0) +
        " init_array=" + std::to_string(initializerFunctions.size()));
}

} // namespace Layra::Core::Loader
