// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "guest_exception_handlers.h"

#include <mutex>
#include <unordered_map>

namespace Layra::HLE {
namespace {
// SharpEmu KernelExceptionCompatExports.cs: these are the signal numbers the
// compatibility layer accepts for guest exception handlers.
constexpr int kAllowedSignals[] = {1, 4, 8, 10, 11, 30};

std::mutex g_exceptionHandlerGate;
std::unordered_map<int, uint64_t> g_exceptionHandlers;
} // namespace

bool GuestExceptionHandlers::IsAllowedSignal(int signum) {
    for (int allowed : kAllowedSignals) {
        if (signum == allowed) return true;
    }
    return false;
}

bool GuestExceptionHandlers::Install(int signum, uint64_t handler,
                                    OrbisGen2Result& outResult) {
    if (!IsAllowedSignal(signum) || handler == 0) {
        outResult = OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT;
        return false;
    }
    std::lock_guard<std::mutex> lock(g_exceptionHandlerGate);
    if (g_exceptionHandlers.contains(signum)) {
        outResult = OrbisGen2Result::ORBIS_GEN2_ERROR_ALREADY_EXISTS;
        return false;
    }
    g_exceptionHandlers.emplace(signum, handler);
    outResult = OrbisGen2Result::ORBIS_GEN2_OK;
    return true;
}

bool GuestExceptionHandlers::Remove(int signum, OrbisGen2Result& outResult) {
    if (!IsAllowedSignal(signum)) {
        outResult = OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT;
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(g_exceptionHandlerGate);
        if (g_exceptionHandlers.erase(signum) == 0) {
            outResult = OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND;
            return false;
        }
    }
    outResult = OrbisGen2Result::ORBIS_GEN2_OK;
    return true;
}

bool GuestExceptionHandlers::TryGet(int signum, uint64_t& outHandler) {
    std::lock_guard<std::mutex> lock(g_exceptionHandlerGate);
    auto found = g_exceptionHandlers.find(signum);
    if (found == g_exceptionHandlers.end()) return false;
    outHandler = found->second;
    return true;
}

void GuestExceptionHandlers::ClearAll() {
    std::lock_guard<std::mutex> lock(g_exceptionHandlerGate);
    g_exceptionHandlers.clear();
}

} // namespace Layra::HLE
