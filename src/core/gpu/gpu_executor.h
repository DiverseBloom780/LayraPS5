// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "agc/agc_command_processor.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace Layra::Core::Gpu {

class VulkanContext;
class OffscreenTarget;
class PipelineCache;
class TextureUploadCache;

struct GpuExecutionResult {
    bool rendered = false;
    bool dispatched = false;
    bool vulkanAvailable = false;
    bool cancelled = false;
    bool timedOut = false;
    bool deviceLost = false;
    /// True when a failure happened at or after queue submission and the queue
    /// may still own resources. The service must fault instead of reusing its
    /// target or accepting another submission.
    bool queueUnsafe = false;
    uint64_t vertexShaderAddress = 0;
    uint64_t pixelShaderAddress = 0;
    uint64_t computeShaderAddress = 0;
    uint32_t dispatchGroups[3]{};
    uint32_t storageBytes = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t vertexCount = 0;
    uint32_t instanceCount = 1;
    bool indexed = false;
    uint32_t indexCount = 0;
    uint32_t textureCount = 0;
    uint64_t textureCacheHits = 0;
    uint64_t textureCacheMisses = 0;
    uint64_t textureCacheEvictions = 0;
    uint64_t textureCacheBytes = 0;
    uint32_t colorFormat = 0;
    bool depthTested = false;
    bool blended = false;
    std::string deviceName;
    AgcCommandList commandList;
};

struct GpuExecutionOptions {
    /// Optional cooperative cancellation flag. The executor checks it before
    /// parsing, before queue submission, after the fence completes and before
    /// guest writeback. A submission that reports `cancelled` never writes its
    /// target; once writeback commits, a later cancellation cannot revoke it.
    const std::atomic_bool* cancellationToken = nullptr;
    /// Bounded fence wait. A timeout leaves queue-owned resources alone and is
    /// reported through `GpuExecutionResult::timedOut`.
    uint32_t fenceTimeoutMs = 30000;
};

/// Production path for the guest graphics slices: decode an AGC command
/// buffer, decode and translate the configured guest shaders, fetch guest
/// vertices and textures, render through Vulkan (indexed or non-indexed,
/// instanced, with the guest viewport/scissor/depth/stencil/blend state), then
/// copy the color and depth targets back into guest memory. No host shader,
/// vertex or substitute pixel is used.
class GpuExecutor {
public:
    /// Validates the parts of a graphics submission that both the standalone
    /// executor and GraphicsService must agree on: exactly one indexed or
    /// non-indexed draw, a usable RGBA8/BGRA8 target with no overflow, non-null
    /// aligned shader addresses, and bounded vertex/index/instance counts.
    static bool ValidateGraphicsCommand(const AgcCommandList& commandList,
                                        AgcColorTarget& target,
                                        std::string& error);

    /// Validates a compute-only command list before any Vulkan work. It must
    /// contain exactly one dispatch, no draws, a non-null aligned compute
    /// shader and dimensions in 1..65535 on every axis.
    static bool ValidateComputeCommand(const AgcCommandList& commandList,
                                       std::string& error);

    /// True when Z32 depth plus stencil must use the combined D32S8 Vulkan
    /// format rather than narrowing depth to D24S8. Exposed for regression
    /// coverage; the executor uses the same decision for target creation.
    static bool UsesCombinedDepthStencil(const AgcDepthState& depth,
                                         const AgcStencilState& stencil);

    /// Vulkan depth format (as a uint32_t VkFormat value) implied by the
    /// decoded guest depth/stencil state.
    static uint32_t DepthFormat(const AgcState& state);

    /// Vulkan colour format (as a uint32_t VkFormat value) implied by the
    /// guest CB_COLOR0_INFO layout. Supports RGBA8 and BGRA8 UNORM.
    static uint32_t ColorFormat(const AgcColorTarget& target);

    bool Execute(Memory::IVirtualMemory& memory, uint64_t commandBufferAddress,
                 uint64_t commandBufferSize, GpuExecutionResult& result,
                 std::string& error,
                 GpuExecutionOptions options = {}) const;

    /// Executes a command list that has already been parsed and validated by
    /// the caller. The Vulkan objects are owned by the caller (normally
    /// GraphicsService) and must match the command list's color extent and
    /// depth attachment.
    bool ExecutePrepared(Memory::IVirtualMemory& memory,
                         const AgcCommandList& commandList,
                         VulkanContext& context, OffscreenTarget& target,
                         PipelineCache& pipelines, GpuExecutionResult& result,
                         std::string& error,
                         GpuExecutionOptions options = {},
                         TextureUploadCache* textureCache = nullptr) const;

    /// Executes a compute command list on a caller-owned Vulkan context. The
    /// service uses this so compute shares the runtime device, cancellation
    /// token and queue-unsafe cleanup policy with graphics.
    bool ExecuteComputePrepared(Memory::IVirtualMemory& memory,
                                const AgcCommandList& commandList,
                                VulkanContext& context,
                                GpuExecutionResult& result,
                                std::string& error,
                                GpuExecutionOptions options = {}) const;
};

} // namespace Layra::Core::Gpu
