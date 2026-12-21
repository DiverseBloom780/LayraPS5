// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

namespace Layra::GUI {

/// Describes a discovered game in the game library.
struct GameEntry {
    std::string title;      ///< Localized game title
    std::string titleId;    ///< e.g. "PPSA01341"
    std::string version;    ///< e.g. "01.004.000"
    std::string ebootPath;  ///< Full path to the eboot.bin
    std::string coverPath;  ///< sce_sys/icon0.png when the title ships one
    std::string heroPath;   ///< sce_sys/pic0.png or pic1.png for the home backdrop
    std::string status;     ///< "Missing param.json", "Encrypted SELF", etc.
    bool complete = true;   ///< Metadata and a launchable executable are present.
    bool supported = true;  ///< The loader can map the selected executable.
};

} // namespace Layra::GUI
