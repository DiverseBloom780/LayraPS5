// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Runtime-owned controller sessions and the ScePadData wire layout. The GUI
// feeds SDL gamepad state in; tests drive the same seam synthetically. HLE
// exports only serialize this state into guest memory. Controller state is
// keyed by the physical/logical controller index, so every session opened for
// that index observes one consistent state.

#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <utility>

namespace Layra::Core::Pad {

/// SCE_PAD_BUTTON bits as serialized in ScePadData.buttons.
namespace Button {
constexpr uint32_t Share = 0x00000001u;
constexpr uint32_t L3 = 0x00000002u;
constexpr uint32_t R3 = 0x00000004u;
constexpr uint32_t Options = 0x00000008u;
constexpr uint32_t Up = 0x00000010u;
constexpr uint32_t Right = 0x00000020u;
constexpr uint32_t Down = 0x00000040u;
constexpr uint32_t Left = 0x00000080u;
constexpr uint32_t L2 = 0x00000100u;
constexpr uint32_t R2 = 0x00000200u;
constexpr uint32_t L1 = 0x00000400u;
constexpr uint32_t R1 = 0x00000800u;
constexpr uint32_t Triangle = 0x00001000u;
constexpr uint32_t Circle = 0x00002000u;
constexpr uint32_t Cross = 0x00004000u;
constexpr uint32_t Square = 0x00008000u;
constexpr uint32_t TouchPad = 0x00100000u;
} // namespace Button

struct PadTouchPoint {
    bool active = false;
    uint8_t id = 0;
    uint16_t x = 0;
    uint16_t y = 0;
};

struct PadState {
    uint32_t buttons = 0;
    uint8_t leftStickX = 128;
    uint8_t leftStickY = 128;
    uint8_t rightStickX = 128;
    uint8_t rightStickY = 128;
    uint8_t leftTrigger = 0;
    uint8_t rightTrigger = 0;
    bool connected = true;
    uint64_t timestamp = 0;
    std::array<PadTouchPoint, 2> touches{};
};

struct PadVibration {
    uint8_t largeMotor = 0;
    uint8_t smallMotor = 0;
};

struct PadLightBar {
    uint8_t red = 0;
    uint8_t green = 0;
    uint8_t blue = 0;
};

struct PadSessionInfo {
    uint32_t userId = 0;
    uint32_t type = 0;
    uint32_t index = 0;
    bool connected = true;
    bool motionSensorEnabled = true;
};

struct PadStats {
    uint64_t sessionsOpened = 0;
    uint64_t reads = 0;
    uint64_t vibrations = 0;
    uint64_t disconnects = 0;
};

class PadService {
public:
    using Clock = std::function<uint64_t()>;
    using VibrationSink = std::function<void(uint32_t index, uint8_t largeMotor,
                                             uint8_t smallMotor)>;
    using LightBarSink = std::function<void(uint32_t index, uint8_t red,
                                            uint8_t green, uint8_t blue)>;

    static constexpr size_t kPadDataSize = 0x78;
    static constexpr int32_t kFirstHandle = 1;
    static constexpr uint8_t kDeadzone = 8;

    int32_t Open(uint32_t userId, uint32_t type, uint32_t index, uint32_t param,
                 std::string& error);
    bool Close(int32_t handle, std::string& error);
    /// Returns the first open session handle for the port, or 0 if none.
    int32_t GetHandle(uint32_t userId, uint32_t type, uint32_t index,
                      std::string& error) const;
    bool GetSessionInfo(int32_t handle, PadSessionInfo& info,
                        std::string& error) const;
    bool ReadState(int32_t handle, PadState& state, std::string& error) const;
    bool SetVibration(int32_t handle, uint8_t largeMotor, uint8_t smallMotor,
                      std::string& error);
    bool SetMotionSensorState(int32_t handle, bool enabled, std::string& error);
    bool SetLightBar(int32_t handle, uint8_t red, uint8_t green, uint8_t blue,
                     std::string& error);
    bool ResetLightBar(int32_t handle, std::string& error);

    /// Host/GUI seam. Applies the configured deadzone to both sticks before
    /// storing the state so every guest read sees the same values.
    bool SetState(int32_t handle, PadState state, std::string& error);
    /// Per-controller host seam used by the SDL polling loop and by tests that
    /// intentionally have no guest session yet. Applies the same deadzone as
    /// SetState and updates every session with the matching index.
    bool SetControllerState(uint32_t index, PadState state, std::string& error);
    bool SetConnected(uint32_t index, bool connected, std::string& error);
    bool GetControllerState(uint32_t index, PadState& state,
                            std::string& error) const;
    bool GetVibration(int32_t handle, PadVibration& vibration,
                      std::string& error) const;
    bool GetLightBar(int32_t handle, PadLightBar& lightBar,
                     std::string& error) const;

    void SetClock(Clock clock);
    void SetVibrationSink(VibrationSink sink);
    void SetLightBarSink(LightBarSink sink);

    /// Serializes the exact 0x78-byte ScePadData layout:
    ///   buttons 0x00, sticks 0x04..0x07, L2/R2 0x08/0x09,
    ///   orientation w 0x18, touch count 0x34, touches 0x3C/0x44,
    ///   connected 0x4C, timestamp 0x50, connected count 0x68.
    static void Serialize(const PadState& state, uint8_t* out,
                          size_t size);
    static uint8_t ApplyDeadzone(uint8_t value);

    void Reset();
    PadStats Stats() const;

private:
    struct Session {
        int32_t handle = 0;
        uint32_t userId = 0;
        uint32_t type = 0;
        uint32_t index = 0;
        bool motionSensorEnabled = true;
    };

    static PadState Normalize(PadState state);
    bool SetControllerStateLocked(uint32_t index, PadState state,
                                  std::string& error);
    PadState ControllerStateLocked(uint32_t index) const;

    mutable std::mutex mutex_;
    std::map<int32_t, Session> sessions_;
    std::map<uint32_t, PadState> controllers_;
    std::map<uint32_t, PadVibration> vibrations_;
    std::map<uint32_t, PadLightBar> lightBars_;
    int32_t nextHandle_ = kFirstHandle;
    mutable PadStats stats_;
    Clock clock_;
    VibrationSink vibrationSink_;
    LightBarSink lightBarSink_;
};

} // namespace Layra::Core::Pad
