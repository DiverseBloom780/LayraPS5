// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/audio/audio_out_service.h"
#include "core/memory/virtual_memory.h"
#include "core/pad/pad_service.h"
#include "hle/hle_dispatch.h"
#include "hle/module_manager.h"
#include "libs/audio/audio_out_exports.h"
#include "libs/pad/pad_exports.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace Layra;

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

constexpr uint64_t kBase = 0x100000;
constexpr uint64_t kAudioBuffer = kBase;
constexpr uint64_t kAudioState = kBase + 0x1000;
constexpr uint64_t kPadData = kBase + 0x2000;
constexpr uint64_t kPadDataTwo = kBase + 0x3000;

struct Fixture {
    std::shared_ptr<Core::Memory::NativeVirtualMemory> memory =
        std::make_shared<Core::Memory::NativeVirtualMemory>();
    HLE::ModuleManager manager;
    std::shared_ptr<Core::Audio::AudioOutService> audio =
        std::make_shared<Core::Audio::AudioOutService>();
    std::shared_ptr<Core::Pad::PadService> pad =
        std::make_shared<Core::Pad::PadService>();

    Fixture() {
        memory->Map(kBase, 0x10000, 0, nullptr, 0,
                    Core::Loader::ProgramHeaderFlags::Read |
                        Core::Loader::ProgramHeaderFlags::Write);
        Libs::Audio::AudioOutExports::RegisterExports(manager, audio);
        Libs::Pad::PadExports::RegisterExports(manager, pad);
    }
};

uint64_t Call(HLE::ModuleManager& manager, const char* nid,
              HLE::CpuContext& ctx) {
    HLE::ExportedFunction function;
    Require(manager.TryGetExport(nid, HLE::Generation::Gen5, function),
            std::string("missing HLE export ") + nid);
    const auto result = HLE::InvokeHleHandler(function, ctx);
    Require(!result.threw, std::string("HLE export threw: ") + result.error);
    return result.guestRax;
}

void TestAudioOut() {
    Fixture fixture;
    HLE::CpuContext ctx(*fixture.memory, HLE::Generation::Gen5);
    std::vector<int16_t> captured;
    uint64_t capturedFrames = 0;
    uint32_t capturedChannels = 0;
    uint32_t capturedRate = 0;
    fixture.audio->SetSink([&](const int16_t* samples, uint64_t frames,
                               uint32_t channels, uint32_t rate) {
        captured.assign(samples, samples + frames * channels);
        capturedFrames = frames;
        capturedChannels = channels;
        capturedRate = rate;
    });

    Require(Call(fixture.manager, "JfEPXVxhFqA", ctx) == 0,
            "sceAudioOutInit failed");

    // Six-argument sceAudioOutOpen(userId, type, index, length, freq, param).
    ctx.SetReg(HLE::CpuRegister::Rdi, 0);  // userId
    ctx.SetReg(HLE::CpuRegister::Rsi, 1);  // stereo
    ctx.SetReg(HLE::CpuRegister::Rdx, 0);  // index
    ctx.SetReg(HLE::CpuRegister::Rcx, 2);  // length frames
    ctx.SetReg(HLE::CpuRegister::R8, 48000);
    ctx.SetReg(HLE::CpuRegister::R9, 0);   // S16
    const uint64_t s16Handle = Call(fixture.manager, "eKNvsT22rsY", ctx);
    Require(s16Handle == 1, "S16 stereo open did not return the first handle");

    const int16_t samples[4] = {1000, -1000, 2000, -2000};
    Require(fixture.memory->TryWrite(kAudioBuffer,
                                     reinterpret_cast<const uint8_t*>(samples),
                                     sizeof(samples)),
            "could not write the S16 guest buffer");
    ctx.SetReg(HLE::CpuRegister::Rdi, s16Handle);
    ctx.SetReg(HLE::CpuRegister::Rsi, kAudioBuffer);
    Require(Call(fixture.manager, "QOQtbeDqsT4", ctx) == 0,
            "sceAudioOutOutput rejected S16 frames");
    Require(capturedFrames == 2 && capturedChannels == 2 &&
                capturedRate == 48000,
            "S16 sink did not receive the configured frame shape");
    Require(captured == std::vector<int16_t>({1000, -1000, 2000, -2000}),
            "S16 sink samples changed");

    ctx.SetReg(HLE::CpuRegister::Rdi, s16Handle);
    ctx.SetReg(HLE::CpuRegister::Rsi, kAudioState);
    Require(Call(fixture.manager, "GrQ9s4IrNaQ", ctx) == 0,
            "sceAudioOutGetPortState failed");
    uint32_t state[2]{};
    Require(fixture.memory->TryRead(kAudioState,
                                    reinterpret_cast<uint8_t*>(state),
                                    sizeof(state)),
            "could not read the audio port state");
    Require(state[0] == 2 && state[1] == 48000,
            "audio port state did not report stereo/48 kHz");

    // F32 mono conversion: +0.5 -> 16384, -0.25 -> -8192, clipped +2 -> 32767.
    ctx.SetReg(HLE::CpuRegister::Rdi, 0);
    ctx.SetReg(HLE::CpuRegister::Rsi, 0);  // mono
    ctx.SetReg(HLE::CpuRegister::Rdx, 0);
    ctx.SetReg(HLE::CpuRegister::Rcx, 3);
    ctx.SetReg(HLE::CpuRegister::R8, 44100);
    ctx.SetReg(HLE::CpuRegister::R9, 1);   // F32
    const uint64_t f32Handle = Call(fixture.manager, "eKNvsT22rsY", ctx);
    Require(f32Handle == 2, "F32 open did not advance the handle");
    const float floats[3] = {0.5f, -0.25f, 2.0f};
    Require(fixture.memory->TryWrite(kAudioBuffer,
                                     reinterpret_cast<const uint8_t*>(floats),
                                     sizeof(floats)),
            "could not write the F32 guest buffer");
    ctx.SetReg(HLE::CpuRegister::Rdi, f32Handle);
    ctx.SetReg(HLE::CpuRegister::Rsi, kAudioBuffer);
    Require(Call(fixture.manager, "QOQtbeDqsT4", ctx) == 0,
            "sceAudioOutOutput rejected F32 frames");
    Require(captured == std::vector<int16_t>({16384, -8192, 32767}),
            "F32 to S16 conversion was not the exact rounded result");
    Require(fixture.audio->Stats().conversions == 1,
            "F32 conversion was not counted");

    ctx.SetReg(HLE::CpuRegister::Rdi, s16Handle);
    Require(Call(fixture.manager, "s1--uE9mBFw", ctx) == 0,
            "sceAudioOutClose failed");
    ctx.SetReg(HLE::CpuRegister::Rdi, f32Handle);
    Require(Call(fixture.manager, "s1--uE9mBFw", ctx) == 0,
            "sceAudioOutClose failed for F32 port");
    std::cout << "PASS: AudioOut S16/F32 open, output, state and close\n";
}

void TestPad() {
    Fixture fixture;
    HLE::CpuContext ctx(*fixture.memory, HLE::Generation::Gen5);
    Require(Call(fixture.manager, "hv1luiJrqQM", ctx) == 0,
            "scePadInit failed");

    ctx.SetReg(HLE::CpuRegister::Rdi, 0);
    ctx.SetReg(HLE::CpuRegister::Rsi, 0);
    ctx.SetReg(HLE::CpuRegister::Rdx, 0);
    ctx.SetReg(HLE::CpuRegister::Rcx, 0);
    const uint64_t handle = Call(fixture.manager, "xk0AcarP3V4", ctx);
    Require(handle == 1, "scePadOpen did not return the first handle");

    Core::Pad::PadState state;
    state.buttons = Core::Pad::Button::Cross | Core::Pad::Button::Up |
                    Core::Pad::Button::L2;
    state.leftStickX = 255;
    state.leftStickY = 0;
    state.rightStickX = 128;
    state.rightStickY = 128;
    state.leftTrigger = 200;
    state.rightTrigger = 100;
    state.connected = true;
    state.timestamp = 0x1234567890ABCDEFULL;
    std::string error;
    Require(fixture.pad->SetState(static_cast<int32_t>(handle), state, error),
            "PadService::SetState failed: " + error);

    ctx.SetReg(HLE::CpuRegister::Rdi, handle);
    ctx.SetReg(HLE::CpuRegister::Rsi, kPadData);
    Require(Call(fixture.manager, "YndgXqQVV7c", ctx) == 0,
            "scePadReadState failed");
    uint8_t data[Core::Pad::PadService::kPadDataSize]{};
    Require(fixture.memory->TryRead(kPadData, data, sizeof(data)),
            "could not read ScePadData");
    uint32_t buttons = 0;
    std::memcpy(&buttons, data + 0x00, sizeof(buttons));
    Require(buttons == state.buttons, "ScePadData button bits changed");
    Require(data[0x04] == 255 && data[0x05] == 0 && data[0x06] == 128 &&
                data[0x07] == 128,
            "ScePadData stick bytes changed");
    Require(data[0x08] == 200 && data[0x09] == 100,
            "ScePadData trigger bytes changed");
    Require(data[0x4C] == 1, "ScePadData connected byte missing");
    uint64_t timestamp = 0;
    std::memcpy(&timestamp, data + 0x50, sizeof(timestamp));
    Require(timestamp == state.timestamp, "ScePadData timestamp changed");

    ctx.SetReg(HLE::CpuRegister::Rdi, handle);
    ctx.SetReg(HLE::CpuRegister::Rsi, kPadDataTwo);
    ctx.SetReg(HLE::CpuRegister::Rdx, 2);
    Require(Call(fixture.manager, "q1cHNfGycLI", ctx) == 1,
            "scePadRead did not return the single-state contract");
    uint8_t readEntry[Core::Pad::PadService::kPadDataSize]{};
    Require(fixture.memory->TryRead(kPadDataTwo, readEntry, sizeof(readEntry)),
            "could not read the scePadRead entry");
    Require(std::memcmp(readEntry, data, sizeof(readEntry)) == 0,
            "scePadRead did not serialize the current state");

    const uint8_t vibrationParameter[2] = {0xAA, 0x55};
    Require(fixture.memory->TryWrite(kPadData + 0x4000,
                                     vibrationParameter,
                                     sizeof(vibrationParameter)),
            "could not write the ScePadVibrationParam bytes");
    ctx.SetReg(HLE::CpuRegister::Rdi, handle);
    ctx.SetReg(HLE::CpuRegister::Rsi, kPadData + 0x4000);
    Require(Call(fixture.manager, "yFVnOdGxvZY", ctx) == 0,
            "scePadSetVibration failed");
    Core::Pad::PadVibration vibration;
    Require(fixture.pad->GetVibration(static_cast<int32_t>(handle), vibration,
                                      error),
            "could not read vibration state");
    Require(vibration.largeMotor == 0xAA && vibration.smallMotor == 0x55,
            "vibration motors were not stored");

    // Values inside the 8-count deadzone must read as centre.
    Core::Pad::PadState centered;
    centered.leftStickX = 132;
    centered.leftStickY = 124;
    centered.rightStickX = 140;
    centered.rightStickY = 120;
    Require(fixture.pad->SetState(static_cast<int32_t>(handle), centered, error),
            "could not set deadzone state");
    Core::Pad::PadState readBack;
    Require(fixture.pad->ReadState(static_cast<int32_t>(handle), readBack, error),
            "could not read deadzone state");
    Require(readBack.leftStickX == 128 && readBack.leftStickY == 128 &&
                readBack.rightStickX == 140 && readBack.rightStickY == 128,
            "stick deadzone was not applied exactly");

    ctx.SetReg(HLE::CpuRegister::Rdi, handle);
    Require(Call(fixture.manager, "6ncge5+l5Qs", ctx) == 0, "scePadClose failed");
    std::cout << "PASS: Pad ScePadData layout, read/readstate and vibration\n";
}

void TestAudioPacingAndRing() {
    using namespace Core::Audio;
    AudioOutService audio;
    std::vector<int16_t> captured;
    audio.SetSink([&](const int16_t* samples, uint64_t frames, uint32_t channels,
                      uint32_t) {
        captured.insert(captured.end(), samples, samples + frames * channels);
    });
    audio.SetPacingEnabled(true);
    uint64_t now = 1'000'000;
    audio.SetClock([&]() { return now; });
    std::string error;
    const int32_t handle = audio.Open(0, 1, 0, 4, 8000, 0, error);
    Require(handle != 0, "paced audio open failed: " + error);
    const int16_t first[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    const int16_t second[8] = {9, 10, 11, 12, 13, 14, 15, 16};
    const int16_t third[8] = {17, 18, 19, 20, 21, 22, 23, 24};
    const int16_t fourth[8] = {25, 26, 27, 28, 29, 30, 31, 32};
    for (const int16_t* batch : {first, second, third, fourth}) {
        Require(audio.Output(handle, reinterpret_cast<const uint8_t*>(batch),
                             sizeof(first), error), "paced output failed: " + error);
    }
    now = 2'000'000;
    audio.PumpAt(now);
    Require(captured == std::vector<int16_t>({1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16}),
            "paced pump did not release exactly one 1 ms frame batch");
    now = 3'000'000;
    audio.PumpAt(now);
    Require(captured == std::vector<int16_t>({1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,
                                              17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32}),
            "second paced pump did not preserve ordered samples");
    now = 4'000'000;
    audio.PumpAt(now);
    AudioOutPortState state;
    Require(audio.GetPortState(handle, state, error),
            "could not read paced port state: " + error);
    Require(state.underruns == 1 && state.bufferedFrames == 0,
            "paced underrun was not counted");

    AudioOutService paused;
    std::vector<int16_t> pausedCapture;
    paused.SetSink([&](const int16_t* samples, uint64_t frames, uint32_t channels,
                       uint32_t) {
        pausedCapture.assign(samples, samples + frames * channels);
    });
    paused.SetPacingEnabled(true);
    now = 10;
    paused.SetClock([&]() { return now; });
    const int32_t pausedHandle = paused.Open(0, 1, 0, 4, 8000, 0, error);
    Require(pausedHandle != 0, "paused audio open failed: " + error);
    Require(paused.Output(pausedHandle, reinterpret_cast<const uint8_t*>(first),
                          sizeof(first), error), "paused enqueue failed: " + error);
    Require(paused.SetPaused(pausedHandle, true, error),
            "SetPaused(true) failed: " + error);
    now = 20'000'000;
    paused.PumpAt(now);
    Require(pausedCapture.empty(), "paused port released samples");
    Require(paused.SetPaused(pausedHandle, false, error),
            "SetPaused(false) failed: " + error);
    now = 21'000'000;
    paused.PumpAt(now);
    now = 22'000'000;
    paused.PumpAt(now);
    Require(pausedCapture == std::vector<int16_t>({1,2,3,4,5,6,7,8}),
            "resumed port did not release its queued frames");

    AudioOutService overrun;
    overrun.SetPacingEnabled(true);
    now = 1;
    overrun.SetClock([&]() { return now; });
    const int32_t overrunHandle = overrun.Open(0, 1, 0, 4, 8000, 0, error);
    Require(overrunHandle != 0, "overrun audio open failed: " + error);
    for (int i = 0; i < 100; ++i) {
        Require(overrun.Output(overrunHandle, reinterpret_cast<const uint8_t*>(first),
                               sizeof(first), error), "overrun fill failed: " + error);
    }
    Require(!overrun.Output(overrunHandle, reinterpret_cast<const uint8_t*>(first),
                            sizeof(first), error),
            "bounded ring accepted an overrun batch");
    Require(overrun.Stats().overruns == 1,
            "overrun was not counted exactly once");
    AudioOutPortState overrunState;
    Require(overrun.GetPortState(overrunHandle, overrunState, error) &&
                overrunState.overruns == 1 &&
                overrunState.bufferedFrames == overrunState.capacityFrames,
            "overrun did not leave the bounded ring full");

    AudioOutService failing;
    failing.SetSinkChecked([](const int16_t*, uint64_t, uint32_t, uint32_t) {
        return false;
    });
    const int32_t failingHandle = failing.Open(0, 1, 0, 4, 8000, 0, error);
    Require(failingHandle != 0, "device-failure audio open failed: " + error);
    Require(failing.Output(failingHandle, reinterpret_cast<const uint8_t*>(first),
                           sizeof(first), error), "device-failure output failed early");
    Require(failing.Stats().sinkFailures == 1,
            "failed checked sink was not counted");

    AudioOutService cancelled;
    const int32_t cancelledHandle = cancelled.Open(0, 1, 0, 4, 8000, 0, error);
    Require(cancelledHandle != 0, "cancelled audio open failed: " + error);
    auto token = std::make_shared<std::atomic_bool>(true);
    cancelled.SetCancellationToken(token);
    Require(!cancelled.Output(cancelledHandle, reinterpret_cast<const uint8_t*>(first),
                              sizeof(first), error) &&
                error.find("cancelled") != std::string::npos,
            "cancelled audio enqueue was accepted");

    AudioOutPortState closedState;
    Require(failing.Close(failingHandle, error),
            "audio close failed: " + error);
    Require(!failing.GetPortState(failingHandle, closedState, error),
            "closed audio port remained visible");
    std::cout << "PASS: audio ring pacing, underrun/overrun, pause, cancellation and sink failure\n";
}

void TestPadControllerIsolation() {
    using namespace Core::Pad;
    PadService pad;
    uint64_t now = 100;
    pad.SetClock([&]() { return now; });
    std::string error;
    const int32_t zero = pad.Open(0, 0, 0, 0, error);
    const int32_t zeroAlias = pad.Open(1, 0, 0, 0, error);
    const int32_t one = pad.Open(0, 0, 1, 0, error);
    Require(zero != 0 && zeroAlias != 0 && one != 0,
            "per-index pad open failed: " + error);

    PadState first;
    first.buttons = Button::Cross;
    first.leftStickX = 255;
    first.leftStickY = 0;
    first.timestamp = 0; // filled from the injected clock
    Require(pad.SetControllerState(0, first, error),
            "controller 0 state failed: " + error);
    PadState second;
    second.buttons = Button::Circle;
    second.rightStickX = 0;
    second.timestamp = 777;
    Require(pad.SetControllerState(1, second, error),
            "controller 1 state failed: " + error);

    PadState readZero, readAlias, readOne;
    Require(pad.ReadState(zero, readZero, error) &&
                pad.ReadState(zeroAlias, readAlias, error) &&
                pad.ReadState(one, readOne, error),
            "per-index pad read failed: " + error);
    Require(readZero.buttons == Button::Cross && readZero.timestamp == 100 &&
                readAlias.timestamp == 100,
            "sessions sharing an index did not observe one timestamped state");
    Require(readOne.buttons == Button::Circle && readOne.timestamp == 777,
            "controller index 1 state leaked into controller index 0");

    Require(pad.SetConnected(0, false, error), "controller 0 disconnect failed");
    Require(pad.ReadState(zero, readZero, error) && !readZero.connected &&
                readZero.buttons == 0 && readZero.leftStickX == 128 &&
                readZero.leftStickY == 128,
            "disconnect did not neutralise controller 0");
    Require(pad.ReadState(one, readOne, error) && readOne.connected &&
                readOne.buttons == Button::Circle,
            "controller 1 was disconnected with controller 0");
    Require(pad.SetConnected(0, true, error), "controller 0 reconnect failed");

    PadVibration rumble;
    uint32_t rumbleIndex = 99;
    pad.SetVibrationSink([&](uint32_t index, uint8_t large, uint8_t small) {
        rumbleIndex = index;
        rumble.largeMotor = large;
        rumble.smallMotor = small;
    });
    Require(pad.SetVibration(zero, 0xAA, 0x55, error),
            "per-controller vibration failed: " + error);
    Require(rumbleIndex == 0 && rumble.largeMotor == 0xAA &&
                rumble.smallMotor == 0x55,
            "vibration sink did not receive controller index and motors");
    PadVibration zeroVibration, oneVibration;
    Require(pad.GetVibration(zero, zeroVibration, error) &&
                pad.GetVibration(one, oneVibration, error),
            "per-controller vibration read failed");
    Require(zeroVibration.largeMotor == 0xAA &&
                oneVibration.largeMotor == 0 && oneVibration.smallMotor == 0,
            "vibration leaked between controller indices");
    Require(!pad.SetControllerState(8, first, error),
            "out-of-range controller index was accepted");
    Require(pad.Stats().disconnects == 1,
            "disconnect count was not recorded");
    std::cout << "PASS: pad per-index state, deadzone, disconnect and vibration isolation\n";
}

} // namespace

int main() {
    try {
        TestAudioOut();
        TestPad();
        TestAudioPacingAndRing();
        TestPadControllerIsolation();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: audio/pad acceptance: " << error.what() << '\n';
        return 1;
    }
}
