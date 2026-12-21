// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "pipeline_cache.h"

#include <cstring>
#include <sstream>

namespace Layra::Core::Gpu {
namespace {

constexpr uint32_t kCombinedImageSamplerCount = 16;
constexpr uint32_t kUniformBufferCount = 8;
constexpr uint32_t kUniformBufferBindingBase = 16;

std::string ResultText(VkResult result) {
    std::ostringstream out;
    out << "VkResult " << static_cast<int>(result);
    return out.str();
}

uint64_t HashWords(const std::vector<uint32_t>& words, uint64_t seed) {
    uint64_t hash = 1469598103934665603ull ^ seed;
    for (uint32_t word : words) {
        hash ^= word;
        hash *= 1099511628211ull;
    }
    return hash;
}

uint64_t HashState(const PipelineState& state, uint64_t hash) {
    auto mix = [&](uint64_t value) {
        hash ^= value;
        hash *= 1099511628211ull;
    };
    for (const auto& binding : state.bindings) {
        mix(binding.binding);
        mix(binding.stride);
        mix(binding.perInstance ? 1 : 0);
    }
    for (const auto& attribute : state.attributes) {
        mix(attribute.location);
        mix(attribute.binding);
        mix(attribute.offset);
        mix(attribute.format);
    }
    mix(static_cast<uint64_t>(state.topology));
    mix(state.depthTest ? 1 : 0);
    mix(state.depthWrite ? 1 : 0);
    mix(state.stencilTest ? 1 : 0);
    mix(state.depthBoundsTest ? 1 : 0);
    mix(static_cast<uint64_t>(state.depthCompare));
    auto mixStencil = [&](const VkStencilOpState& stencil) {
        mix(stencil.failOp);
        mix(stencil.passOp);
        mix(stencil.depthFailOp);
        mix(stencil.compareOp);
        mix(stencil.compareMask);
        mix(stencil.writeMask);
        mix(stencil.reference);
    };
    mixStencil(state.front);
    mixStencil(state.back);
    mix(state.blendEnable ? 1 : 0);
    mix(state.sourceColor);
    mix(state.destinationColor);
    mix(state.colorOp);
    mix(state.sourceAlpha);
    mix(state.destinationAlpha);
    mix(state.alphaOp);
    for (float constant : state.blendConstants) {
        uint32_t bits = 0;
        std::memcpy(&bits, &constant, sizeof(bits));
        mix(bits);
    }
    mix(state.colorWriteMask);
    mix(state.colorAttachmentCount);
    for (uint32_t mask : state.colorWriteMasks) mix(mask);
    mix(state.independentBlend ? 1 : 0);
    for (const auto& attachment : state.blendAttachments) {
        mix(attachment.enable ? 1 : 0);
        mix(attachment.sourceColor);
        mix(attachment.destinationColor);
        mix(attachment.colorOp);
        mix(attachment.sourceAlpha);
        mix(attachment.destinationAlpha);
        mix(attachment.alphaOp);
    }
    mix(state.depthFormat);
    return hash;
}

bool SameState(const PipelineState& a, const PipelineState& b) {
    if (a.bindings.size() != b.bindings.size() ||
        a.attributes.size() != b.attributes.size()) return false;
    for (size_t index = 0; index < a.bindings.size(); ++index) {
        if (a.bindings[index].binding != b.bindings[index].binding ||
            a.bindings[index].stride != b.bindings[index].stride ||
            a.bindings[index].perInstance != b.bindings[index].perInstance) {
            return false;
        }
    }
    for (size_t index = 0; index < a.attributes.size(); ++index) {
        if (a.attributes[index].location != b.attributes[index].location ||
            a.attributes[index].binding != b.attributes[index].binding ||
            a.attributes[index].offset != b.attributes[index].offset ||
            a.attributes[index].format != b.attributes[index].format) {
            return false;
        }
    }
    const bool stencilEqual =
        a.front.failOp == b.front.failOp && a.front.passOp == b.front.passOp &&
        a.front.depthFailOp == b.front.depthFailOp &&
        a.front.compareOp == b.front.compareOp &&
        a.front.compareMask == b.front.compareMask &&
        a.front.writeMask == b.front.writeMask &&
        a.front.reference == b.front.reference &&
        a.back.failOp == b.back.failOp && a.back.passOp == b.back.passOp &&
        a.back.depthFailOp == b.back.depthFailOp &&
        a.back.compareOp == b.back.compareOp &&
        a.back.compareMask == b.back.compareMask &&
        a.back.writeMask == b.back.writeMask &&
        a.back.reference == b.back.reference;
    return a.topology == b.topology && a.depthTest == b.depthTest &&
        a.depthWrite == b.depthWrite && a.stencilTest == b.stencilTest &&
        a.depthBoundsTest == b.depthBoundsTest &&
        a.depthCompare == b.depthCompare && stencilEqual &&
        a.blendEnable == b.blendEnable && a.sourceColor == b.sourceColor &&
        a.destinationColor == b.destinationColor && a.colorOp == b.colorOp &&
        a.sourceAlpha == b.sourceAlpha &&
        a.destinationAlpha == b.destinationAlpha && a.alphaOp == b.alphaOp &&
        std::memcmp(a.blendConstants, b.blendConstants,
                    sizeof(a.blendConstants)) == 0 &&
        a.colorWriteMask == b.colorWriteMask &&
        a.colorAttachmentCount == b.colorAttachmentCount &&
        std::memcmp(a.colorWriteMasks, b.colorWriteMasks,
                    sizeof(a.colorWriteMasks)) == 0 &&
        a.independentBlend == b.independentBlend &&
        [&] {
            for (size_t index = 0; index < 8; ++index) {
                const auto& x = a.blendAttachments[index];
                const auto& y = b.blendAttachments[index];
                if (x.enable != y.enable || x.sourceColor != y.sourceColor ||
                    x.destinationColor != y.destinationColor ||
                    x.colorOp != y.colorOp || x.sourceAlpha != y.sourceAlpha ||
                    x.destinationAlpha != y.destinationAlpha ||
                    x.alphaOp != y.alphaOp) return false;
            }
            return true;
        }() &&
        a.depthFormat == b.depthFormat;
}

VkShaderModule CreateModule(VkDevice device, const std::vector<uint32_t>& words,
                            const char* stage, std::string& error) {
    if (words.empty()) {
        error = std::string(stage) + " SPIR-V module is empty.";
        return VK_NULL_HANDLE;
    }
    if (words[0] != 0x07230203u) {
        error = std::string(stage) + " SPIR-V module has an invalid magic number.";
        return VK_NULL_HANDLE;
    }
    VkShaderModuleCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    info.codeSize = words.size() * sizeof(uint32_t);
    info.pCode = words.data();
    VkShaderModule module = VK_NULL_HANDLE;
    const VkResult result = vkCreateShaderModule(device, &info, nullptr, &module);
    if (result != VK_SUCCESS) {
        error = std::string("vkCreateShaderModule failed for ") + stage +
                ": " + ResultText(result) + ".";
        return VK_NULL_HANDLE;
    }
    return module;
}

} // namespace

std::unique_ptr<PipelineCache> PipelineCache::Create(
    VkDevice device, VkRenderPass renderPass, VkExtent2D extent,
    std::string& error) {
    return Create(device, renderPass, extent, VK_FORMAT_UNDEFINED, error);
}

std::unique_ptr<PipelineCache> PipelineCache::Create(
    VkDevice device, VkRenderPass renderPass, VkExtent2D extent,
    VkFormat depthFormat, std::string& error) {
    error.clear();
    if (device == VK_NULL_HANDLE || renderPass == VK_NULL_HANDLE ||
        extent.width == 0 || extent.height == 0) {
        error = "Pipeline cache requires a device, render pass and non-zero extent.";
        return nullptr;
    }
    auto cache = std::unique_ptr<PipelineCache>(new PipelineCache());
    cache->device_ = device;
    cache->renderPass_ = renderPass;
    cache->extent_ = extent;
    cache->depthFormat_ = depthFormat;

    VkDescriptorSetLayoutBinding bindings[
        kCombinedImageSamplerCount + kUniformBufferCount]{};
    for (uint32_t index = 0; index < kCombinedImageSamplerCount; ++index) {
        bindings[index].binding = index;
        bindings[index].descriptorType =
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[index].descriptorCount = 1;
        bindings[index].stageFlags =
            VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    for (uint32_t index = 0; index < kUniformBufferCount; ++index) {
        VkDescriptorSetLayoutBinding& buffer =
            bindings[kCombinedImageSamplerCount + index];
        buffer.binding = kUniformBufferBindingBase + index;
        buffer.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        buffer.descriptorCount = 1;
        buffer.stageFlags =
            VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    VkDescriptorSetLayoutCreateInfo descriptorInfo{};
    descriptorInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    descriptorInfo.bindingCount =
        kCombinedImageSamplerCount + kUniformBufferCount;
    descriptorInfo.pBindings = bindings;
    VkResult result = vkCreateDescriptorSetLayout(
        device, &descriptorInfo, nullptr, &cache->descriptorLayout_);
    if (result != VK_SUCCESS) {
        error = "vkCreateDescriptorSetLayout failed: " + ResultText(result) + ".";
        return nullptr;
    }

    VkPushConstantRange range{};
    range.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    range.offset = 0;
    range.size = 128;
    VkPipelineLayoutCreateInfo layoutInfo{};
    layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &cache->descriptorLayout_;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &range;
    result = vkCreatePipelineLayout(device, &layoutInfo, nullptr, &cache->layout_);
    if (result != VK_SUCCESS) {
        error = "vkCreatePipelineLayout failed: " + ResultText(result) + ".";
        return nullptr;
    }
    return cache;
}

VkPipeline PipelineCache::GetOrCreate(const std::vector<uint32_t>& vertexSpirv,
                                      const std::vector<uint32_t>& fragmentSpirv,
                                      std::string& error) {
    return GetOrCreate(PipelineState{}, vertexSpirv, fragmentSpirv, error);
}

VkPipeline PipelineCache::GetOrCreate(const PipelineState& state,
                                      const std::vector<uint32_t>& vertexSpirv,
                                      const std::vector<uint32_t>& fragmentSpirv,
                                      std::string& error) {
    error.clear();
    if ((state.depthTest || state.depthWrite || state.stencilTest) &&
        depthFormat_ == VK_FORMAT_UNDEFINED) {
        error = "Guest pipeline requests depth/stencil testing but the target "
                "has no depth attachment.";
        return VK_NULL_HANDLE;
    }
    if (state.depthFormat != 0 &&
        state.depthFormat != static_cast<uint32_t>(depthFormat_)) {
        error = "Guest pipeline depth format does not match the target.";
        return VK_NULL_HANDLE;
    }
    uint64_t hash = HashWords(fragmentSpirv, HashWords(vertexSpirv, 0));
    hash = HashState(state, hash);
    auto& bucket = entries_[hash];
    for (const Entry& entry : bucket) {
        if (entry.vertex == vertexSpirv && entry.fragment == fragmentSpirv &&
            SameState(entry.state, state)) {
            return entry.pipeline;
        }
    }

    const VkShaderModule vertexModule =
        CreateModule(device_, vertexSpirv, "vertex", error);
    if (vertexModule == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    const VkShaderModule fragmentModule =
        CreateModule(device_, fragmentSpirv, "fragment", error);
    if (fragmentModule == VK_NULL_HANDLE) {
        vkDestroyShaderModule(device_, vertexModule, nullptr);
        return VK_NULL_HANDLE;
    }

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertexModule;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragmentModule;
    stages[1].pName = "main";

    std::vector<VkVertexInputBindingDescription> bindings;
    bindings.reserve(state.bindings.size());
    for (const auto& binding : state.bindings) {
        bindings.push_back({binding.binding, binding.stride,
                            binding.perInstance ? VK_VERTEX_INPUT_RATE_INSTANCE
                                                : VK_VERTEX_INPUT_RATE_VERTEX});
    }
    std::vector<VkVertexInputAttributeDescription> attributes;
    attributes.reserve(state.attributes.size());
    for (const auto& attribute : state.attributes) {
        attributes.push_back({attribute.location, attribute.binding,
                              static_cast<VkFormat>(attribute.format),
                              attribute.offset});
    }
    VkPipelineVertexInputStateCreateInfo vertexInput{};
    vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vertexInput.vertexBindingDescriptionCount =
        static_cast<uint32_t>(bindings.size());
    vertexInput.pVertexBindingDescriptions = bindings.data();
    vertexInput.vertexAttributeDescriptionCount =
        static_cast<uint32_t>(attributes.size());
    vertexInput.pVertexAttributeDescriptions = attributes.data();

    VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
    inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    inputAssembly.topology = state.topology;
    inputAssembly.primitiveRestartEnable = VK_FALSE;

    VkViewport viewport{};
    viewport.x = 0.0f;
    viewport.y = 0.0f;
    viewport.width = static_cast<float>(extent_.width);
    viewport.height = static_cast<float>(extent_.height);
    viewport.minDepth = 0.0f;
    viewport.maxDepth = 1.0f;
    VkRect2D scissor{{0, 0}, extent_};
    VkPipelineViewportStateCreateInfo viewportState{};
    viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewportState.viewportCount = 1;
    viewportState.pViewports = &viewport;
    viewportState.scissorCount = 1;
    viewportState.pScissors = &scissor;
    const VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT,
                                            VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamicState{};
    dynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamicState.dynamicStateCount = 2;
    dynamicState.pDynamicStates = dynamicStates;

    VkPipelineRasterizationStateCreateInfo raster{};
    raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    raster.depthClampEnable = VK_FALSE;
    raster.rasterizerDiscardEnable = VK_FALSE;
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.depthBiasEnable = VK_FALSE;
    raster.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo multisample{};
    multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    multisample.sampleShadingEnable = VK_FALSE;

    VkPipelineDepthStencilStateCreateInfo depthStencil{};
    depthStencil.sType =
        VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    depthStencil.depthTestEnable = state.depthTest ? VK_TRUE : VK_FALSE;
    depthStencil.depthWriteEnable = state.depthWrite ? VK_TRUE : VK_FALSE;
    depthStencil.depthCompareOp = state.depthCompare;
    depthStencil.depthBoundsTestEnable =
        state.depthBoundsTest ? VK_TRUE : VK_FALSE;
    depthStencil.stencilTestEnable = state.stencilTest ? VK_TRUE : VK_FALSE;
    depthStencil.front = state.front;
    depthStencil.back = state.back;

    if (state.colorAttachmentCount == 0 || state.colorAttachmentCount > 8) {
        error = "Guest pipeline color attachment count is outside 1..8.";
        vkDestroyShaderModule(device_, fragmentModule, nullptr);
        vkDestroyShaderModule(device_, vertexModule, nullptr);
        return VK_NULL_HANDLE;
    }
    VkPipelineColorBlendAttachmentState blendAttachments[8]{};
    for (uint32_t index = 0; index < state.colorAttachmentCount; ++index) {
        VkPipelineColorBlendAttachmentState& attachment = blendAttachments[index];
        const PipelineBlendAttachment& source = state.blendAttachments[index];
        attachment.blendEnable = source.enable ? VK_TRUE : VK_FALSE;
        attachment.srcColorBlendFactor = source.sourceColor;
        attachment.dstColorBlendFactor = source.destinationColor;
        attachment.colorBlendOp = source.colorOp;
        attachment.srcAlphaBlendFactor = source.sourceAlpha;
        attachment.dstAlphaBlendFactor = source.destinationAlpha;
        attachment.alphaBlendOp = source.alphaOp;
        attachment.colorWriteMask = state.colorWriteMasks[index];
    }
    VkPipelineColorBlendStateCreateInfo colorBlend{};
    colorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    colorBlend.logicOpEnable = VK_FALSE;
    colorBlend.attachmentCount = state.colorAttachmentCount;
    colorBlend.pAttachments = blendAttachments;
    std::memcpy(colorBlend.blendConstants, state.blendConstants,
                sizeof(colorBlend.blendConstants));

    VkGraphicsPipelineCreateInfo pipelineInfo{};
    pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pipelineInfo.stageCount = 2;
    pipelineInfo.pStages = stages;
    pipelineInfo.pVertexInputState = &vertexInput;
    pipelineInfo.pInputAssemblyState = &inputAssembly;
    pipelineInfo.pViewportState = &viewportState;
    pipelineInfo.pDynamicState = &dynamicState;
    pipelineInfo.pRasterizationState = &raster;
    pipelineInfo.pMultisampleState = &multisample;
    pipelineInfo.pDepthStencilState = &depthStencil;
    pipelineInfo.pColorBlendState = &colorBlend;
    pipelineInfo.layout = layout_;
    pipelineInfo.renderPass = renderPass_;
    pipelineInfo.subpass = 0;

    VkPipeline pipeline = VK_NULL_HANDLE;
    const VkResult result = vkCreateGraphicsPipelines(
        device_, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipeline);
    vkDestroyShaderModule(device_, fragmentModule, nullptr);
    vkDestroyShaderModule(device_, vertexModule, nullptr);
    if (result != VK_SUCCESS) {
        error = "vkCreateGraphicsPipelines failed: " + ResultText(result) + ".";
        return VK_NULL_HANDLE;
    }

    Entry entry;
    entry.state = state;
    entry.vertex = vertexSpirv;
    entry.fragment = fragmentSpirv;
    entry.pipeline = pipeline;
    bucket.push_back(std::move(entry));
    return pipeline;
}

PipelineCache::~PipelineCache() {
    if (device_ == VK_NULL_HANDLE) return;
    for (auto& [hash, bucket] : entries_) {
        (void)hash;
        for (Entry& entry : bucket) {
            if (entry.pipeline != VK_NULL_HANDLE) {
                vkDestroyPipeline(device_, entry.pipeline, nullptr);
            }
        }
    }
    if (layout_ != VK_NULL_HANDLE) vkDestroyPipelineLayout(device_, layout_, nullptr);
    if (descriptorLayout_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(device_, descriptorLayout_, nullptr);
    }
}

} // namespace Layra::Core::Gpu
