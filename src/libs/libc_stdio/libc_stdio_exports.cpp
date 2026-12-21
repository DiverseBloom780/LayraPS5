// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "libc_stdio_exports.h"
#include "../../logging/log.h"
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <mutex>
#include <vector>

namespace Layra::Libs::LibcStdio {

using namespace HLE;

// Dinkumware ctype bitmasks matching Sony PS4/PS5 CRT layout in SharpEmu
constexpr uint16_t kCtypeXDigit        = 0x001; // '0'-'9', 'a'-'f', 'A'-'F'
constexpr uint16_t kCtypeUpper         = 0x002; // 'A'-'Z'
constexpr uint16_t kCtypeSpace         = 0x004; // ' '
constexpr uint16_t kCtypePunct         = 0x008; // punctuation
constexpr uint16_t kCtypeLower         = 0x010; // 'a'-'z'
constexpr uint16_t kCtypeDigit         = 0x020; // '0'-'9'
constexpr uint16_t kCtypeControlSpace  = 0x040; // \t, \n, \v, \f, \r
constexpr uint16_t kCtypeControl       = 0x080; // control
constexpr uint16_t kCtypeBlank         = 0x400; // ' ' and \t

constexpr int kCtypeTableLowerBound = -128;
constexpr int kCtypeTableUpperBound = 255;
constexpr int kCtypeTableEntryCount = kCtypeTableUpperBound - kCtypeTableLowerBound + 1; // 384 entries

static std::vector<uint16_t> s_ctypeTable;
static std::vector<int16_t> s_tolowerTable;
static std::vector<int16_t> s_toupperTable;
static std::once_flag s_ctypeInitOnce;

static void InitCtypeTables() {
    s_ctypeTable.resize(kCtypeTableEntryCount, 0);
    s_tolowerTable.resize(kCtypeTableEntryCount, 0);
    s_toupperTable.resize(kCtypeTableEntryCount, 0);

    for (int i = kCtypeTableLowerBound; i <= kCtypeTableUpperBound; i++) {
        int idx = i - kCtypeTableLowerBound;
        uint16_t mask = 0;

        if (i >= '0' && i <= '9') mask |= kCtypeDigit | kCtypeXDigit;
        if (i >= 'a' && i <= 'z') mask |= kCtypeLower | ((i <= 'f') ? kCtypeXDigit : 0);
        if (i >= 'A' && i <= 'Z') mask |= kCtypeUpper | ((i <= 'F') ? kCtypeXDigit : 0);
        if (i == ' ') mask |= kCtypeSpace | kCtypeBlank;
        if (i == '\t') mask |= kCtypeControlSpace | kCtypeBlank;
        if (i == '\n' || i == '\r' || i == '\f' || i == '\v') mask |= kCtypeControlSpace;
        if ((i >= 0 && i < 32) || i == 127) mask |= kCtypeControl;
        if ((i >= 33 && i <= 47) || (i >= 58 && i <= 64) || (i >= 91 && i <= 96) || (i >= 123 && i <= 126)) mask |= kCtypePunct;

        s_ctypeTable[idx] = mask;
        s_tolowerTable[idx] = (i >= 'A' && i <= 'Z') ? static_cast<int16_t>(i + 32) : static_cast<int16_t>(i);
        s_toupperTable[idx] = (i >= 'a' && i <= 'z') ? static_cast<int16_t>(i - 32) : static_cast<int16_t>(i);
    }
}

static std::mutex s_fileMutex;
static std::unordered_map<uint64_t, FILE*> s_openFiles;
static uint64_t s_nextFileHandle = 0x1000;

#define REG_EXP(nid, name, lib, gen, func) manager.RegisterExport({nid, name, lib, gen, func})

void LibcStdioExports::RegisterExports(ModuleManager& manager) {
    (void)manager;
    LOG_WARNING("LIBC_STDIO", "Exports withheld: NIDs, guest ABI, or backend behavior are not verified.");
}

int LibcStdioExports::Fopen(CpuContext& ctx) {
    uint64_t pathAddr = ctx[CpuRegister::Rdi];
    uint64_t modeAddr = ctx[CpuRegister::Rsi];

    std::string path, mode;
    if (!ctx.TryReadNullTerminatedUtf8(pathAddr, 4096, path) ||
        !ctx.TryReadNullTerminatedUtf8(modeAddr, 16, mode)) {
        ctx.SetReg(CpuRegister::Rax, 0);
        return static_cast<int>(OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }

    FILE* file = nullptr;
#ifdef _MSC_VER
    fopen_s(&file, path.c_str(), mode.c_str());
#else
    file = fopen(path.c_str(), mode.c_str());
#endif

    if (!file) {
        ctx.SetReg(CpuRegister::Rax, 0);
        return 0;
    }

    std::lock_guard<std::mutex> lock(s_fileMutex);
    uint64_t handle = s_nextFileHandle++;
    s_openFiles[handle] = file;

    ctx.SetReg(CpuRegister::Rax, handle);
    return 0;
}

int LibcStdioExports::Fclose(CpuContext& ctx) {
    uint64_t handle = ctx[CpuRegister::Rdi];
    std::lock_guard<std::mutex> lock(s_fileMutex);
    auto it = s_openFiles.find(handle);
    if (it != s_openFiles.end()) {
        fclose(it->second);
        s_openFiles.erase(it);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

int LibcStdioExports::Fread(CpuContext& ctx) {
    uint64_t ptr = ctx[CpuRegister::Rdi];
    uint64_t size = ctx[CpuRegister::Rsi];
    uint64_t count = ctx[CpuRegister::Rdx];
    uint64_t handle = ctx[CpuRegister::Rcx];

    size_t totalBytes = static_cast<size_t>(size * count);
    if (totalBytes == 0) {
        ctx.SetReg(CpuRegister::Rax, 0);
        return 0;
    }

    std::lock_guard<std::mutex> lock(s_fileMutex);
    auto it = s_openFiles.find(handle);
    if (it == s_openFiles.end()) {
        ctx.SetReg(CpuRegister::Rax, 0);
        return 0;
    }

    std::vector<uint8_t> buffer(totalBytes);
    size_t readItems = fread(buffer.data(), static_cast<size_t>(size), static_cast<size_t>(count), it->second);
    ctx.Memory().TryWrite(ptr, buffer.data(), readItems * static_cast<size_t>(size));

    ctx.SetReg(CpuRegister::Rax, readItems);
    return 0;
}

int LibcStdioExports::Fwrite(CpuContext& ctx) {
    uint64_t ptr = ctx[CpuRegister::Rdi];
    uint64_t size = ctx[CpuRegister::Rsi];
    uint64_t count = ctx[CpuRegister::Rdx];
    uint64_t handle = ctx[CpuRegister::Rcx];

    size_t totalBytes = static_cast<size_t>(size * count);
    if (totalBytes == 0) {
        ctx.SetReg(CpuRegister::Rax, 0);
        return 0;
    }

    std::lock_guard<std::mutex> lock(s_fileMutex);
    auto it = s_openFiles.find(handle);
    if (it == s_openFiles.end()) {
        ctx.SetReg(CpuRegister::Rax, 0);
        return 0;
    }

    std::vector<uint8_t> buffer(totalBytes);
    if (ctx.Memory().TryRead(ptr, buffer.data(), totalBytes)) {
        size_t writtenItems = fwrite(buffer.data(), static_cast<size_t>(size), static_cast<size_t>(count), it->second);
        ctx.SetReg(CpuRegister::Rax, writtenItems);
    } else {
        ctx.SetReg(CpuRegister::Rax, 0);
    }

    return 0;
}

int LibcStdioExports::Fseek(CpuContext& ctx) {
    uint64_t handle = ctx[CpuRegister::Rdi];
    int64_t offset = static_cast<int64_t>(ctx[CpuRegister::Rsi]);
    int origin = static_cast<int>(ctx[CpuRegister::Rdx]);

    std::lock_guard<std::mutex> lock(s_fileMutex);
    auto it = s_openFiles.find(handle);
    if (it != s_openFiles.end()) {
        int res = fseek(it->second, static_cast<long>(offset), origin);
        ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(res));
    } else {
        ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(-1));
    }

    return 0;
}

int LibcStdioExports::Ftell(CpuContext& ctx) {
    uint64_t handle = ctx[CpuRegister::Rdi];

    std::lock_guard<std::mutex> lock(s_fileMutex);
    auto it = s_openFiles.find(handle);
    if (it != s_openFiles.end()) {
        long pos = ftell(it->second);
        ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(pos));
    } else {
        ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(-1));
    }

    return 0;
}

int LibcStdioExports::Fflush(CpuContext& ctx) {
    uint64_t handle = ctx[CpuRegister::Rdi];

    std::lock_guard<std::mutex> lock(s_fileMutex);
    auto it = s_openFiles.find(handle);
    if (it != s_openFiles.end()) {
        fflush(it->second);
    }

    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

int LibcStdioExports::Fgetc(CpuContext& ctx) {
    uint64_t handle = ctx[CpuRegister::Rdi];

    std::lock_guard<std::mutex> lock(s_fileMutex);
    auto it = s_openFiles.find(handle);
    if (it != s_openFiles.end()) {
        int ch = fgetc(it->second);
        ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(ch));
    } else {
        ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(EOF));
    }

    return 0;
}

int LibcStdioExports::Fputc(CpuContext& ctx) {
    int ch = static_cast<int>(ctx[CpuRegister::Rdi]);
    uint64_t handle = ctx[CpuRegister::Rsi];

    std::lock_guard<std::mutex> lock(s_fileMutex);
    auto it = s_openFiles.find(handle);
    if (it != s_openFiles.end()) {
        int res = fputc(ch, it->second);
        ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(res));
    } else {
        ctx.SetReg(CpuRegister::Rax, static_cast<uint64_t>(EOF));
    }

    return 0;
}

int LibcStdioExports::Puts(CpuContext& ctx) {
    uint64_t strAddr = ctx[CpuRegister::Rdi];
    std::string str;
    if (ctx.TryReadNullTerminatedUtf8(strAddr, 4096, str)) {
        LOG_INFO("GUEST_STDOUT", str);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

int LibcStdioExports::Printf(CpuContext& ctx) {
    uint64_t fmtAddr = ctx[CpuRegister::Rdi];
    std::string fmt;
    if (ctx.TryReadNullTerminatedUtf8(fmtAddr, 4096, fmt)) {
        LOG_INFO("GUEST_PRINTF", fmt);
    }
    ctx.SetReg(CpuRegister::Rax, 0);
    return 0;
}

int LibcStdioExports::Snprintf(CpuContext& ctx) {
    uint64_t strAddr = ctx[CpuRegister::Rdi];
    uint64_t size = ctx[CpuRegister::Rsi];
    uint64_t fmtAddr = ctx[CpuRegister::Rdx];

    std::string fmt;
    if (ctx.TryReadNullTerminatedUtf8(fmtAddr, 4096, fmt) && strAddr != 0 && size > 0) {
        ctx.Memory().TryWrite(strAddr, reinterpret_cast<const uint8_t*>(fmt.c_str()), 
                              std::min(static_cast<size_t>(size), fmt.size() + 1));
    }

    ctx.SetReg(CpuRegister::Rax, fmt.size());
    return static_cast<int>(fmt.size());
}

int LibcStdioExports::Getpctype(CpuContext& ctx) {
    std::call_once(s_ctypeInitOnce, InitCtypeTables);
    // Pointer to the index representing 0 (offset 128 elements in)
    const uint16_t* ptr = &s_ctypeTable[-kCtypeTableLowerBound];
    ctx.SetReg(CpuRegister::Rax, reinterpret_cast<uint64_t>(ptr));
    return 0;
}

int LibcStdioExports::Getptolower(CpuContext& ctx) {
    std::call_once(s_ctypeInitOnce, InitCtypeTables);
    const int16_t* ptr = &s_tolowerTable[-kCtypeTableLowerBound];
    ctx.SetReg(CpuRegister::Rax, reinterpret_cast<uint64_t>(ptr));
    return 0;
}

int LibcStdioExports::Getptoupper(CpuContext& ctx) {
    std::call_once(s_ctypeInitOnce, InitCtypeTables);
    const int16_t* ptr = &s_toupperTable[-kCtypeTableLowerBound];
    ctx.SetReg(CpuRegister::Rax, reinterpret_cast<uint64_t>(ptr));
    return 0;
}

} // namespace Layra::Libs::LibcStdio
