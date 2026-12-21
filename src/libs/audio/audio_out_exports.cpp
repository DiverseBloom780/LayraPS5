// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "audio_out_exports.h"
#include "../../logging/log.h"

#include <cstring>
#include <vector>

namespace Layra::Libs::Audio {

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

void AudioOutExports::RegisterExports(
    ModuleManager& manager,
    std::shared_ptr<Core::Audio::AudioOutService> service) {
    if (!service) return;
    manager.RegisterExport({"JfEPXVxhFqA", "sceAudioOutInit", "libSceAudioOut",
                            Generation::Gen5, AudioOutInit});
    manager.RegisterExport(
        {"eKNvsT22rsY", "sceAudioOutOpen", "libSceAudioOut", Generation::Gen5,
         [service](CpuContext& ctx) { return AudioOutOpen(ctx, *service); }});
    manager.RegisterExport(
        {"QOQtbeDqsT4", "sceAudioOutOutput", "libSceAudioOut", Generation::Gen5,
         [service](CpuContext& ctx) { return AudioOutOutput(ctx, *service); }});
    manager.RegisterExport(
        {"s1--uE9mBFw", "sceAudioOutClose", "libSceAudioOut", Generation::Gen5,
         [service](CpuContext& ctx) { return AudioOutClose(ctx, *service); }});
    manager.RegisterExport(
        {"GrQ9s4IrNaQ", "sceAudioOutGetPortState", "libSceAudioOut",
         Generation::Gen5,
         [service](CpuContext& ctx) { return AudioOutGetPortState(ctx, *service); }});
}

int AudioOutExports::AudioOutInit(CpuContext& ctx) {
    return ReturnValue(ctx, 0);
}

int AudioOutExports::AudioOutOpen(CpuContext& ctx,
                                  Core::Audio::AudioOutService& service) {
    const uint32_t userId = static_cast<uint32_t>(ctx[CpuRegister::Rdi]);
    const uint32_t type = static_cast<uint32_t>(ctx[CpuRegister::Rsi]);
    const uint32_t index = static_cast<uint32_t>(ctx[CpuRegister::Rdx]);
    const uint32_t length = static_cast<uint32_t>(ctx[CpuRegister::Rcx]);
    const uint32_t sampleRate = static_cast<uint32_t>(ctx[CpuRegister::R8]);
    const uint32_t param = static_cast<uint32_t>(ctx[CpuRegister::R9]);
    std::string error;
    const int32_t handle = service.Open(userId, type, index, length, sampleRate,
                                        param, error);
    if (handle == 0) {
        LOG_WARNING("AUDIO", "sceAudioOutOpen rejected: " + error);
        return ReturnValue(ctx, kInvalidArgument);
    }
    return ReturnValue(ctx, handle);
}

int AudioOutExports::AudioOutClose(CpuContext& ctx,
                                   Core::Audio::AudioOutService& service) {
    const int32_t handle = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    std::string error;
    if (!service.Close(handle, error)) {
        return ReturnValue(ctx, kNotFound);
    }
    return ReturnValue(ctx, 0);
}

int AudioOutExports::AudioOutOutput(CpuContext& ctx,
                                    Core::Audio::AudioOutService& service) {
    const int32_t handle = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t address = ctx[CpuRegister::Rsi];
    if (address == 0) return ReturnValue(ctx, kInvalidArgument);
    Core::Audio::AudioOutPortState state;
    std::string error;
    if (!service.GetPortState(handle, state, error)) {
        return ReturnValue(ctx, kNotFound);
    }
    const size_t frameBytes = state.channels *
        (state.floatFormat ? sizeof(float) : sizeof(int16_t));
    const size_t bytes = static_cast<size_t>(state.length) * frameBytes;
    std::vector<uint8_t> guest(bytes);
    if (!ctx.Memory().TryRead(address, guest.data(), guest.size())) {
        return ReturnValue(ctx, kMemoryFault);
    }
    if (!service.Output(handle, guest.data(), guest.size(), error)) {
        LOG_WARNING("AUDIO", "sceAudioOutOutput rejected: " + error);
        return ReturnValue(ctx, kInvalidArgument);
    }
    return ReturnValue(ctx, 0);
}

int AudioOutExports::AudioOutGetPortState(
    CpuContext& ctx, Core::Audio::AudioOutService& service) {
    const int32_t handle = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t address = ctx[CpuRegister::Rsi];
    Core::Audio::AudioOutPortState state;
    std::string error;
    if (!service.GetPortState(handle, state, error)) {
        return ReturnValue(ctx, kNotFound);
    }
    if (address != 0) {
        uint32_t words[2] = {state.channels, state.sampleRate};
        if (!ctx.Memory().TryWrite(address,
                                   reinterpret_cast<const uint8_t*>(words),
                                   sizeof(words))) {
            return ReturnValue(ctx, kMemoryFault);
        }
    }
    return ReturnValue(ctx, 0);
}

} // namespace Layra::Libs::Audio
