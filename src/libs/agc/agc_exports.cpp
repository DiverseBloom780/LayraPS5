// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Minimal libSceAgc / libSceAgcDriver HLE surface. ABI facts (NIDs, register
// order, structure offsets, result codes) were cross-checked against the local
// SharpEmu reference snapshot and KytyPS5 reference; the implementation is
// Layra's own. No GPU work is executed: init/create calls return fake handles,
// queries write plausible defaults, and submission calls are counted no-ops.

#include "agc_exports.h"
#include "../../core/loader/program_header.h"
#include "../../hle/cpu_context.h"
#include "../../hle/orbis_result.h"
#include "../../logging/log.h"

#include <cstdint>
#include <cstring>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_set>

namespace Layra::Libs::Agc {
namespace {

using HLE::CpuContext;
using HLE::CpuRegister;
using HLE::OrbisGen2Result;

constexpr int32_t kOk = 0;
constexpr int32_t kInvalidArgument =
    static_cast<int32_t>(OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
constexpr int32_t kMemoryFault =
    static_cast<int32_t>(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);

// Fake register-defaults blob mapped lazily in guest space. The public and
// internal query shapes get separate zeroed halves. These are placeholders,
// not real register tables.
constexpr uint64_t kDefaultsBase = 0x00006FFE00000000ULL;
constexpr uint64_t kDefaultsSize = 0x4000;
constexpr uint64_t kPublicDefaultsOffset = 0x0000;
constexpr uint64_t kInternalDefaultsOffset = 0x1000;

constexpr uint32_t kMinRegisterDefaultsVersion = 7;
constexpr uint32_t kMaxRegisterDefaultsVersion = 13;

constexpr uint64_t kShaderTypeOffset = 0x5A;
constexpr uint64_t kShaderNumShRegistersOffset = 0x5C;
constexpr uint64_t kFusedShaderImageAlignment = 4;
constexpr uint8_t kGsFrontShaderType = 4;
constexpr uint8_t kHsFrontShaderType = 5;
constexpr uint8_t kGsBackShaderType = 6;
constexpr uint8_t kHsBackShaderType = 7;

constexpr uint32_t kSpiPsInputCntl0 = 0x191;
constexpr uint32_t kInterpolantRegisterCount = 32;
constexpr uint32_t kInterpolantRegisterPairSize = 8;

constexpr uint32_t kFirstOwnerHandle = 2;
constexpr uint32_t kFirstResourceHandle = 1;

struct State {
    std::mutex mutex;
    std::mutex blobMutex;
    uint32_t nextOwnerHandle = kFirstOwnerHandle;
    uint32_t nextResourceHandle = kFirstResourceHandle;
    AgcExports::Stats stats{};
    std::unordered_set<std::string> loggedFirst;
};

State& GetState() {
    static State state;
    return state;
}

template <typename Mutator>
bool UpdateState(Mutator&& mutator) {
    State& state = GetState();
    std::lock_guard<std::mutex> lock(state.mutex);
    return mutator(state);
}

std::string Hex(uint64_t value) {
    std::ostringstream out;
    out << "0x" << std::hex << value;
    return out.str();
}

bool IsSupportedDefaultsVersion(uint64_t version) {
    return version >= kMinRegisterDefaultsVersion && version <= kMaxRegisterDefaultsVersion;
}

bool EnsureDefaultsBlob(CpuContext& ctx) {
    State& state = GetState();
    std::lock_guard<std::mutex> lock(state.blobMutex);
    uint8_t probe = 0;
    if (ctx.Memory().TryRead(kDefaultsBase, &probe, 1)) return true;
    try {
        ctx.Memory().Map(kDefaultsBase, kDefaultsSize, 0, nullptr, 0,
            Core::Loader::ProgramHeaderFlags::Read | Core::Loader::ProgramHeaderFlags::Write);
    } catch (...) {
        return false;
    }
    return true;
}

struct PacketFields {
    uint64_t commandAddress = 0;
    uint32_t dwordCount = 0;
    uint8_t flags = 0;
    bool commandAddressValid = false;
    bool dwordCountValid = false;
    bool flagsValid = false;
};

PacketFields ReadPacket(CpuContext& ctx, uint64_t packetAddress) {
    PacketFields packet;
    if (packetAddress == 0) return packet;
    packet.commandAddressValid = ctx.TryReadUInt64(packetAddress, packet.commandAddress);
    packet.dwordCountValid = ctx.TryReadUInt32(packetAddress + 8, packet.dwordCount);
    packet.flagsValid = ctx.TryReadByte(packetAddress + 0x0C, packet.flags);
    return packet;
}

std::string PacketText(uint64_t packetAddress, const PacketFields& packet) {
    std::ostringstream out;
    out << "packet=" << Hex(packetAddress) << " addr=" << Hex(packet.commandAddress)
        << " dwords=" << packet.dwordCount << " flags=" << Hex(packet.flags);
    return out.str();
}

// ---------------------------------------------------------------------------
// Init, query and create shapes.
// ---------------------------------------------------------------------------

int AgcInit(CpuContext& ctx) {
    const uint64_t stateAddress = ctx[CpuRegister::Rdi];
    const uint64_t version = ctx[CpuRegister::Rsi];
    const bool first = UpdateState([](State& state) {
        ++state.stats.initCalls;
        return state.loggedFirst.insert("sceAgcInit").second;
    });
    if (first) {
        LOG_INFO("AGC", "sceAgcInit hit: state=" + Hex(stateAddress) +
            " version=" + std::to_string(version));
    }
    if (stateAddress == 0 || !IsSupportedDefaultsVersion(version)) {
        ctx.SetReturn(kInvalidArgument);
        return kInvalidArgument;
    }
    if (!ctx.TryWriteUInt32(stateAddress, static_cast<uint32_t>(version)) ||
        !ctx.TryWriteUInt32(stateAddress + 4, 0)) {
        ctx.SetReturn(kMemoryFault);
        return kMemoryFault;
    }
    ctx.SetReturn(kOk);
    return kOk;
}

int GetRegisterDefaults(CpuContext& ctx, const char* exportName, bool internalDefaults) {
    const uint64_t version = ctx[CpuRegister::Rdi];
    const bool first = UpdateState([&](State& state) {
        ++state.stats.defaultsQueries;
        return state.loggedFirst.insert(exportName).second;
    });
    uint64_t address = 0;
    if (IsSupportedDefaultsVersion(version) && EnsureDefaultsBlob(ctx)) {
        address = kDefaultsBase + (internalDefaults ? kInternalDefaultsOffset : kPublicDefaultsOffset);
    }
    if (first) {
        LOG_INFO("AGC", std::string(exportName) + " hit: version=" + std::to_string(version) +
            " -> " + Hex(address) + " (zeroed placeholder chunk)");
    }
    ctx.SetReg(CpuRegister::Rax, address);
    return kOk;
}

int GetRegisterDefaults2(CpuContext& ctx) {
    return GetRegisterDefaults(ctx, "sceAgcGetRegisterDefaults2", false);
}

int GetRegisterDefaults2Internal(CpuContext& ctx) {
    return GetRegisterDefaults(ctx, "sceAgcGetRegisterDefaults2Internal", true);
}

int GetIsTrinityMode(CpuContext& ctx) {
    const uint64_t outputAddress = ctx[CpuRegister::Rdi];
    const bool first = UpdateState([](State& state) {
        ++state.stats.defaultsQueries;
        return state.loggedFirst.insert("sceAgcGetIsTrinityMode").second;
    });
    if (first) {
        LOG_INFO("AGC", "sceAgcGetIsTrinityMode hit: output=" + Hex(outputAddress));
    }
    const uint8_t trinityMode = 0; // Base PS5 is not Trinity.
    const bool written = outputAddress != 0 &&
        ctx.Memory().TryWrite(outputAddress, &trinityMode, sizeof(trinityMode));
    const int32_t result = written ? kOk : kMemoryFault;
    ctx.SetReturn(result);
    return result;
}

int CreateShader(CpuContext& ctx) {
    const uint64_t destinationAddress = ctx[CpuRegister::Rdi];
    const uint64_t headerAddress = ctx[CpuRegister::Rsi];
    const uint64_t codeAddress = ctx[CpuRegister::Rdx];
    const bool first = UpdateState([](State& state) {
        ++state.stats.createShaders;
        return state.loggedFirst.insert("sceAgcCreateShader").second;
    });
    if (first) {
        LOG_INFO("AGC", "sceAgcCreateShader hit: dst=" + Hex(destinationAddress) +
            " header=" + Hex(headerAddress) + " code=" + Hex(codeAddress));
    }
    if (headerAddress == 0 || codeAddress == 0) {
        // An empty shader cannot be a valid shader object.
        ctx.SetReturn(kInvalidArgument);
        return kInvalidArgument;
    }
    if (destinationAddress != 0) {
        // Fake shader handle: the caller's header pointer, as the reference
        // log shows. Header pointer relocation and shader program register
        // patching are intentionally not performed here.
        if (!ctx.TryWriteUInt64(destinationAddress, headerAddress)) {
            ctx.SetReturn(kMemoryFault);
            return kMemoryFault;
        }
    }
    ctx.SetReturn(kOk);
    return kOk;
}

int GetFusedShaderSize(CpuContext& ctx) {
    const uint64_t destinationAddress = ctx[CpuRegister::Rdi];
    const uint64_t frontAddress = ctx[CpuRegister::Rsi];
    const uint64_t backAddress = ctx[CpuRegister::Rdx];
    const bool first = UpdateState([](State& state) {
        ++state.stats.defaultsQueries;
        return state.loggedFirst.insert("sceAgcGetFusedShaderSize").second;
    });
    if (first) {
        LOG_INFO("AGC", "sceAgcGetFusedShaderSize hit: dst=" + Hex(destinationAddress) +
            " front=" + Hex(frontAddress) + " back=" + Hex(backAddress));
    }
    if (destinationAddress == 0 || frontAddress == 0 || backAddress == 0) {
        ctx.SetReturn(kInvalidArgument);
        return kInvalidArgument;
    }
    uint8_t frontType = 0, backType = 0, registerCount = 0;
    if (!ctx.TryReadByte(frontAddress + kShaderTypeOffset, frontType) ||
        !ctx.TryReadByte(backAddress + kShaderTypeOffset, backType) ||
        !ctx.TryReadByte(backAddress + kShaderNumShRegistersOffset, registerCount)) {
        ctx.SetReturn(kMemoryFault);
        return kMemoryFault;
    }
    const bool fusedHalfPair =
        (frontType == kGsFrontShaderType && backType == kGsBackShaderType) ||
        (frontType == kHsFrontShaderType && backType == kHsBackShaderType);
    if (!fusedHalfPair) {
        ctx.SetReturn(kInvalidArgument);
        return kInvalidArgument;
    }
    const uint64_t imageSize = static_cast<uint64_t>(registerCount) * 8ULL;
    if (!ctx.TryWriteUInt64(destinationAddress, imageSize) ||
        !ctx.TryWriteUInt64(destinationAddress + 8, kFusedShaderImageAlignment)) {
        ctx.SetReturn(kMemoryFault);
        return kMemoryFault;
    }
    ctx.SetReturn(kOk);
    return kOk;
}

int CreatePrimState(CpuContext& ctx) {
    const uint64_t cxRegistersAddress = ctx[CpuRegister::Rdi];
    const uint64_t ucRegistersAddress = ctx[CpuRegister::Rsi];
    const uint64_t hullShaderAddress = ctx[CpuRegister::Rdx];
    const uint64_t geometryShaderAddress = ctx[CpuRegister::Rcx];
    const uint64_t primitiveType = ctx[CpuRegister::R8];
    const bool first = UpdateState([](State& state) {
        ++state.stats.createPrimStates;
        return state.loggedFirst.insert("sceAgcCreatePrimState").second;
    });
    if (first) {
        LOG_INFO("AGC", "sceAgcCreatePrimState hit: cx=" + Hex(cxRegistersAddress) +
            " uc=" + Hex(ucRegistersAddress) + " hull=" + Hex(hullShaderAddress) +
            " gs=" + Hex(geometryShaderAddress) + " primType=" + std::to_string(primitiveType));
    }
    // Simplified create shape: accept a valid geometry shader and return
    // success. The CX/UC register tables are not generated yet (deferred
    // detail); draws are counted no-ops, so no guest state depends on them.
    if (cxRegistersAddress == 0 && ucRegistersAddress == 0) {
        ctx.SetReturn(kOk);
        return kOk;
    }
    if (geometryShaderAddress == 0) {
        ctx.SetReturn(kInvalidArgument);
        return kInvalidArgument;
    }
    ctx.SetReturn(kOk);
    return kOk;
}

int CreateInterpolantMapping2(CpuContext& ctx) {
    const uint64_t registersAddress = ctx[CpuRegister::Rdi];
    const uint64_t geometryShaderAddress = ctx[CpuRegister::Rsi];
    const uint64_t pixelShaderAddress = ctx[CpuRegister::Rdx];
    const bool first = UpdateState([](State& state) {
        ++state.stats.interpolantMappings;
        return state.loggedFirst.insert("sceAgcCreateInterpolantMapping2").second;
    });
    if (first) {
        LOG_INFO("AGC", "sceAgcCreateInterpolantMapping2 hit: regs=" + Hex(registersAddress) +
            " gs=" + Hex(geometryShaderAddress) + " ps=" + Hex(pixelShaderAddress));
    }
    if (registersAddress == 0) {
        ctx.SetReturn(kInvalidArgument);
        return kInvalidArgument;
    }
    // Identity interpolant table used by the reference implementation before
    // any pixel-shader input remapping. Per-slot remapping is deferred.
    uint8_t table[kInterpolantRegisterCount * kInterpolantRegisterPairSize]{};
    for (uint32_t index = 0; index < kInterpolantRegisterCount; ++index) {
        const uint32_t registerId = kSpiPsInputCntl0 + index;
        const uint32_t value = index;
        std::memcpy(table + index * kInterpolantRegisterPairSize, &registerId, sizeof(registerId));
        std::memcpy(table + index * kInterpolantRegisterPairSize + 4, &value, sizeof(value));
    }
    if (!ctx.Memory().TryWrite(registersAddress, table, sizeof(table))) {
        ctx.SetReturn(kMemoryFault);
        return kMemoryFault;
    }
    ctx.SetReturn(kOk);
    return kOk;
}

// ---------------------------------------------------------------------------
// Driver context registration (fake handles).
// ---------------------------------------------------------------------------

int DriverRegisterOwner(CpuContext& ctx) {
    const uint64_t outputAddress = ctx[CpuRegister::Rdi];
    const uint64_t nameAddress = ctx[CpuRegister::Rsi];
    std::string ownerName;
    const bool hasName = nameAddress != 0 &&
        ctx.TryReadNullTerminatedUtf8(nameAddress, 128, ownerName);
    if (outputAddress == 0) {
        ctx.SetReturn(kInvalidArgument);
        return kInvalidArgument;
    }
    uint32_t handle = 0;
    const bool first = UpdateState([&](State& state) {
        ++state.stats.owners;
        handle = state.nextOwnerHandle++;
        return state.loggedFirst.insert("sceAgcDriverRegisterOwner").second;
    });
    if (first) {
        LOG_INFO("AGC", "sceAgcDriverRegisterOwner hit: out=" + Hex(outputAddress) +
            " name=" + (hasName ? "'" + ownerName + "'" : std::string("?")) +
            " -> handle=" + std::to_string(handle));
    }
    if (!ctx.TryWriteUInt32(outputAddress, handle)) {
        ctx.SetReturn(kMemoryFault);
        return kMemoryFault;
    }
    ctx.SetReturn(kOk);
    return kOk;
}

int DriverRegisterResource(CpuContext& ctx) {
    const uint64_t outputAddress = ctx[CpuRegister::Rdi];
    const uint64_t ownerHandle = ctx[CpuRegister::Rsi];
    const uint64_t memoryAddress = ctx[CpuRegister::Rdx];
    const uint64_t sizeBytes = ctx[CpuRegister::Rcx];
    const uint64_t nameAddress = ctx[CpuRegister::R8];
    const uint64_t resourceType = ctx[CpuRegister::R9];
    std::string resourceName;
    const bool hasName = nameAddress != 0 &&
        ctx.TryReadNullTerminatedUtf8(nameAddress, 128, resourceName);
    uint32_t handle = 0;
    const bool first = UpdateState([&](State& state) {
        ++state.stats.resources;
        handle = state.nextResourceHandle++;
        return state.loggedFirst.insert("sceAgcDriverRegisterResource").second;
    });
    if (first) {
        LOG_INFO("AGC", "sceAgcDriverRegisterResource hit: out=" + Hex(outputAddress) +
            " owner=" + std::to_string(ownerHandle) + " memory=" + Hex(memoryAddress) +
            " size=" + Hex(sizeBytes) +
            " name=" + (hasName ? "'" + resourceName + "'" : std::string("?")) +
            " type=" + Hex(resourceType) + " -> handle=" + std::to_string(handle));
    }
    if (outputAddress != 0 && !ctx.TryWriteUInt32(outputAddress, handle)) {
        ctx.SetReturn(kMemoryFault);
        return kMemoryFault;
    }
    ctx.SetReturn(kOk);
    return kOk;
}

int DriverInitResourceRegistration(CpuContext& ctx) {
    // SharpEmu AgcExports.DriverResources.cs: validate the registration memory
    // range and owner capacity, reset resource state and return OK. Layra's
    // driver state holds no resource table yet, so this records the first hit
    // and returns success without writing guest memory.
    const uint64_t memoryAddress = ctx[CpuRegister::Rdi];
    const uint64_t memorySize = ctx[CpuRegister::Rsi];
    const uint64_t ownerCount = ctx[CpuRegister::Rdx];
    if (memoryAddress == 0 || memorySize == 0 || ownerCount == 0 ||
        ownerCount > 0xFFFFFFFFULL) {
        ctx.SetReturn(kInvalidArgument);
        return kInvalidArgument;
    }
    const bool first = UpdateState([](State& state) {
        return state.loggedFirst.insert("sceAgcDriverInitResourceRegistration").second;
    });
    if (first) {
        LOG_INFO("AGC", "sceAgcDriverInitResourceRegistration hit: memory=" +
            Hex(memoryAddress) + " bytes=" + Hex(memorySize) +
            " owners=" + std::to_string(ownerCount) + " -> 0");
    }
    ctx.SetReturn(kOk);
    return kOk;
}

// ---------------------------------------------------------------------------
// Submission shapes: counted no-ops returning 0.
// ---------------------------------------------------------------------------

int DriverSubmitDcb(CpuContext& ctx) {
    const uint64_t packetAddress = ctx[CpuRegister::Rdi];
    const PacketFields packet = ReadPacket(ctx, packetAddress);
    const bool first = UpdateState([](State& state) {
        ++state.stats.submissions;
        return state.loggedFirst.insert("sceAgcDriverSubmitDcb").second;
    });
    if (first) {
        LOG_INFO("AGC", "sceAgcDriverSubmitDcb (counted no-op): " + PacketText(packetAddress, packet) +
            " addrValid=" + std::to_string(packet.commandAddressValid) +
            " dwordsValid=" + std::to_string(packet.dwordCountValid));
    }
    ctx.SetReturn(kOk);
    return kOk;
}

int DriverAgrSubmitDcb(CpuContext& ctx) {
    const uint64_t packetAddress = ctx[CpuRegister::Rdi];
    const PacketFields packet = ReadPacket(ctx, packetAddress);
    const bool first = UpdateState([](State& state) {
        ++state.stats.submissions;
        return state.loggedFirst.insert("sceAgcDriverAgrSubmitDcb").second;
    });
    if (first) {
        LOG_INFO("AGC", "sceAgcDriverAgrSubmitDcb (counted no-op): " +
            PacketText(packetAddress, packet));
    }
    ctx.SetReturn(kOk);
    return kOk;
}

int DriverSubmitAcb(CpuContext& ctx) {
    const uint64_t queue = ctx[CpuRegister::Rdi];
    const uint64_t packetAddress = ctx[CpuRegister::Rsi];
    const PacketFields packet = ReadPacket(ctx, packetAddress);
    const bool first = UpdateState([](State& state) {
        ++state.stats.submissions;
        return state.loggedFirst.insert("sceAgcDriverSubmitAcb").second;
    });
    if (first) {
        LOG_INFO("AGC", "sceAgcDriverSubmitAcb (counted no-op): queue=" + Hex(queue) + " " +
            PacketText(packetAddress, packet));
    }
    ctx.SetReturn(kOk);
    return kOk;
}

int DcbDrawIndexAuto(CpuContext& ctx) {
    const uint64_t commandBuffer = ctx[CpuRegister::Rdi];
    const uint64_t indexCount = ctx[CpuRegister::Rsi];
    const uint64_t modifier = ctx[CpuRegister::Rdx];
    const bool first = UpdateState([](State& state) {
        ++state.stats.draws;
        return state.loggedFirst.insert("sceAgcDcbDrawIndexAuto").second;
    });
    if (first) {
        LOG_INFO("AGC", "sceAgcDcbDrawIndexAuto (counted no-op): buf=" + Hex(commandBuffer) +
            " indexCount=" + std::to_string(indexCount) + " modifier=" + Hex(modifier));
    }
    ctx.SetReturn(kOk);
    return kOk;
}

int DcbDrawIndexOffset(CpuContext& ctx) {
    const uint64_t commandBuffer = ctx[CpuRegister::Rdi];
    const uint64_t indexOffset = ctx[CpuRegister::Rsi];
    const uint64_t indexCount = ctx[CpuRegister::Rdx];
    const uint64_t modifier = ctx[CpuRegister::Rcx];
    const bool first = UpdateState([](State& state) {
        ++state.stats.draws;
        return state.loggedFirst.insert("sceAgcDcbDrawIndexOffset").second;
    });
    if (first) {
        LOG_INFO("AGC", "sceAgcDcbDrawIndexOffset (counted no-op): buf=" + Hex(commandBuffer) +
            " indexOffset=" + std::to_string(indexOffset) +
            " indexCount=" + std::to_string(indexCount) + " modifier=" + Hex(modifier));
    }
    ctx.SetReturn(kOk);
    return kOk;
}

int DcbDrawIndirect(CpuContext& ctx) {
    const uint64_t commandBuffer = ctx[CpuRegister::Rdi];
    const uint64_t dataOffset = ctx[CpuRegister::Rsi];
    const uint64_t modifier = ctx[CpuRegister::Rdx];
    const bool first = UpdateState([](State& state) {
        ++state.stats.draws;
        return state.loggedFirst.insert("sceAgcDcbDrawIndirect").second;
    });
    if (first) {
        LOG_INFO("AGC", "sceAgcDcbDrawIndirect (counted no-op): buf=" + Hex(commandBuffer) +
            " dataOffset=" + std::to_string(dataOffset) + " modifier=" + Hex(modifier));
    }
    ctx.SetReturn(kOk);
    return kOk;
}

int DcbDrawIndexIndirect(CpuContext& ctx) {
    const uint64_t commandBuffer = ctx[CpuRegister::Rdi];
    const uint64_t dataOffset = ctx[CpuRegister::Rsi];
    const uint64_t modifier = ctx[CpuRegister::Rdx];
    const bool first = UpdateState([](State& state) {
        ++state.stats.draws;
        return state.loggedFirst.insert("sceAgcDcbDrawIndexIndirect").second;
    });
    if (first) {
        LOG_INFO("AGC", "sceAgcDcbDrawIndexIndirect (counted no-op): buf=" + Hex(commandBuffer) +
            " dataOffset=" + std::to_string(dataOffset) + " modifier=" + Hex(modifier));
    }
    ctx.SetReturn(kOk);
    return kOk;
}

int CbDispatch(CpuContext& ctx) {
    const uint64_t commandBuffer = ctx[CpuRegister::Rdi];
    const uint64_t groupX = ctx[CpuRegister::Rsi];
    const uint64_t groupY = ctx[CpuRegister::Rdx];
    const uint64_t groupZ = ctx[CpuRegister::Rcx];
    const uint64_t modifier = ctx[CpuRegister::R8];
    const bool first = UpdateState([](State& state) {
        ++state.stats.dispatches;
        return state.loggedFirst.insert("sceAgcCbDispatch").second;
    });
    if (first) {
        LOG_INFO("AGC", "sceAgcCbDispatch (counted no-op): buf=" + Hex(commandBuffer) +
            " groups=" + std::to_string(groupX) + "x" + std::to_string(groupY) +
            "x" + std::to_string(groupZ) + " modifier=" + Hex(modifier));
    }
    ctx.SetReturn(kOk);
    return kOk;
}

int DcbDispatchIndirect(CpuContext& ctx) {
    const uint64_t commandBuffer = ctx[CpuRegister::Rdi];
    const uint64_t dataOffset = ctx[CpuRegister::Rsi];
    const uint64_t flags = ctx[CpuRegister::Rdx];
    const bool first = UpdateState([](State& state) {
        ++state.stats.dispatches;
        return state.loggedFirst.insert("sceAgcDcbDispatchIndirect").second;
    });
    if (first) {
        LOG_INFO("AGC", "sceAgcDcbDispatchIndirect (counted no-op): buf=" + Hex(commandBuffer) +
            " dataOffset=" + std::to_string(dataOffset) + " flags=" + Hex(flags));
    }
    ctx.SetReturn(kOk);
    return kOk;
}

int AcbDispatchIndirect(CpuContext& ctx) {
    const uint64_t commandBuffer = ctx[CpuRegister::Rdi];
    const uint64_t indirectArguments = ctx[CpuRegister::Rsi];
    const uint64_t modifier = ctx[CpuRegister::Rdx];
    const bool first = UpdateState([](State& state) {
        ++state.stats.dispatches;
        return state.loggedFirst.insert("sceAgcAcbDispatchIndirect").second;
    });
    if (first) {
        LOG_INFO("AGC", "sceAgcAcbDispatchIndirect (counted no-op): buf=" + Hex(commandBuffer) +
            " args=" + Hex(indirectArguments) + " modifier=" + Hex(modifier));
    }
    ctx.SetReturn(kOk);
    return kOk;
}

int DcbSetFlip(CpuContext& ctx) {
    const uint64_t commandBuffer = ctx[CpuRegister::Rdi];
    const uint64_t videoOutHandle = ctx[CpuRegister::Rsi];
    const uint64_t displayBufferIndex = ctx[CpuRegister::Rdx];
    const uint64_t flipMode = ctx[CpuRegister::Rcx];
    const uint64_t flipArg = ctx[CpuRegister::R8];
    const bool first = UpdateState([](State& state) {
        ++state.stats.flips;
        return state.loggedFirst.insert("sceAgcDcbSetFlip").second;
    });
    if (first) {
        LOG_INFO("AGC", "sceAgcDcbSetFlip (counted no-op): buf=" + Hex(commandBuffer) +
            " handle=" + std::to_string(videoOutHandle) +
            " index=" + std::to_string(displayBufferIndex) +
            " mode=" + Hex(flipMode) + " flipArg=" + Hex(flipArg) +
            " (no label pointer in this shape; VideoOut flip is not submitted)");
    }
    ctx.SetReturn(kOk);
    return kOk;
}

int SuspendPoint(CpuContext& ctx) {
    const uint64_t commandBuffer = ctx[CpuRegister::Rdi];
    const uint64_t flags = ctx[CpuRegister::Rsi];
    const bool first = UpdateState([](State& state) {
        ++state.stats.suspendPoints;
        return state.loggedFirst.insert("sceAgcSuspendPoint").second;
    });
    if (first) {
        LOG_INFO("AGC", "sceAgcSuspendPoint (counted no-op): buf=" + Hex(commandBuffer) +
            " flags=" + Hex(flags));
    }
    ctx.SetReturn(kOk);
    return kOk;
}

// Fence/label shape. sceAgcCbReleaseMem carries an explicit Label* in R9 and
// a value in stack argument 2. The label write is completed immediately so
// guest polling does not wait for GPU completion.
int CbReleaseMem(CpuContext& ctx) {
    const uint64_t commandBuffer = ctx[CpuRegister::Rdi];
    const uint64_t action = ctx[CpuRegister::Rsi] & 0xFF;
    const uint64_t gcrControl = ctx[CpuRegister::Rdx] & 0xFFFF;
    const uint64_t destination = ctx[CpuRegister::Rcx] & 0xFF;
    const uint64_t cachePolicy = ctx[CpuRegister::R8] & 0xFF;
    const uint64_t labelAddress = ctx[CpuRegister::R9];
    const uint64_t stackPointer = ctx[CpuRegister::Rsp];
    uint64_t dataSelect = 0;
    uint64_t data = 0;
    (void)ctx.TryReadUInt64(stackPointer + 8, dataSelect);
    (void)ctx.TryReadUInt64(stackPointer + 16, data);
    dataSelect &= 0xFF;
    bool labelCompleted = false;
    if (labelAddress != 0) {
        if (dataSelect == 1 || dataSelect == 5) {
            labelCompleted = ctx.TryWriteUInt32(labelAddress, static_cast<uint32_t>(data));
        } else if (dataSelect == 2 || dataSelect == 3) {
            labelCompleted = ctx.TryWriteUInt64(labelAddress, data);
        }
    }
    const bool first = UpdateState([&](State& state) {
        ++state.stats.releaseMemCalls;
        if (labelCompleted) ++state.stats.labelsCompleted;
        return state.loggedFirst.insert("sceAgcCbReleaseMem").second;
    });
    if (first) {
        LOG_INFO("AGC", "sceAgcCbReleaseMem (counted no-op): buf=" + Hex(commandBuffer) +
            " action=" + std::to_string(action) + " gcr=" + Hex(gcrControl) +
            " dst=" + std::to_string(destination) + " cachePolicy=" + std::to_string(cachePolicy) +
            " label=" + Hex(labelAddress) + " dataSel=" + std::to_string(dataSelect) +
            " data=" + Hex(data) + " labelCompleted=" + std::to_string(labelCompleted));
    }
    ctx.SetReturn(kOk);
    return kOk;
}

} // namespace

void AgcExports::RegisterExports(HLE::ModuleManager& manager) {
    struct ExportEntry {
        const char* nid;
        const char* name;
        const char* library;
        int (*handler)(CpuContext&);
    };
    static constexpr ExportEntry kExports[] = {
        // Init, query and create shapes (libSceAgc).
        {"23LRUSvYu1M", "sceAgcInit", "libSceAgc", &AgcInit},
        {"2JtWUUiYBXs", "sceAgcGetRegisterDefaults2", "libSceAgc", &GetRegisterDefaults2},
        {"wRbq6ZjNop4", "sceAgcGetRegisterDefaults2Internal", "libSceAgc", &GetRegisterDefaults2Internal},
        {"BfBDZGbti7A", "sceAgcGetIsTrinityMode", "libSceAgc", &GetIsTrinityMode},
        {"f3dg2CSgRKY", "sceAgcCreateShader", "libSceAgc", &CreateShader},
        {"dolOmWH+huQ", "sceAgcGetFusedShaderSize", "libSceAgc", &GetFusedShaderSize},
        {"D9sr1xGUriE", "sceAgcCreatePrimState", "libSceAgc", &CreatePrimState},
        {"dbOlWdppb4o", "sceAgcCreateInterpolantMapping2", "libSceAgc", &CreateInterpolantMapping2},
        // Driver context registration (libSceAgcDriver).
        {"F0Y42t-3e18", "sceAgcDriverInitResourceRegistration", "libSceAgcDriver", &DriverInitResourceRegistration},
        {"X-Nm5KLREeg", "sceAgcDriverRegisterOwner", "libSceAgcDriver", &DriverRegisterOwner},
        {"W5z4eZrjEas", "sceAgcDriverRegisterResource", "libSceAgcDriver", &DriverRegisterResource},
        // Submission shapes: counted no-ops.
        {"UglJIZjGssM", "sceAgcDriverSubmitDcb", "libSceAgcDriver", &DriverSubmitDcb},
        {"AhGvpITrf4M", "sceAgcDriverAgrSubmitDcb", "libSceAgcDriver", &DriverAgrSubmitDcb},
        {"gSRnr79F8tQ", "sceAgcDriverSubmitAcb", "libSceAgcDriver", &DriverSubmitAcb},
        {"Yw0jKSqop+E", "sceAgcDcbDrawIndexAuto", "libSceAgc", &DcbDrawIndexAuto},
        {"B+aG9DUnTKA", "sceAgcDcbDrawIndexOffset", "libSceAgc", &DcbDrawIndexOffset},
        {"1q1titRBL6o", "sceAgcDcbDrawIndirect", "libSceAgc", &DcbDrawIndirect},
        {"t1vNu082-jM", "sceAgcDcbDrawIndexIndirect", "libSceAgc", &DcbDrawIndexIndirect},
        {"k3GhuSNmBLU", "sceAgcCbDispatch", "libSceAgc", &CbDispatch},
        {"CtB+A9-VxO0", "sceAgcDcbDispatchIndirect", "libSceAgc", &DcbDispatchIndirect},
        {"j3EtxFkSIhQ", "sceAgcAcbDispatchIndirect", "libSceAgc", &AcbDispatchIndirect},
        {"YUeqkyT7mEQ", "sceAgcDcbSetFlip", "libSceAgc", &DcbSetFlip},
        {"h9z6+0hEydk", "sceAgcSuspendPoint", "libSceAgc", &SuspendPoint},
        // Fence/label shape: completes explicit label writes immediately.
        {"wr23dPKyWc0", "sceAgcCbReleaseMem", "libSceAgc", &CbReleaseMem},
    };
    int registered = 0;
    for (const auto& entry : kExports) {
        if (manager.RegisterExport({entry.nid, entry.name, entry.library,
                HLE::Generation::Gen5, entry.handler})) {
            ++registered;
        }
    }
    LOG_INFO("AGC", "Registered " + std::to_string(registered) + " of " +
        std::to_string(sizeof(kExports) / sizeof(kExports[0])) +
        " AGC HLE exports (init/query/create + counted submission no-ops).");
}

void AgcExports::ResetState() {
    State& state = GetState();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.nextOwnerHandle = kFirstOwnerHandle;
    state.nextResourceHandle = kFirstResourceHandle;
    state.stats = {};
    state.loggedFirst.clear();
}

AgcExports::Stats AgcExports::GetStats() {
    State& state = GetState();
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.stats;
}

} // namespace Layra::Libs::Agc
