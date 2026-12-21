// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu_service.h"

#include "agc/agc_command_processor.h"
#include "gpu_memory.h"
#include "vulkan/offscreen_target.h"
#include "vulkan/pipeline_cache.h"
#include "vulkan/texture_upload_cache.h"
#include "vulkan/vulkan_context.h"

#include <algorithm>
#include <cstring>
#include <functional>
#include <sstream>

namespace Layra::Core::Gpu {
namespace {

constexpr uint64_t kMaxSubmittedBytes = 16ull * 1024ull * 1024ull;
constexpr size_t kMaxSubmittedBuffers = 512;

std::string Hex(uint64_t value) {
    std::ostringstream out;
    out << "0x" << std::hex << value;
    return out.str();
}

struct SnapshotSlice {
    uint64_t address = 0;
    std::vector<uint8_t> bytes;
};

/// Read-only overlay of submitted command buffers. Reads outside submitted
/// ranges (for example indirect buffers) fall through to checked guest memory.
class SnapshotMemory final : public Memory::IVirtualMemory {
public:
    SnapshotMemory(const Memory::IVirtualMemory& fallback,
                   std::vector<SnapshotSlice> slices)
        : fallback_(fallback), slices_(std::move(slices)) {
        std::sort(slices_.begin(), slices_.end(),
                  [](const SnapshotSlice& a, const SnapshotSlice& b) {
                      return a.address < b.address;
                  });
    }

    void Clear() override {}
    bool Unmap(uint64_t, uint64_t) override { return false; }
    void Map(uint64_t, uint64_t, uint64_t, const uint8_t*, size_t,
             Loader::ProgramHeaderFlags) override {}
    std::vector<Memory::VirtualMemoryRegion> SnapshotRegions() const override {
        return {};
    }

    bool TryRead(uint64_t address, uint8_t* destination, size_t length) const override {
        if (length == 0) return true;
        if (destination == nullptr) return false;
        if (address > UINT64_MAX - length) return false;
        for (const auto& slice : slices_) {
            if (address < slice.address) break;
            const uint64_t offset = address - slice.address;
            if (offset <= slice.bytes.size() &&
                length <= slice.bytes.size() - static_cast<size_t>(offset)) {
                std::memcpy(destination,
                            slice.bytes.data() + static_cast<size_t>(offset),
                            length);
                return true;
            }
        }
        return fallback_.TryRead(address, destination, length);
    }

    bool TryWrite(uint64_t, const uint8_t*, size_t) override { return false; }

private:
    const Memory::IVirtualMemory& fallback_;
    std::vector<SnapshotSlice> slices_;
};

} // namespace

GraphicsService::GraphicsService(Memory::IVirtualMemory& memory)
    : memory_(memory) {}

GraphicsService::~GraphicsService() {
    Shutdown();
}

void GraphicsService::OnRunStart() {
    std::lock_guard<std::mutex> lock(mutex_);
    started_ = true;
    cancelRequested_.store(false, std::memory_order_release);
    successfulSubmissions_ = 0;
    successfulBuffers_ = 0;
    successfulBytes_ = 0;
    rejectedSubmissions_ = 0;
    lastDrawCount_ = 0;
    lastDispatchCount_ = 0;
    lastInstanceCount_ = 0;
    lastTextureCount_ = 0;
    lastDepthTested_ = false;
    lastBlended_ = false;
    lastWidth_ = 0;
    lastHeight_ = 0;
    lastVertexShaderAddress_ = 0;
    lastPixelShaderAddress_ = 0;
    lastSubmissionRendered_ = false;
    firstError_.clear();
    lastError_.clear();
    if (!faulted_ && context_ && !context_->WaitIdle(lastError_)) {
        faulted_ = true;
        return;
    }
    if (!faulted_) {
        ReleaseTarget();
        ReleaseTextureCache();
    }
}

void GraphicsService::OnRunEnd() {
    std::lock_guard<std::mutex> lock(mutex_);
    started_ = false;
    cancelRequested_.store(true, std::memory_order_release);
    if (!faulted_ && context_ && !context_->WaitIdle(lastError_)) {
        faulted_ = true;
        return;
    }
    if (!faulted_) {
        ReleaseTarget();
        ReleaseTextureCache();
    }
}

void GraphicsService::CancelPending() noexcept {
    cancelRequested_.store(true, std::memory_order_release);
}

void GraphicsService::Shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (shutdown_) return;
    shutdown_ = true;
    started_ = false;
    cancelRequested_.store(true, std::memory_order_release);
    if (context_) {
        std::string waitError;
        // The only safe release point for queue-owned resources. If the wait
        // fails (normally device loss), retain the target and context: their
        // destructors run in member order while the device handle is still
        // valid, and Vulkan frees any remaining child objects with the device.
        if (!context_->WaitIdle(waitError)) {
            faulted_ = true;
            if (!waitError.empty()) lastError_ = waitError;
            // The queue may still be using these images, pipelines and cached
            // textures. Hand them to the context's deferred cleanup instead of
            // destroying them while the device is not idle. If the device is
            // lost, VulkanContext's destructor releases them with the device.
            if (target_.target || target_.pipelines) {
                context_->DeferCleanup(
                    [target = std::move(target_.target),
                     pipelines = std::move(target_.pipelines)]() {});
                target_ = {};
            }
            if (textureCache_) {
                context_->DeferCleanup(
                    [cache = std::move(textureCache_)]() {});
            }
            return;
        }
    }
    ReleaseTarget();
    ReleaseTextureCache();
    context_.reset();
}

bool GraphicsService::EnsureContext(std::string& error) {
    if (!context_) {
        vulkanAttempted_ = true;
        context_ = VulkanContext::Create(error);
        if (!context_) {
            lastError_ = error;
            return false;
        }
    }
    return true;
}

bool GraphicsService::EnsureTextureCache(std::string& error) {
    if (!textureCache_) {
        textureCache_ = std::shared_ptr<TextureUploadCache>(
            TextureUploadCache::Create(*context_, 64,
                                       128ull * 1024ull * 1024ull, error));
        if (!textureCache_) {
            lastError_ = error;
            return false;
        }
    }
    return true;
}

bool GraphicsService::EnsureTarget(uint32_t width, uint32_t height,
                                   uint32_t depthFormat,
                                   const std::vector<uint32_t>& colorFormats,
                                   std::string& error) {
    if (colorFormats.empty()) {
        error = "A graphics target requires at least one color attachment.";
        return false;
    }
    if (target_.target && target_.pipelines &&
        target_.width == width && target_.height == height &&
        target_.depthFormat == depthFormat &&
        target_.colorFormats == colorFormats) {
        return true;
    }
    if (context_ && !context_->WaitIdle(error)) {
        faulted_ = true;
        lastError_ = error;
        return false;
    }
    ReleaseTarget();
    std::vector<VkFormat> formats;
    formats.reserve(colorFormats.size());
    for (const uint32_t format : colorFormats) {
        const auto vkFormat = static_cast<VkFormat>(format);
        if (vkFormat == VK_FORMAT_UNDEFINED) {
            error = "A graphics target color attachment has no Vulkan format.";
            return false;
        }
        formats.push_back(vkFormat);
    }
    target_.width = width;
    target_.height = height;
    target_.depthFormat = depthFormat;
    target_.colorFormats = colorFormats;
    target_.target = std::shared_ptr<OffscreenTarget>(
        OffscreenTarget::CreateMrt(
            context_->PhysicalDevice(), context_->Device(), width, height,
            formats, static_cast<VkFormat>(depthFormat), error));
    if (!target_.target) {
        target_ = {};
        lastError_ = error;
        return false;
    }
    target_.pipelines = std::shared_ptr<PipelineCache>(PipelineCache::Create(
        context_->Device(), target_.target->RenderPass(),
        target_.target->Extent(), static_cast<VkFormat>(depthFormat), error));
    if (!target_.pipelines) {
        target_ = {};
        lastError_ = error;
        return false;
    }
    return true;
}

void GraphicsService::ReleaseTarget() {
    target_ = {};
}

void GraphicsService::ReleaseTextureCache() {
    if (textureCache_) textureCache_->Clear();
    textureCache_.reset();
}

bool GraphicsService::Submit(const std::vector<GpuSubmissionRange>& ranges,
                             GpuExecutionResult& result, std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    result = {};
    error.clear();
    auto reject = [&](const std::string& message, bool vulkanAvailable) {
        result.vulkanAvailable = vulkanAvailable;
        error = message;
        if (firstError_.empty()) firstError_ = message;
        lastError_ = message;
        ++rejectedSubmissions_;
        return false;
    };

    if (shutdown_) return reject("Graphics service is shut down.", context_ != nullptr);
    if (faulted_) {
        return reject("Graphics service is faulted after a previous GPU failure.",
                      context_ != nullptr);
    }
    if (!started_) return reject("Graphics service has no active guest run.",
                                 context_ != nullptr);
    if (cancelRequested_.load(std::memory_order_acquire)) {
        result.cancelled = true;
        return reject("Graphics submission was cancelled.", context_ != nullptr);
    }
    if (ranges.empty()) return reject("Graphics submission contains no command buffers.", false);
    if (ranges.size() > kMaxSubmittedBuffers) {
        return reject("Graphics submission exceeds the 512-buffer limit.", false);
    }

    uint64_t totalBytes = 0;
    for (const auto& range : ranges) {
        if (range.address == 0) {
            return reject("Graphics command buffer address is null.", false);
        }
        if ((range.address & (sizeof(uint32_t) - 1)) != 0) {
            return reject("Graphics command buffer address is not 4-byte aligned.", false);
        }
        if (range.size == 0 || (range.size % sizeof(uint32_t)) != 0) {
            return reject("Graphics command buffer size must be a non-zero multiple of four bytes.", false);
        }
        if (range.address > UINT64_MAX - range.size) {
            return reject("Graphics command buffer range overflows the address space.", false);
        }
        if (range.size > kMaxSubmittedBytes ||
            totalBytes > kMaxSubmittedBytes - range.size) {
            return reject("Graphics submission exceeds the 16 MiB command-data limit.", false);
        }
        totalBytes += range.size;
    }

    // Snapshot every submitted buffer before parsing. A malformed later buffer
    // cannot change the bytes of an earlier one, and the parser sees exactly the
    // data that was validated here.
    GuestGpuMemory guestMemory(memory_);
    std::vector<SnapshotSlice> slices;
    slices.reserve(ranges.size());
    for (const auto& range : ranges) {
        SnapshotSlice slice;
        slice.address = range.address;
        if (!guestMemory.ReadBytes(range.address, static_cast<size_t>(range.size),
                                   slice.bytes, error)) {
            return reject("Graphics command buffer is unreadable: " + error, false);
        }
        slices.push_back(std::move(slice));
    }

    SnapshotMemory snapshot(memory_, std::move(slices));
    AgcCommandProcessor processor(snapshot);
    std::vector<AgcCommandBufferRange> parserRanges;
    parserRanges.reserve(ranges.size());
    for (const auto& range : ranges) {
        parserRanges.push_back({range.address, range.size});
    }
    AgcCommandList commandList;
    if (!processor.ProcessRanges(parserRanges, commandList, error)) {
        return reject("Graphics command stream rejected: " + error, false);
    }
    lastDrawCount_ = commandList.draws.size();
    lastDispatchCount_ = commandList.dispatches.size();
    lastInstanceCount_ = commandList.draws.empty()
        ? 0 : (std::max)(1u, commandList.draws.front().instanceCount);
    lastWidth_ = 0;
    lastHeight_ = 0;
    lastVertexShaderAddress_ = 0;
    lastPixelShaderAddress_ = 0;
    lastSubmissionRendered_ = false;

    GpuExecutionOptions options;
    options.cancellationToken = &cancelRequested_;
    GpuExecutor executor;

    // Compute and graphics share this service's device, cancellation token
    // and queue-unsafe policy. A dispatch needs no render target.
    if (!commandList.dispatches.empty()) {
        if (!GpuExecutor::ValidateComputeCommand(commandList, error)) {
            return reject("Graphics command stream rejected: " + error, false);
        }
        if (!EnsureContext(error)) {
            result.vulkanAvailable = false;
            return reject("Vulkan device unavailable: " + error, false);
        }
        result.vulkanAvailable = true;
        if (!executor.ExecuteComputePrepared(memory_, commandList, *context_,
                                             result, error, options)) {
            if (result.queueUnsafe || result.deviceLost) faulted_ = true;
            result.vulkanAvailable = true;
            lastError_ = error;
            ++rejectedSubmissions_;
            return false;
        }
        ++successfulSubmissions_;
        successfulBuffers_ += ranges.size();
        successfulBytes_ += totalBytes;
        lastError_.clear();
        return true;
    }

    AgcColorTarget color;
    if (!GpuExecutor::ValidateGraphicsCommand(commandList, color, error)) {
        return reject("Graphics command stream rejected: " + error, false);
    }
    lastWidth_ = color.Width();
    lastHeight_ = color.Height();
    lastVertexShaderAddress_ = commandList.VertexShaderAddress();
    lastPixelShaderAddress_ = commandList.PixelShaderAddress();
    const uint64_t targetBytes = static_cast<uint64_t>(color.Width()) *
                                 color.Height() * 4u;
    std::vector<uint8_t> targetProbe;
    for (const AgcColorTarget& attachment : commandList.ColorAttachments()) {
        if (!guestMemory.ReadBytes(attachment.baseAddress,
                                   static_cast<size_t>(targetBytes),
                                   targetProbe, error)) {
            return reject("Graphics color target is unreadable: " + error, false);
        }
    }

    if (!EnsureContext(error)) {
        result.vulkanAvailable = false;
        return reject("Vulkan device unavailable: " + error, false);
    }
    result.vulkanAvailable = true;
    const uint32_t depthFormat = GpuExecutor::DepthFormat(commandList.state);
    std::vector<uint32_t> colorFormats;
    for (const AgcColorTarget& attachment : commandList.ColorAttachments()) {
        colorFormats.push_back(GpuExecutor::ColorFormat(attachment));
    }
    if (!EnsureTarget(color.Width(), color.Height(),
                      static_cast<uint32_t>(depthFormat), colorFormats, error)) {
        return reject("Could not create the graphics target: " + error, true);
    }
    // Compute does not use the texture upload cache. Creating it here keeps a
    // texture-cache failure from disabling an otherwise valid compute-only
    // submission.
    if (!EnsureTextureCache(error)) {
        return reject("Could not create the texture upload cache: " + error, true);
    }
    if (cancelRequested_.load(std::memory_order_acquire)) {
        result.cancelled = true;
        return reject("Graphics submission was cancelled before rendering.", true);
    }

    if (!executor.ExecutePrepared(memory_, commandList, *context_, *target_.target,
                                  *target_.pipelines, result, error, options,
                                  textureCache_.get())) {
        if (result.queueUnsafe || result.deviceLost) {
            // Every failure that leaves queue state uncertain, and every
            // reported device loss, is fatal to this service. Keep the target
            // and pipeline alive because the queue or device may still be
            // using them; Shutdown performs the final device-idle wait.
            faulted_ = true;
        }
        result.vulkanAvailable = true;
        lastError_ = error;
        ++rejectedSubmissions_;
        return false;
    }

    lastSubmissionRendered_ = true;
    lastTextureCount_ = result.textureCount;
    lastDepthTested_ = result.depthTested;
    lastBlended_ = result.blended;
    ++successfulSubmissions_;
    successfulBuffers_ += ranges.size();
    successfulBytes_ += totalBytes;
    lastError_.clear();
    return true;
}

GpuServiceStats GraphicsService::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    GpuServiceStats stats;
    stats.successfulSubmissions = successfulSubmissions_;
    stats.successfulBuffers = successfulBuffers_;
    stats.successfulBytes = successfulBytes_;
    stats.rejectedSubmissions = rejectedSubmissions_;
    stats.vulkanAttempted = vulkanAttempted_;
    stats.vulkanAvailable = context_ != nullptr;
    stats.validationEnabled = context_ && context_->ValidationEnabled();
    stats.faulted = faulted_;
    stats.lastDrawCount = lastDrawCount_;
    stats.lastDispatchCount = lastDispatchCount_;
    stats.lastInstanceCount = lastInstanceCount_;
    stats.lastTextureCount = lastTextureCount_;
    stats.lastDepthTested = lastDepthTested_;
    stats.lastBlended = lastBlended_;
    stats.lastWidth = lastWidth_;
    stats.lastHeight = lastHeight_;
    stats.lastVertexShaderAddress = lastVertexShaderAddress_;
    stats.lastPixelShaderAddress = lastPixelShaderAddress_;
    stats.lastSubmissionRendered = lastSubmissionRendered_;
    stats.deviceName = context_ ? context_->DeviceName() : std::string{};
    stats.firstError = firstError_;
    stats.lastError = lastError_;
    return stats;
}

bool GraphicsService::VulkanAvailable() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return context_ != nullptr;
}

} // namespace Layra::Core::Gpu
