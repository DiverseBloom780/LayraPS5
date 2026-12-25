// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <stdexcept>
#include <atomic>
#include <memory>
#include <functional>
#include "cpu_register.h"
#include "generation.h"
#include "orbis_result.h"
#include "../core/memory/virtual_memory.h"

namespace Layra::HLE {

/// Full x86-64 CPU context for HLE dispatch.
/// Holds all general-purpose registers, XMM/YMM vector registers,
/// segment bases, and FPU state. Provides typed memory read/write helpers.
/// Ported from SharpEmu.HLE.CpuContext (346 lines).
class CpuContext {
public:
    CpuContext(Core::Memory::IVirtualMemory& memory, Generation gen,
               std::shared_ptr<std::atomic_bool> cancellationToken = {},
               std::shared_ptr<std::atomic_bool> shutdownToken = {})
        : memory_(memory), generation_(gen), cancellationToken_(std::move(cancellationToken)),
          shutdownToken_(std::move(shutdownToken)) {
        std::memset(gpr_, 0, sizeof(gpr_));
        std::memset(xmm_, 0, sizeof(xmm_));
        std::memset(ymmUpper_, 0, sizeof(ymmUpper_));
    }

    // --- Register access ---

    Core::Memory::IVirtualMemory& Memory() { return memory_; }
    const Core::Memory::IVirtualMemory& Memory() const { return memory_; }
    Generation TargetGeneration() const { return generation_; }
    bool IsCancellationRequested() const noexcept {
        return (cancellationToken_ &&
                cancellationToken_->load(std::memory_order_acquire)) ||
               (shutdownToken_ &&
                shutdownToken_->load(std::memory_order_acquire));
    }

    uint64_t GetReg(CpuRegister reg) const { return gpr_[static_cast<int>(reg)]; }
    void SetReg(CpuRegister reg, uint64_t value) {
        gpr_[static_cast<int>(reg)] = value;
        if (reg == CpuRegister::Rax) raxWritten_ = true;
    }

    // Operator[] style access
    uint64_t operator[](CpuRegister reg) const { return GetReg(reg); }

    uint64_t rip = 0;
    uint64_t rflags = 0;
    uint64_t fsBase = 0;
    uint64_t gsBase = 0;
    // Runtime-owned identity; zero means the dispatch was not associated with
    // a persistent guest thread. Backends must not substitute a host thread ID.
    uint64_t guestThreadId = 0;
    // Diagnostic-only instruction count and thread handle before the current
    // HLE dispatch. They are zero outside recompiler-driven diagnostics and
    // never used by handlers.
    uint64_t diagnosticInstructionCount = 0;
    uint64_t diagnosticThreadId = 0;
    // Installed only for a dispatch with a logical guest TLS context. This is
    // emulator-internal and does not describe a guest TCB/DTV layout.
    std::function<uint64_t(uint32_t, uint64_t)> tlsAddressResolver;
    uint16_t fpuControlWord = 0x037F;
    uint16_t fpuStatusWord = 0;
    uint16_t fpuTagWord = 0xFFFF;
    uint8_t fpuTop = 0;
    // x87 register stack stored as host doubles; 80-bit precision is
    // approximated in the recompiler.
    double fpuStack[8]{};
    uint32_t mxcsr = 0x1F80;
    // Guest XCR0, limited to the implemented x87/SSE/AVX components.
    uint64_t xcr0 = 0x7;

    void ClearRaxWriteFlag() { raxWritten_ = false; }
    bool WasRaxWritten() const { return raxWritten_; }

    // Fatal HLE requests (for example sceKernelDebugRaiseException) stop the
    // current guest entry without returning through the guest call frame.
    void RequestEntryExit(int32_t code) noexcept {
        entryExitRequested_ = true;
        entryExitCode_ = code;
    }
    bool WasEntryExitRequested() const noexcept { return entryExitRequested_; }
    int32_t EntryExitCode() const noexcept { return entryExitCode_; }
    void ClearEntryExitRequest() noexcept {
        entryExitRequested_ = false;
        entryExitCode_ = 0;
    }

    // --- XMM registers (128-bit: low + high 64-bit halves) ---

    void GetXmmRegister(int index, uint64_t& low, uint64_t& high) const {
        if (static_cast<unsigned>(index) >= 16)
            throw std::out_of_range("XMM register index out of range");
        int offset = index * 2;
        low  = xmm_[offset];
        high = xmm_[offset + 1];
    }

    void SetXmmRegister(int index, uint64_t low, uint64_t high) {
        if (static_cast<unsigned>(index) >= 16)
            throw std::out_of_range("XMM register index out of range");
        int offset = index * 2;
        xmm_[offset]     = low;
        xmm_[offset + 1] = high;
    }

    // --- YMM upper halves (bits 128-255) ---

    void GetYmmUpper(int index, uint64_t& low, uint64_t& high) const {
        if (static_cast<unsigned>(index) >= 16)
            throw std::out_of_range("YMM register index out of range");
        int offset = index * 2;
        low  = ymmUpper_[offset];
        high = ymmUpper_[offset + 1];
    }

    void SetYmmUpper(int index, uint64_t low, uint64_t high) {
        if (static_cast<unsigned>(index) >= 16)
            throw std::out_of_range("YMM register index out of range");
        int offset = index * 2;
        ymmUpper_[offset]     = low;
        ymmUpper_[offset + 1] = high;
    }

    void ClearYmmUpper(int index) { SetYmmUpper(index, 0, 0); }

    void ClearAllYmmUpper() { std::memset(ymmUpper_, 0, sizeof(ymmUpper_)); }

    // --- Memory read helpers ---

    bool TryReadByte(uint64_t address, uint8_t& value) const {
        return memory_.TryRead(address, &value, 1);
    }

    bool TryReadUInt16(uint64_t address, uint16_t& value) const {
        uint8_t buf[2];
        if (!memory_.TryRead(address, buf, 2)) { value = 0; return false; }
        std::memcpy(&value, buf, 2); // Little-endian on x86
        return true;
    }

    bool TryReadInt32(uint64_t address, int32_t& value) const {
        uint8_t buf[4];
        if (!memory_.TryRead(address, buf, 4)) { value = 0; return false; }
        std::memcpy(&value, buf, 4);
        return true;
    }

    bool TryReadUInt32(uint64_t address, uint32_t& value) const {
        uint8_t buf[4];
        if (!memory_.TryRead(address, buf, 4)) { value = 0; return false; }
        std::memcpy(&value, buf, 4);
        return true;
    }

    bool TryReadUInt64(uint64_t address, uint64_t& value) const {
        uint8_t buf[8];
        if (!memory_.TryRead(address, buf, 8)) { value = 0; return false; }
        std::memcpy(&value, buf, 8);
        return true;
    }

    // --- Memory write helpers ---

    bool TryWriteUInt16(uint64_t address, uint16_t value) {
        uint8_t buf[2];
        std::memcpy(buf, &value, 2);
        return memory_.TryWrite(address, buf, 2);
    }

    bool TryWriteInt32(uint64_t address, int32_t value) {
        uint8_t buf[4];
        std::memcpy(buf, &value, 4);
        return memory_.TryWrite(address, buf, 4);
    }

    bool TryWriteUInt32(uint64_t address, uint32_t value) {
        uint8_t buf[4];
        std::memcpy(buf, &value, 4);
        return memory_.TryWrite(address, buf, 4);
    }

    bool TryWriteInt64(uint64_t address, int64_t value) {
        uint8_t buf[8];
        std::memcpy(buf, &value, 8);
        return memory_.TryWrite(address, buf, 8);
    }

    bool TryWriteUInt64(uint64_t address, uint64_t value) {
        uint8_t buf[8];
        std::memcpy(buf, &value, 8);
        return memory_.TryWrite(address, buf, 8);
    }

    // --- Null-terminated string read ---

    bool TryReadNullTerminatedUtf8(uint64_t address, int capacity, std::string& value) const {
        value.clear();
        if (address == 0 || capacity <= 0) return false;

        constexpr int kReadChunk = 128;
        std::vector<uint8_t> buffer(static_cast<size_t>(capacity));
        int length = 0;

        while (length < capacity) {
            int chunk = std::min(kReadChunk, capacity - length);
            if (memory_.TryRead(address + static_cast<uint64_t>(length),
                                buffer.data() + length, static_cast<size_t>(chunk))) {
                // Check for null terminator in this chunk.
                for (int i = 0; i < chunk; i++) {
                    if (buffer[static_cast<size_t>(length + i)] == 0) {
                        value.assign(reinterpret_cast<const char*>(buffer.data()),
                                     static_cast<size_t>(length + i));
                        return true;
                    }
                }
                length += chunk;
            } else {
                // Fall back to per-byte reads.
                for (int i = 0; i < chunk; i++) {
                    uint8_t byte;
                    if (!memory_.TryRead(address + static_cast<uint64_t>(length + i), &byte, 1)) {
                        return false;
                    }
                    buffer[static_cast<size_t>(length + i)] = byte;
                    if (byte == 0) {
                        value.assign(reinterpret_cast<const char*>(buffer.data()),
                                     static_cast<size_t>(length + i));
                        return true;
                    }
                }
                length += chunk;
            }
        }

        value.assign(reinterpret_cast<const char*>(buffer.data()), static_cast<size_t>(capacity));
        return true;
    }

    // --- Stack operations ---

    bool PushUInt64(uint64_t value) {
        uint64_t rsp = GetReg(CpuRegister::Rsp);
        rsp -= 8;
        SetReg(CpuRegister::Rsp, rsp);
        return TryWriteUInt64(rsp, value);
    }

    bool PopUInt64(uint64_t& value) {
        uint64_t rsp = GetReg(CpuRegister::Rsp);
        if (!TryReadUInt64(rsp, value)) return false;
        SetReg(CpuRegister::Rsp, rsp + 8);
        return true;
    }

    // --- Return value ---

    int SetReturn(int result) {
        SetReg(CpuRegister::Rax, static_cast<uint64_t>(static_cast<int64_t>(result)));
        return result;
    }

    int SetReturn(OrbisGen2Result result) {
        SetReg(CpuRegister::Rax, static_cast<uint64_t>(static_cast<int32_t>(result)));
        return static_cast<int>(result);
    }

private:
    Core::Memory::IVirtualMemory& memory_;
    Generation generation_;
    std::shared_ptr<std::atomic_bool> cancellationToken_;
    std::shared_ptr<std::atomic_bool> shutdownToken_;
    uint64_t gpr_[kCpuRegisterCount]{};
    uint64_t xmm_[32]{};        // 16 registers × (low, high)
    uint64_t ymmUpper_[32]{};   // 16 registers × (low, high)
    bool raxWritten_ = false;
    bool entryExitRequested_ = false;
    int32_t entryExitCode_ = 0;
};

} // namespace Layra::HLE
