// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "pad_exports.h"
#include "../../logging/log.h"

#include <cstring>

namespace Layra::Libs::Pad {

using namespace HLE;

namespace {
constexpr int32_t kPadErrorInvalidArgument = static_cast<int32_t>(0x80920001);
constexpr int32_t kPadErrorInvalidPort = static_cast<int32_t>(0x80920002);
constexpr int32_t kPadErrorInvalidHandle = static_cast<int32_t>(0x80920003);
constexpr int32_t kPadErrorDeviceNotConnected = static_cast<int32_t>(0x80920007);
constexpr int32_t kPadErrorDeviceNoHandle = static_cast<int32_t>(0x80920008);
constexpr int32_t kInvalidArgument = static_cast<int32_t>(0x80020016);
constexpr int32_t kMemoryFault = static_cast<int32_t>(0x80020006);
constexpr uint8_t kReportedStickDeadZone = 30;

int ReturnValue(CpuContext& ctx, int32_t value) {
    ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(static_cast<int64_t>(value)));
    return 0;
}

bool ValidPort(uint32_t type, uint32_t index) {
    return type <= 2 && index <= 7;
}

bool WriteControllerInformation(CpuContext& ctx, uint64_t address,
                                const Core::Pad::PadSessionInfo& info,
                                size_t size) {
    uint8_t bytes[0x2C]{};
    const float density = 44.86f;
    const uint16_t resolutionX = 1920;
    const uint16_t resolutionY = 943;
    const int32_t deviceClass = 0;
    std::memcpy(bytes + 0x00, &density, sizeof(density));
    std::memcpy(bytes + 0x04, &resolutionX, sizeof(resolutionX));
    std::memcpy(bytes + 0x06, &resolutionY, sizeof(resolutionY));
    bytes[0x08] = kReportedStickDeadZone;
    bytes[0x09] = kReportedStickDeadZone;
    bytes[0x0A] = static_cast<uint8_t>(info.type);
    bytes[0x0B] = info.connected ? 1 : 0;
    bytes[0x0C] = info.connected ? 1 : 0;
    std::memcpy(bytes + 0x10, &deviceClass, sizeof(deviceClass));
    return ctx.Memory().TryWrite(address, bytes, size);
}
} // namespace

void PadExports::RegisterExports(
    ModuleManager& manager, std::shared_ptr<Core::Pad::PadService> service) {
    if (!service) return;
    manager.RegisterExport({"hv1luiJrqQM", "scePadInit", "libScePad",
                            Generation::Gen5, PadInit});
    manager.RegisterExport(
        {"xk0AcarP3V4", "scePadOpen", "libScePad", Generation::Gen5,
         [service](CpuContext& ctx) { return PadOpen(ctx, *service); }});
    manager.RegisterExport(
        {"WFIiSfXGUq8", "scePadOpenExt", "libScePad", Generation::Gen5,
         [service](CpuContext& ctx) { return PadOpenExt(ctx, *service); }});
    manager.RegisterExport(
        {"u1GRHp+oWoY", "scePadGetHandle", "libScePad", Generation::Gen5,
         [service](CpuContext& ctx) { return PadGetHandle(ctx, *service); }});
    manager.RegisterExport(
        {"6ncge5+l5Qs", "scePadClose", "libScePad", Generation::Gen5,
         [service](CpuContext& ctx) { return PadClose(ctx, *service); }});
    manager.RegisterExport(
        {"YndgXqQVV7c", "scePadReadState", "libScePad", Generation::Gen5,
         [service](CpuContext& ctx) { return PadReadState(ctx, *service); }});
    manager.RegisterExport(
        {"q1cHNfGycLI", "scePadRead", "libScePad", Generation::Gen5,
         [service](CpuContext& ctx) { return PadRead(ctx, *service); }});
    manager.RegisterExport(
        {"gjP9-KQzoUk", "scePadGetControllerInformation", "libScePad",
         Generation::Gen5,
         [service](CpuContext& ctx) {
             return PadGetControllerInformation(ctx, *service);
         }});
    manager.RegisterExport(
        {"hGbf2QTBmqc", "scePadGetExtControllerInformation", "libScePad",
         Generation::Gen5,
         [service](CpuContext& ctx) {
             return PadGetExtControllerInformation(ctx, *service);
         }});
    manager.RegisterExport(
        {"AcslpN1jHR8", "scePadDeviceClassGetExtendedInformation",
         "libScePad", Generation::Gen5,
         [service](CpuContext& ctx) {
             return PadDeviceClassGetExtendedInformation(ctx, *service);
         }});
    manager.RegisterExport(
        {"IHPqcbc0zCA", "scePadDeviceClassParseData", "libScePad",
         Generation::Gen5,
         [service](CpuContext& ctx) {
             return PadDeviceClassParseData(ctx, *service);
         }});
    manager.RegisterExport(
        {"clVvL4ZDntw", "scePadSetMotionSensorState", "libScePad",
         Generation::Gen5,
         [service](CpuContext& ctx) {
             return PadSetMotionSensorState(ctx, *service);
         }});
    manager.RegisterExport(
        {"vDLMoJLde8I", "scePadSetTiltCorrectionState", "libScePad",
         Generation::Gen5,
         [service](CpuContext& ctx) {
             return PadSetTiltCorrectionState(ctx, *service);
         }});
    manager.RegisterExport(
        {"r44mAxdSG+U", "scePadSetAngularVelocityDeadbandState", "libScePad",
         Generation::Gen5,
         [service](CpuContext& ctx) {
             return PadSetAngularVelocityDeadbandState(ctx, *service);
         }});
    manager.RegisterExport(
        {"rIZnR6eSpvk", "scePadResetOrientation", "libScePad", Generation::Gen5,
         [service](CpuContext& ctx) {
             return PadResetOrientation(ctx, *service);
         }});
    manager.RegisterExport(
        {"W2G-yoyMF5U", "scePadSetVibrationMode", "libScePad", Generation::Gen5,
         [service](CpuContext& ctx) {
             return PadSetVibrationMode(ctx, *service);
         }});
    manager.RegisterExport(
        {"PZSoY8j0Pko", "scePadGetFeatureReport", "libScePad", Generation::Gen5,
         PadGetFeatureReport});
    manager.RegisterExport(
        {"2JgFB2n9oUM", "scePadSetTriggerEffect", "libScePad", Generation::Gen5,
         [service](CpuContext& ctx) {
             return PadSetTriggerEffect(ctx, *service);
         }});
    manager.RegisterExport(
        {"znaWI0gpuo8", "scePadGetTriggerEffectState", "libScePad",
         Generation::Gen5,
         [service](CpuContext& ctx) {
             return PadGetTriggerEffectState(ctx, *service);
         }});
    manager.RegisterExport(
        {"yFVnOdGxvZY", "scePadSetVibration", "libScePad", Generation::Gen5,
         [service](CpuContext& ctx) { return PadSetVibration(ctx, *service); }});
    manager.RegisterExport(
        {"RR4novUEENY", "scePadSetLightBar", "libScePad", Generation::Gen5,
         [service](CpuContext& ctx) { return PadSetLightBar(ctx, *service); }});
    manager.RegisterExport(
        {"DscD1i9HX1w", "scePadResetLightBar", "libScePad", Generation::Gen5,
         [service](CpuContext& ctx) { return PadResetLightBar(ctx, *service); }});
    manager.RegisterExport(
        {"fCWdlnmB1Ks", "scePadIsRemoteController", "libScePad",
         Generation::Gen5,
         [service](CpuContext& ctx) {
             return PadIsRemoteController(ctx, *service);
         }});
}

int PadExports::PadInit(CpuContext& ctx) {
    return ReturnValue(ctx, 0);
}

int PadExports::PadOpen(CpuContext& ctx, Core::Pad::PadService& service) {
    const uint32_t userId = static_cast<uint32_t>(ctx[CpuRegister::Rdi]);
    const uint32_t type = static_cast<uint32_t>(ctx[CpuRegister::Rsi]);
    const uint32_t index = static_cast<uint32_t>(ctx[CpuRegister::Rdx]);
    const uint32_t param = static_cast<uint32_t>(ctx[CpuRegister::Rcx]);
    if (!ValidPort(type, index)) return ReturnValue(ctx, kPadErrorInvalidPort);
    std::string error;
    const int32_t handle = service.Open(userId, type, index, param, error);
    if (handle == 0) {
        LOG_WARNING("PAD", "scePadOpen rejected: " + error);
        return ReturnValue(ctx, kPadErrorDeviceNoHandle);
    }
    return ReturnValue(ctx, handle);
}

int PadExports::PadOpenExt(CpuContext& ctx, Core::Pad::PadService& service) {
    const uint32_t userId = static_cast<uint32_t>(ctx[CpuRegister::Rdi]);
    const uint32_t type = static_cast<uint32_t>(ctx[CpuRegister::Rsi]);
    const uint32_t index = static_cast<uint32_t>(ctx[CpuRegister::Rdx]);
    if (!ValidPort(type, index)) return ReturnValue(ctx, kPadErrorInvalidPort);
    std::string error;
    const int32_t handle = service.Open(userId, type, index, 0, error);
    if (handle == 0) {
        LOG_WARNING("PAD", "scePadOpenExt rejected: " + error);
        return ReturnValue(ctx, kPadErrorDeviceNoHandle);
    }
    return ReturnValue(ctx, handle);
}

int PadExports::PadGetHandle(CpuContext& ctx,
                             Core::Pad::PadService& service) {
    const uint32_t userId = static_cast<uint32_t>(ctx[CpuRegister::Rdi]);
    const uint32_t type = static_cast<uint32_t>(ctx[CpuRegister::Rsi]);
    const uint32_t index = static_cast<uint32_t>(ctx[CpuRegister::Rdx]);
    if (!ValidPort(type, index)) return ReturnValue(ctx, kPadErrorInvalidPort);
    if (userId == 0xFFFFFFFFu) {
        return ReturnValue(ctx, kPadErrorDeviceNoHandle);
    }
    std::string error;
    const int32_t handle = service.GetHandle(userId, type, index, error);
    if (handle == 0) return ReturnValue(ctx, kPadErrorDeviceNoHandle);
    return ReturnValue(ctx, handle);
}

int PadExports::PadClose(CpuContext& ctx, Core::Pad::PadService& service) {
    std::string error;
    if (!service.Close(static_cast<int32_t>(ctx[CpuRegister::Rdi]), error)) {
        return ReturnValue(ctx, kPadErrorInvalidHandle);
    }
    return ReturnValue(ctx, 0);
}

int PadExports::PadReadState(CpuContext& ctx,
                             Core::Pad::PadService& service) {
    const int32_t handle = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t address = ctx[CpuRegister::Rsi];
    Core::Pad::PadState state;
    std::string error;
    if (!service.ReadState(handle, state, error)) {
        return ReturnValue(ctx, kPadErrorInvalidHandle);
    }
    if (address == 0) return ReturnValue(ctx, kInvalidArgument);
    uint8_t bytes[Core::Pad::PadService::kPadDataSize]{};
    Core::Pad::PadService::Serialize(state, bytes, sizeof(bytes));
    if (!ctx.Memory().TryWrite(address, bytes, sizeof(bytes))) {
        return ReturnValue(ctx, kMemoryFault);
    }
    return ReturnValue(ctx, 0);
}

int PadExports::PadRead(CpuContext& ctx, Core::Pad::PadService& service) {
    const int32_t handle = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t address = ctx[CpuRegister::Rsi];
    const int32_t count = static_cast<int32_t>(ctx[CpuRegister::Rdx]);
    Core::Pad::PadState state;
    std::string error;
    if (!service.ReadState(handle, state, error)) {
        return ReturnValue(ctx, kPadErrorInvalidHandle);
    }
    if (address == 0 || count < 1 || count > 64)
        return ReturnValue(ctx, kInvalidArgument);
    uint8_t data[Core::Pad::PadService::kPadDataSize]{};
    Core::Pad::PadService::Serialize(state, data, sizeof(data));
    if (!ctx.Memory().TryWrite(address, data, sizeof(data))) {
        return ReturnValue(ctx, kMemoryFault);
    }
    return ReturnValue(ctx, 1);
}

int PadExports::PadGetControllerInformation(
    CpuContext& ctx, Core::Pad::PadService& service) {
    const int32_t handle = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t address = ctx[CpuRegister::Rsi];
    Core::Pad::PadSessionInfo info;
    std::string error;
    if (!service.GetSessionInfo(handle, info, error)) {
        return ReturnValue(ctx, kPadErrorInvalidHandle);
    }
    if (address == 0) return ReturnValue(ctx, kInvalidArgument);
    if (!WriteControllerInformation(ctx, address, info, 0x1C)) {
        return ReturnValue(ctx, kMemoryFault);
    }
    return ReturnValue(ctx, 0);
}

int PadExports::PadGetExtControllerInformation(
    CpuContext& ctx, Core::Pad::PadService& service) {
    const int32_t handle = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t address = ctx[CpuRegister::Rsi];
    Core::Pad::PadSessionInfo info;
    std::string error;
    if (!service.GetSessionInfo(handle, info, error)) {
        return ReturnValue(ctx, kPadErrorInvalidHandle);
    }
    if (address == 0) return ReturnValue(ctx, kInvalidArgument);
    if (!WriteControllerInformation(ctx, address, info, 0x2C)) {
        return ReturnValue(ctx, kMemoryFault);
    }
    return ReturnValue(ctx, 0);
}

int PadExports::PadDeviceClassGetExtendedInformation(
    CpuContext& ctx, Core::Pad::PadService& service) {
    const int32_t handle = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t address = ctx[CpuRegister::Rsi];
    Core::Pad::PadSessionInfo info;
    std::string error;
    if (!service.GetSessionInfo(handle, info, error)) {
        return ReturnValue(ctx, kPadErrorInvalidHandle);
    }
    if (address == 0) return ReturnValue(ctx, kInvalidArgument);
    uint8_t data[0x14]{};
    if (!ctx.Memory().TryWrite(address, data, sizeof(data))) {
        return ReturnValue(ctx, kMemoryFault);
    }
    return ReturnValue(ctx, 0);
}

int PadExports::PadDeviceClassParseData(CpuContext& ctx,
                                        Core::Pad::PadService& service) {
    const int32_t handle = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t dataAddress = ctx[CpuRegister::Rsi];
    const uint64_t classAddress = ctx[CpuRegister::Rdx];
    Core::Pad::PadSessionInfo info;
    std::string error;
    if (!service.GetSessionInfo(handle, info, error)) {
        return ReturnValue(ctx, kPadErrorInvalidHandle);
    }
    if (dataAddress == 0 || classAddress == 0) {
        return ReturnValue(ctx, kPadErrorInvalidArgument);
    }
    uint8_t padData[Core::Pad::PadService::kPadDataSize]{};
    if (!ctx.Memory().TryRead(dataAddress, padData, sizeof(padData))) {
        return ReturnValue(ctx, kMemoryFault);
    }
    uint8_t classData[24]{};
    classData[0x04] = padData[0x4C] != 0 ? 1 : 0;
    const uint8_t uniqueLength = padData[0x6B] > 12 ? 12 : padData[0x6B];
    if (uniqueLength > 0) {
        const int32_t invalidClass = -1;
        std::memcpy(classData, &invalidClass, sizeof(invalidClass));
        classData[0x08] = uniqueLength;
        std::memcpy(classData + 0x0C, padData + 0x6C, uniqueLength);
    }
    if (!ctx.Memory().TryWrite(classAddress, classData, sizeof(classData))) {
        return ReturnValue(ctx, kMemoryFault);
    }
    return ReturnValue(ctx, 0);
}

int PadExports::PadSetMotionSensorState(CpuContext& ctx,
                                        Core::Pad::PadService& service) {
    const int32_t handle = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    Core::Pad::PadSessionInfo info;
    std::string error;
    if (!service.GetSessionInfo(handle, info, error)) {
        return ReturnValue(ctx, kPadErrorInvalidHandle);
    }
    if (!service.SetMotionSensorState(handle, ctx[CpuRegister::Rsi] != 0,
                                      error)) {
        return ReturnValue(ctx, kPadErrorInvalidHandle);
    }
    return ReturnValue(ctx, 0);
}

int PadExports::PadSetTiltCorrectionState(CpuContext& ctx,
                                          Core::Pad::PadService& service) {
    Core::Pad::PadSessionInfo info;
    std::string error;
    if (!service.GetSessionInfo(static_cast<int32_t>(ctx[CpuRegister::Rdi]),
                                info, error)) {
        return ReturnValue(ctx, kPadErrorInvalidHandle);
    }
    return ReturnValue(ctx, 0);
}

int PadExports::PadSetAngularVelocityDeadbandState(
    CpuContext& ctx, Core::Pad::PadService& service) {
    Core::Pad::PadSessionInfo info;
    std::string error;
    if (!service.GetSessionInfo(static_cast<int32_t>(ctx[CpuRegister::Rdi]),
                                info, error)) {
        return ReturnValue(ctx, kPadErrorInvalidHandle);
    }
    return ReturnValue(ctx, 0);
}

int PadExports::PadResetOrientation(CpuContext& ctx,
                                    Core::Pad::PadService& service) {
    Core::Pad::PadSessionInfo info;
    std::string error;
    if (!service.GetSessionInfo(static_cast<int32_t>(ctx[CpuRegister::Rdi]),
                                info, error)) {
        return ReturnValue(ctx, kPadErrorInvalidHandle);
    }
    return ReturnValue(ctx, 0);
}

int PadExports::PadSetVibrationMode(CpuContext& ctx,
                                    Core::Pad::PadService& service) {
    Core::Pad::PadSessionInfo info;
    std::string error;
    if (!service.GetSessionInfo(static_cast<int32_t>(ctx[CpuRegister::Rdi]),
                                info, error)) {
        return ReturnValue(ctx, kPadErrorInvalidHandle);
    }
    if (!info.connected) return ReturnValue(ctx, kPadErrorDeviceNotConnected);
    return ReturnValue(ctx, 0);
}

int PadExports::PadGetFeatureReport(CpuContext& ctx) {
    return ReturnValue(ctx, 0);
}

int PadExports::PadSetTriggerEffect(CpuContext& ctx,
                                    Core::Pad::PadService& service) {
    const int32_t handle = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t parameterAddress = ctx[CpuRegister::Rsi];
    Core::Pad::PadSessionInfo info;
    std::string error;
    if (!service.GetSessionInfo(handle, info, error)) {
        return ReturnValue(ctx, kPadErrorInvalidHandle);
    }
    if (!info.connected) return ReturnValue(ctx, kPadErrorDeviceNotConnected);
    if (parameterAddress == 0) return ReturnValue(ctx, kInvalidArgument);
    uint8_t parameter[120]{};
    if (!ctx.Memory().TryRead(parameterAddress, parameter, sizeof(parameter))) {
        return ReturnValue(ctx, kMemoryFault);
    }
    // DualShock 4 has no adaptive triggers; SharpEmu accepts the 120-byte
    // ScePadTriggerEffectParam and returns success without a host effect here.
    return ReturnValue(ctx, 0);
}

int PadExports::PadGetTriggerEffectState(CpuContext& ctx,
                                         Core::Pad::PadService& service) {
    const int32_t handle = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t stateAddress = ctx[CpuRegister::Rsi];
    Core::Pad::PadSessionInfo info;
    std::string error;
    if (!service.GetSessionInfo(handle, info, error)) {
        return ReturnValue(ctx, kPadErrorInvalidHandle);
    }
    if (stateAddress == 0) return ReturnValue(ctx, kInvalidArgument);
    uint8_t state[8]{};
    if (!ctx.Memory().TryWrite(stateAddress, state, sizeof(state))) {
        return ReturnValue(ctx, kMemoryFault);
    }
    return ReturnValue(ctx, 0);
}

int PadExports::PadSetVibration(CpuContext& ctx,
                                Core::Pad::PadService& service) {
    const int32_t handle = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t parameterAddress = ctx[CpuRegister::Rsi];
    Core::Pad::PadSessionInfo info;
    std::string error;
    if (!service.GetSessionInfo(handle, info, error)) {
        return ReturnValue(ctx, kPadErrorInvalidHandle);
    }
    if (!info.connected) return ReturnValue(ctx, kPadErrorDeviceNotConnected);
    if (parameterAddress == 0) return ReturnValue(ctx, kInvalidArgument);
    uint8_t parameter[2]{};
    if (!ctx.Memory().TryRead(parameterAddress, parameter, sizeof(parameter))) {
        return ReturnValue(ctx, kMemoryFault);
    }
    if (!service.SetVibration(handle, parameter[0], parameter[1], error)) {
        return ReturnValue(ctx, kPadErrorDeviceNotConnected);
    }
    return ReturnValue(ctx, 0);
}

int PadExports::PadSetLightBar(CpuContext& ctx,
                               Core::Pad::PadService& service) {
    const int32_t handle = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t parameterAddress = ctx[CpuRegister::Rsi];
    Core::Pad::PadSessionInfo info;
    std::string error;
    if (!service.GetSessionInfo(handle, info, error)) {
        return ReturnValue(ctx, kPadErrorInvalidHandle);
    }
    if (!info.connected) return ReturnValue(ctx, kPadErrorDeviceNotConnected);
    if (parameterAddress == 0) return ReturnValue(ctx, kInvalidArgument);
    uint8_t color[4]{};
    if (!ctx.Memory().TryRead(parameterAddress, color, sizeof(color))) {
        return ReturnValue(ctx, kMemoryFault);
    }
    if (!service.SetLightBar(handle, color[0], color[1], color[2], error)) {
        return ReturnValue(ctx, kPadErrorDeviceNotConnected);
    }
    return ReturnValue(ctx, 0);
}

int PadExports::PadResetLightBar(CpuContext& ctx,
                                 Core::Pad::PadService& service) {
    const int32_t handle = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    Core::Pad::PadSessionInfo info;
    std::string error;
    if (!service.GetSessionInfo(handle, info, error)) {
        return ReturnValue(ctx, kPadErrorInvalidHandle);
    }
    if (!info.connected) return ReturnValue(ctx, kPadErrorDeviceNotConnected);
    if (!service.ResetLightBar(handle, error)) {
        return ReturnValue(ctx, kPadErrorDeviceNotConnected);
    }
    return ReturnValue(ctx, 0);
}

int PadExports::PadIsRemoteController(CpuContext& ctx,
                                      Core::Pad::PadService& service) {
    const int32_t handle = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t resultAddress = ctx[CpuRegister::Rsi];
    Core::Pad::PadSessionInfo info;
    std::string error;
    if (!service.GetSessionInfo(handle, info, error)) {
        return ReturnValue(ctx, kPadErrorInvalidHandle);
    }
    if (resultAddress == 0) return ReturnValue(ctx, kPadErrorInvalidArgument);
    const uint8_t isRemote = 0;
    if (!ctx.Memory().TryWrite(resultAddress, &isRemote, sizeof(isRemote))) {
        return ReturnValue(ctx, kMemoryFault);
    }
    return ReturnValue(ctx, 0);
}

} // namespace Layra::Libs::Pad
