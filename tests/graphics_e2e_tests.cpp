// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// End-to-end acceptance for the first runtime-integrated graphics path:
// production loader -> dynamic recompiler -> HLE registry -> guest AGC command
// buffer -> guest GFX10 shaders -> Vulkan -> VideoOut -> captured frame.
//
// The GPU submission import is deliberately synthetic (`libLayraTest`). It is
// not a retail NID and is installed only by LayraRuntime::CreateDefaultForTesting.
// VideoOut, loader, HLE dispatch and the CPU recompiler are production paths.

#include "core/loader/elf_header.h"
#include "core/loader/elf_relocation.h"
#include "core/loader/program_header.h"
#include "core/memory/virtual_memory.h"
#include "core/runtime/layra_runtime.h"
#include "core/gpu/gpu_service.h"
#include "core/gpu/vulkan/offscreen_target.h"
#include "core/gpu/vulkan/vulkan_context.h"
#include "libs/video_out/video_out_exports.h"
#include "hle/generation.h"
#include "gpu_test_encoding.h"
#include "guest_scene_fixture.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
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
using Layra::GpuTests::AgcHeader;
using Layra::GpuTests::AppendDispatch;
using Layra::GpuTests::AppendDraw;
using Layra::GpuTests::AppendEndOfPipe;
using Layra::GpuTests::AppendRegister;
using Layra::GpuTests::BuildPixelShader;
using Layra::GpuTests::BuildVertexShader;
using Layra::GpuTests::kOpSetContextRegister;
using Layra::GpuTests::kOpSetShaderRegister;

namespace {

constexpr uint64_t kImageBase = 0x0000000800000000ULL;
constexpr uint64_t kEntry = 0x1100;
constexpr uint64_t kDynamic = 0x0200;
constexpr uint64_t kStrings = 0x0400;
constexpr uint64_t kSymbols = 0x0600;
constexpr uint64_t kGot = 0x0800;
constexpr uint64_t kRelocations = 0x0A00;
constexpr uint64_t kAttribute = 0x0C00;
constexpr uint64_t kVideoAddresses = 0x0D00;
constexpr uint64_t kSubmitAddresses = 0x0D80;
constexpr uint64_t kSubmitSizes = 0x0DC0;
constexpr uint64_t kMarkers = 0x0E00;
constexpr uint64_t kStatus = 0x0F00;
constexpr uint64_t kCommand = 0x3000;
constexpr uint64_t kSecondCommand = 0x4000;
constexpr uint64_t kComputeShader = 0x8000;
constexpr uint64_t kComputeOutput = 0x9000;
constexpr uint64_t kBadCommand = 0x7000;
constexpr uint64_t kVertexShader = 0x5000;
constexpr uint64_t kPixelShader = 0x6000;
constexpr uint64_t kDisplayBuffer = 0x10000;
constexpr uint64_t kSceneDepth = 0x30000;
constexpr uint64_t kSceneBufferTable = 0x21000;
constexpr uint64_t kSceneAttributeTable = 0x22000;
constexpr uint64_t kSceneVertexData = 0x23000;
constexpr uint64_t kSceneInstanceData = 0x24000;
constexpr uint64_t kSceneTexture = 0x25000;
constexpr uint64_t kSecondSubmitAddresses = 0x0D88;
constexpr uint64_t kSecondSubmitSizes = 0x0D90;
constexpr uint32_t kWidth = 64;
constexpr uint32_t kHeight = 64;
constexpr uint32_t kSmallWidth = 32;
constexpr uint32_t kSmallHeight = 32;

enum class FixtureMode {
    Success,
    SmallTarget,
    PreserveAfterFailure,
    MultiBuffer,
    InvalidSubmitCount,
    InvalidSubmitSize,
    InvalidCommand,
    InvalidPredicatedCommand,
    TruncatedCommand,
    InvalidShaderAddress,
    InvalidTargetAddress,
    UnmappedCommandBuffer,
    Scene,
    ComputeHle,
};

constexpr uint32_t FixtureWidth(FixtureMode mode) {
    if (mode == FixtureMode::Scene) return Layra::GpuTests::GuestScene::kWidth;
    return mode == FixtureMode::SmallTarget ? kSmallWidth : kWidth;
}

constexpr uint32_t FixtureHeight(FixtureMode mode) {
    if (mode == FixtureMode::Scene) return Layra::GpuTests::GuestScene::kHeight;
    return mode == FixtureMode::SmallTarget ? kSmallHeight : kHeight;
}

constexpr size_t kImportCount = 6;
constexpr uint64_t ResultMarker(size_t index) { return kMarkers + index * 4; }

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

template <typename T>
void Store(std::vector<uint8_t>& image, uint64_t offset, const T& value) {
    Require(offset <= image.size() && sizeof(T) <= image.size() - offset,
            "fixture write out of bounds");
    std::memcpy(image.data() + offset, &value, sizeof(T));
}

void StoreBytes(std::vector<uint8_t>& image, uint64_t offset,
                const void* data, size_t size) {
    Require(offset <= image.size() && size <= image.size() - offset,
            "fixture byte write out of bounds");
    std::memcpy(image.data() + offset, data, size);
}

class GuestCodeBuilder {
public:
    explicit GuestCodeBuilder(uint64_t base) : base_(base) {}

    size_t Offset() const { return code_.size(); }
    uint64_t Address() const { return base_ + code_.size(); }

    void Bytes(std::initializer_list<uint8_t> bytes) {
        code_.insert(code_.end(), bytes);
    }
    void U32(uint32_t value) {
        const auto* raw = reinterpret_cast<const uint8_t*>(&value);
        code_.insert(code_.end(), raw, raw + sizeof(value));
    }
    void I32(int32_t value) { U32(static_cast<uint32_t>(value)); }
    void U64(uint64_t value) {
        const auto* raw = reinterpret_cast<const uint8_t*>(&value);
        code_.insert(code_.end(), raw, raw + sizeof(value));
    }

    void MovRdi(uint64_t value) { Bytes({0x48, 0xBF}); U64(value); }
    void MovRsi(uint64_t value) { Bytes({0x48, 0xBE}); U64(value); }
    void MovRdx(uint64_t value) { Bytes({0x48, 0xBA}); U64(value); }
    void MovRcx(uint64_t value) { Bytes({0x48, 0xB9}); U64(value); }
    void MovR8(uint64_t value) { Bytes({0x49, 0xB8}); U64(value); }
    void MovR12Rax() { Bytes({0x49, 0x89, 0xC4}); }
    void MovRdiR12() { Bytes({0x4C, 0x89, 0xE7}); }
    void SubStack() { Bytes({0x48, 0x83, 0xEC, 0x28}); }
    void AddStack() { Bytes({0x48, 0x83, 0xC4, 0x28}); }
    void XorEax() { Bytes({0x31, 0xC0}); }
    void Ret() { Bytes({0xC3}); }
    void TestEax() { Bytes({0x85, 0xC0}); }

    void CallImport(size_t index) {
        const uint64_t instructionEnd = Address() + 6;
        const uint64_t target = kGot + index * 8;
        const int64_t displacement = static_cast<int64_t>(target) -
            static_cast<int64_t>(instructionEnd);
        Require(displacement >= INT32_MIN && displacement <= INT32_MAX,
                "guest import displacement does not fit");
        Bytes({0xFF, 0x15});
        I32(static_cast<int32_t>(displacement));
    }

    void StoreEax(uint64_t target) {
        const uint64_t instructionEnd = Address() + 6;
        const int64_t displacement = static_cast<int64_t>(target) -
            static_cast<int64_t>(instructionEnd);
        Require(displacement >= INT32_MIN && displacement <= INT32_MAX,
                "guest marker displacement does not fit");
        Bytes({0x89, 0x05});
        I32(static_cast<int32_t>(displacement));
    }

    size_t Je() {
        Bytes({0x0F, 0x84});
        return PatchPosition();
    }
    size_t Jne() {
        Bytes({0x0F, 0x85});
        return PatchPosition();
    }
    size_t Js() {
        Bytes({0x0F, 0x88});
        return PatchPosition();
    }
    void PatchBranch(size_t displacementOffset, size_t targetOffset) {
        const int64_t delta = static_cast<int64_t>(targetOffset) -
            static_cast<int64_t>(displacementOffset + sizeof(int32_t));
        Require(delta >= INT32_MIN && delta <= INT32_MAX,
                "guest branch displacement does not fit");
        const int32_t encoded = static_cast<int32_t>(delta);
        std::memcpy(code_.data() + displacementOffset, &encoded, sizeof(encoded));
    }

    const std::vector<uint8_t>& Code() const { return code_; }

private:
    size_t PatchPosition() {
        const size_t position = code_.size();
        U32(0);
        return position;
    }

    uint64_t base_;
    std::vector<uint8_t> code_;
};

std::vector<uint32_t> BuildCommandBuffer(FixtureMode mode,
                                         uint64_t targetAddress,
                                         uint64_t vsAddress,
                                         uint64_t psAddress,
                                         uint32_t width, uint32_t height,
                                         std::vector<uint32_t>* secondBuffer = nullptr) {
    if (mode == FixtureMode::Scene) {
        Layra::GpuTests::GuestScene::Addresses addresses;
        addresses.color = targetAddress;
        addresses.depth = kImageBase + kSceneDepth;
        addresses.vertexShader = vsAddress;
        addresses.pixelShader = psAddress;
        addresses.bufferTable = kImageBase + kSceneBufferTable;
        addresses.attributeTable = kImageBase + kSceneAttributeTable;
        addresses.vertexData = kImageBase + kSceneVertexData;
        addresses.instanceData = kImageBase + kSceneInstanceData;
        addresses.texture = kImageBase + kSceneTexture;
        return Layra::GpuTests::GuestScene::BuildCommand(addresses);
    }
    if (mode == FixtureMode::InvalidCommand) {
        return {AgcHeader(2, 0x7E), 0u};
    }
    if (mode == FixtureMode::InvalidPredicatedCommand) {
        return {AgcHeader(2, 0x10) | 1u, 0u}; // predicated NOP
    }
    if (mode == FixtureMode::TruncatedCommand) {
        return {AgcHeader(4, 0x10)}; // declares four dwords, only one is present
    }
    std::vector<uint32_t> words;
    auto appendState = [&] {
        AppendRegister(words, kOpSetShaderRegister, 0x48,
                       static_cast<uint32_t>(vsAddress));
        AppendRegister(words, kOpSetShaderRegister, 0x49,
                       static_cast<uint32_t>(vsAddress >> 32));
        AppendRegister(words, kOpSetShaderRegister, 0x08,
                       static_cast<uint32_t>(psAddress));
        AppendRegister(words, kOpSetShaderRegister, 0x09,
                       static_cast<uint32_t>(psAddress >> 32));
        AppendRegister(words, kOpSetContextRegister, 0x318,
                       static_cast<uint32_t>(targetAddress));
        AppendRegister(words, kOpSetContextRegister, 0x390,
                       static_cast<uint32_t>(targetAddress >> 32));
        AppendRegister(words, kOpSetContextRegister, 0x31B, 0);
        AppendRegister(words, kOpSetContextRegister, 0x31C, 0x28); // 8:8:8:8 UNORM
        AppendRegister(words, kOpSetContextRegister, 0x31D, 0);
        AppendRegister(words, kOpSetContextRegister, 0x3B0,
                       (width << 14) | height);
    };
    appendState();
    if (mode == FixtureMode::MultiBuffer) {
        Require(secondBuffer != nullptr, "multi-buffer fixture has nowhere to place its draw");
        AppendDraw(*secondBuffer, 3);
        AppendEndOfPipe(*secondBuffer);
    } else {
        AppendDraw(words, 3);
        AppendEndOfPipe(words);
    }
    return words;
}

std::vector<uint8_t> MakeGraphicsElf(FixtureMode mode) {
    const uint32_t width = FixtureWidth(mode);
    const uint32_t height = FixtureHeight(mode);
    const uint64_t target = mode == FixtureMode::InvalidTargetAddress
        ? 0x00007FFF00000000ULL : kImageBase + kDisplayBuffer;
    const uint64_t vs = mode == FixtureMode::InvalidShaderAddress
        ? 0x00007FFF00000000ULL : kImageBase + kVertexShader;
    const uint64_t ps = mode == FixtureMode::InvalidShaderAddress
        ? 0x00007FFF00000000ULL : kImageBase + kPixelShader;
    const bool computeHle = mode == FixtureMode::ComputeHle;
    std::vector<uint32_t> secondCommand;
    std::vector<uint32_t> command;
    if (computeHle) {
        // Compute writes four float words; the following graphics submission
        // binds that output as its pixel-shader UBO and consumes it.
        AppendRegister(command, kOpSetShaderRegister, 0x00C,
                       static_cast<uint32_t>(kImageBase + kComputeShader));
        AppendRegister(command, kOpSetShaderRegister, 0x00D,
                       static_cast<uint32_t>(kImageBase >> 32));
        const uint32_t vsharp[4] = {
            static_cast<uint32_t>(kImageBase + kComputeOutput),
            static_cast<uint32_t>((kImageBase >> 32) & 0xFFu), 16, 0};
        for (uint32_t index = 0; index < 4; ++index) {
            AppendRegister(command, kOpSetShaderRegister, 0x040 + index,
                           vsharp[index]);
        }
        AppendDispatch(command, 1, 1, 1);
        AppendEndOfPipe(command);
        secondCommand = BuildCommandBuffer(FixtureMode::Success, target, vs,
                                           ps, width, height);
        std::vector<uint32_t> ubo;
        for (uint32_t index = 0; index < 4; ++index) {
            AppendRegister(ubo, kOpSetShaderRegister, 0x00C + index,
                           vsharp[index]);
        }
        Require(secondCommand.size() >= 6,
                "compute graphics command is too short for its UBO");
        secondCommand.insert(secondCommand.end() - 6, ubo.begin(), ubo.end());
    } else {
        command = BuildCommandBuffer(mode, target, vs, ps, width, height,
                                     &secondCommand);
    }
    const bool multiBuffer = mode == FixtureMode::MultiBuffer;
    const uint64_t submitAddress = mode == FixtureMode::UnmappedCommandBuffer
        ? 0x00007FFF00000000ULL : kImageBase + kCommand;

    const bool scene = mode == FixtureMode::Scene;
    std::vector<uint8_t> image(scene ? 0x40000 : 0x20000);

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
    elf.programHeaderCount = 2;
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

    ProgramHeader dynamicHeader{};
    dynamicHeader.type = static_cast<uint32_t>(ProgramHeaderType::Dynamic);
    dynamicHeader.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read);
    dynamicHeader.virtualAddress = kDynamic;
    Store(image, sizeof(ElfHeader) + sizeof(ProgramHeader), dynamicHeader);

    const std::array<std::string, kImportCount> imports = {
        "LayraTestGnm", "Up36PTk687E", "w3BY+tAEiQY",
        "U46NwOiJpys", "SbU3dwp80lQ", "uquVH4-Du78"};
    std::string strings(1, '\0');
    std::array<uint32_t, kImportCount> nameOffsets{};
    for (size_t i = 0; i < imports.size(); ++i) {
        nameOffsets[i] = static_cast<uint32_t>(strings.size());
        strings += imports[i];
        strings.push_back('\0');
    }
    std::memcpy(image.data() + kStrings, strings.data(), strings.size());

    std::array<Elf64Sym, kImportCount + 1> symbols{};
    for (size_t i = 0; i < imports.size(); ++i) {
        symbols[i + 1].name = nameOffsets[i];
        symbols[i + 1].info = 0x12; // STB_GLOBAL | STT_FUNC
        symbols[i + 1].shndx = 0;
    }
    StoreBytes(image, kSymbols, symbols.data(), sizeof(symbols));

    const uint64_t gotEntries[kImportCount] = {
        kGot + 0 * 8, kGot + 1 * 8, kGot + 2 * 8,
        kGot + 3 * 8, kGot + 4 * 8, kGot + 5 * 8};
    for (size_t i = 0; i < kImportCount; ++i) {
        Elf64Rela relocation{};
        relocation.offset = gotEntries[i];
        relocation.info = (static_cast<uint64_t>(i + 1) << 32) | 7; // JUMP_SLOT
        relocation.addend = 0;
        Store(image, kRelocations + i * sizeof(Elf64Rela), relocation);
    }

    const ElfDynamicEntry entries[] = {
        {Loader::DT_STRTAB_TAG, kStrings},
        {Loader::DT_STRSZ_TAG, strings.size()},
        {Loader::DT_SYMTAB_TAG, kSymbols},
        {Loader::DT_SCE_SYMTABSZ_TAG, sizeof(symbols)},
        {Loader::DT_JMPREL_TAG, kRelocations},
        {Loader::DT_PLTRELSZ_TAG, sizeof(Elf64Rela) * kImportCount},
        {Loader::DT_PLTREL_TAG, 7},
        {Loader::DT_NULL_TAG, 0}};
    /**
     * Layra's loader uses DT_JMPREL for JUMP_SLOT relocations. No DT_NEEDED
     * record is emitted: these are HLE imports, and resolution is by NID.
     */
    std::memcpy(image.data() + kDynamic, entries, sizeof(entries));
    dynamicHeader.memorySize = sizeof(entries);
    Store(image, sizeof(ElfHeader) + sizeof(ProgramHeader), dynamicHeader);

    // VideoOut's 32-bit buffer attribute. Pixel format 0x80002200 is RGBA8.
    Store<uint32_t>(image, kAttribute + 0x00, 0x80002200u);
    Store<uint32_t>(image, kAttribute + 0x04, 0u);
    Store<uint32_t>(image, kAttribute + 0x0C, width);
    Store<uint32_t>(image, kAttribute + 0x10, height);
    Store<uint32_t>(image, kAttribute + 0x14, width);
    Store<uint64_t>(image, kVideoAddresses, kImageBase + kDisplayBuffer);
    Store<uint64_t>(image, kSubmitAddresses, submitAddress);
    Store<uint32_t>(image, kSubmitSizes,
                    mode == FixtureMode::InvalidSubmitSize
                        ? 0u : static_cast<uint32_t>(command.size() * 4));
    StoreBytes(image, kCommand, command.data(), command.size() * 4);
    if (computeHle) {
        const auto computeShader = Layra::GpuTests::BuildComputeShader();
        StoreBytes(image, kComputeShader, computeShader.data(),
                   computeShader.size() * 4);
        Store<uint64_t>(image, kSecondSubmitAddresses,
                        kImageBase + kSecondCommand);
        Store<uint32_t>(image, kSecondSubmitSizes,
                        static_cast<uint32_t>(secondCommand.size() * 4));
        StoreBytes(image, kSecondCommand, secondCommand.data(),
                   secondCommand.size() * 4);
    }
    if (multiBuffer) {
        Store<uint64_t>(image, kSubmitAddresses + 8,
                        kImageBase + kSecondCommand);
        Store<uint32_t>(image, kSubmitSizes + 4,
                        static_cast<uint32_t>(secondCommand.size() * 4));
        StoreBytes(image, kSecondCommand, secondCommand.data(),
                   secondCommand.size() * 4);
    }
    if (mode == FixtureMode::PreserveAfterFailure) {
        const uint32_t badCommand[] = {AgcHeader(2, 0x7E), 0u};
        StoreBytes(image, kBadCommand, badCommand, sizeof(badCommand));
        Store<uint64_t>(image, kSecondSubmitAddresses, kImageBase + kBadCommand);
        Store<uint32_t>(image, kSecondSubmitSizes, sizeof(badCommand));
    }
    const auto vertexWords = scene ? Layra::GpuTests::GuestScene::BuildVertexShader()
                                   : BuildVertexShader();
    const auto pixelWords = scene ? Layra::GpuTests::GuestScene::BuildPixelShader()
        : (computeHle ? Layra::GpuTests::BuildUniformPixelShader()
                      : BuildPixelShader());
    StoreBytes(image, kVertexShader, vertexWords.data(), vertexWords.size() * 4);
    StoreBytes(image, kPixelShader, pixelWords.data(), pixelWords.size() * 4);
    if (scene) {
        const auto vertices = Layra::GpuTests::GuestScene::BuildVertices();
        const auto instances = Layra::GpuTests::GuestScene::BuildInstances();
        const auto texture = Layra::GpuTests::GuestScene::BuildTexture();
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
        const auto buffers = Layra::GpuTests::GuestScene::BuildBufferTable(
            addresses, static_cast<uint32_t>(vertices.size()),
            static_cast<uint32_t>(instances.size()));
        const auto attributes = Layra::GpuTests::GuestScene::BuildAttributeTable();
        StoreBytes(image, kSceneBufferTable, buffers.data(), sizeof(buffers));
        StoreBytes(image, kSceneAttributeTable, attributes.data(), sizeof(attributes));
        StoreBytes(image, kSceneVertexData, vertices.data(), vertices.size() * sizeof(vertices[0]));
        StoreBytes(image, kSceneInstanceData, instances.data(), instances.size() * sizeof(instances[0]));
        StoreBytes(image, kSceneTexture, texture.data(), texture.size());
        std::memset(image.data() + kSceneDepth, 0, 128 * 128 * 4);
    }
    std::memset(image.data() + kDisplayBuffer, 0xCD, width * height * 4);

    GuestCodeBuilder code(kEntry);
    code.SubStack();

    // open(0, 0, 0)
    code.MovRdi(0);
    code.MovRsi(0);
    code.MovRdx(0);
    code.CallImport(1);
    code.StoreEax(ResultMarker(0));
    code.MovR12Rax();
    code.TestEax();
    std::vector<size_t> failPatches;
    failPatches.push_back(code.Js());

    // RegisterBuffers(handle, 0, addresses, 1, attribute)
    code.MovRdiR12();
    code.MovRsi(0);
    code.MovRdx(kImageBase + kVideoAddresses);
    code.MovRcx(1);
    code.MovR8(kImageBase + kAttribute);
    code.CallImport(2);
    code.StoreEax(ResultMarker(1));
    code.TestEax();
    failPatches.push_back(code.Jne());

    // submit(count, addresses, sizes)
    const uint64_t submitCount = mode == FixtureMode::MultiBuffer
        ? 2u : (mode == FixtureMode::InvalidSubmitCount ? 0u : 1u);
    code.MovRdi(submitCount);
    code.MovRsi(kImageBase + kSubmitAddresses);
    code.MovRdx(kImageBase + kSubmitSizes);
    code.CallImport(0);
    code.StoreEax(ResultMarker(2));

    if (mode == FixtureMode::Success || mode == FixtureMode::SmallTarget ||
        mode == FixtureMode::PreserveAfterFailure ||
        mode == FixtureMode::MultiBuffer || mode == FixtureMode::Scene ||
        mode == FixtureMode::ComputeHle) {
        code.TestEax();
        failPatches.push_back(code.Jne());
        if (mode == FixtureMode::ComputeHle) {
            code.MovRdi(1);
            code.MovRsi(kImageBase + kSecondSubmitAddresses);
            code.MovRdx(kImageBase + kSecondSubmitSizes);
            code.CallImport(0);
            code.StoreEax(ResultMarker(5));
            code.TestEax();
            failPatches.push_back(code.Jne());
        }
        code.MovRdiR12();
        code.MovRsi(0);
        code.MovRdx(0);
        code.MovRcx(0x1234);
        code.CallImport(3);
        code.StoreEax(ResultMarker(3));
        code.TestEax();
        failPatches.push_back(code.Jne());
        code.MovRdiR12();
        code.MovRsi(kImageBase + kStatus);
        code.CallImport(4);
        code.StoreEax(ResultMarker(4));
        code.TestEax();
        failPatches.push_back(code.Jne());

        if (mode == FixtureMode::MultiBuffer) {
            code.MovRdiR12();
            code.MovRsi(0);
            code.MovRdx(0);
            code.MovRcx(0x5678);
            code.CallImport(3);
            code.StoreEax(ResultMarker(7));
            code.TestEax();
            failPatches.push_back(code.Jne());
        }

        if (mode == FixtureMode::PreserveAfterFailure) {
            // A failed submission and a failed flip after a valid publication
            // must leave that publication intact.
            code.MovRdi(1);
            code.MovRsi(kImageBase + kSecondSubmitAddresses);
            code.MovRdx(kImageBase + kSecondSubmitSizes);
            code.CallImport(0);
            code.StoreEax(ResultMarker(5));
            code.TestEax();
            failPatches.push_back(code.Je());

            code.MovRdiR12();
            code.MovRsi(7);
            code.MovRdx(0);
            code.MovRcx(0x9999);
            code.CallImport(3);
            code.StoreEax(ResultMarker(6));
            code.TestEax();
            failPatches.push_back(code.Je());
        }
    } else {
        // Negative command/shader/target/fixture cases must return an error and
        // must not call SubmitFlip.
        code.TestEax();
        failPatches.push_back(code.Je());
    }

    // Expected-success/expected-failure paths both close and return cleanly.
    code.MovRdiR12();
    code.CallImport(5);
    code.XorEax();
    code.AddStack();
    code.Ret();

    const size_t failurePath = code.Offset();
    code.MovRdiR12();
    code.CallImport(5);
    code.Bytes({0xB8, 1, 0, 0, 0}); // mov eax, 1
    code.AddStack();
    code.Ret();

    for (const size_t patch : failPatches) {
        code.PatchBranch(patch, failurePath);
    }
    const auto& machineCode = code.Code();
    StoreBytes(image, kEntry, machineCode.data(), machineCode.size());
    return image;
}

void WriteFixture(const std::filesystem::path& path,
                  const std::vector<uint8_t>& bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    Require(file.is_open(), "could not create guest fixture " + path.string());
    file.write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
    Require(file.good(), "could not write guest fixture " + path.string());
}

uint32_t ReadU32(LayraRuntime& runtime, uint64_t address) {
    uint32_t value = 0;
    Require(runtime.GetVirtualMemory()->TryRead(
                address, reinterpret_cast<uint8_t*>(&value), sizeof(value)),
            "could not read guest marker at 0x" + std::to_string(address));
    return value;
}

std::filesystem::path BuildRoot() {
    auto root = std::filesystem::current_path();
    if (root.filename() == "build-audit") return root;
    if (root.parent_path().filename() == "build-audit") return root.parent_path();
    return root / "build-audit";
}

std::filesystem::path FixturePath(FixtureMode mode) {
    const auto root = BuildRoot() / "layra_graphics_e2e";
    std::filesystem::create_directories(root);
    const auto name = std::string("eboot_") + std::to_string(static_cast<int>(mode)) + ".bin";
    return root / name;
}

struct RunEvidence {
    std::shared_ptr<const Libs::VideoOut::FrameSnapshot> frame;
    Core::Gpu::GpuServiceStats stats;
    std::vector<uint8_t> targetPixels;
    uint32_t openResult = 0;
    uint32_t registerResult = 0;
    uint32_t submitResult = 0;
    uint32_t flipResult = 0;
    uint32_t statusResult = 0;
    uint32_t secondSubmitResult = 0;
    uint32_t secondFlipResult = 0;
    uint32_t sequenceFlipResult = 0;
    uint32_t commandBytes = 0;
    uint32_t width = 0;
    uint32_t height = 0;
};

RunEvidence RunFixture(LayraRuntime& runtime, FixtureMode mode,
                       const std::filesystem::path& path) {
    const auto result = runtime.RunDetailed(path.string());
    Require(result.outcome == ExecutionOutcome::GuestReturned,
            std::string("guest fixture did not return cleanly: ") +
                Core::Runtime::ExecutionOutcomeName(result.outcome) + ": " + result.diagnostic);
    const auto frame = Libs::VideoOut::VideoOutService::Instance().LatestFrame();
    RunEvidence evidence;
    evidence.frame = frame;
    evidence.stats = runtime.GetGraphicsService()->GetStats();
    evidence.openResult = ReadU32(runtime, kImageBase + ResultMarker(0));
    evidence.registerResult = ReadU32(runtime, kImageBase + ResultMarker(1));
    evidence.submitResult = ReadU32(runtime, kImageBase + ResultMarker(2));
    evidence.flipResult = ReadU32(runtime, kImageBase + ResultMarker(3));
    evidence.statusResult = ReadU32(runtime, kImageBase + ResultMarker(4));
    evidence.secondSubmitResult = ReadU32(runtime, kImageBase + ResultMarker(5));
    evidence.secondFlipResult = ReadU32(runtime, kImageBase + ResultMarker(6));
    evidence.sequenceFlipResult = ReadU32(runtime, kImageBase + ResultMarker(7));
    evidence.commandBytes = ReadU32(runtime, kImageBase + kSubmitSizes);
    if (mode == FixtureMode::MultiBuffer) {
        evidence.commandBytes += ReadU32(runtime, kImageBase + kSubmitSizes + 4);
    }
    evidence.width = FixtureWidth(mode);
    evidence.height = FixtureHeight(mode);
    evidence.targetPixels.resize(static_cast<size_t>(evidence.width) *
                                 evidence.height * 4);
    Require(runtime.GetVirtualMemory()->TryRead(kImageBase + kDisplayBuffer,
                                               evidence.targetPixels.data(),
                                               evidence.targetPixels.size()),
            "could not read the guest display target after execution");
    return evidence;
}

uint32_t Crc32(const uint8_t* data, size_t size) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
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
    const uint32_t crc = Crc32(png.data() + typeStart, data.size() + 4);
    AppendU32(png, crc);
}

void WritePng(const std::filesystem::path& path, uint32_t width, uint32_t height,
              const std::vector<uint8_t>& rgba) {
    Require(rgba.size() == static_cast<size_t>(width) * height * 4,
            "PNG source pixel count does not match its extent");
    std::vector<uint8_t> rows;
    rows.reserve(static_cast<size_t>(height) * (width * 4 + 1));
    for (uint32_t y = 0; y < height; ++y) {
        rows.push_back(0); // filter: none
        const uint8_t* row = rgba.data() + static_cast<size_t>(y) * width * 4;
        rows.insert(rows.end(), row, row + width * 4);
    }

    std::vector<uint8_t> zlib;
    zlib.push_back(0x78);
    zlib.push_back(0x01);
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
    uint32_t a = 1;
    uint32_t b = 0;
    for (const uint8_t byte : rows) {
        a = (a + byte) % 65521;
        b = (b + a) % 65521;
    }
    AppendU32(zlib, (b << 16) | a);

    std::vector<uint8_t> png = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<uint8_t> ihdr;
    ihdr.push_back(static_cast<uint8_t>(width >> 24));
    ihdr.push_back(static_cast<uint8_t>(width >> 16));
    ihdr.push_back(static_cast<uint8_t>(width >> 8));
    ihdr.push_back(static_cast<uint8_t>(width));
    ihdr.push_back(static_cast<uint8_t>(height >> 24));
    ihdr.push_back(static_cast<uint8_t>(height >> 16));
    ihdr.push_back(static_cast<uint8_t>(height >> 8));
    ihdr.push_back(static_cast<uint8_t>(height));
    ihdr.insert(ihdr.end(), {8, 6, 0, 0, 0}); // 8-bit RGBA, no interlace
    AppendChunk(png, "IHDR", ihdr);
    AppendChunk(png, "IDAT", zlib);
    AppendChunk(png, "IEND", {});

    std::filesystem::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    Require(file.is_open(), "could not create PNG " + path.string());
    file.write(reinterpret_cast<const char*>(png.data()),
               static_cast<std::streamsize>(png.size()));
    Require(file.good(), "could not write PNG " + path.string());
}

void TestPositiveAndNegative() {
    // Every acceptance case below runs with a clean validation counter; the
    // final check fails the suite if Vulkan reported any error while handling
    // guest commands.
    Core::Gpu::VulkanContext::ResetValidationErrorCount();
    auto runtime = LayraRuntime::CreateDefaultForTesting();
    const auto successPath = FixturePath(FixtureMode::Success);
    WriteFixture(successPath, MakeGraphicsElf(FixtureMode::Success));

    auto success = RunFixture(*runtime, FixtureMode::Success, successPath);
    Require(success.openResult == 1 && success.registerResult == 0 &&
                success.submitResult == 0 && success.flipResult == 0 &&
                success.statusResult == 0,
            "guest HLE return markers did not record a clean successful path");
    Require(success.stats.successfulSubmissions == 1,
            "successful guest submission counter was not incremented exactly once");
    Require(success.stats.successfulBuffers == 1,
            "successful guest submission did not record its buffer count");
    Require(success.commandBytes != 0 &&
                success.stats.successfulBytes == success.commandBytes,
            "successful guest submission did not record its submitted byte count");
    Require(success.stats.rejectedSubmissions == 0,
            "successful guest submission was also counted as rejected");
    Require(success.stats.vulkanAttempted && success.stats.vulkanAvailable,
            "Vulkan was not initialized by the guest submission");
    Require(success.frame != nullptr, "successful guest flip published no VideoOut frame");
    Require(success.frame->width == kWidth && success.frame->height == kHeight,
            "published VideoOut frame has the wrong extent");
    Require(success.frame->flipCount == 1 && success.frame->flipArg == 0x1234,
            "published VideoOut frame has the wrong flip identity");
    Require(success.frame->sourceIsBgra == false,
            "RGBA8 display buffer was published with a BGRA8 byte order");
    Require(Libs::VideoOut::VideoOutService::Instance().WaitForFrame(
                1, std::chrono::seconds(2)),
            "VideoOut WaitForFrame did not observe the published frame");

    const auto& pixels = success.frame->pixels;
    auto pixel = [&](const std::vector<uint8_t>& source, uint32_t width,
                     uint32_t x, uint32_t y) {
        return &source[(static_cast<size_t>(y) * width + x) * 4];
    };
    const uint8_t* center = pixel(pixels, kWidth, kWidth / 2, kHeight / 2);
    Require(center[0] == 191 && center[1] == 64 && center[2] == 127 && center[3] == 255,
            "captured guest frame center was not the verified shader result");
    const uint8_t* corner = pixel(pixels, kWidth, 1, 1);
    Require(corner[0] == 0 && corner[1] == 0 && corner[2] == 0 && corner[3] == 255,
            "captured guest frame corner was not the Vulkan clear color");
    Require(std::equal(pixels.begin(), pixels.end(), success.targetPixels.begin()),
            "captured VideoOut frame does not equal the guest color target");

    const auto pngPath = std::filesystem::absolute(
        BuildRoot() / "artifacts" / "guest_frame_e2e.png");
    WritePng(pngPath, success.frame->width, success.frame->height, pixels);
    std::cout << "E2E device=" << success.stats.deviceName
              << " validation=" << (success.stats.validationEnabled ? "enabled" : "disabled")
              << " center=(" << static_cast<int>(center[0]) << ','
              << static_cast<int>(center[1]) << ','
              << static_cast<int>(center[2]) << ','
              << static_cast<int>(center[3]) << ")"
              << " png=" << pngPath.string() << '\n';

    const auto firstFrame = success.frame;
    const auto firstPixels = firstFrame->pixels;

    // Re-run the same guest through the same runtime. The runtime clears the
    // prior run's VideoOut frame, resets service counters and recreates the
    // per-run target; the guest must produce a fresh frame.
    auto second = RunFixture(*runtime, FixtureMode::Success, successPath);
    Require(second.stats.successfulSubmissions == 1,
            "second launch did not reset/reinitialize the graphics service");
    Require(second.stats.rejectedSubmissions == 0 && second.stats.vulkanAvailable,
            "second launch did not retain a valid Vulkan context");
    Require(second.frame && second.frame->flipCount == 1 &&
                second.frame->flipArg == 0x1234,
            "second launch did not publish a fresh first frame");
    Require(second.frame->width == kWidth && second.frame->height == kHeight,
            "second launch published a frame with the wrong extent");
    Require(second.frame->pixels == success.frame->pixels,
            "second launch did not reproduce the guest-rendered frame");
    Require(Libs::VideoOut::VideoOutService::Instance().WaitForFrame(
                1, std::chrono::seconds(2)),
            "WaitForFrame did not observe the second launch's frame");
    Require(second.frame != firstFrame && firstFrame->flipCount == 1 &&
                firstFrame->pixels == firstPixels,
            "a published FrameSnapshot was mutated by a later launch");

    // A different target extent must recreate the service target/pipelines.
    const auto smallPath = FixturePath(FixtureMode::SmallTarget);
    WriteFixture(smallPath, MakeGraphicsElf(FixtureMode::SmallTarget));
    auto small = RunFixture(*runtime, FixtureMode::SmallTarget, smallPath);
    Require(small.stats.successfulSubmissions == 1 &&
                small.stats.vulkanAvailable,
            "small-extent launch did not render through the graphics service");
    Require(small.frame && small.frame->width == kSmallWidth &&
                small.frame->height == kSmallHeight,
            "resolution change did not publish the new frame extent");
    Require(small.frame->pixels.size() ==
                static_cast<size_t>(kSmallWidth) * kSmallHeight * 4 &&
                small.frame->pixels == small.targetPixels,
            "small-extent readback did not match the guest target");
    const uint8_t* smallCenter =
        pixel(small.frame->pixels, kSmallWidth, kSmallWidth / 2, kSmallHeight / 2);
    const uint8_t* smallCorner = pixel(small.frame->pixels, kSmallWidth, 1, 1);
    Require(smallCenter[0] == 191 && smallCenter[1] == 64 &&
                smallCenter[2] == 127 && smallCenter[3] == 255 &&
                smallCorner[0] == 0 && smallCorner[1] == 0 &&
                smallCorner[2] == 0 && smallCorner[3] == 255,
            "small-extent guest shader result was not preserved");

    // Recreate the 64x64 target again to prove the cache is extent-bound in
    // both directions.
    auto back = RunFixture(*runtime, FixtureMode::Success, successPath);
    Require(back.frame && back.frame->width == kWidth &&
                back.frame->height == kHeight &&
                back.stats.successfulSubmissions == 1,
            "returning to 64x64 did not recreate the graphics target");

    // The shared 128x128 textured/depth scene is submitted by guest code and
    // presented through the production VideoOut flip path. The expected pixels
    // match the isolated GPU acceptance scene.
    const auto scenePath = FixturePath(FixtureMode::Scene);
    WriteFixture(scenePath, MakeGraphicsElf(FixtureMode::Scene));
    auto scene = RunFixture(*runtime, FixtureMode::Scene, scenePath);
    Require(scene.stats.successfulSubmissions == 1 && scene.stats.vulkanAvailable,
            "128x128 scene did not render through the graphics service");
    Require(scene.frame != nullptr && scene.frame->width == 128 &&
                scene.frame->height == 128 && scene.frame->flipCount == 1 &&
                scene.frame->flipArg == 0x1234,
            "128x128 scene did not publish the expected VideoOut frame");
    Require(scene.frame->pixels == scene.targetPixels,
            "128x128 presented frame did not equal the guest color target");
    const uint8_t* sceneRed = pixel(scene.frame->pixels, 128, 16, 16);
    const uint8_t* sceneGreen = pixel(scene.frame->pixels, 128, 112, 16);
    const uint8_t* sceneBlend = pixel(scene.frame->pixels, 128, 48, 80);
    Require(sceneRed[0] == 255 && sceneRed[1] == 0 && sceneRed[2] == 0 &&
                sceneRed[3] == 255,
            "128x128 scene red texel was not presented");
    Require(sceneGreen[0] == 0 && sceneGreen[1] == 255 && sceneGreen[2] == 0 &&
                sceneGreen[3] == 255,
            "128x128 scene green texel was not presented");
    Require(sceneBlend[0] == 128 && sceneBlend[1] == 128 &&
                sceneBlend[2] == 128 && sceneBlend[3] == 255,
            "128x128 scene depth/blend pixel was not presented");
    const auto scenePng = std::filesystem::absolute(
        BuildRoot() / "artifacts" / "guest_scene_presented.png");
    WritePng(scenePng, 128, 128, scene.frame->pixels);
    std::cout << "PASS: 128x128 textured/depth scene through runtime/VideoOut png="
              << scenePng.string() << '\n';

    // A guest submits compute, then a second guest submission consumes the
    // compute-written buffer as its uniform buffer. This covers the complete
    // loader -> recompiler -> HLE -> service compute -> service graphics path.
    const auto computePath = FixturePath(FixtureMode::ComputeHle);
    WriteFixture(computePath, MakeGraphicsElf(FixtureMode::ComputeHle));
    auto compute = RunFixture(*runtime, FixtureMode::ComputeHle, computePath);
    Require(compute.submitResult == 0 && compute.secondSubmitResult == 0,
            "guest compute and graphics submissions did not both succeed: first=" +
                std::to_string(compute.submitResult) + " second=" +
                std::to_string(compute.secondSubmitResult) + " count=" +
                std::to_string(compute.stats.successfulSubmissions) + " error=" +
                compute.stats.lastError);
    Require(compute.stats.successfulSubmissions == 2 &&
                compute.stats.successfulBuffers == 2,
            "guest compute/graphics submissions were not both counted");
    uint32_t computeWords[4]{};
    Require(runtime->GetVirtualMemory()->TryRead(
                kImageBase + kComputeOutput,
                reinterpret_cast<uint8_t*>(computeWords),
                sizeof(computeWords)),
            "could not read the guest compute output");
    Require(computeWords[0] == 0x3E800000u && computeWords[1] == 0x3F000000u &&
                computeWords[2] == 0x3F400000u &&
                computeWords[3] == 0x3F800000u,
            "guest HLE compute output did not match the independent result");
    Require(compute.frame != nullptr && compute.frame->width == kWidth &&
                compute.frame->height == kHeight,
            "guest compute/graphics path did not publish its frame");
    const uint8_t* computeCenter = pixel(compute.frame->pixels, kWidth,
                                         kWidth / 2, kHeight / 2);
    Require(computeCenter[0] == 64 && computeCenter[1] == 127 &&
                computeCenter[2] == 191 && computeCenter[3] == 255,
            "guest graphics did not consume the compute-written uniform words");
    Require(compute.frame->pixels == compute.targetPixels,
            "guest compute/graphics frame did not equal its guest target");
    std::cout << "PASS: guest HLE compute -> graphics consumption\n";

    // Exercise the extent-mismatch branch directly inside one service run.
    // A separate runtime launch releases the target in OnRunStart, so only a
    // second submission in the same run proves EnsureTarget recreates it.
    {
        auto& service = *runtime->GetGraphicsService();
        service.OnRunStart();
        auto submitImage = [&](FixtureMode mode) {
            const auto bytes = MakeGraphicsElf(mode);
            Require(runtime->GetVirtualMemory()->TryWrite(
                        kImageBase, bytes.data(), bytes.size()),
                    "could not stage an in-run graphics fixture");
            const auto size = ReadU32(*runtime, kImageBase + kSubmitSizes);
            std::vector<Core::Gpu::GpuSubmissionRange> ranges = {
                {kImageBase + kCommand, size}};
            Core::Gpu::GpuExecutionResult result;
            std::string error;
            Require(service.Submit(ranges, result, error),
                    "in-run extent submission failed: " + error);
            Require(result.rendered, "in-run extent submission did not render");
            return result;
        };
        const auto extent64 = submitImage(FixtureMode::Success);
        Require(extent64.width == kWidth && extent64.height == kHeight,
                "in-run 64x64 submission reported the wrong extent");
        const auto extent32 = submitImage(FixtureMode::SmallTarget);
        Require(extent32.width == kSmallWidth && extent32.height == kSmallHeight,
                "in-run 32x32 submission did not recreate the target");
        const auto extent64Again = submitImage(FixtureMode::Success);
        Require(extent64Again.width == kWidth && extent64Again.height == kHeight,
                "in-run return to 64x64 did not recreate the target");
        Require(service.GetStats().successfulSubmissions == 3 &&
                    service.GetStats().successfulBuffers == 3,
                "in-run extent submissions were not all counted");

        // Two callers must serialize cleanly through the service mutex. Both
        // submissions use the staged 64x64 fixture and must each be counted.
        const auto concurrentSize = ReadU32(*runtime, kImageBase + kSubmitSizes);
        std::array<Core::Gpu::GpuExecutionResult, 2> concurrentResults;
        std::array<std::string, 2> concurrentErrors;
        std::array<bool, 2> concurrentSuccess{};
        std::atomic<int> ready{0};
        std::atomic_bool go{false};
        auto submitConcurrent = [&](size_t index) {
            ready.fetch_add(1, std::memory_order_acq_rel);
            while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
            std::vector<Core::Gpu::GpuSubmissionRange> concurrentRanges = {
                {kImageBase + kCommand, concurrentSize}};
            concurrentSuccess[index] = service.Submit(
                concurrentRanges, concurrentResults[index], concurrentErrors[index]);
        };
        std::thread firstThread(submitConcurrent, 0);
        std::thread secondThread(submitConcurrent, 1);
        while (ready.load(std::memory_order_acquire) != 2) std::this_thread::yield();
        go.store(true, std::memory_order_release);
        firstThread.join();
        secondThread.join();
        Require(concurrentSuccess[0] && concurrentSuccess[1],
                "concurrent graphics submissions did not both succeed: " +
                    concurrentErrors[0] + " / " + concurrentErrors[1]);
        Require(concurrentResults[0].rendered && concurrentResults[1].rendered,
                "concurrent graphics submissions did not both render");
        Require(service.GetStats().successfulSubmissions == 5 &&
                    service.GetStats().successfulBuffers == 5,
                "concurrent graphics submissions were not serialized and counted");

        service.OnRunEnd();
    }

    // Two submitted buffers combine into one register/draw state, and two
    // flips advance the published frame sequence.
    const auto multiPath = FixturePath(FixtureMode::MultiBuffer);
    WriteFixture(multiPath, MakeGraphicsElf(FixtureMode::MultiBuffer));
    auto multi = RunFixture(*runtime, FixtureMode::MultiBuffer, multiPath);
    Require(multi.stats.successfulSubmissions == 1 &&
                multi.stats.successfulBuffers == 2 &&
                multi.commandBytes != 0 &&
                multi.stats.successfulBytes == multi.commandBytes,
            "multi-buffer submission did not record both buffers and bytes");
    Require(multi.secondFlipResult == 0 && multi.sequenceFlipResult == 0,
            "multi-buffer guest flip sequence failed");
    Require(multi.frame && multi.frame->flipCount == 2 &&
                multi.frame->flipArg == 0x5678,
            "multi-buffer guest did not advance to the second published frame");
    Require(multi.frame->pixels == multi.targetPixels,
            "multi-buffer published frame no longer matched the guest target");

    // One run publishes a valid frame, then attempts a malformed submission and
    // an invalid display-buffer flip. Both must fail without replacing it.
    const auto preservePath = FixturePath(FixtureMode::PreserveAfterFailure);
    WriteFixture(preservePath, MakeGraphicsElf(FixtureMode::PreserveAfterFailure));
    auto preserve = RunFixture(*runtime, FixtureMode::PreserveAfterFailure, preservePath);
    Require(preserve.openResult == 1 && preserve.registerResult == 0 &&
                preserve.submitResult == 0 && preserve.flipResult == 0 &&
                preserve.statusResult == 0,
            "preservation fixture did not complete its valid publication path");
    Require(preserve.secondSubmitResult != 0 && preserve.secondFlipResult != 0,
            "preservation fixture unexpectedly accepted a failed operation");
    Require(preserve.stats.successfulSubmissions == 1 &&
                preserve.stats.rejectedSubmissions >= 1,
            "preservation fixture counters did not isolate the failed submission");
    Require(preserve.frame && preserve.frame->flipCount == 1 &&
                preserve.frame->flipArg == 0x1234,
            "failed submission/flip replaced the valid frame from the same run");
    Require(preserve.frame->pixels == preserve.targetPixels,
            "preserved frame no longer matched the guest target");

    const std::array<FixtureMode, 2> hleArgumentModes = {
        FixtureMode::InvalidSubmitCount, FixtureMode::InvalidSubmitSize};
    for (const auto mode : hleArgumentModes) {
        const auto path = FixturePath(mode);
        WriteFixture(path, MakeGraphicsElf(mode));
        auto evidence = RunFixture(*runtime, mode, path);
        Require(evidence.submitResult != 0,
                "HLE argument rejection returned success");
        Require(evidence.stats.successfulSubmissions == 0 &&
                    evidence.stats.rejectedSubmissions == 0,
                "HLE argument rejection reached the graphics service");
        Require(evidence.frame == nullptr,
                "HLE argument rejection published a frame");
    }

    const std::array<FixtureMode, 6> negativeModes = {
        FixtureMode::InvalidCommand, FixtureMode::InvalidPredicatedCommand,
        FixtureMode::TruncatedCommand, FixtureMode::InvalidShaderAddress,
        FixtureMode::InvalidTargetAddress, FixtureMode::UnmappedCommandBuffer};
    for (const auto mode : negativeModes) {
        const auto path = FixturePath(mode);
        WriteFixture(path, MakeGraphicsElf(mode));
        auto evidence = RunFixture(*runtime, mode, path);
        Require(evidence.submitResult != 0,
                "invalid graphics submission returned success");
        Require(evidence.stats.successfulSubmissions == 0,
                "invalid graphics submission incremented the success counter");
        Require(evidence.stats.rejectedSubmissions >= 1,
                "invalid graphics submission was not counted as rejected");
        Require(evidence.flipResult == 0,
                "guest submitted a flip after the failed graphics submission");
        Require(evidence.frame == nullptr,
                "a new run retained or published a stale frame");
    }

#ifdef LAYRA_ENABLE_TEST_FAILURES
    // Isolate the fatal-service transition in its own run: a deterministic
    // queue-unsafe readback failure must fault the service, count as rejected,
    // publish nothing, and reject the next submission.
    {
        auto& service = *runtime->GetGraphicsService();
        service.OnRunStart();
        const auto bytes = MakeGraphicsElf(FixtureMode::Success);
        Require(runtime->GetVirtualMemory()->TryWrite(
                    kImageBase, bytes.data(), bytes.size()),
                "could not stage the fatal-service fixture");
        const auto size = ReadU32(*runtime, kImageBase + kSubmitSizes);
        std::vector<Core::Gpu::GpuSubmissionRange> faultedRanges = {
            {kImageBase + kCommand, size}};
        Core::Gpu::GpuExecutionResult validResult;
        std::string validError;
        Require(service.Submit(faultedRanges, validResult, validError),
                "fatal-service pre-fault submission failed: " + validError);
        Require(service.GetStats().successfulSubmissions == 1,
                "fatal-service pre-fault submission was not counted");
        const auto frameBeforeFault =
            Libs::VideoOut::VideoOutService::Instance().LatestFrame();
        Core::Gpu::OffscreenTarget::SetTestFailure({
            Core::Gpu::ReadbackStatus::DeviceLost, true,
            "injected queue-unsafe readback failure"});
        Core::Gpu::GpuExecutionResult faultedResult;
        std::string faultedError;
        Require(!service.Submit(faultedRanges, faultedResult, faultedError),
                "injected queue-unsafe readback failure was accepted");
        Core::Gpu::OffscreenTarget::ClearTestFailure();
        Require(faultedResult.queueUnsafe && faultedResult.deviceLost &&
                    !faultedResult.rendered,
                "queue-unsafe failure was not surfaced as a fatal device loss");
        const auto faultedStats = service.GetStats();
        Require(faultedStats.faulted && faultedStats.successfulSubmissions == 1 &&
                    faultedStats.rejectedSubmissions == 1,
                "queue-unsafe failure did not fault the service or change counters");
        Require(Libs::VideoOut::VideoOutService::Instance().LatestFrame() == frameBeforeFault,
                "queue-unsafe failure replaced the last published frame");

        Core::Gpu::GpuExecutionResult afterFaultResult;
        std::string afterFaultError;
        Require(!service.Submit(faultedRanges, afterFaultResult, afterFaultError),
                "faulted graphics service accepted another submission");
        Require(afterFaultError.find("faulted") != std::string::npos,
                "faulted service rejection did not identify the fault state");
        Require(service.GetStats().successfulSubmissions == 1 &&
                    service.GetStats().rejectedSubmissions == 2,
                "faulted service changed success counters after rejection");
        service.OnRunEnd();
        service.Shutdown();
    }
#endif

    // A pre-set cancellation must not initialize Vulkan or touch a target.
    auto cancelledRuntime = LayraRuntime::CreateDefaultForTesting();
    auto& service = *cancelledRuntime->GetGraphicsService();
    service.OnRunStart();
    service.CancelPending();
    std::vector<Core::Gpu::GpuSubmissionRange> ranges = {
        {kImageBase + kCommand, 4}};
    Core::Gpu::GpuExecutionResult cancelledResult;
    std::string cancelError;
    Require(!service.Submit(ranges, cancelledResult, cancelError),
            "pre-cancelled graphics submission was accepted");
    Require(cancelledResult.cancelled && !cancelledResult.rendered,
            "cancelled graphics submission reported rendered output");
    Require(service.GetStats().successfulSubmissions == 0,
            "cancelled graphics submission incremented the success counter");
    service.OnRunEnd();
    service.Shutdown();

    // Shutdown is idempotent and must release the Vulkan device cleanly.
    runtime->GetGraphicsService()->Shutdown();
    runtime->GetGraphicsService()->Shutdown();
    runtime.reset();
    Libs::VideoOut::VideoOutService::Instance().Reset();
    Require(Core::Gpu::VulkanContext::ValidationErrorCount() == 0,
            "Vulkan reported " +
                std::to_string(Core::Gpu::VulkanContext::ValidationErrorCount()) +
                " validation error(s) during the acceptance cases");
}

} // namespace

int main() {
    try {
        TestPositiveAndNegative();
        std::cout << "PASS: loader/recompiler/HLE/AGC/GFX10/Vulkan/VideoOut E2E\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: graphics E2E: " << error.what() << '\n';
        return 1;
    }
}
