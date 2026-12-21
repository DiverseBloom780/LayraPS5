// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "param_loader.h"
#include <nlohmann/json.hpp>
#include <cstdio>

namespace Layra::Core::Loader {

using json = nlohmann::json;

/// Helper: get a string from a JSON object by key, or empty string if missing.
static std::string GetString(const json& parent, const std::string& key) {
    if (parent.contains(key) && parent[key].is_string()) {
        return parent[key].get<std::string>();
    }
    return {};
}

/// Extract the localized title name from param.json.
/// Checks defaultLanguage first, then en-US, then any available language.
static std::string ExtractTitleName(const json& root) {
    json lp;

    // Try root.localizedParameters first, then disc.localizedParameters
    if (root.contains("localizedParameters") && root["localizedParameters"].is_object()) {
        lp = root["localizedParameters"];
    } else if (root.contains("disc") && root["disc"].is_object()) {
        const auto& disc = root["disc"];
        if (disc.contains("localizedParameters") && disc["localizedParameters"].is_object()) {
            lp = disc["localizedParameters"];
        }
    }

    if (lp.is_null() || !lp.is_object()) {
        return {};
    }

    // Try the default language first.
    auto defLang = GetString(lp, "defaultLanguage");
    if (!defLang.empty()) {
        if (lp.contains(defLang) && lp[defLang].is_object()) {
            auto title = GetString(lp[defLang], "titleName");
            if (!title.empty()) return title;
        }
    }

    // Fall back to en-US.
    if (lp.contains("en-US") && lp["en-US"].is_object()) {
        auto title = GetString(lp["en-US"], "titleName");
        if (!title.empty()) return title;
    }

    // Fall back to any language that has a titleName.
    for (auto& [key, value] : lp.items()) {
        if (value.is_object()) {
            auto title = GetString(value, "titleName");
            if (!title.empty()) return title;
        }
    }

    return {};
}

std::optional<ParamInfo> Ps5ParamJsonReader::TryReadPs5Param(
    const HLE::IFileSystem& fs, const std::string& paramJsonPath)
{
    if (!fs.Exists(paramJsonPath)) {
        return std::nullopt;
    }

    std::vector<uint8_t> data;
    if (!fs.TryReadAllBytes(paramJsonPath, data)) {
        return std::nullopt;
    }

    return TryReadPs5Param(data);
}

std::optional<ParamInfo> Ps5ParamJsonReader::TryReadPs5Param(const std::vector<uint8_t>& data) {
    if (data.empty()) {
        return std::nullopt;
    }

    try {
        // Skip BOM if present (UTF-8 BOM: 0xEF 0xBB 0xBF).
        size_t offset = 0;
        if (data.size() >= 3 &&
            data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) {
            offset = 3;
        }

        auto root = json::parse(data.begin() + static_cast<ptrdiff_t>(offset), data.end());

        if (!root.is_object()) {
            return std::nullopt;
        }

        ParamInfo info;
        info.titleId = GetString(root, "titleId");

        // Version: try contentVersion, then masterVersion, then targetContentVersion.
        info.version = GetString(root, "contentVersion");
        if (info.version.empty()) info.version = GetString(root, "masterVersion");
        if (info.version.empty()) info.version = GetString(root, "targetContentVersion");

        info.title = ExtractTitleName(root);

        return info;
    } catch (const json::exception&) {
        return std::nullopt;
    }
}

} // namespace Layra::Core::Loader
