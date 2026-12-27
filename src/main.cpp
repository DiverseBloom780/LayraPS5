// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gui/main_window.h"
#include "core/runtime/diagnostic_runner.h"
#include "core/runtime/layra_runtime.h"
#include "logging/log.h"
#include <iostream>
#include <string>

using namespace Layra::Core;

namespace {

void PrintDiagnosticUsage() {
    std::cerr
        << "Usage:\n"
        << "  LayraPS5.exe <eboot.bin>\n"
        << "  LayraPS5.exe --diagnose <eboot.bin> [--content-root <dir>]\n"
        << "      [--data-root <dir>] [--trace <file.jsonl>]\n"
        << "      [--timeout-seconds <1..86400>]\n"
        << "      [--stop-after load|init|entry|run] [--cpu recompiler]\n"
        << "      [--observe full|progress|none]\n"
        << "      [--xref <0xADDR|0xSTART-0xEND|module+0xOFFSET>]\n"
        << "      [--disasm <0xADDR|module+0xOFFSET>] [--disasm-count <n>]\n"
        << "      [--watch-read <spec>] [--watch-write <spec>] [--watch-range <spec>]\n"
        << "      [--reloc <module+0xOFFSET[:SIZE]|module+0xSTART-0xEND>]\n"
        << "      [--trace-reg <module+0xOFFSET:COUNT>]\n"
        << "      [--stop-on-unresolved-required] [--watch-limit <n>]\n"
        << "      [--xref-limit <n>] [--progress-interval-seconds <n>]\n";
}

} // namespace

int main(int argc, char* argv[]) {
    Layra::Logging::Log::Instance().SetFile(Layra::Logging::DefaultLogFilePath());

    if (argc > 1) {
        const auto diagnostic = Runtime::ParseDiagnosticArguments(argc, argv);
        if (diagnostic.requested) {
            if (!diagnostic.error.empty()) {
                std::cerr << "DIAGNOSTIC argument error: " << diagnostic.error << '\n';
                PrintDiagnosticUsage();
                return 1;
            }
            return Runtime::RunDiagnosticSession(diagnostic.options);
        }

        const std::string firstArgument = argv[1];
        if (firstArgument.rfind("--", 0) == 0) {
            std::cerr << "Unknown option: " << firstArgument << '\n';
            PrintDiagnosticUsage();
            return 1;
        }

        try {
            auto runtime = Runtime::LayraRuntime::CreateDefault();
            auto result = runtime->Run(argv[1]);
            LOG_INFO("RUNTIME", "CLI execution finished with result: " +
                std::to_string(static_cast<int>(result)));
            return static_cast<int>(result);
        } catch (const std::exception& ex) {
            std::cerr << "CLI execution failed: " << ex.what() << std::endl;
            LOG_ERROR("RUNTIME", std::string("CLI execution failed: ") + ex.what());
            return 1;
        }
    }

    Layra::GUI::MainWindow window;
    if (window.Initialize()) {
        window.RunLoop();
    }

    return 0;
}
