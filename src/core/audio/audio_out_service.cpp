// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "audio_out_service.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace Layra::Core::Audio {
namespace {
constexpr uint64_t kNanosecondsPerSecond = 1'000'000'000ULL;
constexpr uint32_t kMinimumRingFrames = 64;
} // namespace

uint32_t AudioOutService::ChannelsForType(uint32_t type) {
    switch (type) {
    case 0: return 1;
    case 1: return 2;
    case 2: return 8;
    default: return 0;
    }
}

bool AudioOutService::FormatIsFloat(uint32_t param) {
    return (param & 1u) != 0;
}

int32_t AudioOutService::Open(uint32_t userId, uint32_t type, uint32_t index,
                              uint32_t length, uint32_t sampleRate,
                              uint32_t param, std::string& error) {
    error.clear();
    const uint32_t channels = ChannelsForType(type);
    if (channels == 0) {
        error = "AudioOut port type must be 0 (mono), 1 (stereo) or 2 (8ch).";
        return 0;
    }
    if (length == 0 || length > kMaximumFrames) {
        error = "AudioOut frame length is outside the supported range.";
        return 0;
    }
    if (sampleRate < 8000 || sampleRate > 192000) {
        error = "AudioOut sample rate is outside 8000..192000 Hz.";
        return 0;
    }
    if (index > 7) {
        error = "AudioOut port index must be 0..7.";
        return 0;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    Port port;
    port.handle = nextHandle_++;
    if (nextHandle_ <= 0) nextHandle_ = kFirstHandle;
    port.userId = userId;
    port.type = type;
    port.index = index;
    port.length = length;
    port.sampleRate = sampleRate;
    port.param = param;
    port.channels = channels;
    // Keep at least 50 ms of audio queued for pacing. The configured guest
    // length is often only a few frames and is not a useful host ring size.
    const uint64_t requested = (std::max)(static_cast<uint64_t>(length),
        (std::max)(static_cast<uint64_t>(kMinimumRingFrames),
                   static_cast<uint64_t>(sampleRate) / 20));
    port.capacityFrames = (std::min)(requested,
        static_cast<uint64_t>(kMaximumFrames));
    port.ring.assign(static_cast<size_t>(port.capacityFrames) * channels, 0);
    ports_[port.handle] = std::move(port);
    ++stats_.portsOpened;
    return ports_[port.handle].handle;
}

bool AudioOutService::Close(int32_t handle, std::string& error) {
    error.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = ports_.find(handle);
    if (found == ports_.end()) {
        error = "AudioOut port handle was not found.";
        return false;
    }
    ports_.erase(found);
    return true;
}

bool AudioOutService::IsCancelled() const {
    return cancellationToken_ &&
        cancellationToken_->load(std::memory_order_acquire);
}

bool AudioOutService::EnqueueLocked(Port& port, const int16_t* samples,
                                    uint64_t frames, std::string& error) {
    const uint64_t freeFrames = port.capacityFrames - port.bufferedFrames;
    if (frames > freeFrames) {
        ++port.overruns;
        ++stats_.overruns;
        error = "AudioOut ring buffer is full.";
        return false;
    }
    const uint64_t writeFrame = (port.readFrame + port.bufferedFrames) %
        port.capacityFrames;
    const size_t firstFrames = static_cast<size_t>((std::min)(
        frames, port.capacityFrames - writeFrame));
    std::memcpy(port.ring.data() + writeFrame * port.channels, samples,
                firstFrames * port.channels * sizeof(int16_t));
    if (firstFrames < frames) {
        std::memcpy(port.ring.data(), samples + firstFrames * port.channels,
                    (frames - firstFrames) * port.channels * sizeof(int16_t));
    }
    port.bufferedFrames += frames;
    port.framesOutput += frames;
    return true;
}

std::vector<int16_t> AudioOutService::TakeAvailableLocked(Port& port,
                                                           uint64_t frames) {
    const uint64_t take = (std::min)(frames, port.bufferedFrames);
    const size_t count = static_cast<size_t>(take) * port.channels;
    std::vector<int16_t> result(count);
    if (count == 0) return result;
    const size_t firstFrames = static_cast<size_t>((std::min)(
        take, port.capacityFrames - port.readFrame));
    std::memcpy(result.data(), port.ring.data() + port.readFrame * port.channels,
                firstFrames * port.channels * sizeof(int16_t));
    if (firstFrames < take) {
        std::memcpy(result.data() + firstFrames * port.channels, port.ring.data(),
                    (take - firstFrames) * port.channels * sizeof(int16_t));
    }
    port.readFrame = (port.readFrame + take) % port.capacityFrames;
    port.bufferedFrames -= take;
    return result;
}

void AudioOutService::Deliver(const int16_t* samples, uint64_t frames,
                              uint32_t channels, uint32_t sampleRate) {
    Sink sink;
    CheckedSink checked;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        sink = sink_;
        checked = checkedSink_;
    }
    if (sink) {
        sink(samples, frames, channels, sampleRate);
    } else if (checked) {
        if (!checked(samples, frames, channels, sampleRate)) {
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.sinkFailures;
        }
    }
}

bool AudioOutService::Output(int32_t handle, const uint8_t* data, size_t bytes,
                             std::string& error) {
    error.clear();
    std::vector<int16_t> converted;
    std::vector<int16_t> immediate;
    uint32_t channels = 0;
    uint32_t sampleRate = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (IsCancelled()) {
            error = "AudioOut output was cancelled.";
            return false;
        }
        const auto found = ports_.find(handle);
        if (found == ports_.end()) {
            error = "AudioOut port handle was not found.";
            return false;
        }
        Port& port = found->second;
        const bool floating = FormatIsFloat(port.param);
        const size_t bytesPerSample = floating ? sizeof(float) : sizeof(int16_t);
        const size_t frameBytes = bytesPerSample * port.channels;
        if (data == nullptr || bytes == 0 || bytes % frameBytes != 0) {
            error = "AudioOut output must contain whole interleaved frames.";
            return false;
        }
        const uint64_t frames = bytes / frameBytes;
        if (frames > port.length) {
            error = "AudioOut output exceeds the port's configured frame length.";
            return false;
        }
        channels = port.channels;
        sampleRate = port.sampleRate;
        if (floating) {
            converted.resize(static_cast<size_t>(frames) * channels);
            for (size_t index = 0; index < frames * channels; ++index) {
                float value = 0.0f;
                std::memcpy(&value, data + index * sizeof(float), sizeof(value));
                value = (std::max)(-1.0f, (std::min)(1.0f, value));
                const long scaled = std::lround(value * 32767.0f);
                converted[index] = static_cast<int16_t>((std::max)(
                    -32768L, (std::min)(32767L, scaled)));
            }
            ++stats_.conversions;
        } else {
            const int16_t* source = reinterpret_cast<const int16_t*>(data);
            converted.assign(source, source + frames * channels);
        }
        if (!EnqueueLocked(port, converted.data(), frames, error)) return false;
        ++stats_.outputs;
        stats_.framesSubmitted += frames;
        if (!pacingEnabled_ && !port.paused) {
            immediate = TakeAvailableLocked(port, port.bufferedFrames);
        } else if (pacingEnabled_ && port.lastPumpNanos == 0 && clock_) {
            port.lastPumpNanos = clock_();
        }
    }
    // The sink is invoked without the service mutex so a host callback can
    // safely query port state or close a device.
    if (!immediate.empty()) Deliver(immediate.data(), immediate.size() / channels,
                                    channels, sampleRate);
    return true;
}

void AudioOutService::PumpAt(uint64_t nowNanos) {
    struct Delivery {
        std::vector<int16_t> samples;
        uint32_t channels = 0;
        uint32_t sampleRate = 0;
    };
    std::vector<Delivery> deliveries;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!pacingEnabled_) return;
        ++stats_.pumpCalls;
        for (auto& [handle, port] : ports_) {
            (void)handle;
            if (port.paused) {
                port.lastPumpNanos = nowNanos;
                port.pendingFrames = 0.0;
                continue;
            }
            if (port.lastPumpNanos == 0) {
                port.lastPumpNanos = nowNanos;
                continue;
            }
            if (nowNanos <= port.lastPumpNanos) continue;
            const uint64_t elapsed = nowNanos - port.lastPumpNanos;
            port.lastPumpNanos = nowNanos;
            const double exact = port.pendingFrames +
                static_cast<double>(elapsed) *
                static_cast<double>(port.sampleRate) /
                static_cast<double>(kNanosecondsPerSecond);
            uint64_t due = static_cast<uint64_t>(exact);
            port.pendingFrames = exact - static_cast<double>(due);
            if (due == 0) continue;
            const uint64_t available = port.bufferedFrames;
            const uint64_t send = (std::min)(due, available);
            if (send < due) {
                ++port.underruns;
                ++stats_.underruns;
            }
            if (send == 0) continue;
            Delivery delivery;
            delivery.channels = port.channels;
            delivery.sampleRate = port.sampleRate;
            delivery.samples = TakeAvailableLocked(port, send);
            deliveries.push_back(std::move(delivery));
        }
    }
    for (const Delivery& delivery : deliveries) {
        if (!delivery.samples.empty()) {
            Deliver(delivery.samples.data(), delivery.samples.size() /
                    delivery.channels, delivery.channels, delivery.sampleRate);
        }
    }
}

void AudioOutService::Pump() {
    uint64_t now = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (clock_) now = clock_();
    }
    PumpAt(now);
}

bool AudioOutService::SetPaused(int32_t handle, bool paused, std::string& error) {
    error.clear();
    std::vector<int16_t> immediate;
    uint32_t channels = 0;
    uint32_t sampleRate = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = ports_.find(handle);
        if (found == ports_.end()) {
            error = "AudioOut port handle was not found.";
            return false;
        }
        Port& port = found->second;
        port.paused = paused;
        port.lastPumpNanos = 0;
        port.pendingFrames = 0.0;
        if (!paused && !pacingEnabled_) {
            channels = port.channels;
            sampleRate = port.sampleRate;
            immediate = TakeAvailableLocked(port, port.bufferedFrames);
        }
    }
    if (!immediate.empty())
        Deliver(immediate.data(), immediate.size() / channels, channels, sampleRate);
    return true;
}

bool AudioOutService::GetPortState(int32_t handle, AudioOutPortState& state,
                                   std::string& error) const {
    error.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = ports_.find(handle);
    if (found == ports_.end()) {
        error = "AudioOut port handle was not found.";
        return false;
    }
    const Port& port = found->second;
    state.channels = port.channels;
    state.sampleRate = port.sampleRate;
    state.framesOutput = port.framesOutput;
    state.length = port.length;
    state.floatFormat = FormatIsFloat(port.param);
    state.open = true;
    state.bufferedFrames = port.bufferedFrames;
    state.capacityFrames = port.capacityFrames;
    state.underruns = port.underruns;
    state.overruns = port.overruns;
    state.paused = port.paused;
    return true;
}

void AudioOutService::SetSink(Sink sink) {
    std::lock_guard<std::mutex> lock(mutex_);
    sink_ = std::move(sink);
    checkedSink_ = {};
}

void AudioOutService::SetSinkChecked(CheckedSink sink) {
    std::lock_guard<std::mutex> lock(mutex_);
    checkedSink_ = std::move(sink);
    sink_ = {};
}

void AudioOutService::SetPacingEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    pacingEnabled_ = enabled;
    for (auto& [handle, port] : ports_) {
        (void)handle;
        port.lastPumpNanos = 0;
        port.pendingFrames = 0.0;
    }
}

void AudioOutService::SetClock(Clock clock) {
    std::lock_guard<std::mutex> lock(mutex_);
    clock_ = std::move(clock);
    for (auto& [handle, port] : ports_) {
        (void)handle;
        port.lastPumpNanos = 0;
        port.pendingFrames = 0.0;
    }
}

void AudioOutService::SetCancellationToken(
    std::shared_ptr<std::atomic_bool> token) {
    std::lock_guard<std::mutex> lock(mutex_);
    cancellationToken_ = std::move(token);
}

void AudioOutService::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    ports_.clear();
    stats_ = {};
    nextHandle_ = kFirstHandle;
}

AudioOutStats AudioOutService::Stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

} // namespace Layra::Core::Audio
