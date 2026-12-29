// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/library/game_library_scanner.h"
#include "core/loader/elf_header.h"
#include "core/loader/image_probe.h"
#include "core/loader/self_header.h"
#include "core/loader/program_header.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;
using namespace Layra::Core;

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

template <typename T>
void Store(std::vector<uint8_t>& bytes, size_t offset, const T& value) {
    Require(offset <= bytes.size() && sizeof(T) <= bytes.size() - offset,
            "fixture write out of bounds");
    std::memcpy(bytes.data() + offset, &value, sizeof(T));
}

std::vector<uint8_t> MakeElf() {
    Loader::ElfHeader header{};
    header.ident[0] = 0x7F; header.ident[1] = 'E'; header.ident[2] = 'L'; header.ident[3] = 'F';
    header.ident[4] = 2; header.ident[5] = 1; header.ident[8] = 2;
    header.type = 3;
    header.machine = 0x3E;
    header.version = 1;
    header.entryPoint = 0x80;
    header.programHeaderOffset = sizeof(Loader::ElfHeader);
    header.headerSize = sizeof(Loader::ElfHeader);
    header.programHeaderEntrySize = sizeof(Loader::ProgramHeader);
    header.programHeaderCount = 1;
    std::vector<uint8_t> bytes(0x1000);
    Store(bytes, 0, header);
    return bytes;
}

std::vector<uint8_t> MakeSelf(bool encrypted, bool retailHeader = false) {
    std::vector<uint8_t> bytes(0x400);
    Loader::SelfHeader self{};
    const uint8_t legacyIdent[12] = {0x54, 0x14, 0xF5, 0xEE, 0x00, 0x01,
                                     0x01, 0x12, 0x01, 0x01, 0x00, 0x00};
    const uint8_t retailIdent[12] = {0x54, 0x14, 0xF5, 0xEE, 0x10, 0x01,
                                     0x01, 0x12, 0x01, 0x01, 0x00, 0x10};
    std::memcpy(self.ident, retailHeader ? retailIdent : legacyIdent, sizeof(self.ident));
    self.fileSize = bytes.size();
    self.segmentCount = 1;
    self.unknown = retailHeader ? 0x32 : 0x22;
    Store(bytes, 0, self);

    Loader::SelfSegment segment{};
    segment.type = 0x800 | (encrypted ? 0x2 : 0x0);
    segment.offset = 0x100;
    segment.compressedSize = 0x100;
    segment.decompressedSize = 0x100;
    Store(bytes, sizeof(Loader::SelfHeader), segment);

    auto elf = MakeElf();
    std::memcpy(bytes.data() + sizeof(Loader::SelfHeader) + sizeof(Loader::SelfSegment),
                elf.data(), sizeof(Loader::ElfHeader));
    return bytes;
}

void WriteFile(const fs::path& path, const std::vector<uint8_t>& bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    Require(file.is_open(), "could not create fixture file: " + path.string());
    file.write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
    Require(file.good(), "could not write fixture file: " + path.string());
}

void WriteParam(const fs::path& installRoot, const std::string& titleId,
                const std::string& version, const std::string& title) {
    const std::string json = "{\n"
        "  \"titleId\": \"" + titleId + "\",\n"
        "  \"contentVersion\": \"" + version + "\",\n"
        "  \"localizedParameters\": {\n"
        "    \"defaultLanguage\": \"en-US\",\n"
        "    \"en-US\": { \"titleName\": \"" + title + "\" }\n"
        "  }\n"
        "}\n";
    fs::create_directories(installRoot / "sce_sys");
    std::ofstream file(installRoot / "sce_sys" / "param.json",
                       std::ios::binary | std::ios::trunc);
    Require(file.is_open(), "could not create param.json for " + installRoot.string());
    file << json;
    Require(file.good(), "could not write param.json for " + installRoot.string());
    file.close();
}

fs::path MakeRoot(const std::string& name) {
    const fs::path root = fs::temp_directory_path() / ("layra_library_" + name);
    std::error_code error;
    fs::remove_all(root, error);
    fs::create_directories(root, error);
    Require(!error, "could not create fixture root: " + root.string());
    return root;
}

const Library::ScannedGame* FindGame(const Library::GameScanResult& result,
                                     const std::string& titleId) {
    const auto found = std::find_if(result.games.begin(), result.games.end(),
        [&](const auto& game) { return game.titleId == titleId; });
    return found == result.games.end() ? nullptr : &*found;
}

void TestInstallationRootsAndDecryptedFallback() {
    const fs::path root = MakeRoot("nested");
    const fs::path install = root / "PPSA00001";
    WriteParam(install, "PPSA00001", "01.000.000", "Nested Title");
    WriteFile(install / "eboot.bin", MakeSelf(true));            // encrypted root SELF
    WriteFile(install / "decrypted" / "eboot.bin", MakeElf());   // loadable copy
    WriteParam(install / "decrypted", "PPSA00001", "01.000.000", "Nested Title");
    WriteFile(install / "base_game" / "eboot.bin", MakeSelf(false));
    WriteFile(install / "base_game" / "decrypted" / "eboot.bin", MakeElf());

    const auto result = Library::GameLibraryScanner::Scan(root);
    Require(result.games.size() == 1,
        "nested executables were emitted as separate games: " +
        std::to_string(result.games.size()));
    const auto& game = result.games.front();
    Require(game.titleId == "PPSA00001" && game.title == "Nested Title",
        "official title/title ID were not read from the installation root");
    Require(game.version == "01.000.000", "content version was not preserved");
    Require(game.kind == Library::GameContentKind::Base, "base content was misclassified");
    Require(game.complete && game.supported, "supported installation was reported incomplete");
    Require(game.executablePath == fs::weakly_canonical(install / "decrypted" / "eboot.bin"),
        "encrypted SELF was not replaced by the loadable decrypted executable");
    Require(game.supportExecutables.size() == 3,
        "nested base_game/decrypted executables were not attached as support: " +
        std::to_string(game.supportExecutables.size()));

    // Unsupported reporting must stay explicit when no loadable copy exists.
    const fs::path encrypted = root / "PPSA00002";
    WriteParam(encrypted, "PPSA00002", "01.000.000", "Encrypted Only");
    WriteFile(encrypted / "eboot.bin", MakeSelf(true));
    const auto encryptedResult = Library::GameLibraryScanner::Scan(root);
    const auto* encryptedGame = FindGame(encryptedResult, "PPSA00002");
    Require(encryptedGame != nullptr, "encrypted-only installation disappeared from the library");
    Require(!encryptedGame->supported && !encryptedGame->complete,
        "encrypted SELF was reported as playable");
    Require(encryptedGame->status.find("ncrypted") != std::string::npos,
        "encrypted SELF status did not explain the failure: " + encryptedGame->status);

    // A fake-signed SELF with plaintext segments is loadable.
    const fs::path fakeSigned = root / "PPSA00004";
    WriteParam(fakeSigned, "PPSA00004", "01.000.000", "Fake Signed");
    WriteFile(fakeSigned / "eboot.bin", MakeSelf(false));
    const auto fakeResult = Library::GameLibraryScanner::Scan(root);
    const auto* fakeGame = FindGame(fakeResult, "PPSA00004");
    Require(fakeGame != nullptr && fakeGame->supported,
        "unencrypted fake-signed SELF was reported unsupported");

    // Retail PS5 SELF headers use the 0x10/0x32 signing variant.
    const fs::path retailSigned = root / "PPSA00006";
    WriteParam(retailSigned, "PPSA00006", "01.000.000", "Retail Signed");
    WriteFile(retailSigned / "eboot.bin", MakeSelf(false, true));
    const auto retailResult = Library::GameLibraryScanner::Scan(root);
    const auto* retailGame = FindGame(retailResult, "PPSA00006");
    Require(retailGame != nullptr && retailGame->supported,
        "retail-variant fake-signed SELF was reported unsupported: " +
            (retailGame == nullptr ? std::string("missing") : retailGame->status));

    std::error_code error;
    fs::remove_all(root, error);
}

void TestSelfHeaderStructuralValidation() {
    const auto retail = MakeSelf(false, true);
    const auto retailProbe = Loader::ProbeImageBytes(retail);
    Require(retailProbe.recognized && retailProbe.executable,
        "retail SELF header variant was not recognized: " + retailProbe.error);

    const auto legacy = MakeSelf(false);
    const auto legacyProbe = Loader::ProbeImageBytes(legacy);
    Require(legacyProbe.recognized && legacyProbe.executable,
        "legacy SELF header variant was not recognized: " + legacyProbe.error);

    struct HeaderMutation { size_t offset; uint8_t value; };
    for (const auto& mutation : {HeaderMutation{5, 0x00}, HeaderMutation{6, 0x02},
                                 HeaderMutation{7, 0x00}}) {
        auto invalid = retail;
        invalid[mutation.offset] = mutation.value;
        const auto probe = Loader::ProbeImageBytes(invalid);
        Require(!probe.recognized &&
                    probe.error.find("SELF header signature is not recognized") != std::string::npos,
            "SELF structural byte mutation was accepted at offset " +
                std::to_string(mutation.offset));
    }
}

void TestDlcAndIncompleteClassification() {
    const fs::path root = MakeRoot("classification");
    const fs::path base = root / "PPSA00003";
    WriteParam(base, "PPSA00003", "01.005.400", "Atlas Test");
    WriteFile(base / "eboot.bin", MakeElf());
    const fs::path dlc = base / "dlc1";
    WriteParam(dlc, "PPSA00003", "01.005.401", "Atlas Test DLC");
    WriteFile(dlc / "eboot.bin", MakeElf());

    const fs::path loose = root / "Loose Dump";
    WriteFile(loose / "eboot.bin", MakeElf());

    const auto result = Library::GameLibraryScanner::Scan(root);
    Require(result.games.size() == 2,
        "base/unknown games were not both reported: " + std::to_string(result.games.size()));
    Require(result.dlc.size() == 1, "DLC content was not classified separately");
    const auto* game = FindGame(result, "PPSA00003");
    Require(game != nullptr && game->kind == Library::GameContentKind::Base,
        "base game was not classified as base content");
    const auto looseGame = std::find_if(result.games.begin(), result.games.end(),
        [](const auto& entry) { return entry.titleId.empty(); });
    Require(looseGame != result.games.end(), "metadata-less executable was dropped");
    Require(looseGame->title == "Loose Dump" && !looseGame->complete,
        "metadata-less executable was not reported as incomplete");
    Require(looseGame->supported && looseGame->status.find("param.json") != std::string::npos,
        "incomplete status did not name the missing metadata");
    Require(result.dlc.front().kind == Library::GameContentKind::Dlc &&
            result.dlc.front().complete,
        "DLC metadata/classification was not preserved");

    std::error_code error;
    fs::remove_all(root, error);
}

void TestRefreshRemovesStaleEntries() {
    const fs::path root = MakeRoot("refresh");
    const fs::path install = root / "PPSA00005";
    WriteParam(install, "PPSA00005", "01.000.000", "Refresh Test");
    WriteFile(install / "eboot.bin", MakeElf());
    auto first = Library::GameLibraryScanner::Scan(root);
    Require(first.games.size() == 1, "fixture game was not discovered");

    std::error_code error;
    fs::remove_all(install, error);
    Require(!error, "could not remove fixture installation");
    auto second = Library::GameLibraryScanner::Scan(root);
    Require(second.games.empty(), "refresh scan retained a removed installation");

    fs::remove_all(root, error);
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 3 && std::string(argv[1]) == "--scan") {
        try {
            const auto result = Library::GameLibraryScanner::Scan(argv[2]);
            for (const auto& game : result.games) {
                std::cout << "GAME " << game.titleId << " " << game.version << " ["
                          << Library::GameContentKindName(game.kind) << "] "
                          << game.executablePath.string() << "\n";
                if (!game.status.empty()) std::cout << "  status: " << game.status << "\n";
                for (const auto& support : game.supportExecutables) {
                    std::cout << "  support: " << support.string() << "\n";
                }
            }
            for (const auto& dlc : result.dlc) {
                std::cout << "DLC " << dlc.titleId << " " << dlc.version << " "
                          << dlc.executablePath.string() << "\n";
            }
            for (const auto& warning : result.warnings) {
                std::cout << "WARN " << warning << "\n";
            }
            return 0;
        } catch (const std::exception& error) {
            std::cerr << "scan failed: " << error.what() << '\n';
            return 1;
        }
    }
    try {
        TestInstallationRootsAndDecryptedFallback();
        TestSelfHeaderStructuralValidation();
        TestDlcAndIncompleteClassification();
        TestRefreshRemovesStaleEntries();
        std::cout << "LayraPS5 game library scanner tests passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "LayraPS5 game library scanner tests failed: " << error.what() << '\n';
        return 1;
    }
}
