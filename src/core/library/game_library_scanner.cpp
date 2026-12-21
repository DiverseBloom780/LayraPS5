// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "game_library_scanner.h"

#include "../loader/image_probe.h"
#include "../loader/param_loader.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <tuple>

namespace Layra::Core::Library {
namespace {

namespace fs = std::filesystem;

constexpr int kMaxScanDepth = 12;
constexpr size_t kProbeBytes = 1024 * 1024;

std::string Lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

std::optional<fs::path> Canonical(const fs::path& path) {
    std::error_code error;
    const auto canonical = fs::weakly_canonical(path, error);
    if (error) return std::nullopt;
    return canonical;
}

bool PathWithin(const fs::path& candidate, const fs::path& root) {
    const auto relative = candidate.lexically_relative(root);
    if (relative.empty()) return false;
    const auto first = relative.begin();
    return first != relative.end() && *first != "..";
}

bool SamePath(const fs::path& left, const fs::path& right) {
#ifdef _WIN32
    return Lower(left.string()) == Lower(right.string());
#else
    return left == right;
#endif
}

bool HasMetadata(const fs::path& directory) {
    std::error_code error;
    return fs::is_regular_file(directory / "sce_sys" / "param.json", error);
}

std::vector<uint8_t> ReadPrefix(const fs::path& path, size_t limit) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return {};
    std::vector<uint8_t> bytes(limit);
    file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    bytes.resize(static_cast<size_t>(file.gcount()));
    return bytes;
}

bool HasImageMagic(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return false;
    uint8_t magic[4]{};
    file.read(reinterpret_cast<char*>(magic), sizeof(magic));
    if (file.gcount() != static_cast<std::streamsize>(sizeof(magic))) return false;
    const bool elf = magic[0] == 0x7F && magic[1] == 'E' && magic[2] == 'L' && magic[3] == 'F';
    const bool self = magic[0] == 0x54 && magic[1] == 0x14 && magic[2] == 0xF5 && magic[3] == 0xEE;
    const bool ps4Self = magic[0] == 0x4F && magic[1] == 0x15 && magic[2] == 0x3D && magic[3] == 0x1D;
    return elf || self || ps4Self;
}

bool IsExecutableCandidate(const fs::path& path) {
    const auto name = Lower(path.filename().string());
    const auto extension = Lower(path.extension().string());
    if (name == "eboot.bin" || extension == ".elf" || extension == ".self") return true;
    if (extension == ".bin") return HasImageMagic(path);
    return false;
}

bool IsDirectorySkipped(const fs::path& path) {
    const auto name = Lower(path.filename().string());
    return name == ".git" || name == ".svn" || name == "node_modules";
}

fs::path FindInstallRoot(const fs::path& start, const fs::path& scanRoot) {
    fs::path current = start;
    while (true) {
        if (HasMetadata(current)) return current;
        if (SamePath(current, scanRoot)) break;
        const fs::path parent = current.parent_path();
        if (parent.empty() || parent == current) break;
        if (!PathWithin(parent, scanRoot)) break;
        current = parent;
    }
    return start;
}

std::optional<Loader::ParamInfo> ReadMetadata(const fs::path& installRoot,
                                              std::vector<std::string>& warnings) {
    const fs::path paramPath = installRoot / "sce_sys" / "param.json";
    std::ifstream file(paramPath, std::ios::binary);
    if (!file) return std::nullopt;
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(file)),
                               std::istreambuf_iterator<char>());
    auto info = Loader::Ps5ParamJsonReader::TryReadPs5Param(bytes);
    if (!info) {
        warnings.push_back("Could not parse " + paramPath.string());
    }
    return info;
}

GameContentKind ClassifyContent(const fs::path& scanRoot, const fs::path& installRoot,
                                bool hasMetadata) {
    std::error_code error;
    const auto relative = fs::relative(installRoot, scanRoot, error);
    if (!error) {
        for (const auto& component : relative) {
            const auto name = Lower(component.string());
            if (name.rfind("dlc", 0) == 0 || name.rfind("addcont", 0) == 0) {
                return GameContentKind::Dlc;
            }
            if (name == "update" || name == "patch") return GameContentKind::Update;
        }
    }
    // Update content usually ships a nested base_game installation.
    for (fs::directory_iterator it(installRoot, fs::directory_options::skip_permission_denied,
                                   error), end; !error && it != end; it.increment(error)) {
        if (!it->is_directory(error)) continue;
        if (Lower(it->path().filename().string()) == "base_game" && HasMetadata(it->path())) {
            return GameContentKind::Update;
        }
    }
    return hasMetadata ? GameContentKind::Base : GameContentKind::Unknown;
}

bool LooksDecrypted(const fs::path& path, const fs::path& installRoot) {
    const auto relative = path.lexically_relative(installRoot);
    for (const auto& component : relative) {
        if (Lower(component.string()) == "decrypted") return true;
    }
    return false;
}

bool IsUnderBaseGame(const fs::path& executable, const fs::path& installRoot) {
    const auto relative = executable.lexically_relative(installRoot);
    for (const auto& component : relative) {
        if (Lower(component.string()) == "base_game") return true;
    }
    return false;
}

size_t PathDepth(const fs::path& path) {
    return static_cast<size_t>(std::distance(path.begin(), path.end()));
}

struct Candidate {
    fs::path path;
    Loader::ImageProbe probe;
    size_t depth = 0;
};

struct Installation {
    fs::path root;
    std::vector<Candidate> candidates;
    std::optional<Loader::ParamInfo> metadata;
    GameContentKind kind = GameContentKind::Unknown;
    bool decrypted = false;
};

struct MergedInstallation {
    fs::path root;
    std::vector<Candidate> candidates;
    std::optional<Loader::ParamInfo> metadata;
    GameContentKind kind = GameContentKind::Unknown;
};

std::string InstallationIdentity(const Installation& installation) {
    if (installation.metadata && !installation.metadata->titleId.empty()) {
        return installation.metadata->titleId + "|" + installation.metadata->version + "|" +
               GameContentKindName(installation.kind);
    }
    return Lower(installation.root.string());
}

} // namespace

const char* GameContentKindName(GameContentKind kind) {
    switch (kind) {
    case GameContentKind::Base: return "Base";
    case GameContentKind::Update: return "Update";
    case GameContentKind::Dlc: return "DLC";
    case GameContentKind::Unknown: return "Unknown";
    }
    return "Unknown";
}

GameScanResult GameLibraryScanner::Scan(const std::filesystem::path& requested) {
    GameScanResult result;
    std::error_code error;
    const auto canonicalRequested = fs::weakly_canonical(requested, error);
    if (error || (!fs::is_directory(canonicalRequested, error) &&
                  !fs::is_regular_file(canonicalRequested, error))) {
        result.warnings.push_back("Game scan path is not a directory or executable: " +
                                  requested.string());
        return result;
    }

    const bool requestedFile = fs::is_regular_file(canonicalRequested, error);
    const fs::path scanRoot = requestedFile ? canonicalRequested.parent_path()
                                            : canonicalRequested;

    std::vector<fs::path> executables;
    if (requestedFile) {
        if (IsExecutableCandidate(canonicalRequested)) executables.push_back(canonicalRequested);
    } else {
        fs::recursive_directory_iterator it(
            scanRoot, fs::directory_options::skip_permission_denied, error);
        fs::recursive_directory_iterator end;
        for (; it != end; it.increment(error)) {
            if (error) { error.clear(); continue; }
            if (it.depth() > kMaxScanDepth) {
                it.disable_recursion_pending();
                continue;
            }
            const auto path = it->path();
            if (it->is_directory(error)) {
                if (IsDirectorySkipped(path)) it.disable_recursion_pending();
                continue;
            }
            if (!it->is_regular_file(error)) continue;
            if (!IsExecutableCandidate(path)) continue;
            if (auto canonical = Canonical(path)) executables.push_back(std::move(*canonical));
        }
    }

    std::map<std::string, Installation> installations;
    for (const auto& executable : executables) {
        const auto installRoot = FindInstallRoot(executable.parent_path(), scanRoot);
        const auto canonicalRoot = Canonical(installRoot).value_or(installRoot);
        const std::string key = Lower(canonicalRoot.string());
        Installation& installation = installations[key];
        installation.root = canonicalRoot;
        Candidate candidate;
        candidate.path = executable;
        candidate.probe = Loader::ProbeImageBytes(ReadPrefix(executable, kProbeBytes));
        candidate.depth = PathDepth(executable);
        installation.candidates.push_back(std::move(candidate));
    }

    // Merge mirrored installations (for example decrypted/<title>) before
    // choosing an entry point, so a supported root decrypted executable wins
    // over a deeper base_game copy.
    std::vector<MergedInstallation> merged;
    std::map<std::string, size_t> byIdentity;
    for (auto& [key, installation] : installations) {
        (void)key;
        if (installation.candidates.empty()) continue;
        installation.metadata = ReadMetadata(installation.root, result.warnings);
        installation.kind = ClassifyContent(scanRoot, installation.root,
                                            installation.metadata.has_value());
        installation.decrypted = LooksDecrypted(installation.root, scanRoot);
        const std::string identity = InstallationIdentity(installation);
        const auto found = byIdentity.find(identity);
        if (found == byIdentity.end()) {
            MergedInstallation entry;
            entry.root = installation.root;
            entry.candidates = std::move(installation.candidates);
            entry.metadata = std::move(installation.metadata);
            entry.kind = installation.kind;
            byIdentity.emplace(identity, merged.size());
            merged.push_back(std::move(entry));
            continue;
        }
        MergedInstallation& retained = merged[found->second];
        // The canonical (non-decrypted) root names the installation, but the
        // mirrored copy's executables are still valid entry-point candidates.
        if (installation.decrypted && !LooksDecrypted(retained.root, scanRoot)) {
            for (auto& candidate : installation.candidates) {
                retained.candidates.push_back(std::move(candidate));
            }
        } else {
            retained.root = installation.root;
            retained.metadata = std::move(installation.metadata);
            retained.kind = installation.kind;
            for (auto& candidate : installation.candidates) {
                retained.candidates.push_back(std::move(candidate));
            }
        }
    }

    for (auto& installation : merged) {
        auto& candidates = installation.candidates;
        std::sort(candidates.begin(), candidates.end(), [&](const Candidate& left,
                                                            const Candidate& right) {
            return std::make_tuple(!left.probe.executable,
                                   IsUnderBaseGame(left.path, installation.root),
                                   left.depth, Lower(left.path.string())) <
                   std::make_tuple(!right.probe.executable,
                                   IsUnderBaseGame(right.path, installation.root),
                                   right.depth, Lower(right.path.string()));
        });
        const Candidate& primary = candidates.front();

        ScannedGame game;
        game.executablePath = primary.path;
        game.installRoot = installation.root;
        game.kind = installation.kind;
        if (installation.metadata) {
            game.title = installation.metadata->title;
            game.titleId = installation.metadata->titleId;
            game.version = installation.metadata->version;
        }
        if (game.title.empty()) game.title = installation.root.filename().string();
        if (game.title.empty()) game.title = primary.path.parent_path().filename().string();

        game.supported = primary.probe.executable;
        if (!primary.probe.recognized) {
            game.status = "Unsupported executable: " + primary.probe.error;
        } else if (!primary.probe.executable) {
            game.status = primary.probe.error.empty()
                ? "Encrypted SELF payload"
                : primary.probe.error;
        }
        game.complete = installation.metadata.has_value() && !game.titleId.empty() &&
                        game.supported;
        if (!installation.metadata) {
            game.status = "Missing sce_sys/param.json";
        } else if (game.titleId.empty()) {
            game.status = "param.json has no titleId";
        }
        if (game.kind == GameContentKind::Dlc && game.status.empty()) {
            game.status = "Downloadable content";
        }

        for (size_t index = 1; index < candidates.size(); ++index) {
            game.supportExecutables.push_back(candidates[index].path);
        }
        if (game.kind == GameContentKind::Dlc) {
            result.dlc.push_back(std::move(game));
        } else {
            result.games.push_back(std::move(game));
        }
    }

    auto byTitle = [](const ScannedGame& left, const ScannedGame& right) {
        return std::make_pair(Lower(left.title), Lower(left.titleId)) <
               std::make_pair(Lower(right.title), Lower(right.titleId));
    };
    std::sort(result.games.begin(), result.games.end(), byTitle);
    std::sort(result.dlc.begin(), result.dlc.end(), byTitle);
    return result;
}

} // namespace Layra::Core::Library
