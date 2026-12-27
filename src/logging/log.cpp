// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "log.h"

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
