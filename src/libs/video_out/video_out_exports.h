// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// libSceVideoOut HLE. This is an independent implementation written for
// LayraPS5. The guest ABI facts it relies on (NID identifiers, argument
// registers, buffer-attribute field offsets, status-structure offsets and
// error codes) were cross-checked against the local SharpEmu reference
// snapshot under "reference code for LayraPS5". No SharpEmu implementation
// code was copied; the structure, names and control flow here are Layra's.

#pragma once

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "../../hle/module_manager.h"
#include "../../hle/cpu_context.h"

namespace Layra::Libs::VideoOut {

/// One presented guest frame, converted from the guest buffer stride into
/// tightly packed 32-bit pixels. Immutable once published.
struct FrameSnapshot {
    uint32_t width = 0;
    uint32_t height = 0;
    /// True when the guest pixel format is 0x80000000 (B,G,R,A bytes);
    /// false when it is 0x80002200 (R,G,B,A bytes).
    bool sourceIsBgra = true;
    std::vector<uint8_t> pixels;
    uint64_t flipCount = 0;
    int64_t flipArg = 0;
};

/// Process-wide VideoOut service shared by the HLE handlers and the frontend.
/// The frontend only ever reads published snapshots, never guest memory.
class VideoOutService {
public:
    static constexpr int32_t kMaxBufferSlots = 16;
    static constexpr int32_t kMaxBufferGroups = 4;

    static VideoOutService& Instance();

    /// Latest published frame, or null before the first successful flip. The
    /// pointer is immutable and stays valid until a newer frame is published.
    std::shared_ptr<const FrameSnapshot> LatestFrame() const;

    /// Drops every port, buffer and published frame. Used before a new guest
    /// starts so a stale frame cannot be mistaken for the current title.
    void Reset();

    /// Waits for a published frame whose flipCount is at least `minFlipCount`.
    /// Returns false on timeout; never blocks the frontend's non-waiting path.
    bool WaitForFrame(uint64_t minFlipCount, std::chrono::milliseconds timeout) const;

    struct Diagnostics {
        uint64_t openPorts = 0;
        uint64_t registeredBuffers = 0;
        uint64_t flips = 0;
        uint64_t rejectedCalls = 0;
    };
    Diagnostics GetDiagnostics() const;

    /// Guest buffer attribute in Layra's canonical 32-bit pixel format.
    struct GuestBuffer {
        uint64_t address = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t pitchInPixels = 0;
        uint32_t pixelFormat = 0;
        uint32_t tilingMode = 0;
    };

    int32_t Open(uint32_t userId, int32_t busType, int32_t index);
    void Close(int32_t handle);
    int32_t SetFlipRate(int32_t handle, int32_t rate);
    /// Registers `addresses` starting at `startIndex` into an existing or free
    /// group. `requestedGroup` is -1 to pick the first free group. Returns 0 on
    /// success (the guest-visible contract) or a guest error code.
    int32_t RegisterBuffers(int32_t handle, int32_t startIndex,
                            const std::vector<uint64_t>& addresses,
                            const GuestBuffer& attribute, HLE::CpuContext& context,
                            int32_t requestedGroup = -1);
    int32_t UnregisterBuffers(int32_t handle, int32_t groupIndex);
    int32_t SubmitFlip(int32_t handle, int32_t bufferIndex, int32_t flipMode,
                       int64_t flipArg, HLE::CpuContext& context);
    int32_t GetFlipStatus(int32_t handle, HLE::CpuContext& context, uint64_t address);
    int32_t GetResolutionStatus(int32_t handle, HLE::CpuContext& context, uint64_t address);
    int32_t GetOutputStatus(int32_t handle, HLE::CpuContext& context, uint64_t address);

private:
    VideoOutService() = default;

    struct BufferGroup {
        std::map<int32_t, GuestBuffer> buffers;
    };

    struct Port {
        int32_t flipRate = 0; // Stored for SetFlipRate; timing is not modeled.
        std::array<std::optional<BufferGroup>, kMaxBufferGroups> groups;
        uint64_t flipCount = 0;
        int64_t lastFlipArg = -1; // Hardware reports -1 before the first flip.
        int32_t currentBuffer = -1;
        int32_t pendingFlips = 0;
    };

    Port* FindPortLocked(int32_t handle);
    const GuestBuffer* FindSlotLocked(const Port& port, int32_t bufferIndex) const;
    int32_t FindGroupForSlotLocked(const Port& port, int32_t bufferIndex) const;
    int32_t FindFreeGroupLocked(const Port& port) const;

    mutable std::mutex mutex_;
    mutable std::condition_variable frameChanged_;
    std::map<int32_t, Port> ports_;
    int32_t nextHandle_ = 1;
    std::shared_ptr<const FrameSnapshot> latestFrame_;
    Diagnostics diagnostics_;
};

/// HLE exports for libSceVideoOut. The handlers are public so focused tests can
/// exercise argument validation without manufacturing guest code for each case;
/// production dispatch still goes through ModuleManager.
class VideoOutExports {
public:
    static void RegisterExports(HLE::ModuleManager& manager);

    static int VideoOutOpen(HLE::CpuContext& ctx);
    static int VideoOutClose(HLE::CpuContext& ctx);
    static int VideoOutSetFlipRate(HLE::CpuContext& ctx);
    static int VideoOutRegisterBuffers(HLE::CpuContext& ctx);
    static int VideoOutRegisterBuffers2(HLE::CpuContext& ctx);
    static int VideoOutUnregisterBuffers(HLE::CpuContext& ctx);
    static int VideoOutSubmitFlip(HLE::CpuContext& ctx);
    static int VideoOutGetFlipStatus(HLE::CpuContext& ctx);
    static int VideoOutGetResolutionStatus(HLE::CpuContext& ctx);
    static int VideoOutGetOutputStatus(HLE::CpuContext& ctx);
};

} // namespace Layra::Libs::VideoOut
