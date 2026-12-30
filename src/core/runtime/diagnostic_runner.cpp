// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "diagnostic_runner.h"
#include "layra_runtime.h"

#include "../diagnostics/session_trace.h"
#include "../diagnostics/execution_recorder.h"
#include "../diagnostics/xref_scanner.h"
#include "../cpu/cpu_execution_options.h"
#include "../cpu/recompiler/instruction_decoder.h"
#include "../gpu/gpu_service.h"
#include "../../hle/hle_diagnostics.h"
#include "../../libs/kernel/guest_filesystem.h"
#include "../../libs/video_out/video_out_exports.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace Layra::Core::Runtime {
namespace {

namespace fs = std::filesystem;
using Diagnostics::DiagnosticEvent;
using Diagnostics::DiagnosticField;
using Diagnostics::SessionTrace;

std::string Hex(uint64_t value) {
    std::ostringstream out;
    out << "0x" << std::hex << value;
    return out.str();
}

std::string Lower(std::string value) {
#ifdef _WIN32
    std::transform(value.begin(), value.end(), value.begin(),
        [](unsigned char character) { return static_cast<char>(std::tolower(character)); });
#endif
    return value;
}

bool PathWithin(const fs::path& candidate, const fs::path& root) {
    std::error_code error;
    const fs::path normalizedCandidate = fs::weakly_canonical(candidate, error);
    if (error) return false;
    const fs::path normalizedRoot = fs::weakly_canonical(root, error);
    if (error) return false;
    const std::string child = Lower(normalizedCandidate.lexically_normal().string());
    std::string parent = Lower(normalizedRoot.lexically_normal().string());
    if (child == parent) return true;
    if (!parent.empty() && parent.back() != fs::path::preferred_separator) {
        parent.push_back(fs::path::preferred_separator);
    }
    return child.rfind(parent, 0) == 0;
}

std::string SniffExecutableFormat(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) return "unreadable";
    std::array<uint8_t, 12> head{};
    file.read(reinterpret_cast<char*>(head.data()), head.size());
    const auto count = static_cast<size_t>(file.gcount());
    if (count >= 4 && head[0] == 0x7F && head[1] == 'E' &&
        head[2] == 'L' && head[3] == 'F') {
        return "ELF";
    }
    const std::array<uint8_t, 12> ps5Self = {
        0x54, 0x14, 0xF5, 0xEE, 0x00, 0x01,
        0x01, 0x12, 0x01, 0x01, 0x00, 0x00};
    const std::array<uint8_t, 12> ps4Self = {
        0x4F, 0x15, 0x3D, 0x1D, 0x00, 0x01,
        0x01, 0x12, 0x01, 0x01, 0x00, 0x00};
    if (count == 12 && (head == ps5Self || head == ps4Self)) return "SELF";
    return "unknown";
}

bool HashFile(const fs::path& path, uint64_t& hash, uint64_t& size,
              std::string& error) {
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        error = "could not open executable for hashing";
        return false;
    }
    hash = 14695981039346656037ull;
    size = 0;
    std::array<char, 64 * 1024> buffer{};
    while (file) {
        file.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize count = file.gcount();
        for (std::streamsize i = 0; i < count; ++i) {
            hash ^= static_cast<unsigned char>(buffer[static_cast<size_t>(i)]);
            hash *= 1099511628211ull;
        }
        size += static_cast<uint64_t>(count);
    }
    if (!file.eof()) {
        error = "could not read executable for hashing";
        return false;
    }
    return true;
}

std::string NowStem() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
    return std::to_string(milliseconds);
}

struct HleSinkRegistration {
    uint64_t token = 0;
    ~HleSinkRegistration() { Remove(); }
    void Remove() {
        if (token != 0) {
            HLE::HleDiagnostics::RemoveSink(token);
            token = 0;
        }
    }
};

bool ParseHexValue(const std::string& text, uint64_t& value) {
    if (text.size() < 3 || text[0] != '0' || (text[1] != 'x' && text[1] != 'X')) return false;
    try {
        size_t consumed = 0;
        value = std::stoull(text.substr(2), &consumed, 16);
        return consumed == text.size() - 2;
    } catch (const std::exception&) {
        return false;
    }
}

bool ParseWatchSpec(const std::string& text, Diagnostics::WatchSpec& spec,
                    std::string& error) {
    spec = {};
    spec.label = text;
    const auto plus = text.find('+');
    if (plus != std::string::npos) {
        spec.module = text.substr(0, plus);
        std::string rest = text.substr(plus + 1);
        uint64_t size = 8;
        const auto colon = rest.find(':');
        if (colon != std::string::npos) {
            if (!ParseHexValue(rest.substr(colon + 1), size) || size == 0) {
                error = "invalid watch size in '" + text + "'";
                return false;
            }
            rest = rest.substr(0, colon);
        }
        if (spec.module.empty() || !ParseHexValue(rest, spec.moduleOffset)) {
            error = "invalid module-relative watch spec '" + text + "'";
            return false;
        }
        if (size > (1ull << 24)) {
            error = "watch range is too large in '" + text + "'";
            return false;
        }
        spec.size = size;
        return true;
    }
    const auto dash = text.find('-');
    if (dash != std::string::npos) {
        if (!ParseHexValue(text.substr(0, dash), spec.start) ||
            !ParseHexValue(text.substr(dash + 1), spec.end) || spec.end <= spec.start) {
            error = "invalid watch range '" + text + "'";
            return false;
        }
    } else {
        if (!ParseHexValue(text, spec.start)) {
            error = "invalid watch address '" + text + "'";
            return false;
        }
        spec.end = spec.start + 8;
    }
    if (spec.end - spec.start > (1ull << 24)) {
        error = "watch range is too large in '" + text + "'";
        return false;
    }
    spec.resolved = true;
    return true;
}

const char* HleCategoryName(HLE::HleDiagnostic category) {
    switch (category) {
    case HLE::HleDiagnostic::Registration: return "registration";
    case HLE::HleDiagnostic::ImportResolution: return "import_resolution";
    case HLE::HleDiagnostic::Unsupported: return "unsupported";
    case HLE::HleDiagnostic::InvalidGuestPointer: return "invalid_guest_pointer";
    case HLE::HleDiagnostic::HandlerFailure: return "handler_failure";
    case HLE::HleDiagnostic::DispatchFailure: return "dispatch_failure";
    case HLE::HleDiagnostic::ThreadLifecycle: return "thread_lifecycle";
    case HLE::HleDiagnostic::Synchronization: return "synchronization";
    }
    return "unknown";
}

} // namespace

DiagnosticParseResult ParseDiagnosticArguments(int argc, char* const argv[]) {
    bool requested = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--diagnose") == 0) {
            requested = true;
            break;
        }
    }
    if (!requested) return {};

    DiagnosticParseResult parsed;
    parsed.requested = true;
    bool sawDiagnose = false;
    auto fail = [&](const std::string& message) {
        parsed.error = message;
        return parsed;
    };
    auto valueFor = [&](int& index, const char* option, std::string& out) {
        if (index + 1 >= argc) {
            parsed.error = std::string("missing value for ") + option;
            return false;
        }
        out = argv[++index];
        if (out.empty()) {
            parsed.error = std::string("empty value for ") + option;
            return false;
        }
        return true;
    };
    auto positiveInt = [&](int& index, const char* option, int minimum, int maximum,
                           int& out) {
        std::string value;
        if (!valueFor(index, option, value)) return false;
        try {
            size_t consumed = 0;
            const long long parsedValue = std::stoll(value, &consumed, 10);
            if (consumed != value.size() || parsedValue < minimum || parsedValue > maximum) {
                parsed.error = std::string(option) + " must be an integer from " +
                    std::to_string(minimum) + " to " + std::to_string(maximum);
                return false;
            }
            out = static_cast<int>(parsedValue);
            return true;
        } catch (const std::exception&) {
            parsed.error = std::string(option) + " must be an integer from " +
                std::to_string(minimum) + " to " + std::to_string(maximum);
            return false;
        }
    };

    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "--diagnose") {
            if (sawDiagnose) return fail("--diagnose may only be specified once");
            sawDiagnose = true;
            if (!valueFor(i, "--diagnose", parsed.options.ebootPath)) return parsed;
        } else if (argument == "--content-root") {
            if (!valueFor(i, "--content-root", parsed.options.contentRoot)) return parsed;
        } else if (argument == "--data-root") {
            if (!valueFor(i, "--data-root", parsed.options.dataRoot)) return parsed;
        } else if (argument == "--trace") {
            if (!valueFor(i, "--trace", parsed.options.tracePath)) return parsed;
        } else if (argument == "--stop-after") {
            std::string value;
            if (!valueFor(i, "--stop-after", value)) return parsed;
            if (value != "load" && value != "init" && value != "entry" && value != "run") {
                return fail("--stop-after must be load, init, entry or run");
            }
            parsed.options.stopAfter = std::move(value);
        } else if (argument == "--cpu") {
            std::string value;
            if (!valueFor(i, "--cpu", value)) return parsed;
            if (value != "recompiler") {
                return fail("--cpu only accepts recompiler; no native fallback is enabled");
            }
            parsed.options.cpuBackend = std::move(value);
        } else if (argument == "--timeout-seconds") {
            if (!positiveInt(i, "--timeout-seconds", 1, 86400,
                             parsed.options.timeoutSeconds)) return parsed;
        } else if (argument == "--xref") {
            std::string value;
            if (!valueFor(i, "--xref", value)) return parsed;
            parsed.options.xrefSpecs.push_back(std::move(value));
        } else if (argument == "--disasm") {
            std::string value;
            if (!valueFor(i, "--disasm", value)) return parsed;
            parsed.options.disasmSpecs.push_back(std::move(value));
        } else if (argument == "--disasm-count") {
            if (!positiveInt(i, "--disasm-count", 1, 4096,
                             parsed.options.disasmCount)) return parsed;
        } else if (argument == "--watch-read") {
            std::string value;
            if (!valueFor(i, "--watch-read", value)) return parsed;
            parsed.options.watchReadSpecs.push_back(std::move(value));
        } else if (argument == "--watch-write") {
            std::string value;
            if (!valueFor(i, "--watch-write", value)) return parsed;
            parsed.options.watchWriteSpecs.push_back(std::move(value));
        } else if (argument == "--watch-range") {
            std::string value;
            if (!valueFor(i, "--watch-range", value)) return parsed;
            parsed.options.watchRangeSpecs.push_back(std::move(value));
        } else if (argument == "--reloc") {
            std::string value;
            if (!valueFor(i, "--reloc", value)) return parsed;
            const auto plus = value.find('+');
            if (plus == std::string::npos || plus == 0) {
                return fail("--reloc requires module+0xOFFSET[:SIZE] or module+0xSTART-0xEND");
            }
            parsed.options.relocModule = value.substr(0, plus);
            std::string range = value.substr(plus + 1);
            const auto colon = range.find(':');
            const auto dash = range.find('-');
            if (colon != std::string::npos) {
                if (!ParseHexValue(range.substr(0, colon), parsed.options.relocOffset) ||
                    !ParseHexValue(range.substr(colon + 1), parsed.options.relocSize) ||
                    parsed.options.relocSize == 0) {
                    return fail("--reloc has an invalid offset or size");
                }
            } else if (dash != std::string::npos) {
                uint64_t end = 0;
                if (!ParseHexValue(range.substr(0, dash), parsed.options.relocOffset) ||
                    !ParseHexValue(range.substr(dash + 1), end) || end <= parsed.options.relocOffset) {
                    return fail("--reloc has an invalid range");
                }
                parsed.options.relocSize = end - parsed.options.relocOffset;
            } else {
                if (!ParseHexValue(range, parsed.options.relocOffset)) {
                    return fail("--reloc has an invalid offset");
                }
                parsed.options.relocSize = 8;
            }
            if (parsed.options.relocSize > (1ull << 24)) {
                return fail("--reloc range is too large");
            }
        } else if (argument == "--trace-reg") {
            std::string value;
            if (!valueFor(i, "--trace-reg", value)) return parsed;
            const auto plus = value.find('+');
            const auto colon = value.find(':');
            if (plus == std::string::npos || plus == 0 || colon == std::string::npos ||
                colon <= plus + 1) {
                return fail("--trace-reg requires module+0xOFFSET:COUNT");
            }
            parsed.options.traceRegModule = value.substr(0, plus);
            if (!ParseHexValue(value.substr(plus + 1, colon - plus - 1),
                    parsed.options.traceRegOffset)) {
                return fail("--trace-reg has an invalid offset");
            }
            try {
                size_t consumed = 0;
                const auto count = std::stoull(value.substr(colon + 1), &consumed, 10);
                if (consumed != value.size() - colon - 1 || count == 0 || count > 100000) {
                    return fail("--trace-reg count must be 1..100000");
                }
                parsed.options.traceRegCount = count;
            } catch (const std::exception&) {
                return fail("--trace-reg count must be 1..100000");
            }
        } else if (argument == "--observe") {
            std::string value;
            if (!valueFor(i, "--observe", value)) return parsed;
            if (value != "full" && value != "progress" && value != "none") {
                return fail("--observe must be full, progress or none");
            }
            parsed.options.observe = std::move(value);
        } else if (argument == "--stop-on-unresolved-required") {
            parsed.options.stopOnUnresolvedRequired = true;
        } else if (argument == "--watch-limit") {
            if (!positiveInt(i, "--watch-limit", 1, 100000,
                             parsed.options.watchLimit)) return parsed;
        } else if (argument == "--xref-limit") {
            if (!positiveInt(i, "--xref-limit", 1, 1000000,
                             parsed.options.xrefLimit)) return parsed;
        } else if (argument == "--progress-interval-seconds") {
            if (!positiveInt(i, "--progress-interval-seconds", 1, 3600,
                             parsed.options.progressIntervalSeconds)) return parsed;
        } else {
            return fail("unknown diagnostic argument: " + argument);
        }
    }

    if (!sawDiagnose || parsed.options.ebootPath.empty()) {
        return fail("--diagnose requires an executable path");
    }
    return parsed;
}

int RunDiagnosticSession(const DiagnosticOptions& options) {
    fs::path tracePath = options.tracePath;
    if (tracePath.empty()) {
        tracePath = fs::current_path() / "diagnostics" /
            ("session-" + NowStem() + ".jsonl");
    }
    tracePath = fs::absolute(tracePath);

    auto traceHolder = std::make_shared<SessionTrace>();
    SessionTrace& trace = *traceHolder;
    std::string traceError;
    if (!trace.Open(tracePath.string(), traceError)) {
        std::cerr << "DIAGNOSTIC setup failure: " << traceError << '\n';
        return 1;
    }
    auto setupFailure = [&](const std::string& message) {
        trace.Emit({"session", "setup", message, {}});
        trace.Close("SetupFailure", message, 1);
        std::cerr << "DIAGNOSTIC setup failure: " << message << '\n';
        return 1;
    };

    if (options.ebootPath.empty()) {
        return setupFailure("executable path is empty");
    }
    std::error_code pathError;
    const fs::path eboot = fs::absolute(options.ebootPath, pathError);
    if (pathError) {
        return setupFailure("could not resolve executable path: " +
            options.ebootPath + ": " + pathError.message());
    }
    std::error_code fileError;
    if (!fs::is_regular_file(eboot, fileError)) {
        return setupFailure("executable path is not a readable regular file: " +
            eboot.string());
    }

    uint64_t fileHash = 0;
    uint64_t fileSize = 0;
    std::string hashError;
    const bool hashOk = HashFile(eboot, fileHash, fileSize, hashError);
    const std::string format = SniffExecutableFormat(eboot);
    trace.Emit({"session", "input", "executable identity", {
        {"path", fs::absolute(eboot).string()},
        {"format", format},
        {"size", std::to_string(fileSize)},
        {"fnv1a64", hashOk ? Hex(fileHash) : std::string("unavailable")},
        {"hash_error", hashError},
    }});

    std::string contentRoot = options.contentRoot;
    if (contentRoot.empty()) contentRoot = eboot.parent_path().string();
    const fs::path absoluteContentRoot = fs::absolute(contentRoot, pathError);
    if (pathError) {
        return setupFailure("could not resolve content root: " + contentRoot +
            ": " + pathError.message());
    }
    contentRoot = absoluteContentRoot.lexically_normal().string();
    std::error_code directoryError;
    if (!fs::is_directory(contentRoot, directoryError)) {
        return setupFailure("content root is not a directory: " + contentRoot);
    }

    std::string dataRoot = options.dataRoot;
    if (dataRoot.empty()) {
        dataRoot = (tracePath.parent_path() / (tracePath.stem().string() + ".data")).string();
    }
    const fs::path absoluteDataRoot = fs::absolute(dataRoot, pathError);
    if (pathError) {
        return setupFailure("could not resolve data root: " + dataRoot +
            ": " + pathError.message());
    }
    dataRoot = absoluteDataRoot.lexically_normal().string();
    if (PathWithin(dataRoot, contentRoot)) {
        return setupFailure(
            "diagnostic data root must not be inside the read-only game content root");
    }

    trace.Emit({"session", "options", "diagnostic session options", {
        {"executable", fs::absolute(eboot).string()},
        {"content_root", contentRoot},
        {"data_root", dataRoot},
        {"trace", tracePath.string()},
        {"timeout_seconds", std::to_string(options.timeoutSeconds)},
        {"stop_after", options.stopAfter},
        {"cpu", options.cpuBackend},
        {"watch_limit", std::to_string(options.watchLimit)},
        {"xref_limit", std::to_string(options.xrefLimit)},
        {"progress_interval_seconds", std::to_string(options.progressIntervalSeconds)},
        {"instruction_slice", std::to_string(Cpu::CpuExecutionOptions{}.instructionSlice)},
        {"spin_slice_limit", std::to_string(Cpu::CpuExecutionOptions{}.spinSliceLimit)},
        {"stop_on_unresolved_required", options.stopOnUnresolvedRequired ? "true" : "false"},
    }});

    std::vector<Diagnostics::WatchSpec> watches;
    std::vector<Diagnostics::WatchSpec> xrefSpecs;
    std::string parsedError;
    auto addWatches = [&](const std::vector<std::string>& specs, bool read, bool write,
                          const char* option) {
        for (const auto& text : specs) {
            Diagnostics::WatchSpec spec;
            std::string error;
            if (!ParseWatchSpec(text, spec, error)) {
                parsedError = std::string(option) + ": " + error;
                return false;
            }
            spec.read = read;
            spec.write = write;
            watches.push_back(std::move(spec));
        }
        return true;
    };
    if (!addWatches(options.watchReadSpecs, true, false, "--watch-read") ||
        !addWatches(options.watchWriteSpecs, false, true, "--watch-write") ||
        !addWatches(options.watchRangeSpecs, true, true, "--watch-range")) {
        return setupFailure(parsedError);
    }
    for (const auto& text : options.xrefSpecs) {
        Diagnostics::WatchSpec spec;
        std::string error;
        if (!ParseWatchSpec(text, spec, error)) {
            return setupFailure("--xref: " + error);
        }
        xrefSpecs.push_back(std::move(spec));
    }
    std::vector<Diagnostics::WatchSpec> disasmSpecs;
    for (const auto& text : options.disasmSpecs) {
        Diagnostics::WatchSpec spec;
        std::string error;
        if (!ParseWatchSpec(text, spec, error)) {
            return setupFailure("--disasm: " + error);
        }
        disasmSpecs.push_back(std::move(spec));
    }

    std::shared_ptr<Diagnostics::ExecutionRecorder> recorder;
    if (options.observe != "none" || !options.traceRegModule.empty()) {
        recorder = std::make_shared<Diagnostics::ExecutionRecorder>(
            traceHolder, static_cast<size_t>(options.watchLimit));
        recorder->SetProgressInterval(std::chrono::seconds(options.progressIntervalSeconds));
        if (options.observe == "progress") recorder->SetProgressOnly(true);
        else recorder->SetWatches(std::move(watches));
    }

    std::shared_ptr<LayraRuntime> runtime;
    try {
        runtime = LayraRuntime::CreateDefault();
        runtime->SetCpuBackend(Cpu::CpuBackendKind::Recompiler);
        std::vector<std::string> modulePaths = {contentRoot};
        for (const char* folder : {"sce_module", "sce_modules", "Media/Modules"}) {
            const fs::path candidate = fs::path(contentRoot) / folder;
            if (fs::is_directory(candidate, directoryError)) modulePaths.push_back(candidate.string());
        }
        runtime->SetModuleSearchPaths(modulePaths);
        std::string mountError;
        if (!runtime->SetGuestTitleMounts(contentRoot, dataRoot, mountError)) {
            return setupFailure("could not install guest title mounts: " + mountError);
        }
        runtime->SetDiagnosticSink(traceHolder);
        runtime->SetDiagnosticStopAfter(options.stopAfter);
        if (recorder) runtime->SetExecutionRecorder(recorder);
        runtime->SetDiagnosticStopOnUnresolvedRequired(options.stopOnUnresolvedRequired);
        auto diagnosticMemory = runtime->GetVirtualMemory();
        if (recorder) recorder->SetMemory(diagnosticMemory.get());
        auto* runtimePtr = runtime.get();
        runtime->SetAfterLoadDiagnosticHook(
            [&trace, recorder, xrefSpecs, disasmSpecs, &options, diagnosticMemory, runtimePtr]
            (const Diagnostics::GuestAddressMap& map) {
                if (recorder) recorder->ResolveWatches(map);
                if (!options.relocModule.empty() &&
                    !map.ResolveModuleOffset(options.relocModule, options.relocOffset)) {
                    trace.Emit({"loader", "reloc",
                        "relocation watch module not found",
                        {{"module", options.relocModule},
                         {"offset", Hex(options.relocOffset)},
                         {"matches", "0"}}});
                }
                if (!options.traceRegModule.empty()) {
                    const auto start = map.ResolveModuleOffset(options.traceRegModule,
                        options.traceRegOffset);
                    if (start) {
                        const uint64_t span = std::min<uint64_t>(0x100000,
                            std::max<uint64_t>(16, options.traceRegCount * 15));
                        const uint64_t end = *start + span;
                        runtimePtr->SetTraceReg(*start, end, options.traceRegCount);
                        if (recorder) recorder->SetTraceReg(*start, end, options.traceRegCount);
                        trace.Emit({"trace_reg", "setup", "register trace installed", {
                            {"module", options.traceRegModule},
                            {"offset", Hex(options.traceRegOffset)},
                            {"start", Hex(*start)},
                            {"count", std::to_string(options.traceRegCount)},
                        }});
                    } else {
                        trace.Emit({"trace_reg", "setup", "register trace module was not found", {
                            {"module", options.traceRegModule},
                            {"offset", Hex(options.traceRegOffset)},
                        }});
                    }
                }
                for (const auto& spec : disasmSpecs) {
                    std::optional<uint64_t> start = spec.module.empty()
                        ? std::optional<uint64_t>(spec.start)
                        : map.ResolveModuleOffset(spec.module, spec.moduleOffset);
                    if (!start) {
                        trace.Emit({"disasm", "setup", "disassembly address was not found", {
                            {"module", spec.module}, {"offset", Hex(spec.moduleOffset)},
                        }});
                        continue;
                    }
                    Core::Cpu::Recompiler::InstructionDecoder decoder;
                    uint64_t address = *start;
                    for (int index = 0; index < options.disasmCount; ++index) {
                        Core::Cpu::Recompiler::DecodedInstruction instruction;
                        std::string error;
                        if (!decoder.DecodeOne(*diagnosticMemory, address, instruction, error)) {
                            trace.Emit({"disasm", "error", "instruction decode stopped", {
                                {"address", Hex(address)}, {"error", error},
                            }});
                            break;
                        }
                        trace.Emit({"disasm", "scan", "guest instruction", {
                            {"address", Hex(instruction.address)},
                            {"location", map.Format(instruction.address)},
                            {"length", std::to_string(instruction.length)},
                            {"text", instruction.text},
                        }});
                        if (instruction.length == 0) break;
                        address += instruction.length;
                    }
                }
                std::vector<Diagnostics::XrefRequest> requests;
                for (const auto& spec : xrefSpecs) {
                    if (spec.module.empty()) {
                        requests.push_back({spec.start, spec.end});
                    } else if (const auto address = map.ResolveModuleOffset(
                                   spec.module, spec.moduleOffset)) {
                        requests.push_back({*address,
                            *address + (spec.size != 0 ? spec.size : 8)});
                    }
                }
                const auto result = Diagnostics::ScanXrefs(map, *diagnosticMemory, requests,
                    static_cast<size_t>(options.xrefLimit));
                for (const auto& hit : result.hits) {
                    trace.Emit({"xref", "scan", "guest reference", {
                        {"target", Hex(hit.target)},
                        {"target_location", map.Format(hit.target)},
                        {"from", Hex(hit.from)},
                        {"from_location", map.Format(hit.from)},
                        {"kind", hit.kind},
                        {"instruction", hit.instruction},
                        {"module", hit.module},
                        {"module_offset", Hex(hit.moduleOffset)},
                        {"symbol", hit.symbol},
                        {"library", hit.library},
                        {"relocation_type", std::to_string(hit.relocationType)},
                    }});
                }
                trace.Emit({"xref", "summary", "xref scan summary", {
                    {"requests", std::to_string(requests.size())},
                    {"hits", std::to_string(result.hits.size())},
                    {"truncated", result.truncated ? "true" : "false"},
                    {"scanned_instructions", std::to_string(result.scannedInstructions)},
                    {"scanned_bytes", std::to_string(result.scannedBytes)},
                }});
            });
    } catch (const std::exception& error) {
        return setupFailure(std::string("could not create diagnostic runtime: ") + error.what());
    }

    HleSinkRegistration hleSink;
    hleSink.token = HLE::HleDiagnostics::AddSink(
        [&trace](HLE::HleDiagnostic category, const std::string& message, bool error) {
            trace.Emit({"hle", "hle", message, {
                {"category", HleCategoryName(category)},
                {"level", error ? "error" : "warning"},
            }});
        });

    std::shared_ptr<RuntimeExecutionTask> task;
    try {
        if (!options.relocModule.empty()) {
            runtime->SetRelocationWatch(options.relocModule, options.relocOffset,
                options.relocSize);
            trace.Emit({"loader", "reloc", "relocation watch installed", {
                {"module", options.relocModule},
                {"offset", Hex(options.relocOffset)},
                {"size", Hex(options.relocSize)},
            }});
        }
        trace.Emit({"runtime", "start", "starting bounded guest session", {
            {"timeout_seconds", std::to_string(options.timeoutSeconds)},
            {"stop_after", options.stopAfter},
        }});
        task = runtime->StartAsync(eboot.string());
    } catch (const std::exception& error) {
        hleSink.Remove();
        return setupFailure(std::string("could not start guest session: ") + error.what());
    }

    auto emitProgress = [&](bool final) {
        Diagnostics::ProgressEnvironment environment;
        if (runtime->GetGraphicsService()) {
            const auto stats = runtime->GetGraphicsService()->GetStats();
            environment.gpuSubmissions = stats.successfulSubmissions;
            environment.gpuFirstError = stats.firstError;
        }
        environment.frames = Libs::VideoOut::VideoOutService::Instance()
            .GetDiagnostics().flips;
        if (runtime->GetGuestFileSystem()) {
            const auto fileIo = runtime->GetGuestFileSystem()->IoSnapshot();
            environment.fileOpens = fileIo.opens;
            environment.fileReads = fileIo.reads;
            environment.fileBytesRead = fileIo.bytesRead;
            environment.lastOpenPath = fileIo.lastOpenPath;
            environment.lastReadPath = fileIo.lastReadPath;
        }
        if (recorder) recorder->EmitProgress(environment, final);
    };

    bool timedOut = false;
    bool finalProgressEmitted = false;
    RuntimeExecutionResult result;
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::seconds(options.timeoutSeconds);
    auto nextProgress = std::chrono::steady_clock::now() +
        std::chrono::seconds(options.progressIntervalSeconds);
    while (!task->WaitFor(std::chrono::milliseconds(250))) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            timedOut = true;
            break;
        }
        if (now >= nextProgress) {
            emitProgress(false);
            nextProgress = now + std::chrono::seconds(options.progressIntervalSeconds);
        }
    }
    if (!timedOut) {
        task->Join();
        result = task->Result();
    } else {
        emitProgress(true);
        finalProgressEmitted = true;
        trace.Emit({"runtime", "timeout", "session deadline reached", {
            {"timeout_seconds", std::to_string(options.timeoutSeconds)},
        }});
        task->RequestStop();
        const bool stopped = task->WaitFor(std::chrono::seconds(5));
        if (!stopped) {
            trace.Emit({"runtime", "shutdown_timeout",
                "guest worker did not stop within the cooperative grace period", {}});
            hleSink.Remove();
            trace.Close("ShutdownTimeout",
                "guest worker did not stop after the session deadline", 124);
            std::cout << "DIAGNOSTIC exit=124 outcome=ShutdownTimeout trace="
                      << tracePath.string() << std::endl;
            std::cout.flush();
            if (options.exitProcess) std::_Exit(124);
            return 124;
        }
        task->Join();
        result = task->Result();
    }
    if (!finalProgressEmitted) emitProgress(true);

    if (runtime->GetGraphicsService()) {
        const auto stats = runtime->GetGraphicsService()->GetStats();
        trace.Emit({"gpu", "post_run", "graphics service snapshot", {
            {"successful_submissions", std::to_string(stats.successfulSubmissions)},
            {"successful_buffers", std::to_string(stats.successfulBuffers)},
            {"successful_bytes", std::to_string(stats.successfulBytes)},
            {"rejected_submissions", std::to_string(stats.rejectedSubmissions)},
            {"last_draws", std::to_string(stats.lastDrawCount)},
            {"last_dispatches", std::to_string(stats.lastDispatchCount)},
            {"last_width", std::to_string(stats.lastWidth)},
            {"last_height", std::to_string(stats.lastHeight)},
            {"last_vertex_shader", Hex(stats.lastVertexShaderAddress)},
            {"last_pixel_shader", Hex(stats.lastPixelShaderAddress)},
            {"last_submission_rendered", stats.lastSubmissionRendered ? "true" : "false"},
            {"vulkan_attempted", stats.vulkanAttempted ? "true" : "false"},
            {"vulkan_available", stats.vulkanAvailable ? "true" : "false"},
            {"validation_enabled", stats.validationEnabled ? "true" : "false"},
            {"faulted", stats.faulted ? "true" : "false"},
            {"device", stats.deviceName},
            {"first_error", stats.firstError},
            {"last_error", stats.lastError},
        }});
    }

    {
        auto& video = Libs::VideoOut::VideoOutService::Instance();
        const auto diagnostics = video.GetDiagnostics();
        const auto frame = video.LatestFrame();
        trace.Emit({"video_out", "post_run", "VideoOut snapshot", {
            {"open_ports", std::to_string(diagnostics.openPorts)},
            {"registered_buffers", std::to_string(diagnostics.registeredBuffers)},
            {"flips", std::to_string(diagnostics.flips)},
            {"rejected_calls", std::to_string(diagnostics.rejectedCalls)},
            {"latest_width", frame ? std::to_string(frame->width) : "0"},
            {"latest_height", frame ? std::to_string(frame->height) : "0"},
            {"latest_flip_count", frame ? std::to_string(frame->flipCount) : "0"},
            {"latest_flip_arg", frame ? std::to_string(frame->flipArg) : "0"},
            {"latest_source_bgra", frame && frame->sourceIsBgra ? "true" : "false"},
        }});
    }

    const bool shutdownComplete = runtime->Shutdown();
    const bool retainedWorkers = runtime->HasRetainedWorkers();
    hleSink.Remove();
    trace.Emit({"runtime", "shutdown", "diagnostic teardown finished", {
        {"shutdown_complete", shutdownComplete ? "true" : "false"},
        {"retained_workers", retainedWorkers ? "true" : "false"},
        {"teardown", (shutdownComplete && !retainedWorkers) ? "explicit" : "forced"},
    }});

    const bool stopAfterReached = runtime->DiagnosticStopAfterReached();
    int exitCode = timedOut ? 124 : (result.Succeeded() || stopAfterReached ? 0 : 1);
    if (!shutdownComplete || retainedWorkers) exitCode = timedOut ? 124 : 1;
    const std::string outcome = timedOut ? "Timeout" : ExecutionOutcomeName(result.outcome);
    std::string detail = result.diagnostic;
    if (timedOut) {
        if (!detail.empty()) detail += "; ";
        detail += "session deadline exceeded and cooperative stop was requested";
    }
    if (stopAfterReached) {
        if (!detail.empty()) detail += "; ";
        detail += "intentional stop-after stage reached";
    }
    trace.Close(outcome, detail, exitCode, {
        {"guest_result", std::to_string(static_cast<int>(result.guestResult))},
        {"backend", runtime->LastBackendName()},
        {"timed_out", timedOut ? "true" : "false"},
        {"stop_after_reached", stopAfterReached ? "true" : "false"},
        {"shutdown_complete", shutdownComplete ? "true" : "false"},
        {"retained_workers", retainedWorkers ? "true" : "false"},
        {"teardown", (shutdownComplete && !retainedWorkers) ? "explicit" : "forced"},
    });
    std::cout << "DIAGNOSTIC exit=" << exitCode << " outcome=" << outcome
              << " stop_after_reached=" << (stopAfterReached ? "true" : "false")
              << " trace=" << tracePath.string() << std::endl;
    std::cout.flush();
    // Explicit teardown has already released runtime-owned memory and services.
    // Keep the forced-exit fallback only when a detached worker still owns
    // memory or teardown did not complete; a normal session returns so callers
    // can run repeated sessions in one process.
    if (options.exitProcess && (!shutdownComplete || retainedWorkers)) {
        std::_Exit(exitCode);
    }
    return exitCode;
}

} // namespace Layra::Core::Runtime
