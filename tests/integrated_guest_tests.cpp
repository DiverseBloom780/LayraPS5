// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Integrated loader-produced guest acceptance. The guest is an ordinary ELF
// loaded by the production SelfLoader and executed by the production
// recompiler. It creates a guest pthread, synchronizes through pthread mutex and
// condition variable HLE, reads a deterministic synthetic pad state, patches a
// scene instance color in guest memory, submits a textured AGC scene through
// the synthetic graphics HLE seam, presents it through production VideoOut, and
// writes guest PCM through the production AudioOut service.
//
// The pthread handle and all wire layouts are the emulator's documented
// synthetic layouts, not retail ABI evidence.

#include "core/loader/elf_header.h"
#include "core/loader/elf_relocation.h"
#include "core/loader/program_header.h"
#include "core/loader/guest_tls.h"
#include "core/memory/virtual_memory.h"
#include "core/runtime/layra_runtime.h"
#include "core/audio/audio_out_service.h"
#include "core/pad/pad_service.h"
#include "libs/video_out/video_out_exports.h"
#include "gpu_test_encoding.h"
#include "guest_scene_fixture.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace Layra;
using namespace Layra::Core;
using Layra::Core::Loader::Elf64Rela;
using Layra::Core::Loader::Elf64Sym;
using Layra::Core::Loader::ElfDynamicEntry;
using Layra::Core::Loader::ElfHeader;
using Layra::Core::Loader::ProgramHeader;
using Layra::Core::Loader::ProgramHeaderFlags;
using Layra::Core::Loader::ProgramHeaderType;
using Layra::Core::Memory::NativeVirtualMemory;
using Layra::Core::Runtime::ExecutionOutcome;
using Layra::Core::Runtime::LayraRuntime;

namespace {

constexpr uint64_t kImageBase = 0x0000000800000000ULL;
constexpr uint64_t kEntry = 0x1000;
constexpr uint64_t kWorker = 0x2000;
constexpr uint64_t kDynamic = 0x200;
constexpr uint64_t kStrings = 0x300;
constexpr uint64_t kSymbols = 0x900;
constexpr uint64_t kImportRelocs = 0xC00;
constexpr uint64_t kTlsRelocs = 0xE00;
constexpr uint64_t kGot = 0xE80;
constexpr uint64_t kTlsIndex = 0x3320;

constexpr uint64_t kMutex = 0x3000;
constexpr uint64_t kCond = 0x3008;
constexpr uint64_t kThread = 0x3010;
constexpr uint64_t kJoinResult = 0x3018;
constexpr uint64_t kCounter = 0x3020;
constexpr uint64_t kFinalCounter = 0x3280;
constexpr uint64_t kTlsObserved = 0x3030;
constexpr uint64_t kSelfObserved = 0x3038;
constexpr uint64_t kWorkerArgs = 0x3040;
constexpr uint64_t kPadData = 0x3100;
constexpr uint64_t kPadHandle = 0x3180;
constexpr uint64_t kPadReadResult = 0x3188;
constexpr uint64_t kPcm = 0x3190;
constexpr uint64_t kAudioHandle = 0x31A0;
constexpr uint64_t kAudioResult = 0x31A8;
constexpr uint64_t kSubmitAddresses = 0x31B0;
constexpr uint64_t kSubmitSizes = 0x31B8;
constexpr uint64_t kVideoAddresses = 0x31C0;
constexpr uint64_t kAttribute = 0x31D0;
constexpr uint64_t kVideoHandle = 0x3200;
constexpr uint64_t kRegisterResult = 0x3208;
constexpr uint64_t kSubmitResult = 0x3210;
constexpr uint64_t kFlipResult = 0x3218;
constexpr uint64_t kTlsTemplate = 0x3300;

constexpr uint64_t kCommand = 0x4000;
constexpr uint64_t kVertexShader = 0x5000;
constexpr uint64_t kPixelShader = 0x6000;
constexpr uint64_t kDisplayBuffer = 0x10000;
constexpr uint64_t kSceneBufferTable = 0x21000;
constexpr uint64_t kSceneAttributeTable = 0x22000;
constexpr uint64_t kSceneVertexData = 0x23000;
constexpr uint64_t kSceneInstanceData = 0x24000;
constexpr uint64_t kSceneTexture = 0x25000;
constexpr uint64_t kSceneDepth = 0x30000;
constexpr uint64_t kImageSize = 0x40000;

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

template <typename T>
void Store(std::vector<uint8_t>& image, uint64_t offset, const T& value) {
    Require(offset <= image.size() && sizeof(T) <= image.size() - offset,
            "integrated fixture write out of bounds");
    std::memcpy(image.data() + offset, &value, sizeof(T));
}

void StoreBytes(std::vector<uint8_t>& image, uint64_t offset,
                const void* data, size_t size) {
    Require(offset <= image.size() && size <= image.size() - offset,
            "integrated fixture byte write out of bounds");
    std::memcpy(image.data() + offset, data, size);
}

struct CodeBuilder {
    explicit CodeBuilder(uint64_t start) : start_(start) {}

    uint64_t Address() const { return start_ + code_.size(); }
    size_t Offset() const { return code_.size(); }
    void Bytes(std::initializer_list<uint8_t> bytes) {
        code_.insert(code_.end(), bytes);
    }
    void Imm64(uint8_t rex, uint8_t opcode, uint64_t value) {
        Bytes({rex, opcode});
        for (int i = 0; i < 8; ++i)
            code_.push_back(static_cast<uint8_t>(value >> (i * 8)));
    }
    void MovRdi(uint64_t value) { Imm64(0x48, 0xBF, value); }
    void MovRsi(uint64_t value) { Imm64(0x48, 0xBE, value); }
    void MovRdx(uint64_t value) { Imm64(0x48, 0xBA, value); }
    void MovRcx(uint64_t value) { Imm64(0x48, 0xB9, value); }
    void MovR8(uint64_t value) { Imm64(0x49, 0xB8, value); }
    void MovR9(uint64_t value) { Imm64(0x49, 0xB9, value); }
    void MovRax(uint64_t value) { Imm64(0x48, 0xB8, value); }
    void LeaRdi(uint64_t target) { Lea(0x48, 0x3D, target); }
    void LeaRsi(uint64_t target) { Lea(0x48, 0x35, target); }
    void LeaRdx(uint64_t target) { Lea(0x48, 0x15, target); }
    void LeaRcx(uint64_t target) { Lea(0x48, 0x0D, target); }
    void LeaR8(uint64_t target) { Lea(0x4C, 0x05, target); }
    void LoadRdiFrom(uint64_t target) { Load(0x48, 0x3D, target); }
    void LoadRaxFrom(uint64_t target) { Load(0x48, 0x05, target); }
    void StoreEaxTo(uint64_t target) { Store32(target); }
    void StoreRdxTo(uint64_t target) {
        const uint64_t next = Address() + 7;
        const int64_t displacement = static_cast<int64_t>(target) -
                                     static_cast<int64_t>(next);
        Require(displacement >= INT32_MIN && displacement <= INT32_MAX,
                "integrated fixture RIP-relative store is out of range");
        Bytes({0x48, 0x89, 0x15});
        AppendI32(static_cast<int32_t>(displacement));
    }
    void StoreRaxTo(uint64_t target) {
        const uint64_t next = Address() + 7;
        const int64_t displacement = static_cast<int64_t>(target) -
                                     static_cast<int64_t>(next);
        Require(displacement >= INT32_MIN && displacement <= INT32_MAX,
                "integrated fixture RIP-relative store is out of range");
        Bytes({0x48, 0x89, 0x05});
        AppendI32(static_cast<int32_t>(displacement));
    }
    void LoadByteEax(uint64_t target) {
        const uint64_t next = Address() + 6;
        const int64_t displacement = static_cast<int64_t>(target) -
                                     static_cast<int64_t>(next);
        Require(displacement >= INT32_MIN && displacement <= INT32_MAX,
                "integrated fixture byte load is out of range");
        Bytes({0x0F, 0xB6, 0x05});
        AppendI32(static_cast<int32_t>(displacement));
    }
    void CallGot(unsigned index) {
        const uint64_t next = Address() + 6;
        const int64_t displacement = static_cast<int64_t>(kGot + index * 8) -
                                     static_cast<int64_t>(next);
        Require(displacement >= INT32_MIN && displacement <= INT32_MAX,
                "integrated fixture GOT call is out of range");
        Bytes({0xFF, 0x15});
        AppendI32(static_cast<int32_t>(displacement));
    }
    void SubStack() { Bytes({0x48, 0x83, 0xEC, 0x28}); }
    void AddStack() { Bytes({0x48, 0x83, 0xC4, 0x28}); }
    void XorEax() { Bytes({0x31, 0xC0}); }
    void Ret() { Bytes({0xC3}); }
    const std::vector<uint8_t>& Code() const { return code_; }

private:
    void AppendI32(int32_t value) {
        for (int i = 0; i < 4; ++i)
            code_.push_back(static_cast<uint8_t>(value >> (i * 8)));
    }
    void Lea(uint8_t rex, uint8_t modrm, uint64_t target) {
        const uint64_t next = Address() + 7;
        const int64_t displacement = static_cast<int64_t>(target) -
                                     static_cast<int64_t>(next);
        Require(displacement >= INT32_MIN && displacement <= INT32_MAX,
                "integrated fixture RIP-relative address is out of range");
        Bytes({rex, 0x8D, modrm});
        AppendI32(static_cast<int32_t>(displacement));
    }
    void Load(uint8_t rex, uint8_t modrm, uint64_t target) {
        const uint64_t next = Address() + 7;
        const int64_t displacement = static_cast<int64_t>(target) -
                                     static_cast<int64_t>(next);
        Require(displacement >= INT32_MIN && displacement <= INT32_MAX,
                "integrated fixture RIP-relative load is out of range");
        Bytes({rex, 0x8B, modrm});
        AppendI32(static_cast<int32_t>(displacement));
    }
    void Store32(uint64_t target) {
        const uint64_t next = Address() + 6;
        const int64_t displacement = static_cast<int64_t>(target) -
                                     static_cast<int64_t>(next);
        Require(displacement >= INT32_MIN && displacement <= INT32_MAX,
                "integrated fixture RIP-relative store is out of range");
        Bytes({0x89, 0x05});
        AppendI32(static_cast<int32_t>(displacement));
    }

    uint64_t start_;
    std::vector<uint8_t> code_;
};

std::vector<std::string> ImportNids() {
    return {
        "LayraTestGnm", "Up36PTk687E", "w3BY+tAEiQY", "U46NwOiJpys",
        "xk0AcarP3V4", "q1cHNfGycLI", "eKNvsT22rsY", "QOQtbeDqsT4",
        "s1--uE9mBFw", "OxhIB8LB-PQ", "h9CcP3J0oVM", "ttHNfU+qDBU",
        "7H0iTOciTLo", "2Z+PpY6CaJg", "0TyVk4MSLt0", "Op8TBGY5KHg",
        "2MOy+rUfuhQ", "EotR8a3ASf4", "FJrT5LuUBAU", "__tls_get_addr",
    };
}

std::vector<uint8_t> MakeIntegratedElf() {
    using namespace Loader;
    const auto imports = ImportNids();
    std::vector<uint8_t> image(kImageSize);

    ElfHeader elf{};
    elf.ident[0] = 0x7F; elf.ident[1] = 'E'; elf.ident[2] = 'L'; elf.ident[3] = 'F';
    elf.ident[4] = 2; elf.ident[5] = 1; elf.ident[7] = 9; elf.ident[8] = 2;
    elf.type = 3;
    elf.machine = 0x3E;
    elf.version = 1;
    elf.entryPoint = kEntry;
    elf.programHeaderOffset = sizeof(ElfHeader);
    elf.headerSize = sizeof(ElfHeader);
    elf.programHeaderEntrySize = sizeof(ProgramHeader);
    elf.programHeaderCount = 3;
    Store(image, 0, elf);

    ProgramHeader load{};
    load.type = static_cast<uint32_t>(ProgramHeaderType::Load);
    load.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read |
                                       ProgramHeaderFlags::Write |
                                       ProgramHeaderFlags::Execute);
    load.offset = 0;
    load.virtualAddress = 0;
    load.fileSize = image.size();
    load.memorySize = image.size();
    load.alignment = 0x1000;
    Store(image, sizeof(ElfHeader), load);

    std::string strings(1, '\0');
    std::vector<uint32_t> importOffsets;
    for (const auto& nid : imports) {
        importOffsets.push_back(static_cast<uint32_t>(strings.size()));
        strings += nid;
        strings.push_back('\0');
    }
    const uint32_t tlsNameOffset = static_cast<uint32_t>(strings.size());
    strings += "integrated_guest_tls";
    strings.push_back('\0');
    Require(kStrings + strings.size() < kSymbols,
            "integrated fixture strings overlap symbols");
    std::memcpy(image.data() + kStrings, strings.data(), strings.size());

    std::vector<Elf64Sym> symbols(1);
    Elf64Sym tlsSymbol{};
    tlsSymbol.name = tlsNameOffset;
    tlsSymbol.info = 0x16; // STB_GLOBAL | STT_TLS
    tlsSymbol.shndx = 1;
    tlsSymbol.size = 8;
    symbols.push_back(tlsSymbol);
    for (const uint32_t offset : importOffsets) {
        Elf64Sym symbol{};
        symbol.name = offset;
        symbol.info = 0x12; // STB_GLOBAL | STT_FUNC
        symbols.push_back(symbol);
    }
    Require(kSymbols + symbols.size() * sizeof(Elf64Sym) <= kImportRelocs,
            "integrated fixture symbols overlap relocations");
    std::memcpy(image.data() + kSymbols, symbols.data(),
                symbols.size() * sizeof(Elf64Sym));

    for (size_t i = 0; i < imports.size(); ++i) {
        const Elf64Rela relocation{
            kGot + i * 8, (static_cast<uint64_t>(i + 2) << 32) | R_X86_64_JUMP_SLOT, 0};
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
        {DT_NULL_TAG, 0},
    };
    std::memcpy(image.data() + kDynamic, dynamicEntries.data(),
                dynamicEntries.size() * sizeof(ElfDynamicEntry));
    ProgramHeader dynamic{};
    dynamic.type = static_cast<uint32_t>(ProgramHeaderType::Dynamic);
    dynamic.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read);
    dynamic.offset = kDynamic;
    dynamic.virtualAddress = kDynamic;
    dynamic.memorySize = dynamicEntries.size() * sizeof(ElfDynamicEntry);
    Store(image, sizeof(ElfHeader) + sizeof(ProgramHeader), dynamic);

    const uint8_t tlsTemplate[] = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80};
    std::memcpy(image.data() + kTlsTemplate, tlsTemplate, sizeof(tlsTemplate));
    ProgramHeader tls{};
    tls.type = static_cast<uint32_t>(ProgramHeaderType::Tls);
    tls.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read);
    tls.offset = kTlsTemplate;
    tls.virtualAddress = kTlsTemplate;
    tls.fileSize = sizeof(tlsTemplate);
    tls.memorySize = 16;
    tls.alignment = 16;
    Store(image, sizeof(ElfHeader) + 2 * sizeof(ProgramHeader), tls);

    for (uint64_t address : {kMutex, kCond, kThread, kJoinResult, kCounter,
                             kFinalCounter, kTlsObserved, kSelfObserved,
                             kPadHandle, kPadReadResult, kAudioHandle,
                             kAudioResult, kVideoHandle, kRegisterResult,
                             kSubmitResult, kFlipResult}) {
        Store(image, address, uint64_t{0});
    }
    const uint64_t workerArgs[] = {
        kImageBase + kMutex, kImageBase + kCond, kImageBase + kCounter,
        kImageBase + kTlsObserved, kImageBase + kSelfObserved,
    };
    std::memcpy(image.data() + kWorkerArgs, workerArgs, sizeof(workerArgs));
    const uint8_t pcm[16] = {
        1, 0, 2, 0, 3, 0, 4, 0, 5, 0, 6, 0, 7, 0, 8, 0,
    };
    std::memcpy(image.data() + kPcm, pcm, sizeof(pcm));

    Layra::GpuTests::GuestScene::Addresses addresses;
    addresses.color = kImageBase + kDisplayBuffer;
    addresses.depth = kImageBase + kSceneDepth;
    addresses.vertexShader = kImageBase + kVertexShader;
    addresses.pixelShader = kImageBase + kPixelShader;
    addresses.bufferTable = kImageBase + kSceneBufferTable;
    addresses.attributeTable = kImageBase + kSceneAttributeTable;
    addresses.vertexData = kImageBase + kSceneVertexData;
    addresses.instanceData = kImageBase + kSceneInstanceData;
    addresses.texture = kImageBase + kSceneTexture;
    const auto command = Layra::GpuTests::GuestScene::BuildCommand(addresses);
    const auto vs = Layra::GpuTests::GuestScene::BuildVertexShader();
    const auto ps = Layra::GpuTests::GuestScene::BuildPixelShader();
    const auto vertices = Layra::GpuTests::GuestScene::BuildVertices();
    const auto instances = Layra::GpuTests::GuestScene::BuildInstances();
    const auto texture = Layra::GpuTests::GuestScene::BuildTexture();
    const auto buffers = Layra::GpuTests::GuestScene::BuildBufferTable(
        addresses, static_cast<uint32_t>(vertices.size()),
        static_cast<uint32_t>(instances.size()));
    const auto attributes = Layra::GpuTests::GuestScene::BuildAttributeTable();
    StoreBytes(image, kCommand, command.data(), command.size() * 4);
    StoreBytes(image, kVertexShader, vs.data(), vs.size() * 4);
    StoreBytes(image, kPixelShader, ps.data(), ps.size() * 4);
    StoreBytes(image, kSceneBufferTable, buffers.data(), sizeof(buffers));
    StoreBytes(image, kSceneAttributeTable, attributes.data(), sizeof(attributes));
    StoreBytes(image, kSceneVertexData, vertices.data(),
               vertices.size() * sizeof(vertices[0]));
    StoreBytes(image, kSceneInstanceData, instances.data(),
               instances.size() * sizeof(instances[0]));
    StoreBytes(image, kSceneTexture, texture.data(), texture.size());

    Store(image, kSubmitAddresses, kImageBase + kCommand);
    Store(image, kSubmitSizes, static_cast<uint32_t>(command.size() * 4));
    Store(image, kVideoAddresses, kImageBase + kDisplayBuffer);
    Store(image, kAttribute + 0x00, 0x80002200u); // RGBA8
    Store(image, kAttribute + 0x0C, 128u);
    Store(image, kAttribute + 0x10, 128u);
    Store(image, kAttribute + 0x14, 128u);

    // Import indices.
    constexpr unsigned kGpu = 0, kVideoOpen = 1, kVideoRegister = 2,
        kVideoFlip = 3, kPadOpen = 4, kPadRead = 5, kAudioOpen = 6,
        kAudioOutput = 7, kAudioClose = 8, kThreadCreate = 9, kThreadJoin = 10,
        kMutexInit = 11, kMutexLock = 12, kMutexUnlock = 13, kCondInit = 14,
        kCondWait = 15, kCondSignal = 16, kThreadSelf = 17, kThreadExit = 18,
        kTlsGetAddr = 19;

    CodeBuilder main(kEntry);
    main.SubStack();
    main.LeaRdi(kMutex); main.XorEax(); main.Bytes({0x89, 0xC6}); // mov esi,eax
    main.CallGot(kMutexInit);
    main.LeaRdi(kCond); main.XorEax(); main.Bytes({0x89, 0xC6});
    main.CallGot(kCondInit);
    main.LeaRdi(kMutex);
    main.CallGot(kMutexLock);
    main.LeaRdi(kThread);
    main.Bytes({0x31, 0xF6});               // xor esi,esi
    main.MovRdx(kImageBase + kWorker);
    main.LeaRcx(kWorkerArgs);
    main.CallGot(kThreadCreate);
    main.LeaRdi(kMutex);
    main.CallGot(kMutexUnlock);
    main.LoadRdiFrom(kThread);
    main.LeaRsi(kJoinResult);
    main.CallGot(kThreadJoin);
    main.LoadRaxFrom(kCounter);
    main.StoreRaxTo(kFinalCounter);
    main.LoadRaxFrom(kJoinResult);
    main.StoreRaxTo(kFinalCounter + 8);
    main.LoadRaxFrom(kTlsObserved);
    main.StoreRaxTo(kFinalCounter + 16);
    main.LoadRaxFrom(kSelfObserved);
    main.StoreRaxTo(kFinalCounter + 24);

    main.XorEax();
    main.Bytes({0x89, 0xC7, 0x89, 0xC6, 0x89, 0xC2, 0x89, 0xC1});
    main.CallGot(kPadOpen);
    main.StoreEaxTo(kPadHandle);
    main.LoadRdiFrom(kPadHandle);
    main.LeaRsi(kPadData);
    main.Bytes({0xBA, 0x01, 0x00, 0x00, 0x00});
    main.CallGot(kPadRead);
    main.StoreEaxTo(kPadReadResult);

    // Convert the synthetic left-stick X byte into an opaque grey instance
    // colour. Two different injected pad states therefore produce different
    // guest-rendered pixels without any host-side image manipulation.
    main.MovRax(kImageBase + kPadData + 4);
    main.Bytes({0x0F, 0xB6, 0x00});        // movzx eax,byte ptr [rax]
    main.Bytes({0x89, 0xC2});               // mov edx,eax
    main.Bytes({0xC1, 0xE2, 0x08});         // shl edx,8
    main.Bytes({0x09, 0xC2});               // or edx,eax
    main.Bytes({0xC1, 0xE2, 0x08});         // shl edx,8
    main.Bytes({0x09, 0xC2});               // or edx,eax
    main.Bytes({0x81, 0xCA, 0x00, 0x00, 0x00, 0xFF}); // or edx,0xff000000
    main.MovRax(kImageBase + kSceneInstanceData + 28);
    main.Bytes({0x89, 0x10});               // mov [rax],edx

    main.Bytes({0xBF, 0x01, 0x00, 0x00, 0x00});
    main.LeaRsi(kSubmitAddresses);
    main.LeaRdx(kSubmitSizes);
    main.CallGot(kGpu);
    main.StoreEaxTo(kSubmitResult);
    main.XorEax();
    main.Bytes({0x89, 0xC7, 0x89, 0xC6, 0x89, 0xC2});
    main.CallGot(kVideoOpen);
    main.StoreEaxTo(kVideoHandle);
    main.LoadRdiFrom(kVideoHandle);
    main.Bytes({0x31, 0xF6});               // xor esi,esi
    main.LeaRdx(kVideoAddresses);
    main.Bytes({0xB9, 0x01, 0x00, 0x00, 0x00}); // mov ecx,1
    main.LeaR8(kAttribute);
    main.CallGot(kVideoRegister);
    main.StoreEaxTo(kRegisterResult);
    main.LoadRdiFrom(kVideoHandle);
    main.Bytes({0x31, 0xF6, 0x31, 0xD2});   // xor esi,esi; xor edx,edx
    main.Bytes({0xB9, 0x34, 0x12, 0x00, 0x00}); // mov ecx,0x1234
    main.CallGot(kVideoFlip);
    main.StoreEaxTo(kFlipResult);

    main.Bytes({0xBF, 0x00, 0x00, 0x00, 0x00}); // mov edi,0
    main.Bytes({0xBE, 0x01, 0x00, 0x00, 0x00}); // mov esi,1 (stereo)
    main.Bytes({0xBA, 0x00, 0x00, 0x00, 0x00}); // mov edx,0
    main.Bytes({0xB9, 0x04, 0x00, 0x00, 0x00}); // mov ecx,4 frames
    main.Bytes({0x41, 0xB8, 0x40, 0x1F, 0x00, 0x00}); // mov r8d,8000
    main.Bytes({0x45, 0x31, 0xC9});         // xor r9d,r9d
    main.CallGot(kAudioOpen);
    main.StoreEaxTo(kAudioHandle);
    main.LoadRdiFrom(kAudioHandle);
    main.LeaRsi(kPcm);
    main.CallGot(kAudioOutput);
    main.StoreEaxTo(kAudioResult);
    main.LoadRdiFrom(kAudioHandle);
    main.CallGot(kAudioClose);
    main.XorEax();
    main.AddStack();
    main.Ret();

    CodeBuilder worker(kWorker);
    worker.MovRdi(kImageBase + kMutex);
    worker.CallGot(kMutexLock);
    worker.MovRdi(kImageBase + kCounter);
    worker.Bytes({0x48, 0xFF, 0x07});       // inc qword [rdi]
    worker.MovRdi(kImageBase + kCond);
    worker.CallGot(kCondSignal);
    worker.MovRdi(kImageBase + kMutex);
    worker.CallGot(kMutexUnlock);
    worker.MovRdi(kImageBase + kTlsIndex);
    worker.CallGot(kTlsGetAddr);
    worker.Bytes({0x48, 0xBA, 0xAA, 0x55, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
    worker.Bytes({0x48, 0x89, 0x10});       // mov [rax],rdx
    worker.Bytes({0x48, 0x8B, 0x10});       // mov rdx,[rax]
    worker.MovRdi(kImageBase + kTlsObserved);
    worker.Bytes({0x48, 0x89, 0x17});       // mov [rdi],rdx
    worker.CallGot(kThreadSelf);
    worker.MovRdi(kImageBase + kSelfObserved);
    worker.Bytes({0x48, 0x89, 0x07});       // mov [rdi],rax
    worker.Bytes({0xBF, 0x99, 0x00, 0x00, 0x00});
    worker.CallGot(kThreadExit);
    worker.Bytes({0x0F, 0x0B});

    Require(main.Code().size() <= kWorker - kEntry,
            "integrated fixture main code overlaps worker");
    Require(worker.Code().size() <= kMutex - kWorker,
            "integrated fixture worker code is too large");
    std::memcpy(image.data() + kEntry, main.Code().data(), main.Code().size());
    std::memcpy(image.data() + kWorker, worker.Code().data(), worker.Code().size());
    return image;
}

void WriteFixture(const std::filesystem::path& path,
                  const std::vector<uint8_t>& bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    Require(file.is_open(), "could not create integrated fixture " + path.string());
    file.write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
    Require(file.good(), "could not write integrated fixture " + path.string());
}

std::filesystem::path BuildRoot() {
    auto root = std::filesystem::current_path();
    if (root.filename() == "build-audit") return root;
    if (root.parent_path().filename() == "build-audit") return root.parent_path();
    return root / "build-audit";
}

uint64_t ReadQword(LayraRuntime& runtime, uint64_t address) {
    uint64_t value = 0;
    Require(runtime.GetVirtualMemory()->TryRead(
                kImageBase + address, reinterpret_cast<uint8_t*>(&value), 8),
            "could not read integrated guest result");
    return value;
}

uint32_t ReadDword(LayraRuntime& runtime, uint64_t address) {
    uint32_t value = 0;
    Require(runtime.GetVirtualMemory()->TryRead(
                kImageBase + address, reinterpret_cast<uint8_t*>(&value), 4),
            "could not read integrated guest result");
    return value;
}

struct Evidence {
    std::shared_ptr<const Libs::VideoOut::FrameSnapshot> frame;
    std::vector<int16_t> pcm;
    uint64_t counter = 0;
    uint64_t join = 0;
    uint64_t tls = 0;
    uint64_t self = 0;
    uint32_t padResult = 0;
    uint32_t submitResult = 0;
    uint32_t audioResult = 0;
};

Evidence RunGuest(LayraRuntime& runtime, const std::filesystem::path& path,
                  uint8_t leftStickX, std::vector<int16_t>& sinkSamples) {
    std::string error;
    Pad::PadState pad;
    pad.connected = true;
    pad.leftStickX = leftStickX;
    pad.leftStickY = 128;
    pad.rightStickX = 128;
    pad.rightStickY = 128;
    Require(runtime.GetPadService()->SetControllerState(0, pad, error),
            "could not inject synthetic pad state: " + error);
    Pad::PadState injected;
    Require(runtime.GetPadService()->GetControllerState(0, injected, error) &&
                injected.connected && injected.leftStickX == leftStickX,
            "synthetic pad state was not retained by the service");
    sinkSamples.clear();
    runtime.GetAudioOutService()->SetSink(
        [&sinkSamples](const int16_t* samples, uint64_t frames,
                       uint32_t channels, uint32_t) {
            sinkSamples.assign(samples, samples + frames * channels);
        });
    const auto result = runtime.RunDetailed(path.string());
    Require(result.outcome == ExecutionOutcome::GuestReturned,
            std::string("integrated guest did not return cleanly: ") +
                Runtime::ExecutionOutcomeName(result.outcome) + ": " +
                result.diagnostic);
    Evidence evidence;
    evidence.frame = Libs::VideoOut::VideoOutService::Instance().LatestFrame();
    evidence.pcm = sinkSamples;
    evidence.counter = ReadQword(runtime, kFinalCounter);
    evidence.join = ReadQword(runtime, kFinalCounter + 8);
    evidence.tls = ReadQword(runtime, kFinalCounter + 16);
    evidence.self = ReadQword(runtime, kFinalCounter + 24);
    evidence.padResult = ReadDword(runtime, kPadReadResult);
    evidence.submitResult = ReadDword(runtime, kSubmitResult);
    evidence.audioResult = ReadDword(runtime, kAudioResult);
    return evidence;
}

uint32_t Crc32(const uint8_t* data, size_t size) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return crc ^ 0xFFFFFFFFu;
}

void AppendU32(std::vector<uint8_t>& out, uint32_t value) {
    out.push_back(static_cast<uint8_t>(value >> 24));
    out.push_back(static_cast<uint8_t>(value >> 16));
    out.push_back(static_cast<uint8_t>(value >> 8));
    out.push_back(static_cast<uint8_t>(value));
}

void AppendChunk(std::vector<uint8_t>& png, const char type[4],
                 const std::vector<uint8_t>& data) {
    AppendU32(png, static_cast<uint32_t>(data.size()));
    const size_t typeStart = png.size();
    png.insert(png.end(), type, type + 4);
    png.insert(png.end(), data.begin(), data.end());
    AppendU32(png, Crc32(png.data() + typeStart, data.size() + 4));
}

void WritePng(const std::filesystem::path& path, uint32_t width,
              uint32_t height, const std::vector<uint8_t>& rgba) {
    Require(rgba.size() == static_cast<size_t>(width) * height * 4,
            "PNG source pixel count does not match its extent");
    std::vector<uint8_t> rows;
    for (uint32_t y = 0; y < height; ++y) {
        rows.push_back(0);
        const uint8_t* row = rgba.data() + static_cast<size_t>(y) * width * 4;
        rows.insert(rows.end(), row, row + width * 4);
    }
    std::vector<uint8_t> zlib = {0x78, 0x01};
    size_t offset = 0;
    while (offset < rows.size()) {
        const size_t block = std::min<size_t>(65535, rows.size() - offset);
        const bool final = offset + block == rows.size();
        zlib.push_back(final ? 1 : 0);
        zlib.push_back(static_cast<uint8_t>(block));
        zlib.push_back(static_cast<uint8_t>(block >> 8));
        const uint16_t nlen = static_cast<uint16_t>(~block);
        zlib.push_back(static_cast<uint8_t>(nlen));
        zlib.push_back(static_cast<uint8_t>(nlen >> 8));
        zlib.insert(zlib.end(), rows.begin() + static_cast<ptrdiff_t>(offset),
                    rows.begin() + static_cast<ptrdiff_t>(offset + block));
        offset += block;
    }
    uint32_t a = 1, b = 0;
    for (const uint8_t byte : rows) {
        a = (a + byte) % 65521;
        b = (b + a) % 65521;
    }
    AppendU32(zlib, (b << 16) | a);
    std::vector<uint8_t> png = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<uint8_t> ihdr;
    AppendU32(ihdr, width);
    AppendU32(ihdr, height);
    ihdr.insert(ihdr.end(), {8, 6, 0, 0, 0});
    AppendChunk(png, "IHDR", ihdr);
    AppendChunk(png, "IDAT", zlib);
    AppendChunk(png, "IEND", {});
    std::filesystem::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    Require(file.is_open(), "could not create integrated PNG artifact");
    file.write(reinterpret_cast<const char*>(png.data()),
               static_cast<std::streamsize>(png.size()));
    Require(file.good(), "could not write integrated PNG artifact");
}

void TestIntegratedGuest() {
    const auto root = BuildRoot() / "layra_integrated_guest";
    std::filesystem::create_directories(root);
    const auto path = root / "eboot.bin";
    WriteFixture(path, MakeIntegratedElf());

    auto runtime = LayraRuntime::CreateDefaultForTesting();
    std::vector<int16_t> firstSink;
    const auto first = RunGuest(*runtime, path, 64, firstSink);
    Require(first.submitResult == 0 && first.padResult == 1 &&
                first.audioResult == 0,
            "integrated guest HLE calls did not succeed");
    Require(first.counter == 1 && first.join == 0x99,
            "guest pthread worker did not increment/join with its expected result: counter=" +
                std::to_string(first.counter) + " join=" + std::to_string(first.join));
    Require(first.tls == 0x55AA && first.self != 0,
            "guest pthread worker TLS or self identity was not observed: tls=" +
                std::to_string(first.tls) + " self=" + std::to_string(first.self));
    Require(first.frame != nullptr && first.frame->width == 128 &&
                first.frame->height == 128 && first.frame->flipCount == 1,
            "integrated guest did not publish a 128x128 VideoOut frame");
    Require(first.frame->pixels == [&]() {
                std::vector<uint8_t> target(128 * 128 * 4);
                Require(runtime->GetVirtualMemory()->TryRead(
                            kImageBase + kDisplayBuffer, target.data(), target.size()),
                        "could not read the integrated guest color target");
                return target;
            }(),
            "integrated VideoOut frame did not equal the guest color target");
    Require(firstSink == std::vector<int16_t>({1, 2, 3, 4, 5, 6, 7, 8}),
            "guest PCM was not delivered to the audio sink");

    const uint8_t* firstPixel = &first.frame->pixels[(64 * 128 + 64) * 4];
    Require(firstPixel[0] == 64 && firstPixel[1] == 64 &&
                firstPixel[2] == 64 && firstPixel[3] == 255,
            "first pad state did not produce the expected guest-rendered pixel: " +
                std::to_string(firstPixel[0]) + "," + std::to_string(firstPixel[1]) +
                "," + std::to_string(firstPixel[2]) + "," + std::to_string(firstPixel[3]) +
                " instance=0x" + [&] { std::ostringstream out; out << std::hex <<
                    ReadDword(*runtime, kSceneInstanceData + 28); return out.str(); }() +
                " pad=" + std::to_string([&] { uint8_t b = 0;
                    runtime->GetVirtualMemory()->TryRead(kImageBase + kPadData + 4, &b, 1);
                    return b; }()));

    std::vector<int16_t> secondSink;
    const auto second = RunGuest(*runtime, path, 192, secondSink);
    Require(second.counter == 1 && second.join == 0x99 &&
                second.tls == 0x55AA && second.self != 0,
            "second integrated run did not repeat guest synchronization/TLS");
    Require(second.frame != nullptr && second.frame->width == 128 &&
                second.frame->height == 128,
            "second integrated run did not publish its frame");
    const uint8_t* secondPixel = &second.frame->pixels[(64 * 128 + 64) * 4];
    Require(secondPixel[0] == 192 && secondPixel[1] == 192 &&
                secondPixel[2] == 192 && secondPixel[3] == 255,
            "second pad state did not produce the expected guest-rendered pixel");
    Require(second.frame->pixels != first.frame->pixels,
            "different pad inputs produced the same presented frame");
    Require(secondSink == std::vector<int16_t>({1, 2, 3, 4, 5, 6, 7, 8}),
            "second guest PCM was not delivered");

    const auto png = std::filesystem::absolute(
        BuildRoot() / "artifacts" / "integrated_guest_frame.png");
    WritePng(png, 128, 128, second.frame->pixels);

    const auto regions = runtime->GetVirtualMemory()->SnapshotRegions();
    Require(std::none_of(regions.begin(), regions.end(), [](const auto& region) {
        return region.virtualAddress >= Loader::GuestTlsManager::TlsAddressBase &&
               region.virtualAddress < Loader::GuestTlsManager::TlsAddressBase + 0x200000;
    }), "integrated guest worker TLS mapping survived runtime teardown");
    std::cout << "PASS: integrated loader/pthread/TLS/pad/AGC/Vulkan/VideoOut/PCM guest\n";
}

} // namespace

int main() {
    try {
        TestIntegratedGuest();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: integrated guest: " << error.what() << '\n';
        return 1;
    }
}
