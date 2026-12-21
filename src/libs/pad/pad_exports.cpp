// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "pad_exports.h"
#include "../../logging/log.h"

#include <cstring>

namespace Layra::Libs::Pad {

using namespace HLE;

namespace {
constexpr int32_t kInvalidArgument = static_cast<int32_t>(0x80020016);
constexpr int32_t kNotFound = static_cast<int32_t>(0x80020002);
constexpr int32_t kMemoryFault = static_cast<int32_t>(0x80020006);

int ReturnValue(CpuContext& ctx, int32_t value) {
    ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(static_cast<int64_t>(value)));
    return 0;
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
        {"6ncge5+l5Qs", "scePadClose", "libScePad", Generation::Gen5,
         [service](CpuContext& ctx) { return PadClose(ctx, *service); }});
    manager.RegisterExport(
        {"YndgXqQVV7c", "scePadReadState", "libScePad", Generation::Gen5,
         [service](CpuContext& ctx) { return PadReadState(ctx, *service); }});
    manager.RegisterExport(
        {"q1cHNfGycLI", "scePadRead", "libScePad", Generation::Gen5,
         [service](CpuContext& ctx) { return PadRead(ctx, *service); }});
    manager.RegisterExport(
        {"yFVnOdGxvZY", "scePadSetVibration", "libScePad", Generation::Gen5,
         [service](CpuContext& ctx) { return PadSetVibration(ctx, *service); }});
}

int PadExports::PadInit(CpuContext& ctx) {
    return ReturnValue(ctx, 0);
}

int PadExports::PadOpen(CpuContext& ctx, Core::Pad::PadService& service) {
    const uint32_t userId = static_cast<uint32_t>(ctx[CpuRegister::Rdi]);
    const uint32_t type = static_cast<uint32_t>(ctx[CpuRegister::Rsi]);
    const uint32_t index = static_cast<uint32_t>(ctx[CpuRegister::Rdx]);
    const uint32_t param = static_cast<uint32_t>(ctx[CpuRegister::Rcx]);
    std::string error;
    const int32_t handle = service.Open(userId, type, index, param, error);
    if (handle == 0) {
        LOG_WARNING("PAD", "scePadOpen rejected: " + error);
        return ReturnValue(ctx, kInvalidArgument);
    }
    return ReturnValue(ctx, handle);
}

int PadExports::PadClose(CpuContext& ctx, Core::Pad::PadService& service) {
    std::string error;
    if (!service.Close(static_cast<int32_t>(ctx[CpuRegister::Rdi]), error)) {
        return ReturnValue(ctx, kNotFound);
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
        return ReturnValue(ctx, kNotFound);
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
        return ReturnValue(ctx, kNotFound);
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

int PadExports::PadSetVibration(CpuContext& ctx,
                                Core::Pad::PadService& service) {
    const int32_t handle = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t parameterAddress = ctx[CpuRegister::Rsi];
    std::string error;
    Core::Pad::PadState state;
    if (!service.ReadState(handle, state, error)) {
        return ReturnValue(ctx, kNotFound);
    }
    if (parameterAddress == 0) return ReturnValue(ctx, kInvalidArgument);
    uint8_t parameter[2]{};
    if (!ctx.Memory().TryRead(parameterAddress, parameter, sizeof(parameter))) {
        return ReturnValue(ctx, kMemoryFault);
    }
    if (!service.SetVibration(handle, parameter[0], parameter[1], error)) {
        return ReturnValue(ctx, kNotFound);
    }
    return ReturnValue(ctx, 0);
}

int PadExports::PadSetLightBar(CpuContext& ctx,
                               Core::Pad::PadService& service) {
    const int32_t handle = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const uint8_t red = static_cast<uint8_t>(ctx[CpuRegister::Rsi] & 0xFFu);
    const uint8_t green = static_cast<uint8_t>(ctx[CpuRegister::Rdx] & 0xFFu);
    const uint8_t blue = static_cast<uint8_t>(ctx[CpuRegister::Rcx] & 0xFFu);
    std::string error;
    if (!service.SetLightBar(handle, red, green, blue, error)) {
        return ReturnValue(ctx, kNotFound);
    }
    return ReturnValue(ctx, 0);
}

int PadExports::PadResetLightBar(CpuContext& ctx,
                                 Core::Pad::PadService& service) {
    std::string error;
    if (!service.ResetLightBar(static_cast<int32_t>(ctx[CpuRegister::Rdi]),
                               error)) {
        return ReturnValue(ctx, kNotFound);
    }
    return ReturnValue(ctx, 0);
}

} // namespace Layra::Libs::Pad
