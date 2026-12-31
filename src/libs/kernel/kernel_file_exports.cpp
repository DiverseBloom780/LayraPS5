// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "kernel_file_exports.h"
#include "guest_filesystem.h"
#include "../../core/diagnostics/mb3_canary_diag.h"
#include "../../core/diagnostics/mb3_canary_trap.h"
#include "../../logging/log.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Layra::Libs::Kernel {

using namespace HLE;

namespace {

constexpr uint64_t kInvalidHandle = static_cast<uint64_t>(-1);
constexpr uint64_t kTlsErrnoOffset = 0x40;
constexpr size_t kMaxGuestTransfer = 0x40000000; // 1 GiB per I/O call.

/// SharpEmu writes failed POSIX-style calls as -1 with the errno value at
/// fsBase + 0x40 (KernelRuntimeCompatExports.TrySetErrno / TlsErrnoOffset).
/// A guest without a mapped TLS block cannot receive errno; the call still
/// fails with -1 rather than pretending the operation succeeded.
bool TryWriteGuestErrno(CpuContext& ctx, int value) {
    if (ctx.fsBase == 0 || ctx.fsBase > std::numeric_limits<uint64_t>::max() - kTlsErrnoOffset) {
        return false;
    }
    return ctx.Memory().TryWrite(ctx.fsBase + kTlsErrnoOffset,
        reinterpret_cast<const uint8_t*>(&value), sizeof(value));
}

int Fail(CpuContext& ctx, int error) {
    TryWriteGuestErrno(ctx, error);
    ctx.SetReg(CpuRegister::Rax, kInvalidHandle);
    return -1;
}

int Succeed(CpuContext& ctx, uint64_t value) {
    ctx.SetReg(CpuRegister::Rax, value);
    return 0;
}

bool ReadGuestPath(CpuContext& ctx, uint64_t address, std::string& path) {
    if (!ctx.TryReadNullTerminatedUtf8(address, 4096, path)) return false;
    // A full-capacity result without a terminator was truncated at the guest
    // path limit; never let a shortened path alias another file.
    return path.size() < 4096;
}

constexpr uint32_t kAprInvalidFileId = 0xFFFFFFFFu;
constexpr uint64_t kAprMaxPaths = 1024;

/// Synthetic APR file ids: SharpEmu's AmprFileRegistry hands out a stable id
/// per resolved guest path. Layra has no other APR consumer yet, so the id is
/// only required to be stable and non-sentinel for this resolved path.
std::mutex& AprFileIdMutex() {
    static std::mutex value;
    return value;
}

std::unordered_map<std::string, uint32_t>& AprFileIds() {
    static std::unordered_map<std::string, uint32_t> value;
    return value;
}

uint32_t& AprNextFileId() {
    static uint32_t value = 1;
    return value;
}

uint32_t RegisterAprPath(const std::string& guestPath) {
    std::lock_guard<std::mutex> lock(AprFileIdMutex());
    const auto [entry, inserted] = AprFileIds().emplace(guestPath, 0);
    if (inserted) {
        entry->second = AprNextFileId()++;
        if (AprNextFileId() == 0) AprNextFileId() = 1;
    }
    return entry->second;
}

} // namespace

void KernelFileExports::RegisterExports(ModuleManager& manager,
                                        std::shared_ptr<GuestFileSystem> fileSystem) {
    if (!fileSystem) {
        LOG_ERROR("KERNEL_FILE", "Refusing to register file exports without a filesystem.");
        return;
    }

    // NIDs and the success/errno convention are taken from SharpEmu:
    //   src/SharpEmu.Libs/Kernel/KernelExports.cs
    //   src/SharpEmu.Libs/Kernel/KernelMemoryCompatExports.cs
    // Only these kernel and POSIX operations have a reviewed reference ABI.
    // ioctl/fcntl stay unregistered until their NIDs and structures are verified.
    const auto open = [fileSystem](CpuContext& ctx) {
        return KernelOpen(ctx, *fileSystem);
    };
    const auto close = [fileSystem](CpuContext& ctx) {
        return KernelClose(ctx, *fileSystem);
    };
    const auto stat = [fileSystem](CpuContext& ctx) {
        return KernelStat(ctx, *fileSystem);
    };
    const auto fstat = [fileSystem](CpuContext& ctx) {
        return KernelFstat(ctx, *fileSystem);
    };
    const auto read = [fileSystem](CpuContext& ctx) {
        return KernelRead(ctx, *fileSystem);
    };
    const auto lseek = [fileSystem](CpuContext& ctx) {
        return KernelLseek(ctx, *fileSystem);
    };
    const auto write = [fileSystem](CpuContext& ctx) {
        return KernelWrite(ctx, *fileSystem);
    };
    const auto mkdir = [fileSystem](CpuContext& ctx) {
        return KernelMkdir(ctx, *fileSystem);
    };
    const auto rmdir = [fileSystem](CpuContext& ctx) {
        return KernelRmdir(ctx, *fileSystem);
    };
    const auto unlink = [fileSystem](CpuContext& ctx) {
        return KernelUnlink(ctx, *fileSystem);
    };
    const auto rename = [fileSystem](CpuContext& ctx) {
        return KernelRename(ctx, *fileSystem);
    };
    const auto posixOpen = [fileSystem](CpuContext& ctx) {
        return PosixOpen(ctx, *fileSystem);
    };
    const auto posixRead = [fileSystem](CpuContext& ctx) {
        return PosixRead(ctx, *fileSystem);
    };
    const auto posixWrite = [fileSystem](CpuContext& ctx) {
        return PosixWrite(ctx, *fileSystem);
    };
    const auto posixClose = [fileSystem](CpuContext& ctx) {
        return PosixClose(ctx, *fileSystem);
    };

    manager.RegisterExport({"1G3lF1Gg1k8", "sceKernelOpen", "libKernel",
        Generation::Gen4 | Generation::Gen5, open});
    manager.RegisterExport({"UK2Tl2DWUns", "sceKernelClose", "libKernel",
        Generation::Gen4 | Generation::Gen5, close});
    manager.RegisterExport({"eV9wAD2riIA", "sceKernelStat", "libKernel",
        Generation::Gen4 | Generation::Gen5, stat});
    manager.RegisterExport({"kBwCPsYX-m4", "sceKernelFstat", "libKernel",
        Generation::Gen4 | Generation::Gen5, fstat});
    manager.RegisterExport({"Cg4srZ6TKbU", "sceKernelRead", "libKernel",
        Generation::Gen4 | Generation::Gen5, read});
    manager.RegisterExport({"oib76F-12fk", "sceKernelLseek", "libKernel",
        Generation::Gen4 | Generation::Gen5, lseek});
    manager.RegisterExport({"Oy6IpwgtYOk", "lseek", "libKernel",
        Generation::Gen4 | Generation::Gen5, lseek});
    manager.RegisterExport({"4wSze92BhLI", "sceKernelWrite", "libKernel",
        Generation::Gen4 | Generation::Gen5, write});
    manager.RegisterExport({"6c3rCVE-fTU", "_open", "libKernel",
        Generation::Gen4 | Generation::Gen5, posixOpen});
    manager.RegisterExport({"FxVZqBAA7ks", "_write", "libKernel",
        Generation::Gen4 | Generation::Gen5, posixWrite});
    manager.RegisterExport({"DRuBt2pvICk", "_read", "libKernel",
        Generation::Gen4 | Generation::Gen5, posixRead});
    manager.RegisterExport({"NNtFaKJbPt0", "_close", "libKernel",
        Generation::Gen4 | Generation::Gen5, posixClose});
    // POSIX file aliases verified against SharpEmu KernelExports.cs and
    // KernelMemoryCompatExports.cs. They share the reviewed kernel handlers;
    // stat/fstat report success as 0 and failure as -1 with the guest errno.
    manager.RegisterExport({"wuCroIGjt2g", "open", "libKernel",
        Generation::Gen4 | Generation::Gen5, posixOpen});
    manager.RegisterExport({"bY-PO6JhzhQ", "close", "libKernel",
        Generation::Gen4 | Generation::Gen5, posixClose});
    manager.RegisterExport({"AqBioC2vF3I", "read", "libKernel",
        Generation::Gen4 | Generation::Gen5, posixRead});
    manager.RegisterExport({"FN4gaPmuFV8", "write", "libKernel",
        Generation::Gen4 | Generation::Gen5, posixWrite});
    manager.RegisterExport({"E6ao34wPw+U", "stat", "libc",
        Generation::Gen4 | Generation::Gen5, stat});
    manager.RegisterExport({"mqQMh1zPPT8", "fstat", "libc",
        Generation::Gen4 | Generation::Gen5, fstat});
    manager.RegisterExport({"A0O5kF5x4LQ", "_fstat", "libKernel",
        Generation::Gen4 | Generation::Gen5, fstat});
    manager.RegisterExport({"1-LFLmRFxxM", "sceKernelMkdir", "libKernel",
        Generation::Gen4 | Generation::Gen5, mkdir});
    manager.RegisterExport({"naInUjYt3so", "sceKernelRmdir", "libKernel",
        Generation::Gen4 | Generation::Gen5, rmdir});
    manager.RegisterExport({"AUXVxWeJU-A", "sceKernelUnlink", "libKernel",
        Generation::Gen4 | Generation::Gen5, unlink});
    manager.RegisterExport({"52NcYU9+lEo", "sceKernelRename", "libKernel",
        Generation::Gen4 | Generation::Gen5, rename});
    const auto aprResolve = [fileSystem](CpuContext& ctx) {
        return KernelAprResolveFilepathsToIdsAndFileSizes(ctx, *fileSystem);
    };
    manager.RegisterExport({"gEpBkcwxUjw", "sceKernelAprResolveFilepathsToIdsAndFileSizes",
        "libKernel", Generation::Gen4 | Generation::Gen5, aprResolve});
}

int KernelFileExports::KernelOpen(CpuContext& ctx, GuestFileSystem& files) {
    std::string path;
    if (!ReadGuestPath(ctx, ctx[CpuRegister::Rdi], path)) {
        return Fail(ctx, EFAULT);
    }
    int error = 0;
    const int32_t handle = files.Open(path,
        static_cast<uint32_t>(ctx[CpuRegister::Rsi]),
        static_cast<uint32_t>(ctx[CpuRegister::Rdx]), error);
    if (handle < 0) return Fail(ctx, error ? error : EIO);
    return Succeed(ctx, static_cast<uint64_t>(static_cast<uint32_t>(handle)));
}

int KernelFileExports::KernelClose(CpuContext& ctx, GuestFileSystem& files) {
    int error = 0;
    if (files.Close(static_cast<int32_t>(ctx[CpuRegister::Rdi]), error) < 0) {
        return Fail(ctx, error ? error : EBADF);
    }
    return Succeed(ctx, 0);
}

int KernelFileExports::KernelRead(CpuContext& ctx, GuestFileSystem& files) {
    const int32_t handle = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t bufferAddress = ctx[CpuRegister::Rsi];
    const uint64_t requested = ctx[CpuRegister::Rdx];
    if (requested > kMaxGuestTransfer) return Fail(ctx, EINVAL);
    const size_t count = static_cast<size_t>(requested);
    int error = 0;
    if (count == 0) {
        // Validate the descriptor even for a zero-length read.
        if (files.Read(handle, nullptr, 0, error) < 0) return Fail(ctx, error ? error : EBADF);
        return Succeed(ctx, 0);
    }
    std::vector<uint8_t> buffer;
    try {
        buffer.resize(count);
    } catch (const std::bad_alloc&) {
        return Fail(ctx, ENOMEM);
    } catch (const std::length_error&) {
        return Fail(ctx, EINVAL);
    }
    // A failed guest write must not consume file data. Snapshot the host
    // position first and restore it when the guest destination faults.
    int positionError = 0;
    const int64_t startPosition = files.Seek(handle, 0, 1, positionError);
    const int64_t read = files.Read(handle, buffer.data(), count, error);
    if (read < 0) return Fail(ctx, error ? error : EIO);
    if (read > 0 && !ctx.Memory().TryWrite(bufferAddress, buffer.data(),
                                            static_cast<size_t>(read))) {
        if (startPosition >= 0) {
            int rollbackError = 0;
            files.Seek(handle, startPosition, 0, rollbackError);
        }
        return Fail(ctx, EFAULT);
    }
    return Succeed(ctx, static_cast<uint64_t>(read));
}

namespace {

constexpr size_t kMaxGuestWriteLogBytes = 512;

std::string EscapeGuestWriteText(const uint8_t* data, size_t count) {
    static constexpr char kHexDigits[] = "0123456789abcdef";
    std::string escaped;
    escaped.reserve(count);
    for (size_t index = 0; index < count; ++index) {
        const uint8_t byte = data[index];
        switch (byte) {
        case '\\': escaped += "\\\\"; break;
        case '"': escaped += "\\\""; break;
        case '\n': escaped += "\\n"; break;
        case '\r': escaped += "\\r"; break;
        case '\t': escaped += "\\t"; break;
        default:
            if (byte >= 0x20 && byte <= 0x7e) {
                escaped.push_back(static_cast<char>(byte));
            } else {
                escaped += "\\x";
                escaped.push_back(kHexDigits[byte >> 4]);
                escaped.push_back(kHexDigits[byte & 0x0f]);
            }
            break;
        }
    }
    return escaped;
}

void LogGuestWrite(CpuContext& ctx, int32_t handle, const std::vector<uint8_t>& buffer, size_t count) {
    if (handle != 1 && handle != 2) return;
    const size_t shown = (std::min)(count, kMaxGuestWriteLogBytes);
    std::string message = "Guest write fd=" + std::to_string(handle) +
        " bytes=" + std::to_string(count) +
        " text=\"" + EscapeGuestWriteText(buffer.data(), shown) + "\"";
    if (count > shown) {
        message += " truncated=1 shown_bytes=" + std::to_string(shown);
    }
    LOG_INFO("GUEST_WRITE", message);
    static constexpr std::string_view kCanaryNeedle =
        "MallocBinned3 Corruption Canary was 0x0, will be 0x17ea5678";
    if (count >= kCanaryNeedle.size() &&
        std::string_view(reinterpret_cast<const char*>(buffer.data()), count).find(kCanaryNeedle) !=
            std::string_view::npos) {
        ::Layra::Core::Diagnostics::Mb3Canary::Dump(ctx, "guest_write_canary_message");
    }
    ::Layra::Core::Diagnostics::Mb3CanaryTrap::CheckCanaryMessage(ctx, buffer.data(), count);
}

int WriteGuest(CpuContext& ctx, GuestFileSystem& files, bool consoleDescriptors) {
    const int32_t handle = static_cast<int32_t>(ctx[CpuRegister::Rdi]);
    const uint64_t bufferAddress = ctx[CpuRegister::Rsi];
    const uint64_t requested = ctx[CpuRegister::Rdx];
    if (requested > kMaxGuestTransfer) return Fail(ctx, EINVAL);
    const size_t count = static_cast<size_t>(requested);
    const bool console = consoleDescriptors && (handle == 1 || handle == 2);
    int error = 0;
    if (count == 0) {
        if (console) return Succeed(ctx, 0);
        if (files.Write(handle, nullptr, 0, error) < 0) return Fail(ctx, error ? error : EBADF);
        return Succeed(ctx, 0);
    }
    std::vector<uint8_t> buffer;
    try {
        buffer.resize(count);
    } catch (const std::bad_alloc&) {
        return Fail(ctx, ENOMEM);
    } catch (const std::length_error&) {
        return Fail(ctx, EINVAL);
    }
    if (!ctx.Memory().TryRead(bufferAddress, buffer.data(), count)) {
        return Fail(ctx, EFAULT);
    }
    LogGuestWrite(ctx, handle, buffer, count);
    if (console) {
        // Guest stdout/stderr goes directly to the host streams so guest libc
        // messages are visible in the same output as emulator diagnostics.
        FILE* stream = handle == 1 ? stdout : stderr;
        const size_t written = std::fwrite(buffer.data(), 1, count, stream);
        std::fflush(stream);
        if (written == 0) return Fail(ctx, EIO);
        return Succeed(ctx, static_cast<uint64_t>(written));
    }
    const int64_t written = files.Write(handle, buffer.data(), count, error);
    if (written < 0) return Fail(ctx, error ? error : EIO);
    return Succeed(ctx, static_cast<uint64_t>(written));
}

} // namespace

int KernelFileExports::KernelWrite(CpuContext& ctx, GuestFileSystem& files) {
    return WriteGuest(ctx, files, false);
}

int KernelFileExports::PosixOpen(CpuContext& ctx, GuestFileSystem& files) {
    // POSIX _open has the same SysV argument order as sceKernelOpen:
    // (path, flags, mode). GuestFileSystem applies the access mode, creation,
    // truncation, append and read-only mount checks before returning a handle.
    return KernelOpen(ctx, files);
}

int KernelFileExports::PosixRead(CpuContext& ctx, GuestFileSystem& files) {
    return KernelRead(ctx, files);
}

int KernelFileExports::PosixWrite(CpuContext& ctx, GuestFileSystem& files) {
    return WriteGuest(ctx, files, true);
}

int KernelFileExports::PosixClose(CpuContext& ctx, GuestFileSystem& files) {
    return KernelClose(ctx, files);
}

int KernelFileExports::KernelLseek(CpuContext& ctx, GuestFileSystem& files) {
    int error = 0;
    const int64_t position = files.Seek(
        static_cast<int32_t>(ctx[CpuRegister::Rdi]),
        static_cast<int64_t>(ctx[CpuRegister::Rsi]),
        static_cast<int>(ctx[CpuRegister::Rdx]), error);
    if (position < 0) return Fail(ctx, error ? error : EINVAL);
    return Succeed(ctx, static_cast<uint64_t>(position));
}

int KernelFileExports::KernelFstat(CpuContext& ctx, GuestFileSystem& files) {
    const uint64_t target = ctx[CpuRegister::Rsi];
    if (target == 0) return Fail(ctx, EFAULT);
    GuestStat stat{};
    int error = 0;
    if (!files.Fstat(static_cast<int32_t>(ctx[CpuRegister::Rdi]), stat, error)) {
        return Fail(ctx, error ? error : EBADF);
    }
    if (!ctx.Memory().TryWrite(target, reinterpret_cast<const uint8_t*>(&stat), sizeof(stat))) {
        return Fail(ctx, EFAULT);
    }
    return Succeed(ctx, 0);
}

int KernelFileExports::KernelStat(CpuContext& ctx, GuestFileSystem& files) {
    std::string path;
    if (!ReadGuestPath(ctx, ctx[CpuRegister::Rdi], path)) {
        return Fail(ctx, EFAULT);
    }
    const uint64_t target = ctx[CpuRegister::Rsi];
    if (target == 0) return Fail(ctx, EFAULT);
    GuestStat stat{};
    int error = 0;
    if (!files.Stat(path, stat, error)) return Fail(ctx, error ? error : ENOENT);
    if (!ctx.Memory().TryWrite(target, reinterpret_cast<const uint8_t*>(&stat), sizeof(stat))) {
        return Fail(ctx, EFAULT);
    }
    return Succeed(ctx, 0);
}

int KernelFileExports::KernelMkdir(CpuContext& ctx, GuestFileSystem& files) {
    std::string path;
    if (!ReadGuestPath(ctx, ctx[CpuRegister::Rdi], path)) return Fail(ctx, EFAULT);
    bool created = false;
    int error = 0;
    if (!files.Mkdir(path, created, error)) return Fail(ctx, error ? error : EIO);
    return Succeed(ctx, 0);
}

int KernelFileExports::KernelRmdir(CpuContext& ctx, GuestFileSystem& files) {
    std::string path;
    if (!ReadGuestPath(ctx, ctx[CpuRegister::Rdi], path)) return Fail(ctx, EFAULT);
    int error = 0;
    if (!files.Rmdir(path, error)) return Fail(ctx, error ? error : EIO);
    return Succeed(ctx, 0);
}

int KernelFileExports::KernelUnlink(CpuContext& ctx, GuestFileSystem& files) {
    std::string path;
    if (!ReadGuestPath(ctx, ctx[CpuRegister::Rdi], path)) return Fail(ctx, EFAULT);
    int error = 0;
    if (!files.Unlink(path, error)) return Fail(ctx, error ? error : EIO);
    return Succeed(ctx, 0);
}

int KernelFileExports::KernelRename(CpuContext& ctx, GuestFileSystem& files) {
    std::string from;
    std::string to;
    if (!ReadGuestPath(ctx, ctx[CpuRegister::Rdi], from) ||
        !ReadGuestPath(ctx, ctx[CpuRegister::Rsi], to)) {
        return Fail(ctx, EFAULT);
    }
    int error = 0;
    if (!files.Rename(from, to, error)) return Fail(ctx, error ? error : EIO);
    return Succeed(ctx, 0);
}

int KernelFileExports::KernelAprResolveFilepathsToIdsAndFileSizes(CpuContext& ctx,
                                                                   GuestFileSystem& files) {
    // SharpEmu KernelMemoryCompatExports.cs shape: rdi = path list, rsi = count,
    // rdx = ids, rcx = sizes, r8 = first failing index. Invalid arguments and
    // guest memory faults return ORBIS_GEN2 error codes with guest errno; the
    // first path that misses on the host stops the loop with -1 and ENOENT.
    const uint64_t pathListAddress = ctx[CpuRegister::Rdi];
    const uint64_t count = ctx[CpuRegister::Rsi];
    const uint64_t idsAddress = ctx[CpuRegister::Rdx];
    const uint64_t sizesAddress = ctx[CpuRegister::Rcx];
    const uint64_t errorIndexAddress = ctx[CpuRegister::R8];
    if (pathListAddress == 0 || count == 0 || sizesAddress == 0 || count > kAprMaxPaths) {
        TryWriteGuestErrno(ctx, EINVAL);
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }
    for (uint64_t index = 0; index < count; ++index) {
        const uint32_t invalidId = kAprInvalidFileId;
        if (idsAddress != 0 &&
            !ctx.Memory().TryWrite(idsAddress + index * sizeof(uint32_t),
                reinterpret_cast<const uint8_t*>(&invalidId), sizeof(invalidId))) {
            TryWriteGuestErrno(ctx, EFAULT);
            return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
        }
        uint64_t pathAddress = 0;
        if (!ctx.TryReadUInt64(pathListAddress + index * sizeof(uint64_t), pathAddress)) {
            TryWriteGuestErrno(ctx, EFAULT);
            return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
        }
        std::string guestPath;
        if (!ReadGuestPath(ctx, pathAddress, guestPath)) {
            TryWriteGuestErrno(ctx, EFAULT);
            return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
        }
        GuestStat stat{};
        int statError = 0;
        if (!files.Stat(guestPath, stat, statError)) {
            const uint64_t zeroSize = 0;
            if (!ctx.Memory().TryWrite(sizesAddress + index * sizeof(uint64_t),
                    reinterpret_cast<const uint8_t*>(&zeroSize), sizeof(zeroSize))) {
                TryWriteGuestErrno(ctx, EFAULT);
                return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
            }
            const uint32_t failedIndex = static_cast<uint32_t>(index);
            if (errorIndexAddress != 0 &&
                !ctx.Memory().TryWrite(errorIndexAddress,
                    reinterpret_cast<const uint8_t*>(&failedIndex), sizeof(failedIndex))) {
                TryWriteGuestErrno(ctx, EFAULT);
                return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
            }
            TryWriteGuestErrno(ctx, ENOENT);
            ctx.SetReg(CpuRegister::Rax, kInvalidHandle);
            return -1;
        }
        // SharpEmu guest stat modes: directory 0x41FF, regular file 0x81FF.
        // Directories carry no file size in APR resolution.
        const uint64_t fileSize = (stat.st_mode & 0x4000) != 0
            ? 0 : static_cast<uint64_t>(stat.st_size);
        const uint32_t fileId = RegisterAprPath(guestPath);
        if (idsAddress != 0 &&
            !ctx.Memory().TryWrite(idsAddress + index * sizeof(uint32_t),
                reinterpret_cast<const uint8_t*>(&fileId), sizeof(fileId))) {
            TryWriteGuestErrno(ctx, EFAULT);
            return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
        }
        if (!ctx.Memory().TryWrite(sizesAddress + index * sizeof(uint64_t),
                reinterpret_cast<const uint8_t*>(&fileSize), sizeof(fileSize))) {
            TryWriteGuestErrno(ctx, EFAULT);
            return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
        }
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

} // namespace Layra::Libs::Kernel
