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
#include <fstream>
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

/// Thread-safe structured logger with output to stderr, an optional log file,
/// and an in-memory ring buffer. The ring buffer feeds the ImGui console panel.
class Log {
public:
    static constexpr size_t kMaxRingBufferSize = 8000;

    static Log& Instance() {
        static Log instance;
        return instance;
    }

    /// Write a log message. Consecutive identical messages (same level,
    /// category and text) are counted instead of written again; one summary
    /// line is written when the next distinct message arrives. This keeps
    /// repeated import or error lines from filling the log file.
    void Write(LogLevel level, const std::string& category, const std::string& message) {
        std::string key;
        key.reserve(message.size() + category.size() + 2);
        key.push_back(static_cast<char>('0' + static_cast<int>(level)));
        key.push_back('\x1f');
        key += category;
        key.push_back('\x1f');
        key += message;

        std::lock_guard<std::mutex> lock(mutex_);
        if (key == lastKey_) {
            ++suppressedRepeats_;
            return;
        }
        if (suppressedRepeats_ != 0) {
            EmitLocked(LogLevel::Info, "LOG", RepeatSummary(suppressedRepeats_));
            suppressedRepeats_ = 0;
        }
        EmitLocked(level, category, message);
        lastKey_ = std::move(key);
    }

    /// Open the base log file and truncate it. Pass an empty path to close
    /// the file. Title run logs are written next to this file.
    void SetFile(const std::string& path) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (suppressedRepeats_ != 0) {
            EmitLocked(LogLevel::Info, "LOG", RepeatSummary(suppressedRepeats_));
            suppressedRepeats_ = 0;
        }
        lastKey_.clear();
        if (file_.is_open()) file_.close();
        file_.clear();
        filePath_.clear();
        basePath_.clear();
        pendingLines_.clear();
        pendingBytes_ = 0;
        pendingFallbackLabel_.clear();
        pendingRunLog_ = false;
        runLogActive_ = false;
        if (path.empty()) return;
        file_.open(path, std::ios::out | std::ios::trunc);
        if (!file_.is_open()) {
            fprintf(stderr, "[LOG] Could not open log file: %s\n", path.c_str());
            return;
        }
        filePath_ = path;
        basePath_ = path;
    }

    /// Start a per-title run log. Entries written before SetRunTitle() are
    /// held in memory and then written into the title log file. Does nothing
    /// when no base log file is open.
    void BeginRunLog(const std::string& fallbackLabel);

    /// Name the active run log after the loaded title. The file is
    /// LayraPS5-<titleId>.log next to the base log file and is truncated for
    /// the run. Empty titleId and title use the fallback label from
    /// BeginRunLog().
    void SetRunTitle(const std::string& titleId, const std::string& title);

    /// Finish the active run log. If no title log was opened (load failure),
    /// buffered entries go back to the base log. An opened title log stays
    /// active so late run messages still reach it.
    void EndRunLog();

    /// Path of the active log file, or empty when file output is disabled.
    std::string FilePath() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return filePath_;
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
    static std::string RepeatSummary(uint64_t repeats) {
        return "Previous log message repeated " + std::to_string(repeats) +
               " more time(s); duplicate lines omitted.";
    }

    void EmitLocked(LogLevel level, const std::string& category, const std::string& message) {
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

        const char* levelStr = "";
        switch (level) {
            case LogLevel::Debug:   levelStr = "DBG"; break;
            case LogLevel::Info:    levelStr = "INF"; break;
            case LogLevel::Warning: levelStr = "WRN"; break;
            case LogLevel::Error:   levelStr = "ERR"; break;
        }
        std::ostringstream line;
        line << '[' << entry.timestamp << "][" << levelStr << "][" << entry.category
             << "] " << entry.message << '\n';
        const std::string text = line.str();

        fprintf(stderr, "%s", text.c_str());
        fflush(stderr);
        if (pendingRunLog_) {
            pendingLines_.push_back(text);
            pendingBytes_ += text.size();
            if (pendingBytes_ > kMaxPendingRunLogBytes) {
                // The title is still unknown. Keep the entries in a
                // fallback-named title log instead of buffering forever.
                if (!OpenTitleLogLocked(pendingFallbackLabel_)) {
                    CommitPendingToBaseLocked();
                }
            }
        } else if (file_.is_open()) {
            file_ << text;
            file_.flush();
        }
        ring_.push_back(std::move(entry));
        if (ring_.size() > kMaxRingBufferSize) {
            ring_.erase(ring_.begin());
        }
    }

    void FlushRepeatsLocked() {
        if (suppressedRepeats_ == 0) return;
        EmitLocked(LogLevel::Info, "LOG", RepeatSummary(suppressedRepeats_));
        suppressedRepeats_ = 0;
    }

    bool OpenTitleLogLocked(const std::string& label);
    void RestoreBaseLogLocked();
    void CommitPendingToBaseLocked();

    Log() = default;
    mutable std::mutex mutex_;
    std::vector<LogEntry> ring_;
    std::ofstream file_;
    std::string filePath_;
    std::string basePath_;
    std::string lastKey_;
    uint64_t suppressedRepeats_ = 0;
    std::vector<std::string> pendingLines_;
    size_t pendingBytes_ = 0;
    std::string pendingFallbackLabel_;
    bool pendingRunLog_ = false;
    bool runLogActive_ = false;
    static constexpr size_t kMaxPendingRunLogBytes = 32 * 1024 * 1024;
};

/// Default log file path next to the running executable.
std::string DefaultLogFilePath();

// Convenience macros matching SharpEmu's [CATEGORY] format.
#define LOG_DEBUG(category, msg)   Layra::Logging::Log::Instance().Write(Layra::Logging::LogLevel::Debug,   category, msg)
#define LOG_INFO(category, msg)    Layra::Logging::Log::Instance().Write(Layra::Logging::LogLevel::Info,    category, msg)
#define LOG_WARNING(category, msg) Layra::Logging::Log::Instance().Write(Layra::Logging::LogLevel::Warning, category, msg)
#define LOG_ERROR(category, msg)   Layra::Logging::Log::Instance().Write(Layra::Logging::LogLevel::Error,   category, msg)

} // namespace Layra::Logging
