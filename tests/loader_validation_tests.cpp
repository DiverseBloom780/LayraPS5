// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/loader/self_loader.h"
#include "core/loader/guest_module.h"
#include "core/loader/guest_tls.h"
#include "core/loader/elf_relocation.h"
#include "core/memory/virtual_memory.h"
#include "core/runtime/layra_runtime.h"
#include "hle/module_manager.h"
#include "hle/hle_dispatch.h"
#include "hle/hle_data_symbols.h"
#include "core/loader/module_registry.h"
#include "hle/dynamic_hle_stubs.h"
#include "hle/generic_tls_resolver.h"
#include "core/cpu/cpu_backend.h"
#include "libs/kernel/guest_filesystem.h"
#include "libs/kernel/kernel_file_exports.h"
#include "libs/kernel/kernel_exports.h"
#include "logging/log.h"
#ifdef _WIN32
#include "core/cpu/cpu_dispatcher.h"
#include "core/cpu/direct_execution_backend.h"
int RunPthreadGuestElfTests();
#endif

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <unordered_map>
#include <stdexcept>
#include <string>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#ifdef _MSC_VER
extern "C" uint64_t LayraHostRegisterProbe();
extern "C" void RunGuestDispatchProbe();
#endif
#endif

namespace {
using namespace Layra::Core;

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

class BufferMemory final : public Memory::IVirtualMemory {
public:
    void Clear() override { regions_.clear(); regionMetadata_.clear(); }
    bool Unmap(uint64_t address, uint64_t size) override {
        auto it = regions_.find(address);
        if (it == regions_.end() || it->second.size() != size) return false;
        regions_.erase(it);
        regionMetadata_.erase(address);
        return true;
    }

    void Map(uint64_t address, uint64_t size, uint64_t, const uint8_t* data,
             size_t dataSize, Loader::ProgramHeaderFlags protection) override {
        if (size > UINT64_MAX - address || dataSize > size || (dataSize != 0 && data == nullptr)) {
            throw std::invalid_argument("invalid fake guest mapping");
        }
        std::vector<uint8_t> bytes(static_cast<size_t>(size));
        if (dataSize != 0) std::memcpy(bytes.data(), data, dataSize);
        auto [it, inserted] = regions_.emplace(address, std::move(bytes));
        if (!inserted) throw std::runtime_error("duplicate fake guest mapping");
        regionMetadata_.emplace(address, Memory::VirtualMemoryRegion(address, size, 0, dataSize, protection));
    }

    bool Protect(uint64_t address, size_t size,
                 Loader::ProgramHeaderFlags protection) override {
        auto it = regions_.find(address);
        if (it == regions_.end() || it->second.size() != size) return false;
        const auto metadata = regionMetadata_.find(address);
        if (metadata != regionMetadata_.end()) metadata->second.protection = protection;
        return true;
    }

    std::vector<Memory::VirtualMemoryRegion> SnapshotRegions() const override {
        std::vector<Memory::VirtualMemoryRegion> result;
        for (const auto& [address, region] : regionMetadata_) result.push_back(region);
        return result;
    }

    bool TryRead(uint64_t address, uint8_t* destination, size_t size) const override {
        if (size == 0) return true;
        if (destination == nullptr) return false;
        auto it = Find(address, size);
        if (it == regions_.end()) return false;
        const size_t offset = static_cast<size_t>(address - it->first);
        std::memcpy(destination, it->second.data() + offset, size);
        return true;
    }

    bool TryWrite(uint64_t address, const uint8_t* source, size_t size) override {
        if (size == 0) return true;
        if (source == nullptr) return false;
        auto it = Find(address, size);
        if (it == regions_.end()) return false;
        const size_t offset = static_cast<size_t>(address - it->first);
        std::memcpy(it->second.data() + offset, source, size);
        return true;
    }

private:
    std::map<uint64_t, std::vector<uint8_t>>::iterator Find(uint64_t address, size_t size) {
        auto it = regions_.upper_bound(address);
        if (it == regions_.begin()) return regions_.end();
        --it;
        const uint64_t regionSize = it->second.size();
        const uint64_t offset = address - it->first;
        if (offset > regionSize || size > regionSize - offset) return regions_.end();
        return it;
    }

    std::map<uint64_t, std::vector<uint8_t>>::const_iterator Find(uint64_t address, size_t size) const {
        auto it = regions_.upper_bound(address);
        if (it == regions_.begin()) return regions_.end();
        --it;
        const uint64_t regionSize = it->second.size();
        const uint64_t offset = address - it->first;
        if (offset > regionSize || size > regionSize - offset) return regions_.end();
        return it;
    }

    std::map<uint64_t, std::vector<uint8_t>> regions_;
    std::map<uint64_t, Memory::VirtualMemoryRegion> regionMetadata_;
};

#ifdef _WIN32
class ControlledFileSystem final : public Layra::HLE::IFileSystem {
public:
    explicit ControlledFileSystem(std::vector<uint8_t> bytes, bool blockRead = false)
        : bytes_(std::move(bytes)), blockRead_(blockRead) {}

    bool Exists(const std::string&) const override { return false; }

    bool TryReadAllBytes(const std::string&, std::vector<uint8_t>& data) const override {
        std::unique_lock<std::mutex> lock(mutex_);
        readEntered_ = true;
        changed_.notify_all();
        if (blockRead_) changed_.wait(lock, [&] { return released_; });
        data = bytes_;
        return true;
    }

    bool WaitForRead(std::chrono::milliseconds timeout) const {
        std::unique_lock<std::mutex> lock(mutex_);
        return changed_.wait_for(lock, timeout, [&] { return readEntered_; });
    }

    void Release() const {
        std::lock_guard<std::mutex> lock(mutex_);
        released_ = true;
        changed_.notify_all();
    }

    void SetBytes(std::vector<uint8_t> bytes) {
        std::lock_guard<std::mutex> lock(mutex_);
        bytes_ = std::move(bytes);
    }

private:
    mutable std::mutex mutex_;
    mutable std::condition_variable changed_;
    mutable bool readEntered_ = false;
    mutable bool released_ = false;
    std::vector<uint8_t> bytes_;
    bool blockRead_;
};
#endif

template <typename T>
void Store(std::vector<uint8_t>& bytes, size_t offset, const T& value) {
    Require(offset <= bytes.size() && sizeof(T) <= bytes.size() - offset, "fixture write out of bounds");
    std::memcpy(bytes.data() + offset, &value, sizeof(T));
}

std::vector<uint8_t> MakeSyntheticElf() {
    using namespace Loader;
    std::vector<uint8_t> bytes(0x1000);

    ElfHeader elf{};
    elf.ident[0] = 0x7f;
    elf.ident[1] = 'E';
    elf.ident[2] = 'L';
    elf.ident[3] = 'F';
    elf.ident[4] = 2;
    elf.ident[5] = 1;
    elf.ident[8] = 2;
    elf.type = 3; // ET_DYN
    elf.machine = 0x3e;
    elf.version = 1;
    elf.entryPoint = 0x80;
    elf.programHeaderOffset = sizeof(ElfHeader);
    elf.headerSize = sizeof(ElfHeader);
    elf.programHeaderEntrySize = sizeof(ProgramHeader);
    elf.programHeaderCount = 2;
    Store(bytes, 0, elf);

    ProgramHeader load{};
    load.type = static_cast<uint32_t>(ProgramHeaderType::Load);
    load.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read | ProgramHeaderFlags::Write | ProgramHeaderFlags::Execute);
    load.offset = 0;
    load.virtualAddress = 0;
    load.fileSize = bytes.size();
    load.memorySize = bytes.size();
    load.alignment = 0x1000;
    Store(bytes, sizeof(ElfHeader), load);

    ProgramHeader dynamicHeader{};
    dynamicHeader.type = static_cast<uint32_t>(ProgramHeaderType::Dynamic);
    dynamicHeader.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read);
    dynamicHeader.virtualAddress = 0x200;

    const std::string stringTable("\0test_export\0", 13);
    const uint64_t stringTableAddress = 0x400;
    const uint64_t symbolTableAddress = 0x500;
    const uint64_t initArrayAddress = 0x620;
    const uint64_t preInitArrayAddress = 0x600;

    Elf64Sym nullSymbol{};
    Elf64Sym exportedSymbol{};
    exportedSymbol.name = 1;
    exportedSymbol.info = 0x11; // STB_GLOBAL | STT_OBJECT
    exportedSymbol.shndx = 1;
    exportedSymbol.value = 0x700;
    exportedSymbol.size = 4;
    Store(bytes, symbolTableAddress, nullSymbol);
    Store(bytes, symbolTableAddress + sizeof(Elf64Sym), exportedSymbol);
    std::memcpy(bytes.data() + stringTableAddress, stringTable.data(), stringTable.size());

    const uint64_t preInitFunctions[] = { 0x150, 0x190 };
    const uint64_t initFunctions[] = { 0x1D0, 0x210 };
    const uint64_t finiFunctions[] = { 0x230, 0x240 };
    std::memcpy(bytes.data() + preInitArrayAddress, preInitFunctions, sizeof(preInitFunctions));
    std::memcpy(bytes.data() + initArrayAddress, initFunctions, sizeof(initFunctions));
    std::memcpy(bytes.data() + 0x640, finiFunctions, sizeof(finiFunctions));

    const ElfDynamicEntry entries[] = {
        { DT_STRTAB_TAG, stringTableAddress },
        { DT_STRSZ_TAG, stringTable.size() },
        { DT_SYMTAB_TAG, symbolTableAddress },
        { DT_SCE_SYMTABSZ_TAG, sizeof(Elf64Sym) * 2 },
        { DT_INIT_TAG, 0x100 },
        { DT_FINI_TAG, 0x260 },
        { DT_PREINIT_ARRAY_TAG, preInitArrayAddress },
        { DT_PREINIT_ARRAYSZ_TAG, sizeof(preInitFunctions) },
        { DT_INIT_ARRAY_TAG, initArrayAddress },
        { DT_INIT_ARRAYSZ_TAG, sizeof(initFunctions) },
        { DT_FINI_ARRAY_TAG, 0x640 },
        { DT_FINI_ARRAYSZ_TAG, sizeof(finiFunctions) },
        { DT_NULL_TAG, 0 }
    };
    dynamicHeader.memorySize = sizeof(entries);
    Store(bytes, sizeof(ElfHeader) + sizeof(ProgramHeader), dynamicHeader);
    std::memcpy(bytes.data() + dynamicHeader.virtualAddress, entries, sizeof(entries));
    return bytes;
}

void WriteAppendDigitFunction(std::vector<uint8_t>& image, uint64_t functionAddress, uint8_t digit) {
    constexpr uint64_t kValueAddress = 0x800;
    uint8_t code[20] = {
        0x8B, 0x05, 0, 0, 0, 0,       // mov eax, [rip + value]
        0x6B, 0xC0, 0x0A,             // imul eax, eax, 10
        0x83, 0xC0, digit,            // add eax, digit
        0x89, 0x05, 0, 0, 0, 0,       // mov [rip + value], eax
        0xC3, 0x90                     // ret; padding
    };
    const int32_t loadDisplacement = static_cast<int32_t>(kValueAddress - (functionAddress + 6));
    const int32_t storeDisplacement = static_cast<int32_t>(kValueAddress - (functionAddress + 18));
    std::memcpy(code + 2, &loadDisplacement, sizeof(loadDisplacement));
    std::memcpy(code + 14, &storeDisplacement, sizeof(storeDisplacement));
    std::memcpy(image.data() + functionAddress, code, sizeof(code));
}

std::vector<uint8_t> MakeRunnableSyntheticElf() {
    auto image = MakeSyntheticElf();
    // The guest entry owns the main image's CRT initializers. Call DT_INIT and
    // both init-array entries exactly once, then return to the host sentinel.
    // Keep the code out of the program-header table at 0x78..0xB0.
    Loader::ElfHeader elf{};
    std::memcpy(&elf, image.data(), sizeof(elf));
    elf.entryPoint = 0x900;
    std::memcpy(image.data(), &elf, sizeof(elf));
    const uint8_t entry[] = {
        0xE8, 0xFB, 0xF7, 0xFF, 0xFF, // call 0x100 (DT_INIT)
        0xE8, 0xC6, 0xF8, 0xFF, 0xFF, // call 0x1D0 (init_array[0])
        0xE8, 0x01, 0xF9, 0xFF, 0xFF, // call 0x210 (init_array[1])
        0xC3
    };
    std::memcpy(image.data() + 0x900, entry, sizeof(entry));
    WriteAppendDigitFunction(image, 0x150, 1); // preinit[0]
    WriteAppendDigitFunction(image, 0x190, 2); // preinit[1]
    WriteAppendDigitFunction(image, 0x100, 3); // DT_INIT
    WriteAppendDigitFunction(image, 0x1D0, 4); // init_array[0]
    WriteAppendDigitFunction(image, 0x210, 5); // init_array[1]
    return image;
}

#ifdef _WIN32
std::vector<uint8_t> MakeRunnableImportElf() {
    using namespace Loader;
    constexpr uint64_t dynamicAddress = 0x300;
    constexpr uint64_t stringTableAddress = 0x500;
    constexpr uint64_t symbolTableAddress = 0x600;
    constexpr uint64_t relocationAddress = 0x700;
    constexpr uint64_t gotAddress = 0x780;
    std::vector<uint8_t> image(0x1000);

    ElfHeader elf{};
    elf.ident[0] = 0x7f; elf.ident[1] = 'E'; elf.ident[2] = 'L'; elf.ident[3] = 'F';
    elf.ident[4] = 2; elf.ident[5] = 1; elf.ident[8] = 2;
    elf.type = 3; elf.machine = 0x3e; elf.version = 1; elf.entryPoint = 0x180;
    elf.programHeaderOffset = sizeof(ElfHeader); elf.headerSize = sizeof(ElfHeader);
    elf.programHeaderEntrySize = sizeof(ProgramHeader); elf.programHeaderCount = 2;
    Store(image, 0, elf);

    ProgramHeader load{};
    load.type = static_cast<uint32_t>(ProgramHeaderType::Load);
    load.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read | ProgramHeaderFlags::Write | ProgramHeaderFlags::Execute);
    load.fileSize = image.size(); load.memorySize = image.size(); load.alignment = 0x1000;
    Store(image, sizeof(ElfHeader), load);

    const std::string strings("\0jqb7HntFQFc\0", 13);
    std::memcpy(image.data() + stringTableAddress, strings.data(), strings.size());
    Elf64Sym symbols[2]{};
    symbols[1].name = 1; symbols[1].info = 0x12; // undefined global function import
    std::memcpy(image.data() + symbolTableAddress, symbols, sizeof(symbols));

    const Elf64Rela relocation{gotAddress, (uint64_t{1} << 32) | R_X86_64_JUMP_SLOT, 0};
    Store(image, relocationAddress, relocation);
    const ElfDynamicEntry dynamicEntries[] = {
        {DT_STRTAB_TAG, stringTableAddress},
        {DT_STRSZ_TAG, strings.size()},
        {DT_SYMTAB_TAG, symbolTableAddress},
        {DT_SCE_SYMTABSZ_TAG, sizeof(symbols)},
        {DT_JMPREL_TAG, relocationAddress},
        {DT_PLTRELSZ_TAG, sizeof(Elf64Rela)},
        {DT_PLTREL_TAG, 7},
        {DT_NULL_TAG, 0}
    };
    ProgramHeader dynamic{};
    dynamic.type = static_cast<uint32_t>(ProgramHeaderType::Dynamic);
    dynamic.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read);
    dynamic.virtualAddress = dynamicAddress;
    dynamic.memorySize = sizeof(dynamicEntries);
    Store(image, sizeof(ElfHeader) + sizeof(ProgramHeader), dynamic);
    std::memcpy(image.data() + dynamicAddress, dynamicEntries, sizeof(dynamicEntries));

    // Entry calls the imported function through its relocated GOT slot.
    const int32_t gotDisplacement = static_cast<int32_t>(gotAddress - (0x180 + 11));
    const uint8_t entry[] = {
        0x48, 0x83, 0xEC, 0x08,             // sub rsp, 8
        0x48, 0x8B, 0x05,
        static_cast<uint8_t>(gotDisplacement),
        static_cast<uint8_t>(gotDisplacement >> 8),
        static_cast<uint8_t>(gotDisplacement >> 16),
        static_cast<uint8_t>(gotDisplacement >> 24), // mov rax, [rip + GOT]
        0xFF, 0xD0,                         // call rax
        0x48, 0x83, 0xC4, 0x08,             // add rsp, 8
        0xC3                                // ret
    };
    std::memcpy(image.data() + 0x180, entry, sizeof(entry));
    return image;
}

struct GuestModuleFixture {
    std::vector<std::string> dependencies;
    std::string exportName;
    std::vector<std::string> imports;
    bool mainImage = false;
    uint8_t initializerDigit = 0;
    bool sceNeededMetadata = false;
    bool hasTls = false;
    bool hasTlsRelocations = false;
    std::string tlsExportName;
    std::string externalTlsName;
    bool packSceMetadata = false;
    bool sceSymbolSuffix = false;
    std::vector<uint8_t> customExportCode;
    std::vector<uint8_t> customInitializerCode;
};

void WriteAppendMainValue(std::vector<uint8_t>& image, uint64_t offset, uint8_t digit) {
    constexpr uint64_t mainValueAddress = 0x0000000800000800ULL;
    std::vector<uint8_t> code{0x48, 0xB8}; // mov rax, imm64
    const auto append64 = [&](uint64_t value, std::vector<uint8_t>& destination) {
        const auto* raw = reinterpret_cast<const uint8_t*>(&value);
        destination.insert(destination.end(), raw, raw + sizeof(value));
    };
    append64(mainValueAddress, code);
    const uint8_t body[] = {0x8B, 0x08, 0x6B, 0xC9, 0x0A, 0x83, 0xC1, digit, 0x48, 0xBA};
    code.insert(code.end(), std::begin(body), std::end(body));
    append64(mainValueAddress, code);
    const uint8_t tail[] = {0x89, 0x0A, 0xC3};
    code.insert(code.end(), std::begin(tail), std::end(tail));
    Require(offset <= image.size() && code.size() <= image.size() - offset, "synthetic module initializer exceeds image");
    std::memcpy(image.data() + offset, code.data(), code.size());
}

std::vector<uint8_t> MakeGuestModuleElf(const GuestModuleFixture& spec) {
    using namespace Loader;
    constexpr uint64_t dynamicAddress = 0x300;
    constexpr uint64_t stringTableAddress = 0x500;
    constexpr uint64_t symbolTableAddress = 0x600;
    constexpr uint64_t relocationAddress = 0x700;
    constexpr uint64_t firstGotAddress = 0x780;
    std::vector<uint8_t> image(0x1000);

    ElfHeader elf{};
    elf.ident[0] = 0x7f; elf.ident[1] = 'E'; elf.ident[2] = 'L'; elf.ident[3] = 'F';
    elf.ident[4] = 2; elf.ident[5] = 1; elf.ident[8] = 2;
    elf.type = 3; elf.machine = 0x3e; elf.version = 1; elf.entryPoint = spec.mainImage ? 0x200 : 0x240;
    elf.programHeaderOffset = sizeof(ElfHeader); elf.headerSize = sizeof(ElfHeader);
    elf.programHeaderEntrySize = sizeof(ProgramHeader); elf.programHeaderCount = spec.hasTls ? 3 : 2;
    Store(image, 0, elf);

    ProgramHeader load{};
    load.type = static_cast<uint32_t>(ProgramHeaderType::Load);
    load.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read | ProgramHeaderFlags::Write | ProgramHeaderFlags::Execute);
    load.fileSize = image.size(); load.memorySize = image.size(); load.alignment = 0x1000;
    Store(image, sizeof(ElfHeader), load);

    std::string strings(1, '\0');
    std::unordered_map<std::string, uint32_t> stringOffsets;
    auto addString = [&](const std::string& value) {
        const auto found = stringOffsets.find(value);
        if (found != stringOffsets.end()) return found->second;
        const uint32_t offset = static_cast<uint32_t>(strings.size());
        strings += value;
        strings.push_back('\0');
        stringOffsets.emplace(value, offset);
        return offset;
    };
    std::vector<ElfDynamicEntry> dynamicEntries;
    for (const auto& dependency : spec.dependencies) {
        const uint32_t nameOffset = addString(dependency);
        if (spec.packSceMetadata) {
            // Retail PS5 dependencies pack module id/version into the high 32
            // bits; only the low half is a DT_STRTAB offset.
            dynamicEntries.push_back({DT_SCE_NEEDED_MODULE_NEXT_TAG,
                0x0001010100000000ULL | nameOffset});
        } else {
            dynamicEntries.push_back({spec.sceNeededMetadata ? DT_SCE_NEEDED_MODULE_TAG : DT_NEEDED_TAG,
                nameOffset});
        }
    }

    std::vector<Elf64Sym> symbols(1);
    const auto symbolName = [&](const std::string& name) {
        return spec.sceSymbolSuffix ? name + "#E#F" : name;
    };
    if (!spec.exportName.empty()) {
        Elf64Sym symbol{};
        symbol.name = addString(symbolName(spec.exportName));
        symbol.info = 0x12; // STB_GLOBAL | STT_FUNC
        symbol.shndx = 1;
        symbol.value = 0x250;
        symbol.size = 6;
        symbols.push_back(symbol);
    }
    uint32_t tlsSymbolIndex = 0;
    if (spec.hasTlsRelocations) {
        Elf64Sym symbol{};
        symbol.name = spec.tlsExportName.empty() ? 0 : addString(spec.tlsExportName);
        symbol.info = 0x16; // STB_GLOBAL | STT_TLS
        symbol.shndx = 1;
        symbol.value = 4;
        symbol.size = 4;
        symbols.push_back(symbol);
        tlsSymbolIndex = static_cast<uint32_t>(symbols.size() - 1);
    } else if (!spec.externalTlsName.empty()) {
        Elf64Sym symbol{};
        symbol.name = addString(spec.externalTlsName);
        symbol.info = 0x16; // STB_GLOBAL | STT_TLS
        symbols.push_back(symbol);
        tlsSymbolIndex = static_cast<uint32_t>(symbols.size() - 1);
    }
    std::vector<uint32_t> importIndices;
    for (const auto& import : spec.imports) {
        Elf64Sym symbol{};
        symbol.name = addString(symbolName(import));
        symbol.info = 0x12;
        symbols.push_back(symbol);
        importIndices.push_back(static_cast<uint32_t>(symbols.size() - 1));
    }

    dynamicEntries.push_back({spec.sceNeededMetadata ? DT_SCE_STRTAB_TAG : DT_STRTAB_TAG, stringTableAddress});
    dynamicEntries.push_back({spec.sceNeededMetadata ? DT_SCE_STRSZ_TAG : DT_STRSZ_TAG, strings.size()});
    dynamicEntries.push_back({DT_SYMTAB_TAG, symbolTableAddress});
    dynamicEntries.push_back({DT_SCE_SYMTABSZ_TAG, symbols.size() * sizeof(Elf64Sym)});

    if (!importIndices.empty()) {
        dynamicEntries.push_back({DT_JMPREL_TAG, relocationAddress});
        dynamicEntries.push_back({DT_PLTRELSZ_TAG, importIndices.size() * sizeof(Elf64Rela)});
        dynamicEntries.push_back({DT_PLTREL_TAG, 7});
    }
    if (spec.hasTlsRelocations || !spec.externalTlsName.empty()) {
        dynamicEntries.push_back({DT_RELA_TAG, relocationAddress + 0x40});
        dynamicEntries.push_back({DT_RELASZ_TAG, 3 * sizeof(Elf64Rela)});
        dynamicEntries.push_back({DT_RELAENT_TAG, sizeof(Elf64Rela)});
    }
    if (spec.mainImage) {
        dynamicEntries.push_back({DT_INIT_ARRAY_TAG, 0x400});
        dynamicEntries.push_back({DT_INIT_ARRAYSZ_TAG, sizeof(uint64_t)});
    } else if (spec.initializerDigit != 0 || !spec.customInitializerCode.empty()) {
        dynamicEntries.push_back({DT_INIT_TAG, 0x280});
    }
    dynamicEntries.push_back({DT_NULL_TAG, 0});

    for (size_t index = 0; index < importIndices.size(); ++index) {
        const Elf64Rela relocation{firstGotAddress + index * sizeof(uint64_t),
            (static_cast<uint64_t>(importIndices[index]) << 32) | R_X86_64_JUMP_SLOT, 0};
        Store(image, relocationAddress + index * sizeof(Elf64Rela), relocation);
    }
    if (spec.hasTlsRelocations || !spec.externalTlsName.empty()) {
        const uint64_t dtpmodIndex = spec.externalTlsName.empty() ? 0 : tlsSymbolIndex;
        const uint64_t offsetSymbolIndex = spec.externalTlsName.empty() ? tlsSymbolIndex : tlsSymbolIndex;
        const Elf64Rela relocations[] = {
            {0x790, (dtpmodIndex << 32) | R_X86_64_DTPMOD64, 0},
            {0x798, (offsetSymbolIndex << 32) | R_X86_64_DTPOFF64, 2},
            {0x7A0, (offsetSymbolIndex << 32) | R_X86_64_TPOFF64, 2},
        };
        std::memcpy(image.data() + relocationAddress + 0x40, relocations, sizeof(relocations));
    }
    std::memcpy(image.data() + stringTableAddress, strings.data(), strings.size());
    std::memcpy(image.data() + symbolTableAddress, symbols.data(), symbols.size() * sizeof(Elf64Sym));
    std::memcpy(image.data() + dynamicAddress, dynamicEntries.data(), dynamicEntries.size() * sizeof(ElfDynamicEntry));
    ProgramHeader dynamic{};
    dynamic.type = static_cast<uint32_t>(ProgramHeaderType::Dynamic);
    dynamic.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read);
    dynamic.virtualAddress = dynamicAddress;
    dynamic.memorySize = dynamicEntries.size() * sizeof(ElfDynamicEntry);
    Store(image, sizeof(ElfHeader) + sizeof(ProgramHeader), dynamic);
    if (spec.hasTls) {
        const uint8_t tlsTemplate[] = {0xA1, 0xB2, 0xC3, 0xD4};
        std::memcpy(image.data() + 0x900, tlsTemplate, sizeof(tlsTemplate));
        ProgramHeader tls{};
        tls.type = static_cast<uint32_t>(ProgramHeaderType::Tls);
        tls.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read);
        tls.offset = 0x900; tls.virtualAddress = 0x900; tls.fileSize = sizeof(tlsTemplate);
        tls.memorySize = 16; tls.alignment = 16;
        Store(image, sizeof(ElfHeader) + 2 * sizeof(ProgramHeader), tls);
    }

    if (spec.mainImage) {
        const int32_t firstDisplacement = static_cast<int32_t>(firstGotAddress - (0x204 + 7));
        const int32_t secondDisplacement = static_cast<int32_t>(firstGotAddress + 8 - (0x219 + 7));
        uint8_t code[] = {
            0x48, 0x83, 0xEC, 0x08,
            0x48, 0x8B, 0x05, static_cast<uint8_t>(firstDisplacement), static_cast<uint8_t>(firstDisplacement >> 8),
                static_cast<uint8_t>(firstDisplacement >> 16), static_cast<uint8_t>(firstDisplacement >> 24),
            0xFF, 0xD0,
            0x48, 0xBA, 0, 0, 0, 0, 0, 0, 0, 0,
            0x89, 0x02,
            0x48, 0x8B, 0x05, static_cast<uint8_t>(secondDisplacement), static_cast<uint8_t>(secondDisplacement >> 8),
                static_cast<uint8_t>(secondDisplacement >> 16), static_cast<uint8_t>(secondDisplacement >> 24),
            0xFF, 0xD0,
            0x48, 0xBA, 0, 0, 0, 0, 0, 0, 0, 0,
            0x89, 0x02,
            0x48, 0x83, 0xC4, 0x08, 0xC3
        };
        constexpr uint64_t guestResult = 0x0000000800000804ULL;
        constexpr uint64_t hleResult = 0x0000000800000808ULL;
        std::memcpy(code + 15, &guestResult, sizeof(guestResult));
        std::memcpy(code + 36, &hleResult, sizeof(hleResult));
        std::memcpy(image.data() + 0x200, code, sizeof(code));
        const uint64_t mainInitializer = 0x280;
        Store(image, 0x400, mainInitializer);
    } else {
        image[0x240] = 0xC3;
        if (!spec.exportName.empty()) {
            if (!spec.customExportCode.empty()) {
                Require(spec.customExportCode.size() <= 0x280 - 0x250,
                    "synthetic custom export code exceeds the export slot");
                std::memcpy(image.data() + 0x250, spec.customExportCode.data(),
                    spec.customExportCode.size());
            } else {
                const uint8_t guestFunction[] = {0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3};
                std::memcpy(image.data() + 0x250, guestFunction, sizeof(guestFunction));
            }
        }
        if (!spec.customInitializerCode.empty()) {
            Require(spec.customInitializerCode.size() <= 0x300 - 0x280,
                "synthetic custom initializer code exceeds the DT_INIT slot");
            std::memcpy(image.data() + 0x280, spec.customInitializerCode.data(),
                spec.customInitializerCode.size());
        } else if (spec.initializerDigit != 0) {
            WriteAppendMainValue(image, 0x280, spec.initializerDigit);
        }
    }
    if (spec.mainImage) WriteAppendMainValue(image, 0x280, spec.initializerDigit);
    return image;
}

struct DataImportRelocation {
    uint64_t target = 0;
    uint32_t symbol = 0;
    uint32_t type = 0;
    int64_t addend = 0;
};

/// Builds a minimal ET_DYN image whose symbol table has, in order:
/// 1 = f7uOxY9mM1U (known STT_OBJECT), 2 = unknown_object (STT_OBJECT),
/// 3 = unknown_func (STT_FUNC), 4 = _ZTV7Example (STT_OBJECT),
/// 5 = known_func (STT_FUNC). The caller supplies the relocations so the same
/// image can exercise data binding and narrow-relocation rejection.
std::vector<uint8_t> MakeDataImportElf(const std::vector<DataImportRelocation>& relocations) {
    using namespace Loader;
    constexpr uint64_t dynamicAddress = 0x300;
    constexpr uint64_t stringTableAddress = 0x500;
    constexpr uint64_t symbolTableAddress = 0x600;
    constexpr uint64_t relocationAddress = 0x700;
    std::vector<uint8_t> image(0x1000);

    ElfHeader elf{};
    elf.ident[0] = 0x7f; elf.ident[1] = 'E'; elf.ident[2] = 'L'; elf.ident[3] = 'F';
    elf.ident[4] = 2; elf.ident[5] = 1; elf.ident[8] = 2;
    elf.type = 3; elf.machine = 0x3e; elf.version = 1; elf.entryPoint = 0x200;
    elf.programHeaderOffset = sizeof(ElfHeader); elf.headerSize = sizeof(ElfHeader);
    elf.programHeaderEntrySize = sizeof(ProgramHeader); elf.programHeaderCount = 2;
    Store(image, 0, elf);

    ProgramHeader load{};
    load.type = static_cast<uint32_t>(ProgramHeaderType::Load);
    load.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read |
        ProgramHeaderFlags::Write | ProgramHeaderFlags::Execute);
    load.fileSize = image.size(); load.memorySize = image.size(); load.alignment = 0x1000;
    Store(image, sizeof(ElfHeader), load);

    std::string strings(1, '\0');
    auto addString = [&](const std::string& value) {
        const uint32_t offset = static_cast<uint32_t>(strings.size());
        strings += value;
        strings.push_back('\0');
        return offset;
    };
    std::vector<Elf64Sym> symbols(1);
    auto addSymbol = [&](const std::string& name, uint8_t info, uint64_t size) {
        Elf64Sym symbol{};
        symbol.name = addString(name);
        symbol.info = info;
        symbol.shndx = 0;
        symbol.size = size;
        symbols.push_back(symbol);
    };
    addSymbol("f7uOxY9mM1U", 0x11, 8);
    addSymbol("unknown_object", 0x11, 24);
    addSymbol("unknown_func", 0x12, 0);
    addSymbol("_ZTV7Example", 0x11, 24);
    addSymbol("known_func", 0x12, 0);

    for (size_t index = 0; index < relocations.size(); ++index) {
        const Elf64Rela relocation{relocations[index].target,
            (static_cast<uint64_t>(relocations[index].symbol) << 32) | relocations[index].type,
            relocations[index].addend};
        Store(image, relocationAddress + index * sizeof(Elf64Rela), relocation);
    }
    const ElfDynamicEntry dynamicEntries[] = {
        {DT_STRTAB_TAG, stringTableAddress},
        {DT_STRSZ_TAG, strings.size()},
        {DT_SYMTAB_TAG, symbolTableAddress},
        {DT_SCE_SYMTABSZ_TAG, symbols.size() * sizeof(Elf64Sym)},
        {DT_RELA_TAG, relocationAddress},
        {DT_RELASZ_TAG, relocations.size() * sizeof(Elf64Rela)},
        {DT_RELAENT_TAG, sizeof(Elf64Rela)},
        {DT_NULL_TAG, 0}
    };
    ProgramHeader dynamic{};
    dynamic.type = static_cast<uint32_t>(ProgramHeaderType::Dynamic);
    dynamic.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read);
    dynamic.virtualAddress = dynamicAddress;
    dynamic.memorySize = sizeof(dynamicEntries);
    Store(image, sizeof(ElfHeader) + sizeof(ProgramHeader), dynamic);
    std::memcpy(image.data() + dynamicAddress, dynamicEntries, sizeof(dynamicEntries));
    std::memcpy(image.data() + stringTableAddress, strings.data(), strings.size());
    std::memcpy(image.data() + symbolTableAddress, symbols.data(),
                symbols.size() * sizeof(Elf64Sym));
    image[0x200] = 0xC3;
    return image;
}

void TestImportedDataSymbolBinding() {
    using namespace Loader;
    BufferMemory memory;
    Layra::HLE::HleDataSymbols symbols;
    std::string error;
    Layra::HLE::ModuleManager modules;
    Loader::SelfLoader loader(&symbols);
    // The runtime clears guest memory before it seeds the HLE data page, then
    // loads the main image into the existing space. Mirror that order so the
    // data page survives the load.
    loader.BeginProcessLoad(memory);
    Require(symbols.Initialize(memory, "eboot.bin", error),
            "HLE data page init failed: " + error);
    const auto image = loader.LoadMainIntoExisting(MakeDataImportElf({
        {0x780, 1, R_X86_64_GLOB_DAT, 0},  // known stack guard
        {0x788, 2, R_X86_64_GLOB_DAT, 0},  // unknown STT_OBJECT
        {0x790, 3, R_X86_64_JUMP_SLOT, 0}, // unknown STT_FUNC
        {0x798, 4, R_X86_64_64, 0},        // C++ vtable object
        {0x7A8, 1, R_X86_64_JUMP_SLOT, 0}, // known data NID called as a function
        {0x7B0, 5, R_X86_64_GLOB_DAT, 0},  // function through a data relocation
    }), memory, modules, nullptr, "", {}, {}, "eboot.bin");
    const uint64_t base = image->ImageBase();
    const auto readU64 = [&](uint64_t address) {
        uint64_t value = 0;
        Require(memory.TryRead(address, reinterpret_cast<uint8_t*>(&value), sizeof(value)),
                "relocated GOT slot is unreadable");
        return value;
    };
    const auto requireStub = [&](uint64_t address, const char* what) {
        uint8_t bytes[2] = {};
        Require(memory.TryRead(address, bytes, sizeof(bytes)) &&
                bytes[0] == 0x0F && bytes[1] == 0x0B,
                std::string(what) + " was not bound to a callable UD2 stub");
    };

    uint64_t guardAddress = 0;
    Require(symbols.TryGetAddress(Layra::HLE::HleDataSymbols::kStackGuardNid, guardAddress),
            "stack guard address was not registered");
    Require(readU64(base + 0x780) == guardAddress,
            "known data import did not bind the HLE object address");
    Require(readU64(guardAddress) == Layra::HLE::HleDataSymbols::kGuardValue,
            "bound stack guard object was not seeded");

    const uint64_t objectAddress = readU64(base + 0x788);
    Require(objectAddress >= Layra::HLE::HleDataSymbols::kBaseAddress + 0xA00 &&
            objectAddress != guardAddress,
            "unknown object did not get a distinct guest data address");
    uint8_t objectByte = 1;
    Require(memory.TryRead(objectAddress, &objectByte, 1) && objectByte == 0,
            "unknown object was not zero-filled");
    uint64_t stableAddress = 0;
    Require(symbols.EnsureDataObject("unknown_object", 24, stableAddress) &&
            stableAddress == objectAddress,
            "object address was not stable across imports");

    requireStub(readU64(base + 0x790), "unknown function import");
    const uint64_t vtableAddress = readU64(base + 0x798);
    Require(vtableAddress != objectAddress && vtableAddress != guardAddress,
            "C++ vtable object reused another data object");
    uint8_t vtableByte = 1;
    Require(memory.TryRead(vtableAddress, &vtableByte, 1) && vtableByte == 0,
            "C++ vtable object was not zero-filled");
    requireStub(readU64(base + 0x7A8), "known data NID in a JUMP_SLOT");
    requireStub(readU64(base + 0x7B0), "function import in a data relocation");
}

void TestImportedDataSymbolNarrowRelocationRejected() {
    using namespace Loader;
    for (const uint32_t type : {R_X86_64_32, R_X86_64_32S}) {
        BufferMemory memory;
        Layra::HLE::HleDataSymbols symbols;
        std::string error;
        Require(symbols.Initialize(memory, "eboot.bin", error),
                "HLE data page init failed: " + error);
        Layra::HLE::ModuleManager modules;
        Loader::SelfLoader loader(&symbols);
        loader.BeginProcessLoad(memory);
        Require(symbols.Initialize(memory, "eboot.bin", error),
                "HLE data page init failed: " + error);
        bool rejected = false;
        std::string message;
        try {
            (void)loader.LoadMainIntoExisting(MakeDataImportElf({{0x780, 2, type, 0}}),
                memory, modules, nullptr, "", {}, {}, "eboot.bin");
        } catch (const std::exception& exception) {
            rejected = true;
            message = exception.what();
        }
        Require(rejected &&
                message.find("32-bit ELF relocation value is out of range") != std::string::npos,
                "narrow data relocation was not rejected: " + message);
    }
}

void WriteMultiModuleFixture(const std::filesystem::path& path, const std::vector<uint8_t>& bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    Require(file.is_open(), "could not create synthetic guest fixture: " + path.string());
    file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    Require(file.good(), "could not write synthetic guest fixture: " + path.string());
}

#ifdef _WIN32
class RuntimeTlsCodeBuilder {
public:
    struct Access { std::string symbol; uint64_t offset; };
    RuntimeTlsCodeBuilder(uint64_t codeOffset, uint64_t mainImageBase)
        : codeOffset_(codeOffset), mainImageBase_(mainImageBase) {}

    void CheckTls(const std::string& symbol, uint64_t offset, uint32_t expected) {
        LoadTlsAddress(symbol, offset);
        Append({0x64, 0x41, 0x8B, 0x03}); // mov eax, dword ptr fs:[r11]
        Append({0x3D}); Append32(expected); // cmp eax, expected
        BranchToFailure();
    }
    void RecordTlsValue(const std::string& symbol, uint64_t offset, uint32_t markerIndex) {
        LoadTlsAddress(symbol, offset);
        Append({0x64, 0x41, 0x8B, 0x03}); // mov eax, dword ptr fs:[r11]
        StoreEaxAtMarker(markerIndex);
    }
    void WriteTls(const std::string& symbol, uint64_t offset, uint32_t value) {
        LoadTlsAddress(symbol, offset);
        Append({0xB8}); Append32(value); // mov eax, value
        Append({0x64, 0x41, 0x89, 0x03}); // mov dword ptr fs:[r11], eax
    }
    void CheckStage(uint32_t expected) {
        Append({0x49, 0xBA}); Append64(mainImageBase_ + 0xD00); // mov r10, stage address
        Append({0x41, 0x8B, 0x02, 0x3D}); Append32(expected); // cmp dword ptr [r10], expected
        BranchToFailure();
    }
    void SetStage(uint32_t value) {
        Append({0x49, 0xBA}); Append64(mainImageBase_ + 0xD00); // mov r10, stage address
        Append({0x41, 0xC7, 0x02}); Append32(value); // mov dword ptr [r10], value
    }
    void RecordTlsValueToMarker(uint32_t markerIndex) {
        StoreEaxAtMarker(markerIndex);
    }
    void CallAbsolute(uint64_t target) {
        const uint64_t instructionEnd = codeOffset_ + bytes_.size() + 5;
        Append({0xE8});
        Append32(static_cast<uint32_t>(target - instructionEnd));
    }
    void CallHleImport(uint64_t gotAddress) {
        Append({0x48, 0x83, 0xEC, 0x08}); // align stack before the call
        const uint64_t instructionEnd = codeOffset_ + bytes_.size() + 7;
        Append({0x48, 0x8B, 0x05}); Append32(static_cast<uint32_t>(gotAddress - instructionEnd));
        Append({0xFF, 0xD0}); // call rax (real dispatcher HLE stub)
        Append({0x48, 0x83, 0xC4, 0x08});
    }
    std::vector<uint8_t> Finish() {
        Append({0x31, 0xC0, 0xC3}); // success: xor eax,eax; ret
        const size_t failureOffset = bytes_.size();
        Append({0x0F, 0x0B}); // failure: UD2 propagates through native guest dispatch
        for (const size_t displacementOffset : failureBranches_) {
            const int64_t delta = static_cast<int64_t>(failureOffset) -
                static_cast<int64_t>(displacementOffset + sizeof(int32_t));
            const int32_t encoded = static_cast<int32_t>(delta);
            std::memcpy(bytes_.data() + displacementOffset, &encoded, sizeof(encoded));
        }
        return bytes_;
    }
    const std::vector<Access>& Accesses() const { return accesses_; }

private:
    static constexpr uint64_t kTlsSlotBase = 0x900;
    void Append(std::initializer_list<uint8_t> bytes) { bytes_.insert(bytes_.end(), bytes); }
    void Append32(uint32_t value) {
        const auto* bytes = reinterpret_cast<const uint8_t*>(&value);
        bytes_.insert(bytes_.end(), bytes, bytes + sizeof(value));
    }
    void Append64(uint64_t value) {
        const auto* bytes = reinterpret_cast<const uint8_t*>(&value);
        bytes_.insert(bytes_.end(), bytes, bytes + sizeof(value));
    }
    void LoadTlsAddress(const std::string& symbol, uint64_t offset) {
        auto it = std::find_if(accesses_.begin(), accesses_.end(), [&](const auto& access) {
            return access.symbol == symbol && access.offset == offset;
        });
        if (it == accesses_.end()) {
            accesses_.push_back({symbol, offset});
            it = std::prev(accesses_.end());
        }
        const uint64_t target = kTlsSlotBase +
            static_cast<uint64_t>(std::distance(accesses_.begin(), it)) * sizeof(uint64_t);
        const uint64_t instructionEnd = codeOffset_ + bytes_.size() + 7;
        Append({0x4C, 0x8B, 0x1D}); // mov r11, qword ptr [rip + TPOFF relocation]
        Append32(static_cast<uint32_t>(target - instructionEnd));
    }
    void BranchToFailure() {
        Append({0x0F, 0x85}); // jne rel32
        failureBranches_.push_back(bytes_.size());
        Append32(0);
    }
    void StoreEaxAtMarker(uint32_t markerIndex) {
        Append({0x49, 0xBA}); Append64(mainImageBase_ + 0xD04 + markerIndex * 4ULL);
        Append({0x41, 0x89, 0x02}); // mov dword ptr [r10], eax
    }

    uint64_t codeOffset_;
    uint64_t mainImageBase_;
    std::vector<uint8_t> bytes_;
    std::vector<Access> accesses_;
    std::vector<size_t> failureBranches_;
};

struct RuntimeTlsElfSpec {
    std::vector<std::string> dependencies;
    std::string ownTlsSymbol;
    uint32_t initializedTlsValue = 0;
    uint64_t tlsAlignment = 16;
    std::vector<uint8_t> initializerCode;
    std::vector<RuntimeTlsCodeBuilder::Access> initializerAccesses;
    std::vector<uint8_t> entryCode;
    std::vector<RuntimeTlsCodeBuilder::Access> entryAccesses;
    bool mainImage = false;
    std::string hleImport;
};

std::vector<uint8_t> MakeRuntimeTlsElf(const RuntimeTlsElfSpec& spec) {
    using namespace Loader;
    constexpr uint64_t imageSize = 0x2000;
    constexpr uint64_t dynamicAddress = 0x300;
    constexpr uint64_t stringTableAddress = 0x400;
    constexpr uint64_t symbolTableAddress = 0x500;
    constexpr uint64_t initArrayAddress = 0x480;
    constexpr uint64_t tlsRelocationAddress = 0x700;
    constexpr uint64_t pltRelocationAddress = 0x7C0;
    constexpr uint64_t gotAddress = 0x880;
    constexpr uint64_t tlsSlotAddress = 0x900;
    constexpr uint64_t initializerAddress = 0xB00;
    constexpr uint64_t entryAddress = 0x200;
    constexpr uint64_t tlsTemplateAddress = 0xF00;
    std::vector<uint8_t> image(imageSize);

    ElfHeader elf{};
    elf.ident[0] = 0x7F; elf.ident[1] = 'E'; elf.ident[2] = 'L'; elf.ident[3] = 'F';
    elf.ident[4] = 2; elf.ident[5] = 1; elf.ident[8] = 2;
    elf.type = 3; elf.machine = 0x3E; elf.version = 1;
    elf.entryPoint = spec.mainImage ? entryAddress : 0x240;
    elf.programHeaderOffset = sizeof(ElfHeader); elf.headerSize = sizeof(ElfHeader);
    elf.programHeaderEntrySize = sizeof(ProgramHeader); elf.programHeaderCount = 3;
    Store(image, 0, elf);

    ProgramHeader load{};
    load.type = static_cast<uint32_t>(ProgramHeaderType::Load);
    load.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read | ProgramHeaderFlags::Write | ProgramHeaderFlags::Execute);
    load.fileSize = image.size(); load.memorySize = image.size(); load.alignment = 0x1000;
    Store(image, sizeof(ElfHeader), load);

    std::string strings(1, '\0');
    std::unordered_map<std::string, uint32_t> stringOffsets;
    auto addString = [&](const std::string& value) {
        auto found = stringOffsets.find(value);
        if (found != stringOffsets.end()) return found->second;
        const uint32_t offset = static_cast<uint32_t>(strings.size());
        strings += value; strings.push_back('\0'); stringOffsets.emplace(value, offset);
        return offset;
    };
    std::vector<Elf64Sym> symbols(1);
    std::unordered_map<std::string, uint32_t> symbolIndices;
    auto addTlsSymbol = [&](const std::string& name, bool defined) {
        if (symbolIndices.contains(name)) return symbolIndices.at(name);
        Elf64Sym symbol{};
        symbol.name = addString(name); symbol.info = 0x16; // STB_GLOBAL | STT_TLS
        symbol.shndx = defined ? 1 : 0; symbol.value = 0; symbol.size = 8;
        symbols.push_back(symbol);
        const uint32_t index = static_cast<uint32_t>(symbols.size() - 1);
        symbolIndices.emplace(name, index);
        return index;
    };
    addTlsSymbol(spec.ownTlsSymbol, true);
    std::vector<RuntimeTlsCodeBuilder::Access> accesses = spec.initializerAccesses;
    accesses.insert(accesses.end(), spec.entryAccesses.begin(), spec.entryAccesses.end());
    std::vector<RuntimeTlsCodeBuilder::Access> uniqueAccesses;
    for (const auto& access : accesses) {
        if (std::none_of(uniqueAccesses.begin(), uniqueAccesses.end(), [&](const auto& known) {
                return known.symbol == access.symbol && known.offset == access.offset;
            })) uniqueAccesses.push_back(access);
        addTlsSymbol(access.symbol, access.symbol == spec.ownTlsSymbol);
    }
    std::vector<uint32_t> importIndices;
    if (!spec.hleImport.empty()) {
        Elf64Sym import{};
        import.name = addString(spec.hleImport); import.info = 0x12; // STB_GLOBAL | STT_FUNC
        symbols.push_back(import);
        importIndices.push_back(static_cast<uint32_t>(symbols.size() - 1));
    }

    std::vector<ElfDynamicEntry> dynamic;
    for (const auto& dependency : spec.dependencies) dynamic.push_back({DT_NEEDED_TAG, addString(dependency)});
    dynamic.push_back({DT_STRTAB_TAG, stringTableAddress});
    dynamic.push_back({DT_STRSZ_TAG, strings.size()});
    dynamic.push_back({DT_SYMTAB_TAG, symbolTableAddress});
    dynamic.push_back({DT_SCE_SYMTABSZ_TAG, symbols.size() * sizeof(Elf64Sym)});
    if (!uniqueAccesses.empty()) {
        dynamic.push_back({DT_RELA_TAG, tlsRelocationAddress});
        dynamic.push_back({DT_RELASZ_TAG, uniqueAccesses.size() * sizeof(Elf64Rela)});
        dynamic.push_back({DT_RELAENT_TAG, sizeof(Elf64Rela)});
    }
    if (!importIndices.empty()) {
        dynamic.push_back({DT_JMPREL_TAG, pltRelocationAddress});
        dynamic.push_back({DT_PLTRELSZ_TAG, importIndices.size() * sizeof(Elf64Rela)});
        dynamic.push_back({DT_PLTREL_TAG, 7});
    }
    if (spec.mainImage) {
        dynamic.push_back({DT_INIT_ARRAY_TAG, initArrayAddress});
        dynamic.push_back({DT_INIT_ARRAYSZ_TAG, sizeof(uint64_t)});
    } else {
        dynamic.push_back({DT_INIT_TAG, initializerAddress});
    }
    dynamic.push_back({DT_NULL_TAG, 0});

    for (size_t i = 0; i < uniqueAccesses.size(); ++i) {
        const auto symbolIndex = symbolIndices.at(uniqueAccesses[i].symbol);
        const Elf64Rela relocation{tlsSlotAddress + i * sizeof(uint64_t),
            (static_cast<uint64_t>(symbolIndex) << 32) | R_X86_64_TPOFF64,
            static_cast<int64_t>(uniqueAccesses[i].offset)};
        Store(image, tlsRelocationAddress + i * sizeof(Elf64Rela), relocation);
    }
    if (!importIndices.empty()) {
        const Elf64Rela relocation{gotAddress,
            (static_cast<uint64_t>(importIndices.front()) << 32) | R_X86_64_JUMP_SLOT, 0};
        Store(image, pltRelocationAddress, relocation);
    }
    std::memcpy(image.data() + stringTableAddress, strings.data(), strings.size());
    std::memcpy(image.data() + symbolTableAddress, symbols.data(), symbols.size() * sizeof(Elf64Sym));
    std::memcpy(image.data() + dynamicAddress, dynamic.data(), dynamic.size() * sizeof(ElfDynamicEntry));
    ProgramHeader dynamicHeader{};
    dynamicHeader.type = static_cast<uint32_t>(ProgramHeaderType::Dynamic);
    dynamicHeader.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read);
    dynamicHeader.virtualAddress = dynamicAddress; dynamicHeader.memorySize = dynamic.size() * sizeof(ElfDynamicEntry);
    Store(image, sizeof(ElfHeader) + sizeof(ProgramHeader), dynamicHeader);
    ProgramHeader tls{};
    tls.type = static_cast<uint32_t>(ProgramHeaderType::Tls);
    tls.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read);
    tls.offset = tlsTemplateAddress; tls.virtualAddress = tlsTemplateAddress;
    tls.fileSize = sizeof(uint32_t); tls.memorySize = 16; tls.alignment = spec.tlsAlignment;
    Store(image, sizeof(ElfHeader) + 2 * sizeof(ProgramHeader), tls);
    Store(image, tlsTemplateAddress, spec.initializedTlsValue);
    if (spec.mainImage) {
        const uint64_t initializer = initializerAddress;
        Store(image, initArrayAddress, initializer);
        std::memcpy(image.data() + entryAddress, spec.entryCode.data(), spec.entryCode.size());
    }
    std::memcpy(image.data() + initializerAddress, spec.initializerCode.data(), spec.initializerCode.size());
    return image;
}
#endif

void RequireGuestImageReleased();

void TestMultiModuleGuestExecution() {
    const auto root = std::filesystem::current_path() / "layra_phase3b_modules";
    std::filesystem::create_directories(root);
    const auto mainPath = root / "eboot.bin";
    WriteMultiModuleFixture(root / "libshared.so", MakeGuestModuleElf({{}, {}, {}, false, 1}));
    WriteMultiModuleFixture(root / "liba.so", MakeGuestModuleElf({{"libshared.so"}, "guest_func", {}, false, 2}));
    WriteMultiModuleFixture(root / "libb.so", MakeGuestModuleElf({{"libshared.so"}, {}, {}, false, 3}));
    WriteMultiModuleFixture(mainPath, MakeGuestModuleElf({{"liba.so", "libb.so"}, {}, {"guest_func", "WB66evu8bsU"}, true, 4}));

    try {
        for (int iteration = 0; iteration < 5; ++iteration) {
            auto runtime = Runtime::LayraRuntime::CreateDefault();
            runtime->SetModuleSearchPaths({root.string()});
            const auto result = runtime->Run(mainPath.string());
            Require(result == Layra::HLE::OrbisGen2Result::ORBIS_GEN2_OK,
                "synthetic multi-module guest did not complete successfully");
            uint32_t initializerOrder = 0;
            uint32_t guestReturn = 0;
            uint32_t hleReturn = 1;
            auto memory = runtime->GetVirtualMemory();
            constexpr uint64_t mainBase = 0x0000000800000000ULL;
            Require(memory->TryRead(mainBase + 0x800, reinterpret_cast<uint8_t*>(&initializerOrder), sizeof(initializerOrder)),
                "could not read multi-module initializer order");
            Require(memory->TryRead(mainBase + 0x804, reinterpret_cast<uint8_t*>(&guestReturn), sizeof(guestReturn)),
                "could not read cross-module return value");
            Require(memory->TryRead(mainBase + 0x808, reinterpret_cast<uint8_t*>(&hleReturn), sizeof(hleReturn)),
                "could not read HLE return value");
            // The main image's initializer is guest-driven and is not run by
            // the runtime before entry. Only the three dependency digits are
            // expected here.
            Require(initializerOrder == 123, "dependency initializers were not ordered or deduplicated correctly");
            Require(guestReturn == 7, "cross-module JUMP_SLOT relocation did not call the guest export");
            Require(hleReturn == 0, "supported HLE import did not return its expected synthetic result");
            const auto modules = runtime->GuestModules();
            Require(modules.size() == 4, "shared guest dependency was loaded more than once or omitted");
            Require(std::all_of(modules.begin(), modules.end(), [](const auto& module) {
                return module.state == Loader::GuestModuleState::Initialized;
            }), "one or more guest modules did not reach Initialized state");
            const auto mainModule = std::find_if(modules.begin(), modules.end(), [](const auto& module) {
                return module.name == "eboot.bin";
            });
            Require(mainModule != modules.end() && mainModule->imports.size() == 2 &&
                    mainModule->imports[0].resolution == Loader::ImportResolutionKind::GuestModule &&
                    mainModule->imports[0].providerModule == "liba.so" &&
                    mainModule->imports[1].resolution == Loader::ImportResolutionKind::HleExport &&
                    mainModule->imports[1].libraryName == "libKernel",
                "guest and HLE import identities were not retained in module metadata");
            memory.reset();
            runtime.reset();
            RequireGuestImageReleased();
        }
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
        throw;
    }
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
}

void TestModuleInitializerCrossModuleHleDispatch() {
    using Runtime::ExecutionOutcome;
    const auto root = std::filesystem::current_path() / "layra_module_init_cross_hle";
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    std::filesystem::create_directories(root);
    try {
        // Module B exports callback_func, which calls its HLE import
        // pO96TwzOm5E (sceKernelGetDirectMemorySize) through its GOT slot.
        std::vector<uint8_t> callback = {
            0x48, 0x83, 0xEC, 0x08,             // sub rsp, 8
            0x48, 0x8B, 0x05, 0, 0, 0, 0,       // mov rax, [rip + GOT]
            0xFF, 0xD0,                         // call rax
            0x48, 0x83, 0xC4, 0x08,             // add rsp, 8
            0xC3                                // ret
        };
        const int32_t gotDisplacement = static_cast<int32_t>(0x780 - (0x250 + 11));
        std::memcpy(callback.data() + 7, &gotDisplacement, sizeof(gotDisplacement));
        GuestModuleFixture moduleBSpec;
        moduleBSpec.exportName = "callback_func";
        moduleBSpec.imports = {"pO96TwzOm5E"};
        moduleBSpec.customExportCode = callback;

        // Module A's DT_INIT calls B's callback through its guest import GOT
        // slot and stores the 64-bit HLE return value at A+0x900.
        std::vector<uint8_t> initializer = {
            0x48, 0x83, 0xEC, 0x08,             // sub rsp, 8
            0x48, 0x8B, 0x05, 0, 0, 0, 0,       // mov rax, [rip + GOT]
            0xFF, 0xD0,                         // call rax
            0x48, 0x83, 0xC4, 0x08,             // add rsp, 8
            0x48, 0x89, 0x05, 0, 0, 0, 0,       // mov [rip + result], rax
            0xC3                                // ret
        };
        const int32_t callbackDisplacement = static_cast<int32_t>(0x780 - (0x280 + 11));
        const int32_t resultDisplacement = static_cast<int32_t>(0x900 - (0x280 + 24));
        std::memcpy(initializer.data() + 7, &callbackDisplacement, sizeof(callbackDisplacement));
        std::memcpy(initializer.data() + 20, &resultDisplacement, sizeof(resultDisplacement));
        GuestModuleFixture moduleASpec;
        moduleASpec.dependencies = {"libb.so"};
        moduleASpec.imports = {"callback_func"};
        moduleASpec.customInitializerCode = initializer;

        GuestModuleFixture mainSpec;
        mainSpec.dependencies = {"liba.so"};
        mainSpec.imports = {"pO96TwzOm5E", "WB66evu8bsU"};
        mainSpec.mainImage = true;

        WriteMultiModuleFixture(root / "libb.so", MakeGuestModuleElf(moduleBSpec));
        WriteMultiModuleFixture(root / "liba.so", MakeGuestModuleElf(moduleASpec));
        const auto mainPath = root / "eboot.bin";
        WriteMultiModuleFixture(mainPath, MakeGuestModuleElf(mainSpec));

        auto runtime = Runtime::LayraRuntime::CreateDefault();
        runtime->SetModuleSearchPaths({root.string()});
        const auto result = runtime->RunDetailed(mainPath.string());
        Require(result.outcome == ExecutionOutcome::GuestReturned,
            "module initializer cross-module HLE dispatch did not complete: " + result.diagnostic);
        const auto modules = runtime->GuestModules();
        const auto findModule = [&](const std::string& name) {
            return std::find_if(modules.begin(), modules.end(),
                [&](const auto& module) { return module.name == name; });
        };
        const auto moduleA = findModule("liba.so");
        const auto moduleB = findModule("libb.so");
        Require(moduleA != modules.end() &&
                moduleA->state == Loader::GuestModuleState::Initialized,
            "module A initializer did not complete while calling module B");
        Require(moduleB != modules.end() &&
                moduleB->state == Loader::GuestModuleState::Initialized &&
                moduleB->imports.size() == 1 &&
                moduleB->imports[0].symbolName == "pO96TwzOm5E" &&
                moduleB->imports[0].resolution == Loader::ImportResolutionKind::HleExport &&
                moduleB->imports[0].libraryName == "libKernel",
            "module B HLE import was not bound to libKernel's GetSize export");
        uint64_t returned = 0;
        auto memory = runtime->GetVirtualMemory();
        Require(memory->TryRead(moduleA->loadBias + 0x900,
                    reinterpret_cast<uint8_t*>(&returned), sizeof(returned)),
            "could not read the cross-module HLE return value");
        constexpr uint64_t kDirectMemoryBytes = 12ULL * 1024ULL * 1024ULL * 1024ULL;
        Require(returned == kDirectMemoryBytes,
            "sceKernelGetDirectMemorySize did not return the 12 GiB base title budget");
        memory.reset();
        runtime.reset();
        RequireGuestImageReleased();
    } catch (...) {
        std::filesystem::remove_all(root, ignored);
        throw;
    }
    std::filesystem::remove_all(root, ignored);
}

void TestDependencyFilenameSuffixResolution() {
    using Runtime::ExecutionOutcome;
    const auto root = std::filesystem::current_path() / "layra_dependency_prx_suffix";
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    std::filesystem::create_directories(root / "prx");
    try {
        // PPSA14240 requests libRenoirCore.PS5 while the file on disk is
        // prx/librenoircore.ps5.prx. The requested name already has an
        // extension, so .prx must be appended regardless of that extension.
        constexpr const char* kDependencyExport = "zr094EQ39Ww";
        WriteMultiModuleFixture(root / "prx" / "librenoircore.ps5.prx",
            MakeGuestModuleElf({{}, kDependencyExport, {}, false, 1}));
        const auto mainPath = root / "eboot.bin";
        WriteMultiModuleFixture(mainPath, MakeGuestModuleElf(
            {{"libRenoirCore.PS5"}, {}, {kDependencyExport, "WB66evu8bsU"}, true, 0}));
        auto runtime = Runtime::LayraRuntime::CreateDefault();
        runtime->SetModuleSearchPaths({root.string()});
        const auto result = runtime->RunDetailed(mainPath.string());
        Require(result.outcome == ExecutionOutcome::GuestReturned,
            "dependency with a .PS5 extension did not resolve to the .prx file: " +
                result.diagnostic);
        runtime.reset();
    } catch (...) {
        std::filesystem::remove_all(root, ignored);
        throw;
    }
    std::filesystem::remove_all(root, ignored);
}

void TestGuestLibcPrxLoading() {
    using Runtime::ExecutionOutcome;
    using Loader::GuestModuleState;
    using Loader::ImportResolutionKind;
    const auto root = std::filesystem::current_path() / "layra_guest_libc_prx";
    const auto faultRoot = std::filesystem::current_path() / "layra_guest_libc_prx_fault";
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    std::filesystem::remove_all(faultRoot, ignored);
    std::filesystem::create_directories(root / "sce_module");
    std::filesystem::create_directories(faultRoot / "sce_module");
    // PPSA05366 reference NID: libSceNpCppWebApi.prx imports it from guest libc.prx.
    constexpr const char* kGuestLibcNid = "zr094EQ39Ww";
    try {
        WriteMultiModuleFixture(root / "sce_module" / "libc.prx",
            MakeGuestModuleElf({{}, kGuestLibcNid, {}, false, 1}));
        // Mirrors the retail layout: libSceNpCppWebApi.prx imports guest libc
        // NIDs without listing libc in DT_NEEDED, while libfmod.prx lists it.
        WriteMultiModuleFixture(root / "sce_module" / "libSceNpCppWebApi.prx",
            MakeGuestModuleElf({{"libkernel.prx", "libkernel"}, {}, {kGuestLibcNid}, false, 2}));
        WriteMultiModuleFixture(root / "sce_module" / "libfmod.prx",
            MakeGuestModuleElf({{"libc.prx", "libc"}, {}, {kGuestLibcNid}, false, 3}));
        const auto mainPath = root / "eboot.bin";
        WriteMultiModuleFixture(mainPath, MakeGuestModuleElf(
            {{"libSceNpCppWebApi.prx", "libSceNpCppWebApi", "libfmod.prx", "libfmod", "libc.prx", "libc"},
             {}, {kGuestLibcNid, "WB66evu8bsU"}, true, 0}));

        auto runtime = Runtime::LayraRuntime::CreateDefault();
        runtime->SetModuleSearchPaths({root.string()});
        const auto result = runtime->RunDetailed(mainPath.string());
        Require(result.outcome == ExecutionOutcome::GuestReturned,
            "guest libc.prx title layout did not complete: " + result.diagnostic);
        auto memory = runtime->GetVirtualMemory();
        uint32_t initializerOrder = 0;
        uint32_t guestReturn = 0;
        uint32_t hleReturn = 1;
        constexpr uint64_t mainBase = 0x0000000800000000ULL;
        Require(memory->TryRead(mainBase + 0x800, reinterpret_cast<uint8_t*>(&initializerOrder), sizeof(initializerOrder)) &&
                initializerOrder == 123,
            "guest libc.prx initializer did not complete before dependent PRX initializers: order=" +
                std::to_string(initializerOrder));
        Require(memory->TryRead(mainBase + 0x804, reinterpret_cast<uint8_t*>(&guestReturn), sizeof(guestReturn)) &&
                guestReturn == 7,
            "eboot import bound to guest libc.prx did not call the guest export");
        Require(memory->TryRead(mainBase + 0x808, reinterpret_cast<uint8_t*>(&hleReturn), sizeof(hleReturn)) &&
                hleReturn == 0,
            "HLE fallback import did not resolve while guest libc.prx was loaded");

        const auto modules = runtime->GuestModules();
        const auto findModule = [&](const std::string& name) {
            return std::find_if(modules.begin(), modules.end(), [&](const auto& module) { return module.name == name; });
        };
        const auto libcModule = findModule("libc.prx");
        Require(libcModule != modules.end() && libcModule->state == GuestModuleState::Initialized &&
                libcModule->sourcePath.filename() == "libc.prx",
            "guest libc.prx module was not loaded and initialized from the title layout");
        const auto npModule = findModule("libSceNpCppWebApi.prx");
        Require(npModule != modules.end() && npModule->state == GuestModuleState::Initialized &&
                npModule->imports.size() == 1 &&
                npModule->imports[0].resolution == ImportResolutionKind::GuestModule &&
                npModule->imports[0].providerModule == "libc.prx",
            "libSceNpCppWebApi.prx import did not bind to the guest libc.prx export");
        const auto fmodModule = findModule("libfmod.prx");
        Require(fmodModule != modules.end() && fmodModule->state == GuestModuleState::Initialized &&
                fmodModule->imports.size() == 1 &&
                fmodModule->imports[0].resolution == ImportResolutionKind::GuestModule &&
                fmodModule->imports[0].providerModule == "libc.prx",
            "libfmod.prx import did not bind to the guest libc.prx export");
        const auto mainModule = findModule("eboot.bin");
        Require(mainModule != modules.end() && mainModule->imports.size() == 2 &&
                mainModule->imports[0].resolution == ImportResolutionKind::GuestModule &&
                mainModule->imports[0].providerModule == "libc.prx" &&
                mainModule->imports[1].resolution == ImportResolutionKind::HleExport &&
                mainModule->imports[1].libraryName == "libKernel",
            "eboot import did not bind to the guest libc.prx export");
        memory.reset();
        runtime.reset();
        RequireGuestImageReleased();

        // No stub success: a faulting libc.prx initializer must stop the run
        // with InitializerFailure and the exact guest trap diagnostic.
        auto faultingLibc = MakeGuestModuleElf({{}, "guest_libc_export", {}, false, 1});
        faultingLibc[0x280] = 0x0F;
        faultingLibc[0x281] = 0x0B; // guest UD2 in DT_INIT
        WriteMultiModuleFixture(faultRoot / "sce_module" / "libc.prx", faultingLibc);
        const auto faultMainPath = faultRoot / "eboot.bin";
        WriteMultiModuleFixture(faultMainPath, MakeGuestModuleElf(
            {{"libc.prx", "libc"}, {}, {"guest_libc_export", "WB66evu8bsU"}, true, 0}));
        auto faultRuntime = Runtime::LayraRuntime::CreateDefault();
        faultRuntime->SetModuleSearchPaths({faultRoot.string()});
        const auto fault = faultRuntime->RunDetailed(faultMainPath.string());
        Require(fault.outcome == ExecutionOutcome::InitializerFailure,
            "faulting guest libc.prx initializer was not reported as InitializerFailure");
        Require(fault.guestResult == Layra::HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP &&
                fault.diagnostic.find("UD2") != std::string::npos &&
                fault.diagnostic.find("RIP") != std::string::npos,
            "faulting guest libc.prx initializer did not report the exact guest trap: " + fault.diagnostic);
        Require(faultRuntime->GetVirtualMemory()->SnapshotRegions().empty(),
            "faulting guest libc.prx initializer left guest mappings behind");
        faultRuntime.reset();
        RequireGuestImageReleased();
    } catch (...) {
        std::filesystem::remove_all(root, ignored);
        std::filesystem::remove_all(faultRoot, ignored);
        throw;
    }
    std::filesystem::remove_all(root, ignored);
    std::filesystem::remove_all(faultRoot, ignored);
}

void TestFakelibGpuModulePolicy() {
    using Runtime::ExecutionOutcome;
    using Loader::GuestModuleState;
    const auto root = std::filesystem::current_path() / "layra_fakelib_gpu_policy";
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    std::filesystem::create_directories(root / "fakelib");
    try {
        // GPU libraries in fakelib/ must never load as guest modules, even
        // when the eboot lists them as needed modules.
        WriteMultiModuleFixture(root / "fakelib" / "libSceAgc.sprx",
            MakeGuestModuleElf({{}, "agc_export", {}, false, 1}));
        WriteMultiModuleFixture(root / "fakelib" / "libSceAgcDriver.prx",
            MakeGuestModuleElf({{}, "agc_driver_export", {}, false, 2}));
        WriteMultiModuleFixture(root / "fakelib" / "libSceGnmDriver.prx",
            MakeGuestModuleElf({{}, "gnm_driver_export", {}, false, 3}));
        WriteMultiModuleFixture(root / "fakelib" / "libSceAgcHelper.sprx",
            MakeGuestModuleElf({{}, "agc_helper_export", {}, false, 4}));
        // Non-GPU fakelib modules keep loading: libSceRtc stands in for
        // "other" libraries and AkAudio.prx for the Ak*.prx audio modules.
        WriteMultiModuleFixture(root / "fakelib" / "libSceRtc.prx",
            MakeGuestModuleElf({{}, "rtc_export", {}, false, 5}));
        WriteMultiModuleFixture(root / "fakelib" / "AkAudio.prx",
            MakeGuestModuleElf({{}, "ak_export", {}, false, 6}));
        const auto mainPath = root / "eboot.bin";
        WriteMultiModuleFixture(mainPath, MakeGuestModuleElf(
            {{"libSceAgc.sprx", "libSceAgcDriver.prx", "libSceGnmDriver.prx",
              "libSceAgcHelper.sprx", "libSceRtc.prx", "AkAudio.prx"},
             {}, {"WB66evu8bsU", "WB66evu8bsU"}, true, 0}));

        auto runtime = Runtime::LayraRuntime::CreateDefault();
        runtime->SetModuleSearchPaths({root.string()});
        const auto result = runtime->RunDetailed(mainPath.string());
        Require(result.outcome == ExecutionOutcome::GuestReturned,
            "fakelib policy title layout did not complete: " + result.diagnostic);
        const auto modules = runtime->GuestModules();
        const auto findModule = [&](const std::string& name) {
            return std::find_if(modules.begin(), modules.end(),
                [&](const auto& module) { return module.name == name; });
        };
        for (const char* skipped : {"libSceAgc.sprx", "libSceAgcDriver.prx",
                                    "libSceGnmDriver.prx", "libSceAgcHelper.sprx"}) {
            Require(findModule(skipped) == modules.end(),
                std::string("fakelib GPU module was loaded: ") + skipped);
        }
        for (const char* loaded : {"libSceRtc.prx", "AkAudio.prx"}) {
            const auto module = findModule(loaded);
            Require(module != modules.end() && module->state == GuestModuleState::Initialized,
                std::string("non-GPU fakelib module was not loaded: ") + loaded);
            Require(module->sourcePath.parent_path().filename().string() == "fakelib",
                std::string("loaded module did not come from fakelib/: ") + loaded);
        }
        runtime.reset();
        RequireGuestImageReleased();
    } catch (...) {
        std::filesystem::remove_all(root, ignored);
        throw;
    }
    std::filesystem::remove_all(root, ignored);
}

constexpr uint64_t kProcParamTestMainBase = 0x0000000800000000ULL;
constexpr uint64_t kProcParamTestBlockOffset = 0x900;
constexpr uint64_t kProcParamTestMarkerOffset = 0xE00;
constexpr uint64_t kThreadDtorsCallback = 0xAAAA000000000101ULL;
constexpr uint64_t kThreadAtexitCountCallback = 0xBBBB000000000202ULL;
constexpr uint64_t kThreadAtexitReportCallback = 0xCCCC000000000303ULL;
constexpr uint64_t kProcParamTestFields[8] = {
    0x40,
    0x1111222233334444ULL,
    0x5555666677778888ULL,
    0x9999AAAABBBBCCCCULL,
    0x0123456789ABCDEFULL,
    0xFEDCBA9876543210ULL,
    0x0F1E2D3C4B5A6978ULL,
    0x8877665544332211ULL,
};

struct ProcParamTestElfSpec {
    bool includeProcParamHeader = true;
    uint64_t declaredSize = 0x40;
};

std::vector<uint8_t> MakeProcParamTestElf(const ProcParamTestElfSpec& spec) {
    using namespace Loader;
    constexpr uint64_t imageSize = 0x1000;
    constexpr uint64_t entryAddress = 0x200;
    constexpr uint64_t dynamicAddress = 0x300;
    constexpr uint64_t stringTableAddress = 0x400;
    constexpr uint64_t symbolTableAddress = 0x500;
    constexpr uint64_t relocationAddress = 0x700;
    constexpr uint64_t gotAddress = 0x800;
    constexpr uint64_t procParamAddress = kProcParamTestBlockOffset;
    std::vector<uint8_t> image(imageSize);

    ElfHeader elf{};
    elf.ident[0] = 0x7f; elf.ident[1] = 'E'; elf.ident[2] = 'L'; elf.ident[3] = 'F';
    elf.ident[4] = 2; elf.ident[5] = 1; elf.ident[8] = 2;
    elf.type = 3; elf.machine = 0x3e; elf.version = 1; elf.entryPoint = entryAddress;
    elf.programHeaderOffset = sizeof(ElfHeader); elf.headerSize = sizeof(ElfHeader);
    elf.programHeaderEntrySize = sizeof(ProgramHeader);
    elf.programHeaderCount = spec.includeProcParamHeader ? 3 : 2;
    Store(image, 0, elf);

    ProgramHeader load{};
    load.type = static_cast<uint32_t>(ProgramHeaderType::Load);
    load.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read |
        ProgramHeaderFlags::Write | ProgramHeaderFlags::Execute);
    load.fileSize = image.size(); load.memorySize = image.size(); load.alignment = 0x1000;
    Store(image, sizeof(ElfHeader), load);

    std::string strings(1, '\0');
    std::vector<Elf64Sym> symbols(1);
    const char* const nids[] = {
        "rNhWz+lvOMU", // _sceKernelSetThreadDtors
        "pB-yGZ2nQ9o", // _sceKernelSetThreadAtexitCount
        "WhCc1w3EhSI", // _sceKernelSetThreadAtexitReport
        "959qrazPIrg", // sceKernelGetProcParam
    };
    for (const char* nid : nids) {
        Elf64Sym symbol{};
        symbol.name = static_cast<uint32_t>(strings.size());
        symbol.info = 0x12; // STB_GLOBAL | STT_FUNC, undefined import
        strings += nid;
        strings.push_back('\0');
        symbols.push_back(symbol);
    }

    const ElfDynamicEntry dynamicEntries[] = {
        {DT_STRTAB_TAG, stringTableAddress},
        {DT_STRSZ_TAG, strings.size()},
        {DT_SYMTAB_TAG, symbolTableAddress},
        {DT_SCE_SYMTABSZ_TAG, symbols.size() * sizeof(Elf64Sym)},
        {DT_JMPREL_TAG, relocationAddress},
        {DT_PLTRELSZ_TAG, sizeof(nids) / sizeof(nids[0]) * sizeof(Elf64Rela)},
        {DT_PLTREL_TAG, 7},
        {DT_NULL_TAG, 0}
    };
    ProgramHeader dynamic{};
    dynamic.type = static_cast<uint32_t>(ProgramHeaderType::Dynamic);
    dynamic.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read);
    dynamic.virtualAddress = dynamicAddress;
    dynamic.memorySize = sizeof(dynamicEntries);
    Store(image, sizeof(ElfHeader) + sizeof(ProgramHeader), dynamic);

    if (spec.includeProcParamHeader) {
        ProgramHeader procParam{};
        procParam.type = static_cast<uint32_t>(ProgramHeaderType::SceProcParam);
        procParam.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read);
        procParam.offset = procParamAddress;
        procParam.virtualAddress = procParamAddress;
        procParam.fileSize = sizeof(kProcParamTestFields);
        procParam.memorySize = sizeof(kProcParamTestFields);
        procParam.alignment = 8;
        Store(image, sizeof(ElfHeader) + 2 * sizeof(ProgramHeader), procParam);
    }

    for (size_t index = 0; index < 4; ++index) {
        const Elf64Rela relocation{gotAddress + index * sizeof(uint64_t),
            (static_cast<uint64_t>(index + 1) << 32) | R_X86_64_JUMP_SLOT, 0};
        Store(image, relocationAddress + index * sizeof(Elf64Rela), relocation);
    }
    std::memcpy(image.data() + stringTableAddress, strings.data(), strings.size());
    std::memcpy(image.data() + symbolTableAddress, symbols.data(),
                symbols.size() * sizeof(Elf64Sym));
    std::memcpy(image.data() + dynamicAddress, dynamicEntries, sizeof(dynamicEntries));
    for (size_t index = 0; index < 8; ++index) {
        Store(image, procParamAddress + index * sizeof(uint64_t), kProcParamTestFields[index]);
    }
    Store(image, procParamAddress, spec.declaredSize);

    std::vector<uint8_t> code;
    auto append = [&](std::initializer_list<uint8_t> bytes) {
        code.insert(code.end(), bytes);
    };
    auto append32 = [&](uint32_t value) {
        const auto* raw = reinterpret_cast<const uint8_t*>(&value);
        code.insert(code.end(), raw, raw + sizeof(value));
    };
    auto append64 = [&](uint64_t value) {
        const auto* raw = reinterpret_cast<const uint8_t*>(&value);
        code.insert(code.end(), raw, raw + sizeof(value));
    };
    auto callImport = [&](size_t importIndex, bool passArgument, uint64_t argument,
                          uint64_t markerOffset) {
        if (passArgument) {
            append({0x48, 0xBF}); // mov rdi, imm64
            append64(argument);
        } else {
            append({0x31, 0xFF}); // xor edi, edi
        }
        const uint64_t instructionEnd = entryAddress + code.size() + 7;
        const uint64_t got = gotAddress + importIndex * sizeof(uint64_t);
        append({0x48, 0x8B, 0x05}); // mov rax, [rip + GOT slot]
        append32(static_cast<uint32_t>(got - instructionEnd));
        append({0xFF, 0xD0}); // call rax
        append({0x49, 0xBA}); // mov r10, marker address
        append64(kProcParamTestMainBase + markerOffset);
        append({0x49, 0x89, 0x02}); // mov [r10], rax
    };
    append({0x48, 0x83, 0xEC, 0x08}); // sub rsp, 8
    callImport(0, true, kThreadDtorsCallback, kProcParamTestMarkerOffset + 0x00);
    callImport(1, true, kThreadAtexitCountCallback, kProcParamTestMarkerOffset + 0x08);
    callImport(2, true, kThreadAtexitReportCallback, kProcParamTestMarkerOffset + 0x10);
    callImport(3, false, 0, kProcParamTestMarkerOffset + 0x18);
    append({0x48, 0x83, 0xC4, 0x08}); // add rsp, 8
    append({0x31, 0xC0}); // xor eax, eax
    append({0xC3}); // ret
    Require(code.size() <= dynamicAddress - entryAddress,
        "synthetic proc_param entry code overlaps the dynamic segment");
    std::memcpy(image.data() + entryAddress, code.data(), code.size());
    return image;
}

void TestKernelProcParamAndThreadCallbacks() {
    using Runtime::ExecutionOutcome;
    using Layra::Libs::Kernel::KernelExports;
    const auto root = std::filesystem::current_path() / "layra_kernel_proc_param";
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    std::filesystem::create_directories(root);
    struct Case {
        const char* name;
        bool includeHeader;
        uint64_t declaredSize;
        uint64_t expectedStateAddress;
        uint64_t expectedReturnAddress;
        bool expectedValid;
    };
    const Case cases[] = {
        {"valid.bin", true, 0x40, kProcParamTestMainBase + kProcParamTestBlockOffset,
            kProcParamTestMainBase + kProcParamTestBlockOffset, true},
        {"missing.bin", false, 0x40, 0, 0, false},
        {"invalid-size.bin", true, 0x20, kProcParamTestMainBase + kProcParamTestBlockOffset, 0, false},
    };
    try {
        for (const auto& testCase : cases) {
            const auto imagePath = root / testCase.name;
            WriteMultiModuleFixture(imagePath, MakeProcParamTestElf(
                {testCase.includeHeader, testCase.declaredSize}));
            auto runtime = Runtime::LayraRuntime::CreateDefault();
            runtime->SetModuleSearchPaths({root.string()});
            const auto result = runtime->RunDetailed(imagePath.string());
            Require(result.outcome == ExecutionOutcome::GuestReturned,
                std::string(testCase.name) + " did not complete: " + result.diagnostic);
            Require(result.guestResult == Layra::HLE::OrbisGen2Result::ORBIS_GEN2_OK,
                std::string(testCase.name) + " returned a guest failure");

            auto memory = runtime->GetVirtualMemory();
            uint64_t markers[4] = {};
            for (size_t index = 0; index < 4; ++index) {
                Require(memory->TryRead(kProcParamTestMainBase + kProcParamTestMarkerOffset +
                            index * sizeof(uint64_t),
                        reinterpret_cast<uint8_t*>(&markers[index]), sizeof(uint64_t)),
                    std::string(testCase.name) + " did not produce marker " + std::to_string(index));
            }
            Require(markers[0] == 0 && markers[1] == 0 && markers[2] == 0,
                std::string(testCase.name) + " thread callback setter did not return 0 after storing");
            Require(markers[3] == testCase.expectedReturnAddress,
                std::string(testCase.name) + " GetProcParam returned " +
                    std::to_string(markers[3]) + " instead of " +
                    std::to_string(testCase.expectedReturnAddress));
            if (!testCase.includeHeader) {
                Require(markers[3] != 0xFFFFFFFF80020002ULL,
                    "missing proc_param returned the kernel error code instead of null");
            }

            const auto state = KernelExports::GetProcessState();
            Require(state.threadDtors == kThreadDtorsCallback &&
                    state.threadAtexitCount == kThreadAtexitCountCallback &&
                    state.threadAtexitReport == kThreadAtexitReportCallback,
                std::string(testCase.name) + " thread callback registrations were not stored");
            Require(state.procParamAddress == testCase.expectedStateAddress,
                std::string(testCase.name) + " process state has the wrong proc_param address");
            Require(state.procParamValid == testCase.expectedValid,
                std::string(testCase.name) + " proc_param validation state was wrong");
            Require(state.procParamSize == (testCase.includeHeader ? testCase.declaredSize : 0),
                std::string(testCase.name) + " proc_param size was not captured from guest memory");
            if (testCase.expectedValid) {
                for (size_t index = 0; index < 8; ++index) {
                    uint64_t value = 0;
                    Require(memory->TryRead(markers[3] + index * sizeof(uint64_t),
                                reinterpret_cast<uint8_t*>(&value), sizeof(value)),
                        "could not read proc_param field " + std::to_string(index) + " through guest memory");
                    Require(value == kProcParamTestFields[index],
                        "proc_param field " + std::to_string(index) + " did not read back from guest memory");
                }
            }
            memory.reset();
            runtime.reset();
            RequireGuestImageReleased();
        }
    } catch (...) {
        KernelExports::ResetProcessState();
        std::filesystem::remove_all(root, ignored);
        throw;
    }
    KernelExports::ResetProcessState();
    std::filesystem::remove_all(root, ignored);
}

constexpr uint64_t kSanitizerTestHeapApiPointer = 0x0000000800000F00ULL;

std::vector<uint8_t> MakeKernelSanitizerTestElf() {
    using namespace Loader;
    constexpr uint64_t imageSize = 0x1000;
    constexpr uint64_t entryAddress = 0x200;
    constexpr uint64_t dynamicAddress = 0x300;
    constexpr uint64_t stringTableAddress = 0x400;
    constexpr uint64_t symbolTableAddress = 0x500;
    constexpr uint64_t relocationAddress = 0x700;
    constexpr uint64_t gotAddress = 0x800;
    constexpr uint64_t markerOffset = kProcParamTestMarkerOffset;
    std::vector<uint8_t> image(imageSize);

    ElfHeader elf{};
    elf.ident[0] = 0x7f; elf.ident[1] = 'E'; elf.ident[2] = 'L'; elf.ident[3] = 'F';
    elf.ident[4] = 2; elf.ident[5] = 1; elf.ident[8] = 2;
    elf.type = 3; elf.machine = 0x3e; elf.version = 1; elf.entryPoint = entryAddress;
    elf.programHeaderOffset = sizeof(ElfHeader); elf.headerSize = sizeof(ElfHeader);
    elf.programHeaderEntrySize = sizeof(ProgramHeader); elf.programHeaderCount = 2;
    Store(image, 0, elf);

    ProgramHeader load{};
    load.type = static_cast<uint32_t>(ProgramHeaderType::Load);
    load.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read |
        ProgramHeaderFlags::Write | ProgramHeaderFlags::Execute);
    load.fileSize = image.size(); load.memorySize = image.size(); load.alignment = 0x1000;
    Store(image, sizeof(ElfHeader), load);

    std::string strings(1, '\0');
    std::vector<Elf64Sym> symbols(1);
    const char* const nids[] = {
        "py6L8jiVAN8", // sceKernelGetSanitizerMallocReplaceExternal
        "bnZxYgAFeA0", // sceKernelGetSanitizerNewReplaceExternal
        "p5EcQeEeJAE", // _sceKernelRtldSetApplicationHeapAPI
    };
    for (const char* nid : nids) {
        Elf64Sym symbol{};
        symbol.name = static_cast<uint32_t>(strings.size());
        symbol.info = 0x12; // STB_GLOBAL | STT_FUNC, undefined import
        strings += nid;
        strings.push_back('\0');
        symbols.push_back(symbol);
    }

    const ElfDynamicEntry dynamicEntries[] = {
        {DT_STRTAB_TAG, stringTableAddress},
        {DT_STRSZ_TAG, strings.size()},
        {DT_SYMTAB_TAG, symbolTableAddress},
        {DT_SCE_SYMTABSZ_TAG, symbols.size() * sizeof(Elf64Sym)},
        {DT_JMPREL_TAG, relocationAddress},
        {DT_PLTRELSZ_TAG, sizeof(nids) / sizeof(nids[0]) * sizeof(Elf64Rela)},
        {DT_PLTREL_TAG, 7},
        {DT_NULL_TAG, 0}
    };
    ProgramHeader dynamic{};
    dynamic.type = static_cast<uint32_t>(ProgramHeaderType::Dynamic);
    dynamic.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read);
    dynamic.virtualAddress = dynamicAddress;
    dynamic.memorySize = sizeof(dynamicEntries);
    Store(image, sizeof(ElfHeader) + sizeof(ProgramHeader), dynamic);

    for (size_t index = 0; index < 3; ++index) {
        const Elf64Rela relocation{gotAddress + index * sizeof(uint64_t),
            (static_cast<uint64_t>(index + 1) << 32) | R_X86_64_JUMP_SLOT, 0};
        Store(image, relocationAddress + index * sizeof(Elf64Rela), relocation);
    }
    std::memcpy(image.data() + stringTableAddress, strings.data(), strings.size());
    std::memcpy(image.data() + symbolTableAddress, symbols.data(),
                symbols.size() * sizeof(Elf64Sym));
    std::memcpy(image.data() + dynamicAddress, dynamicEntries, sizeof(dynamicEntries));

    std::vector<uint8_t> code;
    auto append = [&](std::initializer_list<uint8_t> bytes) {
        code.insert(code.end(), bytes);
    };
    auto append32 = [&](uint32_t value) {
        const auto* raw = reinterpret_cast<const uint8_t*>(&value);
        code.insert(code.end(), raw, raw + sizeof(value));
    };
    auto append64 = [&](uint64_t value) {
        const auto* raw = reinterpret_cast<const uint8_t*>(&value);
        code.insert(code.end(), raw, raw + sizeof(value));
    };
    auto callImport = [&](size_t importIndex, bool passArgument, uint64_t argument,
                          uint64_t marker) {
        if (passArgument) {
            append({0x48, 0xBF}); // mov rdi, imm64
            append64(argument);
        } else {
            append({0x31, 0xFF}); // xor edi, edi
        }
        const uint64_t instructionEnd = entryAddress + code.size() + 7;
        const uint64_t got = gotAddress + importIndex * sizeof(uint64_t);
        append({0x48, 0x8B, 0x05}); // mov rax, [rip + GOT slot]
        append32(static_cast<uint32_t>(got - instructionEnd));
        append({0xFF, 0xD0}); // call rax
        append({0x49, 0xBA}); // mov r10, marker address
        append64(kProcParamTestMainBase + marker);
        append({0x49, 0x89, 0x02}); // mov [r10], rax
    };
    append({0x48, 0x83, 0xEC, 0x08}); // sub rsp, 8
    callImport(0, false, 0, markerOffset + 0x00); // malloc table, call 1
    callImport(0, false, 0, markerOffset + 0x08); // malloc table, call 2
    callImport(1, false, 0, markerOffset + 0x10); // new table, call 1
    callImport(1, false, 0, markerOffset + 0x18); // new table, call 2
    callImport(2, true, kSanitizerTestHeapApiPointer, markerOffset + 0x20);
    append({0x48, 0x83, 0xC4, 0x08}); // add rsp, 8
    append({0x31, 0xC0}); // xor eax, eax
    append({0xC3}); // ret
    Require(code.size() <= dynamicAddress - entryAddress,
        "synthetic sanitizer entry code overlaps the dynamic segment");
    std::memcpy(image.data() + entryAddress, code.data(), code.size());
    return image;
}

void TestKernelSanitizerTablesAndHeapApi() {
    using Runtime::ExecutionOutcome;
    using Layra::Libs::Kernel::KernelExports;
    using Layra::HLE::HleDataSymbols;
    const auto root = std::filesystem::current_path() / "layra_kernel_sanitizer";
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    std::filesystem::create_directories(root);
    constexpr uint64_t markerOffset = kProcParamTestMarkerOffset;
    try {
        const auto imagePath = root / "sanitizer.bin";
        WriteMultiModuleFixture(imagePath, MakeKernelSanitizerTestElf());
        auto runtime = Runtime::LayraRuntime::CreateDefault();
        runtime->SetModuleSearchPaths({root.string()});
        const auto result = runtime->RunDetailed(imagePath.string());
        Require(result.outcome == ExecutionOutcome::GuestReturned,
            "synthetic sanitizer fixture did not complete: " + result.diagnostic);
        Require(result.guestResult == Layra::HLE::OrbisGen2Result::ORBIS_GEN2_OK,
            "synthetic sanitizer fixture returned a guest failure");

        auto memory = runtime->GetVirtualMemory();
        uint64_t markers[5] = {};
        for (size_t index = 0; index < 5; ++index) {
            Require(memory->TryRead(kProcParamTestMainBase + markerOffset +
                        index * sizeof(uint64_t),
                    reinterpret_cast<uint8_t*>(&markers[index]), sizeof(uint64_t)),
                "sanitizer fixture did not produce marker " + std::to_string(index));
        }
        const uint64_t mallocAddress = HleDataSymbols::SanitizerMallocReplaceTableAddress();
        const uint64_t newAddress = HleDataSymbols::SanitizerNewReplaceTableAddress();
        const uint64_t dataEnd = HleDataSymbols::kBaseAddress + HleDataSymbols::kDataRegionSize;
        Require(mallocAddress >= HleDataSymbols::kBaseAddress &&
                mallocAddress + HleDataSymbols::kSanitizerMallocReplaceTableSize <= dataEnd,
            "sanitizer malloc-replace table address is not in guest HLE data memory");
        Require(newAddress >= HleDataSymbols::kBaseAddress &&
                newAddress + HleDataSymbols::kSanitizerNewReplaceTableSize <= dataEnd,
            "sanitizer new-replace table address is not in guest HLE data memory");
        Require(markerOffset + 5 * sizeof(uint64_t) <= 0x1000,
            "sanitizer fixture markers exceed the mapped image");
        Require(markers[0] == mallocAddress && markers[1] == mallocAddress,
            "sanitizer malloc-replace address was not stable across calls");
        Require(markers[2] == newAddress && markers[3] == newAddress,
            "sanitizer new-replace address was not stable across calls");
        Require(mallocAddress != 0 && newAddress != 0 &&
                mallocAddress != 0xFFFFFFFF80020002ULL &&
                newAddress != 0xFFFFFFFF80020002ULL,
            "sanitizer getter returned an error code instead of a guest address");
        Require(markers[4] == 0,
            "application heap API setter did not return 0 after storing");

        const auto readU64 = [&](uint64_t address) {
            uint64_t value = 0;
            Require(memory->TryRead(address, reinterpret_cast<uint8_t*>(&value), sizeof(value)),
                "could not read guest memory at 0x" + std::to_string(address));
            return value;
        };
        Require(readU64(markers[0]) == HleDataSymbols::kSanitizerMallocReplaceTableSize,
            "sanitizer malloc-replace size field was not 0x70");
        Require(readU64(markers[0] + 0x10) == 0,
            "sanitizer malloc-replace entry at +0x10 was not null");
        for (uint64_t offset = 8; offset < HleDataSymbols::kSanitizerMallocReplaceTableSize;
             offset += sizeof(uint64_t)) {
            Require(readU64(markers[0] + offset) == 0,
                "sanitizer malloc-replace entry at +" + std::to_string(offset) + " was not null");
        }
        Require(readU64(markers[2]) == HleDataSymbols::kSanitizerNewReplaceTableSize,
            "sanitizer new-replace size field was not 0xC0");
        Require(readU64(markers[2] + 0x10) == 0,
            "sanitizer new-replace entry at +0x10 was not null");
        for (uint64_t offset = 8; offset < HleDataSymbols::kSanitizerNewReplaceTableSize;
             offset += sizeof(uint64_t)) {
            Require(readU64(markers[2] + offset) == 0,
                "sanitizer new-replace entry at +" + std::to_string(offset) + " was not null");
        }
        const auto state = KernelExports::GetProcessState();
        Require(state.applicationHeapApi == kSanitizerTestHeapApiPointer,
            "application heap API pointer was not stored in runtime process state");
        memory.reset();
        runtime.reset();
        RequireGuestImageReleased();
    } catch (...) {
        KernelExports::ResetProcessState();
        std::filesystem::remove_all(root, ignored);
        throw;
    }
    KernelExports::ResetProcessState();
    std::filesystem::remove_all(root, ignored);
}

void TestObservedSceDependencyMetadata() {
    auto bytes = MakeGuestModuleElf({{"libobserved.sprx"}, {}, {}, false, 0, true});
    Loader::SelfLoader loader;
    const auto dependencies = loader.DiscoverNeededLibraries(bytes);
    Require(dependencies == std::vector<std::string>{"libobserved.sprx"},
        "observed SCE needed-module metadata was not extracted");

    // Retail Wukong metadata uses DT_SCE_NEEDED_MODULE_NEXT with module id
    // and version in the high 32 bits. The name offset is the low 32 bits.
    auto packed = MakeGuestModuleElf({{"libSceAgcDriver.prx"}, {}, {}, false, 0, false,
        false, false, {}, {}, true});
    const auto packedDependencies = loader.DiscoverNeededLibraries(packed);
    Require(packedDependencies == std::vector<std::string>{"libSceAgcDriver.prx"},
        "packed SCE needed-module metadata was truncated instead of decoded");

    // Bounds checking must remain: a packed value whose low half is outside
    // DT_STRTAB is still rejected, not silently clamped.
    auto malformed = packed;
    const uint64_t overflowing = 0x0001010100000000ULL | 0xFFFFFFFFULL;
    Store(malformed, 0x308, overflowing);
    bool rejected = false;
    try {
        (void)loader.DiscoverNeededLibraries(malformed);
    } catch (const std::exception&) {
        rejected = true;
    }
    Require(rejected, "packed dependency with an out-of-range name offset was accepted");
}

void TestSelfHeaderVariantsInLoader() {
    using namespace Loader;
    const auto elf = MakeGuestModuleElf({{"libselfvariant.sprx"}, {}, {}, false, 0, true});
    const auto makeSelf = [&](uint8_t version, uint8_t keyTail, uint16_t flags,
                              uint8_t structuralByte5) {
        const size_t headerSize = sizeof(SelfHeader);
        const size_t segmentSize = sizeof(SelfSegment);
        std::vector<uint8_t> bytes(headerSize + segmentSize + elf.size());
        SelfHeader header{};
        const uint8_t ident[12] = {0x54, 0x14, 0xF5, 0xEE, version,
                                   structuralByte5, 0x01, 0x12, 0x01, 0x01, 0x00, keyTail};
        std::memcpy(header.ident, ident, sizeof(ident));
        header.fileSize = bytes.size();
        header.segmentCount = 1;
        header.unknown = flags;
        Store(bytes, 0, header);
        SelfSegment segment{};
        segment.type = 0x800;
        segment.offset = headerSize + segmentSize;
        segment.compressedSize = elf.size();
        segment.decompressedSize = elf.size();
        Store(bytes, headerSize, segment);
        std::memcpy(bytes.data() + segment.offset, elf.data(), elf.size());
        return bytes;
    };

    SelfLoader loader;
    const auto legacy = makeSelf(0x00, 0x00, 0x22, 0x01);
    const auto retail = makeSelf(0x10, 0x10, 0x32, 0x01);
    for (const auto* image : {&legacy, &retail}) {
        const auto dependencies = loader.DiscoverNeededLibraries(*image);
        Require(dependencies == std::vector<std::string>{"libselfvariant.sprx"},
            "SELF header variant was not parsed by the loader");
    }

    const auto invalid = makeSelf(0x10, 0x10, 0x32, 0x00);
    bool rejected = false;
    std::string message;
    try {
        (void)loader.DiscoverNeededLibraries(invalid);
    } catch (const std::exception& exception) {
        rejected = true;
        message = exception.what();
    }
    Require(rejected && message.find("SELF header signature is not recognized") != std::string::npos,
        "invalid SELF structural byte was accepted by the loader: " + message);
}

void TestMainImageReservationPreventsModuleOverlap() {
    const auto root = std::filesystem::current_path() / "layra_phase3b_main_reservation";
    std::filesystem::create_directories(root);
    WriteMultiModuleFixture(root / "liba.so",
        MakeGuestModuleElf({{}, "guest_func", {}, false, 1}));
    auto mainImage = MakeGuestModuleElf({{"liba.so"}, {},
        {"guest_func", "WB66evu8bsU"}, true, 0});
    Loader::ProgramHeader load{};
    std::memcpy(&load, mainImage.data() + sizeof(Loader::ElfHeader), sizeof(load));
    load.memorySize = 0x5000000; // 80 MB main image crosses the module search start.
    Store(mainImage, sizeof(Loader::ElfHeader), load);
    WriteMultiModuleFixture(root / "eboot.bin", mainImage);
    try {
        auto runtime = Runtime::LayraRuntime::CreateDefault();
        runtime->SetModuleSearchPaths({root.string()});
        const auto result = runtime->Run((root / "eboot.bin").string());
        Require(result == Layra::HLE::OrbisGen2Result::ORBIS_GEN2_OK,
            "large main image process did not complete");
        const auto modules = runtime->GuestModules();
        const auto dependency = std::find_if(modules.begin(), modules.end(),
            [](const auto& module) { return module.name == "liba.so"; });
        Require(dependency != modules.end(), "large main image dependency was not loaded");
        Require(dependency->loadBias >= 0x0000000800000000ULL + 0x5000000ULL,
            "dependency was placed inside the main image range and would be overwritten");
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
        throw;
    }
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
}

void TestSceSymbolSuffixResolution() {
    const auto root = std::filesystem::current_path() / "layra_phase3b_symbol_suffix";
    std::filesystem::create_directories(root);
    const auto dependency = MakeGuestModuleElf({{}, "guest_func", {}, false, 1, false, false,
        false, {}, {}, false, true});
    const auto mainImage = MakeGuestModuleElf({{"libsuffix.so"}, {},
        {"guest_func", "WB66evu8bsU"}, true, 0, false, false, false, {}, {}, false, true});
    WriteMultiModuleFixture(root / "libsuffix.so", dependency);
    WriteMultiModuleFixture(root / "eboot.bin", mainImage);
    try {
        auto runtime = Runtime::LayraRuntime::CreateDefault();
        runtime->SetModuleSearchPaths({root.string()});
        const auto result = runtime->Run((root / "eboot.bin").string());
        Require(result == Layra::HLE::OrbisGen2Result::ORBIS_GEN2_OK,
            "SCE NID version suffixes prevented guest import resolution");
        uint32_t guestReturn = 0;
        Require(runtime->GetVirtualMemory()->TryRead(0x0000000800000804ULL,
                reinterpret_cast<uint8_t*>(&guestReturn), sizeof(guestReturn)) &&
                guestReturn == 7,
            "suffix-normalized guest export did not resolve to its provider");
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
        throw;
    }
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
}

void TestCooperativeCancellationDuringModuleInitialization() {
    const auto root = std::filesystem::current_path() / "layra_phase3b_module_init_cancel";
    std::filesystem::create_directories(root);
    auto dependency = MakeGuestModuleElf({{}, {}, {"test_wait"}, false, 1});
    const uint32_t displacement = static_cast<uint32_t>(0x780 - (0x284 + 7));
    const uint8_t initializer[] = {
        0x48, 0x83, 0xEC, 0x08,
        0x48, 0x8B, 0x05,
        static_cast<uint8_t>(displacement), static_cast<uint8_t>(displacement >> 8),
        static_cast<uint8_t>(displacement >> 16), static_cast<uint8_t>(displacement >> 24),
        0xFF, 0xD0, 0x48, 0x83, 0xC4, 0x08, 0xC3
    };
    std::memcpy(dependency.data() + 0x280, initializer, sizeof(initializer));
    WriteMultiModuleFixture(root / "libwait.so", dependency);
    WriteMultiModuleFixture(root / "eboot.bin", MakeGuestModuleElf({{"libwait.so"}, {}, {}, true, 0}));
    auto entered = std::make_shared<std::atomic_bool>(false);
    auto modules = std::make_shared<Layra::HLE::ModuleManager>();
    modules->RegisterExport({"test_wait", "test_wait", "libTestWait", Layra::HLE::Generation::Gen5,
        [entered](Layra::HLE::CpuContext& context) {
            entered->store(true, std::memory_order_release);
            while (!context.IsCancellationRequested()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            return static_cast<int>(Layra::HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED);
        }});
    modules->Freeze();
    auto runtime = std::make_shared<Runtime::LayraRuntime>(
        std::make_shared<Memory::NativeVirtualMemory>(), modules,
        std::make_shared<Layra::HLE::PhysicalFileSystem>());
    runtime->SetModuleSearchPaths({root.string()});
    try {
        auto task = runtime->StartAsync((root / "eboot.bin").string());
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!entered->load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        Require(entered->load(std::memory_order_acquire), "module initializer did not enter cooperative HLE wait");
        Require(runtime->RequestStop(), "runtime rejected stop request during module initialization");
        Require(task->WaitFor(std::chrono::seconds(5)), "module initializer did not stop cooperatively");
        Require(task->Result().outcome == Runtime::ExecutionOutcome::CooperativelyCancelled,
            "module initializer cancellation was not reported as cooperative");
        bool sawCancelSummary = false;
        for (const auto& entry : Layra::Logging::Log::Instance().Snapshot()) {
            if (entry.category == "HLE_TRACE" &&
                entry.message.find("HLE trace dump (cooperative cancel summary)") != std::string::npos) {
                sawCancelSummary = true;
            }
        }
        Require(sawCancelSummary, "cooperative cancellation did not dump the trace ring");
        Require(runtime->GetVirtualMemory()->SnapshotRegions().empty(),
            "cancelled module initialization retained partially initialized mappings");
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
        throw;
    }
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
}

void TestDependencyFailureRollback() {
    const auto root = std::filesystem::current_path() / "layra_phase3b_dependency_failures";
    std::filesystem::create_directories(root);
    const auto mainPath = root / "eboot.bin";
    WriteMultiModuleFixture(root / "liba.so", MakeGuestModuleElf({{"libb.so"}, {}, {}, false, 1}));
    WriteMultiModuleFixture(root / "libb.so", MakeGuestModuleElf({{"liba.so"}, {}, {}, false, 2}));
    WriteMultiModuleFixture(mainPath, MakeGuestModuleElf({{"liba.so"}, {}, {}, true, 3}));
    try {
        auto runtime = Runtime::LayraRuntime::CreateDefault();
        runtime->SetModuleSearchPaths({root.string()});
        const auto cycle = runtime->RunDetailed(mainPath.string());
        Require(cycle.outcome == Runtime::ExecutionOutcome::ExecutableLoadFailure &&
                cycle.diagnostic.find("cycle") != std::string::npos,
                "dependency cycle was not reported as a load failure");
        Require(runtime->GetVirtualMemory()->SnapshotRegions().empty(), "cycle failure left guest mappings behind");

        WriteMultiModuleFixture(root / "liba.so", MakeGuestModuleElf({{"absent.so"}, {}, {}, false, 1}));
        const auto missing = runtime->RunDetailed(mainPath.string());
        Require(missing.outcome == Runtime::ExecutionOutcome::ExecutableLoadFailure &&
                missing.diagnostic.find("absent.so") != std::string::npos,
                "missing dependency was not identified in the load diagnostic");
        Require(runtime->GetVirtualMemory()->SnapshotRegions().empty(), "missing dependency failure left guest mappings behind");

        WriteMultiModuleFixture(root / "liba.so", MakeGuestModuleElf({{}, "guest_func", {}, false, 1}));
        WriteMultiModuleFixture(mainPath, MakeGuestModuleElf({{"..\\outside.so"}, {}, {}, true, 3}));
        const auto unsafe = runtime->RunDetailed(mainPath.string());
        Require(unsafe.outcome == Runtime::ExecutionOutcome::ExecutableLoadFailure &&
                unsafe.diagnostic.find("unsafe dependency path") != std::string::npos,
                "unsafe dependency path was not rejected");
        Require(runtime->GetVirtualMemory()->SnapshotRegions().empty(), "unsafe dependency failure left guest mappings behind");

        auto malformedBytes = MakeGuestModuleElf({{"liba.so"}, {}, {}, true, 3});
        const uint64_t invalidNameOffset = UINT64_MAX;
        Store(malformedBytes, 0x308, invalidNameOffset);
        WriteMultiModuleFixture(mainPath, malformedBytes);
        const auto malformed = runtime->RunDetailed(mainPath.string());
        Require(malformed.outcome == Runtime::ExecutionOutcome::ExecutableLoadFailure &&
                malformed.diagnostic.find("DT_STRTAB") != std::string::npos,
                "malformed dependency string offset was not diagnosed");
        Require(runtime->GetVirtualMemory()->SnapshotRegions().empty(), "malformed dependency failure left guest mappings behind");

        WriteMultiModuleFixture(mainPath, MakeGuestModuleElf({{"liba.so"}, {}, {"guest_func"}, true, 3}));
        const Loader::Elf64Rela unsupportedRelocation{0x780,
            (uint64_t{1} << 32) | 0xFFFFFFFFU, 0};
        auto relocationFailureBytes = MakeGuestModuleElf({{"liba.so"}, {}, {"guest_func"}, true, 3});
        Store(relocationFailureBytes, 0x700, unsupportedRelocation);
        WriteMultiModuleFixture(mainPath, relocationFailureBytes);
        const auto relocationFailure = runtime->RunDetailed(mainPath.string());
        Require(relocationFailure.outcome == Runtime::ExecutionOutcome::ExecutableLoadFailure &&
                relocationFailure.diagnostic.find("Unsupported x86-64 relocation") != std::string::npos,
                "unsupported cross-module relocation was not reported");
        Require(runtime->GetVirtualMemory()->SnapshotRegions().empty(), "relocation failure left partial guest mappings behind");

        WriteMultiModuleFixture(root / "liba.so", MakeGuestModuleElf({{}, "guest_func", {}, false, 1, false, true, true, "tls_export"}));
        WriteMultiModuleFixture(root / "libb.so", MakeGuestModuleElf({{}, {}, {}, false, 2, false, true}));
        WriteMultiModuleFixture(mainPath, MakeGuestModuleElf({{"liba.so", "libb.so"}, {},
            {"guest_func", "WB66evu8bsU"}, true, 4, false, false, false, {}, "tls_export"}));
        const auto tlsRuntime = runtime->RunDetailed(mainPath.string());
        Require(tlsRuntime.outcome == Runtime::ExecutionOutcome::GuestReturned,
            "TLS-bearing multi-module process did not complete runtime initialization and entry: " + tlsRuntime.diagnostic);
        uint32_t tlsFixtureInitializerState = 0;
        Require(runtime->GetVirtualMemory()->TryRead(0x0000000800000800ULL,
                reinterpret_cast<uint8_t*>(&tlsFixtureInitializerState), sizeof(tlsFixtureInitializerState)) &&
                tlsFixtureInitializerState == 12,
            "TLS-bearing process did not preserve dependency initializer effects through process entry");
        uint64_t runtimeTlsModuleId = 0;
        uint64_t runtimeTlsOffset = 0;
        uint64_t runtimeTlsStaticOffset = 0;
        auto runtimeMemory = runtime->GetVirtualMemory();
        Require(runtimeMemory->TryRead(0x0000000800000790ULL,
                    reinterpret_cast<uint8_t*>(&runtimeTlsModuleId), sizeof(runtimeTlsModuleId)) &&
                runtimeMemory->TryRead(0x0000000800000798ULL,
                    reinterpret_cast<uint8_t*>(&runtimeTlsOffset), sizeof(runtimeTlsOffset)) &&
                runtimeMemory->TryRead(0x00000008000007A0ULL,
                    reinterpret_cast<uint8_t*>(&runtimeTlsStaticOffset), sizeof(runtimeTlsStaticOffset)) &&
                runtimeTlsModuleId == 1 && runtimeTlsOffset == 6 &&
                static_cast<int64_t>(runtimeTlsStaticOffset) == -10,
            "runtime external TLS relocations did not resolve to liba.so's provider identity and offsets");
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
        throw;
    }
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
}

void TestRepeatedRuntimeTlsStartupAndTeardown() {
    const auto root = std::filesystem::current_path() / "layra_phase3c1_runtime_tls";
    std::filesystem::create_directories(root);
    const auto mainPath = root / "eboot.bin";
    WriteMultiModuleFixture(root / "liba.so", MakeGuestModuleElf({{}, "guest_func", {}, false, 1, false, true, true, "tls_export"}));
    WriteMultiModuleFixture(root / "libb.so", MakeGuestModuleElf({{}, {}, {}, false, 2, false, true}));
    WriteMultiModuleFixture(mainPath, MakeGuestModuleElf({{"liba.so", "libb.so"}, {},
        {"guest_func", "WB66evu8bsU"}, true, 4, false, false, false, {}, "tls_export"}));
    try {
        for (int iteration = 0; iteration < 100; ++iteration) {
            {
                auto runtime = Runtime::LayraRuntime::CreateDefault();
                runtime->SetModuleSearchPaths({root.string()});
                const auto result = runtime->RunDetailed(mainPath.string());
                Require(result.outcome == Runtime::ExecutionOutcome::GuestReturned,
                    "repeated runtime TLS startup failed at iteration " + std::to_string(iteration) + ": " + result.diagnostic);
                uint64_t providerModuleId = 0;
                Require(runtime->GetVirtualMemory()->TryRead(0x0000000800000790ULL,
                            reinterpret_cast<uint8_t*>(&providerModuleId), sizeof(providerModuleId)) &&
                        providerModuleId == 1,
                    "runtime TLS provider ID changed or failed to relocate at iteration " + std::to_string(iteration));
                const auto regions = runtime->GetVirtualMemory()->SnapshotRegions();
                const bool tlsMappingRetained = std::any_of(regions.begin(), regions.end(), [](const auto& region) {
                    return region.virtualAddress >= Loader::GuestTlsManager::TlsAddressBase &&
                        region.virtualAddress < Loader::GuestTlsManager::TlsAddressBase + 0x100000;
                });
                Require(!tlsMappingRetained, "runtime TLS mapping remained after startup execution returned");
            }
            RequireGuestImageReleased();
        }
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
        throw;
    }
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
}

void WriteRuntimeTlsContinuityFixture(const std::filesystem::path& root) {
    constexpr uint64_t mainImageBase = 0x0000000800000000ULL;
    auto aInit = RuntimeTlsCodeBuilder(0xB00, mainImageBase);
    aInit.CheckStage(0);
    aInit.CheckTls("tls_a", 0, 10);
    aInit.RecordTlsValue("tls_a", 0, 0);
    aInit.CheckTls("tls_a", 4, 0); // PT_TLS BSS starts zeroed
    aInit.WriteTls("tls_a", 0, 111);
    aInit.SetStage(1);
    auto aCode = aInit.Finish();
    RuntimeTlsElfSpec aSpec{{}, "tls_a", 10, 16, std::move(aCode), aInit.Accesses()};
    WriteMultiModuleFixture(root / "libtls_a.so", MakeRuntimeTlsElf(aSpec));

    auto bInit = RuntimeTlsCodeBuilder(0xB00, mainImageBase);
    bInit.CheckStage(1);
    bInit.CheckTls("tls_a", 0, 111); // external TLS relocation to dependency A
    bInit.CheckTls("tls_b", 0, 20);
    bInit.RecordTlsValue("tls_b", 0, 1);
    bInit.CheckTls("tls_b", 4, 0);
    bInit.WriteTls("tls_b", 0, 222);
    bInit.SetStage(2);
    auto bCode = bInit.Finish();
    RuntimeTlsElfSpec bSpec{{"libtls_a.so"}, "tls_b", 20, 32, std::move(bCode), bInit.Accesses()};
    WriteMultiModuleFixture(root / "libtls_b.so", MakeRuntimeTlsElf(bSpec));

    auto mainInit = RuntimeTlsCodeBuilder(0xB00, mainImageBase);
    mainInit.CheckStage(2);
    mainInit.CheckTls("tls_a", 0, 111);
    mainInit.CheckTls("tls_b", 0, 222);
    mainInit.CheckTls("tls_main", 0, 30);
    mainInit.RecordTlsValue("tls_main", 0, 2);
    mainInit.CheckTls("tls_main", 4, 0);
    mainInit.WriteTls("tls_main", 0, 333);
    mainInit.CallHleImport(0x880);
    mainInit.CheckTls("tls_a", 0, 111);
    mainInit.CheckTls("tls_b", 0, 222);
    mainInit.CheckTls("tls_main", 0, 333);
    mainInit.SetStage(3);
    auto mainInitCode = mainInit.Finish();

    auto mainEntry = RuntimeTlsCodeBuilder(0x200, mainImageBase);
    // The main image initializer is guest-driven. Entry calls it exactly once
    // before its own TLS checks, matching a retail CRT _start.
    mainEntry.CallAbsolute(0xB00);
    mainEntry.CheckStage(3);
    mainEntry.CheckTls("tls_a", 0, 111);
    mainEntry.RecordTlsValue("tls_a", 0, 3);
    mainEntry.CheckTls("tls_b", 0, 222);
    mainEntry.RecordTlsValue("tls_b", 0, 4);
    mainEntry.CheckTls("tls_main", 0, 333);
    mainEntry.RecordTlsValue("tls_main", 0, 5);
    mainEntry.SetStage(4);
    auto mainEntryCode = mainEntry.Finish();
    RuntimeTlsElfSpec mainSpec{{"libtls_b.so"}, "tls_main", 30, 64,
        std::move(mainInitCode), mainInit.Accesses(), std::move(mainEntryCode),
        mainEntry.Accesses(), true, "runtimeTlsTransition"};
    WriteMultiModuleFixture(root / "eboot.bin", MakeRuntimeTlsElf(mainSpec));
}

std::shared_ptr<Runtime::LayraRuntime> MakeRuntimeTlsContinuityRuntime(
    std::atomic<uint32_t>& hleCalls) {
    auto modules = std::make_shared<Layra::HLE::ModuleManager>();
    Require(modules->RegisterExport({"runtimeTlsTransition", "runtimeTlsTransition",
        "libRuntimeTlsTest", Layra::HLE::Generation::Gen5,
        [&hleCalls](Layra::HLE::CpuContext&) {
            hleCalls.fetch_add(1, std::memory_order_acq_rel);
            return static_cast<int>(Layra::HLE::OrbisGen2Result::ORBIS_GEN2_OK);
        }}), "could not register the fixture's HLE transition");
    modules->Freeze();
    return std::make_shared<Runtime::LayraRuntime>(
        std::make_shared<Memory::NativeVirtualMemory>(), modules,
        std::make_shared<Layra::HLE::PhysicalFileSystem>());
}

void TestRuntimeGuestTlsContinuity() {
    constexpr uint64_t mainImageBase = 0x0000000800000000ULL;
    constexpr uint64_t resultBase = mainImageBase + 0xD00;
    const auto root = std::filesystem::current_path() / "layra_phase3c1a_runtime_tls_continuity";
    std::filesystem::create_directories(root);
    WriteRuntimeTlsContinuityFixture(root);
    try {
        for (uint32_t iteration = 0; iteration < 100; ++iteration) {
            std::atomic<uint32_t> hleCalls{0};
            auto runtime = MakeRuntimeTlsContinuityRuntime(hleCalls);
            runtime->SetModuleSearchPaths({root.string()});
            const auto result = runtime->RunDetailed((root / "eboot.bin").string());
            Require(result.outcome == Runtime::ExecutionOutcome::GuestReturned &&
                    result.guestResult == Layra::HLE::OrbisGen2Result::ORBIS_GEN2_OK,
                "runtime TLS continuity guest did not return successfully at iteration " +
                    std::to_string(iteration) + ": " + result.diagnostic);
            Require(hleCalls.load(std::memory_order_acquire) == 1,
                "guest-driven main initializer did not perform exactly one HLE transition at iteration " +
                    std::to_string(iteration));

            auto memory = runtime->GetVirtualMemory();
            std::array<uint32_t, 7> observed{};
            Require(memory->TryRead(resultBase, reinterpret_cast<uint8_t*>(observed.data()), sizeof(observed)),
                "could not read guest-produced TLS continuity report at iteration " + std::to_string(iteration));
            Require(observed[0] == 4 && observed[1] == 10 && observed[2] == 20 && observed[3] == 30 &&
                    observed[4] == 111 && observed[5] == 222 && observed[6] == 333,
                "guest TLS report mismatch at iteration " + std::to_string(iteration) +
                    " (stage/initialA/initialB/initialMain/finalA/finalB/finalMain=" +
                    std::to_string(observed[0]) + "/" + std::to_string(observed[1]) + "/" +
                    std::to_string(observed[2]) + "/" + std::to_string(observed[3]) + "/" +
                    std::to_string(observed[4]) + "/" + std::to_string(observed[5]) + "/" +
                    std::to_string(observed[6]) + ")");

            const auto guestModules = runtime->GuestModules();
            Require(guestModules.size() == 3 && guestModules[0].name == "libtls_a.so" &&
                    guestModules[1].name == "libtls_b.so" && guestModules[2].name == "eboot.bin",
                "runtime did not load TLS modules in deterministic A, B, main order");
            Require(std::all_of(guestModules.begin(), guestModules.end(), [](const auto& module) {
                    return module.state == Loader::GuestModuleState::Initialized;
                }), "not all TLS-bearing modules completed their initializers");
            Require(guestModules[0].tlsAlignment == 16 && guestModules[1].tlsAlignment == 32 &&
                    guestModules[2].tlsAlignment == 64,
                "TLS fixture module alignment metadata was not preserved");
            const auto mainModule = std::find_if(guestModules.begin(), guestModules.end(),
                [](const auto& module) { return module.name == "eboot.bin"; });
            Require(mainModule != guestModules.end() && mainModule->image,
                "main TLS module metadata was not retained for relocation verification");
            std::shared_ptr<Loader::SelfImage> tlsA, tlsB;
            for (const auto& module : guestModules) {
                if (module.name == "libtls_a.so") tlsA = module.image;
                if (module.name == "libtls_b.so") tlsB = module.image;
            }
            Require(tlsA && tlsB, "TLS provider module images are missing");
            const int64_t expectedA = -static_cast<int64_t>(tlsA->TlsStaticOffset());
            const int64_t expectedB = -static_cast<int64_t>(tlsB->TlsStaticOffset());
            const int64_t expectedMain = -static_cast<int64_t>(mainModule->image->TlsStaticOffset());
            std::array<int64_t, 3> actualRelocations{};
            Require(memory->TryRead(mainImageBase + 0x900,
                    reinterpret_cast<uint8_t*>(actualRelocations.data()), sizeof(actualRelocations)) &&
                    actualRelocations[0] == expectedA && actualRelocations[1] == expectedB &&
                    actualRelocations[2] == expectedMain,
                "main module TPOFF64 relocations did not target A, B, and its own TLS block");
            const auto remainingRegions = memory->SnapshotRegions();
            Require(std::none_of(remainingRegions.begin(), remainingRegions.end(), [](const auto& region) {
                    return region.virtualAddress >= Loader::GuestTlsManager::TlsAddressBase &&
                        region.virtualAddress < Loader::GuestTlsManager::TlsAddressBase + 0x100000;
                }), "primary TLS context mapping survived runtime process-entry teardown");

            memory.reset();
            runtime.reset();
            RequireGuestImageReleased();
        }

        // Negative control: replace the logical guest TLS context after every
        // initializer has completed and immediately before process entry.
        std::atomic<uint32_t> negativeHleCalls{0};
        auto negativeRuntime = MakeRuntimeTlsContinuityRuntime(negativeHleCalls);
        negativeRuntime->SetModuleSearchPaths({root.string()});
        auto negativeMemory = negativeRuntime->GetVirtualMemory();
        negativeRuntime->SetBeforeProcessEntryHookForTesting(
            [negativeMemory](Cpu::CpuDispatcher& dispatcher, Loader::GuestTlsManager& manager) {
                dispatcher.SetGuestTlsContext(manager.CreateThreadContext(negativeMemory));
            });
        const auto negative = negativeRuntime->RunDetailed((root / "eboot.bin").string());
        Require(negative.outcome == Runtime::ExecutionOutcome::GuestException,
            "negative TLS context replacement did not propagate the guest process-entry verification trap: " +
                negative.diagnostic);
        Require(negativeHleCalls.load(std::memory_order_acquire) == 0,
            "negative control reached the main initializer's HLE transition after TLS replacement");
        std::array<uint32_t, 7> negativeReport{};
        Require(negativeMemory->TryRead(resultBase, reinterpret_cast<uint8_t*>(negativeReport.data()),
                    sizeof(negativeReport)) && negativeReport[0] == 2 &&
                negativeReport[1] == 10 && negativeReport[2] == 20 && negativeReport[3] == 0 &&
                negativeReport[4] == 0 && negativeReport[5] == 0 && negativeReport[6] == 0,
            "negative context replacement was not detected by guest process-entry checks");
        negativeMemory.reset();
        negativeRuntime.reset();
        RequireGuestImageReleased();
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
        throw;
    }
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    std::cout << "Runtime guest TLS continuity passed (100 positive runs and one context-replacement negative control).\n";
}
#endif

void TestSyntheticElfMetadata() {
    auto imageBytes = MakeSyntheticElf();
    BufferMemory memory;
    Layra::HLE::ModuleManager modules;
    Loader::SelfLoader loader;
    const auto image = loader.Load(imageBytes, memory, modules);
    const uint64_t base = 0x0000000800000000ULL;

    Require(image->EntryPoint() == base + 0x80, "entry point was not rebased");
    Require(image->RuntimeSymbols().contains("test_export"), "dynamic export symbol was not extracted");
    Require(image->RuntimeSymbols().at("test_export") == base + 0x700, "dynamic export address is incorrect");
    Require(image->InitFunctionEntryPoint() == base + 0x100, "DT_INIT was not collected");
    Require(image->PreInitializerFunctions() == std::vector<uint64_t>{ base + 0x150, base + 0x190 },
            "pre-initializers were not collected in array order");
    Require(image->InitializerFunctions() == std::vector<uint64_t>{ base + 0x1D0, base + 0x210 },
            "init-array entries were not collected in array order");
    Require(image->FinalizerFunctions() == std::vector<uint64_t>{base + 0x240, base + 0x230, base + 0x260},
            "finalizer metadata was not retained in reverse array order followed by DT_FINI");
}

void TestGuestModuleGraphAndResolution() {
    Loader::GuestModuleRegistry registry;
    Loader::GuestModule leaf;
    leaf.name = "libleaf.so";
    leaf.exports.push_back({"weak_api", 0x1000, 4, 2});
    registry.Add(std::move(leaf));
    Loader::GuestModule middle;
    middle.name = "libmiddle.so";
    middle.dependencies = {"libleaf.so"};
    middle.exports.push_back({"strong_api", 0x2000, 8, 1});
    middle.exports.push_back({"weak_api", 0x2004, 4, 1});
    registry.Add(std::move(middle));
    Loader::GuestModule main;
    main.name = "eboot.bin";
    main.dependencies = {"libmiddle.so"};
    registry.Add(std::move(main));
    Loader::GuestModule unrelated;
    unrelated.name = "unrelated.so";
    unrelated.exports.push_back({"unrelated_api", 0x3000, 8, 1});
    registry.Add(std::move(unrelated));
    const auto order = registry.DependencyOrder();
    const auto modules = registry.Modules();
    std::unordered_map<uint64_t, std::string> moduleNames;
    for (const auto& module : modules) moduleNames.emplace(module.id, module.name);
    Require(order.size() == 4, "guest module dependency order omitted a module");
    Require(moduleNames.at(order[0]) == "libleaf.so" &&
            moduleNames.at(order[1]) == "libmiddle.so" &&
            moduleNames.at(order[2]) == "eboot.bin" &&
            moduleNames.at(order[3]) == "unrelated.so",
            "guest module dependency order is not dependency-first");
    uint64_t address = 0;
    Require(registry.TryResolve("weak_api", address) && address == 0x2004,
            "strong guest export did not take precedence over weak export");
    Require(registry.TryResolve("strong_api", address) && address == 0x2000,
            "guest export was not resolved");
    Require(registry.ResolutionMap({"eboot.bin"}).contains("strong_api") &&
            !registry.ResolutionMap({"eboot.bin"}).contains("unrelated_api") &&
            registry.ResolutionMap(std::vector<std::string>{}).empty(),
            "module-scoped resolution admitted an unrelated sibling export");

    Loader::GuestModuleRegistry cycle;
    Loader::GuestModule first; first.name = "first"; first.dependencies = {"second"};
    Loader::GuestModule second; second.name = "second"; second.dependencies = {"first"};
    cycle.Add(std::move(first)); cycle.Add(std::move(second));
    bool cycleRejected = false;
    try { (void)cycle.DependencyOrder(); } catch (const std::runtime_error&) { cycleRejected = true; }
    Require(cycleRejected, "guest module dependency cycle was accepted");

    Loader::GuestModuleRegistry missing;
    Loader::GuestModule requester; requester.name = "requester"; requester.dependencies = {"absent"};
    missing.Add(std::move(requester));
    bool missingRejected = false;
    try { (void)missing.DependencyOrder(); } catch (const std::runtime_error&) { missingRejected = true; }
    Require(missingRejected, "missing guest module dependency was accepted");

    Loader::GuestModuleRegistry duplicate;
    Loader::GuestModule one; one.name = "one"; one.exports.push_back({"same", 0x1000, 8, 1});
    Loader::GuestModule two; two.name = "two"; two.exports.push_back({"same", 0x2000, 8, 1});
    duplicate.Add(std::move(one)); duplicate.Add(std::move(two));
    // ELF symbol lookup takes the first strong definition in load order;
    // retail FMOD modules intentionally re-export each other's NIDs, so a
    // later duplicate must be shadowed rather than rejected.
    const auto duplicateMap = duplicate.ResolutionMap();
    Require(duplicateMap.contains("same") && duplicateMap.at("same") == 0x1000,
            "first strong guest symbol in load order did not win");
    Require(duplicate.AddAlias("same_stem", "one"), "guest module alias was not registered");
    const auto aliasMap = duplicate.ResolutionMap({"same_stem"});
    Require(aliasMap.contains("same") && aliasMap.at("same") == 0x1000,
            "guest module alias did not resolve its module scope");
}

void TestTlsTemplateMetadata() {
    auto bytes = MakeGuestModuleElf({{}, {}, {}, false, 0, false, true});
    BufferMemory memory;
    Layra::HLE::ModuleManager modules;
    Loader::SelfLoader loader;
    const auto image = loader.Load(bytes, memory, modules);
    Require(image->TlsModuleId() != 0, "PT_TLS image did not receive a module identity");
    Require(image->TlsFileSize() == 4 && image->TlsMemorySize() == 16 && image->TlsAlignment() == 16,
        "PT_TLS sizes or alignment were not preserved");
    Require(image->TlsImageAddress() == image->ImageBase() + 0x900 &&
            image->TlsImage() == std::vector<uint8_t>{0xA1, 0xB2, 0xC3, 0xD4},
        "PT_TLS initialization image was not retained for Phase 3C");
    Require(image->TlsStaticOffset() == 16, "PT_TLS static Variant II offset was not calculated");
}

void TestTlsRelocations() {
    auto bytes = MakeGuestModuleElf({{}, {}, {}, false, 0, false, true, true});
    BufferMemory memory;
    Layra::HLE::ModuleManager modules;
    Loader::SelfLoader loader;
    const auto image = loader.Load(bytes, memory, modules);
    uint64_t dtpmod = 0, dtpoff = 0, tpoff = 0;
    Require(memory.TryRead(image->ImageBase() + 0x790, reinterpret_cast<uint8_t*>(&dtpmod), sizeof(dtpmod)) &&
            memory.TryRead(image->ImageBase() + 0x798, reinterpret_cast<uint8_t*>(&dtpoff), sizeof(dtpoff)) &&
            memory.TryRead(image->ImageBase() + 0x7A0, reinterpret_cast<uint8_t*>(&tpoff), sizeof(tpoff)),
        "TLS relocation destinations were not readable");
    Require(dtpmod == image->TlsModuleId(), "DTPMOD64 did not write the current TLS module ID");
    Require(dtpoff == 6, "DTPOFF64 did not add the symbol offset and relocation addend");
    Require(static_cast<int64_t>(tpoff) == -10, "TPOFF64 did not use the module's negative static offset");
}

void TestExternalTlsRelocations() {
    auto providerBytes = MakeGuestModuleElf({{}, {}, {}, true, 0, false, true, true, "tls_export"});
    auto consumerBytes = MakeGuestModuleElf({{}, {}, {}, false, 0, false, false, false, {}, "tls_export"});
    BufferMemory memory;
    Layra::HLE::ModuleManager hleModules;
    Loader::SelfLoader loader;
    const auto providerImage = loader.Load(providerBytes, memory, hleModules);
    Loader::GuestModule provider;
    provider.name = "libtls_provider.so";
    provider.image = providerImage;
    provider.tlsModuleId = providerImage->TlsModuleId();
    provider.tlsMemorySize = providerImage->TlsMemorySize();
    provider.tlsAlignment = providerImage->TlsAlignment();
    provider.exports = providerImage->Exports();
    Loader::GuestModuleRegistry registry;
    registry.Add(provider);
    uint64_t ordinaryAddress = 0;
    Require(!registry.TryResolve("tls_export", ordinaryAddress) &&
            !registry.ResolutionMap({"libtls_provider.so"}).contains("tls_export"),
        "TLS export leaked into ordinary function/data symbol resolution");
    const auto tlsSymbols = registry.TlsResolutionMap({"libtls_provider.so"});
    const auto consumerImage = loader.LoadAdditional(consumerBytes, memory, hleModules, nullptr,
        "", {}, {}, "libtls_consumer.so", tlsSymbols);
    uint64_t moduleId = 0;
    uint64_t moduleOffset = 0;
    uint64_t staticOffset = 0;
    Require(memory.TryRead(consumerImage->ImageBase() + 0x790,
                reinterpret_cast<uint8_t*>(&moduleId), sizeof(moduleId)) &&
            memory.TryRead(consumerImage->ImageBase() + 0x798,
                reinterpret_cast<uint8_t*>(&moduleOffset), sizeof(moduleOffset)) &&
            memory.TryRead(consumerImage->ImageBase() + 0x7A0,
                reinterpret_cast<uint8_t*>(&staticOffset), sizeof(staticOffset)),
        "external TLS relocation outputs could not be read");
    Require(moduleId == providerImage->TlsModuleId(), "external DTPMOD64 used the importing module ID");
    Require(moduleOffset == 6, "external DTPOFF64 did not use provider symbol offset plus addend");
    Require(static_cast<int64_t>(staticOffset) == -10,
        "external TPOFF64 did not use the provider static offset");

    bool missingProviderRejected = false;
    try {
        Loader::SelfLoader missingProviderLoader;
        BufferMemory missingMemory;
        (void)missingProviderLoader.LoadAdditional(consumerBytes, missingMemory, hleModules, nullptr,
            "", {}, {}, "missing_tls_consumer.so", {});
    } catch (const std::exception& error) {
        missingProviderRejected = std::string(error.what()).find("unresolved TLS provider") != std::string::npos;
    }
    Require(missingProviderRejected, "external TLS relocation without a provider was not explicitly rejected");
}

void TestGuestTlsManager() {
    Loader::GuestTlsManager manager;
    const std::vector<uint8_t> firstImage{0x11, 0x22, 0x33, 0x44};
    const std::vector<uint8_t> secondImage{0xA1, 0xB2};
    const auto firstOffset = manager.RegisterModule(1, firstImage, 16, 16, 0);
    const auto secondOffset = manager.RegisterModule(2, secondImage, 24, 32, 0);
    Require(firstOffset == 16 && secondOffset >= firstOffset + 24 && secondOffset % 32 == 0,
        "TLS modules were not laid out with aligned Variant II offsets");
    const auto biasedOffset = Loader::GuestTlsManager::CalculateStaticOffset(0, 24, 32, 4);
    Require(biasedOffset >= 24 && biasedOffset % 32 == 28 &&
            ((uint64_t{0} - biasedOffset - 4) & 31) == 0,
        "TLS layout did not preserve PT_TLS alignment bias");
    Require(manager.RegisterModule(1, firstImage, 16, 16, 0) == firstOffset,
        "identical TLS module registration was not stable");

    bool rejected = false;
    try { manager.RegisterModule(3, {1, 2, 3}, 2, 8, 0); }
    catch (const std::invalid_argument&) { rejected = true; }
    Require(rejected, "TLS manager accepted a file image larger than PT_TLS memory size");
    rejected = false;
    try { manager.RegisterModule(3, {}, 8, 3, 0); }
    catch (const std::invalid_argument&) { rejected = true; }
    Require(rejected, "TLS manager accepted non-power-of-two alignment");
    rejected = false;
    try { (void)Loader::GuestTlsManager::CalculateStaticOffset(UINT64_MAX - 4, 8, 8, 0); }
    catch (const std::overflow_error&) { rejected = true; }
    Require(rejected, "TLS layout arithmetic overflow was not rejected");

    auto memory = std::make_shared<BufferMemory>();
    auto first = manager.CreateThreadContext(memory);
    auto second = manager.CreateThreadContext(memory);
    Require(first->ThreadPointer() != second->ThreadPointer(), "TLS contexts reused a guest thread pointer");
    Require(first->ThreadPointer() % manager.MaximumModuleAlignment() == 0,
        "guest thread pointer does not satisfy module alignment");
    const uint64_t firstAddress = first->ResolveAddress(1, 0);
    const uint64_t repeatedFirstAddress = first->ResolveAddress(1, 0);
    const uint64_t secondContextAddress = second->ResolveAddress(1, 0);
    Require(firstAddress == repeatedFirstAddress && firstAddress != secondContextAddress,
        "TLS resolver did not preserve per-context address identity and thread isolation");
    Require(first->ResolveAddress(2, 0) % 32 == second->ResolveAddress(2, 0) % 32,
        "TLS resolver did not preserve module alignment across contexts");
    bool invalidLookupRejected = false;
    try { (void)first->ResolveAddress(0, 0); }
    catch (const std::invalid_argument&) { invalidLookupRejected = true; }
    Require(invalidLookupRejected, "TLS resolver accepted reserved module ID zero");
    invalidLookupRejected = false;
    try { (void)first->ResolveAddress(99, 0); }
    catch (const std::invalid_argument&) { invalidLookupRejected = true; }
    Require(invalidLookupRejected, "TLS resolver accepted an unknown module ID");
    invalidLookupRejected = false;
    try { (void)first->ResolveAddress(1, 16); }
    catch (const std::out_of_range&) { invalidLookupRejected = true; }
    Require(invalidLookupRejected, "TLS resolver accepted an offset at the end of the module block");
    uint8_t bytes[16]{};
    Require(memory->TryRead(firstAddress, bytes, sizeof(bytes)),
        "first module TLS block was not mapped");
    Require(std::equal(firstImage.begin(), firstImage.end(), bytes), "TLS initialization image was not copied");
    Require(std::all_of(bytes + firstImage.size(), bytes + sizeof(bytes), [](uint8_t b) { return b == 0; }),
        "TLS memory beyond the initialization image was not zeroed");
    uint8_t firstValue = 0x71;
    uint8_t secondValue = 0x92;
    Require(memory->TryWrite(firstAddress, &firstValue, 1) &&
            memory->TryWrite(secondContextAddress, &secondValue, 1),
        "could not write independent TLS contexts");
    uint8_t observedFirst = 0, observedSecond = 0;
    Require(memory->TryRead(firstAddress, &observedFirst, 1) &&
            memory->TryRead(secondContextAddress, &observedSecond, 1) &&
            observedFirst == firstValue && observedSecond == secondValue,
        "writes to independent TLS contexts were not isolated");

    // The DTV is synthetic: TP+8 points at generation/max-id/block pointers,
    // with the block pointers starting at DTV+16. The static Variant II block
    // addresses must remain unchanged.
    uint64_t dtvPointer = 0, dtvGeneration = 0, dtvMaxId = 0, dtvModuleOne = 0, dtvEntry = 0;
    Require(memory->TryRead(first->ThreadPointer() + 8, reinterpret_cast<uint8_t*>(&dtvPointer), 8) &&
            dtvPointer == first->ThreadPointer() + Loader::GuestTlsManager::DtvStorageOffset &&
            memory->TryRead(dtvPointer, reinterpret_cast<uint8_t*>(&dtvGeneration), 8) &&
            memory->TryRead(dtvPointer + 8, reinterpret_cast<uint8_t*>(&dtvMaxId), 8) &&
            memory->TryRead(dtvPointer + 16 + 8, reinterpret_cast<uint8_t*>(&dtvModuleOne), 8) &&
            dtvGeneration == manager.Generation() && dtvMaxId == 2 && dtvModuleOne == firstAddress,
        "created TLS context did not expose the expected generation/max-id/static DTV entries");

    const uint32_t generationBeforeLate = manager.Generation();
    const uint64_t staticSizeBeforeLate = manager.StaticSize();
    const std::vector<uint8_t> lateImage{0x5A, 0xA5, 0x10};
    const uint64_t lateOffset = manager.RegisterModule(5, lateImage, 32, 16, 0);
    Require(lateOffset == 0 && manager.Generation() == generationBeforeLate + 1 &&
            manager.StaticSize() == staticSizeBeforeLate && manager.HasDynamicModules(),
        "late TLS module changed the static Variant II layout or did not bump the generation");
    const auto lateSnapshot = manager.Snapshot();
    Require(lateSnapshot.modules.at(5).dynamic && lateSnapshot.maximumModuleId == 5,
        "late TLS module was not identified as dynamic in the manager identity table");

    const uint64_t firstLate = first->ResolveAddress(5, 0);
    const uint64_t secondLate = second->ResolveAddress(5, 0);
    Require(firstLate != secondLate && firstLate % 16 == 0 && secondLate % 16 == 0 &&
            firstLate >= first->ThreadPointer() && secondLate >= second->ThreadPointer(),
        "late TLS blocks were not allocated independently per thread with module alignment");
    uint8_t lateBytes[32]{};
    Require(memory->TryRead(firstLate, lateBytes, sizeof(lateBytes)) &&
            std::equal(lateImage.begin(), lateImage.end(), lateBytes),
        "late TLS initialization image was not copied into the lazy block");
    uint64_t lateDtvGeneration = 0, lateDtvMaxId = 0, lateDtvEntry = 0;
    Require(memory->TryRead(dtvPointer, reinterpret_cast<uint8_t*>(&lateDtvGeneration), 8) &&
            memory->TryRead(dtvPointer + 8, reinterpret_cast<uint8_t*>(&lateDtvMaxId), 8) &&
            memory->TryRead(dtvPointer + 16 + 5 * 8, reinterpret_cast<uint8_t*>(&lateDtvEntry), 8) &&
            lateDtvGeneration == manager.Generation() && lateDtvMaxId == 5 && lateDtvEntry == firstLate,
        "resolving a late TLS module did not refresh the guest DTV generation and block pointer");
    Require(memory->TryRead(second->ThreadPointer() + 8, reinterpret_cast<uint8_t*>(&dtvPointer), 8) &&
            memory->TryRead(dtvPointer + 16 + 5 * 8, reinterpret_cast<uint8_t*>(&dtvEntry), 8) &&
            dtvEntry == secondLate,
        "the second thread did not publish its independent late TLS block pointer");
    uint8_t lateValue = 0x66;
    uint8_t secondLateValue = 0x33;
    Require(memory->TryWrite(firstLate, &lateValue, 1) &&
                memory->TryWrite(secondLate, &secondLateValue, 1),
        "could not write independent late TLS blocks");
    uint8_t observedLate = 0;
    Require(memory->TryRead(secondLate, &observedLate, 1) && observedLate == secondLateValue,
        "late TLS blocks from two threads were not isolated");

    bool lateRejected = false;
    try { (void)first->ResolveAddress(5, 32); }
    catch (const std::out_of_range&) { lateRejected = true; }
    Require(lateRejected, "late TLS resolver accepted an offset at the end of the module block");
    lateRejected = false;
    try { (void)manager.RegisterModule(Loader::GuestTlsManager::MaximumModuleId + 1, {}, 8, 8, 0); }
    catch (const std::invalid_argument&) { lateRejected = true; }
    Require(lateRejected, "TLS manager accepted a module ID beyond the bounded DTV capacity");
    Require(manager.RegisterModule(7, {}, 2 * Loader::GuestTlsManager::DynamicAreaSize, 16, 0) == 0,
        "manager rejected a dynamically registered large late module before allocation");
    lateRejected = false;
    try { (void)first->ResolveAddress(7, 0); }
    catch (const std::runtime_error&) { lateRejected = true; }
    Require(lateRejected, "per-thread dynamic TLS area did not reject an exhausted allocation");

    const auto mappedCount = memory->SnapshotRegions().size();
    first.reset();
    Require(memory->SnapshotRegions().size() + 1 == mappedCount,
        "TLS mapping was not released when its guest thread context stopped");
    second.reset();
    Require(memory->SnapshotRegions().empty(),
        "all TLS mappings were not released when their guest thread contexts stopped");
}

#ifdef _WIN32
void TestGuestTlsResolverExecution() {
    constexpr uint64_t guestCodeAddress = 0x0000000801100000ULL;
    constexpr uint64_t tlsIndexAddress = guestCodeAddress + 0x2000;
    constexpr uint64_t resolverStubAddress = guestCodeAddress + 0x3000;
    auto memory = std::make_shared<Memory::NativeVirtualMemory>();
    auto modules = std::make_shared<Layra::HLE::ModuleManager>();
    Require(modules->RegisterExport(Layra::HLE::MakeGenericTlsResolverExport()),
        "could not register generic ELF TLS resolver for synthetic guest");
    modules->Freeze();

    Loader::GuestTlsManager tlsManager;
    const uint32_t moduleId = 7;
    tlsManager.RegisterModule(moduleId, {10, 0, 0, 0}, 16, 16, 0);
    auto firstContext = tlsManager.CreateThreadContext(memory);
    auto replacementContext = tlsManager.CreateThreadContext(memory);

    memory->Map(guestCodeAddress, 0x4000, 0, nullptr, 0,
        Loader::ProgramHeaderFlags::Read | Loader::ProgramHeaderFlags::Write |
        Loader::ProgramHeaderFlags::Execute);
    const uint8_t trapStub[] = {0x0F, 0x0B, 0xC3};
    Require(memory->TryWrite(resolverStubAddress, trapStub, sizeof(trapStub)),
        "could not write generic TLS HLE trap stub");
    const uint64_t tlsIndex[2] = {moduleId, 0};
    Require(memory->TryWrite(tlsIndexAddress, reinterpret_cast<const uint8_t*>(tlsIndex), sizeof(tlsIndex)),
        "could not write guest tls_index structure");

    auto makeResolverCheck = [&](uint8_t expected, bool writeNewValue) {
        std::vector<uint8_t> code{0x48, 0xBF}; // mov rdi, tls_index
        auto append64 = [&](uint64_t value) {
            const auto* bytes = reinterpret_cast<const uint8_t*>(&value);
            code.insert(code.end(), bytes, bytes + sizeof(value));
        };
        append64(tlsIndexAddress);
        code.push_back(0x48); code.push_back(0xB8); // mov rax, resolver stub
        append64(resolverStubAddress);
        code.push_back(0xFF); code.push_back(0xD0); // call rax (HLE transition)
        code.push_back(0x83); code.push_back(0x38); code.push_back(expected); // cmp dword [rax], expected
        code.push_back(0x75);
        code.push_back(writeNewValue ? 9 : 3); // jne failure
        if (writeNewValue) {
            code.insert(code.end(), {0xC7, 0x00, 111, 0, 0, 0}); // mov dword [rax], 111
        }
        code.insert(code.end(), {0x31, 0xC0, 0xC3}); // xor eax,eax; ret
        code.insert(code.end(), {0xC7, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xC3}); // failure: poison TLS value
        return code;
    };
    const auto initializer = makeResolverCheck(10, true);
    const auto entry = makeResolverCheck(111, false);
    Require(memory->TryWrite(guestCodeAddress, initializer.data(), initializer.size()) &&
            memory->TryWrite(guestCodeAddress + 0x100, entry.data(), entry.size()),
        "could not write guest TLS resolver fixture code");

    Cpu::CpuDispatcher dispatcher(memory, modules);
    const std::unordered_map<uint64_t, std::string> imports{{resolverStubAddress, "__tls_get_addr"}};
    dispatcher.SetGuestTlsContext(firstContext);
    Require(dispatcher.DispatchFunction(guestCodeAddress, Layra::HLE::Generation::Gen5, imports) ==
            Layra::HLE::OrbisGen2Result::ORBIS_GEN2_OK,
        "guest TLS initializer did not resolve, verify, and mutate its TLS block");
    Require(dispatcher.DispatchFunction(guestCodeAddress + 0x100, Layra::HLE::Generation::Gen5, imports) ==
            Layra::HLE::OrbisGen2Result::ORBIS_GEN2_OK,
        "guest TLS value did not persist through a second resolver HLE transition");

    dispatcher.SetGuestTlsContext(replacementContext);
    Require(dispatcher.DispatchFunction(guestCodeAddress + 0x100, Layra::HLE::Generation::Gen5, imports) !=
            Layra::HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP,
        "replacement-context guest verification did not execute to completion");
    uint32_t replacementValue = 0;
    Require(memory->TryRead(replacementContext->ResolveAddress(moduleId, 0),
                reinterpret_cast<uint8_t*>(&replacementValue), sizeof(replacementValue)) &&
            replacementValue == UINT32_MAX,
        "replacing the logical TLS context did not take the guest verification failure path");
    dispatcher.SetGuestTlsContext(nullptr);
}

void TestNativeGuestFsExecutionOnce(uint64_t iteration) {
    constexpr uint64_t guestCodeAddress = 0x0000000801000000ULL;
    constexpr uint64_t hleStubAddress = guestCodeAddress + 0x100;
    const uint64_t expectedValue = 0x1122334455667788ULL + iteration;
    const uint64_t finalValue = expectedValue + 1;
    const uint64_t independentValue = 0x8877665544332200ULL + iteration;
    const uint64_t hleHostMarker = 0xFA11BACC00112233ULL + iteration;
    thread_local uint64_t hostTlsBoundary = 0xABCDEF0123456789ULL;
    std::atomic<uint32_t> hleCalls{0};
    std::atomic_bool hostTlsPreserved{false};
    auto cancelToken = std::make_shared<std::atomic_bool>(false);

    auto modules = std::make_shared<Layra::HLE::ModuleManager>();
    Require(modules->RegisterExport({"nativeTlsProbeNid", "nativeTlsProbe", "libNativeTlsProbe",
        Layra::HLE::Generation::Gen5, [&](Layra::HLE::CpuContext& context) {
            const uint32_t callIndex = hleCalls.fetch_add(1, std::memory_order_acq_rel);
            if (callIndex == 0) {
                hostTlsBoundary = hleHostMarker;
            } else if (callIndex == 1) {
                hostTlsPreserved.store(hostTlsBoundary == hleHostMarker, std::memory_order_release);
                uint64_t guestValue = 0;
                const bool readable = context.TryReadUInt64(context.fsBase - 8, guestValue);
                if (!readable || guestValue != finalValue)
                    return context.SetReturn(Layra::HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
            }
            return context.SetReturn(Layra::HLE::OrbisGen2Result::ORBIS_GEN2_OK);
        }}), "could not register synthetic native TLS HLE export");
    Require(modules->RegisterExport({"nativeTlsCancelNid", "nativeTlsCancel", "libNativeTlsProbe",
        Layra::HLE::Generation::Gen5, [cancelToken](Layra::HLE::CpuContext& context) {
            cancelToken->store(true, std::memory_order_release);
            return context.SetReturn(Layra::HLE::OrbisGen2Result::ORBIS_GEN2_OK);
        }}), "could not register synthetic TLS cancellation HLE export");

    auto memory = std::make_shared<Memory::NativeVirtualMemory>();
    std::vector<uint8_t> code;
    auto append = [&](std::initializer_list<uint8_t> bytes) { code.insert(code.end(), bytes); };
    auto append64 = [&](uint64_t value) {
        const auto* bytes = reinterpret_cast<const uint8_t*>(&value);
        code.insert(code.end(), bytes, bytes + sizeof(value));
    };
    append({0x48, 0xB8}); append64(expectedValue); // mov rax, imm64
    append({0x64, 0x48, 0x89, 0x04, 0x25, 0xF8, 0xFF, 0xFF, 0xFF}); // mov fs:[-8], rax
    append({0x48, 0xB8}); append64(hleStubAddress);
    append({0xFF, 0xD0}); // call rax -> first HLE transition
    append({0x64, 0x48, 0x8B, 0x04, 0x25, 0xF8, 0xFF, 0xFF, 0xFF}); // mov rax, fs:[-8]
    append({0x48, 0x83, 0xC0, 0x01});
    append({0x64, 0x48, 0x89, 0x04, 0x25, 0xF8, 0xFF, 0xFF, 0xFF}); // mov fs:[-8], rax
    append({0x48, 0xB8}); append64(hleStubAddress);
    append({0xFF, 0xD0}); // call rax -> second HLE transition
    append({0xC3});
    if (code.size() > 0x100) throw std::runtime_error("native TLS guest code overlaps its HLE stub");
    code.resize(0x102, 0);
    code[0x100] = 0x0F;
    code[0x101] = 0x0B;
    code.resize(0x200, 0);
    append({0x48, 0xB8}); append64(independentValue);
    append({0x64, 0x48, 0x89, 0x04, 0x25, 0xF8, 0xFF, 0xFF, 0xFF}); // second thread: mov fs:[-8], rax
    append({0xC3});
    code[0x180] = 0x0F;
    code[0x181] = 0x0B;
    code.resize(0x300, 0);
    append({0x48, 0xB8}); append64(expectedValue + 0x100);
    append({0x64, 0x48, 0x89, 0x04, 0x25, 0xF8, 0xFF, 0xFF, 0xFF}); // TLS write before cancel
    append({0x48, 0xB8}); append64(guestCodeAddress + 0x180);
    append({0xFF, 0xD0});
    append({0x48, 0xB8}); append64(guestCodeAddress + 0x180);
    append({0xFF, 0xD0, 0xC3}); // HLE sets cancel; second trap observes it
    code.resize(0x400, 0);
    append({0x48, 0xB8}); append64(expectedValue + 0x200);
    append({0x64, 0x48, 0x89, 0x04, 0x25, 0xF8, 0xFF, 0xFF, 0xFF}); // TLS write before fault
    append({0x48, 0x31, 0xC0, 0x48, 0x8B, 0x00, 0xC3}); // read null -> guest AV
    code.resize(0x500, 0);
    memory->Map(guestCodeAddress, 0x1000, 0, code.data(), code.size(),
        Loader::ProgramHeaderFlags::Read | Loader::ProgramHeaderFlags::Execute);

    Loader::GuestTlsManager tlsManager;
    const std::vector<uint8_t> tlsTemplate(16, 0);
    tlsManager.RegisterModule(1, tlsTemplate, 16, 16, 0);
    tlsManager.RegisterModule(2, tlsTemplate, 16, 16, 0);
    auto logicalThread = tlsManager.CreateThreadContext(memory);
    auto independentThread = tlsManager.CreateThreadContext(memory);
    Require(logicalThread->ThreadPointer() != independentThread->ThreadPointer(),
        "native guest contexts received the same thread pointer");
    // This fixture verifies native FS/GS context switching and host thread_local
    // survival across HLE traps, so it explicitly selects the diagnostic native
    // engine. Logical-TLS behaviour under the recompiler is covered by the
    // guest-TLS resolver and runtime continuity suites.
    Cpu::CpuDispatcher dispatcher(memory, modules,
        std::make_shared<Cpu::DirectExecutionBackend>(modules));
    dispatcher.SetGuestTlsContext(logicalThread);
    const auto result = dispatcher.DispatchFunction(guestCodeAddress, Layra::HLE::Generation::Gen5,
        {{hleStubAddress, "nativeTlsProbeNid"}});
    Require(result == Layra::HLE::OrbisGen2Result::ORBIS_GEN2_OK,
        "native guest FS execution/HLE transition did not complete successfully at iteration " +
            std::to_string(iteration) + ": " + dispatcher.LastError());
    uint64_t observedValue = 0;
    Require(memory->TryRead(logicalThread->ThreadPointer() - 8,
            reinterpret_cast<uint8_t*>(&observedValue), sizeof(observedValue)) && observedValue == finalValue,
        "actual guest FS-relative read/write did not preserve the expected TLS value");
    Require(hleCalls.load(std::memory_order_acquire) == 2,
        "guest did not complete both HLE transitions while using native FS TLS");
    Require(hostTlsPreserved.load(std::memory_order_acquire),
        "host thread_local did not survive consecutive HLE calls on the guest worker");

    dispatcher.SetGuestTlsContext(independentThread);
    const auto independentResult = dispatcher.DispatchFunction(guestCodeAddress + 0x200,
        Layra::HLE::Generation::Gen5);
    Require(independentResult == Layra::HLE::OrbisGen2Result::ORBIS_GEN2_OK,
        "independent native guest TLS context did not execute successfully");
    uint64_t independentObserved = 0;
    Require(memory->TryRead(independentThread->ThreadPointer() - 8,
                reinterpret_cast<uint8_t*>(&independentObserved), sizeof(independentObserved)) &&
            independentObserved == independentValue,
        "actual FS-relative guest write did not reach the independent TLS context");
    Require(memory->TryRead(logicalThread->ThreadPointer() - 8,
                reinterpret_cast<uint8_t*>(&observedValue), sizeof(observedValue)) && observedValue == finalValue,
        "independent native TLS context modified another logical thread's TLS block");

    dispatcher.SetGuestTlsContext(logicalThread);
    cancelToken->store(false, std::memory_order_release);
    Cpu::CpuExecutionOptions cancellationOptions;
    cancellationOptions.cancellationToken = cancelToken;
    const auto canceledResult = dispatcher.DispatchFunction(guestCodeAddress + 0x300,
        Layra::HLE::Generation::Gen5, {{guestCodeAddress + 0x100, "nativeTlsProbeNid"},
            {guestCodeAddress + 0x180, "nativeTlsCancelNid"}}, {}, cancellationOptions);
    Require(canceledResult == Layra::HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED,
        "cooperative cancellation did not restore TLS worker state at iteration " +
            std::to_string(iteration) + ": " + dispatcher.LastError());
    Require(memory->TryRead(logicalThread->ThreadPointer() - 8,
                reinterpret_cast<uint8_t*>(&observedValue), sizeof(observedValue)) &&
            observedValue == expectedValue + 0x100,
        "guest TLS storage did not remain alive through cooperative cancellation");

    const auto faultResult = dispatcher.DispatchFunction(guestCodeAddress + 0x400,
        Layra::HLE::Generation::Gen5);
    Require(faultResult == Layra::HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT,
        "guest access violation did not restore TLS worker state at iteration " +
            std::to_string(iteration) + ": " + dispatcher.LastError());
    Require(memory->TryRead(logicalThread->ThreadPointer() - 8,
                reinterpret_cast<uint8_t*>(&observedValue), sizeof(observedValue)) &&
            observedValue == expectedValue + 0x200,
        "guest TLS storage did not remain valid through a guest access violation");
}

void TestNativeGuestFsExecution() {
    for (uint64_t iteration = 0; iteration < 100; ++iteration)
        TestNativeGuestFsExecutionOnce(iteration);
}
#endif

#ifdef _WIN32
void TestRuntimeInitializerExecutionOrder() {
    const auto path = std::filesystem::current_path() / "layra_phase1_synthetic.elf";
    const auto image = MakeRunnableSyntheticElf();
    {
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        Require(file.is_open(), "could not create synthetic executable fixture");
        file.write(reinterpret_cast<const char*>(image.data()), static_cast<std::streamsize>(image.size()));
        Require(file.good(), "could not write synthetic executable fixture");
    }

    try {
        const auto runtime = Runtime::LayraRuntime::CreateDefault();
        const auto result = runtime->Run(path.string());
        Require(result == Layra::HLE::OrbisGen2Result::ORBIS_GEN2_OK, "synthetic runtime returned failure");
        uint32_t observedOrder = 0;
        Require(runtime->GetVirtualMemory()->TryRead(0x0000000800000000ULL + 0x800,
            reinterpret_cast<uint8_t*>(&observedOrder), sizeof(observedOrder)), "could not read synthetic initializer result");
        Require(observedOrder == 12345, "runtime did not execute preinit, DT_INIT, and init_array in order");
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        throw;
    }
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}
#endif

void TestMalformedProgramHeaderOffset() {
    auto imageBytes = MakeSyntheticElf();
    Loader::ElfHeader elf{};
    std::memcpy(&elf, imageBytes.data(), sizeof(elf));
    elf.programHeaderOffset = UINT64_MAX;
    Store(imageBytes, 0, elf);

    BufferMemory memory;
    Layra::HLE::ModuleManager modules;
    Loader::SelfLoader loader;
    bool rejected = false;
    try {
        (void)loader.Load(imageBytes, memory, modules);
    } catch (const std::exception&) {
        rejected = true;
    }
    Require(rejected, "overflowing program-header offset was accepted");
}

void TestNativeMemoryRangeValidation() {
    Memory::NativeVirtualMemory memory;
    bool overflowRejected = false;
    try {
        memory.Map(UINT64_MAX - 7, 16, 0, nullptr, 0, Loader::ProgramHeaderFlags::Read);
    } catch (const std::overflow_error&) {
        overflowRejected = true;
    }
    Require(overflowRejected, "overflowing guest mapping range was accepted");

    bool nullDataRejected = false;
    try {
        memory.Map(0x00007F0000000000ULL, 0x1000, 0, nullptr, 1, Loader::ProgramHeaderFlags::Read);
    } catch (const std::invalid_argument&) {
        nullDataRejected = true;
    }
    Require(nullDataRejected, "null mapping source was accepted");
    Require(!memory.TryRead(UINT64_MAX - 3, nullptr, 8), "out-of-range guest read was accepted");

#ifdef _WIN32
    constexpr uint64_t readOnlyAddress = 0x0000000500000000ULL;
    memory.Map(readOnlyAddress, 0x1000, 0, nullptr, 0, Loader::ProgramHeaderFlags::Read);
    uint8_t value = 0;
    Require(memory.TryRead(readOnlyAddress, &value, 1), "read from a readable guest page failed");
    Require(!memory.TryWrite(readOnlyAddress, &value, 1), "write to a read-only guest page was accepted");

    constexpr uint64_t partialBase = 0x0000000600000000ULL;
    constexpr uint64_t spanningSize = 0x22000ULL;
    const auto readWrite = Loader::ProgramHeaderFlags::Read | Loader::ProgramHeaderFlags::Write;
    for (uint64_t iteration = 0; iteration < 100; ++iteration) {
        const uint64_t base = partialBase + iteration * 0x40000ULL;
        memory.Map(base, spanningSize, 0, nullptr, 0, readWrite);
        const uint8_t leftMarker = 0xA1;
        const uint8_t rightMarker = 0xB2;
        Require(memory.TryWrite(base, &leftMarker, 1) &&
                memory.TryWrite(base + spanningSize - 1, &rightMarker, 1),
            "could not populate pages around a partial-unmap hole");
        Require(memory.Unmap(base + 0x1000, 0x2000),
            "partial unmap across the first Windows reservation granule failed");
        uint8_t observed = 0;
        Require(memory.TryRead(base, &observed, 1) && observed == leftMarker &&
                memory.TryRead(base + spanningSize - 1, &observed, 1) && observed == rightMarker,
            "partial unmap damaged neighboring committed pages");
        Require(!memory.TryRead(base + 0x1000, &observed, 1),
            "partially unmapped guest page remained readable");
        const auto remaining = memory.SnapshotRegions();
        Require(std::any_of(remaining.begin(), remaining.end(), [&](const auto& region) {
                    return region.virtualAddress == base && region.memorySize == 0x1000;
                }) && std::any_of(remaining.begin(), remaining.end(), [&](const auto& region) {
                    return region.virtualAddress == base + 0x3000 &&
                        region.memorySize == spanningSize - 0x3000;
                }),
            "partial unmap bookkeeping did not preserve the left and right mappings");
        Require(memory.Unmap(base, 0x1000), "left partial mapping could not be released");
        MEMORY_BASIC_INFORMATION reserved{};
        Require(VirtualQuery(reinterpret_cast<const void*>(base), &reserved, sizeof(reserved)) != 0 &&
                reserved.State == MEM_RESERVE,
            "unmap released a Windows reservation still needed by a neighboring mapping");
        Require(memory.Unmap(base + 0x3000, spanningSize - 0x3000),
            "remaining multi-granule mapping could not be released");
        MEMORY_BASIC_INFORMATION released{};
        Require(VirtualQuery(reinterpret_cast<const void*>(base), &released, sizeof(released)) != 0 &&
                released.State == MEM_FREE,
            "repeated partial map/unmap cycle leaked a reservation");
    }
#endif
}

#ifdef _WIN32
void TestGuestFunctionReturnsToHost() {
    auto memory = std::make_shared<Memory::NativeVirtualMemory>();
    auto modules = std::make_shared<Layra::HLE::ModuleManager>();
    const uint64_t guestCode = 0x0000000800000000ULL;
    memory->Map(guestCode, 0x1000, 0, nullptr, 0,
        Loader::ProgramHeaderFlags::Read | Loader::ProgramHeaderFlags::Write | Loader::ProgramHeaderFlags::Execute);
    const uint8_t returnInstruction[] = { 0xC3 };
    Require(memory->TryWrite(guestCode, returnInstruction, sizeof(returnInstruction)), "could not write synthetic guest function");

    Cpu::CpuDispatcher dispatcher(memory, modules);
    const auto result = dispatcher.DispatchFunction(guestCode, Layra::HLE::Generation::Gen5);
    Require(result == Layra::HLE::OrbisGen2Result::ORBIS_GEN2_OK, "guest return sentinel did not report success");
}

void WriteFixture(const std::filesystem::path& path, const std::vector<uint8_t>& image) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    Require(file.is_open(), "could not create synthetic executable fixture");
    file.write(reinterpret_cast<const char*>(image.data()), static_cast<std::streamsize>(image.size()));
    Require(file.good(), "could not write synthetic executable fixture");
}

void RequireGuestImageReleased() {
    MEMORY_BASIC_INFORMATION info{};
    const auto queried = VirtualQuery(reinterpret_cast<const void*>(0x0000000800000000ULL),
                                      &info, sizeof(info));
    Require(queried != 0 && info.State == MEM_FREE,
            "guest executable mapping remained allocated after runtime destruction");
}

void TestRepeatedGuestExecution() {
    auto memory = std::make_shared<Memory::NativeVirtualMemory>();
    auto modules = std::make_shared<Layra::HLE::ModuleManager>();
    constexpr uint64_t guestCode = 0x0000000800000000ULL;
    memory->Map(guestCode, 0x1000, 0, nullptr, 0,
        Loader::ProgramHeaderFlags::Read | Loader::ProgramHeaderFlags::Write | Loader::ProgramHeaderFlags::Execute);
    const uint8_t returnInstruction[] = { 0xC3 };
    Require(memory->TryWrite(guestCode, returnInstruction, sizeof(returnInstruction)),
            "could not write repeated-execution guest function");

    Cpu::CpuDispatcher dispatcher(memory, modules);
    for (int iteration = 0; iteration < 100; ++iteration) {
        const auto result = dispatcher.DispatchFunction(guestCode, Layra::HLE::Generation::Gen5);
        Require(result == Layra::HLE::OrbisGen2Result::ORBIS_GEN2_OK,
                "repeated guest execution failed at iteration " + std::to_string(iteration));
    }
}

#ifdef _MSC_VER
bool gHostRegisterProbeDispatchSucceeded = false;

extern "C" void RunGuestDispatchProbe() {
    try {
        auto memory = std::make_shared<Memory::NativeVirtualMemory>();
        auto modules = std::make_shared<Layra::HLE::ModuleManager>();
        constexpr uint64_t guestCode = 0x0000000800000000ULL;
        memory->Map(guestCode, 0x1000, 0, nullptr, 0,
            Loader::ProgramHeaderFlags::Read | Loader::ProgramHeaderFlags::Write |
            Loader::ProgramHeaderFlags::Execute);
        const uint8_t returnInstruction[] = { 0xC3 };
        if (!memory->TryWrite(guestCode, returnInstruction, sizeof(returnInstruction))) return;
        Cpu::CpuDispatcher dispatcher(memory, modules);
        gHostRegisterProbeDispatchSucceeded =
            dispatcher.DispatchFunction(guestCode, Layra::HLE::Generation::Gen5) ==
            Layra::HLE::OrbisGen2Result::ORBIS_GEN2_OK;
    } catch (...) {
        gHostRegisterProbeDispatchSucceeded = false;
    }
}

void TestHostNonvolatileRegisterPreservation() {
    const uint64_t preserved = LayraHostRegisterProbe();
    Require(preserved == 0xFF, "host nonvolatile GPR preservation mask was " + std::to_string(preserved));
    Require(gHostRegisterProbeDispatchSucceeded, "guest dispatch failed inside host register probe");
}
#endif

void TestFailedLoadCleanup() {
    const auto path = std::filesystem::current_path() / "layra_phase21_invalid.elf";
    WriteFixture(path, std::vector<uint8_t>{ 0x4E, 0x4F, 0x54, 0x45, 0x4C, 0x46 });
    auto runtime = Runtime::LayraRuntime::CreateDefault();
    bool failed = false;
    try {
        (void)runtime->Run(path.string());
    } catch (const std::exception&) {
        failed = true;
    }
    runtime.reset();
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    Require(failed, "malformed executable unexpectedly loaded");
    RequireGuestImageReleased();
}

void TestInitializerFailureCleanup() {
    const auto path = std::filesystem::current_path() / "layra_phase21_initializer_failure.elf";
    auto image = MakeRunnableSyntheticElf();
    image[0x150] = 0x0F;
    image[0x151] = 0x0B; // guest UD2: initializer must fail with a CPU trap
    WriteFixture(path, image);
    auto runtime = Runtime::LayraRuntime::CreateDefault();
    const auto result = runtime->Run(path.string());
    runtime.reset();
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    Require(result == Layra::HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP,
            "guest initializer trap was not reported as a CPU failure");
    RequireGuestImageReleased();
}

void TestRepeatedRuntimeLifecycle() {
    const auto path = std::filesystem::current_path() / "layra_phase21_lifecycle.elf";
    const auto image = MakeRunnableSyntheticElf();
    WriteFixture(path, image);
    try {
        for (int iteration = 0; iteration < 100; ++iteration) {
            auto runtime = Runtime::LayraRuntime::CreateDefault();
            const auto result = runtime->Run(path.string());
            Require(result == Layra::HLE::OrbisGen2Result::ORBIS_GEN2_OK,
                    "runtime execution failed at lifecycle iteration " + std::to_string(iteration));
            runtime.reset();
            RequireGuestImageReleased();
        }
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        throw;
    }
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

void TestPhase21LifecycleSuite() {
    TestGuestFunctionReturnsToHost();
    TestRepeatedGuestExecution();
#ifdef _MSC_VER
    TestHostNonvolatileRegisterPreservation();
#endif
    TestFailedLoadCleanup();
    TestInitializerFailureCleanup();
    TestRepeatedRuntimeLifecycle();
}

void TestRuntimeStateAndAsyncExecution() {
    using Runtime::ExecutionOutcome;
    using Runtime::RuntimeState;
    Require(Runtime::IsValidRuntimeTransition(RuntimeState::Idle, RuntimeState::Loading),
        "Idle -> Loading should be valid");
    Require(Runtime::IsValidRuntimeTransition(RuntimeState::Loading, RuntimeState::Initializing),
        "Loading -> Initializing should be valid");
    Require(Runtime::IsValidRuntimeTransition(RuntimeState::Initializing, RuntimeState::Running),
        "Initializing -> Running should be valid");
    Require(Runtime::IsValidRuntimeTransition(RuntimeState::Running, RuntimeState::Stopping),
        "Running -> Stopping should be valid");
    Require(Runtime::IsValidRuntimeTransition(RuntimeState::Stopping, RuntimeState::Stopped),
        "Stopping -> Stopped should be valid");
    Require(!Runtime::IsValidRuntimeTransition(RuntimeState::Running, RuntimeState::Loading),
        "Running -> Loading must be rejected");
    Require(!Runtime::IsValidRuntimeTransition(RuntimeState::Idle, RuntimeState::Running),
        "Idle -> Running must be rejected");

    const auto path = std::filesystem::current_path() / "layra_phase3a_async.elf";
    WriteFixture(path, std::vector<uint8_t>{ 1 }); // physical existence/size; test FS supplies ELF bytes
    auto fileSystem = std::make_shared<ControlledFileSystem>(MakeRunnableSyntheticElf(), true);
    auto runtime = std::make_shared<Runtime::LayraRuntime>(
        std::make_shared<Memory::NativeVirtualMemory>(),
        std::make_shared<Layra::HLE::ModuleManager>(), fileSystem);

    auto task = runtime->StartAsync(path.string());
    Require(fileSystem->WaitForRead(std::chrono::seconds(3)), "async worker did not reach file loading");
    Require(runtime->GetState() == RuntimeState::Loading, "async run did not publish Loading state");
    bool concurrentRejected = false;
    try { (void)runtime->StartAsync(path.string()); }
    catch (const std::logic_error&) { concurrentRejected = true; }
    Require(concurrentRejected, "concurrent runtime launch was not rejected");
    Require(runtime->RequestStop(), "first stop request was rejected");
    Require(runtime->RequestStop(), "repeated stop request was not idempotent");
    Require(runtime->GetState() == RuntimeState::Stopping, "stop request did not publish Stopping state");
    Require(!task->WaitFor(std::chrono::milliseconds(10)), "blocked load unexpectedly completed before release");
    Require(task->SnapshotResult().outcome == ExecutionOutcome::ShutdownTimeout,
        "timed out stop was not reported while resources remained in use");
    fileSystem->Release();
    Require(task->WaitFor(std::chrono::seconds(5)), "cooperative load cancellation did not complete");
    task->Join();
    Require(task->Result().outcome == ExecutionOutcome::CooperativelyCancelled,
        "stop during loading did not report cooperative cancellation");
    Require(runtime->GetState() == RuntimeState::Stopped, "cancelled runtime did not reach Stopped");
    task.reset();

    for (int iteration = 0; iteration < 100; ++iteration) {
        auto repeated = runtime->StartAsync(path.string());
        Require(repeated->WaitFor(std::chrono::seconds(5)),
            "repeated asynchronous runtime did not finish at iteration " + std::to_string(iteration));
        repeated->Join();
        Require(repeated->Result().outcome == ExecutionOutcome::GuestReturned,
            "repeated asynchronous guest failed at iteration " + std::to_string(iteration));
    }

    fileSystem->SetBytes(std::vector<uint8_t>{ 0x4E, 0x4F, 0x54, 0x45, 0x4C, 0x46 });
    auto failedLoad = runtime->StartAsync(path.string());
    Require(failedLoad->WaitFor(std::chrono::seconds(5)), "malformed async load did not finish");
    failedLoad->Join();
    Require(failedLoad->Result().outcome == ExecutionOutcome::ExecutableLoadFailure,
        "async malformed executable was not classified as a load failure");
    Require(runtime->GetState() == RuntimeState::Failed, "load failure did not publish Failed state");
    failedLoad.reset();

    auto badInitializerImage = MakeRunnableSyntheticElf();
    badInitializerImage[0x150] = 0x0F;
    badInitializerImage[0x151] = 0x0B;
    fileSystem->SetBytes(std::move(badInitializerImage));
    auto failedInitializer = runtime->StartAsync(path.string());
    Require(failedInitializer->WaitFor(std::chrono::seconds(5)), "failing initializer did not finish");
    failedInitializer->Join();
    Require(failedInitializer->Result().outcome == ExecutionOutcome::InitializerFailure,
        "initializer trap was not classified as an initializer failure");
    Require(runtime->GetState() == RuntimeState::Failed, "initializer failure did not publish Failed state");
    failedInitializer.reset();

    auto faultingImage = MakeRunnableSyntheticElf();
    faultingImage[0x900] = 0x0F;
    faultingImage[0x901] = 0x0B;
    fileSystem->SetBytes(std::move(faultingImage));
    auto guestFault = runtime->StartAsync(path.string());
    Require(guestFault->WaitFor(std::chrono::seconds(5)), "guest exception did not finish");
    guestFault->Join();
    Require(guestFault->Result().outcome == ExecutionOutcome::GuestException,
        "guest exception was not distinguished from a host backend failure");
    guestFault.reset();

    fileSystem->SetBytes(MakeRunnableImportElf());
    auto unsupportedImport = runtime->StartAsync(path.string());
    Require(unsupportedImport->WaitFor(std::chrono::seconds(5)), "unsupported HLE import did not finish");
    unsupportedImport->Join();
    Require(unsupportedImport->Result().outcome == ExecutionOutcome::UnsupportedOperation,
        "unsupported import was reported as successful guest execution");
    unsupportedImport.reset();

    auto exitImage = MakeRunnableSyntheticElf();
    exitImage[0x900] = 0xFF; // call rsi, which points to the mapped guest exit callback
    exitImage[0x901] = 0xD6;
    exitImage[0x902] = 0xC3;
    fileSystem->SetBytes(std::move(exitImage));
    auto exitTask = runtime->StartAsync(path.string());
    Require(exitTask->WaitFor(std::chrono::seconds(5)), "guest exit callback did not finish");
    exitTask->Join();
    Require(exitTask->Result().outcome == ExecutionOutcome::GuestRequestedExit,
        "guest-requested process exit was conflated with an ordinary return");
    Require(runtime->GetState() == RuntimeState::Stopped, "guest exit did not reach Stopped state");
    exitTask.reset();

    runtime.reset();
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

int RunUnresponsiveGuestChild(const std::filesystem::path& path) {
    auto image = MakeRunnableSyntheticElf();
    image[0x900] = 0xEB; // process entry spins without reaching an HLE boundary
    image[0x901] = 0xFE;
    WriteFixture(path, image);
    auto runtime = Runtime::LayraRuntime::CreateDefault();
    std::atomic_bool entryReached{false};
    runtime->SetBeforeProcessEntryHookForTesting(
        [&](Cpu::CpuDispatcher&, Loader::GuestTlsManager&) {
            entryReached.store(true, std::memory_order_release);
        });
    // Native execution can spin without reaching a cooperative boundary, which
    // is exactly the unresponsive-guest condition this child isolates. The
    // recompiler checks cancellation at every block boundary instead.
    runtime->SetCpuBackend(Cpu::CpuBackendKind::DirectExecution);
    auto task = runtime->StartAsync(path.string());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!entryReached.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!entryReached.load(std::memory_order_acquire)) {
        std::cerr << "unresponsive child: process-entry hook was not reached\n";
        return 20;
    }
    if (runtime->GetState() != Runtime::RuntimeState::Running) {
        std::cerr << "unresponsive child: runtime was not Running at process entry\n";
        return 20;
    }
    // Let the native worker enter the guest spin before asking it to stop;
    // otherwise a stop can legitimately win the race and complete
    // cooperatively before the unresponsive condition exists.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (!runtime->RequestStop()) {
        std::cerr << "unresponsive child: first RequestStop was rejected\n";
        return 21;
    }
    if (runtime->RequestStop() == false) {
        std::cerr << "unresponsive child: second RequestStop returned false\n";
        return 22;
    }
    if (task->WaitFor(std::chrono::milliseconds(150))) {
        const auto snapshot = task->SnapshotResult();
        std::cerr << "unresponsive child: native worker finished within 150 ms; outcome="
                  << Runtime::ExecutionOutcomeName(snapshot.outcome)
                  << " state=" << Runtime::RuntimeStateName(runtime->GetState())
                  << " backend='" << runtime->LastBackendName() << "' diagnostic='"
                  << snapshot.diagnostic << "'\n";
        return 23;
    }
    if (task->SnapshotResult().outcome != Runtime::ExecutionOutcome::ShutdownTimeout) {
        std::cerr << "unresponsive child: snapshot outcome was not ShutdownTimeout\n";
        return 24;
    }
    if (runtime->GetState() != Runtime::RuntimeState::Stopping) {
        std::cerr << "unresponsive child: runtime did not enter Stopping\n";
        return 25;
    }
    if (runtime->GetVirtualMemory()->SnapshotRegions().empty()) {
        std::cerr << "unresponsive child: guest memory was torn down early\n";
        return 26;
    }

    std::weak_ptr<Runtime::LayraRuntime> retainedRuntime = runtime;
    task->Detach();
    task.reset();
    runtime.reset();
    if (retainedRuntime.expired()) return 27;
    // This child process deliberately exits while native guest code is still
    // spinning. CTest supervises it externally so the test runner cannot hang.
    ExitProcess(0);
}

void TestUnresponsiveGuestIsolation() {
    const auto path = std::filesystem::current_path() / "layra_phase3a_unresponsive.elf";
    std::array<wchar_t, MAX_PATH> executable{};
    const DWORD length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    Require(length > 0 && length < executable.size(), "could not resolve test executable path");
    std::wstring command = L"\"" + std::wstring(executable.data(), length) +
        L"\" --unresponsive-child \"" + path.wstring() + L"\"";

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    Require(CreateProcessW(executable.data(), command.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process) != 0,
        "could not launch isolated unresponsive-guest child");
    const DWORD wait = WaitForSingleObject(process.hProcess, 10000);
    if (wait == WAIT_TIMEOUT) {
        TerminateProcess(process.hProcess, 99);
        WaitForSingleObject(process.hProcess, INFINITE);
    }
    DWORD exitCode = 0;
    GetExitCodeProcess(process.hProcess, &exitCode);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    Require(wait == WAIT_OBJECT_0 && exitCode == 0,
        "unresponsive guest child exceeded its external timeout or failed its shutdown assertions (exit " +
            std::to_string(exitCode) + ")");
}
#endif
}

void TestGuestFileSystemThroughRecompiler() {
    using namespace Layra::Libs::Kernel;
    const auto root = std::filesystem::current_path() / "layra_guest_fs_runtime";
    const auto content = root / "content";
    const auto titleRoot = root / "title";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(content);
    {
        std::ofstream asset(content / "asset.bin", std::ios::binary);
        asset << "asset-data";
    }

    const std::string nidOpen = "1G3lF1Gg1k8";
    const std::string nidRead = "Cg4srZ6TKbU";
    const std::string nidLseek = "oib76F-12fk";
    const std::string nidFstat = "kBwCPsYX-m4";
    const std::string nidClose = "UK2Tl2DWUns";
    const std::string nidStat = "eV9wAD2riIA";
    const std::string nidWrite = "4wSze92BhLI";
    auto image = MakeGuestModuleElf({{}, {}, {nidOpen, nidRead, nidLseek, nidFstat, nidClose,
        nidStat, nidWrite}, false, 0});
    // Keep the fixture's dynamic tables and GOT in their documented low area;
    // the guest body uses the free 0xB00-0xFFF tail and the ELF entry points
    // at that body directly.
    Store(image, 0x18, uint64_t{0xB00});

    constexpr uint64_t gotOpen = 0x780;
    constexpr uint64_t gotRead = 0x788;
    constexpr uint64_t gotLseek = 0x790;
    constexpr uint64_t gotFstat = 0x798;
    constexpr uint64_t gotClose = 0x7A0;
    constexpr uint64_t gotStat = 0x7A8;
    constexpr uint64_t gotWrite = 0x7B0;
    constexpr uint64_t slotFd = 0x7C0;
    constexpr uint64_t slotRead = 0x7C8;
    constexpr uint64_t slotSeek = 0x7D0;
    constexpr uint64_t slotFstat = 0x7D8;
    constexpr uint64_t slotClose = 0x7E0;
    constexpr uint64_t slotBad = 0x7E8;
    constexpr uint64_t slotStat = 0x7F0;
    constexpr uint64_t slotSaveFd = 0x7F8;
    constexpr uint64_t slotWrite = 0x800;
    constexpr uint64_t slotClose2 = 0x808;
    constexpr uint64_t slotErrno = 0x810;
    constexpr uint64_t pathGood = 0x820;
    constexpr uint64_t pathBad = 0x850;
    constexpr uint64_t pathSave = 0x880;
    constexpr uint64_t buffer = 0x8B0;
    constexpr uint64_t statBuffer = 0x8C0;
    constexpr uint64_t statBuffer2 = 0x940;
    constexpr uint64_t saveBuffer = 0x9C0;
    constexpr uint64_t codeAddress = 0xB00;

    std::vector<uint8_t> code;
    auto emit = [&](std::initializer_list<uint8_t> bytes) {
        code.insert(code.end(), bytes.begin(), bytes.end());
    };
    auto imm64 = [&](uint8_t reg, uint64_t value) {
        emit({0x48, static_cast<uint8_t>(0xB8 + reg)});
        const auto* bytes = reinterpret_cast<const uint8_t*>(&value);
        code.insert(code.end(), bytes, bytes + sizeof(value));
    };
    auto callGot = [&](uint64_t got) {
        const int32_t displacement = static_cast<int32_t>(
            got - (codeAddress + code.size() + 7));
        emit({0x48, 0x8B, 0x05});
        const auto* bytes = reinterpret_cast<const uint8_t*>(&displacement);
        code.insert(code.end(), bytes, bytes + sizeof(displacement));
        emit({0xFF, 0xD0});
    };
    auto loadSlot = [&](uint8_t reg, uint64_t slot) {
        const int32_t displacement = static_cast<int32_t>(
            slot - (codeAddress + code.size() + 7));
        emit({0x48, 0x8B, static_cast<uint8_t>(0x05 | (reg << 3))});
        const auto* bytes = reinterpret_cast<const uint8_t*>(&displacement);
        code.insert(code.end(), bytes, bytes + sizeof(displacement));
    };
    auto storeRax = [&](uint64_t slot) {
        const int32_t displacement = static_cast<int32_t>(
            slot - (codeAddress + code.size() + 7));
        emit({0x48, 0x89, 0x05});
        const auto* bytes = reinterpret_cast<const uint8_t*>(&displacement);
        code.insert(code.end(), bytes, bytes + sizeof(displacement));
    };

    emit({0x48, 0x83, 0xEC, 0x08}); // sub rsp, 8
    imm64(7, 0x0000000800000000ULL + pathGood);
    emit({0x31, 0xF6}); // xor esi, esi (O_RDONLY)
    callGot(gotOpen);
    storeRax(slotFd);
    loadSlot(7, slotFd);
    imm64(6, 0x0000000800000000ULL + buffer);
    emit({0xBA, 0x08, 0x00, 0x00, 0x00}); // mov edx, 8
    callGot(gotRead);
    storeRax(slotRead);
    loadSlot(7, slotFd);
    emit({0x31, 0xF6, 0x31, 0xD2}); // whence = SEEK_SET
    callGot(gotLseek);
    storeRax(slotSeek);
    loadSlot(7, slotFd);
    imm64(6, 0x0000000800000000ULL + statBuffer);
    callGot(gotFstat);
    storeRax(slotFstat);
    imm64(7, 0x0000000800000000ULL + pathGood);
    imm64(6, 0x0000000800000000ULL + statBuffer2);
    callGot(gotStat);
    storeRax(slotStat);
    loadSlot(7, slotFd);
    callGot(gotClose);
    storeRax(slotClose);

    // Writable mount: create a file, write bytes, then close it.
    imm64(7, 0x0000000800000000ULL + pathSave);
    emit({0xBE, 0x02, 0x06, 0x00, 0x00}); // O_RDWR | O_CREAT | O_TRUNC
    emit({0xBA, 0xA4, 0x01, 0x00, 0x00}); // 0644
    callGot(gotOpen);
    storeRax(slotSaveFd);
    loadSlot(7, slotSaveFd);
    imm64(6, 0x0000000800000000ULL + saveBuffer);
    emit({0xBA, 0x03, 0x00, 0x00, 0x00}); // 3 bytes
    callGot(gotWrite);
    storeRax(slotWrite);
    loadSlot(7, slotSaveFd);
    callGot(gotClose);
    storeRax(slotClose2);

    imm64(7, 0x0000000800000000ULL + pathBad);
    emit({0x31, 0xF6});
    callGot(gotOpen);
    storeRax(slotBad);
    // Guest errno is the 32-bit TLS slot at fsBase + 0x40.
    emit({0x64, 0x8B, 0x04, 0x25, 0x40, 0x00, 0x00, 0x00});
    storeRax(slotErrno);
    emit({0x48, 0x83, 0xC4, 0x08}); // add rsp, 8
    emit({0x31, 0xC0, 0xC3});       // xor eax, eax; ret
    Require(code.size() < 0x500, "guest filesystem test code exceeds its fixture area");
    std::memcpy(image.data() + codeAddress, code.data(), code.size());
    const std::string goodPath = "/app0/asset.bin";
    const std::string badPath = "/app0/missing.bin";
    const std::string savePath = "/savedata0/out.bin";
    std::memcpy(image.data() + pathGood, goodPath.c_str(), goodPath.size() + 1);
    std::memcpy(image.data() + pathBad, badPath.c_str(), badPath.size() + 1);
    std::memcpy(image.data() + pathSave, savePath.c_str(), savePath.size() + 1);
    std::memcpy(image.data() + saveBuffer, "abc", 3);

    const auto ebootPath = root / "eboot.bin";
    WriteMultiModuleFixture(ebootPath, image);

    auto files = std::make_shared<GuestFileSystem>();
    std::string mountError;
    auto modules = std::make_shared<Layra::HLE::ModuleManager>();
    KernelFileExports::RegisterExports(*modules, files);
    modules->Freeze();
    auto runtime = std::make_shared<Runtime::LayraRuntime>(
        std::make_shared<Memory::NativeVirtualMemory>(), modules,
        std::make_shared<Layra::HLE::PhysicalFileSystem>(), files);
    runtime->SetModuleSearchPaths({root.string()});
    Require(runtime->SetGuestTitleMounts(content.string(), titleRoot.string(), mountError),
        "runtime rejected per-title guest mounts: " + mountError);
    Require(std::filesystem::is_directory(titleRoot / "temp0"),
        "per-title temp mount was not created");

    const auto result = runtime->RunDetailed(ebootPath.string());
    Require(result.outcome == Runtime::ExecutionOutcome::GuestReturned,
        "guest filesystem run did not return cleanly: " + result.diagnostic);
    Require(runtime->LastBackendName() == "AsmJitRecompiler_x64",
        "guest filesystem run used backend '" + runtime->LastBackendName() + "'");
    auto memory = runtime->GetVirtualMemory();
    constexpr uint64_t mainBase = 0x0000000800000000ULL;
    auto readSlot = [&](uint64_t slot) {
        uint64_t value = 0;
        Require(memory->TryRead(mainBase + slot, reinterpret_cast<uint8_t*>(&value),
                    sizeof(value)), "guest result slot is unreadable");
        return value;
    };
    Require(static_cast<int64_t>(readSlot(slotFd)) >= 0, "guest open did not return a descriptor");
    Require(readSlot(slotRead) == 8, "guest read did not return the requested byte count");
    Require(readSlot(slotSeek) == 0, "guest lseek did not report the start offset");
    Require(readSlot(slotFstat) == 0, "guest fstat did not succeed");
    Require(readSlot(slotClose) == 0, "guest close did not succeed");
    Require(readSlot(slotStat) == 0, "guest stat did not succeed");
    Require(readSlot(slotSaveFd) != static_cast<uint64_t>(-1),
        "guest writable open did not return a descriptor");
    Require(readSlot(slotWrite) == 3, "guest write did not return the byte count");
    Require(readSlot(slotClose2) == 0, "guest writable close did not succeed");
    Require(static_cast<int64_t>(readSlot(slotBad)) == -1, "guest bad-path open did not fail");
    Require(readSlot(slotErrno) == ENOENT, "guest bad-path errno was not ENOENT");
    GuestStat stat{};
    Require(memory->TryRead(mainBase + statBuffer, reinterpret_cast<uint8_t*>(&stat), sizeof(stat)),
        "guest stat result is unreadable");
    Require(stat.st_size == 10, "guest fstat reported the wrong file size");
    char bytes[8]{};
    Require(memory->TryRead(mainBase + buffer, reinterpret_cast<uint8_t*>(bytes), sizeof(bytes)),
        "guest read buffer is unreadable");
    Require(std::memcmp(bytes, "asset-da", 8) == 0, "guest read returned the wrong bytes");
    GuestStat stat2{};
    Require(memory->TryRead(mainBase + statBuffer2, reinterpret_cast<uint8_t*>(&stat2),
                sizeof(stat2)),
        "guest stat result is unreadable");
    Require(stat2.st_size == 10, "guest stat reported the wrong file size");
    {
        std::ifstream saved(titleRoot / "savedata0" / "out.bin", std::ios::binary);
        std::string savedBytes((std::istreambuf_iterator<char>(saved)),
                               std::istreambuf_iterator<char>());
        Require(savedBytes == "abc", "guest write did not reach the writable mount");
    }
    Require(files->OpenHandleCount() == 0, "guest filesystem leaked a descriptor after close");

    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    std::cout << "Guest filesystem execution passed (loader -> recompiler -> HLE -> mounted file).\n";
}

void TestRecompilerProductionGuestIntegration() {
    constexpr uint64_t mainBase = 0x0000000800000000ULL;
    constexpr uint64_t initializerResult = mainBase + 0x800;
    constexpr uint64_t resolvedResult = mainBase + 0x804;
    constexpr uint64_t unresolvedResult = mainBase + 0x808;
    constexpr uint64_t gotSlot0 = mainBase + 0x780;
    constexpr uint64_t gotSlot1 = mainBase + 0x788;
    constexpr uint64_t importStubBase = 0x0000700000000000ULL;
    const std::string resolvedNid = "jqb7HntFQFc";
    const std::string unresolvedNid = "K9mVeXQ2LpZ";
    const auto root = std::filesystem::current_path() / "layra_recompiler_integration";
    std::filesystem::create_directories(root);
    const auto ebootPath = root / "eboot.bin";
    // Production loader input: one resolvable HLE import and one that no
    // registry provides. Both reach the guest through loader-written
    // JUMP_SLOT relocations, never through a hand-built import map.
    WriteMultiModuleFixture(ebootPath,
        MakeGuestModuleElf({{}, {}, {resolvedNid, unresolvedNid}, true, 4}));

    auto makeRegistry = [&](bool provideUnresolved) {
        auto modules = std::make_shared<Layra::HLE::ModuleManager>();
        Require(modules->RegisterExport({resolvedNid, "integrationResolved", "libIntegration",
            Layra::HLE::Generation::Gen5, [](Layra::HLE::CpuContext& context) {
                return context.SetReturn(0x2A);
            }}), "could not register integration HLE export");
        if (provideUnresolved) {
            Require(modules->RegisterExport({unresolvedNid, "integrationSecond", "libIntegration",
                Layra::HLE::Generation::Gen5, [](Layra::HLE::CpuContext& context) {
                    return context.SetReturn(0x2B);
                }}), "could not register second integration HLE export");
        }
        modules->Freeze();
        return modules;
    };
    auto makeRuntime = [&](std::shared_ptr<Layra::HLE::ModuleManager> modules) {
        auto runtime = std::make_shared<Runtime::LayraRuntime>(
            std::make_shared<Memory::NativeVirtualMemory>(), std::move(modules),
            std::make_shared<Layra::HLE::PhysicalFileSystem>());
        runtime->SetModuleSearchPaths({root.string()});
        return runtime;
    };

    try {
        // --- Negative control: an unresolved import must be reported, must
        // return ORBIS_GEN2_ERROR_NOT_FOUND to the guest, and must continue
        // execution rather than fabricating success or falling back. ---
        {
            auto runtime = makeRuntime(makeRegistry(false));
            Require(runtime->GetCpuBackend() == Cpu::CpuBackendKind::Recompiler,
                "runtime did not default to the dynamic recompiler");
            Layra::Logging::Log::Instance().Clear();
            const auto result = runtime->RunDetailed(ebootPath.string());
            Require(runtime->LastBackendName() == "AsmJitRecompiler_x64",
                "production guest did not execute through the recompiler (backend '" +
                    runtime->LastBackendName() + "')");
            Require(result.outcome == Runtime::ExecutionOutcome::UnsupportedOperation,
                "unresolved import did not surface as an unsupported operation: " + result.diagnostic);
            uint32_t unresolvedValue = 0;
            auto memory = runtime->GetVirtualMemory();
            Require(memory->TryRead(unresolvedResult, reinterpret_cast<uint8_t*>(&unresolvedValue),
                        sizeof(unresolvedValue)),
                "unresolved-import guest result was not written to memory");
            Require(unresolvedValue == static_cast<uint32_t>(
                        Layra::HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND),
                "unresolved import did not return ORBIS_GEN2_ERROR_NOT_FOUND to the guest");
            uint32_t resolvedValue = 0;
            Require(memory->TryRead(resolvedResult, reinterpret_cast<uint8_t*>(&resolvedValue),
                        sizeof(resolvedValue)) && resolvedValue == 0x2A,
                "resolved import value was lost before the unresolved import ran");
            size_t setupWarnings = 0;
            size_t unresolvedHits = 0;
            size_t backendSetupWarnings = 0;
            for (const auto& entry : Layra::Logging::Log::Instance().Snapshot()) {
                if (entry.message.find("Import setup warning") != std::string::npos &&
                    entry.message.find(unresolvedNid) != std::string::npos) {
                    ++setupWarnings;
                    Require(entry.level == Layra::Logging::LogLevel::Warning &&
                            entry.category == "LOADER" &&
                            entry.message.find("module 'eboot.bin'") != std::string::npos &&
                            entry.message.find("not an unresolved import hit") != std::string::npos,
                        "unresolved import setup warning was not labelled clearly: " + entry.message);
                }
                if (entry.message.find("Unresolved import hit: NID '" + unresolvedNid + "'") !=
                    std::string::npos) {
                    ++unresolvedHits;
                }
                if (entry.message.find("Unresolved import NID") != std::string::npos) {
                    ++backendSetupWarnings;
                }
            }
            Require(setupWarnings == 1,
                "expected one unresolved import setup warning for the module/NID, got " +
                    std::to_string(setupWarnings));
            Require(unresolvedHits == 1,
                "expected one unresolved import hit log entry, got " +
                    std::to_string(unresolvedHits));
            Require(backendSetupWarnings == 0,
                "per-dispatch unresolved import setup warnings were still logged");
        }

        // --- Positive production path: loader relocations, HLE registry,
        // recompiler execution, guest-visible results, clean termination. ---
        {
            auto runtime = makeRuntime(makeRegistry(true));
            const auto result = runtime->RunDetailed(ebootPath.string());
            Require(result.outcome == Runtime::ExecutionOutcome::GuestReturned,
                "production guest did not terminate cleanly through the recompiler: " +
                    result.diagnostic + " / " + runtime->LastExecutionDiagnostics());
            Require(result.guestResult == Layra::HLE::OrbisGen2Result::ORBIS_GEN2_OK,
                "production guest reported a non-zero guest result");
            Require(runtime->LastBackendName() == "AsmJitRecompiler_x64",
                "positive production guest used backend '" + runtime->LastBackendName() + "'");
            Require(runtime->GetSnapshot().state == Runtime::RuntimeState::Stopped,
                "runtime did not reach Stopped after clean guest termination");

            uint32_t initializerValue = 0, resolvedValue = 0, unresolvedValue = 0;
            uint64_t stub0 = 0, stub1 = 0;
            auto memory = runtime->GetVirtualMemory();
            Require(memory->TryRead(initializerResult, reinterpret_cast<uint8_t*>(&initializerValue),
                        sizeof(initializerValue)) && initializerValue == 0,
                "runtime executed the main image initializer before guest entry");
            Require(memory->TryRead(resolvedResult, reinterpret_cast<uint8_t*>(&resolvedValue),
                        sizeof(resolvedValue)) && resolvedValue == 0x2A,
                "guest did not receive the first HLE handler's return value");
            Require(memory->TryRead(unresolvedResult, reinterpret_cast<uint8_t*>(&unresolvedValue),
                        sizeof(unresolvedValue)) && unresolvedValue == 0x2B,
                "guest did not receive the second HLE handler's return value");
            Require(memory->TryRead(gotSlot0, reinterpret_cast<uint8_t*>(&stub0), sizeof(stub0)) &&
                    memory->TryRead(gotSlot1, reinterpret_cast<uint8_t*>(&stub1), sizeof(stub1)) &&
                    stub0 >= importStubBase && stub1 >= importStubBase && stub0 != stub1,
                "loader did not place distinct import stubs into the guest relocation slots");

            const auto modules = runtime->GuestModules();
            Require(modules.size() == 1 && modules[0].name == "eboot.bin" &&
                    modules[0].state == Loader::GuestModuleState::Initialized,
                "production guest module did not reach the Initialized state");
            Require(modules[0].imports.size() == 2 &&
                    modules[0].imports[0].resolution == Loader::ImportResolutionKind::HleExport &&
                    modules[0].imports[0].libraryName == "libIntegration" &&
                    modules[0].imports[1].resolution == Loader::ImportResolutionKind::HleExport,
                "loader did not record both HLE import resolutions");
            Require(modules[0].image->ImportStubs().size() == 2,
                "loader did not retain both import stub identities");
        }

        // --- Explicit diagnostic native engine: same fixture, selected by the
        // owner rather than by an implicit runtime fallback. ---
        {
            auto runtime = makeRuntime(makeRegistry(true));
            runtime->SetCpuBackend(Cpu::CpuBackendKind::DirectExecution);
            const auto result = runtime->RunDetailed(ebootPath.string());
            Require(result.outcome == Runtime::ExecutionOutcome::GuestReturned,
                "explicit native diagnostic backend failed the same guest: " + result.diagnostic);
            Require(runtime->LastBackendName() == "DirectExecution_Win64",
                "explicit backend selection reported '" + runtime->LastBackendName() + "'");
            uint32_t resolvedValue = 0;
            Require(runtime->GetVirtualMemory()->TryRead(resolvedResult,
                        reinterpret_cast<uint8_t*>(&resolvedValue), sizeof(resolvedValue)) &&
                    resolvedValue == 0x2A,
                "native diagnostic run did not receive the HLE return value");
        }

        // --- Checked guest memory: an unmapped load must become an explicit
        // guest/backend fault, not a host crash inside generated code. ---
        {
            auto faultingImage = MakeGuestModuleElf({{}, {}, {}, true, 0});
            const uint8_t faultingCode[] = {0x48, 0x31, 0xC0, 0x48, 0x8B, 0x00, 0xC3};
                // xor rax, rax; mov rax, [rax]; ret
            std::memcpy(faultingImage.data() + 0x200, faultingCode, sizeof(faultingCode));
            const auto faultingPath = root / "fault.bin";
            WriteMultiModuleFixture(faultingPath, faultingImage);
            auto runtime = makeRuntime(makeRegistry(true));
            const auto result = runtime->RunDetailed(faultingPath.string());
            Require(result.outcome == Runtime::ExecutionOutcome::GuestException,
                "unmapped guest read was not reported as a guest fault");
            Require(result.guestResult == Layra::HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT,
                "unmapped guest read did not produce the unified memory-fault result");
            Require(result.diagnostic.find("Checked guest memory access failed") != std::string::npos,
                "unmapped guest read did not report the checked access: " + result.diagnostic);
            Require(runtime->LastBackendName() == "AsmJitRecompiler_x64",
                "checked memory fault was attributed to backend '" +
                    runtime->LastBackendName() + "'");
        }

        // --- Unsupported guest instruction: explicit host failure, never a
        // silent skip and never an automatic switch to native execution. ---
        {
            auto lockedImage = MakeGuestModuleElf({{}, {}, {}, true, 0});
            // LOCK ADD is implemented in cycle 4, so a genuinely unsupported
            // LOCK form (LOCK MOV) preserves this rejection test's intent.
            const uint8_t lockedCode[] = {0xF0, 0x48, 0x8B, 0x18, 0xC3}; // lock mov rbx, [rax]; ret
            std::memcpy(lockedImage.data() + 0x200, lockedCode, sizeof(lockedCode));
            const auto lockedPath = root / "locked.bin";
            WriteMultiModuleFixture(lockedPath, lockedImage);
            auto runtime = makeRuntime(makeRegistry(true));
            const auto result = runtime->RunDetailed(lockedPath.string());
            Require(result.outcome == Runtime::ExecutionOutcome::HostBackendFailure,
                "LOCK-prefixed guest instruction was not reported as a backend failure");
            Require(result.diagnostic.find("LOCK-prefixed") != std::string::npos,
                "recompiler did not name the unsupported instruction: " + result.diagnostic);
            Require(runtime->LastBackendName() == "AsmJitRecompiler_x64",
                "unsupported guest code silently switched CPU backend");
        }
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
        throw;
    }
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    std::cout << "Recompiler production guest integration passed (loader -> relocations -> HLE -> recompiler).\n";
}

#ifdef _WIN32
// Guest image whose entry point resolves sceKernelDebugOutText by name through
// sceKernelDlsym(libkernel handle 0x2001) and then calls the returned pointer.
std::vector<uint8_t> MakeDlsymByNameElf() {
    using namespace Loader;
    constexpr uint64_t dynamicAddress = 0x380;
    constexpr uint64_t stringTableAddress = 0x480;
    constexpr uint64_t symbolTableAddress = 0x580;
    constexpr uint64_t relocationAddress = 0x600;
    constexpr uint64_t gotAddress = 0x680;
    constexpr uint64_t outSlot = 0x6C0;
    constexpr uint64_t unknownSlot = 0x6C8;
    constexpr uint64_t dlsymResult = 0x6D0;
    constexpr uint64_t unknownResult = 0x6D8;
    constexpr uint64_t handlerResult = 0x6E0;
    constexpr uint64_t entryAddress = 0x200;
    std::vector<uint8_t> image(0x1000);

    ElfHeader elf{};
    elf.ident[0] = 0x7f; elf.ident[1] = 'E'; elf.ident[2] = 'L'; elf.ident[3] = 'F';
    elf.ident[4] = 2; elf.ident[5] = 1; elf.ident[8] = 2;
    elf.type = 3; elf.machine = 0x3e; elf.version = 1; elf.entryPoint = entryAddress;
    elf.programHeaderOffset = sizeof(ElfHeader); elf.headerSize = sizeof(ElfHeader);
    elf.programHeaderEntrySize = sizeof(ProgramHeader); elf.programHeaderCount = 2;
    Store(image, 0, elf);

    ProgramHeader load{};
    load.type = static_cast<uint32_t>(ProgramHeaderType::Load);
    load.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read | ProgramHeaderFlags::Write | ProgramHeaderFlags::Execute);
    load.fileSize = image.size(); load.memorySize = image.size(); load.alignment = 0x1000;
    Store(image, sizeof(ElfHeader), load);

    std::string strings(1, '\0');
    const auto addString = [&](const std::string& value) {
        const uint32_t offset = static_cast<uint32_t>(strings.size());
        strings += value;
        strings.push_back('\0');
        return offset;
    };
    const uint32_t dlsymNameOffset = addString("LwG8g3niqwA");
    const uint32_t symbolNameOffset = addString("sceKernelDebugOutText");
    const uint32_t unknownNameOffset = addString("notARealExportName");
    const uint32_t textOffset = addString("guest debug from dlsym");
    Require(strings.size() <= symbolTableAddress - stringTableAddress, "dlsym fixture string table overflow");
    std::memcpy(image.data() + stringTableAddress, strings.data(), strings.size());

    Elf64Sym symbols[2]{};
    symbols[1].name = dlsymNameOffset; symbols[1].info = 0x12; // undefined global function import
    std::memcpy(image.data() + symbolTableAddress, symbols, sizeof(symbols));
    const Elf64Rela relocation{gotAddress, (uint64_t{1} << 32) | R_X86_64_JUMP_SLOT, 0};
    Store(image, relocationAddress, relocation);
    const ElfDynamicEntry dynamicEntries[] = {
        {DT_STRTAB_TAG, stringTableAddress},
        {DT_STRSZ_TAG, strings.size()},
        {DT_SYMTAB_TAG, symbolTableAddress},
        {DT_SCE_SYMTABSZ_TAG, sizeof(symbols)},
        {DT_JMPREL_TAG, relocationAddress},
        {DT_PLTRELSZ_TAG, sizeof(Elf64Rela)},
        {DT_PLTREL_TAG, 7},
        {DT_NULL_TAG, 0}
    };
    ProgramHeader dynamic{};
    dynamic.type = static_cast<uint32_t>(ProgramHeaderType::Dynamic);
    dynamic.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read);
    dynamic.virtualAddress = dynamicAddress;
    dynamic.memorySize = sizeof(dynamicEntries);
    Store(image, sizeof(ElfHeader) + sizeof(ProgramHeader), dynamic);
    std::memcpy(image.data() + dynamicAddress, dynamicEntries, sizeof(dynamicEntries));

    const uint64_t unknownSentinel = 0x1122334455667788ULL;
    Store(image, unknownSlot, unknownSentinel);
    const uint64_t zero = 0;
    Store(image, outSlot, zero);
    Store(image, dlsymResult, unknownSentinel);
    Store(image, unknownResult, zero);
    Store(image, handlerResult, unknownSentinel);

    std::vector<uint8_t> code;
    const auto appendDisp = [&](uint64_t target) {
        const int32_t displacement = static_cast<int32_t>(target -
            (entryAddress + code.size() + sizeof(int32_t)));
        const auto* bytes = reinterpret_cast<const uint8_t*>(&displacement);
        code.insert(code.end(), bytes, bytes + sizeof(displacement));
    };
    code.insert(code.end(), {0x48, 0x83, 0xEC, 0x08}); // sub rsp, 8
    // sceKernelDlsym(0x2001, "sceKernelDebugOutText", &outSlot)
    code.insert(code.end(), {0xBF, 0x01, 0x20, 0x00, 0x00}); // mov edi, 0x2001
    code.insert(code.end(), {0x48, 0x8D, 0x35}); appendDisp(stringTableAddress + symbolNameOffset); // lea rsi, [rip+name]
    code.insert(code.end(), {0x48, 0x8D, 0x15}); appendDisp(outSlot); // lea rdx, [rip+outSlot]
    code.insert(code.end(), {0x48, 0x8B, 0x05}); appendDisp(gotAddress); // mov rax, [rip+got]
    code.insert(code.end(), {0xFF, 0xD0}); // call rax
    code.insert(code.end(), {0x48, 0x89, 0x05}); appendDisp(dlsymResult); // mov [rip+dlsymResult], rax
    // sceKernelDlsym(0x2001, "notARealExportName", &unknownSlot)
    code.insert(code.end(), {0xBF, 0x01, 0x20, 0x00, 0x00});
    code.insert(code.end(), {0x48, 0x8D, 0x35}); appendDisp(stringTableAddress + unknownNameOffset);
    code.insert(code.end(), {0x48, 0x8D, 0x15}); appendDisp(unknownSlot);
    code.insert(code.end(), {0x48, 0x8B, 0x05}); appendDisp(gotAddress);
    code.insert(code.end(), {0xFF, 0xD0});
    code.insert(code.end(), {0x48, 0x89, 0x05}); appendDisp(unknownResult);
    // Call the returned pointer when dlsym succeeded.
    code.insert(code.end(), {0x48, 0x8B, 0x05}); appendDisp(outSlot); // mov rax, [rip+outSlot]
    code.insert(code.end(), {0x48, 0x85, 0xC0}); // test rax, rax
    const size_t jumpOffset = code.size();
    code.insert(code.end(), {0x74, 0x00}); // jz skip (patched below)
    code.insert(code.end(), {0xBF, 0x05, 0x00, 0x00, 0x00}); // mov edi, 5
    code.insert(code.end(), {0x48, 0x8D, 0x35}); appendDisp(stringTableAddress + textOffset);
    code.insert(code.end(), {0xFF, 0xD0}); // call rax
    code.insert(code.end(), {0x48, 0x89, 0x05}); appendDisp(handlerResult);
    code[jumpOffset + 1] = static_cast<uint8_t>(code.size() - (jumpOffset + 2));
    code.insert(code.end(), {0x48, 0x83, 0xC4, 0x08, 0xC3}); // add rsp, 8; ret
    Require(entryAddress + code.size() <= stringTableAddress, "dlsym fixture entry code overflow");
    std::memcpy(image.data() + entryAddress, code.data(), code.size());
    return image;
}

void TestRuntimeDlsymByName() {
    const auto root = std::filesystem::current_path() / "layra_dlsym_fixture";
    std::filesystem::create_directories(root);
    const auto path = root / "eboot.bin";
    WriteFixture(path, MakeDlsymByNameElf());
    try {
        auto runtime = Runtime::LayraRuntime::CreateDefault();
        const auto result = runtime->Run(path.string());
        Require(result == Layra::HLE::OrbisGen2Result::ORBIS_GEN2_OK,
            "dlsym guest image did not complete successfully");
        auto memory = runtime->GetVirtualMemory();
        constexpr uint64_t mainBase = 0x0000000800000000ULL;
        uint64_t dlsymRet = 1, unknownRet = 0, resolved = 0, handlerRet = 1;
        Require(memory->TryRead(mainBase + 0x6D0, reinterpret_cast<uint8_t*>(&dlsymRet), sizeof(dlsymRet)),
            "dlsym result was not readable");
        Require(memory->TryRead(mainBase + 0x6D8, reinterpret_cast<uint8_t*>(&unknownRet), sizeof(unknownRet)),
            "dlsym miss result was not readable");
        Require(memory->TryRead(mainBase + 0x6C0, reinterpret_cast<uint8_t*>(&resolved), sizeof(resolved)),
            "dlsym resolved address was not readable");
        Require(memory->TryRead(mainBase + 0x6E0, reinterpret_cast<uint8_t*>(&handlerRet), sizeof(handlerRet)),
            "resolved handler result was not readable");
        Require(dlsymRet == 0, "sceKernelDlsym(name) did not return 0 for a registered libkernel export");
        Require(Layra::HLE::DynamicHleStubs::InRange(resolved),
            "sceKernelDlsym(name) did not return a dynamic HLE stub address");
        uint8_t stubBytes[3] = {};
        Require(memory->TryRead(resolved, stubBytes, sizeof(stubBytes)) &&
                stubBytes[0] == 0x0F && stubBytes[1] == 0x0B && stubBytes[2] == 0xC3,
            "dynamic HLE stub is not backed by mapped UD2;RET guest memory");
        Require(static_cast<uint32_t>(unknownRet) == 0x80020003u,
            "sceKernelDlsym(name) miss did not return ESRCH");
        uint64_t unknownSlot = 0;
        Require(memory->TryRead(mainBase + 0x6C8, reinterpret_cast<uint8_t*>(&unknownSlot), sizeof(unknownSlot)) &&
                unknownSlot == 0x1122334455667788ULL,
            "sceKernelDlsym(name) miss overwrote the output pointer");
        Require(handlerRet == 0,
            "guest call through the dlsym-returned HLE stub did not return 0");
        memory.reset();
        runtime.reset();
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
        throw;
    }
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
}

void TestRuntimeHeartbeat() {
    const auto root = std::filesystem::current_path() / "layra_heartbeat_fixture";
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    std::filesystem::create_directories(root);
    const auto path = root / "eboot.bin";
    auto image = MakeRunnableSyntheticElf();
    // Deterministic guest spin at entry 0x900: mov ecx, 10000000; dec ecx; jnz; ret.
    const uint8_t spinEntry[] = {
        0xB9, 0x80, 0x96, 0x98, 0x00, // mov ecx, 10000000
        0xFF, 0xC9,                   // dec ecx
        0x75, 0xFC,                   // jnz -4 (back to dec ecx)
        0xC3                          // ret
    };
    Require(0x900 + sizeof(spinEntry) <= image.size(), "heartbeat fixture overflow");
    std::memcpy(image.data() + 0x900, spinEntry, sizeof(spinEntry));
    WriteFixture(path, image);
    auto& log = Layra::Logging::Log::Instance();
    try {
        auto runtime = Runtime::LayraRuntime::CreateDefault();
        runtime->SetHeartbeatIntervalForTesting(std::chrono::milliseconds(10));
        log.Clear();
        const auto result = runtime->RunDetailed(path.string());
        Require(result.outcome == Runtime::ExecutionOutcome::GuestReturned,
            "heartbeat synthetic guest did not return cleanly: " + result.diagnostic);
        const auto logEntries = log.Snapshot();
        bool sawHeartbeat = false;
        bool sawExecutedInstructions = false;
        bool sawLiveMainRip = false;
        bool sawNormalCloseDump = false;
        for (const auto& entry : logEntries) {
            if (entry.category == "HLE_TRACE" &&
                entry.message.find("HLE trace dump (normal close summary)") != std::string::npos) {
                sawNormalCloseDump = true;
            }
            if (entry.category != "HEARTBEAT") continue;
            sawHeartbeat = true;
            Require(entry.message.find("instructions=") != std::string::npos,
                "heartbeat line missing instruction count");
            Require(entry.message.find("hle_calls=") != std::string::npos,
                "heartbeat line missing HLE call count");
            Require(entry.message.find("last_hle=") != std::string::npos,
                "heartbeat line missing last HLE name");
            Require(entry.message.find("threads=") != std::string::npos,
                "heartbeat line missing thread list");
            const size_t instructionsPos = entry.message.find("instructions=");
            uint64_t instructions = 0;
            try {
                instructions = std::stoull(entry.message.substr(instructionsPos + 13));
            } catch (...) {
                instructions = 0;
            }
            if (instructions > 0) sawExecutedInstructions = true;
            const size_t mainPos = entry.message.find("#1 name=main");
            if (mainPos != std::string::npos &&
                entry.message.find("state=running", mainPos) != std::string::npos) {
                const size_t ripPos = entry.message.find("rip=0x", mainPos);
                if (ripPos != std::string::npos && ripPos + 6 < entry.message.size() &&
                    entry.message[ripPos + 6] != '0') {
                    sawLiveMainRip = true;
                }
            }
        }
        Require(sawHeartbeat, "runtime emitted no HEARTBEAT log line");
        Require(sawExecutedInstructions, "heartbeat never reported executed instructions");
        Require(sawLiveMainRip, "heartbeat never reported the main thread running with a live RIP");
        Require(sawNormalCloseDump, "normal close summary dump was not logged");
    } catch (...) {
        std::error_code cleanupError;
        std::filesystem::remove_all(root, cleanupError);
        throw;
    }
    std::filesystem::remove_all(root, ignored);
}

void TestDirectMemoryResetBetweenRuns() {
    using Runtime::ExecutionOutcome;
    const auto root = std::filesystem::current_path() / "layra_direct_reset_runs";
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    std::filesystem::create_directories(root);
    const auto path = root / "eboot.bin";
    WriteFixture(path, MakeRunnableSyntheticElf());
    struct Results {
        int calls = 0;
        uint64_t run1First = 1;
        uint64_t run1Second = 1;
        uint64_t run2First = 1;
        bool threw = false;
    } results;
    auto runtime = Runtime::LayraRuntime::CreateDefault();
    runtime->SetModuleSearchPaths({root.string()});
    auto memory = runtime->GetVirtualMemory();
    auto modules = runtime->GetModuleManager();
    Layra::HLE::ExportedFunction allocateMain;
    Require(modules->TryGetExport("B+vc2AO2Zrc", Layra::HLE::Generation::Gen5, allocateMain),
        "sceKernelAllocateMainDirectMemory export was not registered");
    const auto installHook = [&](bool firstRun) {
        runtime->SetBeforeProcessEntryHookForTesting(
            [&results, memory, modules, allocateMain, firstRun](
                Cpu::CpuDispatcher&, Loader::GuestTlsManager&) {
                Layra::Core::Loader::LoadedModule mainModule;
                if (!Layra::Core::Loader::ModuleRegistry::Instance().TryGetModuleByName("eboot.bin", mainModule)) {
                    results.threw = true;
                    return;
                }
                const uint64_t outAddress = mainModule.imageBase + 0x830;
                Layra::HLE::CpuContext context(*memory, Layra::HLE::Generation::Gen5);
                const auto invoke = [&](uint64_t length) {
                    context.ClearRaxWriteFlag();
                    context.SetReg(Layra::HLE::CpuRegister::Rdi, length);
                    context.SetReg(Layra::HLE::CpuRegister::Rsi, 0x4000);
                    context.SetReg(Layra::HLE::CpuRegister::Rdx, 0xc);
                    context.SetReg(Layra::HLE::CpuRegister::Rcx, outAddress);
                    const auto result = Layra::HLE::InvokeHleHandler(allocateMain, context);
                    if (result.threw) results.threw = true;
                    return result.guestRax;
                };
                if (firstRun) {
                    // Fill the whole 12 GiB base direct pool, then confirm the next
                    // allocation fails with TRY_AGAIN (0x80020023).
                    results.run1First = invoke(0x300000000ULL);
                    results.run1Second = invoke(0x20c000ULL);
                    results.calls += 2;
                } else {
                    results.run2First = invoke(0x20c000ULL);
                    results.calls += 1;
                }
            });
    };
    try {
        installHook(true);
        const auto first = runtime->RunDetailed(path.string());
        Require(first.outcome == ExecutionOutcome::GuestReturned && !results.threw && results.calls == 2,
            "first direct-memory run did not complete: " + first.diagnostic);
        Require(results.run1First == 0,
            "first-run full direct allocation failed: " + std::to_string(results.run1First));
        Require(results.run1Second == 0xFFFFFFFF80020023ULL,
            "first-run second allocation did not report TRY_AGAIN: " + std::to_string(results.run1Second));
        installHook(false);
        const auto second = runtime->RunDetailed(path.string());
        Require(second.outcome == ExecutionOutcome::GuestReturned && !results.threw && results.calls == 3,
            "second direct-memory run did not complete: " + second.diagnostic);
        Require(results.run2First == 0,
            "direct memory pool was not reset between launches; second run returned " +
                std::to_string(results.run2First));
    } catch (...) {
        std::filesystem::remove_all(root, ignored);
        throw;
    }
    runtime.reset();
    memory.reset();
    modules.reset();
    std::filesystem::remove_all(root, ignored);
}

void TestPs5ProTitleDirectMemoryBudget() {
    using Runtime::ExecutionOutcome;
    const auto parseParam = [](const char* text) {
        const std::string json(text);
        return Loader::Ps5ParamJsonReader::TryReadPs5Param(
            std::vector<uint8_t>(json.begin(), json.end()));
    };
    const auto baseline = parseParam(R"({"titleId":"PPSA00000","attribute3":0})");
    Require(baseline && !baseline->supportsPs5Pro,
        "param.json without the Pro Enhanced flag was treated as PS5 Pro");
    const auto proTitle = parseParam(R"({"titleId":"PPSA00000","attribute3":4194304})");
    Require(proTitle && proTitle->supportsPs5Pro,
        "param.json attribute3 PS5 Pro Enhanced flag was not detected");

    const auto root = std::filesystem::current_path() / "layra_ps5pro_budget";
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    std::filesystem::create_directories(root / "sce_sys");
    const auto path = root / "eboot.bin";
    WriteFixture(path, MakeRunnableSyntheticElf());
    {
        std::ofstream param(root / "sce_sys" / "param.json");
        Require(param.is_open(), "could not create PS5 Pro title param.json");
        param << "{\"titleId\":\"PPSA00000\",\"attribute3\":4194304,"
                 "\"localizedParameters\":{\"defaultLanguage\":\"en-US\","
                 "\"en-US\":{\"titleName\":\"Budget Test\"}}}";
        Require(param.good(), "could not write PS5 Pro title param.json");
    }
    constexpr uint64_t kProDirect = (12288ULL + 1216ULL) * 1024ULL * 1024ULL;
    struct Results {
        uint64_t size = 0;
        uint64_t available = 0;
        bool threw = false;
    } results;
    auto runtime = Runtime::LayraRuntime::CreateDefault();
    runtime->SetModuleSearchPaths({root.string()});
    auto memory = runtime->GetVirtualMemory();
    auto modules = runtime->GetModuleManager();
    Layra::HLE::ExportedFunction directSize;
    Layra::HLE::ExportedFunction directAvailable;
    Require(modules->TryGetExport("pO96TwzOm5E", Layra::HLE::Generation::Gen5, directSize),
        "sceKernelGetDirectMemorySize export was not registered");
    Require(modules->TryGetExport("C0f7TJcbfac", Layra::HLE::Generation::Gen5, directAvailable),
        "sceKernelAvailableDirectMemorySize export was not registered");
    runtime->SetBeforeProcessEntryHookForTesting(
        [&results, memory, directSize, directAvailable](
            Cpu::CpuDispatcher&, Loader::GuestTlsManager&) {
            Loader::LoadedModule mainModule;
            if (!Loader::ModuleRegistry::Instance().TryGetModuleByName("eboot.bin", mainModule)) {
                results.threw = true;
                return;
            }
            const uint64_t outAddress = mainModule.imageBase + 0x830;
            Layra::HLE::CpuContext context(*memory, Layra::HLE::Generation::Gen5);
            auto invoke = [&](const Layra::HLE::ExportedFunction& function) {
                const auto result = Layra::HLE::InvokeHleHandler(function, context);
                if (result.threw) results.threw = true;
                return result.guestRax;
            };
            results.size = invoke(directSize);
            context.SetReg(Layra::HLE::CpuRegister::Rdi, outAddress);
            context.SetReg(Layra::HLE::CpuRegister::Rsi, 0);
            context.SetReg(Layra::HLE::CpuRegister::Rdx, 0);
            context.SetReg(Layra::HLE::CpuRegister::Rcx, 0);
            context.SetReg(Layra::HLE::CpuRegister::R8, 0);
            if (invoke(directAvailable) != 0 ||
                !memory->TryRead(outAddress, reinterpret_cast<uint8_t*>(&results.available),
                    sizeof(results.available))) {
                results.threw = true;
            }
        });
    try {
        const auto result = runtime->RunDetailed(path.string());
        Require(result.outcome == ExecutionOutcome::GuestReturned && !results.threw,
            "PS5 Pro title budget run did not complete: " + result.diagnostic);
        Require(results.size == kProDirect,
            "PS5 Pro title direct size was " + std::to_string(results.size) +
            " instead of " + std::to_string(kProDirect));
        Require(results.available == kProDirect,
            "available direct memory did not match the PS5 Pro pool state");
    } catch (...) {
        runtime.reset();
        memory.reset();
        modules.reset();
        std::filesystem::remove_all(root, ignored);
        throw;
    }
    runtime.reset();
    memory.reset();
    modules.reset();
    std::filesystem::remove_all(root, ignored);
}

void TestPthreadOnceRuntime() {
    using Runtime::ExecutionOutcome;
    const auto root = std::filesystem::current_path() / "layra_pthread_once_runtime";
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    std::filesystem::create_directories(root);
    try {
        // libonce.so exports init_once (increments a counter at module+0x900)
        // and imports scePthreadOnce (14bOACANTBo). Its DT_INIT calls once
        // twice with the same control block.
        GuestModuleFixture onceSpec;
        onceSpec.exportName = "init_once";
        onceSpec.imports = {"14bOACANTBo"};
        onceSpec.customExportCode = {
            0x83, 0x05, 0xA9, 0x06, 0x00, 0x00, 0x01, // add dword ptr [rip+0x6a9], 1
            0xC3                                       // ret
        };
        onceSpec.customInitializerCode = {
            0x48, 0x8D, 0x3D, 0x79, 0x05, 0x00, 0x00, // lea rdi, [rip+0x579] -> 0x800
            0x48, 0x8D, 0x35, 0xC2, 0xFF, 0xFF, 0xFF, // lea rsi, [rip-0x3e] -> 0x250
            0x31, 0xD2,                               // xor edx, edx
            0x48, 0x8B, 0x05, 0xE9, 0x04, 0x00, 0x00, // mov rax, [rip+0x4e9] -> GOT
            0xFF, 0xD0,                               // call rax
            0x48, 0x8B, 0x05, 0xE0, 0x04, 0x00, 0x00, // mov rax, [rip+0x4e0] -> GOT
            0xFF, 0xD0,                               // call rax
            0xC3                                      // ret
        };
        GuestModuleFixture mainSpec;
        mainSpec.dependencies = {"libonce.so"};
        mainSpec.imports = {"WB66evu8bsU", "WB66evu8bsU"};
        mainSpec.mainImage = true;
        WriteMultiModuleFixture(root / "libonce.so", MakeGuestModuleElf(onceSpec));
        const auto mainPath = root / "eboot.bin";
        WriteMultiModuleFixture(mainPath, MakeGuestModuleElf(mainSpec));
        auto runtime = Runtime::LayraRuntime::CreateDefault();
        runtime->SetModuleSearchPaths({root.string()});
        const auto result = runtime->RunDetailed(mainPath.string());
        Require(result.outcome == ExecutionOutcome::GuestReturned,
            "pthread_once runtime fixture did not complete: " + result.diagnostic);
        const auto guestModules = runtime->GuestModules();
        const auto onceModule = std::find_if(guestModules.begin(), guestModules.end(),
            [](const auto& module) { return module.name == "libonce.so"; });
        Require(onceModule != guestModules.end(),
            "libonce.so was not loaded into the guest module list");
        uint32_t counter = 0;
        uint32_t controlState = 0;
        auto memory = runtime->GetVirtualMemory();
        Require(memory->TryRead(onceModule->loadBias + 0x900,
                    reinterpret_cast<uint8_t*>(&counter), sizeof(counter)) &&
                memory->TryRead(onceModule->loadBias + 0x800,
                    reinterpret_cast<uint8_t*>(&controlState), sizeof(controlState)),
            "could not read the pthread_once module counter/control state");
        Require(counter == 1,
            "scePthreadOnce ran the initializer " + std::to_string(counter) + " times instead of once");
        Require(controlState == 1,
            "scePthreadOnce did not leave the control block in Done (1)");
        memory.reset();
        runtime.reset();
    } catch (...) {
        std::filesystem::remove_all(root, ignored);
        throw;
    }
    std::filesystem::remove_all(root, ignored);
}
#endif

int main(int argc, char** argv) {
    try {
#ifdef _WIN32
        if (argc > 1 && std::string(argv[1]) == "--heartbeat") {
            TestRuntimeHeartbeat();
            std::cout << "LayraPS5 runtime heartbeat test passed.\n";
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "--dlsym") {
            TestRuntimeDlsymByName();
            std::cout << "LayraPS5 runtime dlsym-by-name trampoline test passed.\n";
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "--lifecycle") {
            TestPhase21LifecycleSuite();
            std::cout << "LayraPS5 Phase 2.1 lifecycle tests passed.\n";
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "--runtime-state") {
            TestRuntimeStateAndAsyncExecution();
            std::cout << "LayraPS5 Phase 3A runtime-state tests passed.\n";
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "--unresponsive-parent") {
            TestUnresponsiveGuestIsolation();
            std::cout << "LayraPS5 unresponsive-guest isolation test passed.\n";
            return 0;
        }
        if (argc > 2 && std::string(argv[1]) == "--unresponsive-child") {
            return RunUnresponsiveGuestChild(std::filesystem::path(argv[2]));
        }
        if (argc > 1 && std::string(argv[1]) == "--self-header") {
            TestSelfHeaderVariantsInLoader();
            std::cout << "LayraPS5 SELF header variant loader tests passed.\n";
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "--multi-module") {
            TestObservedSceDependencyMetadata();
            TestMainImageReservationPreventsModuleOverlap();
            TestSceSymbolSuffixResolution();
            TestMultiModuleGuestExecution();
            TestModuleInitializerCrossModuleHleDispatch();
            TestDependencyFailureRollback();
            TestDependencyFilenameSuffixResolution();
            TestRepeatedRuntimeTlsStartupAndTeardown();
            std::cout << "LayraPS5 synthetic multi-module guest tests passed.\n";
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "--guest-libc") {
            TestGuestLibcPrxLoading();
            std::cout << "LayraPS5 guest libc.prx loading test passed.\n";
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "--fakelib-policy") {
            TestFakelibGpuModulePolicy();
            std::cout << "LayraPS5 fakelib GPU module policy test passed.\n";
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "--kernel-proc-param") {
            TestKernelProcParamAndThreadCallbacks();
            std::cout << "LayraPS5 kernel proc_param and thread callback test passed.\n";
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "--kernel-sanitizer") {
            TestKernelSanitizerTablesAndHeapApi();
            std::cout << "LayraPS5 kernel sanitizer table and heap API test passed.\n";
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "--module-init-cancel") {
            TestCooperativeCancellationDuringModuleInitialization();
            std::cout << "LayraPS5 module initialization cancellation test passed.\n";
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "--direct-reset") {
            TestDirectMemoryResetBetweenRuns();
            std::cout << "LayraPS5 direct memory reset between runs test passed.\n";
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "--title-budget") {
            TestPs5ProTitleDirectMemoryBudget();
            std::cout << "LayraPS5 PS5 Pro title direct budget test passed.\n";
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "--pthread-once") {
            TestPthreadOnceRuntime();
            std::cout << "LayraPS5 pthread_once runtime test passed.\n";
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "--module-registry") {
            TestGuestModuleGraphAndResolution();
            std::cout << "LayraPS5 guest module registry tests passed.\n";
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "--guest-tls") {
            TestTlsTemplateMetadata();
            TestTlsRelocations();
            TestExternalTlsRelocations();
            TestGuestTlsManager();
            std::cout << "LayraPS5 guest TLS manager tests passed.\n";
            return 0;
        }
#ifdef _WIN32
        if (argc > 1 && std::string(argv[1]) == "--native-fs-execution") {
            TestNativeGuestFsExecution();
            std::cout << "LayraPS5 native guest FS execution tests passed.\n";
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "--guest-tls-resolver") {
            TestGuestTlsResolverExecution();
            std::cout << "LayraPS5 generic guest TLS resolver test passed.\n";
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "--runtime-guest-tls-continuity") {
            TestRuntimeGuestTlsContinuity();
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "--pthread-guest") {
            return RunPthreadGuestElfTests();
        }
        if (argc > 1 && std::string(argv[1]) == "--recompiler-integration") {
            TestRecompilerProductionGuestIntegration();
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "--guest-fs-runtime") {
            TestGuestFileSystemThroughRecompiler();
            return 0;
        }
#endif
#else
        (void)argc;
        (void)argv;
#endif
        TestSyntheticElfMetadata();
        TestImportedDataSymbolBinding();
        TestImportedDataSymbolNarrowRelocationRejected();
        TestObservedSceDependencyMetadata();
        TestGuestModuleGraphAndResolution();
        TestTlsTemplateMetadata();
        TestTlsRelocations();
        TestExternalTlsRelocations();
        TestGuestTlsManager();
#ifdef _WIN32
        TestNativeGuestFsExecution();
#endif
        TestMalformedProgramHeaderOffset();
        TestNativeMemoryRangeValidation();
#ifdef _WIN32
        TestRuntimeInitializerExecutionOrder();
        TestGuestFunctionReturnsToHost();
#endif
        std::cout << "LayraPS5 Phase 1 synthetic loader tests passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "LayraPS5 Phase 1 synthetic loader tests failed: " << error.what() << '\n';
        return 1;
    }
}
