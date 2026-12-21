// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <vulkan/vulkan.h>

namespace Layra::Core::Gpu {

class VulkanContext;

/// Typed classification for a readback attempt. Readback happens after the
/// render submission, so a failure here must not be reported as an ordinary
/// rendering rejection without preserving whether queue-owned work is still
/// live.
enum class ReadbackStatus {
    Success,
    Cancelled,
    TimedOut,
    DeviceLost,
    VulkanError,
};

struct ReadbackResult {
    ReadbackStatus status = ReadbackStatus::VulkanError;
    /// True when a submitted copy did not reach a known terminal state. Its
    /// fence, command buffer, buffer and memory are deferred to the context's
    /// device-idle cleanup and must not be reused by the service.
    bool queueUnsafe = false;
    std::string error;

    bool Succeeded() const { return status == ReadbackStatus::Success; }
};

/// A single-sample color image with a render pass that clears to black and
/// leaves the image ready for transfer-source readback. The target has no host
/// pointer into guest memory; readback is explicit.
class OffscreenTarget {
public:
    static std::unique_ptr<OffscreenTarget> Create(
        VkPhysicalDevice physicalDevice, VkDevice device,
        uint32_t width, uint32_t height, VkFormat format, std::string& error);
    static std::unique_ptr<OffscreenTarget> Create(
        VkPhysicalDevice physicalDevice, VkDevice device,
        uint32_t width, uint32_t height, VkFormat format,
        VkFormat depthStencilFormat, std::string& error);
    /// Creates a single-render-pass target with 1..8 color attachments. All
    /// attachments share the extent; formats may be RGBA8 or BGRA8. The first
    /// attachment is the legacy single-target view used by ReadPixels.
    static std::unique_ptr<OffscreenTarget> CreateMrt(
        VkPhysicalDevice physicalDevice, VkDevice device,
        uint32_t width, uint32_t height,
        const std::vector<VkFormat>& colorFormats,
        VkFormat depthStencilFormat, std::string& error);
    ~OffscreenTarget();

    OffscreenTarget(const OffscreenTarget&) = delete;
    OffscreenTarget& operator=(const OffscreenTarget&) = delete;

    VkImage Image() const { return ColorImage(0); }
    VkImageView View() const { return ColorView(0); }
    uint32_t ColorCount() const {
        return static_cast<uint32_t>(colorImages_.size());
    }
    VkImage ColorImage(uint32_t index) const {
        return index < colorImages_.size() ? colorImages_[index] : VK_NULL_HANDLE;
    }
    VkImageView ColorView(uint32_t index) const {
        return index < colorViews_.size() ? colorViews_[index] : VK_NULL_HANDLE;
    }
    VkFormat ColorFormat(uint32_t index) const {
        return index < colorFormats_.size() ? colorFormats_[index]
                                            : VK_FORMAT_UNDEFINED;
    }
    VkRenderPass RenderPass() const { return renderPass_; }
    VkFramebuffer Framebuffer() const { return framebuffer_; }
    VkExtent2D Extent() const { return extent_; }
    VkFormat Format() const { return format_; }
    VkFormat DepthFormat() const { return depthFormat_; }
    bool HasDepth() const { return depthImage_ != VK_NULL_HANDLE; }
    VkImage DepthImage() const { return depthImage_; }
    VkImageView DepthView() const { return depthView_; }

    /// Clears the target with the supplied color and waits for completion.
    bool Clear(VkQueue queue, VkCommandPool commandPool,
               const VkClearColorValue& color, std::string& error);

    /// Copies the image into host memory as tightly packed RGBA8 bytes. The
    /// queue wait is bounded and the returned status distinguishes cancellation,
    /// timeout, device loss and other Vulkan failures. `queueUnsafe` preserves
    /// whether the queue may still own the submitted copy resources.
    ReadbackResult ReadPixels(VulkanContext& context,
                              std::vector<uint8_t>& pixels,
                              const std::atomic_bool* cancellation = nullptr,
                              uint32_t fenceTimeoutMs = 30000);
    ReadbackResult ReadPixelsAt(uint32_t index, VulkanContext& context,
                                std::vector<uint8_t>& pixels,
                                const std::atomic_bool* cancellation = nullptr,
                                uint32_t fenceTimeoutMs = 30000);

    /// Copies the depth aspect into tightly packed raw texels. Every supported
    /// depth format occupies four bytes per pixel (D32_SFLOAT and D24S8).
    ReadbackResult ReadDepth(VulkanContext& context,
                             std::vector<uint32_t>& texels,
                             const std::atomic_bool* cancellation = nullptr,
                             uint32_t fenceTimeoutMs = 30000);

    /// Copies the stencil aspect into one byte per pixel. Only combined
    /// D24S8/D32S8 targets expose this; a depth-only target is rejected by name.
    ReadbackResult ReadStencil(VulkanContext& context,
                               std::vector<uint8_t>& values,
                               const std::atomic_bool* cancellation = nullptr,
                               uint32_t fenceTimeoutMs = 30000);

#ifdef LAYRA_ENABLE_TEST_FAILURES
    /// Deterministic test seam for exercising the service's queue-unsafe fault
    /// transition without inducing a real device loss. Only E2E test builds
    /// define LAYRA_ENABLE_TEST_FAILURES; production does not include this API.
    struct TestFailure {
        ReadbackStatus status = ReadbackStatus::VulkanError;
        bool queueUnsafe = false;
        std::string error;
    };
    static void SetTestFailure(TestFailure failure);
    static void ClearTestFailure();
#endif

private:
    OffscreenTarget() = default;

    VkPhysicalDevice physicalDevice_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    std::vector<VkImage> colorImages_;
    std::vector<VkDeviceMemory> colorMemories_;
    std::vector<VkImageView> colorViews_;
    std::vector<VkFormat> colorFormats_;
    VkImage depthImage_ = VK_NULL_HANDLE;
    VkDeviceMemory depthMemory_ = VK_NULL_HANDLE;
    VkImageView depthView_ = VK_NULL_HANDLE;
    VkRenderPass renderPass_ = VK_NULL_HANDLE;
    VkFramebuffer framebuffer_ = VK_NULL_HANDLE;
    VkExtent2D extent_{};
    VkFormat format_ = VK_FORMAT_UNDEFINED;
    VkFormat depthFormat_ = VK_FORMAT_UNDEFINED;
};

} // namespace Layra::Core::Gpu
