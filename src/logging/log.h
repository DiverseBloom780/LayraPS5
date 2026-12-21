// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <vector>
#include <cstddef>
#include <mutex>
#include <functional>
#include <cstdint>
#include <chrono>
#include <cstdio>
#include <sstream>
#include <iomanip>

namespace Layra::Logging {

/// Log severity levels.
enum class LogLevel : uint8_t {
    Debug   = 0,
    Info    = 1,
    Warning = 2,
    Error   = 3,
};

/// A single log entry with timestamp, severity, category, and message.
struct LogEntry {
    LogLevel    level;
    std::string category;
    std::string message;
    std::string timestamp;
};

/// Thread-safe structured logger with dual output: stderr + in-memory ring buffer.
/// The ring buffer feeds the ImGui console panel.
class Log {
public:
    static constexpr size_t kMaxRingBufferSize = 8000;

    static Log& Instance() {
        static Log instance;
        return instance;
    }

    /// Write a log message.
    void Write(LogLevel level, const std::string& category, const std::string& message) {
        auto now = std::chrono::system_clock::now();
        auto time_t_now = std::chrono::system_clock::to_time_t(now);
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            now.time_since_epoch()) % 1000;

        std::tm tm_buf{};
#ifdef _WIN32
        localtime_s(&tm_buf, &time_t_now);
#else
        localtime_r(&time_t_now, &tm_buf);
#endif

        std::ostringstream ts;
        ts << std::put_time(&tm_buf, "%H:%M:%S") << '.'
           << std::setfill('0') << std::setw(3) << ms.count();

        LogEntry entry{level, category, message, ts.str()};

        // Write to stderr in SharpEmu format: [CATEGORY] message
        const char* levelStr = "";
        switch (level) {
            case LogLevel::Debug:   levelStr = "DBG"; break;
            case LogLevel::Info:    levelStr = "INF"; break;
            case LogLevel::Warning: levelStr = "WRN"; break;
            case LogLevel::Error:   levelStr = "ERR"; break;
        }
        fprintf(stderr, "[%s][%s][%s] %s\n",
            entry.timestamp.c_str(), levelStr, category.c_str(), message.c_str());

        // Store in ring buffer for GUI console
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ring_.push_back(std::move(entry));
            if (ring_.size() > kMaxRingBufferSize) {
                ring_.erase(ring_.begin());
            }
        }
    }

    /// Retrieve a snapshot of the ring buffer for the GUI.
    std::vector<LogEntry> Snapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return ring_;
    }

    /// Copy only the newest entries, for compact notification panels.
    std::vector<LogEntry> Tail(size_t count) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const size_t start = ring_.size() > count ? ring_.size() - count : 0;
        return std::vector<LogEntry>(ring_.begin() + static_cast<std::ptrdiff_t>(start), ring_.end());
    }

    /// Clear all log entries.
    void Clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        ring_.clear();
    }

    /// Get the number of entries currently in the ring buffer.
    size_t Count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return ring_.size();
    }

private:
    Log() = default;
    mutable std::mutex mutex_;
    std::vector<LogEntry> ring_;
};

// Convenience macros matching SharpEmu's [CATEGORY] format.
#define LOG_DEBUG(category, msg)   Layra::Logging::Log::Instance().Write(Layra::Logging::LogLevel::Debug,   category, msg)
#define LOG_INFO(category, msg)    Layra::Logging::Log::Instance().Write(Layra::Logging::LogLevel::Info,    category, msg)
#define LOG_WARNING(category, msg) Layra::Logging::Log::Instance().Write(Layra::Logging::LogLevel::Warning, category, msg)
#define LOG_ERROR(category, msg)   Layra::Logging::Log::Instance().Write(Layra::Logging::LogLevel::Error,   category, msg)

} // namespace Layra::Logging
