// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "gpu_executor.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace Layra::Core::Gpu {

class VulkanContext;
class OffscreenTarget;
class PipelineCache;
class TextureUploadCache;

struct GpuSubmissionRange {
    uint64_t address = 0;
    uint64_t size = 0;
};

struct GpuServiceStats {
    uint64_t successfulSubmissions = 0;
    uint64_t successfulBuffers = 0;
    uint64_t successfulBytes = 0;
    uint64_t rejectedSubmissions = 0;
    bool vulkanAttempted = false;
    bool vulkanAvailable = false;
    bool validationEnabled = false;
    bool faulted = false;
    uint64_t lastDrawCount = 0;
    uint64_t lastDispatchCount = 0;
    uint32_t lastInstanceCount = 0;
    uint32_t lastTextureCount = 0;
    bool lastDepthTested = false;
    bool lastBlended = false;
    uint32_t lastWidth = 0;
    uint32_t lastHeight = 0;
    uint64_t lastVertexShaderAddress = 0;
    uint64_t lastPixelShaderAddress = 0;
    bool lastSubmissionRendered = false;
    std::string deviceName;
    std::string firstError;
    std::string lastError;
};

/// Runtime-owned graphics submission lifetime. One service belongs to a
/// LayraRuntime. It owns the Vulkan device, the current extent-bound target and
/// the pipeline cache for that target, serializes guest submissions, and keeps
/// failed submissions from publishing or partially rewriting guest targets.
class GraphicsService {
public:
    explicit GraphicsService(Memory::IVirtualMemory& memory);
    ~GraphicsService();

    GraphicsService(const GraphicsService&) = delete;
    GraphicsService& operator=(const GraphicsService&) = delete;

    /// Begins a guest run. Counters and cancellation are reset; a faulted
    /// service stays faulted until Shutdown/recreation.
    void OnRunStart();
    /// Ends a guest run. Per-run Vulkan resources are released after device
    /// idle; a timed-out submission leaves its queue-owned resources alive.
    void OnRunEnd();
    void CancelPending() noexcept;
    void Shutdown();

    bool Submit(const std::vector<GpuSubmissionRange>& ranges,
                GpuExecutionResult& result, std::string& error);

    GpuServiceStats GetStats() const;
    bool VulkanAvailable() const;

private:
    struct TargetState {
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t depthFormat = 0;
        std::vector<uint32_t> colorFormats;
        std::shared_ptr<OffscreenTarget> target;
        std::shared_ptr<PipelineCache> pipelines;
    };

    bool EnsureContext(std::string& error);
    bool EnsureTextureCache(std::string& error);
    bool EnsureTarget(uint32_t width, uint32_t height, uint32_t depthFormat,
                      const std::vector<uint32_t>& colorFormats,
                      std::string& error);
    void ReleaseTarget();
    void ReleaseTextureCache();

    Memory::IVirtualMemory& memory_;
    mutable std::mutex mutex_;
    std::unique_ptr<VulkanContext> context_;
    std::shared_ptr<TextureUploadCache> textureCache_;
    TargetState target_;
    std::atomic_bool cancelRequested_{false};
    bool started_ = false;
    bool shutdown_ = false;
    bool faulted_ = false;
    bool vulkanAttempted_ = false;
    uint64_t successfulSubmissions_ = 0;
    uint64_t successfulBuffers_ = 0;
    uint64_t successfulBytes_ = 0;
    uint64_t rejectedSubmissions_ = 0;
    uint64_t lastDrawCount_ = 0;
    uint64_t lastDispatchCount_ = 0;
    uint32_t lastInstanceCount_ = 0;
    uint32_t lastTextureCount_ = 0;
    bool lastDepthTested_ = false;
    bool lastBlended_ = false;
    uint32_t lastWidth_ = 0;
    uint32_t lastHeight_ = 0;
    uint64_t lastVertexShaderAddress_ = 0;
    uint64_t lastPixelShaderAddress_ = 0;
    bool lastSubmissionRendered_ = false;
    std::string firstError_;
    std::string lastError_;
};

} // namespace Layra::Core::Gpu
