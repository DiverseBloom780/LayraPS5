// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Loader-produced guest pthread acceptance fixture. This test is deliberately
// synthetic: the pthread_t/sync-handle layout exposed by the HLE is the
// emulator's opaque 8-byte handle, not a verified retail PS5 ABI. The ELF is
// ordinary synthetic input to the production SelfLoader/runtime path, and all
// imports below are registered HLE NIDs from the pinned SharpEmu reference.

#include "core/runtime/layra_runtime.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace Layra;
using namespace Layra::Core;

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

template <typename T>
void Store(std::vector<uint8_t>& bytes, size_t offset, const T& value) {
    Require(offset <= bytes.size() && sizeof(T) <= bytes.size() - offset,
            "pthread fixture write out of bounds");
    std::memcpy(bytes.data() + offset, &value, sizeof(T));
}

constexpr uint64_t kRuntimeBase = 0x0000000800000000ULL;
constexpr uint64_t kEntry = 0x200;
constexpr uint64_t kWorker = 0x500;
constexpr uint64_t kDynamic = 0x600;
constexpr uint64_t kStrings = 0x700;
constexpr uint64_t kSymbols = 0x880;
constexpr uint64_t kImportRelocs = 0xA80;
constexpr uint64_t kTlsRelocs = 0xC40;
constexpr uint64_t kGot = 0xC90;
constexpr uint64_t kTlsIndex = 0xD30;
constexpr uint64_t kData = 0xD40;
constexpr uint64_t kTlsTemplate = 0xE80;

constexpr uint64_t kMutex = kData + 0x00;
constexpr uint64_t kCond = kData + 0x08;
constexpr uint64_t kSema = kData + 0x10;
constexpr uint64_t kEvent = kData + 0x18;
constexpr uint64_t kThread = kData + 0x20;
constexpr uint64_t kJoinResult = kData + 0x28;
constexpr uint64_t kCounter = kData + 0x30;
constexpr uint64_t kWorkerArgs = kData + 0x40;
constexpr uint64_t kTlsObserved = kData + 0x80;
constexpr uint64_t kSelfObserved = kData + 0x88;
constexpr uint64_t kEventObserved = kData + 0x90;
constexpr uint64_t kMainTlsObserved = kData + 0x98;
constexpr uint64_t kFinalCounter = kData + 0xA0;
constexpr uint64_t kWorkerName = kData + 0xB0;

std::vector<std::string> ImportNids() {
    return {
        "OxhIB8LB-PQ", // pthread_create
        "Jmi+9w9u0E4", // pthread_create_name_np
        "EotR8a3ASf4", // pthread_self
        "h9CcP3J0oVM", // pthread_join
        "FJrT5LuUBAU", // pthread_exit
        "ttHNfU+qDBU", // pthread_mutex_init
        "7H0iTOciTLo", // pthread_mutex_lock
        "2Z+PpY6CaJg", // pthread_mutex_unlock
        "0TyVk4MSLt0", // pthread_cond_init
        "Op8TBGY5KHg", // pthread_cond_wait
        "2MOy+rUfuhQ", // pthread_cond_signal
        "188x57JYp0g", // sceKernelCreateSema
        "Zxa0VhQVTsk", // sceKernelWaitSema
        "4czppHBiriw", // sceKernelSignalSema
        "BpFoboUJoZU", // sceKernelCreateEventFlag
        "IOnSvHzqu6A", // sceKernelSetEventFlag
        "JTvBflhYazQ", // sceKernelWaitEventFlag
        "__tls_get_addr"
    };
}

struct CodeBuilder {
    std::vector<uint8_t> code;
    uint64_t start = 0;

    void Byte(uint8_t value) { code.push_back(value); }
    void Bytes(std::initializer_list<uint8_t> values) { code.insert(code.end(), values); }
    void Imm64(uint8_t rex, uint8_t opcode, uint64_t value) {
        Byte(rex); Byte(opcode);
        for (int i = 0; i < 8; ++i) Byte(static_cast<uint8_t>(value >> (i * 8)));
    }
    void LeaI64(uint8_t rex, uint8_t modrm, uint64_t target) {
        // lea r64, [rip + disp32]. modrm selects the destination register.
        const uint64_t next = start + code.size() + 7;
        const int64_t displacement = static_cast<int64_t>(target) - static_cast<int64_t>(next);
        Require(displacement >= INT32_MIN && displacement <= INT32_MAX,
                "pthread fixture RIP-relative target is out of range");
        const int32_t relative = static_cast<int32_t>(displacement);
        Byte(rex); Bytes({0x8D, modrm});
        for (int i = 0; i < 4; ++i) Byte(static_cast<uint8_t>(relative >> (i * 8)));
    }
    void LoadRaxFrom(uint64_t target) {
        const uint64_t next = start + code.size() + 7;
        const int64_t displacement = static_cast<int64_t>(target) - static_cast<int64_t>(next);
        const int32_t relative = static_cast<int32_t>(displacement);
        Bytes({0x48, 0x8B, 0x05});
        for (int i = 0; i < 4; ++i) Byte(static_cast<uint8_t>(relative >> (i * 8)));
    }
    void StoreRaxTo(uint64_t target) {
        const uint64_t next = start + code.size() + 7;
        const int64_t displacement = static_cast<int64_t>(target) - static_cast<int64_t>(next);
        const int32_t relative = static_cast<int32_t>(displacement);
        Bytes({0x48, 0x89, 0x05});
        for (int i = 0; i < 4; ++i) Byte(static_cast<uint8_t>(relative >> (i * 8)));
    }
    void LoadRdiFrom(uint64_t target) {
        const uint64_t next = start + code.size() + 7;
        const int64_t displacement = static_cast<int64_t>(target) - static_cast<int64_t>(next);
        const int32_t relative = static_cast<int32_t>(displacement);
        Bytes({0x48, 0x8B, 0x3D});
        for (int i = 0; i < 4; ++i) Byte(static_cast<uint8_t>(relative >> (i * 8)));
    }
    void LoadRsiFrom(uint64_t target) {
        const uint64_t next = start + code.size() + 7;
        const int64_t displacement = static_cast<int64_t>(target) - static_cast<int64_t>(next);
        const int32_t relative = static_cast<int32_t>(displacement);
        Bytes({0x48, 0x8B, 0x35});
        for (int i = 0; i < 4; ++i) Byte(static_cast<uint8_t>(relative >> (i * 8)));
    }
    void StoreRdxTo(uint64_t target) {
        const uint64_t next = start + code.size() + 7;
        const int64_t displacement = static_cast<int64_t>(target) - static_cast<int64_t>(next);
        const int32_t relative = static_cast<int32_t>(displacement);
        Bytes({0x48, 0x89, 0x15});
        for (int i = 0; i < 4; ++i) Byte(static_cast<uint8_t>(relative >> (i * 8)));
    }
    void CallGot(unsigned importIndex) {
        const uint64_t target = kGot + importIndex * 8;
        const uint64_t next = start + code.size() + 6;
        const int64_t displacement = static_cast<int64_t>(target) - static_cast<int64_t>(next);
        Require(displacement >= INT32_MIN && displacement <= INT32_MAX,
                "pthread fixture GOT call is out of range");
        const int32_t relative = static_cast<int32_t>(displacement);
        Bytes({0xFF, 0x15});
        for (int i = 0; i < 4; ++i) Byte(static_cast<uint8_t>(relative >> (i * 8)));
    }
};

std::vector<uint8_t> MakePthreadElf() {
    using namespace Loader;
    const auto imports = ImportNids();
    std::vector<uint8_t> image(0x1000);

    ElfHeader elf{};
    elf.ident[0] = 0x7f; elf.ident[1] = 'E'; elf.ident[2] = 'L'; elf.ident[3] = 'F';
    elf.ident[4] = 2; elf.ident[5] = 1; elf.ident[8] = 2;
    elf.type = 3; elf.machine = 0x3e; elf.version = 1; elf.entryPoint = kEntry;
    elf.programHeaderOffset = sizeof(ElfHeader);
    elf.headerSize = sizeof(ElfHeader);
    elf.programHeaderEntrySize = sizeof(ProgramHeader);
    elf.programHeaderCount = 3;
    Store(image, 0, elf);

    ProgramHeader load{};
    load.type = static_cast<uint32_t>(ProgramHeaderType::Load);
    load.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read |
        ProgramHeaderFlags::Write | ProgramHeaderFlags::Execute);
    load.fileSize = image.size(); load.memorySize = image.size(); load.alignment = 0x1000;
    Store(image, sizeof(ElfHeader), load);

    std::string strings(1, '\0');
    std::vector<uint32_t> importStringOffsets;
    for (const auto& nid : imports) {
        importStringOffsets.push_back(static_cast<uint32_t>(strings.size()));
        strings += nid;
        strings.push_back('\0');
    }
    const uint32_t tlsNameOffset = static_cast<uint32_t>(strings.size());
    strings += "pthread_fixture_tls";
    strings.push_back('\0');
    Require(strings.size() < kSymbols - kStrings, "pthread fixture string table overlaps symbols");
    std::memcpy(image.data() + kStrings, strings.data(), strings.size());

    std::vector<Elf64Sym> symbols(1);
    Elf64Sym tlsSymbol{};
    tlsSymbol.name = tlsNameOffset;
    tlsSymbol.info = 0x16; // STB_GLOBAL | STT_TLS
    tlsSymbol.shndx = 1;
    tlsSymbol.value = 0;
    tlsSymbol.size = 8;
    symbols.push_back(tlsSymbol);
    for (size_t i = 0; i < importStringOffsets.size(); ++i) {
        Elf64Sym symbol{};
        symbol.name = importStringOffsets[i];
        symbol.info = 0x12; // STB_GLOBAL | STT_FUNC, undefined
        symbols.push_back(symbol);
    }
    Require(sizeof(ElfHeader) + sizeof(ProgramHeader) * 2 < kImportRelocs,
            "pthread fixture symbol table overlaps relocations");
    std::memcpy(image.data() + kSymbols, symbols.data(), symbols.size() * sizeof(Elf64Sym));

    for (size_t i = 0; i < imports.size(); ++i) {
        const Elf64Rela relocation{kGot + i * 8,
            (static_cast<uint64_t>(i + 2) << 32) | R_X86_64_JUMP_SLOT, 0};
        Store(image, kImportRelocs + i * sizeof(Elf64Rela), relocation);
    }
    const Elf64Rela tlsRelocations[] = {
        {kTlsIndex, (uint64_t{1} << 32) | R_X86_64_DTPMOD64, 0},
        {kTlsIndex + 8, (uint64_t{1} << 32) | R_X86_64_DTPOFF64, 0},
    };
    std::memcpy(image.data() + kTlsRelocs, tlsRelocations, sizeof(tlsRelocations));

    const std::vector<ElfDynamicEntry> dynamicEntries = {
        {DT_STRTAB_TAG, kStrings},
        {DT_STRSZ_TAG, strings.size()},
        {DT_SYMTAB_TAG, kSymbols},
        {DT_SCE_SYMTABSZ_TAG, symbols.size() * sizeof(Elf64Sym)},
        {DT_JMPREL_TAG, kImportRelocs},
        {DT_PLTRELSZ_TAG, imports.size() * sizeof(Elf64Rela)},
        {DT_PLTREL_TAG, 7},
        {DT_RELA_TAG, kTlsRelocs},
        {DT_RELASZ_TAG, sizeof(tlsRelocations)},
        {DT_RELAENT_TAG, sizeof(Elf64Rela)},
        {DT_NULL_TAG, 0}
    };
    const size_t dynamicBytes = dynamicEntries.size() * sizeof(ElfDynamicEntry);
    Require(dynamicBytes <= kStrings - kDynamic, "pthread fixture dynamic table overlaps strings");
    std::memcpy(image.data() + kDynamic, dynamicEntries.data(), dynamicBytes);

    ProgramHeader dynamic{};
    dynamic.type = static_cast<uint32_t>(ProgramHeaderType::Dynamic);
    dynamic.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read);
    dynamic.offset = kDynamic;
    dynamic.virtualAddress = kDynamic;
    dynamic.memorySize = dynamicBytes;
    Store(image, sizeof(ElfHeader) + sizeof(ProgramHeader), dynamic);

    const uint8_t tlsTemplate[] = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80};
    std::memcpy(image.data() + kTlsTemplate, tlsTemplate, sizeof(tlsTemplate));
    ProgramHeader tls{};
    tls.type = static_cast<uint32_t>(ProgramHeaderType::Tls);
    tls.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read);
    tls.offset = kTlsTemplate; tls.virtualAddress = kTlsTemplate;
    tls.fileSize = sizeof(tlsTemplate); tls.memorySize = 16; tls.alignment = 16;
    Store(image, sizeof(ElfHeader) + 2 * sizeof(ProgramHeader), tls);

    // Data values and the pthread fixture's fixed worker arguments.
    const uint8_t workerName[] = "fixture-worker";
    std::memcpy(image.data() + kWorkerName, workerName, sizeof(workerName));
    Store(image, kMutex, uint64_t{0});
    Store(image, kCond, uint64_t{0});
    Store(image, kSema, uint64_t{0});
    Store(image, kEvent, uint64_t{0});
    Store(image, kThread, uint64_t{0});
    Store(image, kCounter, uint64_t{0});
    // These are absolute guest pointers consumed by the worker's [rbx+off]
    // loads. The image is mapped at the runtime's fixed primary image base.
    Store(image, kWorkerArgs + 0x00, kRuntimeBase + kMutex);
    Store(image, kWorkerArgs + 0x08, kRuntimeBase + kCond);
    Store(image, kWorkerArgs + 0x10, kRuntimeBase + kSema);
    Store(image, kWorkerArgs + 0x18, kRuntimeBase + kEvent);
    Store(image, kWorkerArgs + 0x20, kRuntimeBase + kCounter);
    Store(image, kWorkerArgs + 0x28, kRuntimeBase + kTlsObserved);
    Store(image, kWorkerArgs + 0x30, kRuntimeBase + kSelfObserved);

    // Import indices: create_name_np, mutex_init/lock/unlock, cond init/wait/
    // signal, sema create/wait/signal, event create/set/wait, join, tls.
    constexpr unsigned kCreateName = 1, kSelf = 2, kJoin = 3, kExit = 4,
        kMutexInit = 5, kMutexLock = 6, kMutexUnlock = 7, kCondInit = 8,
        kCondWait = 9, kCondSignal = 10, kSemaCreate = 11, kSemaWait = 12,
        kSemaSignal = 13, kEventCreate = 14, kEventSet = 15, kEventWait = 16,
        kTlsGetAddr = 17;

    CodeBuilder main;
    main.start = kEntry;
    main.LeaI64(0x48, 0x3D, kMutex);             // lea rdi,[mutex]
    main.CallGot(kMutexInit);
    main.LeaI64(0x48, 0x3D, kCond);
    main.CallGot(kCondInit);
    main.LeaI64(0x48, 0x3D, kSema);
    main.Bytes({0x31, 0xC9});                    // xor ecx,ecx
    main.Bytes({0x41, 0xB8, 0x01, 0x00, 0x00, 0x00}); // mov r8d,1
    main.CallGot(kSemaCreate);
    main.LeaI64(0x48, 0x3D, kEvent);
    main.Bytes({0x31, 0xC9});                    // xor ecx,ecx
    main.CallGot(kEventCreate);

    // Hold the mutex before creating the worker so the worker cannot signal
    // before the condition wait has observed its sequence.
    main.LeaI64(0x48, 0x3D, kMutex);
    main.CallGot(kMutexLock);
    main.LeaI64(0x48, 0x3D, kThread);            // rdi = &thread
    main.Bytes({0x31, 0xF6});                    // xor esi,esi
    main.LeaI64(0x48, 0x15, kWorker);            // rdx = worker entry
    main.LeaI64(0x48, 0x0D, kWorkerArgs);        // rcx = argument
    main.LeaI64(0x4C, 0x05, kWorkerName);        // r8 = name
    main.CallGot(kCreateName);

    main.LeaI64(0x48, 0x3D, kCond);
    main.LeaI64(0x48, 0x35, kMutex);             // rsi = &mutex
    main.CallGot(kCondWait);
    main.LeaI64(0x48, 0x3D, kMutex);
    main.CallGot(kMutexUnlock);

    main.LoadRdiFrom(kSema);                     // rdi = [sema handle]
    main.Bytes({0xBE, 0x01, 0x00, 0x00, 0x00});  // mov esi,1
    main.CallGot(kSemaWait);

    main.LoadRdiFrom(kEvent);                    // rdi = [event handle]
    main.Bytes({0xBE, 0x01, 0x00, 0x00, 0x00});  // mov esi,1
    main.Bytes({0xBA, 0x01, 0x00, 0x00, 0x00});  // mov edx,1 (AND)
    main.LeaI64(0x48, 0x0D, kEventObserved);     // rcx = output bits
    main.CallGot(kEventWait);

    main.LeaI64(0x48, 0x3D, kTlsIndex);          // rdi = TLS index
    main.CallGot(kTlsGetAddr);
    main.Bytes({0x48, 0xBA, 0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11});
    main.Bytes({0x48, 0x89, 0x10});              // mov [rax],rdx
    main.Bytes({0x48, 0x8B, 0x10});              // mov rdx,[rax]
    main.StoreRdxTo(kMainTlsObserved);

    main.LoadRdiFrom(kThread);                   // rdi = [thread]
    main.LeaI64(0x48, 0x35, kJoinResult);        // rsi = &join result
    main.CallGot(kJoin);
    main.LoadRaxFrom(kCounter);
    main.StoreRaxTo(kFinalCounter);
    main.LoadRaxFrom(kJoinResult);
    main.StoreRaxTo(kFinalCounter + 8);
    main.Bytes({0xC3});

    CodeBuilder worker;
    worker.start = kWorker;
    worker.Bytes({0x53});                        // push rbx
    worker.Bytes({0x48, 0x89, 0xFB});            // mov rbx,rdi
    worker.Bytes({0x48, 0x8B, 0x3B});            // mov rdi,[rbx+0] mutex addr
    worker.CallGot(kMutexLock);
    worker.Bytes({0x48, 0x8B, 0x7B, 0x20});      // mov rdi,[rbx+0x20] counter addr
    worker.Bytes({0x48, 0xFF, 0x07});            // inc qword [rdi]
    worker.Bytes({0x48, 0x8B, 0x7B, 0x08});      // rdi=[rbx+8] cond addr
    worker.CallGot(kCondSignal);
    worker.Bytes({0x48, 0x8B, 0x7B, 0x10});      // rdi=[rbx+0x10] sema addr
    worker.Bytes({0x48, 0x8B, 0x3F});            // rdi=[rdi] sema handle
    worker.Bytes({0xBE, 0x01, 0x00, 0x00, 0x00});
    worker.CallGot(kSemaSignal);
    worker.Bytes({0x48, 0x8B, 0x7B, 0x18});      // rdi=[rbx+0x18] event addr
    worker.Bytes({0x48, 0x8B, 0x3F});            // rdi=[rdi] event handle
    worker.Bytes({0xBE, 0x01, 0x00, 0x00, 0x00});
    worker.CallGot(kEventSet);
    worker.Bytes({0x48, 0x8B, 0x3B});            // rdi=[rbx+0] mutex addr
    worker.CallGot(kMutexUnlock);

    worker.Bytes({0x48, 0xB8, 0xAA, 0x55, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
    worker.Bytes({0x64, 0x48, 0x89, 0x04, 0x25, 0x00, 0x00, 0x01, 0x00});
    worker.Bytes({0x64, 0x48, 0x8B, 0x04, 0x25, 0x00, 0x00, 0x01, 0x00});
    worker.Bytes({0x48, 0x8B, 0x7B, 0x28});      // rdi=[rbx+0x28] tls result
    worker.Bytes({0x48, 0x89, 0x07});            // mov [rdi],rax
    worker.CallGot(kSelf);
    worker.Bytes({0x48, 0x8B, 0x7B, 0x30});      // rdi=[rbx+0x30] self result
    worker.Bytes({0x48, 0x89, 0x07});            // mov [rdi],rax
    worker.Bytes({0xBF, 0x99, 0x00, 0x00, 0x00}); // mov edi,0x99
    worker.CallGot(kExit);
    worker.Bytes({0x0F, 0x0B});                  // unreachable UD2

    Require(main.code.size() <= kWorker - kEntry, "pthread fixture main code overlaps worker");
    Require(worker.code.size() <= kDynamic - kWorker, "pthread fixture worker code overlaps dynamic table");
    std::memcpy(image.data() + kEntry, main.code.data(), main.code.size());
    std::memcpy(image.data() + kWorker, worker.code.data(), worker.code.size());
    return image;
}

void WriteFile(const std::filesystem::path& path, const std::vector<uint8_t>& bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    Require(file.is_open(), "could not create pthread fixture: " + path.string());
    file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    Require(file.good(), "could not write pthread fixture: " + path.string());
}

} // namespace

#ifdef _WIN32
int RunPthreadGuestElfTests() {
    const auto root = std::filesystem::current_path() / "layra_pthread_guest_fixture";
    std::filesystem::create_directories(root);
    const auto image = MakePthreadElf();
    WriteFile(root / "eboot.bin", image);
    try {
        auto runtime = Runtime::LayraRuntime::CreateDefault();
        runtime->SetModuleSearchPaths({root.string()});
        const auto result = runtime->RunDetailed((root / "eboot.bin").string());
        Require(result.outcome == Runtime::ExecutionOutcome::GuestReturned &&
                result.guestResult == HLE::OrbisGen2Result::ORBIS_GEN2_OK,
            "loader-produced pthread guest did not return successfully: " + result.diagnostic);

        auto memory = runtime->GetVirtualMemory();
        auto readQword = [&](uint64_t address) {
            uint64_t value = 0;
            Require(memory->TryRead(address, reinterpret_cast<uint8_t*>(&value), sizeof(value)),
                    "could not read pthread fixture result at 0x" + std::to_string(address));
            return value;
        };
        // The runtime maps synthetic main images at its fixed primary image base.
        const uint64_t imageBase = 0x0000000800000000ULL;
        Require(readQword(imageBase + kCounter) == 1,
                "worker did not increment the mutex-protected counter exactly once");
        Require(readQword(imageBase + kTlsObserved) == 0x55AA,
                "worker FS-relative TLS value was not observed");
        Require(readQword(imageBase + kMainTlsObserved) == 0x1122334455667788ULL,
                "main __tls_get_addr value was not observed");
        Require(readQword(imageBase + kSelfObserved) != 0,
                "worker pthread_self returned a null opaque handle");
        Require(readQword(imageBase + kEventObserved) != 0,
                "event-flag wait did not report the worker-set bits");
        Require(readQword(imageBase + kJoinResult) == 0x99,
                "pthread_join did not receive the worker pthread_exit value");
        Require(readQword(imageBase + kFinalCounter) == 1 &&
                readQword(imageBase + kFinalCounter + 8) == 0x99,
                "main did not observe the worker counter/join result");

        const auto regions = memory->SnapshotRegions();
        Require(std::none_of(regions.begin(), regions.end(), [](const auto& region) {
            return region.virtualAddress >= Loader::GuestTlsManager::TlsAddressBase &&
                region.virtualAddress < Loader::GuestTlsManager::TlsAddressBase + 0x200000;
        }), "pthread worker TLS mapping survived runtime teardown");
        std::cout << "PASS: loader-produced guest pthread ELF\n";
        return 0;
    } catch (...) {
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
        throw;
    }
}
#endif
