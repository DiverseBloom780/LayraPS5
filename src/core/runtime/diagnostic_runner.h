// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <vector>

namespace Layra::Core::Runtime {

struct DiagnosticOptions {
    std::string ebootPath;
    std::string contentRoot;
    std::string dataRoot;
    std::string tracePath;
    std::string stopAfter = "run";
    std::string cpuBackend = "recompiler";
    int timeoutSeconds = 60;
    std::vector<std::string> xrefSpecs;
    std::vector<std::string> disasmSpecs;
    int disasmCount = 32;
    std::vector<std::string> watchReadSpecs;
    std::vector<std::string> watchWriteSpecs;
    std::vector<std::string> watchRangeSpecs;
    std::string relocModule;
    uint64_t relocOffset = 0;
    uint64_t relocSize = 0;
    std::string traceRegModule;
    uint64_t traceRegOffset = 0;
    uint64_t traceRegCount = 0;
    /// full = per-memory callbacks and watches, progress = block counters only,
    /// none = no execution observer. The mode changes measurement cost, not
    /// guest behavior.
    std::string observe = "full";
    bool stopOnUnresolvedRequired = false;
    int watchLimit = 256;
    int xrefLimit = 4096;
    int progressIntervalSeconds = 5;
    /// When false, the session returns normally after explicit teardown. Tests
    /// use this to run several sessions in one process.
    bool exitProcess = true;
};

struct DiagnosticParseResult {
    bool requested = false;
    DiagnosticOptions options;
    std::string error;
};

/// Parses only the headless diagnostic command line. Without `--diagnose`,
/// `requested` is false and callers retain the normal GUI/single-path behavior.
DiagnosticParseResult ParseDiagnosticArguments(int argc, char* const argv[]);

/// Runs one bounded diagnostic session and writes a JSONL trace. Exit codes:
/// 0 clean guest return/exit or an intentional stop-after stage; 1 setup or
/// guest failure; 124 session deadline. A worker that does not stop after the
/// deadline is ended only after the trace has been flushed.
int RunDiagnosticSession(const DiagnosticOptions& options);

} // namespace Layra::Core::Runtime
