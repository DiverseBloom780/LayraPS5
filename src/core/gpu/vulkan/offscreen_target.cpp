// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "offscreen_target.h"
#include "vulkan_context.h"

#include <chrono>
#include <cstring>
#include <optional>
#include <sstream>
#include <utility>

namespace Layra::Core::Gpu {
namespace {

std::string ResultText(VkResult result) {
    std::ostringstream out;
    out << "VkResult " << static_cast<int>(result);
    return out.str();
}

ReadbackStatus ClassifyReadbackFailure(VkResult result) {
    if (result == VK_ERROR_DEVICE_LOST) return ReadbackStatus::DeviceLost;
    if (result == VK_TIMEOUT) return ReadbackStatus::TimedOut;
    return ReadbackStatus::VulkanError;
}

#ifdef LAYRA_ENABLE_TEST_FAILURES
std::optional<OffscreenTarget::TestFailure> gTestFailure;
#endif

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

} // namespace

#ifdef LAYRA_ENABLE_TEST_FAILURES
void OffscreenTarget::SetTestFailure(TestFailure failure) {
    gTestFailure = std::move(failure);
}

void OffscreenTarget::ClearTestFailure() {
    gTestFailure.reset();
}
#endif

std::unique_ptr<OffscreenTarget> OffscreenTarget::Create(
    VkPhysicalDevice physicalDevice, VkDevice device, uint32_t width,
    uint32_t height, VkFormat format, std::string& error) {
    return Create(physicalDevice, device, width, height, format,
                  VK_FORMAT_UNDEFINED, error);
}

std::unique_ptr<OffscreenTarget> OffscreenTarget::Create(
    VkPhysicalDevice physicalDevice, VkDevice device, uint32_t width,
    uint32_t height, VkFormat format, VkFormat depthStencilFormat,
    std::string& error) {
    return CreateMrt(physicalDevice, device, width, height,
                     std::vector<VkFormat>{format}, depthStencilFormat, error);
}

std::unique_ptr<OffscreenTarget> OffscreenTarget::CreateMrt(
    VkPhysicalDevice physicalDevice, VkDevice device, uint32_t width,
    uint32_t height, const std::vector<VkFormat>& colorFormats,
    VkFormat depthStencilFormat, std::string& error) {
    error.clear();
    if (physicalDevice == VK_NULL_HANDLE || device == VK_NULL_HANDLE) {
        error = "Offscreen target requires a live Vulkan device.";
        return nullptr;
    }
    if (width == 0 || height == 0 || width > 16384 || height > 16384) {
        error = "Offscreen target dimensions are outside the supported range.";
        return nullptr;
    }
    if (colorFormats.empty() || colorFormats.size() > 8) {
        error = "Offscreen target requires one to eight color attachments.";
        return nullptr;
    }
    for (VkFormat format : colorFormats) {
        if (format != VK_FORMAT_R8G8B8A8_UNORM &&
            format != VK_FORMAT_B8G8R8A8_UNORM) {
            error = "Offscreen target supports only RGBA8/BGRA8 UNORM formats.";
            return nullptr;
        }
    }
    if (depthStencilFormat != VK_FORMAT_UNDEFINED &&
        depthStencilFormat != VK_FORMAT_D32_SFLOAT &&
        depthStencilFormat != VK_FORMAT_D32_SFLOAT_S8_UINT &&
        depthStencilFormat != VK_FORMAT_D24_UNORM_S8_UINT &&
        depthStencilFormat != VK_FORMAT_D16_UNORM) {
        error = "Offscreen target supports only D32, D32S8, D24S8 and D16 depth.";
        return nullptr;
    }

    auto target = std::unique_ptr<OffscreenTarget>(new OffscreenTarget());
    target->physicalDevice_ = physicalDevice;
    target->device_ = device;
    target->extent_ = {width, height};
    target->colorFormats_ = colorFormats;
    target->format_ = colorFormats.front();
    target->depthFormat_ = depthStencilFormat;

    VkImageCreateInfo imageInfo{};
    imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.extent = {width, height, 1};
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult result = VK_SUCCESS;
    for (uint32_t index = 0; index < colorFormats.size(); ++index) {
        imageInfo.format = colorFormats[index];
        VkImage image = VK_NULL_HANDLE;
        result = vkCreateImage(device, &imageInfo, nullptr, &image);
        if (result != VK_SUCCESS) {
            error = "vkCreateImage failed for color attachment " +
                    std::to_string(index) + ": " + ResultText(result) + ".";
            return nullptr;
        }
        target->colorImages_.push_back(image);

        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(device, image, &requirements);
        const uint32_t memoryType = FindMemoryType(
            physicalDevice, requirements.memoryTypeBits,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, error);
        if (memoryType == UINT32_MAX) return nullptr;
        VkMemoryAllocateInfo allocation{};
        allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocation.allocationSize = requirements.size;
        allocation.memoryTypeIndex = memoryType;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        result = vkAllocateMemory(device, &allocation, nullptr, &memory);
        if (result != VK_SUCCESS) {
            error = "vkAllocateMemory for the target failed: " + ResultText(result) + ".";
            return nullptr;
        }
        target->colorMemories_.push_back(memory);
        result = vkBindImageMemory(device, image, memory, 0);
        if (result != VK_SUCCESS) {
            error = "vkBindImageMemory failed: " + ResultText(result) + ".";
            return nullptr;
        }

        VkImageViewCreateInfo viewInfo{};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = image;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = colorFormats[index];
        viewInfo.components = {
            VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
            VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
        viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        viewInfo.subresourceRange.baseMipLevel = 0;
        viewInfo.subresourceRange.levelCount = 1;
        viewInfo.subresourceRange.baseArrayLayer = 0;
        viewInfo.subresourceRange.layerCount = 1;
        VkImageView view = VK_NULL_HANDLE;
        result = vkCreateImageView(device, &viewInfo, nullptr, &view);
        if (result != VK_SUCCESS) {
            error = "vkCreateImageView failed for color attachment " +
                    std::to_string(index) + ": " + ResultText(result) + ".";
            return nullptr;
        }
        target->colorViews_.push_back(view);
    }

    if (depthStencilFormat != VK_FORMAT_UNDEFINED) {
        VkImageCreateInfo depthInfo = imageInfo;
        depthInfo.format = depthStencilFormat;
        depthInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                          VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        result = vkCreateImage(device, &depthInfo, nullptr, &target->depthImage_);
        if (result != VK_SUCCESS) {
            error = "vkCreateImage for depth failed: " + ResultText(result) + ".";
            return nullptr;
        }
        VkMemoryRequirements depthRequirements{};
        vkGetImageMemoryRequirements(device, target->depthImage_, &depthRequirements);
        const uint32_t depthMemoryType = FindMemoryType(
            physicalDevice, depthRequirements.memoryTypeBits,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, error);
        if (depthMemoryType == UINT32_MAX) return nullptr;
        VkMemoryAllocateInfo depthAllocation{};
        depthAllocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        depthAllocation.allocationSize = depthRequirements.size;
        depthAllocation.memoryTypeIndex = depthMemoryType;
        result = vkAllocateMemory(device, &depthAllocation, nullptr,
                                  &target->depthMemory_);
        if (result != VK_SUCCESS) {
            error = "vkAllocateMemory for depth failed: " + ResultText(result) + ".";
            return nullptr;
        }
        result = vkBindImageMemory(device, target->depthImage_,
                                   target->depthMemory_, 0);
        if (result != VK_SUCCESS) {
            error = "vkBindImageMemory for depth failed: " + ResultText(result) + ".";
            return nullptr;
        }
        VkImageViewCreateInfo depthViewInfo{};
        depthViewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        depthViewInfo.image = target->depthImage_;
        depthViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        depthViewInfo.format = depthStencilFormat;
        depthViewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        if (depthStencilFormat == VK_FORMAT_D24_UNORM_S8_UINT ||
            depthStencilFormat == VK_FORMAT_D32_SFLOAT_S8_UINT) {
            depthViewInfo.subresourceRange.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
        }
        depthViewInfo.subresourceRange.baseMipLevel = 0;
        depthViewInfo.subresourceRange.levelCount = 1;
        depthViewInfo.subresourceRange.baseArrayLayer = 0;
        depthViewInfo.subresourceRange.layerCount = 1;
        result = vkCreateImageView(device, &depthViewInfo, nullptr,
                                   &target->depthView_);
        if (result != VK_SUCCESS) {
            error = "vkCreateImageView for depth failed: " + ResultText(result) + ".";
            return nullptr;
        }
    }

    const uint32_t colorCount = static_cast<uint32_t>(colorFormats.size());
    std::vector<VkAttachmentDescription> attachments(colorCount +
                                                     (target->HasDepth() ? 1u : 0u));
    for (uint32_t index = 0; index < colorCount; ++index) {
        attachments[index].format = colorFormats[index];
        attachments[index].samples = VK_SAMPLE_COUNT_1_BIT;
        attachments[index].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        attachments[index].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        attachments[index].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachments[index].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        attachments[index].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        attachments[index].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    }
    std::vector<VkAttachmentReference> colorReferences(colorCount);
    for (uint32_t index = 0; index < colorCount; ++index) {
        colorReferences[index].attachment = index;
        colorReferences[index].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    }
    VkAttachmentReference depthReference{};
    const bool hasDepth = target->HasDepth();
    if (hasDepth) {
        const bool hasStencil =
            depthStencilFormat == VK_FORMAT_D24_UNORM_S8_UINT ||
            depthStencilFormat == VK_FORMAT_D32_SFLOAT_S8_UINT;
        VkAttachmentDescription& depthAttachment = attachments.back();
        depthAttachment.format = depthStencilFormat;
        depthAttachment.samples = VK_SAMPLE_COUNT_1_BIT;
        depthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        depthAttachment.stencilLoadOp = hasStencil
            ? VK_ATTACHMENT_LOAD_OP_CLEAR
            : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        depthAttachment.stencilStoreOp = hasStencil
            ? VK_ATTACHMENT_STORE_OP_STORE
            : VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depthAttachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        depthAttachment.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        depthReference.attachment = colorCount;
        depthReference.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    }
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = colorCount;
    subpass.pColorAttachments = colorReferences.data();
    subpass.pDepthStencilAttachment = hasDepth ? &depthReference : nullptr;
    VkSubpassDependency dependencies[2]{};
    dependencies[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    dependencies[0].dstSubpass = 0;
    dependencies[0].srcStageMask =
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
        (hasDepth ? (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                     VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT)
                  : 0);
    dependencies[0].dstStageMask = dependencies[0].srcStageMask;
    dependencies[0].dstAccessMask =
        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
        (hasDepth ? (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                     VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT)
                  : 0);
    dependencies[1].srcSubpass = 0;
    dependencies[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dependencies[1].srcStageMask =
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
        (hasDepth ? VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT : 0);
    dependencies[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    dependencies[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    VkRenderPassCreateInfo renderPassInfo{};
    renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    renderPassInfo.attachmentCount = static_cast<uint32_t>(attachments.size());
    renderPassInfo.pAttachments = attachments.data();
    renderPassInfo.subpassCount = 1;
    renderPassInfo.pSubpasses = &subpass;
    renderPassInfo.dependencyCount = 2;
    renderPassInfo.pDependencies = dependencies;
    result = vkCreateRenderPass(device, &renderPassInfo, nullptr, &target->renderPass_);
    if (result != VK_SUCCESS) {
        error = "vkCreateRenderPass failed: " + ResultText(result) + ".";
        return nullptr;
    }

    std::vector<VkImageView> framebufferViews = target->colorViews_;
    if (hasDepth) framebufferViews.push_back(target->depthView_);
    VkFramebufferCreateInfo framebufferInfo{};
    framebufferInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    framebufferInfo.renderPass = target->renderPass_;
    framebufferInfo.attachmentCount = static_cast<uint32_t>(framebufferViews.size());
    framebufferInfo.pAttachments = framebufferViews.data();
    framebufferInfo.width = width;
    framebufferInfo.height = height;
    framebufferInfo.layers = 1;
    result = vkCreateFramebuffer(device, &framebufferInfo, nullptr, &target->framebuffer_);
    if (result != VK_SUCCESS) {
        error = "vkCreateFramebuffer failed: " + ResultText(result) + ".";
        return nullptr;
    }
    return target;
}

bool OffscreenTarget::Clear(VkQueue queue, VkCommandPool commandPool,
                            const VkClearColorValue& color, std::string& error) {
    error.clear();
    VkCommandBufferAllocateInfo allocate{};
    allocate.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocate.commandPool = commandPool;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    VkResult result = vkAllocateCommandBuffers(device_, &allocate, &commandBuffer);
    if (result != VK_SUCCESS) {
        error = "vkAllocateCommandBuffers failed: " + ResultText(result) + ".";
        return false;
    }
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(commandBuffer, &begin) != VK_SUCCESS) {
        vkFreeCommandBuffers(device_, commandPool, 1, &commandBuffer);
        error = "vkBeginCommandBuffer failed for target clear.";
        return false;
    }
    std::vector<VkClearValue> clearValues(size_t{ColorCount()} +
                                          (HasDepth() ? 1u : 0u));
    for (uint32_t index = 0; index < ColorCount(); ++index) {
        clearValues[index].color = color;
    }
    if (HasDepth()) clearValues.back().depthStencil = {1.0f, 0};
    VkRenderPassBeginInfo pass{};
    pass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    pass.renderPass = renderPass_;
    pass.framebuffer = framebuffer_;
    pass.renderArea = {{0, 0}, extent_};
    pass.clearValueCount = static_cast<uint32_t>(clearValues.size());
    pass.pClearValues = clearValues.data();
    vkCmdBeginRenderPass(commandBuffer, &pass, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdEndRenderPass(commandBuffer);
    if (vkEndCommandBuffer(commandBuffer) != VK_SUCCESS) {
        vkFreeCommandBuffers(device_, commandPool, 1, &commandBuffer);
        error = "vkEndCommandBuffer failed for target clear.";
        return false;
    }
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    result = vkCreateFence(device_, &fenceInfo, nullptr, &fence);
    if (result != VK_SUCCESS) {
        vkFreeCommandBuffers(device_, commandPool, 1, &commandBuffer);
        error = "vkCreateFence failed: " + ResultText(result) + ".";
        return false;
    }
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &commandBuffer;
    result = vkQueueSubmit(queue, 1, &submit, fence);
    if (result == VK_SUCCESS) {
        result = vkWaitForFences(device_, 1, &fence, VK_TRUE, UINT64_MAX);
    }
    vkDestroyFence(device_, fence, nullptr);
    vkFreeCommandBuffers(device_, commandPool, 1, &commandBuffer);
    if (result != VK_SUCCESS) {
        error = "Target clear submission failed: " + ResultText(result) + ".";
        return false;
    }
    return true;
}

ReadbackResult OffscreenTarget::ReadPixels(VulkanContext& context,
                                           std::vector<uint8_t>& pixels,
                                           const std::atomic_bool* cancellation,
                                           uint32_t fenceTimeoutMs) {
    return ReadPixelsAt(0, context, pixels, cancellation, fenceTimeoutMs);
}

ReadbackResult OffscreenTarget::ReadPixelsAt(uint32_t index,
                                             VulkanContext& context,
                                             std::vector<uint8_t>& pixels,
                                             const std::atomic_bool* cancellation,
                                             uint32_t fenceTimeoutMs) {
    ReadbackResult outcome;
    pixels.clear();
    if (index >= ColorCount() || ColorImage(index) == VK_NULL_HANDLE) {
        outcome.error = "Readback color attachment index is out of range.";
        return outcome;
    }
#ifdef LAYRA_ENABLE_TEST_FAILURES
    if (gTestFailure) {
        outcome.status = gTestFailure->status;
        outcome.queueUnsafe = gTestFailure->queueUnsafe;
        outcome.error = gTestFailure->error;
        return outcome;
    }
#endif
    const VkDevice device = context.Device();
    const VkQueue queue = context.Queue();
    const VkCommandPool commandPool = context.CommandPool();
    if (device == VK_NULL_HANDLE || queue == VK_NULL_HANDLE ||
        commandPool == VK_NULL_HANDLE) {
        outcome.error = "Readback requires a live Vulkan device, queue and command pool.";
        return outcome;
    }
    if (cancellation && cancellation->load(std::memory_order_acquire)) {
        outcome.status = ReadbackStatus::Cancelled;
        outcome.error = "Graphics readback was cancelled before submission.";
        return outcome;
    }
    const VkDeviceSize byteSize =
        static_cast<VkDeviceSize>(extent_.width) * extent_.height * 4u;
    VkBufferCreateInfo bufferInfo{};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = byteSize;
    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkResult result = vkCreateBuffer(device_, &bufferInfo, nullptr, &buffer);
    if (result != VK_SUCCESS) {
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "vkCreateBuffer for readback failed: " + ResultText(result) + ".";
        return outcome;
    }
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(device_, buffer, &requirements);
    const uint32_t memoryType = FindMemoryType(
        physicalDevice_, requirements.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        outcome.error);
    if (memoryType == UINT32_MAX) {
        vkDestroyBuffer(device_, buffer, nullptr);
        return outcome;
    }
    VkMemoryAllocateInfo allocation{};
    allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = memoryType;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    result = vkAllocateMemory(device_, &allocation, nullptr, &memory);
    if (result != VK_SUCCESS) {
        vkDestroyBuffer(device_, buffer, nullptr);
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "vkAllocateMemory for readback failed: " + ResultText(result) + ".";
        return outcome;
    }
    result = vkBindBufferMemory(device_, buffer, memory, 0);
    if (result != VK_SUCCESS) {
        vkDestroyBuffer(device_, buffer, nullptr);
        vkFreeMemory(device_, memory, nullptr);
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "vkBindBufferMemory for readback failed: " + ResultText(result) + ".";
        return outcome;
    }

    VkCommandBufferAllocateInfo allocate{};
    allocate.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocate.commandPool = commandPool;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    result = vkAllocateCommandBuffers(device_, &allocate, &commandBuffer);
    if (result != VK_SUCCESS) {
        vkDestroyBuffer(device_, buffer, nullptr);
        vkFreeMemory(device_, memory, nullptr);
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "vkAllocateCommandBuffers for readback failed: " + ResultText(result) + ".";
        return outcome;
    }
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    result = vkBeginCommandBuffer(commandBuffer, &begin);
    if (result != VK_SUCCESS) {
        vkFreeCommandBuffers(device_, commandPool, 1, &commandBuffer);
        vkDestroyBuffer(device_, buffer, nullptr);
        vkFreeMemory(device_, memory, nullptr);
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "vkBeginCommandBuffer for readback failed: " + ResultText(result) + ".";
        return outcome;
    }
    VkBufferImageCopy region{};
    region.bufferOffset = 0;
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = 0;
    region.imageSubresource.baseArrayLayer = 0;
    region.imageSubresource.layerCount = 1;
    region.imageOffset = {0, 0, 0};
    region.imageExtent = {extent_.width, extent_.height, 1};
    vkCmdCopyImageToBuffer(commandBuffer, ColorImage(index),
                          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &region);
    result = vkEndCommandBuffer(commandBuffer);
    if (result != VK_SUCCESS) {
        vkFreeCommandBuffers(device_, commandPool, 1, &commandBuffer);
        vkDestroyBuffer(device_, buffer, nullptr);
        vkFreeMemory(device_, memory, nullptr);
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "vkEndCommandBuffer for readback failed: " + ResultText(result) + ".";
        return outcome;
    }

    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    result = vkCreateFence(device, &fenceInfo, nullptr, &fence);
    if (result != VK_SUCCESS) {
        vkFreeCommandBuffers(device, commandPool, 1, &commandBuffer);
        vkDestroyBuffer(device, buffer, nullptr);
        vkFreeMemory(device, memory, nullptr);
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "vkCreateFence for readback failed: " + ResultText(result) + ".";
        return outcome;
    }
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &commandBuffer;
    result = vkQueueSubmit(queue, 1, &submit, fence);
    if (result != VK_SUCCESS) {
        // Even a failed submit call can leave driver state uncertain, so keep
        // every queue-adjacent object until device idle and make the caller
        // fault the service.
        outcome.queueUnsafe = true;
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "Target readback submission failed: " + ResultText(result) + ".";
        context.DeferCleanup([device, commandPool, commandBuffer, fence, buffer, memory] {
            if (fence != VK_NULL_HANDLE) vkDestroyFence(device, fence, nullptr);
            vkFreeCommandBuffers(device, commandPool, 1, &commandBuffer);
            vkDestroyBuffer(device, buffer, nullptr);
            vkFreeMemory(device, memory, nullptr);
        });
        return outcome;
    }

    bool cancelled = false;
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(fenceTimeoutMs == 0 ? 30000 : fenceTimeoutMs);
    while (true) {
        if (cancellation && cancellation->load(std::memory_order_acquire)) {
            cancelled = true;
        }
        result = vkWaitForFences(device, 1, &fence, VK_TRUE,
                                 std::chrono::milliseconds(50).count() * 1000000ULL);
        if (result == VK_SUCCESS) break;
        if (result == VK_TIMEOUT && !cancelled && std::chrono::steady_clock::now() < deadline) {
            continue;
        }
        break;
    }
    if (result != VK_SUCCESS) {
        // A submitted readback that did not reach a known terminal state may
        // still be referenced by the queue. Defer every object to the context's
        // device-idle cleanup; never destroy them inline.
        outcome.queueUnsafe = true;
        context.DeferCleanup([device, commandPool, commandBuffer, fence, buffer, memory] {
            if (fence != VK_NULL_HANDLE) vkDestroyFence(device, fence, nullptr);
            vkFreeCommandBuffers(device, commandPool, 1, &commandBuffer);
            vkDestroyBuffer(device, buffer, nullptr);
            vkFreeMemory(device, memory, nullptr);
        });
        if (result == VK_ERROR_DEVICE_LOST) {
            outcome.status = ReadbackStatus::DeviceLost;
            outcome.error = cancelled
                ? "Graphics readback lost the Vulkan device while cancellation was pending."
                : "Graphics readback lost the Vulkan device.";
        } else if (result != VK_TIMEOUT) {
            outcome.status = ReadbackStatus::VulkanError;
            outcome.error = "Target readback fence failed: " + ResultText(result) + ".";
        } else if (cancelled) {
            outcome.status = ReadbackStatus::Cancelled;
            outcome.error = "Graphics readback was cancelled before completion.";
        } else {
            outcome.status = ReadbackStatus::TimedOut;
            outcome.error = "Target readback fence timed out: " + ResultText(result) + ".";
        }
        return outcome;
    }
    vkDestroyFence(device, fence, nullptr);
    vkFreeCommandBuffers(device, commandPool, 1, &commandBuffer);

    void* mapped = nullptr;
    result = vkMapMemory(device, memory, 0, byteSize, 0, &mapped);
    if (result != VK_SUCCESS) {
        vkDestroyBuffer(device, buffer, nullptr);
        vkFreeMemory(device, memory, nullptr);
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "vkMapMemory for readback failed: " + ResultText(result) + ".";
        return outcome;
    }
    pixels.resize(static_cast<size_t>(byteSize));
    std::memcpy(pixels.data(), mapped, static_cast<size_t>(byteSize));
    vkUnmapMemory(device, memory);
    vkDestroyBuffer(device, buffer, nullptr);
    vkFreeMemory(device, memory, nullptr);
    outcome.status = ReadbackStatus::Success;
    return outcome;
}

ReadbackResult OffscreenTarget::ReadDepth(VulkanContext& context,
                                          std::vector<uint32_t>& texels,
                                          const std::atomic_bool* cancellation,
                                          uint32_t fenceTimeoutMs) {
    ReadbackResult outcome;
    texels.clear();
    if (depthImage_ == VK_NULL_HANDLE) {
        outcome.error = "Depth readback requested without a depth attachment.";
        return outcome;
    }
#ifdef LAYRA_ENABLE_TEST_FAILURES
    if (gTestFailure) {
        outcome.status = gTestFailure->status;
        outcome.queueUnsafe = gTestFailure->queueUnsafe;
        outcome.error = gTestFailure->error;
        return outcome;
    }
#endif
    const VkDevice device = context.Device();
    const VkQueue queue = context.Queue();
    const VkCommandPool commandPool = context.CommandPool();
    if (device == VK_NULL_HANDLE || queue == VK_NULL_HANDLE ||
        commandPool == VK_NULL_HANDLE) {
        outcome.error = "Depth readback requires a live Vulkan device, queue and command pool.";
        return outcome;
    }
    if (cancellation && cancellation->load(std::memory_order_acquire)) {
        outcome.status = ReadbackStatus::Cancelled;
        outcome.error = "Depth readback was cancelled before submission.";
        return outcome;
    }
    const VkDeviceSize bytesPerTexel =
        depthFormat_ == VK_FORMAT_D32_SFLOAT_S8_UINT ? 8u : 4u;
    const VkDeviceSize byteSize =
        static_cast<VkDeviceSize>(extent_.width) * extent_.height * bytesPerTexel;
    VkBufferCreateInfo bufferInfo{};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = byteSize;
    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkResult result = vkCreateBuffer(device, &bufferInfo, nullptr, &buffer);
    if (result != VK_SUCCESS) {
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "vkCreateBuffer for depth readback failed: " + ResultText(result) + ".";
        return outcome;
    }
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(device, buffer, &requirements);
    const uint32_t memoryType = FindMemoryType(
        physicalDevice_, requirements.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        outcome.error);
    if (memoryType == UINT32_MAX) {
        vkDestroyBuffer(device, buffer, nullptr);
        return outcome;
    }
    VkMemoryAllocateInfo allocation{};
    allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = memoryType;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    result = vkAllocateMemory(device, &allocation, nullptr, &memory);
    if (result != VK_SUCCESS) {
        vkDestroyBuffer(device, buffer, nullptr);
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "vkAllocateMemory for depth readback failed: " + ResultText(result) + ".";
        return outcome;
    }
    result = vkBindBufferMemory(device, buffer, memory, 0);
    if (result != VK_SUCCESS) {
        vkDestroyBuffer(device, buffer, nullptr);
        vkFreeMemory(device, memory, nullptr);
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "vkBindBufferMemory for depth readback failed: " + ResultText(result) + ".";
        return outcome;
    }

    VkCommandBufferAllocateInfo allocate{};
    allocate.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocate.commandPool = commandPool;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    result = vkAllocateCommandBuffers(device, &allocate, &commandBuffer);
    if (result != VK_SUCCESS) {
        vkDestroyBuffer(device, buffer, nullptr);
        vkFreeMemory(device, memory, nullptr);
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "vkAllocateCommandBuffers for depth readback failed: " + ResultText(result) + ".";
        return outcome;
    }
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    result = vkBeginCommandBuffer(commandBuffer, &begin);
    if (result != VK_SUCCESS) {
        vkFreeCommandBuffers(device, commandPool, 1, &commandBuffer);
        vkDestroyBuffer(device, buffer, nullptr);
        vkFreeMemory(device, memory, nullptr);
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "vkBeginCommandBuffer for depth readback failed: " + ResultText(result) + ".";
        return outcome;
    }
    VkBufferImageCopy region{};
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    region.imageSubresource.mipLevel = 0;
    region.imageSubresource.baseArrayLayer = 0;
    region.imageSubresource.layerCount = 1;
    region.imageOffset = {0, 0, 0};
    region.imageExtent = {extent_.width, extent_.height, 1};
    vkCmdCopyImageToBuffer(commandBuffer, depthImage_,
                          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1,
                          &region);
    result = vkEndCommandBuffer(commandBuffer);
    if (result != VK_SUCCESS) {
        vkFreeCommandBuffers(device, commandPool, 1, &commandBuffer);
        vkDestroyBuffer(device, buffer, nullptr);
        vkFreeMemory(device, memory, nullptr);
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "vkEndCommandBuffer for depth readback failed: " + ResultText(result) + ".";
        return outcome;
    }
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    result = vkCreateFence(device, &fenceInfo, nullptr, &fence);
    if (result != VK_SUCCESS) {
        vkFreeCommandBuffers(device, commandPool, 1, &commandBuffer);
        vkDestroyBuffer(device, buffer, nullptr);
        vkFreeMemory(device, memory, nullptr);
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "vkCreateFence for depth readback failed: " + ResultText(result) + ".";
        return outcome;
    }
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &commandBuffer;
    result = vkQueueSubmit(queue, 1, &submit, fence);
    if (result != VK_SUCCESS) {
        outcome.queueUnsafe = true;
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "Depth readback submission failed: " + ResultText(result) + ".";
        context.DeferCleanup([device, commandPool, commandBuffer, fence, buffer, memory] {
            if (fence != VK_NULL_HANDLE) vkDestroyFence(device, fence, nullptr);
            vkFreeCommandBuffers(device, commandPool, 1, &commandBuffer);
            vkDestroyBuffer(device, buffer, nullptr);
            vkFreeMemory(device, memory, nullptr);
        });
        return outcome;
    }
    bool cancelled = false;
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(fenceTimeoutMs == 0 ? 30000 : fenceTimeoutMs);
    while (true) {
        if (cancellation && cancellation->load(std::memory_order_acquire)) {
            cancelled = true;
        }
        result = vkWaitForFences(device, 1, &fence, VK_TRUE,
                                 std::chrono::milliseconds(50).count() * 1000000ULL);
        if (result == VK_SUCCESS) break;
        if (result == VK_TIMEOUT && !cancelled &&
            std::chrono::steady_clock::now() < deadline) {
            continue;
        }
        break;
    }
    if (result != VK_SUCCESS) {
        outcome.queueUnsafe = true;
        context.DeferCleanup([device, commandPool, commandBuffer, fence, buffer, memory] {
            if (fence != VK_NULL_HANDLE) vkDestroyFence(device, fence, nullptr);
            vkFreeCommandBuffers(device, commandPool, 1, &commandBuffer);
            vkDestroyBuffer(device, buffer, nullptr);
            vkFreeMemory(device, memory, nullptr);
        });
        if (result == VK_ERROR_DEVICE_LOST) {
            outcome.status = ReadbackStatus::DeviceLost;
            outcome.error = "Depth readback lost the Vulkan device.";
        } else if (result != VK_TIMEOUT) {
            outcome.status = ReadbackStatus::VulkanError;
            outcome.error = "Depth readback fence failed: " + ResultText(result) + ".";
        } else if (cancelled) {
            outcome.status = ReadbackStatus::Cancelled;
            outcome.error = "Depth readback was cancelled before completion.";
        } else {
            outcome.status = ReadbackStatus::TimedOut;
            outcome.error = "Depth readback fence timed out: " + ResultText(result) + ".";
        }
        return outcome;
    }
    vkDestroyFence(device, fence, nullptr);
    vkFreeCommandBuffers(device, commandPool, 1, &commandBuffer);

    void* mapped = nullptr;
    result = vkMapMemory(device, memory, 0, byteSize, 0, &mapped);
    if (result != VK_SUCCESS) {
        vkDestroyBuffer(device, buffer, nullptr);
        vkFreeMemory(device, memory, nullptr);
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "vkMapMemory for depth readback failed: " + ResultText(result) + ".";
        return outcome;
    }
    const size_t texelCount = static_cast<size_t>(extent_.width) * extent_.height;
    texels.resize(texelCount);
    if (depthFormat_ == VK_FORMAT_D32_SFLOAT_S8_UINT) {
        // D32S8 texels are eight bytes; the guest Z32 surface stores only the
        // leading float depth word. Compact the depth component, never the
        // packed stencil byte, into the readback vector.
        const auto* source = static_cast<const uint8_t*>(mapped);
        for (size_t index = 0; index < texelCount; ++index) {
            std::memcpy(&texels[index], source + index * 8u, sizeof(uint32_t));
        }
    } else {
        std::memcpy(texels.data(), mapped, static_cast<size_t>(byteSize));
    }
    vkUnmapMemory(device, memory);
    vkDestroyBuffer(device, buffer, nullptr);
    vkFreeMemory(device, memory, nullptr);
    outcome.status = ReadbackStatus::Success;
    return outcome;
}

ReadbackResult OffscreenTarget::ReadStencil(VulkanContext& context,
                                            std::vector<uint8_t>& values,
                                            const std::atomic_bool* cancellation,
                                            uint32_t fenceTimeoutMs) {
    ReadbackResult outcome;
    values.clear();
    if (depthImage_ == VK_NULL_HANDLE ||
        (depthFormat_ != VK_FORMAT_D32_SFLOAT_S8_UINT &&
         depthFormat_ != VK_FORMAT_D24_UNORM_S8_UINT)) {
        outcome.error = "Stencil readback requires a combined depth/stencil target.";
        return outcome;
    }
#ifdef LAYRA_ENABLE_TEST_FAILURES
    if (gTestFailure) {
        outcome.status = gTestFailure->status;
        outcome.queueUnsafe = gTestFailure->queueUnsafe;
        outcome.error = gTestFailure->error;
        return outcome;
    }
#endif
    const VkDevice device = context.Device();
    const VkQueue queue = context.Queue();
    const VkCommandPool commandPool = context.CommandPool();
    if (device == VK_NULL_HANDLE || queue == VK_NULL_HANDLE ||
        commandPool == VK_NULL_HANDLE) {
        outcome.error = "Stencil readback requires a live Vulkan device, queue and command pool.";
        return outcome;
    }
    if (cancellation && cancellation->load(std::memory_order_acquire)) {
        outcome.status = ReadbackStatus::Cancelled;
        outcome.error = "Stencil readback was cancelled before submission.";
        return outcome;
    }
    const VkDeviceSize byteSize =
        static_cast<VkDeviceSize>(extent_.width) * extent_.height;
    VkBufferCreateInfo bufferInfo{};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = byteSize;
    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkResult result = vkCreateBuffer(device, &bufferInfo, nullptr, &buffer);
    if (result != VK_SUCCESS) {
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "vkCreateBuffer for stencil readback failed: " + ResultText(result) + ".";
        return outcome;
    }
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(device, buffer, &requirements);
    const uint32_t memoryType = FindMemoryType(
        physicalDevice_, requirements.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        outcome.error);
    if (memoryType == UINT32_MAX) {
        vkDestroyBuffer(device, buffer, nullptr);
        return outcome;
    }
    VkMemoryAllocateInfo allocation{};
    allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = memoryType;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    result = vkAllocateMemory(device, &allocation, nullptr, &memory);
    if (result != VK_SUCCESS) {
        vkDestroyBuffer(device, buffer, nullptr);
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "vkAllocateMemory for stencil readback failed: " + ResultText(result) + ".";
        return outcome;
    }
    result = vkBindBufferMemory(device, buffer, memory, 0);
    if (result != VK_SUCCESS) {
        vkDestroyBuffer(device, buffer, nullptr);
        vkFreeMemory(device, memory, nullptr);
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "vkBindBufferMemory for stencil readback failed: " + ResultText(result) + ".";
        return outcome;
    }
    VkCommandBufferAllocateInfo allocate{};
    allocate.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocate.commandPool = commandPool;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    result = vkAllocateCommandBuffers(device, &allocate, &commandBuffer);
    if (result != VK_SUCCESS) {
        vkDestroyBuffer(device, buffer, nullptr);
        vkFreeMemory(device, memory, nullptr);
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "vkAllocateCommandBuffers for stencil readback failed: " + ResultText(result) + ".";
        return outcome;
    }
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    result = vkBeginCommandBuffer(commandBuffer, &begin);
    if (result != VK_SUCCESS) {
        vkFreeCommandBuffers(device, commandPool, 1, &commandBuffer);
        vkDestroyBuffer(device, buffer, nullptr);
        vkFreeMemory(device, memory, nullptr);
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "vkBeginCommandBuffer for stencil readback failed: " + ResultText(result) + ".";
        return outcome;
    }
    VkBufferImageCopy region{};
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
    region.imageSubresource.mipLevel = 0;
    region.imageSubresource.baseArrayLayer = 0;
    region.imageSubresource.layerCount = 1;
    region.imageExtent = {extent_.width, extent_.height, 1};
    vkCmdCopyImageToBuffer(commandBuffer, depthImage_,
                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1,
                           &region);
    result = vkEndCommandBuffer(commandBuffer);
    if (result != VK_SUCCESS) {
        vkFreeCommandBuffers(device, commandPool, 1, &commandBuffer);
        vkDestroyBuffer(device, buffer, nullptr);
        vkFreeMemory(device, memory, nullptr);
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "vkEndCommandBuffer for stencil readback failed: " + ResultText(result) + ".";
        return outcome;
    }
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    result = vkCreateFence(device, &fenceInfo, nullptr, &fence);
    if (result != VK_SUCCESS) {
        vkFreeCommandBuffers(device, commandPool, 1, &commandBuffer);
        vkDestroyBuffer(device, buffer, nullptr);
        vkFreeMemory(device, memory, nullptr);
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "vkCreateFence for stencil readback failed: " + ResultText(result) + ".";
        return outcome;
    }
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &commandBuffer;
    result = vkQueueSubmit(queue, 1, &submit, fence);
    if (result != VK_SUCCESS) {
        outcome.queueUnsafe = true;
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "Stencil readback submission failed: " + ResultText(result) + ".";
        context.DeferCleanup([device, commandPool, commandBuffer, fence, buffer, memory] {
            if (fence != VK_NULL_HANDLE) vkDestroyFence(device, fence, nullptr);
            vkFreeCommandBuffers(device, commandPool, 1, &commandBuffer);
            vkDestroyBuffer(device, buffer, nullptr);
            vkFreeMemory(device, memory, nullptr);
        });
        return outcome;
    }
    bool cancelled = false;
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(fenceTimeoutMs == 0 ? 30000 : fenceTimeoutMs);
    while (true) {
        if (cancellation && cancellation->load(std::memory_order_acquire)) {
            cancelled = true;
        }
        result = vkWaitForFences(device, 1, &fence, VK_TRUE,
                                 std::chrono::milliseconds(50).count() * 1000000ULL);
        if (result == VK_SUCCESS) break;
        if (result == VK_TIMEOUT && !cancelled && std::chrono::steady_clock::now() < deadline) {
            continue;
        }
        break;
    }
    if (result != VK_SUCCESS) {
        outcome.queueUnsafe = true;
        context.DeferCleanup([device, commandPool, commandBuffer, fence, buffer, memory] {
            if (fence != VK_NULL_HANDLE) vkDestroyFence(device, fence, nullptr);
            vkFreeCommandBuffers(device, commandPool, 1, &commandBuffer);
            vkDestroyBuffer(device, buffer, nullptr);
            vkFreeMemory(device, memory, nullptr);
        });
        if (result == VK_ERROR_DEVICE_LOST) {
            outcome.status = ReadbackStatus::DeviceLost;
            outcome.error = "Stencil readback lost the Vulkan device.";
        } else if (result != VK_TIMEOUT) {
            outcome.status = ReadbackStatus::VulkanError;
            outcome.error = "Stencil readback fence failed: " + ResultText(result) + ".";
        } else if (cancelled) {
            outcome.status = ReadbackStatus::Cancelled;
            outcome.error = "Stencil readback was cancelled before completion.";
        } else {
            outcome.status = ReadbackStatus::TimedOut;
            outcome.error = "Stencil readback fence timed out: " + ResultText(result) + ".";
        }
        return outcome;
    }
    vkDestroyFence(device, fence, nullptr);
    vkFreeCommandBuffers(device, commandPool, 1, &commandBuffer);
    void* mapped = nullptr;
    result = vkMapMemory(device, memory, 0, byteSize, 0, &mapped);
    if (result != VK_SUCCESS) {
        vkDestroyBuffer(device, buffer, nullptr);
        vkFreeMemory(device, memory, nullptr);
        outcome.status = ClassifyReadbackFailure(result);
        outcome.error = "vkMapMemory for stencil readback failed: " + ResultText(result) + ".";
        return outcome;
    }
    values.resize(static_cast<size_t>(byteSize));
    std::memcpy(values.data(), mapped, static_cast<size_t>(byteSize));
    vkUnmapMemory(device, memory);
    vkDestroyBuffer(device, buffer, nullptr);
    vkFreeMemory(device, memory, nullptr);
    outcome.status = ReadbackStatus::Success;
    return outcome;
}

OffscreenTarget::~OffscreenTarget() {
    if (device_ == VK_NULL_HANDLE) return;
    if (framebuffer_ != VK_NULL_HANDLE) vkDestroyFramebuffer(device_, framebuffer_, nullptr);
    if (depthView_ != VK_NULL_HANDLE) vkDestroyImageView(device_, depthView_, nullptr);
    for (VkImageView view : colorViews_) {
        if (view != VK_NULL_HANDLE) vkDestroyImageView(device_, view, nullptr);
    }
    if (renderPass_ != VK_NULL_HANDLE) vkDestroyRenderPass(device_, renderPass_, nullptr);
    if (depthImage_ != VK_NULL_HANDLE) vkDestroyImage(device_, depthImage_, nullptr);
    for (VkImage image : colorImages_) {
        if (image != VK_NULL_HANDLE) vkDestroyImage(device_, image, nullptr);
    }
    if (depthMemory_ != VK_NULL_HANDLE) vkFreeMemory(device_, depthMemory_, nullptr);
    for (VkDeviceMemory memory : colorMemories_) {
        if (memory != VK_NULL_HANDLE) vkFreeMemory(device_, memory, nullptr);
    }
}

} // namespace Layra::Core::Gpu
