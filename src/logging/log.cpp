// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "log.h"

#include <cctype>
#include <filesystem>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace Layra::Logging {
namespace {

// Keep a title label usable as one file-name part on Windows and POSIX.
std::string SanitizeLogLabel(const std::string& label) {
    std::string out;
    out.reserve(label.size());
    bool lastSeparator = true;
    for (const unsigned char c : label) {
        if (std::isalnum(c) || c == '-' || c == '.') {
            out.push_back(static_cast<char>(c));
            lastSeparator = false;
        } else if (!lastSeparator && out.size() < 80) {
            out.push_back('_');
            lastSeparator = true;
        }
        if (out.size() >= 80) break;
    }
    while (!out.empty() && (out.back() == '_' || out.back() == '.')) out.pop_back();
    return out.empty() ? "title" : out;
}

} // namespace

void Log::BeginRunLog(const std::string& fallbackLabel) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (basePath_.empty()) return;
    FlushRepeatsLocked();
    lastKey_.clear();
    if (file_.is_open()) file_.close();
    file_.clear();
    filePath_.clear();
    pendingLines_.clear();
    pendingBytes_ = 0;
    pendingFallbackLabel_ = SanitizeLogLabel(fallbackLabel);
    pendingRunLog_ = true;
    runLogActive_ = true;
}

void Log::SetRunTitle(const std::string& titleId, const std::string& title) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!runLogActive_ || !pendingRunLog_) return;
    FlushRepeatsLocked();
    if (!pendingRunLog_) return;
    std::string label = !titleId.empty() ? titleId : title;
    if (label.empty()) label = pendingFallbackLabel_;
    if (!OpenTitleLogLocked(label)) CommitPendingToBaseLocked();
}

void Log::EndRunLog() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!runLogActive_) return;
    runLogActive_ = false;
    if (!pendingRunLog_) return;
    FlushRepeatsLocked();
    if (!pendingRunLog_) return;
    // A load that failed before param.json still gets a log named after the
    // title folder. Only an empty run falls back to the base log.
    if (!pendingLines_.empty() && OpenTitleLogLocked(pendingFallbackLabel_)) return;
    CommitPendingToBaseLocked();
}

bool Log::OpenTitleLogLocked(const std::string& label) {
    if (basePath_.empty()) return false;
    const std::filesystem::path base(basePath_);
    const std::string name = base.stem().string() + "-" + SanitizeLogLabel(label) + ".log";
    const std::filesystem::path candidate = base.parent_path() / name;
    std::ofstream out(candidate, std::ios::out | std::ios::trunc);
    if (!out.is_open()) {
        fprintf(stderr, "[LOG] Could not open title log file: %s\n", candidate.string().c_str());
        return false;
    }
    if (file_.is_open()) file_.close();
    file_ = std::move(out);
    filePath_ = candidate.string();
    for (const auto& line : pendingLines_) file_ << line;
    file_.flush();
    pendingLines_.clear();
    pendingBytes_ = 0;
    pendingRunLog_ = false;
    lastKey_.clear();
    return true;
}

void Log::RestoreBaseLogLocked() {
    if (file_.is_open()) file_.close();
    file_.clear();
    filePath_.clear();
    if (basePath_.empty()) return;
    file_.open(basePath_, std::ios::out | std::ios::app);
    if (!file_.is_open()) {
        fprintf(stderr, "[LOG] Could not reopen log file: %s\n", basePath_.c_str());
        return;
    }
    filePath_ = basePath_;
}

void Log::CommitPendingToBaseLocked() {
    RestoreBaseLogLocked();
    if (file_.is_open()) {
        for (const auto& line : pendingLines_) file_ << line;
        file_.flush();
    }
    pendingLines_.clear();
    pendingBytes_ = 0;
    pendingRunLog_ = false;
    lastKey_.clear();
}

std::string DefaultLogFilePath() {
#ifdef _WIN32
    std::wstring buffer(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, buffer.data(),
        static_cast<DWORD>(buffer.size()));
    if (length > 0 && length < buffer.size()) {
        buffer.resize(length);
        const std::filesystem::path exePath(buffer);
        return (exePath.parent_path() / "LayraPS5.log").string();
    }
#endif
    std::error_code ec;
    std::filesystem::path base = std::filesystem::current_path(ec);
    if (ec) base = ".";
    return (base / "LayraPS5.log").string();
}

} // namespace Layra::Logging
