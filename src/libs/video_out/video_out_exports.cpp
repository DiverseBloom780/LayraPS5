// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Independent libSceVideoOut implementation. ABI facts (NIDs, registers,
// structure offsets, error codes) were cross-checked against the local
// SharpEmu reference snapshot; no implementation code was copied.

#include "video_out_exports.h"
#include "../../logging/log.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <string>

namespace Layra::Libs::VideoOut {
namespace {

// Verified against the local reference's libSceVideoOut error definitions.
constexpr int32_t kOk = 0;
constexpr int32_t kErrInvalidValue = static_cast<int32_t>(0x80290001);
constexpr int32_t kErrInvalidAddress = static_cast<int32_t>(0x80290002);
constexpr int32_t kErrBusy = static_cast<int32_t>(0x80290009);
constexpr int32_t kErrInvalidIndex = static_cast<int32_t>(0x8029000A);
constexpr int32_t kErrInvalidHandle = static_cast<int32_t>(0x8029000B);
// Measured on hardware for sceVideoOutRegisterBuffers2 over registered slots.
constexpr int32_t kErrSlotOccupied = static_cast<int32_t>(0x80290010);
constexpr int32_t kErrMemoryFault = static_cast<int32_t>(0x80020101);

// Buffer attribute pixel formats. Only the two 32-bit BGRA/RGBA encodings are
// modeled; tiled, 10-bit and HDR formats are rejected explicitly.
constexpr uint32_t kPixelFormatBgra8 = 0x80000000u;
constexpr uint32_t kPixelFormatRgba8 = 0x80002200u;
// The 64-bit attribute form used by sceVideoOutRegisterBuffers2.
constexpr uint64_t kPixelFormatBgra8Wide = 0x8000000000000000ULL;
constexpr uint64_t kPixelFormatRgba8Wide = 0x8000000022000000ULL;

constexpr uint32_t kMaxWidth = 3840;   // UHD
constexpr uint32_t kMaxHeight = 2160;
constexpr int32_t kMaxPorts = 4; // Matches the reference's MaxOpenPorts.

// Guest structure sizes. The Gen5 flip status is 0x80 bytes; the extra
// submitProcessTimeCounter follows the 0x40-byte Gen4-shaped prefix.
constexpr size_t kFlipStatusSize = 0x80;
constexpr size_t kResolutionStatusSize = 0x30;
constexpr size_t kOutputStatusSize = 0x30;
constexpr size_t kBufferAttributeSize = 0x20;
constexpr size_t kBufferAttribute2Size = 0x28;
constexpr size_t kBufferEntry2Size = 0x10;

struct BufferAttribute {
    uint32_t pixelFormat = 0;
    uint32_t tilingMode = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t pitchInPixels = 0;
};

void WriteI32(uint8_t* dest, int32_t value) { std::memcpy(dest, &value, sizeof(value)); }
void WriteU64(uint8_t* dest, uint64_t value) { std::memcpy(dest, &value, sizeof(value)); }
void WriteI64(uint8_t* dest, int64_t value) { std::memcpy(dest, &value, sizeof(value)); }

std::string Hex(uint64_t value) {
    std::ostringstream out;
    out << "0x" << std::hex << value;
    return out.str();
}

int ReturnError(HLE::CpuContext& ctx, int32_t code) {
    ctx.SetReturn(code);
    return code;
}

uint32_t NormalizePixelFormat(uint64_t raw) {
    if (raw == kPixelFormatBgra8Wide || raw == kPixelFormatBgra8) return kPixelFormatBgra8;
    if (raw == kPixelFormatRgba8Wide || raw == kPixelFormatRgba8) return kPixelFormatRgba8;
    return 0;
}

bool ReadAttribute(HLE::CpuContext& ctx, uint64_t address, BufferAttribute& out) {
    if (address == 0) return false;
    std::array<uint8_t, kBufferAttributeSize> raw{};
    if (!ctx.Memory().TryRead(address, raw.data(), raw.size())) return false;
    uint32_t format = 0;
    std::memcpy(&format, raw.data() + 0x00, 4);
    std::memcpy(&out.tilingMode, raw.data() + 0x04, 4);
    std::memcpy(&out.width, raw.data() + 0x0C, 4);
    std::memcpy(&out.height, raw.data() + 0x10, 4);
    std::memcpy(&out.pitchInPixels, raw.data() + 0x14, 4);
    out.pixelFormat = NormalizePixelFormat(format);
    return true;
}

bool ReadAttribute2(HLE::CpuContext& ctx, uint64_t address, BufferAttribute& out,
                    uint64_t& option) {
    if (address == 0) return false;
    std::array<uint8_t, kBufferAttribute2Size> raw{};
    if (!ctx.Memory().TryRead(address, raw.data(), raw.size())) return false;
    uint64_t format = 0;
    std::memcpy(&out.tilingMode, raw.data() + 0x04, 4);
    std::memcpy(&out.width, raw.data() + 0x0C, 4);
    std::memcpy(&out.height, raw.data() + 0x10, 4);
    std::memcpy(&option, raw.data() + 0x18, 8);
    std::memcpy(&format, raw.data() + 0x20, 8);
    out.pitchInPixels = 0;
    out.pixelFormat = NormalizePixelFormat(format);
    return true;
}

/// Reads a guest buffer-address array. PS5 entries are 16 bytes (address plus
/// a reserved word), PS4 entries are a single 8-byte address.
bool ReadAddressArray(HLE::CpuContext& ctx, uint64_t base, int32_t count,
                      size_t stride, std::vector<uint64_t>& out) {
    out.resize(static_cast<size_t>(count));
    for (int32_t i = 0; i < count; ++i) {
        const uint64_t entry = base + static_cast<uint64_t>(i) * stride;
        if (!ctx.TryReadUInt64(entry, out[static_cast<size_t>(i)])) return false;
        if (stride > sizeof(uint64_t)) {
            uint64_t reserved = 0;
            if (!ctx.TryReadUInt64(entry + 0x08, reserved)) return false;
        }
    }
    return true;
}

/// Shared geometry validation so the two registration entry points cannot
/// drift apart. Returns kOk or a guest error code.
int32_t ValidateAttribute(const BufferAttribute& attribute, uint32_t& pitch) {
    if (attribute.width == 0 || attribute.height == 0 ||
        attribute.width > kMaxWidth || attribute.height > kMaxHeight) {
        return kErrInvalidValue;
    }
    if (attribute.tilingMode != 0) return kErrInvalidValue;
    if (attribute.pixelFormat == 0) return kErrInvalidValue;
    pitch = attribute.pitchInPixels == 0 ? attribute.width : attribute.pitchInPixels;
    if (pitch < attribute.width || pitch > kMaxWidth) return kErrInvalidValue;
    return kOk;
}

bool ProbeBuffer(HLE::CpuContext& ctx, const VideoOutService::GuestBuffer& buffer,
                 uint32_t pitch) {
    if (buffer.address == 0) return false;
    uint32_t probe = 0;
    const uint64_t lastRow = buffer.address +
        static_cast<uint64_t>(buffer.height - 1) * pitch * 4;
    return ctx.TryReadUInt32(buffer.address, probe) &&
           ctx.TryReadUInt32(lastRow, probe);
}

} // namespace

VideoOutService& VideoOutService::Instance() {
    static VideoOutService instance;
    return instance;
}

VideoOutService::Port* VideoOutService::FindPortLocked(int32_t handle) {
    auto it = ports_.find(handle);
    return it == ports_.end() ? nullptr : &it->second;
}

const VideoOutService::GuestBuffer* VideoOutService::FindSlotLocked(
    const Port& port, int32_t bufferIndex) const {
    for (const auto& group : port.groups) {
        if (!group) continue;
        auto it = group->buffers.find(bufferIndex);
        if (it != group->buffers.end()) return &it->second;
    }
    return nullptr;
}

int32_t VideoOutService::FindGroupForSlotLocked(const Port& port,
                                                int32_t bufferIndex) const {
    for (int32_t index = 0; index < kMaxBufferGroups; ++index) {
        const auto& group = port.groups[static_cast<size_t>(index)];
        if (group && group->buffers.contains(bufferIndex)) return index;
    }
    return -1;
}

int32_t VideoOutService::FindFreeGroupLocked(const Port& port) const {
    for (int32_t index = 0; index < kMaxBufferGroups; ++index) {
        if (!port.groups[static_cast<size_t>(index)]) return index;
    }
    return -1;
}

std::shared_ptr<const FrameSnapshot> VideoOutService::LatestFrame() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return latestFrame_;
}

bool VideoOutService::WaitForFrame(uint64_t minFlipCount,
                                   std::chrono::milliseconds timeout) const {
    std::unique_lock<std::mutex> lock(mutex_);
    return frameChanged_.wait_for(lock, timeout, [&] {
        return latestFrame_ && latestFrame_->flipCount >= minFlipCount;
    });
}

void VideoOutService::Reset() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ports_.clear();
        latestFrame_.reset();
        nextHandle_ = 1;
        diagnostics_ = {};
    }
    frameChanged_.notify_all();
}

VideoOutService::Diagnostics VideoOutService::GetDiagnostics() const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto diagnostics = diagnostics_;
    diagnostics.openPorts = ports_.size();
    diagnostics.registeredBuffers = 0;
    for (const auto& [handle, port] : ports_) {
        (void)handle;
        for (const auto& group : port.groups) {
            if (group) diagnostics.registeredBuffers += group->buffers.size();
        }
    }
    return diagnostics;
}

int32_t VideoOutService::Open(uint32_t userId, int32_t busType, int32_t index) {
    std::lock_guard<std::mutex> lock(mutex_);
    // Bus type 0 is the main display and index 0 is its only valid port, per
    // the reference's validation. User id 255 is the "system" pseudo-user.
    if (busType != 0 || index != 0 || (userId != 0 && userId != 255)) {
        ++diagnostics_.rejectedCalls;
        return kErrInvalidValue;
    }
    if (ports_.size() >= static_cast<size_t>(kMaxPorts)) {
        ++diagnostics_.rejectedCalls;
        return kErrBusy;
    }
    Port port;
    const int32_t handle = nextHandle_++;
    ports_.emplace(handle, port);
    return handle;
}

void VideoOutService::Close(int32_t handle) {
    std::lock_guard<std::mutex> lock(mutex_);
    // The reference treats close as idempotent and returns success; matching
    // that keeps double-close sequences from derailing guest teardown.
    ports_.erase(handle);
}

int32_t VideoOutService::SetFlipRate(int32_t handle, int32_t rate) {
    if (rate < 0 || rate > 2) return kErrInvalidValue;
    std::lock_guard<std::mutex> lock(mutex_);
    auto* port = FindPortLocked(handle);
    if (!port) return kErrInvalidHandle;
    port->flipRate = rate;
    return kOk;
}

int32_t VideoOutService::RegisterBuffers(int32_t handle, int32_t startIndex,
                                         const std::vector<uint64_t>& addresses,
                                         const GuestBuffer& attribute,
                                         HLE::CpuContext& context,
                                         int32_t requestedGroup) {
    if (addresses.empty() || startIndex < 0 ||
        startIndex + static_cast<int32_t>(addresses.size()) > kMaxBufferSlots) {
        return kErrInvalidValue;
    }
    const BufferAttribute raw{attribute.pixelFormat, attribute.tilingMode,
        attribute.width, attribute.height, attribute.pitchInPixels};
    uint32_t pitch = 0;
    const int32_t validation = ValidateAttribute(raw, pitch);
    if (validation != kOk) return validation;

    std::lock_guard<std::mutex> lock(mutex_);
    auto* port = FindPortLocked(handle);
    if (!port) return kErrInvalidHandle;

    int32_t groupIndex = requestedGroup;
    if (groupIndex < 0) groupIndex = FindFreeGroupLocked(*port);
    if (groupIndex < 0 || groupIndex >= kMaxBufferGroups) return kErrInvalidIndex;
    // An occupied set over free slots is reported as INVALID_INDEX; occupied
    // buffer slots are SLOT_OCCUPIED (measured on hardware).
    if (port->groups[static_cast<size_t>(groupIndex)]) return kErrInvalidIndex;

    for (int32_t i = 0; i < static_cast<int32_t>(addresses.size()); ++i) {
        if (addresses[static_cast<size_t>(i)] == 0) return kErrInvalidValue;
        if (FindGroupForSlotLocked(*port, startIndex + i) >= 0) return kErrSlotOccupied;
    }

    // Probing happens only after the group/slot checks so a busy registration
    // reports RESOURCE_BUSY rather than a fault from the rejected addresses.
    for (const uint64_t address : addresses) {
        GuestBuffer probe = attribute;
        probe.address = address;
        probe.pitchInPixels = pitch;
        if (!ProbeBuffer(context, probe, pitch)) {
            LOG_DEBUG("VIDEO_OUT", "RegisterBuffers probe failed at " + Hex(address));
            return kErrMemoryFault;
        }
    }

    BufferGroup group;
    for (int32_t i = 0; i < static_cast<int32_t>(addresses.size()); ++i) {
        GuestBuffer buffer = attribute;
        buffer.address = addresses[static_cast<size_t>(i)];
        buffer.pitchInPixels = pitch;
        group.buffers.emplace(startIndex + i, buffer);
    }
    port->groups[static_cast<size_t>(groupIndex)] = std::move(group);
    return kOk; // Guest-visible contract: zero means success.
}

int32_t VideoOutService::UnregisterBuffers(int32_t handle, int32_t groupIndex) {
    if (groupIndex < 0 || groupIndex >= kMaxBufferGroups) return kErrInvalidValue;
    std::lock_guard<std::mutex> lock(mutex_);
    auto* port = FindPortLocked(handle);
    if (!port) return kErrInvalidHandle;
    auto& group = port->groups[static_cast<size_t>(groupIndex)];
    if (!group) return kErrInvalidValue;
    // Hardware refuses to release the set that currently holds the on-screen
    // buffer; the group stays registered and the guest must flip another set.
    if (port->currentBuffer >= 0 &&
        FindGroupForSlotLocked(*port, port->currentBuffer) == groupIndex) {
        return kErrBusy;
    }
    group.reset();
    return kOk;
}

int32_t VideoOutService::SubmitFlip(int32_t handle, int32_t bufferIndex,
                                    int32_t flipMode, int64_t flipArg,
                                    HLE::CpuContext& context) {
    (void)flipMode; // The reference does not validate flip mode; neither do we.
    if (bufferIndex < -1 || bufferIndex >= kMaxBufferSlots) {
        std::lock_guard<std::mutex> lock(mutex_);
        ++diagnostics_.rejectedCalls;
        return kErrInvalidIndex;
    }

    // Resolve the buffer and prepare the frame under the lock, then copy guest
    // pixels outside it so the frontend never blocks on a large upload.
    GuestBuffer buffer;
    bool hasBuffer = false;
    std::shared_ptr<FrameSnapshot> frame;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto* port = FindPortLocked(handle);
        if (!port) {
            ++diagnostics_.rejectedCalls;
            return kErrInvalidHandle;
        }
        if (bufferIndex >= 0) {
            const GuestBuffer* slot = FindSlotLocked(*port, bufferIndex);
            if (!slot) {
                ++diagnostics_.rejectedCalls;
                return kErrInvalidIndex;
            }
            buffer = *slot;
            hasBuffer = true;
            frame = std::make_shared<FrameSnapshot>();
            frame->width = buffer.width;
            frame->height = buffer.height;
            frame->sourceIsBgra = buffer.pixelFormat == kPixelFormatBgra8;
            frame->pixels.resize(static_cast<size_t>(buffer.width) * buffer.height * 4);
            frame->flipArg = flipArg;
        }
    }

    if (hasBuffer) {
        const uint32_t rowBytes = buffer.width * 4;
        for (uint32_t row = 0; row < buffer.height; ++row) {
            const uint64_t source = buffer.address +
                static_cast<uint64_t>(row) * buffer.pitchInPixels * 4;
            if (!context.Memory().TryRead(source,
                    frame->pixels.data() + static_cast<size_t>(row) * rowBytes,
                    rowBytes)) {
                std::lock_guard<std::mutex> lock(mutex_);
                ++diagnostics_.rejectedCalls;
                return kErrMemoryFault;
            }
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto* port = FindPortLocked(handle);
        if (!port) {
            ++diagnostics_.rejectedCalls;
            return kErrInvalidHandle;
        }
        ++port->flipCount;
        port->lastFlipArg = flipArg;
        port->currentBuffer = bufferIndex;
        port->pendingFlips = 0; // Presentation is immediate; no vblank queue yet.
        if (hasBuffer) {
            frame->flipCount = port->flipCount;
            latestFrame_ = frame;
        }
        ++diagnostics_.flips;
    }
    frameChanged_.notify_all();
    return kOk;
}

int32_t VideoOutService::GetFlipStatus(int32_t handle, HLE::CpuContext& context,
                                       uint64_t address) {
    if (address == 0) return kErrInvalidAddress;
    std::array<uint8_t, kFlipStatusSize> status{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto* port = FindPortLocked(handle);
        if (!port) return kErrInvalidHandle;
        WriteU64(status.data() + 0x00, port->flipCount);
        WriteU64(status.data() + 0x08, 0); // flipProcessTime: not modeled.
        WriteI64(status.data() + 0x18, port->lastFlipArg);
        WriteU64(status.data() + 0x28, 0); // flipProcessTimeCounter: not modeled.
        WriteI32(status.data() + 0x30, 0); // gpuQueueCount
        WriteI32(status.data() + 0x34, port->pendingFlips);
        WriteI32(status.data() + 0x38, port->currentBuffer);
        WriteU64(status.data() + 0x40, 0); // submitProcessTimeCounter
    }
    if (!context.Memory().TryWrite(address, status.data(), status.size())) {
        return kErrMemoryFault;
    }
    return kOk;
}

int32_t VideoOutService::GetResolutionStatus(int32_t handle, HLE::CpuContext& context,
                                             uint64_t address) {
    if (address == 0) return kErrInvalidAddress;
    // Verified layout: resolution class (1 = 1920x1080, 2 = 3840x2160),
    // HDR support flag, a refresh-rate *code* (3 = 59.94 Hz, 13 = 119.88 Hz),
    // and HDR flags. Layra reports 1080p SDR at the 59.94 Hz code.
    std::array<uint8_t, kResolutionStatusSize> status{};
    WriteI32(status.data() + 0x00, 1);
    WriteI32(status.data() + 0x04, 1);
    WriteU64(status.data() + 0x08, 3);
    WriteU64(status.data() + 0x10, 0);

    std::lock_guard<std::mutex> lock(mutex_);
    if (!FindPortLocked(handle)) return kErrInvalidHandle;
    if (!context.Memory().TryWrite(address, status.data(), status.size())) {
        return kErrInvalidAddress;
    }
    return kOk;
}

int32_t VideoOutService::GetOutputStatus(int32_t handle, HLE::CpuContext& context,
                                         uint64_t address) {
    if (address == 0) return kErrInvalidAddress;
    // Verified 0x30-byte output status layout (Kyty/SharpEmu): resolution class
    // at +0x00, dynamic range at +0x04, refresh-rate code at +0x08, HDR flags
    // at +0x10, then 0x18 reserved bytes. Match Layra's existing display model:
    // 1080p class, SDR dynamic range, 59.94 Hz code, no HDR flags.
    std::array<uint8_t, kOutputStatusSize> status{};
    WriteI32(status.data() + 0x00, 1);
    WriteI32(status.data() + 0x04, 1);
    WriteU64(status.data() + 0x08, 3);
    WriteU64(status.data() + 0x10, 0);

    std::lock_guard<std::mutex> lock(mutex_);
    if (!FindPortLocked(handle)) return kErrInvalidHandle;
    if (!context.Memory().TryWrite(address, status.data(), status.size())) {
        return kErrMemoryFault;
    }
    return kOk;
}

// --- HLE handlers -----------------------------------------------------------

void VideoOutExports::RegisterExports(HLE::ModuleManager& manager) {
    struct Entry {
        const char* nid;
        const char* name;
        HLE::HleHandlerFunc handler;
    };
    // NIDs cross-checked against the local reference registry. They are
    // identifiers, not copied implementation.
    const Entry entries[] = {
        {"Up36PTk687E", "sceVideoOutOpen", &VideoOutExports::VideoOutOpen},
        {"uquVH4-Du78", "sceVideoOutClose", &VideoOutExports::VideoOutClose},
        {"CBiu4mCE1DA", "sceVideoOutSetFlipRate", &VideoOutExports::VideoOutSetFlipRate},
        {"w3BY+tAEiQY", "sceVideoOutRegisterBuffers", &VideoOutExports::VideoOutRegisterBuffers},
        {"rKBUtgRrtbk", "sceVideoOutRegisterBuffers2", &VideoOutExports::VideoOutRegisterBuffers2},
        {"N5KDtkIjjJ4", "sceVideoOutUnregisterBuffers", &VideoOutExports::VideoOutUnregisterBuffers},
        {"U46NwOiJpys", "sceVideoOutSubmitFlip", &VideoOutExports::VideoOutSubmitFlip},
        {"SbU3dwp80lQ", "sceVideoOutGetFlipStatus", &VideoOutExports::VideoOutGetFlipStatus},
        {"6kPnj51T62Y", "sceVideoOutGetResolutionStatus", &VideoOutExports::VideoOutGetResolutionStatus},
        {"utPrVdxio-8", "sceVideoOutGetOutputStatus", &VideoOutExports::VideoOutGetOutputStatus},
    };

    int registered = 0;
    for (const auto& entry : entries) {
        // LayraPS5 targets PS5; the status layouts here are the Gen5 ones, so
        // advertising Gen4 would promise structures this code does not write.
        if (manager.RegisterExport({entry.nid, entry.name, "libSceVideoOut",
                HLE::Generation::Gen5, entry.handler})) {
            ++registered;
        }
    }
    LOG_INFO("VIDEO_OUT", "Registered " + std::to_string(registered) +
        " libSceVideoOut export(s); CPU-written buffers can be presented.");
}

int VideoOutExports::VideoOutOpen(HLE::CpuContext& ctx) {
    const auto userId = static_cast<uint32_t>(ctx[HLE::CpuRegister::Rdi]);
    const auto busType = static_cast<int32_t>(ctx[HLE::CpuRegister::Rsi]);
    const auto index = static_cast<int32_t>(ctx[HLE::CpuRegister::Rdx]);
    const int32_t result = VideoOutService::Instance().Open(userId, busType, index);
    ctx.SetReturn(result);
    return result;
}

int VideoOutExports::VideoOutClose(HLE::CpuContext& ctx) {
    const auto handle = static_cast<int32_t>(ctx[HLE::CpuRegister::Rdi]);
    VideoOutService::Instance().Close(handle);
    return ctx.SetReturn(kOk);
}

int VideoOutExports::VideoOutSetFlipRate(HLE::CpuContext& ctx) {
    const auto handle = static_cast<int32_t>(ctx[HLE::CpuRegister::Rdi]);
    const auto rate = static_cast<int32_t>(ctx[HLE::CpuRegister::Rsi]);
    const int32_t result = VideoOutService::Instance().SetFlipRate(handle, rate);
    ctx.SetReturn(result);
    return result;
}

int VideoOutExports::VideoOutRegisterBuffers(HLE::CpuContext& ctx) {
    const auto handle = static_cast<int32_t>(ctx[HLE::CpuRegister::Rdi]);
    const auto startIndex = static_cast<int32_t>(ctx[HLE::CpuRegister::Rsi]);
    const auto addressesAddress = ctx[HLE::CpuRegister::Rdx];
    const auto count = static_cast<int32_t>(ctx[HLE::CpuRegister::Rcx]);
    const auto attributeAddress = ctx[HLE::CpuRegister::R8];

    if (addressesAddress == 0) return ReturnError(ctx, kErrInvalidAddress);
    if (attributeAddress == 0) return ReturnError(ctx, kErrInvalidValue);
    if (count <= 0 || startIndex < 0 ||
        startIndex + count > VideoOutService::kMaxBufferSlots) {
        return ReturnError(ctx, kErrInvalidValue);
    }

    BufferAttribute attribute;
    if (!ReadAttribute(ctx, attributeAddress, attribute)) {
        return ReturnError(ctx, kErrMemoryFault);
    }
    // Geometry is validated once, by the service, so both entry points share
    // the same rules.
    VideoOutService::GuestBuffer buffer;
    buffer.width = attribute.width;
    buffer.height = attribute.height;
    buffer.pitchInPixels = attribute.pitchInPixels;
    buffer.pixelFormat = attribute.pixelFormat;
    buffer.tilingMode = attribute.tilingMode;

    std::vector<uint64_t> addresses;
    if (!ReadAddressArray(ctx, addressesAddress, count, sizeof(uint64_t), addresses)) {
        return ReturnError(ctx, kErrMemoryFault);
    }
    const int32_t result = VideoOutService::Instance().RegisterBuffers(
        handle, startIndex, addresses, buffer, ctx);
    ctx.SetReturn(result);
    return result;
}

int VideoOutExports::VideoOutRegisterBuffers2(HLE::CpuContext& ctx) {
    const auto handle = static_cast<int32_t>(ctx[HLE::CpuRegister::Rdi]);
    const auto setIndex = static_cast<int32_t>(ctx[HLE::CpuRegister::Rsi]);
    const auto bufferIndexStart = static_cast<int32_t>(ctx[HLE::CpuRegister::Rdx]);
    const auto buffersAddress = ctx[HLE::CpuRegister::Rcx];
    const auto bufferNum = static_cast<int32_t>(ctx[HLE::CpuRegister::R8]);
    const auto attributeAddress = ctx[HLE::CpuRegister::R9];
    if (buffersAddress == 0) return ReturnError(ctx, kErrInvalidAddress);
    if (attributeAddress == 0) return ReturnError(ctx, kErrInvalidValue);
    if (bufferNum <= 0 || bufferIndexStart < 0 ||
        bufferIndexStart + bufferNum > VideoOutService::kMaxBufferSlots) {
        return ReturnError(ctx, kErrInvalidValue);
    }
    if (setIndex < 0 || setIndex >= VideoOutService::kMaxBufferGroups) {
        return ReturnError(ctx, kErrInvalidValue);
    }

    // SceVideoOutBufferCategory and a stack option are passed on the stack.
    // Measured titles pass nonzero values here, so they are tolerated and only
    // logged; the option that affects layout lives in the attribute below.
    uint64_t category = 0;
    uint64_t stackOption = 0;
    if (!ctx.TryReadUInt64(ctx[HLE::CpuRegister::Rsp] + 0x08, category) ||
        !ctx.TryReadUInt64(ctx[HLE::CpuRegister::Rsp] + 0x10, stackOption)) {
        return ReturnError(ctx, kErrMemoryFault);
    }

    BufferAttribute attribute;
    uint64_t attributeOption = 0;
    if (!ReadAttribute2(ctx, attributeAddress, attribute, attributeOption)) {
        return ReturnError(ctx, kErrMemoryFault);
    }
    // Only options 0 and 8 (strict colorimetry) are accepted by hardware;
    // colorimetry is not modeled, so the two behave identically here.
    if (attributeOption != 0 && attributeOption != 8) {
        return ReturnError(ctx, kErrInvalidValue);
    }
    LOG_DEBUG("VIDEO_OUT", "RegisterBuffers2 category=" + Hex(category) +
        " stackOption=" + Hex(stackOption) +
        " attributeOption=" + Hex(attributeOption) +
        " set=" + std::to_string(setIndex));
    // Geometry is validated once, by the service, so both entry points share
    // the same rules.
    VideoOutService::GuestBuffer buffer;
    buffer.width = attribute.width;
    buffer.height = attribute.height;
    buffer.pitchInPixels = attribute.pitchInPixels;
    buffer.pixelFormat = attribute.pixelFormat;
    buffer.tilingMode = attribute.tilingMode;

    std::vector<uint64_t> addresses;
    if (!ReadAddressArray(ctx, buffersAddress, bufferNum, kBufferEntry2Size,
            addresses)) {
        return ReturnError(ctx, kErrMemoryFault);
    }
    const int32_t result = VideoOutService::Instance().RegisterBuffers(
        handle, bufferIndexStart, addresses, buffer, ctx, setIndex);
    ctx.SetReturn(result);
    return result;
}

int VideoOutExports::VideoOutUnregisterBuffers(HLE::CpuContext& ctx) {
    const auto handle = static_cast<int32_t>(ctx[HLE::CpuRegister::Rdi]);
    const auto groupIndex = static_cast<int32_t>(ctx[HLE::CpuRegister::Rsi]);
    const int32_t result = VideoOutService::Instance().UnregisterBuffers(handle, groupIndex);
    ctx.SetReturn(result);
    return result;
}

int VideoOutExports::VideoOutSubmitFlip(HLE::CpuContext& ctx) {
    const auto handle = static_cast<int32_t>(ctx[HLE::CpuRegister::Rdi]);
    const auto bufferIndex = static_cast<int32_t>(ctx[HLE::CpuRegister::Rsi]);
    const auto flipMode = static_cast<int32_t>(ctx[HLE::CpuRegister::Rdx]);
    const auto flipArg = static_cast<int64_t>(ctx[HLE::CpuRegister::Rcx]);
    const int32_t result = VideoOutService::Instance().SubmitFlip(
        handle, bufferIndex, flipMode, flipArg, ctx);
    ctx.SetReturn(result);
    return result;
}

int VideoOutExports::VideoOutGetFlipStatus(HLE::CpuContext& ctx) {
    const auto handle = static_cast<int32_t>(ctx[HLE::CpuRegister::Rdi]);
    const auto address = ctx[HLE::CpuRegister::Rsi];
    const int32_t result = VideoOutService::Instance().GetFlipStatus(handle, ctx, address);
    ctx.SetReturn(result);
    return result;
}

int VideoOutExports::VideoOutGetResolutionStatus(HLE::CpuContext& ctx) {
    const auto handle = static_cast<int32_t>(ctx[HLE::CpuRegister::Rdi]);
    const auto address = ctx[HLE::CpuRegister::Rsi];
    const int32_t result = VideoOutService::Instance().GetResolutionStatus(handle, ctx, address);
    ctx.SetReturn(result);
    return result;
}

int VideoOutExports::VideoOutGetOutputStatus(HLE::CpuContext& ctx) {
    const auto handle = static_cast<int32_t>(ctx[HLE::CpuRegister::Rdi]);
    const auto address = ctx[HLE::CpuRegister::Rsi];
    const int32_t result = VideoOutService::Instance().GetOutputStatus(handle, ctx, address);
    ctx.SetReturn(result);
    return result;
}

} // namespace Layra::Libs::VideoOut
