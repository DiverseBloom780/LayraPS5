// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu_executor.h"

#include "agc/agc_registers.h"
#include "buffer/buffer_descriptor.h"
#include "gpu_memory.h"
#include "shader/gcn_ir.h"
#include "shader/shader_translator.h"
#include "shader/spirv_builder.h"
#include "texture/texture_descriptor.h"
#include "vulkan/offscreen_target.h"
#include "vulkan/pipeline_cache.h"
#include "vulkan/texture_upload_cache.h"
#include "vulkan/vulkan_context.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <list>
#include <map>
#include <memory>
#include <sstream>
#include <tuple>

namespace Layra::Core::Gpu {
namespace {

constexpr uint32_t kMaxVertices = 65536;
constexpr uint32_t kMaxInstances = 256;
constexpr uint64_t kMaxVertexUploadBytes = 64ull * 1024ull * 1024ull;

std::string ResultText(VkResult result) {
    std::ostringstream out;
    out << "VkResult " << static_cast<int>(result);
    return out.str();
}

struct HostBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
};

struct TextureResource {
    uint32_t binding = 0;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    // False for cache-owned textures; their lifetime belongs to the upload
    // cache rather than this submission.
    bool owned = true;
};

void DestroyTextureHandles(VkDevice device, TextureResource& texture) {
    if (device == VK_NULL_HANDLE) return;
    if (texture.sampler != VK_NULL_HANDLE) vkDestroySampler(device, texture.sampler, nullptr);
    if (texture.view != VK_NULL_HANDLE) vkDestroyImageView(device, texture.view, nullptr);
    if (texture.image != VK_NULL_HANDLE) vkDestroyImage(device, texture.image, nullptr);
    if (texture.memory != VK_NULL_HANDLE) vkFreeMemory(device, texture.memory, nullptr);
    texture = {};
}

// A failed upload can leave the queue using the image. Keep the texture alive
// until a successful device-idle wait instead of destroying it under the GPU.
void DestroyTextureAfterQueue(VulkanContext& context, TextureResource& texture,
                              bool queueUnsafe) {
    if (texture.image == VK_NULL_HANDLE && texture.memory == VK_NULL_HANDLE &&
        texture.view == VK_NULL_HANDLE && texture.sampler == VK_NULL_HANDLE) {
        texture = {};
        return;
    }
    if (queueUnsafe) {
        const VkDevice device = context.Device();
        context.DeferCleanup([device, texture]() mutable {
            DestroyTextureHandles(device, texture);
        });
        texture = {};
    } else {
        DestroyTextureHandles(context.Device(), texture);
    }
}

struct SubmissionResources {
    VkDevice device = VK_NULL_HANDLE;
    std::vector<HostBuffer> vertexBuffers;
    std::vector<uint32_t> vertexBindings;
    std::vector<HostBuffer> staging;
    HostBuffer indices;
    std::vector<HostBuffer> uniformBuffers;
    std::vector<uint32_t> uniformBindings;
    std::vector<TextureResource> textures;
    VkDescriptorPool descriptorPool = VK_NULL_HANDLE;

    void Destroy() {
        if (device == VK_NULL_HANDLE) return;
        for (TextureResource& texture : textures) {
            if (!texture.owned) continue;
            DestroyTextureHandles(device, texture);
        }
        textures.clear();
        auto destroyBuffer = [&](HostBuffer& buffer) {
            if (buffer.buffer != VK_NULL_HANDLE) {
                vkDestroyBuffer(device, buffer.buffer, nullptr);
            }
            if (buffer.memory != VK_NULL_HANDLE) {
                vkFreeMemory(device, buffer.memory, nullptr);
            }
            buffer = {};
        };
        for (HostBuffer& buffer : vertexBuffers) destroyBuffer(buffer);
        for (HostBuffer& buffer : staging) destroyBuffer(buffer);
        for (HostBuffer& buffer : uniformBuffers) destroyBuffer(buffer);
        destroyBuffer(indices);
        if (descriptorPool != VK_NULL_HANDLE) {
            vkDestroyDescriptorPool(device, descriptorPool, nullptr);
        }
        descriptorPool = VK_NULL_HANDLE;
        device = VK_NULL_HANDLE;
    }
};

uint32_t FindMemoryType(VkPhysicalDevice physicalDevice, uint32_t bits,
                        VkMemoryPropertyFlags properties, std::string& error) {
    VkPhysicalDeviceMemoryProperties memory{};
    vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memory);
    for (uint32_t index = 0; index < memory.memoryTypeCount; ++index) {
        if ((bits & (1u << index)) != 0 &&
            (memory.memoryTypes[index].propertyFlags & properties) == properties) {
            return index;
        }
    }
    error = "No Vulkan memory type satisfies the requested properties.";
    return UINT32_MAX;
}

bool CreateHostBuffer(VkPhysicalDevice physicalDevice, VkDevice device,
                      const void* data, size_t byteSize,
                      VkBufferUsageFlags usage, HostBuffer& out,
                      std::string& error) {
    out = {};
    if (data == nullptr || byteSize == 0) {
        error = "Host buffer upload was empty.";
        return false;
    }
    VkBufferCreateInfo bufferInfo{};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = byteSize;
    bufferInfo.usage = usage;
    bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkResult result = vkCreateBuffer(device, &bufferInfo, nullptr, &out.buffer);
    if (result != VK_SUCCESS) {
        error = "vkCreateBuffer failed: " + ResultText(result) + ".";
        return false;
    }
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(device, out.buffer, &requirements);
    const uint32_t memoryType = FindMemoryType(
        physicalDevice, requirements.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        error);
    if (memoryType == UINT32_MAX) {
        vkDestroyBuffer(device, out.buffer, nullptr);
        out.buffer = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryAllocateInfo allocate{};
    allocate.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = memoryType;
    result = vkAllocateMemory(device, &allocate, nullptr, &out.memory);
    if (result != VK_SUCCESS) {
        vkDestroyBuffer(device, out.buffer, nullptr);
        out.buffer = VK_NULL_HANDLE;
        error = "vkAllocateMemory failed: " + ResultText(result) + ".";
        return false;
    }
    result = vkBindBufferMemory(device, out.buffer, out.memory, 0);
    if (result != VK_SUCCESS) {
        vkDestroyBuffer(device, out.buffer, nullptr);
        vkFreeMemory(device, out.memory, nullptr);
        out = {};
        error = "vkBindBufferMemory failed: " + ResultText(result) + ".";
        return false;
    }
    void* mapped = nullptr;
    result = vkMapMemory(device, out.memory, 0, byteSize, 0, &mapped);
    if (result != VK_SUCCESS) {
        vkDestroyBuffer(device, out.buffer, nullptr);
        vkFreeMemory(device, out.memory, nullptr);
        out = {};
        error = "vkMapMemory failed: " + ResultText(result) + ".";
        return false;
    }
    std::memcpy(mapped, data, byteSize);
    vkUnmapMemory(device, out.memory);
    out.size = byteSize;
    return true;
}

bool IsCancelled(const GpuExecutionOptions& options) {
    return options.cancellationToken &&
           options.cancellationToken->load(std::memory_order_acquire);
}

bool WaitForFence(VkDevice device, VkFence fence,
                  const GpuExecutionOptions& options,
                  GpuExecutionResult& result, std::string& error) {
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(options.fenceTimeoutMs == 0 ? 30000
                                                              : options.fenceTimeoutMs);
    bool cancelSeen = false;
    while (true) {
        if (IsCancelled(options)) cancelSeen = true;
        const VkResult wait = vkWaitForFences(device, 1, &fence, VK_TRUE,
                                              std::chrono::milliseconds(50).count() * 1000000ULL);
        if (wait == VK_SUCCESS) {
            result.cancelled = cancelSeen;
            return true;
        }
        if (wait == VK_ERROR_DEVICE_LOST) {
            result.deviceLost = true;
            result.queueUnsafe = true;
            result.cancelled = cancelSeen;
            error = "Vulkan device was lost while waiting for the graphics submission.";
            return false;
        }
        if (wait != VK_TIMEOUT) {
            result.queueUnsafe = true;
            result.cancelled = cancelSeen;
            error = "vkWaitForFences failed: " + ResultText(wait) + ".";
            return false;
        }
        if (cancelSeen && std::chrono::steady_clock::now() >= deadline) {
            result.timedOut = true;
            result.queueUnsafe = true;
            result.cancelled = true;
            error = "Graphics submission did not complete after cancellation within the fence timeout.";
            return false;
        }
        if (!cancelSeen && std::chrono::steady_clock::now() >= deadline) {
            result.timedOut = true;
            result.queueUnsafe = true;
            error = "Graphics submission fence timed out; queue-owned resources were retained.";
            return false;
        }
    }
}

bool MapTopology(uint32_t primitive, VkPrimitiveTopology& topology,
                 std::string& error) {
    switch (primitive) {
    case 0: topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; return true;
    case 1: topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; return true;
    case 2: topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; return true;
    case 3: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; return true;
    case 4: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; return true;
    default:
        error = "VGT_PRIMITIVE_TYPE " + std::to_string(primitive) +
                " has no modeled Vulkan topology (fan/rect/quad forms are not supported).";
        return false;
    }
}

bool MapBlendFactor(uint32_t factor, VkBlendFactor& mapped) {
    switch (factor) {
    case 0: mapped = VK_BLEND_FACTOR_ZERO; return true;
    case 1: mapped = VK_BLEND_FACTOR_ONE; return true;
    case 2: mapped = VK_BLEND_FACTOR_SRC_COLOR; return true;
    case 3: mapped = VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR; return true;
    case 4: mapped = VK_BLEND_FACTOR_SRC_ALPHA; return true;
    case 5: mapped = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; return true;
    case 6: mapped = VK_BLEND_FACTOR_DST_ALPHA; return true;
    case 7: mapped = VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA; return true;
    case 8: mapped = VK_BLEND_FACTOR_DST_COLOR; return true;
    case 9: mapped = VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR; return true;
    case 10: mapped = VK_BLEND_FACTOR_SRC_ALPHA_SATURATE; return true;
    case 11: mapped = VK_BLEND_FACTOR_CONSTANT_COLOR; return true;
    case 12: mapped = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR; return true;
    // 13-16 are dual-source SRC1 factors and are rejected below because this
    // slice never emits a second fragment colour.
    case 17: mapped = VK_BLEND_FACTOR_CONSTANT_ALPHA; return true;
    case 18: mapped = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA; return true;
    default: return false;
    }
}

bool MapBlendOp(uint32_t op, VkBlendOp& mapped) {
    switch (op) {
    case 0: mapped = VK_BLEND_OP_ADD; return true;
    case 1: mapped = VK_BLEND_OP_SUBTRACT; return true;
    case 2: mapped = VK_BLEND_OP_MIN; return true;
    case 3: mapped = VK_BLEND_OP_MAX; return true;
    case 4: mapped = VK_BLEND_OP_REVERSE_SUBTRACT; return true;
    default: return false;
    }
}

VkStencilOp MapStencilOp(AgcStencilOp op) {
    switch (op) {
    case AgcStencilOp::Keep: return VK_STENCIL_OP_KEEP;
    case AgcStencilOp::Zero: return VK_STENCIL_OP_ZERO;
    case AgcStencilOp::Replace: return VK_STENCIL_OP_REPLACE;
    case AgcStencilOp::IncrementClamp: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case AgcStencilOp::DecrementClamp: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case AgcStencilOp::Invert: return VK_STENCIL_OP_INVERT;
    case AgcStencilOp::IncrementWrap: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case AgcStencilOp::DecrementWrap: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    }
    return VK_STENCIL_OP_KEEP;
}

VkCompareOp MapCompare(AgcCompareFunc compare) {
    return static_cast<VkCompareOp>(compare);
}

void FillStencilFace(const AgcStencilFaceState& source, VkStencilOpState& target) {
    target.failOp = MapStencilOp(source.failOp);
    target.passOp = MapStencilOp(source.passOp);
    target.depthFailOp = MapStencilOp(source.depthFailOp);
    target.compareOp = MapCompare(source.compare);
    target.compareMask = source.compareMask;
    target.writeMask = source.writeMask;
    target.reference = source.reference;
}

VkFormat DepthVkFormat(const AgcDepthState& depth, const AgcStencilState& stencil) {
    if (!depth.valid) return VK_FORMAT_UNDEFINED;
    if (stencil.enabled || depth.StencilFormatD24S8()) {
        // Z32 depth must not be silently narrowed to 24 bits when stencil is
        // also enabled; use the combined 32-bit depth + 8-bit stencil format.
        return depth.Format() == 3 ? VK_FORMAT_D32_SFLOAT_S8_UINT
                                   : VK_FORMAT_D24_UNORM_S8_UINT;
    }
    if (depth.Format() == 3) return VK_FORMAT_D32_SFLOAT;
    if (depth.Format() == 1) return VK_FORMAT_D16_UNORM;
    return VK_FORMAT_UNDEFINED;
}

bool TransitionTexture(VulkanContext& context, VkCommandBuffer commandBuffer,
                       VkImage image, VkImageLayout oldLayout,
                       VkImageLayout newLayout, VkPipelineStageFlags sourceStage,
                       VkPipelineStageFlags destinationStage,
                       VkAccessFlags sourceAccess, VkAccessFlags destinationAccess) {
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.oldLayout = oldLayout;
    barrier.newLayout = newLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.baseMipLevel = 0;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.baseArrayLayer = 0;
    barrier.subresourceRange.layerCount = 1;
    barrier.srcAccessMask = sourceAccess;
    barrier.dstAccessMask = destinationAccess;
    vkCmdPipelineBarrier(commandBuffer, sourceStage, destinationStage, 0,
                         0, nullptr, 0, nullptr, 1, &barrier);
    (void)context;
    return true;
}

bool UploadTexture(VulkanContext& context, TextureResource& texture,
                   uint32_t width, uint32_t height, const std::vector<uint8_t>& pixels,
                   std::string& error, bool& queueUnsafe,
                   const std::atomic_bool* cancellation = nullptr,
                   uint32_t fenceTimeoutMs = 30000) {
    queueUnsafe = false;
    const VkDevice device = context.Device();
    HostBuffer staging;
    if (!CreateHostBuffer(context.PhysicalDevice(), device, pixels.data(),
                          pixels.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                          staging, error)) {
        return false;
    }
    auto destroyStaging = [&]() {
        if (staging.buffer != VK_NULL_HANDLE) vkDestroyBuffer(device, staging.buffer, nullptr);
        if (staging.memory != VK_NULL_HANDLE) vkFreeMemory(device, staging.memory, nullptr);
        staging = {};
    };
    VkCommandBufferAllocateInfo allocate{};
    allocate.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocate.commandPool = context.CommandPool();
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    VkResult result = vkAllocateCommandBuffers(device, &allocate, &commandBuffer);
    if (result != VK_SUCCESS) {
        destroyStaging();
        error = "vkAllocateCommandBuffers for texture upload failed: " +
                ResultText(result) + ".";
        return false;
    }
    const VkCommandPool commandPool = context.CommandPool();
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    result = vkBeginCommandBuffer(commandBuffer, &begin);
    if (result != VK_SUCCESS) {
        vkFreeCommandBuffers(device, commandPool, 1, &commandBuffer);
        destroyStaging();
        error = "vkBeginCommandBuffer for texture upload failed: " +
                ResultText(result) + ".";
        return false;
    }
    TransitionTexture(context, commandBuffer, texture.image,
                      VK_IMAGE_LAYOUT_UNDEFINED,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                      VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                      VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = 0;
    region.imageSubresource.baseArrayLayer = 0;
    region.imageSubresource.layerCount = 1;
    region.imageOffset = {0, 0, 0};
    region.imageExtent = {width, height, 1};
    vkCmdCopyBufferToImage(commandBuffer, staging.buffer, texture.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    TransitionTexture(context, commandBuffer, texture.image,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                      VK_PIPELINE_STAGE_TRANSFER_BIT,
                      VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                          VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                      VK_ACCESS_TRANSFER_WRITE_BIT,
                      VK_ACCESS_SHADER_READ_BIT);
    result = vkEndCommandBuffer(commandBuffer);
    if (result != VK_SUCCESS) {
        vkFreeCommandBuffers(device, commandPool, 1, &commandBuffer);
        destroyStaging();
        error = "vkEndCommandBuffer for texture upload failed: " +
                ResultText(result) + ".";
        return false;
    }
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    result = vkCreateFence(device, &fenceInfo, nullptr, &fence);
    if (result != VK_SUCCESS) {
        vkFreeCommandBuffers(device, commandPool, 1, &commandBuffer);
        destroyStaging();
        error = "vkCreateFence for texture upload failed: " + ResultText(result) + ".";
        return false;
    }
    // A failed submit or a fence that never signals can leave the driver
    // holding the command buffer, fence and staging buffer. Retain all three
    // until a successful device-idle wait instead of destroying them early.
    auto deferUploadResources = [&]() {
        context.DeferCleanup([device, commandPool, commandBuffer, fence, staging] {
            if (fence != VK_NULL_HANDLE) vkDestroyFence(device, fence, nullptr);
            if (commandBuffer != VK_NULL_HANDLE)
                vkFreeCommandBuffers(device, commandPool, 1, &commandBuffer);
            if (staging.buffer != VK_NULL_HANDLE)
                vkDestroyBuffer(device, staging.buffer, nullptr);
            if (staging.memory != VK_NULL_HANDLE)
                vkFreeMemory(device, staging.memory, nullptr);
        });
        staging = {};
        commandBuffer = VK_NULL_HANDLE;
        fence = VK_NULL_HANDLE;
    };
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &commandBuffer;
    result = vkQueueSubmit(context.Queue(), 1, &submit, fence);
    if (result != VK_SUCCESS) {
        queueUnsafe = true;
        deferUploadResources();
        error = "Texture upload submission failed: " + ResultText(result) + ".";
        return false;
    }
    bool cancelSeen = false;
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(fenceTimeoutMs == 0 ? 30000 : fenceTimeoutMs);
    while (true) {
        if (cancellation && cancellation->load(std::memory_order_acquire)) cancelSeen = true;
        result = vkWaitForFences(device, 1, &fence, VK_TRUE,
                                 std::chrono::milliseconds(50).count() * 1000000ULL);
        if (result == VK_SUCCESS) break;
        if (result == VK_TIMEOUT && std::chrono::steady_clock::now() < deadline) continue;
        break;
    }
    if (result != VK_SUCCESS) {
        queueUnsafe = true;
        deferUploadResources();
        if (result == VK_ERROR_DEVICE_LOST) {
            error = "Texture upload lost the Vulkan device.";
        } else if (result == VK_TIMEOUT && cancelSeen) {
            error = "Texture upload was cancelled before completion; queue-owned resources were retained.";
        } else if (result == VK_TIMEOUT) {
            error = "Texture upload fence timed out; queue-owned resources were retained.";
        } else {
            error = "Texture upload fence failed: " + ResultText(result) + ".";
        }
        return false;
    }
    vkDestroyFence(device, fence, nullptr);
    vkFreeCommandBuffers(device, commandPool, 1, &commandBuffer);
    destroyStaging();
    return true;
}

VkFormat TextureVkFormat(const AgcTextureDescriptor& descriptor) {
    switch (descriptor.format) {
    case 56:
        return descriptor.bgraSwap ? VK_FORMAT_B8G8R8A8_UNORM
                                   : VK_FORMAT_R8G8B8A8_UNORM;
    case 1: return VK_FORMAT_R8_UNORM;
    default: return VK_FORMAT_UNDEFINED;
    }
}

bool CreateTexture(VulkanContext& context, const AgcTextureDescriptor& descriptor,
                   const AgcSamplerDescriptor& sampler, uint32_t binding,
                   TextureResource& texture, std::string& error,
                   bool& queueUnsafe) {
    queueUnsafe = false;
    texture = {};
    texture.binding = binding;
    AgcTextureFormatInfo formatInfo;
    std::string formatError;
    if (!LookupTextureFormat(descriptor.format, formatInfo, formatError)) {
        error = formatError;
        return false;
    }
    const uint32_t bytesPerPixel = formatInfo.bytesPerPixel;
    const VkFormat format = TextureVkFormat(descriptor);
    (void)bytesPerPixel;
    if (format == VK_FORMAT_UNDEFINED) {
        error = "texture format " + std::string(formatInfo.name) +
                " has no Vulkan mapping.";
        return false;
    }
    VkImageCreateInfo imageInfo{};
    imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = format;
    imageInfo.extent = {descriptor.width, descriptor.height, 1};
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult result = vkCreateImage(context.Device(), &imageInfo, nullptr,
                                    &texture.image);
    if (result != VK_SUCCESS) {
        error = "vkCreateImage for texture failed: " + ResultText(result) + ".";
        return false;
    }
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(context.Device(), texture.image, &requirements);
    const uint32_t memoryType = FindMemoryType(
        context.PhysicalDevice(), requirements.memoryTypeBits,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, error);
    if (memoryType == UINT32_MAX) {
        DestroyTextureHandles(context.Device(), texture);
        return false;
    }
    VkMemoryAllocateInfo allocation{};
    allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = memoryType;
    result = vkAllocateMemory(context.Device(), &allocation, nullptr,
                              &texture.memory);
    if (result != VK_SUCCESS) {
        error = "vkAllocateMemory for texture failed: " + ResultText(result) + ".";
        DestroyTextureHandles(context.Device(), texture);
        return false;
    }
    result = vkBindImageMemory(context.Device(), texture.image, texture.memory, 0);
    if (result != VK_SUCCESS) {
        error = "vkBindImageMemory for texture failed: " + ResultText(result) + ".";
        DestroyTextureHandles(context.Device(), texture);
        return false;
    }
    VkImageViewCreateInfo viewInfo{};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = texture.image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = format;
    viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.subresourceRange.baseMipLevel = 0;
    viewInfo.subresourceRange.levelCount = 1;
    viewInfo.subresourceRange.baseArrayLayer = 0;
    viewInfo.subresourceRange.layerCount = 1;
    result = vkCreateImageView(context.Device(), &viewInfo, nullptr,
                               &texture.view);
    if (result != VK_SUCCESS) {
        error = "vkCreateImageView for texture failed: " + ResultText(result) + ".";
        DestroyTextureHandles(context.Device(), texture);
        return false;
    }
    VkSamplerCreateInfo samplerInfo{};
    samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    auto addressMode = [](uint32_t mode) {
        return mode == 1 ? VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT
                         : (mode == 2 ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE
                                      : VK_SAMPLER_ADDRESS_MODE_REPEAT);
    };
    samplerInfo.addressModeU = addressMode(sampler.clampX);
    samplerInfo.addressModeV = addressMode(sampler.clampY);
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.magFilter = sampler.magFilter == 1 ? VK_FILTER_LINEAR
                                                   : VK_FILTER_NEAREST;
    samplerInfo.minFilter = sampler.minFilter == 1 ? VK_FILTER_LINEAR
                                                   : VK_FILTER_NEAREST;
    samplerInfo.mipmapMode = sampler.mipFilter == 1 ? VK_SAMPLER_MIPMAP_MODE_LINEAR
                                                    : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samplerInfo.minLod = sampler.minLod;
    samplerInfo.maxLod = sampler.maxLod;
    samplerInfo.maxAnisotropy = 1.0f;
    result = vkCreateSampler(context.Device(), &samplerInfo, nullptr,
                             &texture.sampler);
    if (result != VK_SUCCESS) {
        error = "vkCreateSampler failed: " + ResultText(result) + ".";
        DestroyTextureHandles(context.Device(), texture);
        return false;
    }
    return true;
}

bool BuildBufferResources(Memory::IVirtualMemory& memory, VulkanContext& context,
                          const SpirvModule& module,
                          const AgcShaderUserData& userData,
                          SubmissionResources& resources, std::string& error) {
    GuestGpuMemory gpuMemory(memory);
    for (const ShaderBufferBinding& binding : module.buffers) {
        if (!binding.uniform) {
            error = "Only shader-visible uniform buffers are supported in this slice.";
            return false;
        }
        if (binding.baseSgpr + 3u >= userData.words.size()) {
            error = "Uniform buffer V# is not wholly inside guest user data.";
            return false;
        }
        AgcBufferDescriptor descriptor;
        if (!DecodeBufferDescriptor(userData.words.data() + binding.baseSgpr,
                                    descriptor, error)) {
            error = "Uniform buffer " + std::to_string(binding.binding) + ": " + error;
            return false;
        }
        constexpr uint64_t kUniformWindowBytes = 64ull * 1024ull;
        if (descriptor.sizeBytes > kUniformWindowBytes) {
            error = "Uniform buffer " + std::to_string(binding.binding) +
                    " exceeds the 64 KiB shader-visible uniform window.";
            return false;
        }
        const uint64_t requiredBytes =
            (static_cast<uint64_t>(binding.maximumLoadDword) + 1ull) * 4ull;
        if (descriptor.sizeBytes < requiredBytes) {
            error = "Uniform buffer " + std::to_string(binding.binding) +
                    " is smaller than the shader's S_LOAD_DWORD offset.";
            return false;
        }
        std::vector<uint8_t> bytes;
        if (!gpuMemory.ReadBytes(descriptor.baseAddress,
                                 static_cast<size_t>(descriptor.sizeBytes),
                                 bytes, error)) {
            error = "Uniform buffer " + std::to_string(binding.binding) +
                    " is not readable: " + error;
            return false;
        }
        HostBuffer host;
        if (!CreateHostBuffer(context.PhysicalDevice(), context.Device(),
                              bytes.data(), bytes.size(),
                              VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, host, error)) {
            error = "Uniform buffer upload failed: " + error;
            return false;
        }
        resources.uniformBuffers.push_back(host);
        resources.uniformBindings.push_back(binding.binding);
    }
    return true;
}

bool BuildTextureResources(Memory::IVirtualMemory& memory, VulkanContext& context,
                           const SpirvModule& module, const AgcShaderUserData& userData,
                           SubmissionResources& resources,
                           GpuExecutionResult& result, std::string& error,
                           TextureUploadCache* textureCache,
                           const std::atomic_bool* cancellation = nullptr,
                           uint32_t fenceTimeoutMs = 30000) {
    GuestGpuMemory guest(memory);
    for (const ShaderImageBinding& image : module.images) {
        if (!userData.valid) {
            error = "guest shader samples a texture but no shader user data is configured.";
            return false;
        }
        if (image.srsrc + 8 > 32 || image.ssamp + 4 > 32) {
            error = "texture/sampler descriptor index is outside the 32-dword user data.";
            return false;
        }
        AgcTextureDescriptor descriptor;
        if (!DecodeTextureDescriptor(&userData.words[image.srsrc], descriptor,
                                     error)) {
            return false;
        }
        AgcSamplerDescriptor sampler;
        if (!DecodeSamplerDescriptor(&userData.words[image.ssamp], sampler,
                                     error)) {
            return false;
        }
        AgcTextureFormatInfo formatInfo;
        if (!LookupTextureFormat(descriptor.format, formatInfo, error)) return false;
        const uint32_t bytesPerPixel = formatInfo.bytesPerPixel;
        uint64_t sourceSize = 0;
        if (descriptor.tileMode == 0) {
            sourceSize = static_cast<uint64_t>(descriptor.width) *
                         descriptor.height * bytesPerPixel;
        } else if (descriptor.tileMode == 5) {
            const uint64_t tilesX = (descriptor.width + 31ull) / 32ull;
            const uint64_t tilesY = (descriptor.height + 31ull) / 32ull;
            sourceSize = tilesX * tilesY * 4096ull;
        } else if (descriptor.tileMode == 9) {
            const uint64_t tilesX = (descriptor.width + 127ull) / 128ull;
            const uint64_t tilesY = (descriptor.height + 127ull) / 128ull;
            sourceSize = tilesX * tilesY * 65536ull;
        }
        if (sourceSize == 0 || sourceSize > 256ull * 1024ull * 1024ull) {
            error = "texture source span is outside the 256 MiB limit.";
            return false;
        }
        std::vector<uint8_t> source;
        if (!guest.ReadBytes(descriptor.baseAddress,
                             static_cast<size_t>(sourceSize), source, error)) {
            error = "guest texture is not readable: " + error;
            return false;
        }
        std::vector<uint8_t> linear;
        if (!DetileTexture(source.data(), source.size(), descriptor.width,
                           descriptor.height, bytesPerPixel,
                           descriptor.tileMode, linear, error)) {
            error = "guest texture detile failed: " + error;
            return false;
        }
        TextureResource texture;
        bool queueUnsafe = false;
        if (textureCache) {
            CachedTexture cached;
            if (!textureCache->Acquire(descriptor, sampler, linear, cached, error,
                                       queueUnsafe, cancellation, fenceTimeoutMs)) {
                result.queueUnsafe = result.queueUnsafe || queueUnsafe;
                return false;
            }
            texture.binding = image.binding;
            texture.image = reinterpret_cast<VkImage>(cached.image);
            texture.memory = reinterpret_cast<VkDeviceMemory>(cached.memory);
            texture.view = reinterpret_cast<VkImageView>(cached.view);
            texture.sampler = reinterpret_cast<VkSampler>(cached.sampler);
            texture.owned = false;
        } else {
            if (!CreateTexture(context, descriptor, sampler, image.binding, texture,
                               error, queueUnsafe)) {
                result.queueUnsafe = result.queueUnsafe || queueUnsafe;
                DestroyTextureHandles(context.Device(), texture);
                return false;
            }
            if (!UploadTexture(context, texture, descriptor.width, descriptor.height,
                               linear, error, queueUnsafe, cancellation, fenceTimeoutMs)) {
                result.queueUnsafe = result.queueUnsafe || queueUnsafe;
                DestroyTextureAfterQueue(context, texture, queueUnsafe);
                return false;
            }
        }
        resources.textures.push_back(texture);
        ++result.textureCount;
    }
    return true;
}

} // namespace

struct TextureUploadCache::Impl {
    struct Key {
        uint64_t baseAddress = 0;
        uint64_t contentHash = 0;
        uint32_t format = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t tileMode = 0;
        uint32_t type = 0;
        uint32_t bgraSwap = 0;
        uint32_t samplerWords[4]{};

        bool operator<(const Key& other) const {
            return std::tie(baseAddress, contentHash, format, width, height,
                            tileMode, type, bgraSwap, samplerWords[0],
                            samplerWords[1], samplerWords[2], samplerWords[3]) <
                   std::tie(other.baseAddress, other.contentHash, other.format,
                            other.width, other.height, other.tileMode, other.type,
                            other.bgraSwap, other.samplerWords[0],
                            other.samplerWords[1], other.samplerWords[2],
                            other.samplerWords[3]);
        }
    };

    struct Entry {
        TextureResource texture;
        size_t bytes = 0;
    };

    VulkanContext* context = nullptr;
    size_t maxEntries = 64;
    size_t maxBytes = 128ull * 1024ull * 1024ull;
    std::map<Key, Entry> entries;
    std::list<Key> lru;
    std::map<Key, std::list<Key>::iterator> positions;
    TextureCacheStats stats;

    void DestroyEntry(Entry& entry) {
        const VkDevice device = context ? context->Device() : VK_NULL_HANDLE;
        if (device == VK_NULL_HANDLE) return;
        DestroyTextureHandles(device, entry.texture);
        entry = {};
    }

    void Erase(std::map<Key, Entry>::iterator it) {
        const Key key = it->first;
        auto position = positions.find(key);
        if (position != positions.end()) {
            lru.erase(position->second);
            positions.erase(position);
        }
        stats.residentBytes -= std::min(stats.residentBytes,
                                        static_cast<uint64_t>(it->second.bytes));
        if (stats.residentEntries > 0) --stats.residentEntries;
        DestroyEntry(it->second);
        entries.erase(it);
    }

    static uint64_t HashBytes(const std::vector<uint8_t>& pixels) {
        uint64_t hash = 1469598103934665603ull;
        for (uint8_t byte : pixels) {
            hash ^= byte;
            hash *= 1099511628211ull;
        }
        return hash;
    }
};

TextureUploadCache::TextureUploadCache(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

TextureUploadCache::~TextureUploadCache() {
    Clear();
}

std::unique_ptr<TextureUploadCache> TextureUploadCache::Create(
    VulkanContext& context, size_t maxEntries, size_t maxBytes,
    std::string& error) {
    if (context.Device() == VK_NULL_HANDLE) {
        error = "Texture upload cache requires a live Vulkan device.";
        return nullptr;
    }
    auto impl = std::make_unique<Impl>();
    impl->context = &context;
    impl->maxEntries = std::max<size_t>(1, maxEntries);
    impl->maxBytes = std::max<size_t>(1, maxBytes);
    return std::unique_ptr<TextureUploadCache>(new TextureUploadCache(std::move(impl)));
}

bool TextureUploadCache::Acquire(const AgcTextureDescriptor& descriptor,
                                 const AgcSamplerDescriptor& sampler,
                                 const std::vector<uint8_t>& pixels,
                                 CachedTexture& texture, std::string& error,
                                 bool& queueUnsafe,
                                 const std::atomic_bool* cancellation,
                                 uint32_t fenceTimeoutMs) {
    queueUnsafe = false;
    texture = {};
    if (!impl_ || !impl_->context || impl_->context->Device() == VK_NULL_HANDLE) {
        error = "Texture upload cache has no live device.";
        return false;
    }
    Impl::Key key;
    key.baseAddress = descriptor.baseAddress;
    key.contentHash = Impl::HashBytes(pixels);
    key.format = descriptor.format;
    key.width = descriptor.width;
    key.height = descriptor.height;
    key.tileMode = descriptor.tileMode;
    key.type = descriptor.type;
    key.bgraSwap = descriptor.bgraSwap ? 1u : 0u;
    std::memcpy(key.samplerWords, sampler.words, sizeof(key.samplerWords));

    auto found = impl_->entries.find(key);
    if (found != impl_->entries.end()) {
        ++impl_->stats.hits;
        auto position = impl_->positions.find(key);
        if (position != impl_->positions.end()) {
            impl_->lru.splice(impl_->lru.begin(), impl_->lru, position->second);
        }
        texture.image = reinterpret_cast<uint64_t>(found->second.texture.image);
        texture.memory = reinterpret_cast<uint64_t>(found->second.texture.memory);
        texture.view = reinterpret_cast<uint64_t>(found->second.texture.view);
        texture.sampler = reinterpret_cast<uint64_t>(found->second.texture.sampler);
        texture.uploadedBytes = found->second.bytes;
        return true;
    }

    ++impl_->stats.misses;
    TextureResource resource;
    if (!CreateTexture(*impl_->context, descriptor, sampler, 0, resource, error,
                       queueUnsafe)) {
        return false;
    }
    if (!UploadTexture(*impl_->context, resource, descriptor.width,
                       descriptor.height, pixels, error, queueUnsafe,
                       cancellation, fenceTimeoutMs)) {
        DestroyTextureAfterQueue(*impl_->context, resource, queueUnsafe);
        return false;
    }
    // A new content hash for the same guest surface means the old device image
    // is stale. Drop the previous versions rather than keeping dead aliases.
    for (auto it = impl_->entries.begin(); it != impl_->entries.end();) {
        if (it->first.baseAddress == key.baseAddress &&
            (it->first < key || key < it->first)) {
            ++impl_->stats.invalidations;
            auto current = it++;
            impl_->Erase(current);
        } else {
            ++it;
        }
    }
    Impl::Entry entry;
    entry.texture = resource;
    entry.bytes = pixels.size();
    impl_->lru.push_front(key);
    impl_->positions[key] = impl_->lru.begin();
    impl_->entries.emplace(key, entry);
    impl_->stats.residentBytes += entry.bytes;
    ++impl_->stats.residentEntries;
    ++impl_->stats.uploads;
    texture.image = reinterpret_cast<uint64_t>(resource.image);
    texture.memory = reinterpret_cast<uint64_t>(resource.memory);
    texture.view = reinterpret_cast<uint64_t>(resource.view);
    texture.sampler = reinterpret_cast<uint64_t>(resource.sampler);
    texture.uploadedBytes = entry.bytes;
    return true;
}

void TextureUploadCache::Invalidate(uint64_t baseAddress) {
    if (!impl_) return;
    for (auto it = impl_->entries.begin(); it != impl_->entries.end();) {
        if (it->first.baseAddress == baseAddress) {
            ++impl_->stats.invalidations;
            auto current = it++;
            impl_->Erase(current);
        } else {
            ++it;
        }
    }
}

void TextureUploadCache::Trim() {
    if (!impl_) return;
    while (!impl_->lru.empty() &&
           (impl_->entries.size() > impl_->maxEntries ||
            impl_->stats.residentBytes > impl_->maxBytes)) {
        const Impl::Key key = impl_->lru.back();
        auto it = impl_->entries.find(key);
        if (it == impl_->entries.end()) {
            impl_->lru.pop_back();
            continue;
        }
        ++impl_->stats.evictions;
        impl_->Erase(it);
    }
}

void TextureUploadCache::Clear() {
    if (!impl_) return;
    for (auto& [key, entry] : impl_->entries) {
        (void)key;
        impl_->DestroyEntry(entry);
    }
    impl_->entries.clear();
    impl_->lru.clear();
    impl_->positions.clear();
    impl_->stats.residentBytes = 0;
    impl_->stats.residentEntries = 0;
}

TextureCacheStats TextureUploadCache::Stats() const {
    if (!impl_) return {};
    TextureCacheStats stats = impl_->stats;
    stats.residentBytes = 0;
    stats.residentEntries = impl_->entries.size();
    for (const auto& [key, entry] : impl_->entries) {
        (void)key;
        stats.residentBytes += entry.bytes;
    }
    return stats;
}

uint32_t GpuExecutor::DepthFormat(const AgcState& state) {
    return static_cast<uint32_t>(DepthVkFormat(state.depth, state.stencil));
}

uint32_t GpuExecutor::ColorFormat(const AgcColorTarget& target) {
    if (AgcRegisters::ColorLayout(target.info) != AgcRegisters::ColorLayoutRgba8)
        return static_cast<uint32_t>(VK_FORMAT_UNDEFINED);
    switch (AgcRegisters::ColorSwap(target.info)) {
    case AgcRegisters::ColorSwapStd:
        return static_cast<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM);
    case AgcRegisters::ColorSwapAlt:
        return static_cast<uint32_t>(VK_FORMAT_B8G8R8A8_UNORM);
    default:
        return static_cast<uint32_t>(VK_FORMAT_UNDEFINED);
    }
}

bool GpuExecutor::UsesCombinedDepthStencil(const AgcDepthState& depth,
                                           const AgcStencilState& stencil) {
    return DepthVkFormat(depth, stencil) == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

bool GpuExecutor::ValidateGraphicsCommand(const AgcCommandList& commandList,
                                         AgcColorTarget& target,
                                         std::string& error) {
    if (!commandList.dispatches.empty()) {
        error = "AGC graphics submission contains a compute dispatch.";
        return false;
    }
    if (commandList.draws.size() != 1) {
        error = "This graphics slice requires exactly one draw command.";
        return false;
    }
    const AgcDrawCommand& draw = commandList.draws.front();
    if (draw.indexed) {
        if (draw.indexCount == 0 || draw.indexAddress == 0) {
            error = "The indexed graphics draw has no index address or count.";
            return false;
        }
        if (draw.indexCount > kMaxVertices) {
            error = "The indexed graphics draw exceeds the 65536-index limit.";
            return false;
        }
        if (draw.indexStride != 1 && draw.indexStride != 2 && draw.indexStride != 4) {
            error = "The indexed draw uses an unsupported index stride.";
            return false;
        }
    } else if (draw.vertexCount == 0 || draw.vertexCount > kMaxVertices) {
        error = "The graphics draw must use between 1 and 65536 vertices.";
        return false;
    }
    if (draw.instanceCount == 0 || draw.instanceCount > kMaxInstances) {
        error = "The graphics draw must use between 1 and 256 instances.";
        return false;
    }

    const std::vector<AgcColorTarget> attachments = commandList.ColorAttachments();
    if (attachments.empty()) {
        error = "The command stream did not configure a color target extent.";
        return false;
    }
    for (size_t index = 0; index < attachments.size(); ++index) {
        const AgcColorTarget& attachment = attachments[index];
        if (attachment.baseAddress == 0 || attachment.Width() == 0 ||
            attachment.Height() == 0) {
            error = "Guest color target " + std::to_string(index) +
                    " has no configured extent.";
            return false;
        }
        if ((attachment.baseAddress & (sizeof(uint32_t) - 1)) != 0) {
            error = "Guest color target " + std::to_string(index) +
                    " address is not 4-byte aligned.";
            return false;
        }
        if (attachment.Width() > 4096 || attachment.Height() > 4096) {
            error = "Guest color target " + std::to_string(index) +
                    " exceeds the 4096x4096 limit.";
            return false;
        }
        const uint32_t layout = AgcRegisters::ColorLayout(attachment.info);
        const uint32_t swap = AgcRegisters::ColorSwap(attachment.info);
        if (layout != AgcRegisters::ColorLayoutRgba8 ||
            (swap != AgcRegisters::ColorSwapStd && swap != AgcRegisters::ColorSwapAlt) ||
            AgcRegisters::ColorNumberType(attachment.info) !=
                AgcRegisters::ColorNumberTypeUnorm) {
            error = "Guest color target " + std::to_string(index) +
                    " is not an 8:8:8:8 UNORM RGBA/BGRA target.";
            return false;
        }
        const uint64_t targetBytes = static_cast<uint64_t>(attachment.Width()) *
                                     attachment.Height() * 4u;
        if (attachment.baseAddress > UINT64_MAX - targetBytes) {
            error = "Guest color target " + std::to_string(index) +
                    " address overflows.";
            return false;
        }
        if (attachment.Width() != attachments.front().Width() ||
            attachment.Height() != attachments.front().Height()) {
            error = "Guest color target " + std::to_string(index) +
                    " extent " + std::to_string(attachment.Width()) + "x" +
                    std::to_string(attachment.Height()) +
                    " differs from color target 0 extent " +
                    std::to_string(attachments.front().Width()) + "x" +
                    std::to_string(attachments.front().Height()) +
                    "; unequal MRT extents cannot share one framebuffer.";
            return false;
        }
    }
    target = attachments.front();
    if (commandList.VertexShaderAddress() == 0 ||
        commandList.PixelShaderAddress() == 0 ||
        (commandList.VertexShaderAddress() & 3u) != 0 ||
        (commandList.PixelShaderAddress() & 3u) != 0) {
        error = "Guest shader addresses must be non-null and 4-byte aligned.";
        return false;
    }
    VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    if (!MapTopology(commandList.state.primitiveType, topology, error)) {
        return false;
    }
    if (commandList.state.vertexInput.enabled) {
        if (commandList.state.vertexInput.attributes.empty() ||
            commandList.state.vertexInput.buffers.empty()) {
            error = "Guest vertex input is enabled but its tables are empty.";
            return false;
        }
        for (const auto& attribute : commandList.state.vertexInput.attributes) {
            if (attribute.vulkanFormat == 0 || attribute.components == 0) {
                error = "Guest vertex attribute has no Vulkan format.";
                return false;
            }
        }
    }
    return true;
}

bool GpuExecutor::ValidateComputeCommand(const AgcCommandList& commandList,
                                         std::string& error) {
    if (!commandList.draws.empty()) {
        error = "AGC compute submission contains a graphics draw.";
        return false;
    }
    if (commandList.dispatches.size() != 1) {
        error = "AGC compute submission must contain exactly one dispatch.";
        return false;
    }
    const AgcDispatchCommand& dispatch = commandList.dispatches.front();
    for (uint32_t axis = 0; axis < 3; ++axis) {
        if (dispatch.groups[axis] == 0 || dispatch.groups[axis] > 65535u) {
            error = "AGC compute dispatch dimension " + std::to_string(axis) +
                    " is outside 1..65535.";
            return false;
        }
    }
    const uint64_t shaderAddress = commandList.ComputeShaderAddress();
    if (shaderAddress == 0 || (shaderAddress & 3u) != 0) {
        error = "Guest compute shader address must be non-null and 4-byte aligned.";
        return false;
    }
    return true;
}

bool GpuExecutor::ExecutePrepared(Memory::IVirtualMemory& memory,
                                  const AgcCommandList& commandList,
                                  VulkanContext& context, OffscreenTarget& target,
                                  PipelineCache& pipelines,
                                  GpuExecutionResult& result,
                                  std::string& error,
                                  GpuExecutionOptions options,
                                  TextureUploadCache* textureCache) const {
    result = {};
    result.vulkanAvailable = true;
    result.deviceName = context.DeviceName();
    result.commandList = commandList;
    error.clear();

    AgcColorTarget colorTarget;
    if (!ValidateGraphicsCommand(commandList, colorTarget, error)) return false;
    result.width = colorTarget.Width();
    result.height = colorTarget.Height();
    result.colorFormat = ColorFormat(colorTarget);
    if (result.colorFormat == static_cast<uint32_t>(VK_FORMAT_UNDEFINED) ||
        target.Format() != static_cast<VkFormat>(result.colorFormat)) {
        error = "The Vulkan target colour format does not match the guest color layout.";
        return false;
    }
    result.vertexShaderAddress = commandList.VertexShaderAddress();
    result.pixelShaderAddress = commandList.PixelShaderAddress();
    const AgcDrawCommand& drawCommand = commandList.draws.front();
    result.vertexCount = drawCommand.vertexCount;
    result.instanceCount = (std::max)(1u, drawCommand.instanceCount);
    result.indexed = drawCommand.indexed;
    result.indexCount = drawCommand.indexed ? drawCommand.indexCount : 0;
    result.depthTested = commandList.state.depth.valid &&
                         commandList.state.depth.TestEnabled();
    result.blended = commandList.state.blend.enable;

    if (target.Extent().width != result.width ||
        target.Extent().height != result.height) {
        error = "The Vulkan target extent does not match the AGC color target.";
        return false;
    }
    const VkFormat requestedDepth =
        DepthVkFormat(commandList.state.depth, commandList.state.stencil);
    if (requestedDepth != target.DepthFormat()) {
        error = "The Vulkan target depth format does not match the guest depth state.";
        return false;
    }
    if (requestedDepth == VK_FORMAT_D16_UNORM) {
        error = "Z16 guest depth readback is not modeled; only D32 is.";
        return false;
    }
    if (commandList.state.depth.WriteEnabled() &&
        (requestedDepth == VK_FORMAT_D32_SFLOAT_S8_UINT ||
         requestedDepth == VK_FORMAT_D24_UNORM_S8_UINT)) {
        error = "Depth writeback with a combined depth/stencil target is not modeled; disable depth writes or use a depth-only target.";
        return false;
    }

    if (IsCancelled(options)) {
        result.cancelled = true;
        error = "Graphics submission was cancelled before shader decoding.";
        return false;
    }

    const uint64_t targetBytes = static_cast<uint64_t>(result.width) *
                                 result.height * 4u;
    GuestGpuMemory gpuMemory(memory);
    const std::vector<AgcColorTarget> colorTargets = commandList.ColorAttachments();
    if (colorTargets.size() != target.ColorCount()) {
        error = "The Vulkan target color-attachment count does not match the guest MRT state.";
        return false;
    }
    for (size_t index = 0; index < colorTargets.size(); ++index) {
        if (target.ColorFormat(static_cast<uint32_t>(index)) !=
            static_cast<VkFormat>(ColorFormat(colorTargets[index]))) {
            error = "The Vulkan target color format does not match guest MRT slot " +
                    std::to_string(index) + ".";
            return false;
        }
    }
    std::vector<std::vector<uint8_t>> targetProbes(colorTargets.size());
    for (size_t index = 0; index < colorTargets.size(); ++index) {
        if (!gpuMemory.ReadBytes(colorTargets[index].baseAddress,
                                 static_cast<size_t>(targetBytes),
                                 targetProbes[index], error)) {
            error = "The guest color target " + std::to_string(index) +
                    " range is not mapped for readback: " + error;
            return false;
        }
    }

    GcnDecoder decoder;
    GcnProgram vertexProgram;
    GcnProgram fragmentProgram;
    if (!decoder.Decode(memory, result.vertexShaderAddress, vertexProgram, error)) {
        error = "Vertex shader: " + error;
        return false;
    }
    if (!decoder.Decode(memory, result.pixelShaderAddress, fragmentProgram, error)) {
        error = "Pixel shader: " + error;
        return false;
    }

    ShaderTranslationOptions vertexOptions;
    for (const AgcVertexAttribute& attribute : commandList.state.vertexInput.attributes) {
        vertexOptions.vertexInputs.push_back(
            {attribute.location, attribute.components, attribute.integer});
    }
    vertexOptions.imageBindingBase = 0;
    vertexOptions.bufferBindingBase = 16;
    ShaderTranslationOptions fragmentOptions;
    fragmentOptions.imageBindingBase = 8;
    fragmentOptions.bufferBindingBase = 20;

    ShaderTranslator translator;
    SpirvModule vertexSpirv;
    SpirvModule fragmentSpirv;
    if (!translator.Translate(vertexProgram, ShaderStage::Vertex, vertexOptions,
                              vertexSpirv, error)) {
        error = "Vertex shader translation: " + error;
        return false;
    }
    if (!translator.Translate(fragmentProgram, ShaderStage::Fragment, fragmentOptions,
                              fragmentSpirv, error)) {
        error = "Pixel shader translation: " + error;
        return false;
    }
    if (vertexSpirv.images.size() > 8 || fragmentSpirv.images.size() > 8) {
        error = "A shader stage uses more than eight guest textures.";
        return false;
    }

    PipelineState pipelineState;
    pipelineState.bindings.reserve(commandList.state.vertexInput.buffers.size());
    for (const AgcVertexBuffer& buffer : commandList.state.vertexInput.buffers) {
        pipelineState.bindings.push_back({buffer.binding, buffer.stride,
                                          buffer.perInstance});
    }
    pipelineState.attributes.reserve(commandList.state.vertexInput.attributes.size());
    for (const AgcVertexAttribute& attribute : commandList.state.vertexInput.attributes) {
        uint32_t vulkanFormat = 0;
        switch (attribute.vulkanFormat) {
        case 22: vulkanFormat = VK_FORMAT_R32_SFLOAT; break;
        case 64: vulkanFormat = VK_FORMAT_R32G32_SFLOAT; break;
        case 77: vulkanFormat = VK_FORMAT_R32G32B32A32_SFLOAT; break;
        case 74: vulkanFormat = VK_FORMAT_R32G32B32_SFLOAT; break;
        case 29: vulkanFormat = VK_FORMAT_R16G16_SFLOAT; break;
        case 13: vulkanFormat = VK_FORMAT_R16_SFLOAT; break;
        case 56: vulkanFormat = VK_FORMAT_R8G8B8A8_UNORM; break;
        case 60: vulkanFormat = VK_FORMAT_R8G8B8A8_UINT; break;
        case 1: vulkanFormat = VK_FORMAT_R8_UNORM; break;
        case 14: vulkanFormat = VK_FORMAT_R8G8_UNORM; break;
        case 7: vulkanFormat = VK_FORMAT_R16_UNORM; break;
        case 5: vulkanFormat = VK_FORMAT_R8_UINT; break;
        case 18: vulkanFormat = VK_FORMAT_R8G8_UINT; break;
        default:
            error = "Guest vertex attribute format " +
                    std::to_string(attribute.vulkanFormat) +
                    " has no Vulkan vertex format mapping.";
            return false;
        }
        pipelineState.attributes.push_back({attribute.location, attribute.binding,
                                            attribute.offset, vulkanFormat});
    }
    if (!MapTopology(commandList.state.primitiveType, pipelineState.topology, error)) {
        return false;
    }
    pipelineState.depthFormat = static_cast<uint32_t>(requestedDepth);
    const AgcDepthState& depthState = commandList.state.depth;
    if (depthState.valid) {
        pipelineState.depthTest = depthState.TestEnabled();
        pipelineState.depthWrite = depthState.WriteEnabled();
        pipelineState.depthCompare = MapCompare(depthState.Compare());
    }
    const AgcStencilState& stencilState = commandList.state.stencil;
    if (stencilState.enabled) {
        pipelineState.stencilTest = true;
        FillStencilFace(stencilState.front, pipelineState.front);
        FillStencilFace(stencilState.back, pipelineState.back);
    }
    const AgcBlendState& blendState = commandList.state.blend;
    pipelineState.blendEnable = blendState.enable;
    pipelineState.colorAttachmentCount =
        static_cast<uint32_t>(colorTargets.size());
    pipelineState.colorWriteMask = 0;
    for (uint32_t index = 0; index < 8; ++index) {
        pipelineState.colorWriteMasks[index] = blendState.writeMasks[index];
    }
    if ((blendState.writeMask & 1u) != 0) {
        pipelineState.colorWriteMask |= VK_COLOR_COMPONENT_R_BIT;
    }
    if ((blendState.writeMask & 2u) != 0) {
        pipelineState.colorWriteMask |= VK_COLOR_COMPONENT_G_BIT;
    }
    if ((blendState.writeMask & 4u) != 0) {
        pipelineState.colorWriteMask |= VK_COLOR_COMPONENT_B_BIT;
    }
    if ((blendState.writeMask & 8u) != 0) {
        pipelineState.colorWriteMask |= VK_COLOR_COMPONENT_A_BIT;
    }
    if (blendState.enable) {
        if (!MapBlendFactor(blendState.sourceColor, pipelineState.sourceColor) ||
            !MapBlendFactor(blendState.destinationColor, pipelineState.destinationColor) ||
            !MapBlendFactor(blendState.sourceAlpha, pipelineState.sourceAlpha) ||
            !MapBlendFactor(blendState.destinationAlpha, pipelineState.destinationAlpha)) {
            error = "CB_BLEND0_CONTROL selects a blend factor that is not modeled.";
            return false;
        }
        if (!MapBlendOp(blendState.colorOp, pipelineState.colorOp) ||
            !MapBlendOp(blendState.alphaOp, pipelineState.alphaOp)) {
            error = "CB_BLEND0_CONTROL selects a blend function that is not modeled.";
            return false;
        }
        for (uint32_t index = 0; index < 4; ++index)
            pipelineState.blendConstants[index] = blendState.constants[index];
    }

    // Resolve each attachment's CB_BLENDn_CONTROL, falling back to COLOR0 when
    // the guest did not program that slot. COLOR0's values were validated
    // above; every other slot is mapped here so an unsupported factor names the
    // exact attachment instead of surfacing as a pipeline-cache miss.
    pipelineState.independentBlend =
        colorTargets.size() > 1 && context.SupportsIndependentBlend();
    bool differingBlend = false;
    for (size_t index = 0; index < colorTargets.size(); ++index) {
        const AgcBlendAttachmentState* attachment =
            blendState.attachments[index].valid ? &blendState.attachments[index]
                                                : nullptr;
        const bool enable = attachment ? attachment->enable : blendState.enable;
        const uint32_t sourceColor =
            attachment ? attachment->sourceColor : blendState.sourceColor;
        const uint32_t destinationColor =
            attachment ? attachment->destinationColor : blendState.destinationColor;
        const uint32_t sourceAlpha =
            attachment ? attachment->sourceAlpha : blendState.sourceAlpha;
        const uint32_t destinationAlpha =
            attachment ? attachment->destinationAlpha : blendState.destinationAlpha;
        const uint32_t colorOp = attachment ? attachment->colorOp : blendState.colorOp;
        const uint32_t alphaOp = attachment ? attachment->alphaOp : blendState.alphaOp;
        PipelineBlendAttachment& target = pipelineState.blendAttachments[index];
        target.enable = enable;
        if (enable) {
            if (!MapBlendFactor(sourceColor, target.sourceColor) ||
                !MapBlendFactor(destinationColor, target.destinationColor) ||
                !MapBlendFactor(sourceAlpha, target.sourceAlpha) ||
                !MapBlendFactor(destinationAlpha, target.destinationAlpha) ||
                !MapBlendOp(colorOp, target.colorOp) ||
                !MapBlendOp(alphaOp, target.alphaOp)) {
                error = "CB_BLEND" + std::to_string(index) +
                        "_CONTROL selects a blend factor or function that is not modeled.";
                return false;
            }
        }
        if (index != 0) {
            const auto& first = pipelineState.blendAttachments[0];
            if (target.enable != first.enable ||
                target.sourceColor != first.sourceColor ||
                target.destinationColor != first.destinationColor ||
                target.colorOp != first.colorOp ||
                target.sourceAlpha != first.sourceAlpha ||
                target.destinationAlpha != first.destinationAlpha ||
                target.alphaOp != first.alphaOp) {
                differingBlend = true;
            }
        }
    }
    if (differingBlend && !pipelineState.independentBlend) {
        error = "MRT attachments select different blend state, but the Vulkan "
                "device does not support independentBlend.";
        return false;
    }

    if (IsCancelled(options)) {
        result.cancelled = true;
        error = "Graphics submission was cancelled before pipeline creation.";
        return false;
    }
    VkPipeline pipeline = pipelines.GetOrCreate(pipelineState, vertexSpirv.words,
                                                 fragmentSpirv.words, error);
    if (pipeline == VK_NULL_HANDLE) return false;

    auto resources = std::make_shared<SubmissionResources>();
    resources->device = context.Device();
    auto destroyResources = [&]() {
        if (result.queueUnsafe) {
            context.DeferCleanup([resources]() { resources->Destroy(); });
        } else {
            resources->Destroy();
        }
    };

    // Guest vertex fetch: one host buffer per V# descriptor, uploaded from the
    // exact checked guest range the guest declared.
    for (const AgcVertexBuffer& buffer : commandList.state.vertexInput.buffers) {
        std::vector<uint8_t> bytes;
        if (!gpuMemory.ReadBytes(buffer.baseAddress, buffer.size, bytes, error)) {
            error = "Guest vertex buffer " + std::to_string(buffer.binding) +
                    " is not readable: " + error;
            destroyResources();
            return false;
        }
        HostBuffer host;
        if (!CreateHostBuffer(context.PhysicalDevice(), context.Device(),
                              bytes.data(), bytes.size(),
                              VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, host, error)) {
            error = "Guest vertex buffer upload failed: " + error;
            destroyResources();
            return false;
        }
        resources->vertexBuffers.push_back(host);
        resources->vertexBindings.push_back(buffer.binding);
    }

    VkIndexType pendingIndexType = VK_INDEX_TYPE_UINT16;
    if (drawCommand.indexed) {
        const uint64_t byteCount = static_cast<uint64_t>(drawCommand.indexCount) *
                                   drawCommand.indexStride;
        std::vector<uint8_t> guestIndices;
        GuestGpuMemory indexMemory(memory);
        if (!indexMemory.ReadBytes(drawCommand.indexAddress,
                                   static_cast<size_t>(byteCount), guestIndices,
                                   error)) {
            error = "Guest index buffer is not readable: " + error;
            destroyResources();
            return false;
        }
        std::vector<uint8_t> upload;
        VkIndexType indexType = VK_INDEX_TYPE_UINT16;
        if (drawCommand.indexStride == 1) {
            upload.resize(guestIndices.size() * sizeof(uint16_t));
            for (size_t index = 0; index < guestIndices.size(); ++index) {
                const uint16_t expanded = guestIndices[index];
                std::memcpy(upload.data() + index * sizeof(uint16_t), &expanded,
                            sizeof(expanded));
            }
            indexType = VK_INDEX_TYPE_UINT16;
        } else {
            upload = std::move(guestIndices);
            indexType = drawCommand.indexStride == 4 ? VK_INDEX_TYPE_UINT32
                                                     : VK_INDEX_TYPE_UINT16;
        }
        if (!CreateHostBuffer(context.PhysicalDevice(), context.Device(),
                              upload.data(), upload.size(),
                              VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                              resources->indices, error)) {
            destroyResources();
            return false;
        }
        pendingIndexType = indexType;
    }

    // Do not trim before building descriptor resources: a retained entry may
    // still be referenced by this command's descriptor set. Trimming happens
    // after the command has completed and its resources are destroyed.
    if (!BuildTextureResources(memory, context, vertexSpirv,
                               commandList.state.vsUserData, *resources, result,
                               error, textureCache, options.cancellationToken,
                               options.fenceTimeoutMs) ||
        !BuildTextureResources(memory, context, fragmentSpirv,
                               commandList.state.psUserData, *resources, result,
                               error, textureCache, options.cancellationToken,
                               options.fenceTimeoutMs) ||
        !BuildBufferResources(memory, context, vertexSpirv,
                              commandList.state.vsUserData, *resources, error) ||
        !BuildBufferResources(memory, context, fragmentSpirv,
                              commandList.state.psUserData, *resources, error)) {
        destroyResources();
        return false;
    }
    if (textureCache) {
        const TextureCacheStats cacheStats = textureCache->Stats();
        result.textureCacheHits = cacheStats.hits;
        result.textureCacheMisses = cacheStats.misses;
        result.textureCacheEvictions = cacheStats.evictions;
        result.textureCacheBytes = cacheStats.residentBytes;
    }

    VkDescriptorSet descriptorSet = VK_NULL_HANDLE;
    if (!resources->textures.empty() || !resources->uniformBuffers.empty()) {
        // The set layout always contains both descriptor classes. A pool that
        // omits a class still present in the layout is invalid even when this
        // particular submission writes no descriptor of that class.
        VkDescriptorPoolSize poolSizes[2]{};
        poolSizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        poolSizes[0].descriptorCount = 16;
        poolSizes[1].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        poolSizes[1].descriptorCount = 8;
        const uint32_t poolSizeCount = 2;
        VkDescriptorPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        poolInfo.maxSets = 1;
        poolInfo.poolSizeCount = poolSizeCount;
        poolInfo.pPoolSizes = poolSizes;
        VkResult poolResult = vkCreateDescriptorPool(
            context.Device(), &poolInfo, nullptr, &resources->descriptorPool);
        if (poolResult != VK_SUCCESS) {
            error = "vkCreateDescriptorPool failed: " + ResultText(poolResult) + ".";
            destroyResources();
            return false;
        }
        VkDescriptorSetAllocateInfo allocateSet{};
        allocateSet.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocateSet.descriptorPool = resources->descriptorPool;
        allocateSet.descriptorSetCount = 1;
        const VkDescriptorSetLayout setLayout = pipelines.DescriptorSetLayout();
        allocateSet.pSetLayouts = &setLayout;
        poolResult = vkAllocateDescriptorSets(context.Device(), &allocateSet,
                                              &descriptorSet);
        if (poolResult != VK_SUCCESS) {
            error = "vkAllocateDescriptorSets failed: " + ResultText(poolResult) + ".";
            destroyResources();
            return false;
        }
        std::vector<VkDescriptorImageInfo> imageInfos;
        imageInfos.reserve(resources->textures.size());
        for (const TextureResource& texture : resources->textures) {
            VkDescriptorImageInfo info{};
            info.sampler = texture.sampler;
            info.imageView = texture.view;
            info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            imageInfos.push_back(info);
        }
        std::vector<VkWriteDescriptorSet> writes;
        writes.reserve(resources->textures.size());
        for (size_t index = 0; index < resources->textures.size(); ++index) {
            VkWriteDescriptorSet write{};
            write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            write.dstSet = descriptorSet;
            write.dstBinding = resources->textures[index].binding;
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            write.pImageInfo = &imageInfos[index];
            writes.push_back(write);
        }
        std::vector<VkDescriptorBufferInfo> bufferInfos;
        bufferInfos.reserve(resources->uniformBuffers.size());
        for (const HostBuffer& buffer : resources->uniformBuffers) {
            VkDescriptorBufferInfo info{};
            info.buffer = buffer.buffer;
            info.offset = 0;
            info.range = buffer.size;
            bufferInfos.push_back(info);
        }
        writes.reserve(writes.size() + resources->uniformBuffers.size());
        for (size_t index = 0; index < resources->uniformBuffers.size(); ++index) {
            VkWriteDescriptorSet write{};
            write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            write.dstSet = descriptorSet;
            write.dstBinding = resources->uniformBindings[index];
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            write.pBufferInfo = &bufferInfos[index];
            writes.push_back(write);
        }
        vkUpdateDescriptorSets(context.Device(),
                               static_cast<uint32_t>(writes.size()),
                               writes.data(), 0, nullptr);
    }

    if (IsCancelled(options)) {
        result.cancelled = true;
        error = "Graphics submission was cancelled before command recording.";
        destroyResources();
        return false;
    }

    VkCommandBufferAllocateInfo allocate{};
    allocate.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocate.commandPool = context.CommandPool();
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    VkResult vkResult = vkAllocateCommandBuffers(context.Device(), &allocate,
                                                 &commandBuffer);
    if (vkResult != VK_SUCCESS) {
        error = "vkAllocateCommandBuffers failed: " + ResultText(vkResult) + ".";
        destroyResources();
        return false;
    }
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkResult = vkBeginCommandBuffer(commandBuffer, &begin);
    if (vkResult != VK_SUCCESS) {
        vkFreeCommandBuffers(context.Device(), context.CommandPool(), 1,
                             &commandBuffer);
        error = "vkBeginCommandBuffer failed: " + ResultText(vkResult) + ".";
        destroyResources();
        return false;
    }
    std::vector<VkClearValue> clears(colorTargets.size() +
                                     (target.HasDepth() ? 1u : 0u));
    for (size_t index = 0; index < colorTargets.size(); ++index) {
        clears[index].color = {{0.0f, 0.0f, 0.0f, 1.0f}};
    }
    if (target.HasDepth()) {
        clears.back().depthStencil = {
            depthState.valid ? depthState.clearValue : 1.0f,
            depthState.valid ? depthState.stencilClear : 0u};
    }
    VkRenderPassBeginInfo pass{};
    pass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    pass.renderPass = target.RenderPass();
    pass.framebuffer = target.Framebuffer();
    pass.renderArea = {{0, 0}, target.Extent()};
    pass.clearValueCount = static_cast<uint32_t>(clears.size());
    pass.pClearValues = clears.data();
    vkCmdBeginRenderPass(commandBuffer, &pass, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);

    const AgcViewport& guestViewport = commandList.state.viewport;
    VkViewport viewport{};
    viewport.x = guestViewport.xOffset - guestViewport.xScale;
    // The guest clip space has +Y up while Vulkan framebuffer coordinates have
    // +Y down. A negative viewport height (Vulkan 1.1) preserves the guest's
    // top-left origin and texture orientation.
    viewport.y = guestViewport.yOffset + guestViewport.yScale;
    viewport.width = guestViewport.xScale * 2.0f;
    viewport.height = guestViewport.yScale * -2.0f;
    float minDepth = guestViewport.zOffset - guestViewport.zScale;
    float maxDepth = guestViewport.zOffset + guestViewport.zScale;
    minDepth = (std::max)(0.0f, (std::min)(1.0f, minDepth));
    maxDepth = (std::max)(0.0f, (std::min)(1.0f, maxDepth));
    minDepth = (std::max)(minDepth, guestViewport.zMin);
    maxDepth = (std::min)(maxDepth, guestViewport.zMax);
    viewport.minDepth = minDepth;
    viewport.maxDepth = maxDepth;
    vkCmdSetViewport(commandBuffer, 0, 1, &viewport);
    VkRect2D scissor{};
    scissor.offset = {guestViewport.scissorLeft, guestViewport.scissorTop};
    scissor.extent = {
        static_cast<uint32_t>(guestViewport.scissorRight - guestViewport.scissorLeft),
        static_cast<uint32_t>(guestViewport.scissorBottom - guestViewport.scissorTop)};
    vkCmdSetScissor(commandBuffer, 0, 1, &scissor);

    if (vertexSpirv.usesPushConstants && fragmentSpirv.usesPushConstants) {
        error = "Vertex and pixel shaders both read user SGPRs; a shared push-constant "
                "block cannot represent both stages.";
        vkCmdEndRenderPass(commandBuffer);
        vkEndCommandBuffer(commandBuffer);
        vkFreeCommandBuffers(context.Device(), context.CommandPool(), 1,
                             &commandBuffer);
        destroyResources();
        return false;
    }
    if (vertexSpirv.usesPushConstants || fragmentSpirv.usesPushConstants) {
        const auto& words = vertexSpirv.usesPushConstants
            ? commandList.state.vsUserData.words
            : commandList.state.psUserData.words;
        vkCmdPushConstants(commandBuffer, pipelines.Layout(),
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0, static_cast<uint32_t>(words.size() * 4), words.data());
    }
    if (descriptorSet != VK_NULL_HANDLE) {
        vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                pipelines.Layout(), 0, 1, &descriptorSet, 0,
                                nullptr);
    }
    const VkDeviceSize vertexOffset = 0;
    for (size_t index = 0; index < resources->vertexBuffers.size(); ++index) {
        const HostBuffer& buffer = resources->vertexBuffers[index];
        vkCmdBindVertexBuffers(commandBuffer,
                               resources->vertexBindings[index], 1,
                               &buffer.buffer, &vertexOffset);
    }
    if (drawCommand.indexed) {
        vkCmdBindIndexBuffer(commandBuffer, resources->indices.buffer, 0,
                             pendingIndexType);
        vkCmdDrawIndexed(commandBuffer, drawCommand.indexCount,
                         result.instanceCount, 0, 0, 0);
    } else {
        vkCmdDraw(commandBuffer, drawCommand.vertexCount,
                  result.instanceCount, 0, 0);
    }
    vkCmdEndRenderPass(commandBuffer);
    vkResult = vkEndCommandBuffer(commandBuffer);
    if (vkResult != VK_SUCCESS) {
        vkFreeCommandBuffers(context.Device(), context.CommandPool(), 1,
                             &commandBuffer);
        error = "vkEndCommandBuffer failed: " + ResultText(vkResult) + ".";
        destroyResources();
        return false;
    }

    if (IsCancelled(options)) {
        result.cancelled = true;
        error = "Graphics submission was cancelled before queue submission.";
        vkFreeCommandBuffers(context.Device(), context.CommandPool(), 1,
                             &commandBuffer);
        destroyResources();
        return false;
    }
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    vkResult = vkCreateFence(context.Device(), &fenceInfo, nullptr, &fence);
    if (vkResult != VK_SUCCESS) {
        vkFreeCommandBuffers(context.Device(), context.CommandPool(), 1,
                             &commandBuffer);
        error = "vkCreateFence failed: " + ResultText(vkResult) + ".";
        destroyResources();
        return false;
    }
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &commandBuffer;
    vkResult = vkQueueSubmit(context.Queue(), 1, &submit, fence);
    if (vkResult != VK_SUCCESS) {
        if (vkResult == VK_ERROR_DEVICE_LOST) result.deviceLost = true;
        result.queueUnsafe = true;
        context.DeferFence(fence);
        error = "Graphics submission failed: " + ResultText(vkResult) + ".";
        destroyResources();
        return false;
    }
    if (!WaitForFence(context.Device(), fence, options, result, error)) {
        context.DeferFence(fence);
        destroyResources();
        return false;
    }
    vkDestroyFence(context.Device(), fence, nullptr);
    vkFreeCommandBuffers(context.Device(), context.CommandPool(), 1,
                         &commandBuffer);
    if (result.cancelled) {
        error = "Graphics submission was cancelled and did not publish its target.";
        destroyResources();
        return false;
    }

    std::vector<std::vector<uint8_t>> colorPixels(colorTargets.size());
    for (uint32_t index = 0; index < colorTargets.size(); ++index) {
        const ReadbackResult readback = target.ReadPixelsAt(
            index, context, colorPixels[index], options.cancellationToken,
            options.fenceTimeoutMs);
        if (!readback.Succeeded()) {
            result.queueUnsafe = readback.queueUnsafe;
            result.cancelled = readback.status == ReadbackStatus::Cancelled;
            result.timedOut = readback.status == ReadbackStatus::TimedOut;
            result.deviceLost = readback.status == ReadbackStatus::DeviceLost;
            error = readback.error;
            destroyResources();
            return false;
        }
        if (colorPixels[index].size() != targetProbes[index].size()) {
            error = "Vulkan readback size does not match the guest color target " +
                    std::to_string(index) + ".";
            destroyResources();
            return false;
        }
    }

    std::vector<uint32_t> depthTexels;
    if (depthState.valid && depthState.WriteEnabled()) {
        const ReadbackResult depthReadback = target.ReadDepth(
            context, depthTexels, options.cancellationToken, options.fenceTimeoutMs);
        if (!depthReadback.Succeeded()) {
            result.queueUnsafe = depthReadback.queueUnsafe;
            result.cancelled = depthReadback.status == ReadbackStatus::Cancelled;
            result.timedOut = depthReadback.status == ReadbackStatus::TimedOut;
            result.deviceLost = depthReadback.status == ReadbackStatus::DeviceLost;
            error = depthReadback.error;
            destroyResources();
            return false;
        }
        if (depthTexels.size() !=
            static_cast<size_t>(result.width) * result.height) {
            error = "Depth readback size does not match the guest depth target.";
            destroyResources();
            return false;
        }
    }
    if (IsCancelled(options)) {
        result.cancelled = true;
        error = "Graphics submission was cancelled before writing the guest target.";
        destroyResources();
        return false;
    }
    // Snapshot the prior depth bytes before the commit point so a failed MRT
    // write can restore every destination, not just the ones not yet touched.
    std::vector<uint8_t> depthProbe;
    if (!depthTexels.empty()) {
        if (!gpuMemory.ReadBytes(depthState.writeAddress, depthTexels.size() *
                                 sizeof(uint32_t), depthProbe, error)) {
            error = "Rendered depth target range is not readable for rollback: " + error;
            destroyResources();
            return false;
        }
    }
    // This is the commit point. Once writeback starts, a cancellation that
    // arrives later cannot be reported as discarding a target that was written;
    // the submission completes and is counted as successful. A write failure
    // rolls every destination back to its pre-submission bytes before the
    // submission is reported as failed.
    auto rollbackTargets = [&](size_t writtenColors, bool depthTouched) {
        std::string rollbackError;
        for (size_t index = 0; index < writtenColors; ++index) {
            if (!gpuMemory.WriteBytes(colorTargets[index].baseAddress,
                                      targetProbes[index], rollbackError)) {
                error += " Rollback of color target " + std::to_string(index) +
                         " failed: " + rollbackError;
            }
        }
        if (depthTouched && !depthProbe.empty() &&
            !gpuMemory.WriteBytes(depthState.writeAddress, depthProbe, rollbackError)) {
            error += " Rollback of the depth target failed: " + rollbackError;
        }
    };
    for (size_t index = 0; index < colorTargets.size(); ++index) {
        if (!gpuMemory.WriteBytes(colorTargets[index].baseAddress,
                                  colorPixels[index], error)) {
            rollbackTargets(index, false);
            error = "Rendered pixels for color target " + std::to_string(index) +
                    " could not be written back to guest memory: " + error;
            destroyResources();
            return false;
        }
    }
    if (!depthTexels.empty()) {
        std::vector<uint8_t> depthBytes(depthTexels.size() * sizeof(uint32_t));
        std::memcpy(depthBytes.data(), depthTexels.data(), depthBytes.size());
        if (!gpuMemory.WriteBytes(depthState.writeAddress, depthBytes, error)) {
            rollbackTargets(colorTargets.size(), true);
            error = "Rendered depth could not be written back to guest memory: " + error;
            destroyResources();
            return false;
        }
    }

    destroyResources();
    // The descriptor set and every texture it referenced are gone now, so the
    // cache may evict entries without invalidating an in-flight command.
    if (textureCache) textureCache->Trim();
    result.rendered = true;
    return true;
}

bool ExecuteComputeWithContext(Memory::IVirtualMemory& memory,
                               const AgcCommandList& commandList,
                               VulkanContext& context,
                               GpuExecutionResult& result, std::string& error,
                               GpuExecutionOptions options) {
    result = {};
    result.vulkanAvailable = true;
    result.deviceName = context.DeviceName();
    result.commandList = commandList;
    error.clear();
    if (!GpuExecutor::ValidateComputeCommand(commandList, error)) return false;
    const AgcDispatchCommand& dispatch = commandList.dispatches.front();
    result.dispatchGroups[0] = dispatch.groups[0];
    result.dispatchGroups[1] = dispatch.groups[1];
    result.dispatchGroups[2] = dispatch.groups[2];
    result.computeShaderAddress = commandList.ComputeShaderAddress();

    GcnDecoder decoder;
    GcnProgram program;
    if (!decoder.Decode(memory, result.computeShaderAddress, program, error)) {
        error = "Compute shader at 0x" +
                [&] { std::ostringstream out; out << std::hex
                    << result.computeShaderAddress; return out.str(); }() +
                ": " + error;
        return false;
    }
    ShaderTranslationOptions translation;
    translation.bufferBindingBase = 0;
    ShaderTranslator translator;
    SpirvModule module;
    if (!translator.Translate(program, ShaderStage::Compute, translation,
                              module, error)) {
        return false;
    }
    if (module.buffers.size() != 1 || module.buffers.front().uniform) {
        error = "Compute requires exactly one storage-buffer V# at user-data SGPR 0.";
        return false;
    }
    if (module.buffers.front().storeDwords.empty()) {
        error = "Compute requires at least one BUFFER_STORE_DWORD in the storage buffer.";
        return false;
    }
    if (module.usesPushConstants) {
        error = "Compute user-SGPR push constants are not modeled.";
        return false;
    }
    const ShaderBufferBinding& binding = module.buffers.front();
    std::array<uint32_t, 32> userData{};
    for (uint32_t index = 0; index < userData.size(); ++index) {
        const auto found = commandList.shaderRegisters.find(
            AgcRegisters::SpiShaderUserDataCs0 + index);
        if (found != commandList.shaderRegisters.end()) {
            userData[index] = found->second;
        }
    }
    if (binding.baseSgpr + 3u >= userData.size()) {
        error = "Compute storage-buffer V# is not wholly inside user SGPRs.";
        return false;
    }
    AgcBufferDescriptor descriptor;
    if (!DecodeBufferDescriptor(userData.data() + binding.baseSgpr,
                                descriptor, error)) {
        error = "Compute storage buffer: " + error;
        return false;
    }
    const uint64_t requiredBytes =
        (static_cast<uint64_t>(binding.maximumStoreDword) + 1ull) * 4ull;
    if (descriptor.sizeBytes < requiredBytes) {
        error = "Compute storage buffer is smaller than the shader's BUFFER_STORE_DWORD offset.";
        return false;
    }
    if (descriptor.sizeBytes > 64ull * 1024ull * 1024ull) {
        error = "Compute storage buffer exceeds the 64 MiB limit.";
        return false;
    }
    std::vector<uint8_t> sourceBytes;
    GuestGpuMemory guest(memory);
    if (!guest.ReadBytes(descriptor.baseAddress,
                         static_cast<size_t>(descriptor.sizeBytes), sourceBytes,
                         error)) {
        error = "Compute storage buffer is not readable: " + error;
        return false;
    }

    result.storageBytes = static_cast<uint32_t>(descriptor.sizeBytes);

    HostBuffer storage;
    if (!CreateHostBuffer(context.PhysicalDevice(), context.Device(),
                          sourceBytes.data(), sourceBytes.size(),
                          VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, storage, error)) {
        return false;
    }

    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkShaderModule shaderModule = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet descriptorSet = VK_NULL_HANDLE;
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    auto destroy = [&]() {
        const bool defer = result.queueUnsafe || result.deviceLost;
        const VkDevice device = context.Device();
        const VkCommandPool commandPool = context.CommandPool();
        const VkFence pendingFence = fence;
        const VkCommandBuffer pendingCommandBuffer = commandBuffer;
        const VkDescriptorPool pendingPool = pool;
        const VkPipeline pendingPipeline = pipeline;
        const VkPipelineLayout pendingLayout = pipelineLayout;
        const VkDescriptorSetLayout pendingSetLayout = setLayout;
        const VkShaderModule pendingModule = shaderModule;
        const HostBuffer pendingStorage = storage;
        auto release = [=]() {
            if (pendingFence != VK_NULL_HANDLE) {
                vkDestroyFence(device, pendingFence, nullptr);
            }
            if (pendingCommandBuffer != VK_NULL_HANDLE) {
                vkFreeCommandBuffers(device, commandPool, 1,
                                     &pendingCommandBuffer);
            }
            if (pendingPool != VK_NULL_HANDLE) {
                vkDestroyDescriptorPool(device, pendingPool, nullptr);
            }
            if (pendingPipeline != VK_NULL_HANDLE) {
                vkDestroyPipeline(device, pendingPipeline, nullptr);
            }
            if (pendingLayout != VK_NULL_HANDLE) {
                vkDestroyPipelineLayout(device, pendingLayout, nullptr);
            }
            if (pendingSetLayout != VK_NULL_HANDLE) {
                vkDestroyDescriptorSetLayout(device, pendingSetLayout, nullptr);
            }
            if (pendingModule != VK_NULL_HANDLE) {
                vkDestroyShaderModule(device, pendingModule, nullptr);
            }
            if (pendingStorage.buffer != VK_NULL_HANDLE) {
                vkDestroyBuffer(device, pendingStorage.buffer, nullptr);
            }
            if (pendingStorage.memory != VK_NULL_HANDLE) {
                vkFreeMemory(device, pendingStorage.memory, nullptr);
            }
        };
        if (defer) context.DeferCleanup(release);
        else release();
        fence = VK_NULL_HANDLE;
        commandBuffer = VK_NULL_HANDLE;
        pool = VK_NULL_HANDLE;
        pipeline = VK_NULL_HANDLE;
        pipelineLayout = VK_NULL_HANDLE;
        setLayout = VK_NULL_HANDLE;
        shaderModule = VK_NULL_HANDLE;
        storage = {};
    };

    VkDescriptorSetLayoutBinding layoutBinding{};
    layoutBinding.binding = binding.binding;
    layoutBinding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    layoutBinding.descriptorCount = 1;
    layoutBinding.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo layoutInfo{};
    layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    layoutInfo.bindingCount = 1;
    layoutInfo.pBindings = &layoutBinding;
    if (vkCreateDescriptorSetLayout(context.Device(), &layoutInfo, nullptr,
                                    &setLayout) != VK_SUCCESS) {
        error = "vkCreateDescriptorSetLayout failed for compute.";
        destroy();
        return false;
    }
    VkPipelineLayoutCreateInfo pipelineLayoutInfo{};
    pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipelineLayoutInfo.setLayoutCount = 1;
    pipelineLayoutInfo.pSetLayouts = &setLayout;
    if (vkCreatePipelineLayout(context.Device(), &pipelineLayoutInfo, nullptr,
                               &pipelineLayout) != VK_SUCCESS) {
        error = "vkCreatePipelineLayout failed for compute.";
        destroy();
        return false;
    }
    VkShaderModuleCreateInfo shaderInfo{};
    shaderInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    shaderInfo.codeSize = module.words.size() * sizeof(uint32_t);
    shaderInfo.pCode = module.words.data();
    if (vkCreateShaderModule(context.Device(), &shaderInfo, nullptr,
                              &shaderModule) != VK_SUCCESS) {
        error = "vkCreateShaderModule failed for compute.";
        destroy();
        return false;
    }
    VkComputePipelineCreateInfo pipelineInfo{};
    pipelineInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    pipelineInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipelineInfo.stage.module = shaderModule;
    pipelineInfo.stage.pName = "main";
    pipelineInfo.layout = pipelineLayout;
    if (vkCreateComputePipelines(context.Device(), VK_NULL_HANDLE, 1,
                                 &pipelineInfo, nullptr, &pipeline) != VK_SUCCESS) {
        error = "vkCreateComputePipelines failed.";
        destroy();
        return false;
    }

    VkDescriptorPoolSize poolSize{};
    poolSize.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    poolSize.descriptorCount = 1;
    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets = 1;
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes = &poolSize;
    if (vkCreateDescriptorPool(context.Device(), &poolInfo, nullptr, &pool) != VK_SUCCESS) {
        error = "vkCreateDescriptorPool failed for compute.";
        destroy();
        return false;
    }
    VkDescriptorSetAllocateInfo allocateSet{};
    allocateSet.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    allocateSet.descriptorPool = pool;
    allocateSet.descriptorSetCount = 1;
    allocateSet.pSetLayouts = &setLayout;
    if (vkAllocateDescriptorSets(context.Device(), &allocateSet, &descriptorSet) != VK_SUCCESS) {
        error = "vkAllocateDescriptorSets failed for compute.";
        destroy();
        return false;
    }
    VkDescriptorBufferInfo bufferInfo{};
    bufferInfo.buffer = storage.buffer;
    bufferInfo.offset = 0;
    bufferInfo.range = storage.size;
    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = descriptorSet;
    write.dstBinding = binding.binding;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write.pBufferInfo = &bufferInfo;
    vkUpdateDescriptorSets(context.Device(), 1, &write, 0, nullptr);

    VkCommandBufferAllocateInfo allocateBuffer{};
    allocateBuffer.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocateBuffer.commandPool = context.CommandPool();
    allocateBuffer.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocateBuffer.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(context.Device(), &allocateBuffer,
                                  &commandBuffer) != VK_SUCCESS) {
        error = "vkAllocateCommandBuffers failed for compute.";
        destroy();
        return false;
    }
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(commandBuffer, &begin);
    vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                            pipelineLayout, 0, 1, &descriptorSet, 0, nullptr);
    vkCmdDispatch(commandBuffer, dispatch.groups[0], dispatch.groups[1],
                  dispatch.groups[2]);
    VkMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0,
                         nullptr, 0, nullptr);
    vkEndCommandBuffer(commandBuffer);
    if (IsCancelled(options)) {
        result.cancelled = true;
        error = "Compute submission was cancelled before queue submission.";
        destroy();
        return false;
    }
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vkCreateFence(context.Device(), &fenceInfo, nullptr, &fence) != VK_SUCCESS) {
        error = "vkCreateFence failed for compute.";
        destroy();
        return false;
    }
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &commandBuffer;
    if (vkQueueSubmit(context.Queue(), 1, &submit, fence) != VK_SUCCESS) {
        result.queueUnsafe = true;
        context.DeferFence(fence);
        fence = VK_NULL_HANDLE;
        error = "Compute queue submission failed.";
        destroy();
        return false;
    }
    if (!WaitForFence(context.Device(), fence, options, result, error)) {
        context.DeferFence(fence);
        fence = VK_NULL_HANDLE;
        destroy();
        return false;
    }
    if (result.cancelled) {
        error = "Compute submission was cancelled and did not publish its storage buffer.";
        destroy();
        return false;
    }
    void* mapped = nullptr;
    if (vkMapMemory(context.Device(), storage.memory, 0, storage.size, 0,
                    &mapped) != VK_SUCCESS) {
        error = "vkMapMemory failed for compute readback.";
        destroy();
        return false;
    }
    std::vector<uint8_t> output(static_cast<size_t>(storage.size));
    std::memcpy(output.data(), mapped, output.size());
    vkUnmapMemory(context.Device(), storage.memory);
    if (IsCancelled(options)) {
        result.cancelled = true;
        error = "Compute submission was cancelled before writing guest memory.";
        destroy();
        return false;
    }
    // Copy back only the dwords the translated shader actually stored. Guest
    // bytes elsewhere in the declared V# range remain untouched.
    for (const uint32_t dword : binding.storeDwords) {
        const uint64_t offset = static_cast<uint64_t>(dword) * 4ull;
        if (offset > output.size() || sizeof(uint32_t) > output.size() - offset) {
            error = "Compute store offset is outside the storage buffer.";
            destroy();
            return false;
        }
        const std::vector<uint8_t> word(output.begin() +
                                            static_cast<ptrdiff_t>(offset),
                                        output.begin() +
                                            static_cast<ptrdiff_t>(offset + 4));
        if (!guest.WriteBytes(descriptor.baseAddress + offset, word, error)) {
            error = "Compute output could not be written to guest memory: " + error;
            destroy();
            return false;
        }
    }
    destroy();
    result.dispatched = true;
    return true;
}

bool GpuExecutor::ExecuteComputePrepared(Memory::IVirtualMemory& memory,
                                         const AgcCommandList& commandList,
                                         VulkanContext& context,
                                         GpuExecutionResult& result,
                                         std::string& error,
                                         GpuExecutionOptions options) const {
    return ExecuteComputeWithContext(memory, commandList, context, result,
                                     error, options);
}

bool GpuExecutor::Execute(Memory::IVirtualMemory& memory,
                          uint64_t commandBufferAddress,
                          uint64_t commandBufferSize,
                          GpuExecutionResult& result,
                          std::string& error,
                          GpuExecutionOptions options) const {
    result = {};
    error.clear();

    AgcCommandProcessor processor(memory);
    AgcCommandList commandList;
    if (!processor.Process(commandBufferAddress, commandBufferSize,
                           commandList, error)) {
        return false;
    }
    result.commandList = commandList;
    if (!commandList.dispatches.empty()) {
        if (!ValidateComputeCommand(commandList, error)) return false;
        auto context = VulkanContext::Create(error);
        if (!context) {
            result.vulkanAvailable = false;
            return false;
        }
        result.vulkanAvailable = true;
        return ExecuteComputePrepared(memory, commandList, *context, result,
                                      error, options);
    }
    AgcColorTarget colorTarget;
    if (!ValidateGraphicsCommand(commandList, colorTarget, error)) {
        return false;
    }

    auto context = VulkanContext::Create(error);
    if (!context) {
        result.vulkanAvailable = false;
        return false;
    }
    result.vulkanAvailable = true;

    const VkFormat depthFormat = static_cast<VkFormat>(
        DepthFormat(commandList.state));
    std::vector<VkFormat> colorFormats;
    for (const AgcColorTarget& attachment : commandList.ColorAttachments()) {
        const VkFormat format = static_cast<VkFormat>(ColorFormat(attachment));
        if (format == VK_FORMAT_UNDEFINED) {
            error = "A guest color attachment has no supported Vulkan format.";
            return false;
        }
        colorFormats.push_back(format);
    }
    std::shared_ptr<OffscreenTarget> offscreen(
        OffscreenTarget::CreateMrt(
            context->PhysicalDevice(), context->Device(), colorTarget.Width(),
            colorTarget.Height(), colorFormats, depthFormat, error));
    if (!offscreen) return false;

    std::shared_ptr<PipelineCache> pipelines(PipelineCache::Create(
        context->Device(), offscreen->RenderPass(), offscreen->Extent(),
        depthFormat, error));
    if (!pipelines) return false;

    std::shared_ptr<TextureUploadCache> textureCache(
        TextureUploadCache::Create(*context, 64, 128ull * 1024ull * 1024ull,
                                   error));
    if (!textureCache) return false;
    const bool executed = ExecutePrepared(
        memory, commandList, *context, *offscreen, *pipelines, result, error,
        options, textureCache.get());
    if ((result.queueUnsafe || result.deviceLost) && context) {
        // The queue may still reference the target, pipelines and cached
        // textures. Keep them alive until the context's next successful idle.
        context->DeferCleanup([offscreen, pipelines, textureCache]() {});
    }
    return executed;
}

} // namespace Layra::Core::Gpu
