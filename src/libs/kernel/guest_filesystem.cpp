// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "guest_filesystem.h"

#include <algorithm>
#include <cerrno>
#include <cwchar>
#include <cstring>
#include <set>
#include <sstream>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace Layra::Libs::Kernel {
namespace {

#ifdef _WIN32
constexpr int64_t kWindowsToUnixEpochSeconds = 11644473600LL;

GuestTimespec FileTimeToTimespec(const FILETIME& time) {
    ULARGE_INTEGER value{};
    value.LowPart = time.dwLowDateTime;
    value.HighPart = time.dwHighDateTime;
    constexpr uint64_t kTicksPerSecond = 10000000ULL;
    return {static_cast<int64_t>(value.QuadPart / kTicksPerSecond) - kWindowsToUnixEpochSeconds,
            static_cast<int64_t>((value.QuadPart % kTicksPerSecond) * 100ULL)};
}

int LastErrorToErrno(DWORD code) {
    switch (code) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_NAME:
    case ERROR_BAD_PATHNAME: return ENOENT;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_WRITE_PROTECT: return EACCES;
    case ERROR_ALREADY_EXISTS:
    case ERROR_FILE_EXISTS: return EEXIST;
    case ERROR_DIRECTORY: return ENOTDIR;
    case ERROR_DIR_NOT_EMPTY: return ENOTEMPTY;
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL: return ENOSPC;
    case ERROR_TOO_MANY_OPEN_FILES: return EMFILE;
    case ERROR_INVALID_HANDLE: return EBADF;
    case ERROR_NOT_SAME_DEVICE: return EXDEV;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY: return ENOMEM;
    case ERROR_FILENAME_EXCED_RANGE:
    case ERROR_BUFFER_OVERFLOW: return ENAMETOOLONG;
    case ERROR_INVALID_PARAMETER:
    case ERROR_NEGATIVE_SEEK: return EINVAL;
    default: return EIO;
    }
}

void FillGuestStat(const BY_HANDLE_FILE_INFORMATION& info, GuestStat& out) {
    out = {};
    const bool directory = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    // SharpEmu's PS5 mode constants: directory 0x41FF, regular file 0x81FF.
    out.st_mode = static_cast<uint16_t>(directory ? 0x41FF : 0x81FF);
    out.st_nlink = 1;
    out.st_ino = static_cast<uint32_t>(info.nFileIndexLow);
    out.st_dev = info.dwVolumeSerialNumber;
    out.st_size = (static_cast<int64_t>(info.nFileSizeHigh) << 32) |
                  static_cast<int64_t>(info.nFileSizeLow);
    out.st_atim = FileTimeToTimespec(info.ftLastAccessTime);
    out.st_mtim = FileTimeToTimespec(info.ftLastWriteTime);
    out.st_ctim = FileTimeToTimespec(info.ftLastWriteTime);
    out.st_blocks = directory ? 128 : (out.st_size + 511) / 512;
    out.st_blksize = directory ? 65536 : 512;
    out.st_birthtim = FileTimeToTimespec(info.ftCreationTime);
}
#else
void FillGuestStat(const struct stat& host, GuestStat& out) {
    out = {};
    out.st_dev = static_cast<uint32_t>(host.st_dev);
    out.st_ino = static_cast<uint32_t>(host.st_ino);
    out.st_mode = static_cast<uint16_t>(host.st_mode);
    out.st_nlink = static_cast<uint16_t>(host.st_nlink);
    out.st_uid = host.st_uid;
    out.st_gid = host.st_gid;
    out.st_rdev = static_cast<uint32_t>(host.st_rdev);
    out.st_atim = {static_cast<int64_t>(host.st_atime), 0};
    out.st_mtim = {static_cast<int64_t>(host.st_mtime), 0};
    out.st_ctim = {static_cast<int64_t>(host.st_ctime), 0};
    out.st_size = static_cast<int64_t>(host.st_size);
    out.st_blocks = static_cast<int64_t>(host.st_blocks);
    out.st_blksize = static_cast<uint32_t>(host.st_blksize);
    out.st_birthtim = out.st_ctim;
}
#endif

bool IsSeparator(wchar_t value) {
#ifdef _WIN32
    return value == L'/' || value == L'\\';
#else
    return value == L'/';
#endif
}

std::wstring StripTrailingSeparators(std::wstring value) {
    while (value.size() > 1 && IsSeparator(value.back())) {
#ifdef _WIN32
        // Preserve drive roots such as "C:\".
        if (value.size() == 3 && value[1] == L':') break;
#endif
        value.pop_back();
    }
    return value;
}

/// Case-insensitive prefix check with a component boundary so `/saves2`
/// cannot pass as a child of `/saves`.
bool PathWithinRoot(const std::filesystem::path& root, const std::filesystem::path& target) {
    const auto rootText = StripTrailingSeparators(root.wstring());
    const auto targetText = StripTrailingSeparators(target.wstring());
    if (rootText.empty() || targetText.size() < rootText.size()) return false;
#ifdef _WIN32
    if (_wcsnicmp(targetText.c_str(), rootText.c_str(), rootText.size()) != 0) return false;
#else
    if (targetText.compare(0, rootText.size(), rootText) != 0) return false;
#endif
    if (targetText.size() == rootText.size()) return true;
    // A filesystem root such as "C:\" or "/" already ends at a boundary.
    if (IsSeparator(rootText.back())) return true;
    return IsSeparator(targetText[rootText.size()]);
}

#ifdef _WIN32
std::filesystem::path StripExtendedPrefix(std::filesystem::path path) {
    std::wstring text = path.wstring();
    if (text.rfind(L"\\\\?\\UNC\\", 0) == 0) {
        text = L"\\\\" + text.substr(8);
    } else if (text.rfind(L"\\\\?\\", 0) == 0) {
        text = text.substr(4);
    }
    return std::filesystem::path(text);
}

bool VerifyHandleContained(HANDLE handle, const std::filesystem::path& root, int& error) {
    // Fail closed: an open whose final path cannot be verified never becomes a
    // guest handle. This also refuses a reparse target reached during a race.
    DWORD length = GetFinalPathNameByHandleW(handle, nullptr, 0,
        FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (length == 0) {
        error = EACCES;
        return false;
    }
    std::wstring buffer(static_cast<size_t>(length) + 1, L'\0');
    length = GetFinalPathNameByHandleW(handle, buffer.data(),
        static_cast<DWORD>(buffer.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (length == 0 || length >= buffer.size()) {
        error = EACCES;
        return false;
    }
    buffer.resize(length);
    const auto finalPath = StripExtendedPrefix(std::filesystem::path(buffer));
    if (!PathWithinRoot(root, finalPath)) {
        error = EACCES;
        return false;
    }
    error = 0;
    return true;
}
#endif

/// Rejects existing path components that are symbolic links, junctions or
/// other reparse points. The final component is included, so create/truncate
/// cannot be redirected through a link. Non-existent suffixes stop the walk.
bool RejectReparseComponents(const std::filesystem::path& root,
                             const std::filesystem::path& candidate,
                             int& error) {
    std::filesystem::path current = root;
    const auto relative = candidate.lexically_relative(root);
    if (relative.empty() && candidate != root) {
        error = EACCES;
        return false;
    }
    for (const auto& component : relative) {
        if (component.empty() || component == ".") continue;
        if (component == "..") {
            error = EACCES;
            return false;
        }
        current /= component;
        std::error_code ec;
        const auto status = std::filesystem::symlink_status(current, ec);
        const bool exists = !ec && status.type() != std::filesystem::file_type::not_found;
        if (ec && ec != std::errc::no_such_file_or_directory) {
            error = EACCES;
            return false;
        }
        if (exists && std::filesystem::is_symlink(status)) {
            error = EACCES;
            return false;
        }
#ifdef _WIN32
        const DWORD attributes = GetFileAttributesW(current.wstring().c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES &&
            (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
            error = EACCES;
            return false;
        }
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            const DWORD code = GetLastError();
            if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) break;
            error = LastErrorToErrno(code);
            return false;
        }
#else
        if (!exists) break;
#endif
    }
    error = 0;
    return true;
}

bool NormalizeGuestPath(const std::string& guestPath, std::string& normalized, int& error) {
    if (guestPath.empty()) {
        error = ENOENT;
        return false;
    }
    if (guestPath.find('\0') != std::string::npos) {
        error = EINVAL;
        return false;
    }
    // Host-absolute syntax is rejected before any host filesystem call:
    // drive letters and ADS carry a colon, UNC paths start with two separators.
    if (guestPath.find(':') != std::string::npos) {
        error = EACCES;
        return false;
    }
    std::string text = guestPath;
    std::replace(text.begin(), text.end(), '\\', '/');
    if (text.rfind("//", 0) == 0) {
        error = EACCES;
        return false;
    }
    if (text.empty() || text.front() != '/') text.insert(text.begin(), '/');

    std::string result;
    std::size_t start = 1;
    while (start <= text.size()) {
        const std::size_t end = text.find('/', start);
        const std::string component = text.substr(start,
            end == std::string::npos ? std::string::npos : end - start);
        if (component == "..") {
            error = EACCES;
            return false;
        }
        if (!component.empty() && component != ".") {
            result.push_back('/');
            result += component;
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    if (result.empty()) result = "/";
    normalized = std::move(result);
    error = 0;
    return true;
}

std::string NormalizeGuestPrefix(const std::string& prefix, bool& ok, std::string& error) {
    ok = false;
    int resolveError = 0;
    std::string normalized;
    if (!NormalizeGuestPath(prefix, normalized, resolveError)) {
        error = "invalid guest mount prefix '" + prefix + "'";
        return {};
    }
    if (normalized != "/" && normalized.size() > 1 && normalized.back() == '/') {
        normalized.pop_back();
    }
    if (normalized.empty()) normalized = "/";
    ok = true;
    error.clear();
    return normalized;
}

bool IsReadonlyWrite(uint32_t flags, uint32_t access) {
    if (access == kGuestOWriteOnly || access == kGuestOReadWrite) return true;
    return (flags & (kGuestOAppend | kGuestOCreate | kGuestOTruncate)) != 0;
}

#ifdef _WIN32
DWORD MapDesiredAccess(uint32_t access, bool append) {
    DWORD desired = 0;
    if (access != kGuestOWriteOnly) desired |= GENERIC_READ;
    if (access != kGuestOReadOnly) {
        desired |= append ? FILE_APPEND_DATA : GENERIC_WRITE;
    }
    return desired;
}
#endif

} // namespace

GuestFileSystem& GuestFileSystem::Instance() {
    static GuestFileSystem instance;
    return instance;
}

GuestFileSystem::~GuestFileSystem() {
    std::lock_guard<std::mutex> lock(mutex_);
    CloseAllLocked();
}

bool GuestFileSystem::ConfigureMounts(const std::vector<GuestMountSpec>& specs,
                                      std::string& error) {
    if (specs.empty()) {
        error = "at least one guest mount is required";
        return false;
    }

    std::vector<Mount> configured;
    configured.reserve(specs.size());
    std::set<std::string> prefixes;
    std::set<std::string> roots;
    for (const auto& spec : specs) {
        bool prefixOk = false;
        std::string prefixError;
        const std::string prefix = NormalizeGuestPrefix(spec.guestPrefix, prefixOk, prefixError);
        if (!prefixOk) {
            error = prefixError;
            return false;
        }
        if (!prefixes.insert(prefix).second) {
            error = "duplicate guest mount prefix '" + prefix + "'";
            return false;
        }
        if (spec.hostRoot.empty()) {
            error = "host root for guest mount '" + prefix + "' is empty";
            return false;
        }
        if (!spec.hostRoot.is_absolute()) {
            error = "host root for guest mount '" + prefix + "' must be absolute";
            return false;
        }

        std::error_code ec;
        if (spec.readOnly) {
            if (!std::filesystem::exists(spec.hostRoot, ec) || ec ||
                !std::filesystem::is_directory(spec.hostRoot, ec) || ec) {
                error = "read-only root for guest mount '" + prefix +
                    "' must be an existing directory: " + spec.hostRoot.string();
                return false;
            }
        } else {
            std::filesystem::create_directories(spec.hostRoot, ec);
            if (ec) {
                error = "could not create writable root for guest mount '" + prefix +
                    "': " + ec.message();
                return false;
            }
        }
        auto canonical = std::filesystem::weakly_canonical(spec.hostRoot, ec);
        if (ec || canonical.empty() || !std::filesystem::is_directory(canonical, ec) || ec) {
            error = "could not canonicalize host root for guest mount '" + prefix + "'";
            return false;
        }
        std::string rootKey = canonical.lexically_normal().string();
#ifdef _WIN32
        std::transform(rootKey.begin(), rootKey.end(), rootKey.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
#endif
        if (!roots.insert(rootKey).second) {
            error = "guest mounts must use distinct host roots ('" + canonical.string() + "')";
            return false;
        }
        configured.push_back({prefix, std::move(canonical), spec.readOnly});
    }

    // Most specific prefix first. A root "/" mount is the fallback.
    std::sort(configured.begin(), configured.end(), [](const Mount& a, const Mount& b) {
        if (a.prefix.size() != b.prefix.size()) return a.prefix.size() > b.prefix.size();
        return a.prefix < b.prefix;
    });

    {
        std::lock_guard<std::mutex> lock(mutex_);
        CloseAllLocked();
        mounts_ = std::move(configured);
        nextHandle_ = 100;
    }
    error.clear();
    return true;
}

bool GuestFileSystem::SetMountRoot(const std::filesystem::path& root, std::string& error) {
    return ConfigureMounts({{"/", root, false}}, error);
}

std::vector<GuestMountSpec> GuestFileSystem::Mounts() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<GuestMountSpec> result;
    result.reserve(mounts_.size());
    for (const auto& mount : mounts_) {
        result.push_back({mount.prefix, mount.root, mount.readOnly});
    }
    return result;
}

std::filesystem::path GuestFileSystem::MountRoot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& mount : mounts_) {
        if (mount.prefix == "/") return mount.root;
    }
    return mounts_.empty() ? std::filesystem::path{} : mounts_.front().root;
}

bool GuestFileSystem::HasMount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return !mounts_.empty();
}

void GuestFileSystem::CloseAllLocked() {
    for (const auto& [handle, descriptor] : handles_) {
        (void)handle;
#ifdef _WIN32
        CloseHandle(reinterpret_cast<HANDLE>(descriptor));
#else
        close(static_cast<int>(descriptor));
#endif
    }
    handles_.clear();
    handlePaths_.clear();
}

void GuestFileSystem::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    CloseAllLocked();
    nextHandle_ = 100;
    ioCounters_ = {};
    mounts_.clear();
}

void GuestFileSystem::ResetRunState() {
    std::lock_guard<std::mutex> lock(mutex_);
    CloseAllLocked();
    nextHandle_ = 100;
    ioCounters_ = {};
}

void GuestFileSystem::CloseHandles() {
    std::lock_guard<std::mutex> lock(mutex_);
    CloseAllLocked();
}

bool GuestFileSystem::Resolve(const std::string& guestPath,
                              std::filesystem::path& resolved,
                              Mount& mount, int& error) const {
    std::vector<Mount> mounts;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        mounts = mounts_;
    }
    if (mounts.empty()) {
        error = ENOENT;
        return false;
    }

    std::string normalized;
    if (!NormalizeGuestPath(guestPath, normalized, error)) return false;

    const Mount* selected = nullptr;
    for (const auto& candidate : mounts) {
        if (candidate.prefix == "/") {
            selected = &candidate;
            break;
        }
        if (normalized == candidate.prefix ||
            (normalized.size() > candidate.prefix.size() &&
             normalized.compare(0, candidate.prefix.size(), candidate.prefix) == 0 &&
             normalized[candidate.prefix.size()] == '/')) {
            selected = &candidate;
            break;
        }
    }
    if (!selected) {
        error = ENOENT;
        return false;
    }

    std::string relativeText;
    if (selected->prefix != "/") {
        if (normalized.size() > selected->prefix.size()) {
            relativeText = normalized.substr(selected->prefix.size() + 1);
        }
    } else if (normalized.size() > 1) {
        relativeText = normalized.substr(1);
    }

    const std::filesystem::path candidate =
        relativeText.empty() ? selected->root : selected->root / std::filesystem::path(relativeText);
    if (!RejectReparseComponents(selected->root, candidate, error)) return false;

    std::error_code ec;
    const auto canonical = std::filesystem::weakly_canonical(candidate, ec);
    if (ec || !PathWithinRoot(selected->root, canonical)) {
        error = EACCES;
        return false;
    }
    resolved = canonical;
    mount = *selected;
    error = 0;
    return true;
}

intptr_t GuestFileSystem::HostHandle(int32_t handle, int& error) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = handles_.find(handle);
    if (it == handles_.end()) {
        error = EBADF;
        return -1;
    }
    return it->second;
}

int32_t GuestFileSystem::Open(const std::string& guestPath, uint32_t flags,
                              uint32_t mode, int& error) {
#ifdef _WIN32
    (void)mode; // Win32 creation uses the process default ACLs.
#endif
    std::filesystem::path path;
    Mount mount;
    if (!Resolve(guestPath, path, mount, error)) return -1;
    const uint32_t access = flags & 0x3;
    if (access == 3) {
        error = EINVAL;
        return -1;
    }
    if (mount.readOnly && IsReadonlyWrite(flags, access)) {
        error = EACCES;
        return -1;
    }

    intptr_t opened = -1;
#ifdef _WIN32
    DWORD creation = OPEN_EXISTING;
    if ((flags & kGuestOCreate) && (flags & kGuestOTruncate)) creation = CREATE_ALWAYS;
    else if (flags & kGuestOCreate) creation = OPEN_ALWAYS;
    else if (flags & kGuestOTruncate) creation = TRUNCATE_EXISTING;

    const HANDLE file = CreateFileW(path.wstring().c_str(),
        MapDesiredAccess(access, (flags & kGuestOAppend) != 0),
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, creation,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = LastErrorToErrno(GetLastError());
        return -1;
    }
    if (!VerifyHandleContained(file, mount.root, error)) {
        CloseHandle(file);
        return -1;
    }
    opened = reinterpret_cast<intptr_t>(file);
#else
    int hostFlags = O_CLOEXEC;
    if (access == kGuestOReadOnly) hostFlags |= O_RDONLY;
    if (access == kGuestOWriteOnly) hostFlags |= O_WRONLY;
    if (access == kGuestOReadWrite) hostFlags |= O_RDWR;
    if (flags & kGuestOCreate) hostFlags |= O_CREAT;
    if (flags & kGuestOTruncate) hostFlags |= O_TRUNC;
    if (flags & kGuestOAppend) hostFlags |= O_APPEND;
#ifdef O_NOFOLLOW
    hostFlags |= O_NOFOLLOW;
#endif
    const int descriptor = ::open(path.c_str(), hostFlags, mode ? mode : 0644);
    if (descriptor < 0) {
        error = errno;
        return -1;
    }
    opened = descriptor;
#endif

    std::lock_guard<std::mutex> lock(mutex_);
    const int32_t handle = nextHandle_++;
    if (handle <= 0) {
#ifdef _WIN32
        CloseHandle(reinterpret_cast<HANDLE>(opened));
#else
        close(static_cast<int>(opened));
#endif
        error = EMFILE;
        return -1;
    }
    handles_.emplace(handle, opened);
    handlePaths_[handle] = guestPath;
    ++ioCounters_.opens;
    ioCounters_.lastOpenPath = guestPath;
    error = 0;
    return handle;
}

int GuestFileSystem::Close(int32_t handle, int& error) {
    intptr_t descriptor = -1;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = handles_.find(handle);
        if (it == handles_.end()) {
            error = EBADF;
            return -1;
        }
        descriptor = it->second;
        handles_.erase(it);
        handlePaths_.erase(handle);
    }
#ifdef _WIN32
    if (!CloseHandle(reinterpret_cast<HANDLE>(descriptor))) {
        error = LastErrorToErrno(GetLastError());
        return -1;
    }
#else
    if (close(static_cast<int>(descriptor)) != 0) {
        error = errno;
        return -1;
    }
#endif
    error = 0;
    return 0;
}

int64_t GuestFileSystem::Read(int32_t handle, void* buffer, size_t count, int& error) {
    if (!buffer && count != 0) {
        error = EINVAL;
        return -1;
    }
    const intptr_t descriptor = HostHandle(handle, error);
    if (descriptor < 0) return -1;
    if (count == 0) {
        error = 0;
        return 0;
    }
    const DWORD request = static_cast<DWORD>(std::min<size_t>(count, 0x7FFFFFFF));
#ifdef _WIN32
    DWORD read = 0;
    if (!ReadFile(reinterpret_cast<HANDLE>(descriptor), buffer, request, &read, nullptr)) {
        const DWORD code = GetLastError();
        // Reading at end of file is a successful zero-byte read, not an error.
        if (code == ERROR_HANDLE_EOF) {
            RecordRead(handle, 0);
            error = 0;
            return 0;
        }
        error = LastErrorToErrno(code);
        return -1;
    }
    RecordRead(handle, static_cast<int64_t>(read));
    error = 0;
    return static_cast<int64_t>(read);
#else
    const ssize_t result = read(static_cast<int>(descriptor), buffer, request);
    if (result < 0) {
        error = errno;
        return -1;
    }
    RecordRead(handle, static_cast<int64_t>(result));
    error = 0;
    return result;
#endif
}

void GuestFileSystem::RecordRead(int32_t handle, int64_t bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++ioCounters_.reads;
    if (bytes > 0) ioCounters_.bytesRead += static_cast<uint64_t>(bytes);
    const auto path = handlePaths_.find(handle);
    if (path != handlePaths_.end()) ioCounters_.lastReadPath = path->second;
}

int64_t GuestFileSystem::Write(int32_t handle, const void* buffer, size_t count, int& error) {
    if (!buffer && count != 0) {
        error = EINVAL;
        return -1;
    }
    const intptr_t descriptor = HostHandle(handle, error);
    if (descriptor < 0) return -1;
    if (count == 0) {
        error = 0;
        return 0;
    }
    const DWORD request = static_cast<DWORD>(std::min<size_t>(count, 0x7FFFFFFF));
#ifdef _WIN32
    DWORD written = 0;
    if (!WriteFile(reinterpret_cast<HANDLE>(descriptor), buffer, request, &written, nullptr)) {
        error = LastErrorToErrno(GetLastError());
        return -1;
    }
    error = 0;
    return static_cast<int64_t>(written);
#else
    const ssize_t result = write(static_cast<int>(descriptor), buffer, request);
    if (result < 0) {
        error = errno;
        return -1;
    }
    error = 0;
    return result;
#endif
}

int64_t GuestFileSystem::Seek(int32_t handle, int64_t offset, int whence, int& error) {
    const intptr_t descriptor = HostHandle(handle, error);
    if (descriptor < 0) return -1;
    if (whence != 0 && whence != 1 && whence != 2) {
        error = EINVAL;
        return -1;
    }
#ifdef _WIN32
    DWORD method = whence == 0 ? FILE_BEGIN : (whence == 1 ? FILE_CURRENT : FILE_END);
    LARGE_INTEGER distance{};
    distance.QuadPart = offset;
    LARGE_INTEGER position{};
    if (!SetFilePointerEx(reinterpret_cast<HANDLE>(descriptor), distance, &position, method)) {
        error = LastErrorToErrno(GetLastError());
        return -1;
    }
    error = 0;
    return position.QuadPart;
#else
    const int method = whence == 0 ? SEEK_SET : (whence == 1 ? SEEK_CUR : SEEK_END);
    const off_t result = lseek(static_cast<int>(descriptor), offset, method);
    if (result < 0) {
        error = errno;
        return -1;
    }
    error = 0;
    return static_cast<int64_t>(result);
#endif
}

bool GuestFileSystem::Stat(const std::string& guestPath, GuestStat& out, int& error) const {
    std::filesystem::path path;
    Mount mount;
    if (!Resolve(guestPath, path, mount, error)) return false;
#ifdef _WIN32
    const HANDLE file = CreateFileW(path.wstring().c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = LastErrorToErrno(GetLastError());
        return false;
    }
    if (!VerifyHandleContained(file, mount.root, error)) {
        CloseHandle(file);
        return false;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    const BOOL ok = GetFileInformationByHandle(file, &info);
    const DWORD code = ok ? ERROR_SUCCESS : GetLastError();
    CloseHandle(file);
    if (!ok) {
        error = LastErrorToErrno(code);
        return false;
    }
    FillGuestStat(info, out);
#else
    struct stat host {};
    if (::lstat(path.c_str(), &host) != 0) {
        error = errno;
        return false;
    }
    if (S_ISLNK(host.st_mode)) {
        error = EACCES;
        return false;
    }
    FillGuestStat(host, out);
#endif
    error = 0;
    return true;
}

bool GuestFileSystem::Fstat(int32_t handle, GuestStat& out, int& error) const {
    const intptr_t descriptor = HostHandle(handle, error);
    if (descriptor < 0) return false;
#ifdef _WIN32
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(reinterpret_cast<HANDLE>(descriptor), &info)) {
        error = LastErrorToErrno(GetLastError());
        return false;
    }
    FillGuestStat(info, out);
#else
    struct stat host {};
    if (fstat(static_cast<int>(descriptor), &host) != 0) {
        error = errno;
        return false;
    }
    FillGuestStat(host, out);
#endif
    error = 0;
    return true;
}

bool GuestFileSystem::Mkdir(const std::string& guestPath, bool& created, int& error) {
    std::filesystem::path path;
    Mount mount;
    created = false;
    if (!Resolve(guestPath, path, mount, error)) return false;
    if (mount.readOnly) {
        error = EACCES;
        return false;
    }
    if (path == mount.root) {
        error = EEXIST;
        return false;
    }
#ifdef _WIN32
    if (!CreateDirectoryW(path.wstring().c_str(), nullptr)) {
        error = LastErrorToErrno(GetLastError());
        return false;
    }
    const HANDLE directory = CreateFileW(path.wstring().c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (directory == INVALID_HANDLE_VALUE || !VerifyHandleContained(directory, mount.root, error)) {
        if (directory != INVALID_HANDLE_VALUE) CloseHandle(directory);
        if (error == 0) error = EACCES;
        return false;
    }
    CloseHandle(directory);
#else
    if (mkdir(path.c_str(), 0755) != 0) {
        error = errno;
        return false;
    }
#endif
    created = true;
    error = 0;
    return true;
}

bool GuestFileSystem::Rmdir(const std::string& guestPath, int& error) {
    std::filesystem::path path;
    Mount mount;
    if (!Resolve(guestPath, path, mount, error)) return false;
    if (mount.readOnly) {
        error = EACCES;
        return false;
    }
    if (path == mount.root) {
        error = EBUSY;
        return false;
    }
#ifdef _WIN32
    if (!RemoveDirectoryW(path.wstring().c_str())) {
        error = LastErrorToErrno(GetLastError());
        return false;
    }
#else
    if (::rmdir(path.c_str()) != 0) {
        error = errno;
        return false;
    }
#endif
    error = 0;
    return true;
}

bool GuestFileSystem::Unlink(const std::string& guestPath, int& error) {
    std::filesystem::path path;
    Mount mount;
    if (!Resolve(guestPath, path, mount, error)) return false;
    if (mount.readOnly) {
        error = EACCES;
        return false;
    }
#ifdef _WIN32
    if (!DeleteFileW(path.wstring().c_str())) {
        error = LastErrorToErrno(GetLastError());
        return false;
    }
#else
    if (unlink(path.c_str()) != 0) {
        error = errno;
        return false;
    }
#endif
    error = 0;
    return true;
}

bool GuestFileSystem::Rename(const std::string& from, const std::string& to, int& error) {
    std::filesystem::path source;
    std::filesystem::path target;
    Mount sourceMount;
    Mount targetMount;
    if (!Resolve(from, source, sourceMount, error) ||
        !Resolve(to, target, targetMount, error)) return false;
    if (sourceMount.readOnly || targetMount.readOnly) {
        error = EACCES;
        return false;
    }
    if (sourceMount.prefix != targetMount.prefix) {
        error = EXDEV;
        return false;
    }
#ifdef _WIN32
    if (!MoveFileExW(source.wstring().c_str(), target.wstring().c_str(),
                     MOVEFILE_REPLACE_EXISTING)) {
        error = LastErrorToErrno(GetLastError());
        return false;
    }
#else
    if (::rename(source.c_str(), target.c_str()) != 0) {
        error = errno;
        return false;
    }
#endif
    error = 0;
    return true;
}

bool GuestFileSystem::Access(const std::string& guestPath, int mode, int& error) const {
    std::filesystem::path path;
    Mount mount;
    if (!Resolve(guestPath, path, mount, error)) return false;
    // FreeBSD access(2) mode bits: R_OK=4, W_OK=2, X_OK=1.
    if (mode < 0 || (mode & ~7) != 0) {
        error = EINVAL;
        return false;
    }
    if ((mode & 2) && mount.readOnly) {
        error = EACCES;
        return false;
    }
#ifdef _WIN32
    const DWORD attributes = GetFileAttributesW(path.wstring().c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        error = LastErrorToErrno(GetLastError());
        return false;
    }
    if ((mode & 2) && (attributes & FILE_ATTRIBUTE_READONLY)) {
        error = EACCES;
        return false;
    }
#else
    if (access(path.c_str(), mode) != 0) {
        error = errno;
        return false;
    }
#endif
    error = 0;
    return true;
}

size_t GuestFileSystem::OpenHandleCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return handles_.size();
}

GuestFileSystem::IoStatistics GuestFileSystem::IoSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    IoStatistics stats;
    stats.opens = ioCounters_.opens;
    stats.reads = ioCounters_.reads;
    stats.bytesRead = ioCounters_.bytesRead;
    stats.openHandles = handles_.size();
    stats.lastOpenPath = ioCounters_.lastOpenPath;
    stats.lastReadPath = ioCounters_.lastReadPath;
    return stats;
}

} // namespace Layra::Libs::Kernel
