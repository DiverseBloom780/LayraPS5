// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "exported_function.h"
#include "cpu_context.h"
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
    uint64_t traceCaller = 0;
    if (traceCalls) {
        (void)context.TryReadUInt64(context.GetReg(CpuRegister::Rsp), traceCaller);
    }
    try {
        const int fallbackResult = exportFunction.handler(context);
        if (!context.WasRaxWritten()) {
            context.SetReg(CpuRegister::Rax,
                static_cast<uint64_t>(static_cast<int64_t>(fallbackResult)));
        }
        if (traceCalls) {
            if ((exportFunction.name == "sceKernelMapNamedDirectMemory" ||
                 exportFunction.name == "sceKernelMapDirectMemory" ||
                 exportFunction.name == "sceKernelMapDirectMemory2" ||
                 exportFunction.name == "sceKernelReserveVirtualRange") && traceRdi != 0) {
                uint64_t hint = 0;
                if (context.TryReadUInt64(traceRdi, hint)) {
                    std::fprintf(stderr, "[HLE_MAP] %s physical=%llx hint=%llx length=%llx flags=%llx rax=%llx\n",
                        exportFunction.name.c_str(),
                        static_cast<unsigned long long>(traceR8),
                        static_cast<unsigned long long>(hint),
                        static_cast<unsigned long long>(traceRsi),
                        static_cast<unsigned long long>(traceRcx),
                        static_cast<unsigned long long>(context.GetReg(CpuRegister::Rax)));
                }
            }
            std::fprintf(stderr, "[HLE_TRACE] %s %s args=%llx,%llx,%llx,%llx,%llx,%llx rax=%llx thread=%llu caller=0x%llx\n",
                exportFunction.libraryName.c_str(), exportFunction.name.c_str(),
                static_cast<unsigned long long>(traceRdi),
                static_cast<unsigned long long>(traceRsi),
                static_cast<unsigned long long>(traceRdx),
                static_cast<unsigned long long>(traceRcx),
                static_cast<unsigned long long>(traceR8),
                static_cast<unsigned long long>(traceR9),
                static_cast<unsigned long long>(context.GetReg(CpuRegister::Rax)),
                static_cast<unsigned long long>(context.guestThreadId),
                static_cast<unsigned long long>(traceCaller));
            std::fflush(stderr);
        }
    } catch (const std::exception& error) {
        context.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_IMPLEMENTED);
        return {context.GetReg(CpuRegister::Rax), true, error.what()};
    } catch (...) {
        context.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_IMPLEMENTED);
        return {context.GetReg(CpuRegister::Rax), true, "unknown host exception"};
    }
    return {context.GetReg(CpuRegister::Rax), false, {}};
}

} // namespace Layra::HLE
