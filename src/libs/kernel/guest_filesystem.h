// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <cstddef>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace Layra::Libs::Kernel {

/// Guest-visible 120-byte stat layout. Offsets and the mode values match
/// SharpEmu.Libs.Kernel.KernelMemoryCompatExports (KernelStatSize and the
/// KernelStatSt*Offset constants, GPL-2.0-or-later).
#pragma pack(push, 1)
struct GuestTimespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};

struct GuestStat {
    uint32_t st_dev;
    uint32_t st_ino;
    uint16_t st_mode;
    uint16_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t st_rdev;
    GuestTimespec st_atim;
    GuestTimespec st_mtim;
    GuestTimespec st_ctim;
    int64_t  st_size;
    int64_t  st_blocks;
    uint32_t st_blksize;
    uint32_t st_flags;
    uint32_t st_gen;
    int32_t  st_lspare;
    GuestTimespec st_birthtim;
};
#pragma pack(pop)

static_assert(sizeof(GuestStat) == 120, "PS5 guest stat layout must stay 120 bytes");
static_assert(offsetof(GuestStat, st_atim) == 24, "guest stat atime offset");
static_assert(offsetof(GuestStat, st_mtim) == 40, "guest stat mtime offset");
static_assert(offsetof(GuestStat, st_ctim) == 56, "guest stat ctime offset");
static_assert(offsetof(GuestStat, st_size) == 72, "guest stat size offset");
static_assert(offsetof(GuestStat, st_blocks) == 80, "guest stat blocks offset");
static_assert(offsetof(GuestStat, st_blksize) == 88, "guest stat blksize offset");
static_assert(offsetof(GuestStat, st_birthtim) == 104, "guest stat birth time offset");

/// POSIX open flags used by the guest ABI.
constexpr uint32_t kGuestOReadOnly = 0x0000;
constexpr uint32_t kGuestOWriteOnly = 0x0001;
constexpr uint32_t kGuestOReadWrite = 0x0002;
constexpr uint32_t kGuestOAppend = 0x0008;
constexpr uint32_t kGuestOCreate = 0x0200;
constexpr uint32_t kGuestOTruncate = 0x0400;

/// One guest-visible mount. `guestPrefix` must be an absolute guest path such
/// as "/app0"; `hostRoot` is the corresponding host directory. Read-only
/// mounts reject every mutating operation before touching the host.
struct GuestMountSpec {
    std::string guestPrefix;
    std::filesystem::path hostRoot;
    bool readOnly = true;
};

/// A guest filesystem rooted at one or more host directories. Every guest path
/// is resolved inside the most specific configured mount; absolute host paths,
/// drive letters, UNC shares and `..` components are rejected before any host
/// filesystem call. Path components that are symlinks, junctions or other
/// Windows reparse points are rejected rather than followed.
///
/// Windows opens are re-checked through GetFinalPathNameByHandleW before a
/// guest handle is published. That closes the common link-swap race but does
/// not eliminate every TOCTOU window between path validation and open; callers
/// must treat mounted content as untrusted and keep the mount roots private.
class GuestFileSystem {
public:
    GuestFileSystem() = default;
    ~GuestFileSystem();
    static GuestFileSystem& Instance();

    /// Replaces the complete mount table. Writable roots are created when
    /// missing; read-only roots must already exist. On failure the previous
    /// mounts and open handles are retained.
    bool ConfigureMounts(const std::vector<GuestMountSpec>& mounts, std::string& error);

    /// Legacy single-root API: mounts `root` at "/" with write access.
    bool SetMountRoot(const std::filesystem::path& root, std::string& error);

    /// Returns the configured mounts, most specific first.
    std::vector<GuestMountSpec> Mounts() const;

    /// Root of the legacy "/" mount, or the first configured mount.
    std::filesystem::path MountRoot() const;
    bool HasMount() const;

    /// Closes every open guest handle and forgets the mount table.
    void Reset();
    /// Per-run reset: closes guest handles and clears I/O counters, keeps mounts.
    void ResetRunState();

    /// Closes every open guest handle but keeps the configured mount table,
    /// so a terminated run cannot leak descriptors into a later run.
    void CloseHandles();

    /// Returns a guest handle > 0 on success, or -1 with `error` set to an
    /// errno-compatible value.
    int32_t Open(const std::string& guestPath, uint32_t flags, uint32_t mode, int& error);
    int Close(int32_t handle, int& error);
    int64_t Read(int32_t handle, void* buffer, size_t count, int& error);
    int64_t Write(int32_t handle, const void* buffer, size_t count, int& error);
    int64_t Seek(int32_t handle, int64_t offset, int whence, int& error);

    bool Stat(const std::string& guestPath, GuestStat& out, int& error) const;
    bool Fstat(int32_t handle, GuestStat& out, int& error) const;
    bool Mkdir(const std::string& guestPath, bool& created, int& error);
    bool Rmdir(const std::string& guestPath, int& error);
    bool Unlink(const std::string& guestPath, int& error);
    bool Rename(const std::string& from, const std::string& to, int& error);
    bool Access(const std::string& guestPath, int mode, int& error) const;

    size_t OpenHandleCount() const;

    /// Runtime file-progress counters used by the diagnostic progress summary.
    struct IoStatistics {
        uint64_t opens = 0;
        uint64_t reads = 0;
        uint64_t bytesRead = 0;
        size_t openHandles = 0;
        std::string lastOpenPath;
        std::string lastReadPath;
    };
    IoStatistics IoSnapshot() const;

private:
    struct IoCounters {
        uint64_t opens = 0;
        uint64_t reads = 0;
        uint64_t bytesRead = 0;
        std::string lastOpenPath;
        std::string lastReadPath;
    };

    void RecordRead(int32_t handle, int64_t bytes);

    struct Mount {
        std::string prefix;
        std::filesystem::path root;
        bool readOnly = true;
    };

    bool Resolve(const std::string& guestPath, std::filesystem::path& resolved,
                 Mount& mount, int& error) const;
    intptr_t HostHandle(int32_t handle, int& error) const;
    void CloseAllLocked();

    mutable std::mutex mutex_;
    std::vector<Mount> mounts_;
    std::unordered_map<int32_t, intptr_t> handles_;
    std::unordered_map<int32_t, std::string> handlePaths_;
    IoCounters ioCounters_;
    int32_t nextHandle_ = 100;
};

} // namespace Layra::Libs::Kernel
