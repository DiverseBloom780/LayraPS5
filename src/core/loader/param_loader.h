// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <vector>
#include <optional>
#include <tuple>
#include "../../hle/filesystem.h"

// Forward declare nlohmann::json to avoid pulling the heavy header here.
// param_loader.cpp includes json.hpp directly.

namespace Layra::Core::Loader {

/// Result of parsing sce_sys/param.json.
struct ParamInfo {
    std::string title;
    std::string titleId;
    std::string version;
    bool supportsPs5Pro = false; // attribute3 PS5 Pro Enhanced flag (0x00400000)
};

/// Reads PS5 game metadata from param.json.
/// Handles BOM-prefixed UTF-8, localized parameter blocks, and disc sub-objects.
/// Ported from SharpEmu.Core.Loader.Ps5ParamJsonReader.
class Ps5ParamJsonReader {
public:
    /// Try to read param.json from the filesystem at the given path.
    static std::optional<ParamInfo> TryReadPs5Param(
        const HLE::IFileSystem& fs, const std::string& paramJsonPath);

    /// Try to parse param.json from raw byte data.
    static std::optional<ParamInfo> TryReadPs5Param(const std::vector<uint8_t>& data);
};

} // namespace Layra::Core::Loader
