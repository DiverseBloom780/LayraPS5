// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Focused acceptance for the headless diagnostic foundation. These tests use
// the production loader, recompiler, HLE registry and diagnostic runner. The
// timeout test launches a second LayraPS5 process so the runner's 124 exit path
// is observed without terminating the test process.

#include "core/diagnostics/session_trace.h"
#include "core/gpu/gpu_service.h"
#include "core/loader/elf_header.h"
#include "core/loader/elf_relocation.h"
#include "core/loader/program_header.h"
#include "core/runtime/diagnostic_runner.h"
#include "core/runtime/layra_runtime.h"
#include "logging/log.h"

#include <nlohmann/json.hpp>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>
#ifdef _WIN32
#include <process.h>
#endif

using namespace Layra;
using namespace Layra::Core;
using nlohmann::json;

namespace {

namespace fs = std::filesystem;
using Layra::Core::Loader::Elf64Rela;
using Layra::Core::Loader::Elf64Sym;
using Layra::Core::Loader::ElfDynamicEntry;
using Layra::Core::Loader::ElfHeader;
using Layra::Core::Loader::ProgramHeader;
using Layra::Core::Loader::ProgramHeaderFlags;
using Layra::Core::Loader::ProgramHeaderType;

constexpr uint64_t kEntry = 0x1000;

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

template <typename T>
void Store(std::vector<uint8_t>& image, uint64_t offset, const T& value) {
    Require(offset <= image.size() && sizeof(T) <= image.size() - offset,
            "fixture write out of bounds");
    std::memcpy(image.data() + offset, &value, sizeof(T));
}

void StoreBytes(std::vector<uint8_t>& image, uint64_t offset,
                const void* data, size_t size) {
    Require(offset <= image.size() && size <= image.size() - offset,
            "fixture byte write out of bounds");
    std::memcpy(image.data() + offset, data, size);
}

fs::path BuildRoot() {
    const auto cwd = fs::current_path();
    auto hasConfiguration = [](const fs::path& root) {
        return fs::is_regular_file(root / "Debug" / "LayraPS5.exe") ||
               fs::is_regular_file(root / "Release" / "LayraPS5.exe");
    };
    if (hasConfiguration(cwd)) return cwd;
    if (cwd.filename() == "build-audit") return cwd;
    if (cwd.parent_path().filename() == "build-audit") return cwd.parent_path();
    if (hasConfiguration(cwd / "build-audit")) return cwd / "build-audit";
    return cwd;
}

fs::path TestRoot() {
    const auto root = BuildRoot() / "diagnostics_tests";
    fs::create_directories(root);
    return root;
}

std::vector<uint8_t> MakeElf(const std::vector<uint8_t>& code,
                             bool unresolvedImport = false) {
    const size_t imageSize = unresolvedImport ? 0x3000 : 0x2000;
    std::vector<uint8_t> image(imageSize);

    ElfHeader elf{};
    elf.ident[0] = 0x7F; elf.ident[1] = 'E'; elf.ident[2] = 'L'; elf.ident[3] = 'F';
    elf.ident[4] = 2; elf.ident[5] = 1; elf.ident[6] = 1; elf.ident[7] = 9; elf.ident[8] = 2;
    elf.type = 3;
    elf.machine = 0x3E;
    elf.version = 1;
    elf.entryPoint = kEntry;
    elf.programHeaderOffset = sizeof(ElfHeader);
    elf.headerSize = sizeof(ElfHeader);
    elf.programHeaderEntrySize = sizeof(ProgramHeader);
    elf.programHeaderCount = unresolvedImport ? 2 : 1;
    Store(image, 0, elf);

    ProgramHeader load{};
    load.type = static_cast<uint32_t>(ProgramHeaderType::Load);
    load.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read |
                                       ProgramHeaderFlags::Write |
                                       ProgramHeaderFlags::Execute);
    load.offset = 0;
    load.virtualAddress = 0;
    load.fileSize = image.size();
    load.memorySize = image.size();
    load.alignment = 0x1000;
    Store(image, sizeof(ElfHeader), load);

    if (unresolvedImport) {
        ProgramHeader dynamic{};
        dynamic.type = static_cast<uint32_t>(ProgramHeaderType::Dynamic);
        dynamic.flags = static_cast<uint32_t>(ProgramHeaderFlags::Read);
        dynamic.offset = 0x200;
        dynamic.virtualAddress = 0x200;
        dynamic.fileSize = 0x100;
        dynamic.memorySize = 0x100;
        dynamic.alignment = 8;
        Store(image, sizeof(ElfHeader) + sizeof(ProgramHeader), dynamic);

        constexpr uint64_t kStrings = 0x400;
        constexpr uint64_t kSymbols = 0x600;
        constexpr uint64_t kRelocations = 0x800;
        constexpr uint64_t kGot = 0x900;
        std::string strings(1, '\0');
        strings += "UnknownNid";
        strings.push_back('\0');
        StoreBytes(image, kStrings, strings.data(), strings.size());

        Elf64Sym symbols[2]{};
        symbols[1].name = 1;
        symbols[1].info = 0x12; // STB_GLOBAL | STT_FUNC
        symbols[1].shndx = 0;
        Store(image, kSymbols, symbols[0]);
        Store(image, kSymbols + sizeof(Elf64Sym), symbols[1]);

        Elf64Rela relocation{};
        relocation.offset = kGot;
        relocation.info = (1ull << 32) | 7; // symbol 1, R_X86_64_JUMP_SLOT
        relocation.addend = 0;
        Store(image, kRelocations, relocation);

        const ElfDynamicEntry entries[] = {
            {Loader::DT_STRTAB_TAG, kStrings},
            {Loader::DT_STRSZ_TAG, strings.size()},
            {Loader::DT_SYMTAB_TAG, kSymbols},
            {Loader::DT_SCE_SYMTABSZ_TAG, sizeof(symbols)},
            {Loader::DT_JMPREL_TAG, kRelocations},
            {Loader::DT_PLTRELSZ_TAG, sizeof(Elf64Rela)},
            {Loader::DT_PLTREL_TAG, 7},
            {Loader::DT_NULL_TAG, 0},
        };
        StoreBytes(image, 0x200, entries, sizeof(entries));

        // call qword ptr [rip - 0x706] -> GOT at 0x900, then return.
        const int32_t displacement = static_cast<int32_t>(kGot) - 0x1006;
        const uint8_t thunk[] = {
            0xFF, 0x15,
            static_cast<uint8_t>(displacement),
            static_cast<uint8_t>(displacement >> 8),
            static_cast<uint8_t>(displacement >> 16),
            static_cast<uint8_t>(displacement >> 24),
            0xC3,
        };
        StoreBytes(image, kEntry, thunk, sizeof(thunk));
    } else {
        StoreBytes(image, kEntry, code.data(), code.size());
    }
    return image;
}

void WriteFixture(const fs::path& path, const std::vector<uint8_t>& bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    Require(file.is_open(), "could not create guest fixture: " + path.string());
    file.write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
    Require(file.good(), "could not write guest fixture: " + path.string());
}

std::vector<json> ReadTrace(const fs::path& path) {
    std::ifstream file(path);
    Require(file.is_open(), "could not open diagnostic trace: " + path.string());
    std::vector<json> events;
    std::string line;
    size_t lineNumber = 0;
    while (std::getline(file, line)) {
        ++lineNumber;
        if (line.empty()) continue;
        try {
            events.push_back(json::parse(line));
        } catch (const std::exception& error) {
            throw std::runtime_error("invalid JSONL at line " + std::to_string(lineNumber) +
                ": " + error.what());
        }
        Require(events.back().is_object(), "trace event is not a JSON object");
        Require(events.back().value("schema", 0) == 1,
            "trace event has the wrong schema version");
    }
    Require(!events.empty(), "diagnostic trace is empty");
    return events;
}

bool HasEvent(const std::vector<json>& events, const std::string& category,
              const std::string& stage = {}, const std::string& message = {}) {
    for (const auto& event : events) {
        if (event.value("category", "") != category) continue;
        if (!stage.empty() && event.value("stage", "") != stage) continue;
        if (!message.empty() && event.value("message", "").find(message) == std::string::npos) continue;
        return true;
    }
    return false;
}

const json& Summary(const std::vector<json>& events) {
    Require(events.back().value("category", "") == "session_summary",
            "last diagnostic event is not the session summary");
    return events.back();
}

int RunSessionOptions(const fs::path& fixture, const std::string& name,
                      Runtime::DiagnosticOptions options) {
    const auto root = TestRoot() / name;
    fs::create_directories(root);
    options.ebootPath = fixture.string();
    options.contentRoot = fixture.parent_path().string();
    options.dataRoot = (root / "data").string();
    options.tracePath = (root / "trace.jsonl").string();
    options.cpuBackend = "recompiler";
    options.exitProcess = false;
    return Runtime::RunDiagnosticSession(options);
}

int RunSession(const fs::path& fixture, const std::string& name,
               const std::string& stopAfter = "run") {
    Runtime::DiagnosticOptions options;
    options.stopAfter = stopAfter;
    options.timeoutSeconds = 30;
    return RunSessionOptions(fixture, name, options);
}

void TestDiagnosticArgumentParsing() {
    char executable[] = "LayraPS5.exe";
    char diagnose[] = "--diagnose";
    char path[] = "G:/games/eboot.bin";
    char stop[] = "--stop-after";
    char entry[] = "entry";
    char cpu[] = "--cpu";
    char recompiler[] = "recompiler";
    char timeout[] = "--timeout-seconds";
    char two[] = "2";
    char* argv[] = {executable, diagnose, path, stop, entry, cpu, recompiler, timeout, two};
    const auto parsed = Runtime::ParseDiagnosticArguments(9, argv);
    Require(parsed.requested, "diagnostic arguments were not detected");
    Require(parsed.error.empty(), "valid diagnostic arguments were rejected");
    Require(parsed.options.ebootPath == path, "diagnose path was not parsed");
    Require(parsed.options.stopAfter == "entry", "stop-after was not parsed");
    Require(parsed.options.cpuBackend == "recompiler", "CPU backend was not parsed");
    Require(parsed.options.timeoutSeconds == 2, "timeout was not parsed");

    char* guiOnly[] = {executable};
    Require(!Runtime::ParseDiagnosticArguments(1, guiOnly).requested,
        "GUI mode was mistaken for a diagnostic request");

    char badStage[] = "native";
    char* invalidStage[] = {executable, diagnose, path, stop, badStage};
    Require(!Runtime::ParseDiagnosticArguments(5, invalidStage).error.empty(),
        "invalid stop-after was accepted");

    char* invalidCpu[] = {executable, diagnose, path, cpu, badStage};
    Require(!Runtime::ParseDiagnosticArguments(5, invalidCpu).error.empty(),
        "native CPU fallback was accepted by the diagnostic parser");
}

void TestTraceSchemaAndFlush() {
    const auto path = TestRoot() / "schema" / "trace.jsonl";
    Diagnostics::SessionTrace trace;
    std::string error;
    Require(trace.Open(path.string(), error), "could not open trace: " + error);
    trace.Emit({"stage", "load", "reached load", {{"module", "fixture"}}});
    trace.Emit({"hle", "hle", "unresolved NID 'UnknownNid'", {{"level", "warning"}}});
    trace.Flush();

    {
        std::ifstream file(path);
        Require(file.is_open(), "flushed trace was not readable before close");
        std::string line;
        size_t lines = 0;
        while (std::getline(file, line)) {
            if (!line.empty()) {
                const auto event = json::parse(line);
                Require(event.value("schema", 0) == 1, "pre-close event schema mismatch");
                ++lines;
            }
        }
        Require(lines == 3, "pre-close trace did not contain all flushed events");
    }

    trace.Close("Guest returned", "schema test", 7);
    const auto events = ReadTrace(path);
    Require(HasEvent(events, "session", "start"), "session start event missing");
    Require(HasEvent(events, "stage", "load"), "stage event missing");
    Require(HasEvent(events, "hle", "hle", "UnknownNid"), "HLE event missing");
    const auto& summary = Summary(events);
    Require(summary.value("last_stage", "") == "load", "summary last stage changed");
    Require(summary.value("exit_code", 0) == 7, "summary exit code mismatch");
    Require(summary.value("outcome", "") == "Guest returned", "summary outcome mismatch");
}

void TestLifecycleAndStopStages() {
    const auto fixtureDir = TestRoot() / "lifecycle-fixtures";
    const auto fixture = fixtureDir / "eboot.bin";
    WriteFixture(fixture, MakeElf({0xC3}));

    Require(RunSession(fixture, "lifecycle") == 0, "normal diagnostic session failed");
    const auto events = ReadTrace(TestRoot() / "lifecycle" / "trace.jsonl");
    Require(HasEvent(events, "stage", "load"), "load stage was not recorded");
    Require(HasEvent(events, "stage", "init"), "init stage was not recorded");
    Require(HasEvent(events, "stage", "entry"), "entry stage was not recorded");
    Require(HasEvent(events, "runtime", "complete"), "runtime completion was not recorded");
    Require(HasEvent(events, "loader", "module", "guest module"), "module fact was not recorded");
    const auto& summary = Summary(events);
    Require(summary.value("outcome", "") == "Guest returned", "guest did not return cleanly");
    Require(summary.value("exit_code", 0) == 0, "clean guest exit code was not zero");
    Require(summary.value("last_stage", "") == "entry", "last stage was not entry");

    for (const std::string stage : {"load", "init", "entry"}) {
        const auto name = "stop-" + stage;
        Require(RunSession(fixture, name, stage) == 0,
            "intentional stop-after " + stage + " failed");
        const auto stopped = ReadTrace(TestRoot() / name / "trace.jsonl");
        const auto& stoppedSummary = Summary(stopped);
        Require(stoppedSummary.value("stop_after_reached", "") == "true",
            "stop-after " + stage + " was not recorded");
        Require(stoppedSummary.value("last_stage", "") == stage,
            "stop-after " + stage + " recorded the wrong last stage");
        Require(!HasEvent(stopped, "cpu", "entry", "process entry returned"),
            "stop-after " + stage + " executed the process entry");
    }
}

void TestRelativeDiagnosticPaths() {
    const auto fixtureDir = TestRoot() / "lifecycle-fixtures";
    const auto fixture = fixtureDir / "eboot.bin";
    Require(fs::is_regular_file(fixture), "lifecycle fixture was not created first");
    const auto root = TestRoot() / "relative";
    fs::create_directories(root);

    Runtime::DiagnosticOptions options;
    options.ebootPath = fixture.string();
    options.contentRoot = fs::relative(fixtureDir, fs::current_path()).string();
    options.dataRoot = fs::relative(root / "data", fs::current_path()).string();
    options.tracePath = fs::relative(root / "trace.jsonl", fs::current_path()).string();
    options.timeoutSeconds = 30;
    Require(Runtime::RunDiagnosticSession(options) == 0,
        "relative diagnostic paths were not normalized");
    const auto events = ReadTrace(root / "trace.jsonl");
    Require(Summary(events).value("outcome", "") == "Guest returned",
        "relative-path session did not complete");
    Require(fs::is_directory(root / "data" / "savedata0") &&
            fs::is_directory(root / "data" / "temp0"),
        "relative data root did not receive the writable title mounts");
}

void TestUnresolvedNidTrace() {
    const auto fixtureDir = TestRoot() / "missing-fixtures";
    const auto fixture = fixtureDir / "eboot.bin";
    WriteFixture(fixture, MakeElf({}, true));

    Require(RunSession(fixture, "missing") == 1, "unresolved NID did not fail the session");
    const auto events = ReadTrace(TestRoot() / "missing" / "trace.jsonl");
    Require(HasEvent(events, "loader", "import", "unresolved HLE import"),
        "loader did not record the unresolved import");
    bool sawNid = false;
    bool sawHle = false;
    for (const auto& event : events) {
        const auto category = event.value("category", "");
        if (category == "loader" && event.value("stage", "") == "import") {
            const auto fields = event.value("fields", json::object());
            if (fields.value("nid", "") == "UnknownNid") sawNid = true;
        }
        if (category == "hle" &&
            event.value("message", "").find("Unresolved import hit") != std::string::npos) {
            sawHle = true;
        }
    }
    Require(sawNid, "unresolved NID identifier was not recorded");
    Require(sawHle, "HLE dispatch did not report the unresolved import");
    Require(Summary(events).value("outcome", "") == "Unsupported operation",
        "unresolved import outcome was not classified");
}

void TestGuestFaultTrace() {
    const auto fixtureDir = TestRoot() / "fault-fixtures";
    const auto fixture = fixtureDir / "eboot.bin";
    WriteFixture(fixture, MakeElf({0x0F, 0x0B}));

    Require(RunSession(fixture, "fault") == 1, "guest fault session did not fail");
    const auto events = ReadTrace(TestRoot() / "fault" / "trace.jsonl");
    bool sawFault = false;
    for (const auto& event : events) {
        if (event.value("category", "") != "cpu" ||
            event.value("stage", "") != "entry") continue;
        const auto fields = event.value("fields", json::object());
        if (fields.value("exit_reason", "") == "GuestException") {
            sawFault = true;
            Require(fields.value("detail", "").find("trap") != std::string::npos ||
                    fields.value("detail", "").find("UD2") != std::string::npos,
                "guest fault detail did not identify the trap");
        }
    }
    Require(sawFault, "guest fault was not recorded with its CPU exit reason");
    Require(Summary(events).value("outcome", "") == "Guest exception",
        "guest fault outcome was not classified");
}

void TestGpuRejectionSnapshot() {
    auto runtime = Runtime::LayraRuntime::CreateDefault();
    Require(runtime->GetGraphicsService() != nullptr, "graphics service was not created");
    auto& service = *runtime->GetGraphicsService();
    service.OnRunStart();
    std::vector<Gpu::GpuSubmissionRange> ranges = {{0, 4}};
    Gpu::GpuExecutionResult result;
    std::string error;
    Require(!service.Submit(ranges, result, error), "null graphics range was accepted");
    const auto stats = service.GetStats();
    Require(stats.rejectedSubmissions == 1, "rejected graphics submission was not counted");
    Require(stats.firstError.find("null") != std::string::npos,
        "first graphics error was not retained");
    Require(stats.lastError == stats.firstError,
        "last graphics error did not match the first rejection");
    Require(stats.lastDrawCount == 0 && !stats.lastSubmissionRendered,
        "rejected submission published a draw snapshot");
    service.OnRunEnd();
    service.Shutdown();
}

void TestExtendedDiagnosticArgumentParsing() {
    char executable[] = "LayraPS5.exe";
    char diagnose[] = "--diagnose";
    char path[] = "G:/games/eboot.bin";
    char xref[] = "--xref";
    char xrefValue[] = "0x1800";
    char watch[] = "--watch-write";
    char watchValue[] = "eboot.bin+0x1800";
    char range[] = "--watch-range";
    char rangeValue[] = "0x1000-0x1010";
    char stop[] = "--stop-on-unresolved-required";
    char limit[] = "--watch-limit";
    char limitValue[] = "32";
    char progress[] = "--progress-interval-seconds";
    char progressValue[] = "2";
    char* argv[] = {executable, diagnose, path, xref, xrefValue, watch, watchValue,
                    range, rangeValue, stop, limit, limitValue, progress, progressValue};
    const auto parsed = Runtime::ParseDiagnosticArguments(14, argv);
    Require(parsed.requested, "extended diagnostic arguments were not detected");
    Require(parsed.error.empty(), "valid extended diagnostic arguments were rejected: " + parsed.error);
    Require(parsed.options.xrefSpecs.size() == 1 && parsed.options.xrefSpecs[0] == xrefValue,
        "xref argument was not parsed");
    Require(parsed.options.watchWriteSpecs.size() == 1 &&
            parsed.options.watchWriteSpecs[0] == watchValue,
        "watch-write argument was not parsed");
    Require(parsed.options.watchRangeSpecs.size() == 1 &&
            parsed.options.watchRangeSpecs[0] == rangeValue,
        "watch-range argument was not parsed");
    Require(parsed.options.stopOnUnresolvedRequired, "required-import stop flag was not parsed");
    Require(parsed.options.watchLimit == 32, "watch limit was not parsed");
    Require(parsed.options.progressIntervalSeconds == 2, "progress interval was not parsed");

    char badLimit[] = "0";
    char* invalid[] = {executable, diagnose, path, limit, badLimit};
    Require(!Runtime::ParseDiagnosticArguments(5, invalid).error.empty(),
        "zero watch limit was accepted");
}

void TestWatchXrefAndProgress() {
    const auto fixtureDir = TestRoot() / "watch-fixtures";
    const auto fixture = fixtureDir / "eboot.bin";
    const std::vector<uint8_t> code = {
        0x48, 0xB8, 0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, // mov rax, 0x1122334455667788
        0x48, 0x89, 0x05, 0xEF, 0x07, 0x00, 0x00,                   // mov [rip+0x7ef], rax
        0x48, 0x8B, 0x1D, 0xE8, 0x07, 0x00, 0x00,                   // mov rbx, [rip+0x7e8]
        0xB8, 0x42, 0x00, 0x00, 0x00,                               // mov eax, 0x42
        0xC3,                                                       // ret
    };
    WriteFixture(fixture, MakeElf(code));

    Runtime::DiagnosticOptions options;
    options.timeoutSeconds = 10;
    options.progressIntervalSeconds = 1;
    options.watchWriteSpecs = {"eboot.bin+0x1800"};
    options.watchReadSpecs = {"eboot.bin+0x1800"};
    options.watchRangeSpecs = {"eboot.bin+0x17f8:0x10"};
    options.xrefSpecs = {"eboot.bin+0x1800"};
    Require(RunSessionOptions(fixture, "watch", options) == 0,
        "watch/xref session failed");
    const auto events = ReadTrace(TestRoot() / "watch" / "trace.jsonl");
    bool sawWrite = false;
    bool sawRead = false;
    bool sawRangeWrite = false;
    for (const auto& event : events) {
        if (event.value("category", "") != "watch") continue;
        const auto fields = event.value("fields", json::object());
        if (fields.value("access", "") == "write" &&
            fields.value("value_after", "") == "0x8877665544332211") {
            sawWrite = true;
            Require(fields.value("value_before", "") == "0x0000000000000000",
                "watch write did not record the old value");
            Require(fields.value("rip_location", "").find("eboot.bin+0x100a") != std::string::npos,
                "watch write did not record the guest instruction location");
            Require(fields.value("thread", "") == "0x1", "watch write did not record the guest thread");
            Require(fields.value("registers", "").find("rax=") != std::string::npos,
                "watch write did not record register state");
            Require(fields.value("label", "") == "eboot.bin+0x1800" ||
                fields.value("label", "") == "eboot.bin+0x17f8:0x10",
                "watch write label was not preserved");
            if (fields.value("label", "") == "eboot.bin+0x17f8:0x10") sawRangeWrite = true;
        }
        if (fields.value("access", "") == "read" &&
            fields.value("value_after", "") == "0x8877665544332211") {
            sawRead = true;
            Require(fields.value("rip_location", "").find("eboot.bin+0x1011") != std::string::npos,
                "watch read did not record the guest instruction location");
        }
    }
    Require(sawWrite, "watched write was not recorded with its new value");
    Require(sawRead, "watched read was not recorded with its value");
    Require(sawRangeWrite, "module-relative :SIZE watch range did not match its write");
    bool sawXref = false;
    for (const auto& event : events) {
        if (event.value("category", "") != "xref" || event.value("stage", "") != "scan") continue;
        const auto fields = event.value("fields", json::object());
        if (fields.value("from_location", "").find("eboot.bin+0x100a") != std::string::npos ||
            fields.value("from_location", "").find("eboot.bin+0x1011") != std::string::npos) {
            sawXref = true;
        }
    }
    Require(sawXref, "xref scan did not find the guest references");
    bool sawProgress = false;
    for (const auto& event : events) {
        if (event.value("category", "") != "execution" ||
            event.value("stage", "") != "summary") continue;
        const auto fields = event.value("fields", json::object());
        Require(std::stoull(fields.value("instructions", "0")) > 0,
            "execution summary did not count instructions");
        Require(std::stoull(fields.value("unique_blocks", "0")) > 0,
            "execution summary did not count unique blocks");
        Require(std::stoull(fields.value("threads_exited", "0")) >= 1 &&
            fields.value("threads_live", "") == "0",
            "clean return left the main guest thread reported as live");
        sawProgress = true;
    }
    Require(sawProgress, "execution summary was not recorded");
    bool sawRax = false;
    for (const auto& event : events) {
        if (event.value("category", "") != "cpu" || event.value("stage", "") != "entry" ||
            event.value("message", "") != "process entry returned") continue;
        const auto fields = event.value("fields", json::object());
        Require(fields.value("guest_rax", "") == "0x42",
            "watch instrumentation changed the guest return register");
        sawRax = true;
    }
    Require(sawRax, "process entry return register was not recorded");

    Runtime::DiagnosticOptions control;
    control.timeoutSeconds = 10;
    Require(RunSessionOptions(fixture, "watch-control", control) == 0,
        "control session failed");
    const auto controlEvents = ReadTrace(TestRoot() / "watch-control" / "trace.jsonl");
    bool sawControlRax = false;
    for (const auto& event : controlEvents) {
        if (event.value("category", "") != "cpu" || event.value("stage", "") != "entry" ||
            event.value("message", "") != "process entry returned") continue;
        const auto fields = event.value("fields", json::object());
        Require(fields.value("guest_rax", "") == "0x42",
            "control guest return register changed");
        sawControlRax = true;
    }
    Require(sawControlRax, "control return register was not recorded");
}

void TestProgressLoopAndRequiredStop() {
    const auto loopDir = TestRoot() / "loop-fixtures";
    const auto loopFixture = loopDir / "eboot.bin";
    WriteFixture(loopFixture, MakeElf({0xEB, 0xFE}));
    Runtime::DiagnosticOptions loop;
    loop.timeoutSeconds = 2;
    loop.progressIntervalSeconds = 1;
    Require(RunSessionOptions(loopFixture, "loop", loop) == 124,
        "spin fixture did not reach the session deadline");
    const auto loopEvents = ReadTrace(TestRoot() / "loop" / "trace.jsonl");
    bool sawLoop = false;
    for (const auto& event : loopEvents) {
        if (event.value("category", "") != "execution" ||
            event.value("stage", "") != "summary") continue;
        const auto fields = event.value("fields", json::object());
        Require(std::stoull(fields.value("instructions", "0")) > 0,
            "loop summary did not count instructions");
        if (!fields.value("loop_candidate", "").empty()) sawLoop = true;
    }
    Require(sawLoop, "loop candidate was not reported");
    Require(Summary(loopEvents).value("timed_out", "") == "true",
        "loop timeout was not recorded");

    const auto missingDir = TestRoot() / "required-fixtures";
    const auto missingFixture = missingDir / "eboot.bin";
    WriteFixture(missingFixture, MakeElf({}, true));
    Runtime::DiagnosticOptions required;
    required.timeoutSeconds = 10;
    required.stopOnUnresolvedRequired = true;
    Require(RunSessionOptions(missingFixture, "required", required) == 1,
        "required unresolved import did not stop the session");
    const auto requiredEvents = ReadTrace(TestRoot() / "required" / "trace.jsonl");
    bool sawRequired = false;
    for (const auto& event : requiredEvents) {
        if (event.value("category", "") != "execution" ||
            event.value("stage", "") != "unresolved_required_import") continue;
        const auto fields = event.value("fields", json::object());
        Require(fields.value("nid", "") == "UnknownNid",
            "required import event did not identify the NID");
        Require(fields.value("stub_location", "").find("eboot.bin+") == std::string::npos,
            "synthetic import stub was mislabeled as an eboot.bin offset");
        sawRequired = true;
    }
    Require(sawRequired, "required unresolved import event was not recorded");
    Require(Summary(requiredEvents).value("outcome", "") == "Unsupported operation",
        "required import stop was not classified as unsupported");
}

void TestTitleLogFiles() {
    auto& log = Layra::Logging::Log::Instance();
    const fs::path dir = TestRoot() / "title-log";
    std::error_code ignored;
    fs::remove_all(dir, ignored);
    fs::create_directories(dir);
    const fs::path base = dir / "LayraPS5.log";
    log.SetFile(base.string());
    LOG_INFO("TITLELOG", "base-startup-line");

    log.BeginRunLog("FallbackTitle");
    LOG_INFO("RUNTIME", "Loading: synthetic title");
    log.SetRunTitle("PPSA00001", "Synthetic Title");
    const fs::path titleFile(log.FilePath());
    Require(titleFile.filename().string() == "LayraPS5-PPSA00001.log",
        "title log has an unexpected name: " + titleFile.filename().string());
    Require(titleFile.parent_path() == dir,
        "title log is not next to the base log");
    LOG_INFO("RUNTIME", "Running: synthetic title");
    log.EndRunLog();
    LOG_INFO("RUNTIME", "Execution finished: GuestReturned");
    Require(fs::path(log.FilePath()) == titleFile,
        "title log did not stay active after the run");

    auto readText = [](const fs::path& path) {
        std::ifstream file(path, std::ios::binary);
        Require(file.is_open(), "could not open log file: " + path.string());
        std::ostringstream text;
        text << file.rdbuf();
        return text.str();
    };
    const std::string baseText = readText(base);
    const std::string titleText = readText(titleFile);
    Require(baseText.find("base-startup-line") != std::string::npos,
        "base log lost its startup line");
    Require(baseText.find("Loading: synthetic title") == std::string::npos,
        "run entries leaked into the base log");
    Require(titleText.find("Loading: synthetic title") != std::string::npos,
        "buffered loading line was not flushed into the title log");
    Require(titleText.find("Running: synthetic title") != std::string::npos,
        "running line was not written to the title log");
    Require(titleText.find("Execution finished: GuestReturned") != std::string::npos,
        "run result line was not written to the title log");

    log.BeginRunLog("BrokenTitle");
    LOG_INFO("RUNTIME", "Loading: broken title");
    log.EndRunLog();
    const fs::path brokenFile = dir / "LayraPS5-BrokenTitle.log";
    Require(fs::path(log.FilePath()) == brokenFile,
        "failed load did not open its fallback title log");
    Require(fs::exists(brokenFile),
        "failed-load fallback title log is missing");
    const std::string brokenText = readText(brokenFile);
    Require(brokenText.find("Loading: broken title") != std::string::npos,
        "failed-load entries were not written to the fallback title log");
    log.SetFile("");
    const std::string baseAfter = readText(base);
    Require(baseAfter.find("base-startup-line") != std::string::npos,
        "failed-load fallback dropped earlier base log entries");
    Require(baseAfter.find("Loading: broken title") == std::string::npos,
        "failed-load entries leaked into the base log");
}

void TestTimeoutSubprocess() {
    const auto fixtureDir = TestRoot() / "timeout-fixtures";
    const auto fixture = fixtureDir / "eboot.bin";
    // Each REP STOSB is one guest instruction but writes 1 MiB through the
    // checked-memory helper, which polls cancellation between bytes. The loop
    // therefore reaches the wall-clock deadline long before the 1,000,000
    // guest-instruction budget even in an optimized build.
    const std::vector<uint8_t> spin = {
        0x48, 0x89, 0xE7,                         // mov rdi, rsp
        0x48, 0x81, 0xEF, 0x00, 0x00, 0x10, 0x00, // sub rdi, 0x100000
        0x48, 0xC7, 0xC1, 0x00, 0x00, 0x10, 0x00, // mov rcx, 0x100000
        0x31, 0xC0,                               // xor eax, eax
        0xF3, 0xAA,                               // rep stosb
        0xEB, 0xE9,                               // jmp 0x1000
    };
    WriteFixture(fixture, MakeElf(spin));

#ifdef NDEBUG
    const fs::path app = BuildRoot() / "Release" / "LayraPS5.exe";
#else
    const fs::path app = BuildRoot() / "Debug" / "LayraPS5.exe";
#endif
    Require(fs::is_regular_file(app), "diagnostic app is missing: " + app.string());

    const auto root = TestRoot() / "timeout";
    fs::create_directories(root);
    const auto trace = root / "trace.jsonl";
    const auto data = root / "data";
#ifdef _WIN32
    // _spawnv uses CreateProcess directly. Going through cmd.exe with a quoted
    // executable was unreliable on this host and hid the child's real status.
    const std::vector<std::string> arguments = {
        app.string(),
        "--diagnose", fixture.string(),
        "--content-root", fixture.parent_path().string(),
        "--data-root", data.string(),
        "--trace", trace.string(),
        "--timeout-seconds", "1",
        "--stop-after", "run",
        "--cpu", "recompiler",
    };
    std::vector<const char*> argv;
    argv.reserve(arguments.size() + 1);
    for (const auto& argument : arguments) argv.push_back(argument.c_str());
    argv.push_back(nullptr);
    const auto raw = _spawnv(_P_WAIT, app.string().c_str(), argv.data());
    Require(raw != -1, "could not spawn the timeout diagnostic process");
    const int exitCode = static_cast<int>(raw);
#else
    const std::string command =
        "\"" + app.string() + "\" --diagnose \"" + fixture.string() +
        "\" --content-root \"" + fixture.parent_path().string() +
        "\" --data-root \"" + data.string() +
        "\" --trace \"" + trace.string() +
        "\" --timeout-seconds 1 --stop-after run --cpu recompiler";
    const int raw = std::system(command.c_str());
    const int exitCode = WEXITSTATUS(raw);
#endif
    Require(exitCode == 124,
        "timeout subprocess did not exit 124 (raw=" + std::to_string(raw) + ")");

    const auto events = ReadTrace(trace);
    const auto& summary = Summary(events);
    Require(summary.value("outcome", "") == "Timeout", "timeout outcome was not recorded");
    Require(summary.value("exit_code", 0) == 124, "timeout summary exit code mismatch");
    Require(summary.value("timed_out", "") == "true", "timeout flag was not recorded");
    Require(HasEvent(events, "runtime", "timeout"), "deadline event was not recorded");
}

} // namespace

int main() {
    try {
        TestDiagnosticArgumentParsing();
        TestExtendedDiagnosticArgumentParsing();
        TestTraceSchemaAndFlush();
        TestLifecycleAndStopStages();
        TestRelativeDiagnosticPaths();
        TestUnresolvedNidTrace();
        TestGuestFaultTrace();
        TestGpuRejectionSnapshot();
        TestWatchXrefAndProgress();
        TestProgressLoopAndRequiredStop();
        TestTitleLogFiles();
        TestTimeoutSubprocess();
        std::cout << "PASS: diagnostic trace and bounded session harness\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: diagnostics: " << error.what() << '\n';
        return 1;
    }
}
