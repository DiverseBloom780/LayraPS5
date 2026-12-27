// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "libs/kernel/guest_filesystem.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

using namespace Layra::Libs::Kernel;

namespace {

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

std::filesystem::path MakeTempRoot() {
    const auto root = std::filesystem::temp_directory_path() / "layra-kernel-fs-tests";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    return root;
}

void TestFileRoundTrip() {
    GuestFileSystem& files = GuestFileSystem::Instance();
    int error = 0;
    bool created = false;
    Require(files.Mkdir("/saves", created, error) && created,
            "could not create /saves, errno=" + std::to_string(error));
    const int32_t handle = files.Open("/saves/slot1.bin",
        kGuestOReadWrite | kGuestOCreate | kGuestOTruncate, 0644, error);
    Require(handle > 0, "open with O_CREAT failed, errno=" + std::to_string(error));

    const char payload[] = "layra-save";
    Require(files.Write(handle, payload, sizeof(payload) - 1, error) ==
                static_cast<int64_t>(sizeof(payload) - 1),
            "write failed, errno=" + std::to_string(error));
    Require(files.Seek(handle, 0, 0, error) == 0, "seek to start failed");
    char buffer[16]{};
    Require(files.Read(handle, buffer, sizeof(payload) - 1, error) ==
                static_cast<int64_t>(sizeof(payload) - 1),
            "read failed, errno=" + std::to_string(error));
    Require(std::memcmp(buffer, payload, sizeof(payload) - 1) == 0,
            "read data did not match what was written");

    GuestStat stat{};
    Require(files.Fstat(handle, stat, error), "fstat failed, errno=" + std::to_string(error));
    Require(stat.st_size == static_cast<int64_t>(sizeof(payload) - 1),
            "fstat reported an incorrect file size");
    Require((stat.st_mode & 0170000) == 0100000, "fstat did not report a regular file");

    Require(files.Seek(handle, 0, 2, error) == static_cast<int64_t>(sizeof(payload) - 1),
            "seek to end returned the wrong offset");
    Require(files.Close(handle, error) == 0, "close failed");
    Require(files.OpenHandleCount() == 0, "closing the last handle leaked a descriptor");

    Require(files.Read(handle, buffer, 1, error) == -1 && error == EBADF,
            "a closed guest handle remained usable");
}

void TestMetadataAndNames() {
    GuestFileSystem& files = GuestFileSystem::Instance();
    int error = 0;
    bool created = false;
    Require(!files.Mkdir("/saves", created, error) && error == EEXIST,
            "mkdir of existing directory did not report EEXIST");
    GuestStat stat{};
    Require(files.Stat("/saves/slot1.bin", stat, error),
            "stat failed, errno=" + std::to_string(error));
    Require(stat.st_size == 10, "stat reported an incorrect size");

    Require(files.Rename("/saves/slot1.bin", "/saves/slot2.bin", error),
            "rename failed, errno=" + std::to_string(error));
    Require(files.Access("/saves/slot2.bin", 0, error), "renamed file is not accessible");
    Require(!files.Access("/saves/slot1.bin", 0, error) && error == ENOENT,
            "old name still resolves after rename");

    Require(files.Unlink("/saves/slot2.bin", error),
            "unlink failed, errno=" + std::to_string(error));
    Require(!files.Stat("/saves/slot2.bin", stat, error) && error == ENOENT,
            "unlinked file still exists");
}

void TestDirectoryAndNameMutations() {
    GuestFileSystem& files = GuestFileSystem::Instance();
    int error = 0;
    bool created = false;

    Require(files.Mkdir("/saves/sub", created, error) && created &&
                std::filesystem::is_directory(files.MountRoot() / "saves" / "sub"),
            "mkdir did not create a new directory, errno=" + std::to_string(error));
    Require(!files.Mkdir("/saves/sub", created, error) && error == EEXIST,
            "mkdir on an existing directory did not report EEXIST");
    Require(files.Mkdir("/saves/sub/child", created, error) && created,
            "mkdir below an existing directory failed, errno=" + std::to_string(error));

    Require(!files.Rmdir("/saves/sub", error) && error == ENOTEMPTY,
            "rmdir on a non-empty directory did not report ENOTEMPTY");
    Require(files.Rmdir("/saves/sub/child", error),
            "rmdir on an empty directory failed, errno=" + std::to_string(error));
    Require(!files.Rmdir("/saves/sub/child", error) && error == ENOENT,
            "rmdir on a missing directory did not report ENOENT");

    const int32_t unlinkFd = files.Open("/saves/unlink-me.bin",
        kGuestOReadWrite | kGuestOCreate | kGuestOTruncate, 0644, error);
    Require(unlinkFd > 0, "could not create the unlink fixture");
    Require(files.Close(unlinkFd, error) == 0, "could not close the unlink fixture");
    Require(files.Unlink("/saves/unlink-me.bin", error),
            "unlink failed, errno=" + std::to_string(error));
    Require(!std::filesystem::exists(files.MountRoot() / "saves" / "unlink-me.bin"),
            "unlink did not remove the host file");
    Require(!files.Unlink("/saves/unlink-me.bin", error) && error == ENOENT,
            "unlink on a missing file did not report ENOENT");

    const int32_t renameFd = files.Open("/saves/rename-from.bin",
        kGuestOReadWrite | kGuestOCreate | kGuestOTruncate, 0644, error);
    Require(renameFd > 0, "could not create the rename fixture");
    Require(files.Write(renameFd, "rename", 6, error) == 6,
            "could not write the rename fixture");
    Require(files.Close(renameFd, error) == 0, "could not close the rename fixture");
    Require(files.Rename("/saves/rename-from.bin", "/saves/rename-to.bin", error),
            "rename failed, errno=" + std::to_string(error));
    GuestStat stat{};
    Require(!files.Stat("/saves/rename-from.bin", stat, error) && error == ENOENT,
            "rename left the old name in place");
    Require(files.Stat("/saves/rename-to.bin", stat, error) && stat.st_size == 6,
            "rename did not produce the new file");
    Require(!files.Rename("/saves/rename-missing.bin", "/saves/rename-never.bin", error) &&
                error == ENOENT,
            "rename of a missing file did not report ENOENT");
}

void TestSandbox() {
    GuestFileSystem& files = GuestFileSystem::Instance();
    const std::filesystem::path root = files.MountRoot();
    struct Case { const char* path; bool open; };
    const Case cases[] = {
        {"../../escape.bin", true},
        {"/../../escape.bin", true},
        {"/saves/../../../escape.bin", true},
        {"C:/Windows/win.ini", true},
        {"//server/share/file.bin", true},
        {"\\\\server\\share\\file.bin", true},
    };
    for (const Case& test : cases) {
        int error = 0;
        GuestStat stat{};
        const bool opened = test.open
            ? files.Open(test.path, kGuestOReadOnly, 0, error) > 0
            : files.Stat(test.path, stat, error);
        Require(!opened && (error == EACCES || error == EPERM || error == ENOENT),
                std::string("sandbox accepted or misreported guest path '") + test.path +
                "', errno=" + std::to_string(error));
    }
    (void)root;
}

void TestDescriptorErrors() {
    GuestFileSystem& files = GuestFileSystem::Instance();
    int error = 0;
    char byte = 0;
    Require(files.Read(4242, &byte, 1, error) == -1 && error == EBADF,
            "read with an unknown guest handle was not rejected");
    Require(files.Write(4242, &byte, 1, error) == -1 && error == EBADF,
            "write with an unknown guest handle was not rejected");
    Require(files.Seek(4242, 0, 0, error) == -1 && error == EBADF,
            "seek with an unknown guest handle was not rejected");
    GuestStat stat{};
    Require(!files.Fstat(4242, stat, error) && error == EBADF,
            "fstat with an unknown guest handle was not rejected");
}

void TestMountReset() {
    GuestFileSystem& files = GuestFileSystem::Instance();
    int error = 0;
    const int32_t handle = files.Open("/saves/mount.bin",
        kGuestOReadWrite | kGuestOCreate, 0644, error);
    Require(handle > 0, "could not open a file for the reset test");
    files.Reset();
    Require(!files.HasMount(), "reset did not clear the mount");
    Require(files.OpenHandleCount() == 0, "reset did not close guest handles");
    Require(files.Open("/saves/mount.bin", kGuestOReadOnly, 0, error) == -1 && error == ENOENT,
            "open without a mount did not fail with ENOENT");
}

void TestMultiMountConfiguration() {
    const auto base = std::filesystem::temp_directory_path() / "layra-kernel-fs-mounts";
    const auto content = base / "content";
    const auto contentSub = content / "sub";
    const auto saves = base / "saves";
    const auto temp = base / "temp";
    std::error_code ec;
    std::filesystem::remove_all(base, ec);
    std::filesystem::create_directories(contentSub, ec);
    std::filesystem::create_directories(saves, ec);
    std::filesystem::create_directories(temp, ec);
    Require(!ec, "could not create multi-mount fixture roots");
    {
        std::ofstream asset(content / "asset.bin", std::ios::binary);
        asset << "content";
        std::ofstream nested(contentSub / "nested.bin", std::ios::binary);
        nested << "nested-content";
    }

    GuestFileSystem files;
    std::string error;
    Require(files.ConfigureMounts({
        {"/app0", content, true},
        {"/app0/sub", contentSub, true},
        {"/savedata0", saves, false},
        {"/temp0", temp, false},
    }, error), "multi-mount configuration failed: " + error);
    Require(files.Mounts().size() == 4, "configured mounts were lost");

    int err = 0;
    const int32_t assetHandle = files.Open("/app0/asset.bin", kGuestOReadOnly, 0, err);
    Require(assetHandle > 0, "read-only content open failed, errno=" + std::to_string(err));
    char buffer[32]{};
    Require(files.Read(assetHandle, buffer, 7, err) == 7 && std::memcmp(buffer, "content", 7) == 0,
            "content read failed, errno=" + std::to_string(err));
    Require(files.Close(assetHandle, err) == 0, "content close failed");

    Require(files.Open("/app0/asset.bin", kGuestOReadWrite, 0, err) == -1 && err == EACCES,
            "read-only content mount accepted a write open");
    bool created = false;
    Require(!files.Mkdir("/app0/newdir", created, err) && err == EACCES,
            "read-only content mount accepted mkdir");

    const int32_t nestedHandle = files.Open("/app0/sub/nested.bin", kGuestOReadOnly, 0, err);
    Require(nestedHandle > 0, "most-specific mount did not resolve, errno=" + std::to_string(err));
    char nested[32]{};
    Require(files.Read(nestedHandle, nested, 14, err) == 14 &&
                std::memcmp(nested, "nested-content", 14) == 0,
            "nested mount returned the wrong content");
    files.Close(nestedHandle, err);

    const int32_t saveHandle = files.Open("/savedata0/slot.bin",
        kGuestOReadWrite | kGuestOCreate | kGuestOTruncate, 0644, err);
    Require(saveHandle > 0, "save mount open failed, errno=" + std::to_string(err));
    Require(files.Write(saveHandle, "save", 4, err) == 4, "save write failed");
    Require(files.Seek(saveHandle, 0, 0, err) == 0, "save seek failed");
    char save[8]{};
    Require(files.Read(saveHandle, save, 4, err) == 4 && std::memcmp(save, "save", 4) == 0,
            "save read failed");
    files.Close(saveHandle, err);

    const int32_t tempHandle = files.Open("/temp0/scratch.bin",
        kGuestOReadWrite | kGuestOCreate | kGuestOTruncate, 0644, err);
    Require(tempHandle > 0, "temp mount open failed, errno=" + std::to_string(err));
    files.Close(tempHandle, err);

    const int32_t keptHandle = files.Open("/temp0/keep.bin",
        kGuestOReadWrite | kGuestOCreate | kGuestOTruncate, 0644, err);
    Require(keptHandle > 0, "could not open a handle for run cleanup");
    files.CloseHandles();
    Require(files.OpenHandleCount() == 0, "run cleanup did not close guest handles");
    Require(files.HasMount(), "run cleanup discarded the configured mounts");

    Require(files.Open("/app0/../savedata0/slot.bin", kGuestOReadOnly, 0, err) == -1 &&
                err == EACCES,
            "parent traversal across mounts was not rejected");

    // A reparse point inside a writable mount must not escape to its target.
#ifdef _WIN32
    const auto outside = base / "outside";
    const auto link = saves / "escape";
    std::filesystem::create_directories(outside, ec);
    const std::wstring linkText = link.wstring();
    const std::wstring outsideText = outside.wstring();
    if (CreateSymbolicLinkW(linkText.c_str(), outsideText.c_str(),
            SYMBOLIC_LINK_FLAG_DIRECTORY | 0x2 /* ALLOW_UNPRIVILEGED_CREATE */)) {
        const int32_t escaped = files.Open("/savedata0/escape/outside.txt",
            kGuestOReadWrite | kGuestOCreate, 0644, err);
        Require(escaped == -1 && err == EACCES,
                "reparse-point path was accepted, errno=" + std::to_string(err));
        std::filesystem::remove(link, ec);
    } else {
        std::cout << "SKIP: directory-link containment check (privilege unavailable)\n";
    }
#endif

    Require(files.OpenHandleCount() == 0, "multi-mount test leaked a handle");
    files.Reset();
    Require(!files.HasMount(), "multi-mount reset did not clear the mounts");
    std::filesystem::remove_all(base, ec);
}

} // namespace

int main() {
    try {
        const auto root = MakeTempRoot();
        std::string mountError;
        Require(GuestFileSystem::Instance().SetMountRoot(root, mountError),
                "could not set guest mount root: " + mountError);
        Require(GuestFileSystem::Instance().HasMount(), "mount was not recorded");

        TestFileRoundTrip();
        TestMetadataAndNames();
        TestDirectoryAndNameMutations();
        TestSandbox();
        TestDescriptorErrors();
        TestMountReset();
        TestMultiMountConfiguration();

        std::error_code ec;
        std::filesystem::remove_all(root, ec);
        std::cout << "PASS: kernel guest filesystem sandbox and I/O\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: kernel guest filesystem: " << error.what() << '\n';
        return 1;
    }
}
