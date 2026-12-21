// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace Layra::Core::Library {

/// How a discovered content root relates to the library.
enum class GameContentKind {
    Base,     ///< Base application content.
    Update,   ///< Patch/update content (usually contains a base_game folder).
    Dlc,      ///< Downloadable content; not a standalone launchable title.
    Unknown,  ///< No usable sce_sys/param.json was found.
};

const char* GameContentKindName(GameContentKind kind);

/// One launchable title discovered by the scanner.
struct ScannedGame {
    std::string title;
    std::string titleId;
    std::string version;
    std::filesystem::path executablePath;
    std::filesystem::path installRoot;
    GameContentKind kind = GameContentKind::Unknown;
    bool complete = false;   ///< Metadata and a launchable executable are present.
    bool supported = false;  ///< The loader can map the selected executable.
    std::string status;      ///< Reason when incomplete or unsupported.
    /// Nested executables that belong to this installation but are not the
    /// selected entry point (base_game copies, decrypted mirrors, helpers).
    std::vector<std::filesystem::path> supportExecutables;
};

struct GameScanResult {
    std::vector<ScannedGame> games;  ///< Base, update and metadata-less entries.
    std::vector<ScannedGame> dlc;    ///< Content classified as downloadable content.
    std::vector<std::string> warnings;
};

/// Discovers PS5 game installations below a folder (or a single executable).
///
/// Identity is the installation root (the nearest ancestor containing
/// sce_sys/param.json), not each eboot.bin. Executables nested below that root
/// are attached to it as support executables instead of appearing as separate
/// games, mirrored `decrypted` copies are deduplicated, and the selected entry
/// point prefers a loadable image over an encrypted SELF container.
class GameLibraryScanner {
public:
    static GameScanResult Scan(const std::filesystem::path& requested);
};

} // namespace Layra::Core::Library
