// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <cstdint>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace Layra::Core::Diagnostics {

/// One stable, human-readable key/value pair attached to a diagnostic event.
/// Values are strings so a trace remains valid when the producer only has a
/// symbolic or formatted value; consumers must not treat every value as numeric.
struct DiagnosticField {
    std::string name;
    std::string value;
};

struct DiagnosticEvent {
    std::string category;
    std::string stage;
    std::string message;
    std::vector<DiagnosticField> fields;
};

/// Runtime-facing sink. It deliberately has no file-system dependency so
/// focused runtime tests do not need the diagnostic writer linked in.
class IDiagnosticSink {
public:
    virtual ~IDiagnosticSink() = default;
    virtual void Emit(const DiagnosticEvent& event) = 0;
};

/// Thread-safe JSON Lines diagnostic trace. Each event is flushed as one line so
/// a bounded session can retain a valid partial trace after cooperative stop or
/// host timeout. The schema is intentionally small and versioned.
class SessionTrace final : public IDiagnosticSink {
public:
    static constexpr uint32_t kSchemaVersion = 1;

    SessionTrace() = default;
    ~SessionTrace() override;

    SessionTrace(const SessionTrace&) = delete;
    SessionTrace& operator=(const SessionTrace&) = delete;

    /// Creates parent directories when needed and truncates `path`.
    bool Open(const std::string& path, std::string& error);
    bool IsOpen() const;
    bool HasError() const;
    std::string Error() const;
    std::string TracePath() const;
    std::string LastStage() const;

    void Emit(const DiagnosticEvent& event) override;
    void Flush();

    /// Writes exactly one final summary event and closes the stream. Safe to
    /// call more than once; the first summary wins. Optional fields are written
    /// on the summary itself so the final line is self-contained.
    void Close(const std::string& outcome, const std::string& detail,
               int exitCode,
               std::vector<DiagnosticField> fields = {});

private:
    void EmitLocked(const DiagnosticEvent& event, bool summary,
                    std::string_view summaryOutcome = {},
                    std::string_view summaryDetail = {},
                    int summaryExitCode = 0,
                    std::vector<DiagnosticField> summaryFields = {});

    mutable std::mutex mutex_;
    std::ofstream file_;
    std::string path_;
    std::string error_;
    std::string lastStage_;
    uint64_t sequence_ = 0;
    std::chrono::steady_clock::time_point started_{};
    bool open_ = false;
    bool closed_ = false;
};

} // namespace Layra::Core::Diagnostics
