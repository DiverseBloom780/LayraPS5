// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <vulkan/vulkan.h>

namespace Layra::Core::Gpu {

struct PipelineVertexBinding {
    uint32_t binding = 0;
    uint32_t stride = 0;
    bool perInstance = false;
};

struct PipelineVertexAttribute {
    uint32_t location = 0;
    uint32_t binding = 0;
    uint32_t offset = 0;
    uint32_t format = 0; // VkFormat
};

/// Complete graphics pipeline key. Every field is hashed and compared; a cache
/// hit is only possible when the whole guest state matches.
struct PipelineBlendAttachment {
    bool enable = false;
    VkBlendFactor sourceColor = VK_BLEND_FACTOR_ONE;
    VkBlendFactor destinationColor = VK_BLEND_FACTOR_ZERO;
    VkBlendOp colorOp = VK_BLEND_OP_ADD;
    VkBlendFactor sourceAlpha = VK_BLEND_FACTOR_ONE;
    VkBlendFactor destinationAlpha = VK_BLEND_FACTOR_ZERO;
    VkBlendOp alphaOp = VK_BLEND_OP_ADD;
};

struct PipelineState {
    std::vector<PipelineVertexBinding> bindings;
    std::vector<PipelineVertexAttribute> attributes;
    VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    bool depthTest = false;
    bool depthWrite = false;
    bool stencilTest = false;
    bool depthBoundsTest = false;
    VkCompareOp depthCompare = VK_COMPARE_OP_ALWAYS;
    VkStencilOpState front{};
    VkStencilOpState back{};
    bool blendEnable = false;
    VkBlendFactor sourceColor = VK_BLEND_FACTOR_ONE;
    VkBlendFactor destinationColor = VK_BLEND_FACTOR_ZERO;
    VkBlendOp colorOp = VK_BLEND_OP_ADD;
    VkBlendFactor sourceAlpha = VK_BLEND_FACTOR_ONE;
    VkBlendFactor destinationAlpha = VK_BLEND_FACTOR_ZERO;
    VkBlendOp alphaOp = VK_BLEND_OP_ADD;
    float blendConstants[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    uint32_t colorWriteMask = 0xFu;
    uint32_t colorAttachmentCount = 1;
    /// Per-attachment CB_TARGET_MASK nibbles. Entries beyond the attachment
    /// count are ignored; the default mirrors the single-target mask.
    uint32_t colorWriteMasks[8] = {0xFu, 0xFu, 0xFu, 0xFu,
                                   0xFu, 0xFu, 0xFu, 0xFu};
    /// Independent per-attachment blend parameters. Entries beyond the color
    /// attachment count are ignored. Set differing=false when the device does
    /// not support independent blending.
    PipelineBlendAttachment blendAttachments[8]{};
    bool independentBlend = false;
    uint32_t depthFormat = 0; // VkFormat of the target depth attachment
};

/// Creates graphics pipelines from generated SPIR-V and caches them by the
/// exact guest shader words plus the complete decoded pipeline state. There is
/// intentionally no host shader fallback.
class PipelineCache {
public:
    static std::unique_ptr<PipelineCache> Create(
        VkDevice device, VkRenderPass renderPass, VkExtent2D extent,
        std::string& error);
    static std::unique_ptr<PipelineCache> Create(
        VkDevice device, VkRenderPass renderPass, VkExtent2D extent,
        VkFormat depthFormat, std::string& error);
    ~PipelineCache();

    PipelineCache(const PipelineCache&) = delete;
    PipelineCache& operator=(const PipelineCache&) = delete;

    VkPipeline GetOrCreate(const std::vector<uint32_t>& vertexSpirv,
                           const std::vector<uint32_t>& fragmentSpirv,
                           std::string& error);

    VkPipeline GetOrCreate(const PipelineState& state,
                           const std::vector<uint32_t>& vertexSpirv,
                           const std::vector<uint32_t>& fragmentSpirv,
                           std::string& error);

    VkDescriptorSetLayout DescriptorSetLayout() const { return descriptorLayout_; }
    VkPipelineLayout Layout() const { return layout_; }
    VkFormat DepthFormat() const { return depthFormat_; }

private:
    PipelineCache() = default;

    struct Entry {
        PipelineState state;
        std::vector<uint32_t> vertex;
        std::vector<uint32_t> fragment;
        VkPipeline pipeline = VK_NULL_HANDLE;
    };

    VkDevice device_ = VK_NULL_HANDLE;
    VkRenderPass renderPass_ = VK_NULL_HANDLE;
    VkExtent2D extent_{};
    VkFormat depthFormat_ = VK_FORMAT_UNDEFINED;
    VkDescriptorSetLayout descriptorLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    std::unordered_map<uint64_t, std::vector<Entry>> entries_;
};

} // namespace Layra::Core::Gpu
