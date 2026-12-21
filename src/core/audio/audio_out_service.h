// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Runtime-owned AudioOut port state. The HLE exports never touch a host audio
// device directly; a sink (SDL3 in the GUI, a capture sink in tests) receives
// interleaved S16 frames. The channel/format mapping is the synthetic subset
// documented below and is not a claim about every retail port type:
//   type:  0 = mono, 1 = stereo, 2 = 8 channels
//   param: 0 = signed 16-bit, 1 = 32-bit float
//
// PCM is accumulated in a bounded per-port ring. With pacing disabled (the
// default, used by HLE-only tests) an Output drains the ring immediately and
// preserves the historical synchronous sink behaviour. With pacing enabled the
// host pump releases frames according to the configured sample rate.

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace Layra::Core::Audio {

struct AudioOutPortState {
    uint32_t channels = 0;
    uint32_t sampleRate = 0;
    uint64_t framesOutput = 0;
    uint32_t length = 0;
    bool floatFormat = false;
    bool open = false;
    uint64_t bufferedFrames = 0;
    uint64_t capacityFrames = 0;
    uint64_t underruns = 0;
    uint64_t overruns = 0;
    bool paused = false;
};

struct AudioOutStats {
    uint64_t portsOpened = 0;
    uint64_t outputs = 0;
    uint64_t framesSubmitted = 0;
    uint64_t conversions = 0;
    uint64_t underruns = 0;
    uint64_t overruns = 0;
    uint64_t sinkFailures = 0;
    uint64_t pumpCalls = 0;
};

/// Small adapter that turns a host sink into a checked submit operation. The
/// GUI uses the checked form so a lost SDL audio device can be reported back
/// to the service and counted.
class AudioSinkAdapter {
public:
    using CheckedSink = std::function<bool(const int16_t* interleaved,
                                           uint64_t frames, uint32_t channels,
                                           uint32_t sampleRate)>;
    AudioSinkAdapter() = default;
    explicit AudioSinkAdapter(CheckedSink sink) : sink_(std::move(sink)) {}
    void SetSink(CheckedSink sink) { sink_ = std::move(sink); }
    bool Submit(const int16_t* interleaved, uint64_t frames, uint32_t channels,
                uint32_t sampleRate) {
        return sink_ ? sink_(interleaved, frames, channels, sampleRate) : false;
    }

private:
    CheckedSink sink_;
};

class AudioOutService {
public:
    using Sink = std::function<void(const int16_t* interleaved, uint64_t frames,
                                    uint32_t channels, uint32_t sampleRate)>;
    using CheckedSink = AudioSinkAdapter::CheckedSink;
    /// Monotonic nanoseconds. Tests inject a fake clock so pacing is exact.
    using Clock = std::function<uint64_t()>;

    static constexpr int32_t kFirstHandle = 1;
    static constexpr uint32_t kMaximumFrames = 0x40000;
    static constexpr uint32_t kMaximumChannels = 8;

    AudioOutService() = default;
    AudioOutService(const AudioOutService&) = delete;
    AudioOutService& operator=(const AudioOutService&) = delete;

    /// Opens a port. `type` selects the channel count and `param` the sample
    /// format as documented above. Returns 0 on failure.
    int32_t Open(uint32_t userId, uint32_t type, uint32_t index,
                 uint32_t length, uint32_t sampleRate, uint32_t param,
                 std::string& error);
    bool Close(int32_t handle, std::string& error);
    /// Submits `frames` frames of guest PCM starting at `data`. The caller is
    /// responsible for proving the guest range readable.
    bool Output(int32_t handle, const uint8_t* data, size_t bytes,
                std::string& error);
    bool GetPortState(int32_t handle, AudioOutPortState& state,
                      std::string& error) const;
    bool SetPaused(int32_t handle, bool paused, std::string& error);

    void SetSink(Sink sink);
    void SetSinkChecked(CheckedSink sink);
    void SetPacingEnabled(bool enabled);
    void SetClock(Clock clock);
    void SetCancellationToken(std::shared_ptr<std::atomic_bool> token);
    /// Releases frames due at the current clock. Safe to call every GUI frame.
    void Pump();
    /// Deterministic pump used by tests and by frontends that own their clock.
    void PumpAt(uint64_t nowNanos);

    void Reset();
    AudioOutStats Stats() const;
    static uint32_t ChannelsForType(uint32_t type);
    static bool FormatIsFloat(uint32_t param);

private:
    struct Port {
        int32_t handle = 0;
        uint32_t userId = 0;
        uint32_t type = 0;
        uint32_t index = 0;
        uint32_t length = 0;
        uint32_t sampleRate = 0;
        uint32_t param = 0;
        uint32_t channels = 0;
        uint64_t framesOutput = 0;
        std::vector<int16_t> ring;
        uint64_t readFrame = 0;
        uint64_t bufferedFrames = 0;
        uint64_t capacityFrames = 0;
        uint64_t lastPumpNanos = 0;
        double pendingFrames = 0.0;
        uint64_t underruns = 0;
        uint64_t overruns = 0;
        bool paused = false;
    };

    bool EnqueueLocked(Port& port, const int16_t* samples, uint64_t frames,
                       std::string& error);
    std::vector<int16_t> TakeAvailableLocked(Port& port, uint64_t frames);
    bool IsCancelled() const;
    void Deliver(const int16_t* samples, uint64_t frames, uint32_t channels,
                 uint32_t sampleRate);

    mutable std::mutex mutex_;
    std::map<int32_t, Port> ports_;
    int32_t nextHandle_ = kFirstHandle;
    Sink sink_;
    CheckedSink checkedSink_;
    Clock clock_;
    std::shared_ptr<std::atomic_bool> cancellationToken_;
    bool pacingEnabled_ = false;
    AudioOutStats stats_;
};

} // namespace Layra::Core::Audio
