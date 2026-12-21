// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "pad_service.h"

#include <cstring>

namespace Layra::Core::Pad {

uint8_t PadService::ApplyDeadzone(uint8_t value) {
    const int delta = static_cast<int>(value) - 128;
    return delta >= -static_cast<int>(kDeadzone) &&
           delta <= static_cast<int>(kDeadzone)
        ? 128
        : value;
}

PadState PadService::Normalize(PadState state) {
    state.leftStickX = ApplyDeadzone(state.leftStickX);
    state.leftStickY = ApplyDeadzone(state.leftStickY);
    state.rightStickX = ApplyDeadzone(state.rightStickX);
    state.rightStickY = ApplyDeadzone(state.rightStickY);
    return state;
}

bool PadService::SetControllerStateLocked(uint32_t index, PadState state,
                                          std::string& error) {
    (void)error;
    if (!state.connected) {
        state = {};
        state.connected = false;
    }
    state = Normalize(state);
    if (state.timestamp == 0 && clock_) state.timestamp = clock_();
    controllers_[index] = state;
    return true;
}

PadState PadService::ControllerStateLocked(uint32_t index) const {
    const auto found = controllers_.find(index);
    return found != controllers_.end() ? found->second : PadState{};
}

int32_t PadService::Open(uint32_t userId, uint32_t type, uint32_t index,
                         uint32_t param, std::string& error) {
    error.clear();
    (void)param;
    if (type > 2) {
        error = "Pad type must be 0..2.";
        return 0;
    }
    if (index > 7) {
        error = "Pad index must be 0..7.";
        return 0;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    Session session;
    session.handle = nextHandle_++;
    if (nextHandle_ <= 0) nextHandle_ = kFirstHandle;
    session.userId = userId;
    session.type = type;
    session.index = index;
    sessions_[session.handle] = session;
    controllers_.try_emplace(index, PadState{});
    vibrations_.try_emplace(index, PadVibration{});
    ++stats_.sessionsOpened;
    return session.handle;
}

bool PadService::Close(int32_t handle, std::string& error) {
    error.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    if (sessions_.erase(handle) == 0) {
        error = "Pad handle was not found.";
        return false;
    }
    return true;
}

bool PadService::ReadState(int32_t handle, PadState& state,
                           std::string& error) const {
    error.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = sessions_.find(handle);
    if (found == sessions_.end()) {
        error = "Pad handle was not found.";
        return false;
    }
    state = ControllerStateLocked(found->second.index);
    ++stats_.reads;
    return true;
}

bool PadService::SetState(int32_t handle, PadState state, std::string& error) {
    error.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = sessions_.find(handle);
    if (found == sessions_.end()) {
        error = "Pad handle was not found.";
        return false;
    }
    return SetControllerStateLocked(found->second.index, state, error);
}

bool PadService::SetControllerState(uint32_t index, PadState state,
                                    std::string& error) {
    error.clear();
    if (index > 7) {
        error = "Pad index must be 0..7.";
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    return SetControllerStateLocked(index, state, error);
}

bool PadService::SetConnected(uint32_t index, bool connected,
                              std::string& error) {
    error.clear();
    if (index > 7) {
        error = "Pad index must be 0..7.";
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    PadState& state = controllers_[index];
    const bool wasConnected = state.connected;
    if (connected) {
        state.connected = true;
        if (state.timestamp == 0 && clock_) state.timestamp = clock_();
    } else {
        state = {};
        state.connected = false;
        if (clock_) state.timestamp = clock_();
        if (wasConnected) ++stats_.disconnects;
    }
    return true;
}

bool PadService::GetControllerState(uint32_t index, PadState& state,
                                    std::string& error) const {
    error.clear();
    if (index > 7) {
        error = "Pad index must be 0..7.";
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    state = ControllerStateLocked(index);
    return true;
}

bool PadService::SetVibration(int32_t handle, uint8_t largeMotor,
                              uint8_t smallMotor, std::string& error) {
    error.clear();
    VibrationSink sink;
    uint32_t index = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = sessions_.find(handle);
        if (found == sessions_.end()) {
            error = "Pad handle was not found.";
            return false;
        }
        index = found->second.index;
        vibrations_[index].largeMotor = largeMotor;
        vibrations_[index].smallMotor = smallMotor;
        ++stats_.vibrations;
        sink = vibrationSink_;
    }
    // Host rumble APIs must not be called while the service lock is held.
    if (sink) sink(index, largeMotor, smallMotor);
    return true;
}

bool PadService::GetVibration(int32_t handle, PadVibration& vibration,
                              std::string& error) const {
    error.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = sessions_.find(handle);
    if (found == sessions_.end()) {
        error = "Pad handle was not found.";
        return false;
    }
    const auto vibrationFound = vibrations_.find(found->second.index);
    vibration = vibrationFound != vibrations_.end()
        ? vibrationFound->second : PadVibration{};
    return true;
}

bool PadService::SetLightBar(int32_t handle, uint8_t red, uint8_t green,
                             uint8_t blue, std::string& error) {
    error.clear();
    (void)red; (void)green; (void)blue;
    std::lock_guard<std::mutex> lock(mutex_);
    if (sessions_.find(handle) == sessions_.end()) {
        error = "Pad handle was not found.";
        return false;
    }
    return true;
}

bool PadService::ResetLightBar(int32_t handle, std::string& error) {
    return SetLightBar(handle, 0, 0, 0, error);
}

void PadService::Serialize(const PadState& state, uint8_t* out, size_t size) {
    if (out == nullptr || size < kPadDataSize) return;
    std::memset(out, 0, size);
    const auto put32 = [out](size_t offset, uint32_t value) {
        std::memcpy(out + offset, &value, sizeof(value));
    };
    const auto put64 = [out](size_t offset, uint64_t value) {
        std::memcpy(out + offset, &value, sizeof(value));
    };
    put32(0x00, state.buttons);
    out[0x04] = state.leftStickX;
    out[0x05] = state.leftStickY;
    out[0x06] = state.rightStickX;
    out[0x07] = state.rightStickY;
    out[0x08] = state.leftTrigger;
    out[0x09] = state.rightTrigger;
    out[0x4C] = state.connected ? 1 : 0;
    put64(0x50, state.timestamp);
}

void PadService::SetClock(Clock clock) {
    std::lock_guard<std::mutex> lock(mutex_);
    clock_ = std::move(clock);
}

void PadService::SetVibrationSink(VibrationSink sink) {
    std::lock_guard<std::mutex> lock(mutex_);
    vibrationSink_ = std::move(sink);
}

void PadService::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    sessions_.clear();
    controllers_.clear();
    vibrations_.clear();
    stats_ = {};
    nextHandle_ = kFirstHandle;
}

PadStats PadService::Stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

} // namespace Layra::Core::Pad
