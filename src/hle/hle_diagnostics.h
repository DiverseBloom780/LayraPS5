// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "../logging/log.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace Layra::HLE {

enum class HleDiagnostic : uint32_t {
    Registration = 1u << 0,
    ImportResolution = 1u << 1,
    Unsupported = 1u << 2,
    InvalidGuestPointer = 1u << 3,
    HandlerFailure = 1u << 4,
    DispatchFailure = 1u << 5,
    ThreadLifecycle = 1u << 6,
    Synchronization = 1u << 7,
};

/// Process-wide diagnostic filters; enabled by default and configurable by the frontend.
class HleDiagnostics {
public:
    using DiagnosticSink = std::function<void(HleDiagnostic, const std::string&, bool)>;

    static bool Enabled(HleDiagnostic category) {
        return (Mask().load() & static_cast<uint32_t>(category)) != 0;
    }

    static void SetEnabled(HleDiagnostic category, bool enabled) {
        const uint32_t bit = static_cast<uint32_t>(category);
        if (enabled) Mask().fetch_or(bit);
        else Mask().fetch_and(~bit);
    }

    /// Installs a process-wide observer used by the headless diagnostic session.
    /// The token must be removed by the owner; sinks are invoked outside the
    /// registry lock and their exceptions are contained so diagnostics can never
    /// change guest execution control flow.
    static uint64_t AddSink(DiagnosticSink sink) {
        if (!sink) return 0;
        std::lock_guard<std::mutex> lock(Sinks().mutex);
        const uint64_t token = Sinks().nextToken++;
        Sinks().sinks.emplace(token, std::move(sink));
        return token;
    }

    static void RemoveSink(uint64_t token) {
        if (token == 0) return;
        std::lock_guard<std::mutex> lock(Sinks().mutex);
        Sinks().sinks.erase(token);
    }

    static void Write(HleDiagnostic category, const std::string& message, bool error = false) {
        if (!Enabled(category)) return;
        if (error) LOG_ERROR("HLE", message);
        else LOG_WARNING("HLE", message);
        Publish(category, message, error);
    }

    static void WriteInfo(HleDiagnostic category, const std::string& message) {
        if (!Enabled(category)) return;
        LOG_INFO("HLE", message);
        Publish(category, message, false);
    }

private:
    struct SinkRegistry {
        std::mutex mutex;
        std::unordered_map<uint64_t, DiagnosticSink> sinks;
        uint64_t nextToken = 1;
    };

    static SinkRegistry& Sinks() {
        static SinkRegistry registry;
        return registry;
    }

    static std::atomic<uint32_t>& Mask() {
        static std::atomic<uint32_t> mask{0xFFFFFFFFu};
        return mask;
    }

    static void Publish(HleDiagnostic category, const std::string& message, bool error) {
        std::vector<DiagnosticSink> sinks;
        {
            std::lock_guard<std::mutex> lock(Sinks().mutex);
            sinks.reserve(Sinks().sinks.size());
            for (const auto& [token, sink] : Sinks().sinks) {
                (void)token;
                sinks.push_back(sink);
            }
        }
        for (const auto& sink : sinks) {
            try { sink(category, message, error); }
            catch (...) { /* Diagnostics must not alter HLE dispatch. */ }
        }
    }
};

} // namespace Layra::HLE
