// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <vulkan/vulkan.h>

namespace Layra::Core::Gpu {

/// Owns the process-independent Vulkan instance, selected physical device,
/// logical device and one graphics/transfer queue. Creation fails with a
/// diagnostic instead of falling back to a software or fake renderer.
class VulkanContext {
public:
    static std::unique_ptr<VulkanContext> Create(std::string& error,
                                                 bool enableValidation = false);
    ~VulkanContext();

    VulkanContext(const VulkanContext&) = delete;
    VulkanContext& operator=(const VulkanContext&) = delete;

    VkInstance Instance() const { return instance_; }
    VkPhysicalDevice PhysicalDevice() const { return physicalDevice_; }
    VkDevice Device() const { return device_; }
    VkQueue Queue() const { return queue_; }
    uint32_t QueueFamily() const { return queueFamily_; }
    VkCommandPool CommandPool() const { return commandPool_; }
    const std::string& DeviceName() const { return deviceName_; }
    uint32_t ApiVersion() const { return apiVersion_; }
    bool ValidationEnabled() const { return validationEnabled_; }
    /// True when the device was created with VkPhysicalDeviceFeatures::
    /// independentBlend, allowing per-color-attachment blend state.
    bool SupportsIndependentBlend() const { return independentBlend_; }

    /// Process-wide count of validation-layer error messages. Tests reset it
    /// before a run and fail the binary when a VUID was reported, so a
    /// validation-enabled suite cannot pass on diagnostics alone.
    static uint32_t ValidationErrorCount();
    static void ResetValidationErrorCount();

    /// Waits for all queue work owned by this context. Returns false with a
    /// diagnostic when the device is lost or the wait fails. On success any
    /// fences deferred after a failed submission are destroyed.
    bool WaitIdle(std::string& error);

    /// Retains a fence whose queue submission did not reach a known terminal
    /// state. It is destroyed only after a successful device-idle wait.
    void DeferFence(VkFence fence);

    /// Defers destruction of queue-owned objects until a successful
    /// device-idle wait. The callback must not touch guest state.
    void DeferCleanup(std::function<void()> cleanup);

private:
    void DestroyDeferredResources();
    VulkanContext() = default;

    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    VkCommandPool commandPool_ = VK_NULL_HANDLE;
    uint32_t queueFamily_ = 0;
    uint32_t apiVersion_ = 0;
    bool validationEnabled_ = false;
    bool independentBlend_ = false;
    VkDebugUtilsMessengerEXT debugMessenger_ = VK_NULL_HANDLE;
    PFN_vkDestroyDebugUtilsMessengerEXT destroyDebugMessenger_ = nullptr;
    std::string deviceName_;
    std::vector<VkFence> deferredFences_;
    std::vector<std::function<void()>> deferredCleanups_;
};

} // namespace Layra::Core::Gpu
