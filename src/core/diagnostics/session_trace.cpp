// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "session_trace.h"

#include <chrono>
#include <filesystem>
#include <iomanip>
#include <sstream>

namespace Layra::Core::Diagnostics {
namespace {

void AppendJsonString(std::ostream& out, std::string_view value) {
    out << '"';
    for (const unsigned char character : value) {
        switch (character) {
        case '"': out << "\\\""; break;
        case '\\': out << "\\\\"; break;
        case '\b': out << "\\b"; break;
        case '\f': out << "\\f"; break;
        case '\n': out << "\\n"; break;
        case '\r': out << "\\r"; break;
        case '\t': out << "\\t"; break;
        default:
            if (character < 0x20) {
                out << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                    << static_cast<unsigned>(character) << std::dec
                    << std::setw(0);
            } else {
                out << static_cast<char>(character);
            }
            break;
        }
    }
    out << '"';
}

uint64_t EpochMilliseconds() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
}

} // namespace

SessionTrace::~SessionTrace() {
    Close("trace_destructed", {}, 0);
}

bool SessionTrace::Open(const std::string& path, std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (open_) {
        error = "diagnostic trace is already open";
        return false;
    }
    if (path.empty()) {
        error = "diagnostic trace path is empty";
        return false;
    }

    const std::filesystem::path tracePath(path);
    if (tracePath.has_parent_path()) {
        std::error_code directoryError;
        std::filesystem::create_directories(tracePath.parent_path(), directoryError);
        if (directoryError) {
            error = "could not create the diagnostic trace directory: " +
                directoryError.message();
            return false;
        }
    }

    file_.open(tracePath, std::ios::out | std::ios::trunc);
    if (!file_.is_open()) {
        error = "could not open diagnostic trace: " + tracePath.string();
        return false;
    }

    path_ = tracePath.string();
    error_.clear();
    closed_ = false;
    open_ = true;
    sequence_ = 0;
    lastStage_ = "start";
    started_ = std::chrono::steady_clock::now();

    DiagnosticEvent start;
    start.category = "session";
    start.stage = "start";
    start.message = "diagnostic session opened";
    start.fields = {
        {"schema_version", std::to_string(kSchemaVersion)},
        {"trace_path", path_},
    };
    EmitLocked(start, false);
    if (!error_.empty()) {
        error = error_;
        return false;
    }
    return true;
}

bool SessionTrace::IsOpen() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return open_;
}

bool SessionTrace::HasError() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return !error_.empty();
}

std::string SessionTrace::Error() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return error_;
}

std::string SessionTrace::TracePath() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return path_;
}

std::string SessionTrace::LastStage() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return lastStage_;
}

void SessionTrace::Emit(const DiagnosticEvent& event) {
    std::lock_guard<std::mutex> lock(mutex_);
    EmitLocked(event, false);
}

void SessionTrace::Flush() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (open_ && file_.is_open()) file_.flush();
}

void SessionTrace::Close(const std::string& outcome, const std::string& detail,
                         int exitCode, std::vector<DiagnosticField> fields) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!open_ || closed_) return;
    EmitLocked({}, true, outcome, detail, exitCode, std::move(fields));
    if (file_.is_open()) file_.flush();
    closed_ = true;
    open_ = false;
    file_.close();
}

void SessionTrace::EmitLocked(const DiagnosticEvent& event, bool summary,
                              std::string_view summaryOutcome,
                              std::string_view summaryDetail,
                              int summaryExitCode,
                              std::vector<DiagnosticField> summaryFields) {
    if (!open_ || closed_ || !file_.is_open()) return;

    const uint64_t now = EpochMilliseconds();
    const uint64_t elapsed = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started_).count());

    std::ostringstream line;
    line << "{\"schema\":" << kSchemaVersion
         << ",\"seq\":" << ++sequence_
         << ",\"ts_ms\":" << now
         << ",\"elapsed_ms\":" << elapsed
         << ",\"category\":";
    AppendJsonString(line, summary ? std::string_view("session_summary")
                                   : std::string_view(event.category));
    line << ",\"stage\":";
    AppendJsonString(line, summary ? std::string_view(lastStage_)
                                   : std::string_view(event.stage));
    line << ",\"message\":";
    AppendJsonString(line, summary ? std::string_view("diagnostic session closed")
                                   : std::string_view(event.message));

    if (summary) {
        line << ",\"outcome\":";
        AppendJsonString(line, summaryOutcome);
        line << ",\"detail\":";
        AppendJsonString(line, summaryDetail);
        line << ",\"last_stage\":";
        AppendJsonString(line, lastStage_);
        line << ",\"exit_code\":" << summaryExitCode;
        for (const auto& field : summaryFields) {
            line << ',';
            AppendJsonString(line, field.name);
            line << ':';
            AppendJsonString(line, field.value);
        }
    } else if (!event.fields.empty()) {
        line << ",\"fields\":{";
        for (size_t i = 0; i < event.fields.size(); ++i) {
            if (i != 0) line << ',';
            AppendJsonString(line, event.fields[i].name);
            line << ':';
            AppendJsonString(line, event.fields[i].value);
        }
        line << '}';
    }
    line << "}\n";

    file_ << line.str();
    file_.flush();
    if (!file_) {
        error_ = "diagnostic trace write failed";
        open_ = false;
        return;
    }
    // Protocol/lifecycle events are the source of the commercial "last reached
    // stage"; loader, HLE and GPU observations must not overwrite it.
    if (!summary && event.category == "stage" && !event.stage.empty()) {
        lastStage_ = event.stage;
    }
}

} // namespace Layra::Core::Diagnostics
