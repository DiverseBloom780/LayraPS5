// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "exported_function.h"
#include "cpu_context.h"
#include "hle_trace_ring.h"
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>

namespace Layra::HLE {

struct HleInvocationResult {
    uint64_t guestRax = 0;
    bool threw = false;
    std::string error;
};

/// Invoke a context-based HLE handler and preserve its explicit guest RAX value.
/// The legacy int return is used only when the handler did not write RAX.
inline HleInvocationResult InvokeHleHandler(const ExportedFunction& exportFunction, CpuContext& context) {
    context.ClearRaxWriteFlag();
    // Opt-in, read-only call trace for bounded commercial diagnosis. It is not
    // enabled in normal runs and does not change HLE results.
    static const bool traceCalls = [] {
        const char* value = std::getenv("LAYRA_HLE_TRACE");
        return value != nullptr && value[0] == '1';
    }();
    const uint64_t traceRdi = context.GetReg(CpuRegister::Rdi);
    const uint64_t traceRsi = context.GetReg(CpuRegister::Rsi);
    const uint64_t traceRdx = context.GetReg(CpuRegister::Rdx);
    const uint64_t traceRcx = context.GetReg(CpuRegister::Rcx);
    const uint64_t traceR8 = context.GetReg(CpuRegister::R8);
    const uint64_t traceR9 = context.GetReg(CpuRegister::R9);
    const std::array<uint64_t, 6> traceArgs{
        traceRdi, traceRsi, traceRdx, traceRcx, traceR8, traceR9};
    const uint64_t traceThread = HleTraceThreadId(context);
    uint64_t traceCaller = 0;
    const bool traceVm = traceCalls &&
        (exportFunction.name == "sceKernelMapNamedDirectMemory" ||
         exportFunction.name == "sceKernelMapDirectMemory" ||
         exportFunction.name == "sceKernelMapDirectMemory2" ||
         exportFunction.name == "sceKernelReserveVirtualRange");
    uint64_t traceHintBefore = 0;
    const bool traceHintBeforeValid = traceVm && traceRdi != 0 &&
        context.TryReadUInt64(traceRdi, traceHintBefore);
    if (traceCalls) {
        (void)context.TryReadUInt64(context.GetReg(CpuRegister::Rsp), traceCaller);
    }
    HleTraceRing::SetCurrentThreadState("hle:" + exportFunction.name);
    HleInvocationResult result;
    try {
        const int fallbackResult = exportFunction.handler(context);
        if (!context.WasRaxWritten()) {
            context.SetReg(CpuRegister::Rax,
                static_cast<uint64_t>(static_cast<int64_t>(fallbackResult)));
        }
        if (traceCalls) {
            if (traceVm && traceRdi != 0) {
                uint64_t hintAfter = 0;
                const bool hintAfterValid = context.TryReadUInt64(traceRdi, hintAfter);
                std::fprintf(stderr,
                    "[HLE_MAP] op=%s pre_hint=0x%llx pre_valid=%d post_hint=0x%llx post_valid=%d "
                    "args=%llx,%llx,%llx,%llx,%llx,%llx rax=0x%llx thread=%llu caller=0x%llx instr=%llu\n",
                    exportFunction.name.c_str(),
                    static_cast<unsigned long long>(traceHintBefore),
                    traceHintBeforeValid ? 1 : 0,
                    static_cast<unsigned long long>(hintAfter),
                    hintAfterValid ? 1 : 0,
                    static_cast<unsigned long long>(traceRdi),
                    static_cast<unsigned long long>(traceRsi),
                    static_cast<unsigned long long>(traceRdx),
                    static_cast<unsigned long long>(traceRcx),
                    static_cast<unsigned long long>(traceR8),
                    static_cast<unsigned long long>(traceR9),
                    static_cast<unsigned long long>(context.GetReg(CpuRegister::Rax)),
                    static_cast<unsigned long long>(traceThread),
                    static_cast<unsigned long long>(traceCaller),
                    static_cast<unsigned long long>(context.diagnosticInstructionCount));
            }
            std::fprintf(stderr, "[HLE_TRACE] %s %s args=%llx,%llx,%llx,%llx,%llx,%llx rax=%llx thread=%llu caller=0x%llx instr=%llu\n",
                exportFunction.libraryName.c_str(), exportFunction.name.c_str(),
                static_cast<unsigned long long>(traceRdi),
                static_cast<unsigned long long>(traceRsi),
                static_cast<unsigned long long>(traceRdx),
                static_cast<unsigned long long>(traceRcx),
                static_cast<unsigned long long>(traceR8),
                static_cast<unsigned long long>(traceR9),
                static_cast<unsigned long long>(context.GetReg(CpuRegister::Rax)),
                static_cast<unsigned long long>(traceThread),
                static_cast<unsigned long long>(traceCaller),
                static_cast<unsigned long long>(context.diagnosticInstructionCount));
            std::fflush(stderr);
        }
        result = {context.GetReg(CpuRegister::Rax), false, {}};
    } catch (const std::exception& error) {
        context.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_IMPLEMENTED);
        result = {context.GetReg(CpuRegister::Rax), true, error.what()};
    } catch (...) {
        context.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_IMPLEMENTED);
        result = {context.GetReg(CpuRegister::Rax), true, "unknown host exception"};
    }
    HleTraceRing::Instance().RecordResolved(traceThread,
        exportFunction.libraryName, exportFunction.name, exportFunction.nid,
        traceArgs, result.guestRax);
    HleTraceRing::SetCurrentThreadState("running");
    return result;
}

} // namespace Layra::HLE
