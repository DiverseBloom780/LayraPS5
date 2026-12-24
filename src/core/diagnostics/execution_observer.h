// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace Layra::Core::Memory {
class IVirtualMemory;
}

namespace Layra::Core::Diagnostics {

class GuestAddressMap;

/// One checked guest memory access. Pointers are valid only for the duration
/// of the callback; an observer must copy anything it retains.
struct GuestMemoryObservation {
    uint64_t rip = 0;
    uint64_t address = 0;
    uint32_t bits = 0;
    bool write = false;
    const uint8_t* before = nullptr;
    const uint8_t* after = nullptr;
    size_t bytes = 0;
    bool beforeValid = false;
    uint64_t threadId = 0;
    const uint64_t* gpr = nullptr;
    uint64_t rsp = 0;
    uint64_t rbp = 0;
    /// 1-based index of the instruction performing the access inside its
    /// current block. Zero for HLE-originated writes outside guest execution.
    uint64_t instructionIndex = 0;
};

struct HleCallObservation {
    uint64_t callerRip = 0;
    std::string library;
    std::string name;
    std::string nid;
    uint64_t threadId = 0;
    uint64_t rax = 0;
    bool threw = false;
    uint64_t durationMicroseconds = 0;
};

enum class GuestThreadEventKind {
    Created,
    Running,
    Exited,
    Joined,
    Detached,
    Failed,
    Shutdown,
};

struct GuestThreadObservation {
    uint64_t handle = 0;
    std::string name;
    std::string state;
    uint64_t rip = 0;
    GuestThreadEventKind kind = GuestThreadEventKind::Running;
};

/// Read-only observer used by the headless diagnostic session. Every method is
/// called on the guest thread and must not throw or change guest state.
class IExecutionObserver {
public:
    virtual ~IExecutionObserver() = default;

    virtual void SetAddressMap(std::shared_ptr<const GuestAddressMap> map) noexcept = 0;
    virtual void SetMemory(Memory::IVirtualMemory* memory) noexcept = 0;
    virtual void OnBlock(uint64_t guestAddress, const uint64_t* instructionAddresses,
                         size_t instructionCount, uint64_t threadId) noexcept = 0;
    /// Post-instruction register snapshot for the bounded --trace-reg window.
    virtual void OnInstruction(uint64_t guestAddress, const uint64_t* gpr,
                               uint64_t rflags, const std::string& text,
                               uint64_t threadId) noexcept = 0;
    virtual void OnMemoryAccess(const GuestMemoryObservation& observation) noexcept = 0;
    virtual void OnHleCallBegin(uint64_t callerRip, const std::string& library,
                                const std::string& name, const std::string& nid,
                                uint64_t threadId) noexcept = 0;
    virtual void OnHleCallEnd(uint64_t rax, bool threw,
                              uint64_t durationMicroseconds) noexcept = 0;
    virtual void OnThreadEvent(const GuestThreadObservation& observation) noexcept = 0;
    virtual void OnUnresolvedRequiredImport(uint64_t stubAddress, const std::string& nid,
                                            uint64_t callerRip, uint64_t threadId) noexcept = 0;
};

} // namespace Layra::Core::Diagnostics
