// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/memory/virtual_memory.h"
#include "hle/cpu_context.h"
#include "hle/hle_dispatch.h"
#include "hle/module_manager.h"
#include "libs/kernel/guest_filesystem.h"
#include "libs/kernel/kernel_file_exports.h"
#include "logging/log.h"

#include <cerrno>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace Layra;
using Layra::Libs::Kernel::GuestFileSystem;
using Layra::Libs::Kernel::GuestStat;

constexpr uint64_t kBase = 0x1000;
constexpr size_t kMemorySize = 0x10000;
constexpr uint64_t kTls = 0x3000;
constexpr uint64_t kStrings = 0x4000;
constexpr uint64_t kBuffer = 0x4800;
constexpr uint64_t kStat = 0x4900;
constexpr uint64_t kUnmapped = 0x900000;

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

class GuestMemory final : public Core::Memory::IVirtualMemory {
public:
    GuestMemory() : bytes_(kMemorySize, 0), mapped_(true) {}

    void Clear() override {
        std::fill(bytes_.begin(), bytes_.end(), uint8_t{0});
        mapped_ = false;
    }
    void Map(uint64_t address, uint64_t size, uint64_t, const uint8_t* data,
             size_t dataSize, Core::Loader::ProgramHeaderFlags) override {
        Require(address == kBase && size == kMemorySize, "unexpected test mapping");
        Require(dataSize <= size && (dataSize == 0 || data != nullptr), "invalid test mapping data");
        if (dataSize) std::memcpy(bytes_.data(), data, dataSize);
        mapped_ = true;
    }
    std::vector<Core::Memory::VirtualMemoryRegion> SnapshotRegions() const override { return {}; }
    bool TryRead(uint64_t address, uint8_t* destination, size_t size) const override {
        if (!mapped_ || (size && !destination) || !Contains(address, size)) return false;
        if (size) std::memcpy(destination, bytes_.data() + (address - kBase), size);
        return true;
    }
    bool TryWrite(uint64_t address, const uint8_t* source, size_t size) override {
        if (!mapped_ || (size && !source) || !Contains(address, size)) return false;
        if (size) std::memcpy(bytes_.data() + (address - kBase), source, size);
        return true;
    }

private:
    bool Contains(uint64_t address, size_t size) const {
        return address >= kBase && address - kBase <= bytes_.size() &&
            size <= bytes_.size() - static_cast<size_t>(address - kBase);
    }

    std::vector<uint8_t> bytes_;
    bool mapped_;
};

void WriteString(GuestMemory& memory, uint64_t address, const std::string& value) {
    Require(memory.TryWrite(address, reinterpret_cast<const uint8_t*>(value.c_str()),
                            value.size() + 1), "could not write guest string");
}

int32_t GuestErrno(GuestMemory& memory) {
    int32_t value = 0;
    Require(memory.TryRead(kTls + 0x40, reinterpret_cast<uint8_t*>(&value), sizeof(value)),
            "guest errno slot is unreadable");
    return value;
}

HLE::HleInvocationResult Invoke(HLE::ModuleManager& manager, const char* nid,
                                HLE::CpuContext& context) {
    HLE::ExportedFunction function;
    Require(manager.TryGetExport(nid, HLE::Generation::Gen5, function),
            std::string("missing registered NID ") + nid);
    Require(function.libraryName == "libKernel", std::string("wrong library for ") + nid);
    return HLE::InvokeHleHandler(function, context);
}

void SetArgs(HLE::CpuContext& context, uint64_t rdi, uint64_t rsi = 0,
             uint64_t rdx = 0) {
    context.SetReg(HLE::CpuRegister::Rdi, rdi);
    context.SetReg(HLE::CpuRegister::Rsi, rsi);
    context.SetReg(HLE::CpuRegister::Rdx, rdx);
}

void TestGuestFileExports() {
    const auto base = std::filesystem::temp_directory_path() / "layra-kernel-guest-fs";
    const auto content = base / "content";
    const auto saves = base / "saves";
    const auto temp = base / "temp";
    std::error_code ec;
    std::filesystem::remove_all(base, ec);
    std::filesystem::create_directories(content, ec);
    std::filesystem::create_directories(saves, ec);
    std::filesystem::create_directories(temp, ec);
    Require(!ec, "could not create guest fs test roots");
    {
        std::ofstream asset(content / "asset.bin", std::ios::binary);
        asset << "asset-data";
    }

    auto files = std::make_shared<GuestFileSystem>();
    std::string mountError;
    Require(files->ConfigureMounts({
        {"/app0", content, true},
        {"/savedata0", saves, false},
        {"/temp0", temp, false},
    }, mountError), "could not configure guest mounts: " + mountError);

    HLE::ModuleManager manager;
    Libs::Kernel::KernelFileExports::RegisterExports(manager, files);

    const char* nidOpen = "1G3lF1Gg1k8";
    const char* nidClose = "UK2Tl2DWUns";
    const char* nidStat = "eV9wAD2riIA";
    const char* nidFstat = "kBwCPsYX-m4";
    const char* nidRead = "Cg4srZ6TKbU";
    const char* nidLseek = "oib76F-12fk";
    const char* nidLseekPosix = "Oy6IpwgtYOk";
    const char* nidWrite = "4wSze92BhLI";
    const char* nidPosixOpen = "6c3rCVE-fTU";
    const char* nidPosixWrite = "FxVZqBAA7ks";
    const char* nidWritePosix = "FN4gaPmuFV8";
    const char* nidMkdir = "1-LFLmRFxxM";
    const char* nidRmdir = "naInUjYt3so";
    const char* nidUnlink = "AUXVxWeJU-A";
    const char* nidRename = "52NcYU9+lEo";
    for (const char* nid : {nidOpen, nidClose, nidStat, nidFstat, nidRead, nidLseek,
            nidLseekPosix, nidWrite, nidPosixOpen, nidPosixWrite, nidWritePosix, nidMkdir, nidRmdir,
            nidUnlink, nidRename}) {
        HLE::ExportedFunction function;
        Require(manager.TryGetExport(nid, HLE::Generation::Gen5, function),
                std::string("unregistered file NID ") + nid);
        HLE::ExportedFunction gen4;
        Require(manager.TryGetExport(nid, HLE::Generation::Gen4, gen4),
                std::string("file export is not Gen4-capable: ") + nid);
    }
    HLE::ExportedFunction unsupported;
    Require(!manager.TryGetExport("ioctlNid", HLE::Generation::Gen5, unsupported),
            "unverified ioctl export was registered");

    GuestMemory memory;
    HLE::CpuContext context(memory, HLE::Generation::Gen5);
    context.fsBase = kTls;

    WriteString(memory, kStrings, "/savedata0/slot.bin");
    SetArgs(context, kStrings, Libs::Kernel::kGuestOReadWrite |
        Libs::Kernel::kGuestOCreate | Libs::Kernel::kGuestOTruncate, 0644);
    auto result = Invoke(manager, nidOpen, context);
    Require(!result.threw, "open handler threw: " + result.error);
    const uint64_t fd = result.guestRax;
    Require(fd > 0 && fd < 0x1000, "open did not return a guest descriptor");

    Require(memory.TryWrite(kBuffer, reinterpret_cast<const uint8_t*>("save"), 4),
            "could not prepare guest write buffer");
    SetArgs(context, fd, kBuffer, 4);
    result = Invoke(manager, nidWrite, context);
    Require(!result.threw && result.guestRax == 4, "write did not report four bytes");

    SetArgs(context, fd, 0, 0);
    result = Invoke(manager, nidLseek, context);
    Require(!result.threw && result.guestRax == 0, "lseek to start failed");

    SetArgs(context, fd, kBuffer, 4);
    Require(memory.TryWrite(kBuffer, reinterpret_cast<const uint8_t*>("xxxx"), 4),
            "could not clear the guest read buffer");
    result = Invoke(manager, nidRead, context);
    Require(!result.threw && result.guestRax == 4, "read did not report four bytes");
    uint8_t readBack[4]{};
    Require(memory.TryRead(kBuffer, readBack, 4) && std::memcmp(readBack, "save", 4) == 0,
            "read did not return the written bytes");

    SetArgs(context, fd, kStat);
    result = Invoke(manager, nidFstat, context);
    Require(!result.threw && result.guestRax == 0, "fstat failed");
    GuestStat stat{};
    Require(memory.TryRead(kStat, reinterpret_cast<uint8_t*>(&stat), sizeof(stat)),
            "fstat did not write the guest stat structure");
    Require(stat.st_size == 4, "fstat reported the wrong size");

    SetArgs(context, fd);
    result = Invoke(manager, nidClose, context);
    Require(!result.threw && result.guestRax == 0, "close failed");
    Require(files->OpenHandleCount() == 0, "close leaked a guest descriptor");

    SetArgs(context, fd, kBuffer, 1);
    result = Invoke(manager, nidRead, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1),
            "read on a closed descriptor unexpectedly succeeded");
    Require(GuestErrno(memory) == EBADF, "closed-descriptor errno was not EBADF");
    SetArgs(context, fd, 0, 0);
    result = Invoke(manager, nidLseekPosix, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
                GuestErrno(memory) == EBADF,
            "lseek on a closed descriptor did not report EBADF");

    WriteString(memory, kStrings, "/app0/asset.bin");
    SetArgs(context, kStrings, Libs::Kernel::kGuestOReadWrite, 0);
    result = Invoke(manager, nidOpen, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
                GuestErrno(memory) == EACCES,
            "read-only content mount accepted a write open through HLE");

    WriteString(memory, kStrings, "/app0/missing.bin");
    SetArgs(context, kStrings, Libs::Kernel::kGuestOReadOnly, 0);
    result = Invoke(manager, nidOpen, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
                GuestErrno(memory) == ENOENT,
            "missing file did not report ENOENT through HLE");

    WriteString(memory, kStrings, "/app0/asset.bin");
    SetArgs(context, kStrings, Libs::Kernel::kGuestOReadOnly, 0);
    result = Invoke(manager, nidOpen, context);
    Require(!result.threw && result.guestRax > 0, "read-only content open failed");
    const uint64_t assetFd = result.guestRax;
    // POSIX lseek alias: SEEK_SET/CUR/END on the real 10-byte asset file.
    SetArgs(context, assetFd, 4, 0);
    result = Invoke(manager, nidLseekPosix, context);
    Require(!result.threw && result.guestRax == 4,
            "lseek SET did not return the requested position");
    SetArgs(context, assetFd, 2, 1);
    result = Invoke(manager, nidLseekPosix, context);
    Require(!result.threw && result.guestRax == 6,
            "lseek CUR did not return the current position plus offset");
    SetArgs(context, assetFd, 4, 1);
    result = Invoke(manager, nidLseekPosix, context);
    Require(!result.threw && result.guestRax == 10,
            "lseek CUR did not reach the end of the file");
    SetArgs(context, assetFd, -2, 2);
    result = Invoke(manager, nidLseekPosix, context);
    Require(!result.threw && result.guestRax == 8,
            "lseek END did not return the size plus offset");
    // ftell-equivalent: seek to end, tell with CUR 0, then rewind with SET 0.
    SetArgs(context, assetFd, 0, 2);
    result = Invoke(manager, nidLseekPosix, context);
    Require(!result.threw && result.guestRax == 10,
            "lseek END 0 did not report the file size");
    SetArgs(context, assetFd, 0, 1);
    result = Invoke(manager, nidLseekPosix, context);
    Require(!result.threw && result.guestRax == 10,
            "lseek CUR 0 tell did not report the end position");
    SetArgs(context, assetFd, 0, 0);
    result = Invoke(manager, nidLseekPosix, context);
    Require(!result.threw && result.guestRax == 0,
            "lseek SET 0 did not rewind the file");
    SetArgs(context, assetFd, -1, 0);
    result = Invoke(manager, nidLseekPosix, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
                GuestErrno(memory) == EINVAL,
            "lseek with a negative resulting offset did not report EINVAL");
    SetArgs(context, assetFd, 0, 3);
    result = Invoke(manager, nidLseekPosix, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
                GuestErrno(memory) == EINVAL,
            "lseek with an invalid whence did not report EINVAL");
    SetArgs(context, 77, 0, 0);
    result = Invoke(manager, nidLseekPosix, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
                GuestErrno(memory) == EBADF,
            "lseek on an unknown descriptor did not report EBADF");
    SetArgs(context, assetFd, kUnmapped, 1);
    result = Invoke(manager, nidRead, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
                GuestErrno(memory) == EFAULT,
            "unmapped guest read buffer did not report EFAULT");
    SetArgs(context, assetFd, 0, 0);
    result = Invoke(manager, nidLseek, context);
    Require(!result.threw && result.guestRax == 0,
            "failed guest read consumed file data without rolling back the offset");
    SetArgs(context, assetFd);
    result = Invoke(manager, nidClose, context);
    Require(!result.threw && result.guestRax == 0, "asset close failed");

    WriteString(memory, kStrings, "/app0/asset.bin");
    SetArgs(context, kStrings, kUnmapped);
    result = Invoke(manager, nidStat, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
                GuestErrno(memory) == EFAULT,
            "unmapped stat destination did not report EFAULT");

    // _open routes through GuestFileSystem with (path, flags, mode), returns a
    // guest descriptor, and reports failures as -1 plus guest errno.
    WriteString(memory, kStrings, "/savedata0/posix-open.bin");
    SetArgs(context, kStrings, Libs::Kernel::kGuestOReadWrite |
        Libs::Kernel::kGuestOCreate | Libs::Kernel::kGuestOTruncate, 0640);
    result = Invoke(manager, nidPosixOpen, context);
    Require(!result.threw && result.guestRax > 0 && result.guestRax < 0x1000,
            "_open did not return a guest descriptor");
    const uint64_t posixOpenFd = result.guestRax;
    Require(memory.TryWrite(kBuffer, reinterpret_cast<const uint8_t*>("open"), 4),
            "could not prepare _open guest buffer");
    SetArgs(context, posixOpenFd, kBuffer, 4);
    result = Invoke(manager, nidWrite, context);
    Require(!result.threw && result.guestRax == 4,
            "write through an _open descriptor did not report four bytes");
    SetArgs(context, posixOpenFd);
    result = Invoke(manager, nidClose, context);
    Require(!result.threw && result.guestRax == 0, "_open descriptor close failed");

    WriteString(memory, kStrings, "/app0/asset.bin");
    SetArgs(context, kStrings, Libs::Kernel::kGuestOReadOnly, 0);
    result = Invoke(manager, nidPosixOpen, context);
    Require(!result.threw && result.guestRax > 0, "_open read-only content open failed");
    const uint64_t posixAssetFd = result.guestRax;
    SetArgs(context, posixAssetFd);
    result = Invoke(manager, nidClose, context);
    Require(!result.threw && result.guestRax == 0, "_open content close failed");

    WriteString(memory, kStrings, "/app0/asset.bin");
    SetArgs(context, kStrings, Libs::Kernel::kGuestOReadWrite, 0);
    result = Invoke(manager, nidPosixOpen, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
                GuestErrno(memory) == EACCES,
            "_open write on a read-only mount did not report EACCES");

    WriteString(memory, kStrings, "/app0/asset.bin");
    SetArgs(context, kStrings, 3, 0);
    result = Invoke(manager, nidPosixOpen, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
                GuestErrno(memory) == EINVAL,
            "_open did not reject an invalid access mode with EINVAL");

    WriteString(memory, kStrings, "/app0/missing-open.bin");
    SetArgs(context, kStrings, Libs::Kernel::kGuestOReadOnly, 0);
    result = Invoke(manager, nidPosixOpen, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
                GuestErrno(memory) == ENOENT,
            "_open missing file did not report ENOENT");

    SetArgs(context, 0, Libs::Kernel::kGuestOReadOnly, 0);
    result = Invoke(manager, nidPosixOpen, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
                GuestErrno(memory) == EFAULT,
            "_open with a null path did not report EFAULT");

    // _write routes fd 1/2 to host output and other descriptors through the
    // existing guest descriptor table. Bad descriptors and bad buffers fail.
    WriteString(memory, kStrings, "/savedata0/posix.bin");
    SetArgs(context, kStrings, Libs::Kernel::kGuestOReadWrite |
        Libs::Kernel::kGuestOCreate | Libs::Kernel::kGuestOTruncate, 0644);
    result = Invoke(manager, nidOpen, context);
    Require(!result.threw && result.guestRax > 0, "posix write open failed");
    const uint64_t posixFd = result.guestRax;
    Require(memory.TryWrite(kBuffer, reinterpret_cast<const uint8_t*>("posix"), 5),
            "could not prepare posix guest buffer");
    SetArgs(context, posixFd, kBuffer, 5);
    result = Invoke(manager, nidPosixWrite, context);
    Require(!result.threw && result.guestRax == 5,
            "_write through a guest descriptor did not report five bytes");
    SetArgs(context, posixFd);
    result = Invoke(manager, nidClose, context);
    Require(!result.threw && result.guestRax == 0, "posix descriptor close failed");

    auto& log = Layra::Logging::Log::Instance();
    log.Clear();
    const std::string shortGuestText = std::string("line1\n") + static_cast<char>(0x01) + "tail";
    Require(memory.TryWrite(kBuffer,
            reinterpret_cast<const uint8_t*>(shortGuestText.data()), shortGuestText.size()),
            "could not prepare guest diagnostic write buffer");
    SetArgs(context, 2, kBuffer, shortGuestText.size());
    result = Invoke(manager, nidPosixWrite, context);
    Require(!result.threw && result.guestRax == shortGuestText.size(),
            "_write to fd 2 did not report the diagnostic byte count");
    bool sawEscapedGuestWrite = false;
    for (const auto& entry : log.Snapshot()) {
        if (entry.category == "GUEST_WRITE" &&
            entry.level == Layra::Logging::LogLevel::Info &&
            entry.message.find("fd=2") != std::string::npos &&
            entry.message.find("bytes=" + std::to_string(shortGuestText.size())) != std::string::npos &&
            entry.message.find("text=\"line1\\n\\x01tail\"") != std::string::npos) {
            sawEscapedGuestWrite = true;
        }
    }
    Require(sawEscapedGuestWrite,
            "_write diagnostic log did not escape newline and non-printable byte");

    log.Clear();
    std::string largeGuestText(512, 'A');
    largeGuestText += "TAIL";
    Require(memory.TryWrite(kBuffer,
            reinterpret_cast<const uint8_t*>(largeGuestText.data()), largeGuestText.size()),
            "could not prepare large guest diagnostic buffer");
    SetArgs(context, 1, kBuffer, largeGuestText.size());
    result = Invoke(manager, nidWritePosix, context);
    Require(!result.threw && result.guestRax == largeGuestText.size(),
            "write to fd 1 did not report the diagnostic byte count");
    bool sawTruncatedGuestWrite = false;
    for (const auto& entry : log.Snapshot()) {
        if (entry.category == "GUEST_WRITE" &&
            entry.message.find("fd=1") != std::string::npos &&
            entry.message.find("bytes=516") != std::string::npos &&
            entry.message.find("text=\"" + std::string(512, 'A') + "\" truncated=1 shown_bytes=512") !=
                std::string::npos &&
            entry.message.find("TAIL") == std::string::npos) {
            sawTruncatedGuestWrite = true;
        }
    }
    Require(sawTruncatedGuestWrite,
            "write diagnostic log did not cap text at 512 bytes and note truncation");

    Require(memory.TryWrite(kBuffer, reinterpret_cast<const uint8_t*>("fd2"), 3),
            "could not prepare guest stderr buffer");
    SetArgs(context, 2, kBuffer, 3);
    result = Invoke(manager, nidPosixWrite, context);
    Require(!result.threw && result.guestRax == 3,
            "_write to fd 2 did not report three bytes");
    SetArgs(context, 1, kBuffer, 3);
    result = Invoke(manager, nidPosixWrite, context);
    Require(!result.threw && result.guestRax == 3,
            "_write to fd 1 did not report three bytes");
    SetArgs(context, 77, kBuffer, 3);
    result = Invoke(manager, nidPosixWrite, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
                GuestErrno(memory) == EBADF,
            "_write on an unknown descriptor did not report EBADF");
    SetArgs(context, 2, kUnmapped, 3);
    result = Invoke(manager, nidPosixWrite, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
                GuestErrno(memory) == EFAULT,
            "_write with an unreadable buffer did not report EFAULT");

    // sceKernelMkdir creates one directory on a writable mount and reports an
    // existing path, missing parent, read-only mount and bad path.
    WriteString(memory, kStrings, "/savedata0/newdir");
    SetArgs(context, kStrings, 0755, 0);
    result = Invoke(manager, nidMkdir, context);
    Require(!result.threw && result.guestRax == 0,
            "sceKernelMkdir did not create a new directory");
    Require(std::filesystem::is_directory(saves / "newdir"),
            "sceKernelMkdir did not create the host directory");

    WriteString(memory, kStrings, "/savedata0/newdir");
    SetArgs(context, kStrings, 0755, 0);
    result = Invoke(manager, nidMkdir, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
                GuestErrno(memory) == EEXIST,
            "sceKernelMkdir on an existing directory did not report EEXIST");

    WriteString(memory, kStrings, "/savedata0/missing/child");
    SetArgs(context, kStrings, 0755, 0);
    result = Invoke(manager, nidMkdir, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
                GuestErrno(memory) == ENOENT,
            "sceKernelMkdir with a missing parent did not report ENOENT");

    WriteString(memory, kStrings, "/app0/blocked");
    SetArgs(context, kStrings, 0755, 0);
    result = Invoke(manager, nidMkdir, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
                GuestErrno(memory) == EACCES,
            "sceKernelMkdir on a read-only mount did not report EACCES");

    SetArgs(context, 0, 0755, 0);
    result = Invoke(manager, nidMkdir, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
                GuestErrno(memory) == EFAULT,
            "sceKernelMkdir with a null path did not report EFAULT");

    // sceKernelRmdir removes an empty directory only.
    WriteString(memory, kStrings, "/savedata0/newdir");
    SetArgs(context, kStrings);
    result = Invoke(manager, nidRmdir, context);
    Require(!result.threw && result.guestRax == 0,
            "sceKernelRmdir did not remove an empty directory");
    Require(!std::filesystem::exists(saves / "newdir"),
            "sceKernelRmdir did not remove the host directory");

    WriteString(memory, kStrings, "/savedata0/newdir");
    SetArgs(context, kStrings);
    result = Invoke(manager, nidRmdir, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
                GuestErrno(memory) == ENOENT,
            "sceKernelRmdir on a missing directory did not report ENOENT");

    WriteString(memory, kStrings, "/savedata0/keep");
    SetArgs(context, kStrings, 0755, 0);
    result = Invoke(manager, nidMkdir, context);
    Require(!result.threw && result.guestRax == 0,
            "sceKernelMkdir setup for the non-empty rmdir test failed");
    WriteString(memory, kStrings, "/savedata0/keep/item.bin");
    SetArgs(context, kStrings, Libs::Kernel::kGuestOReadWrite |
        Libs::Kernel::kGuestOCreate | Libs::Kernel::kGuestOTruncate, 0644);
    result = Invoke(manager, nidOpen, context);
    Require(!result.threw && result.guestRax > 0,
            "could not create the non-empty rmdir fixture");
    const uint64_t keepFd = result.guestRax;
    SetArgs(context, keepFd);
    result = Invoke(manager, nidClose, context);
    Require(!result.threw && result.guestRax == 0,
            "could not close the non-empty rmdir fixture");

    WriteString(memory, kStrings, "/savedata0/keep");
    SetArgs(context, kStrings);
    result = Invoke(manager, nidRmdir, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
                GuestErrno(memory) == ENOTEMPTY,
            "sceKernelRmdir on a non-empty directory did not report ENOTEMPTY");

    WriteString(memory, kStrings, "/app0/blocked");
    SetArgs(context, kStrings);
    result = Invoke(manager, nidRmdir, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
                GuestErrno(memory) == EACCES,
            "sceKernelRmdir on a read-only mount did not report EACCES");

    // sceKernelUnlink removes an existing file and reports a missing file.
    WriteString(memory, kStrings, "/savedata0/unlink.bin");
    SetArgs(context, kStrings, Libs::Kernel::kGuestOReadWrite |
        Libs::Kernel::kGuestOCreate | Libs::Kernel::kGuestOTruncate, 0644);
    result = Invoke(manager, nidOpen, context);
    Require(!result.threw && result.guestRax > 0,
            "could not create the unlink fixture");
    const uint64_t unlinkFd = result.guestRax;
    SetArgs(context, unlinkFd);
    result = Invoke(manager, nidClose, context);
    Require(!result.threw && result.guestRax == 0, "could not close the unlink fixture");

    WriteString(memory, kStrings, "/savedata0/unlink.bin");
    SetArgs(context, kStrings);
    result = Invoke(manager, nidUnlink, context);
    Require(!result.threw && result.guestRax == 0,
            "sceKernelUnlink did not remove an existing file");
    Require(!std::filesystem::exists(saves / "unlink.bin"),
            "sceKernelUnlink did not remove the host file");

    WriteString(memory, kStrings, "/savedata0/unlink.bin");
    SetArgs(context, kStrings);
    result = Invoke(manager, nidUnlink, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
                GuestErrno(memory) == ENOENT,
            "sceKernelUnlink on a missing file did not report ENOENT");

    // sceKernelRename moves a file inside one writable mount.
    WriteString(memory, kStrings, "/savedata0/old.bin");
    SetArgs(context, kStrings, Libs::Kernel::kGuestOReadWrite |
        Libs::Kernel::kGuestOCreate | Libs::Kernel::kGuestOTruncate, 0644);
    result = Invoke(manager, nidOpen, context);
    Require(!result.threw && result.guestRax > 0,
            "could not create the rename fixture");
    const uint64_t renameFd = result.guestRax;
    Require(memory.TryWrite(kBuffer, reinterpret_cast<const uint8_t*>("rename"), 6),
            "could not prepare the rename payload");
    SetArgs(context, renameFd, kBuffer, 6);
    result = Invoke(manager, nidWrite, context);
    Require(!result.threw && result.guestRax == 6,
            "could not write the rename fixture payload");
    SetArgs(context, renameFd);
    result = Invoke(manager, nidClose, context);
    Require(!result.threw && result.guestRax == 0, "could not close the rename fixture");

    WriteString(memory, kStrings, "/savedata0/old.bin");
    WriteString(memory, kStrings + 0x100, "/savedata0/new.bin");
    SetArgs(context, kStrings, kStrings + 0x100);
    result = Invoke(manager, nidRename, context);
    Require(!result.threw && result.guestRax == 0,
            "sceKernelRename did not rename an existing file");
    Require(!std::filesystem::exists(saves / "old.bin") &&
                std::filesystem::exists(saves / "new.bin"),
            "sceKernelRename did not move the host file");
    {
        std::ifstream renamed(saves / "new.bin", std::ios::binary);
        std::string renamedBytes((std::istreambuf_iterator<char>(renamed)),
                                 std::istreambuf_iterator<char>());
        Require(renamedBytes == "rename", "sceKernelRename changed the file contents");
    }

    WriteString(memory, kStrings, "/savedata0/missing.bin");
    WriteString(memory, kStrings + 0x100, "/savedata0/never.bin");
    SetArgs(context, kStrings, kStrings + 0x100);
    result = Invoke(manager, nidRename, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
                GuestErrno(memory) == ENOENT,
            "sceKernelRename on a missing source did not report ENOENT");

    WriteString(memory, kStrings, "/app0/asset.bin");
    WriteString(memory, kStrings + 0x100, "/app0/renamed.bin");
    SetArgs(context, kStrings, kStrings + 0x100);
    result = Invoke(manager, nidRename, context);
    Require(!result.threw && result.guestRax == static_cast<uint64_t>(-1) &&
                GuestErrno(memory) == EACCES,
            "sceKernelRename on a read-only mount did not report EACCES");

    files->Reset();
    std::filesystem::remove_all(base, ec);
}

} // namespace

int main() {
    try {
        TestGuestFileExports();
        std::cout << "PASS: kernel file NIDs, guest ABI, errno, and mounted descriptors\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: kernel guest filesystem ABI: " << error.what() << '\n';
        return 1;
    }
}
