// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#ifdef _MSC_VER
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "vulkan_context.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <vector>

namespace Layra::Core::Gpu {
namespace {

std::string ResultText(VkResult result) {
    std::ostringstream out;
    out << "VkResult " << static_cast<int>(result);
    return out.str();
}

std::atomic<uint32_t> g_validationErrors{0};

VKAPI_ATTR VkBool32 VKAPI_CALL ValidationCallback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT,
    const VkDebugUtilsMessengerCallbackDataEXT* data, void*) {
    if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0) {
        g_validationErrors.fetch_add(1, std::memory_order_relaxed);
        std::fprintf(stderr, "[Vulkan validation] %s\n",
                     data && data->pMessage ? data->pMessage : "unknown error");
    }
    return VK_FALSE;
}

bool HasInstanceExtension(const char* name) {
    uint32_t count = 0;
    if (vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr) !=
        VK_SUCCESS) {
        return false;
    }
    std::vector<VkExtensionProperties> extensions(count);
    if (count != 0 &&
        vkEnumerateInstanceExtensionProperties(nullptr, &count,
                                               extensions.data()) != VK_SUCCESS) {
        return false;
    }
    return std::any_of(extensions.begin(), extensions.end(),
                       [&](const VkExtensionProperties& extension) {
                           return std::strcmp(extension.extensionName, name) == 0;
                       });
}

bool HasLayer(const char* name) {
    uint32_t count = 0;
    if (vkEnumerateInstanceLayerProperties(&count, nullptr) != VK_SUCCESS) return false;
    std::vector<VkLayerProperties> layers(count);
    if (count != 0 &&
        vkEnumerateInstanceLayerProperties(&count, layers.data()) != VK_SUCCESS) {
        return false;
    }
    return std::any_of(layers.begin(), layers.end(), [&](const VkLayerProperties& layer) {
        return std::strcmp(layer.layerName, name) == 0;
    });
}

bool FindQueueFamily(VkPhysicalDevice device, uint32_t& family) {
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    if (count != 0) {
        vkGetPhysicalDeviceQueueFamilyProperties(device, &count, families.data());
    }
    for (uint32_t index = 0; index < count; ++index) {
        const VkQueueFlags required = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_TRANSFER_BIT;
        if ((families[index].queueCount > 0) &&
            ((families[index].queueFlags & required) == required)) {
            family = index;
            return true;
        }
    }
    return false;
}

} // namespace

uint32_t VulkanContext::ValidationErrorCount() {
    return g_validationErrors.load(std::memory_order_relaxed);
}

void VulkanContext::ResetValidationErrorCount() {
    g_validationErrors.store(0, std::memory_order_relaxed);
}

std::unique_ptr<VulkanContext> VulkanContext::Create(std::string& error,
                                                     bool enableValidation) {
    error.clear();
    auto context = std::unique_ptr<VulkanContext>(new VulkanContext());

    bool validation = enableValidation;
    if (const char* env = std::getenv("LAYRA_VK_VALIDATION")) {
        validation = validation || (std::strcmp(env, "1") == 0);
    }

    VkApplicationInfo application{};
    application.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    application.pApplicationName = "LayraPS5";
    application.applicationVersion = VK_MAKE_VERSION(0, 1, 0);
    application.pEngineName = "LayraPS5";
    application.engineVersion = VK_MAKE_VERSION(0, 1, 0);
    application.apiVersion = VK_API_VERSION_1_1;

    std::vector<const char*> layers;
    if (validation) {
        constexpr const char* kValidationLayer = "VK_LAYER_KHRONOS_validation";
        if (!HasLayer(kValidationLayer)) {
            error = "Vulkan validation was requested but " +
                    std::string(kValidationLayer) + " is not installed.";
            return nullptr;
        }
        layers.push_back(kValidationLayer);
        context->validationEnabled_ = true;
    }

    VkInstanceCreateInfo instanceInfo{};
    instanceInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    instanceInfo.pApplicationInfo = &application;
    instanceInfo.enabledLayerCount = static_cast<uint32_t>(layers.size());
    instanceInfo.ppEnabledLayerNames = layers.empty() ? nullptr : layers.data();
    VkResult result = vkCreateInstance(&instanceInfo, nullptr, &context->instance_);
    if (result != VK_SUCCESS) {
        error = "vkCreateInstance failed: " + ResultText(result) + ".";
        return nullptr;
    }

    uint32_t deviceCount = 0;
    result = vkEnumeratePhysicalDevices(context->instance_, &deviceCount, nullptr);
    if (result != VK_SUCCESS || deviceCount == 0) {
        error = "No Vulkan physical device is available (" + ResultText(result) + ").";
        return nullptr;
    }
    std::vector<VkPhysicalDevice> devices(deviceCount);
    result = vkEnumeratePhysicalDevices(context->instance_, &deviceCount, devices.data());
    if (result != VK_SUCCESS) {
        error = "vkEnumeratePhysicalDevices failed: " + ResultText(result) + ".";
        return nullptr;
    }

    uint32_t selectedFamily = 0;
    for (VkPhysicalDevice device : devices) {
        if (FindQueueFamily(device, selectedFamily)) {
            context->physicalDevice_ = device;
            context->queueFamily_ = selectedFamily;
            break;
        }
    }
    if (context->physicalDevice_ == VK_NULL_HANDLE) {
        error = "No Vulkan device exposes one queue with graphics and transfer support.";
        return nullptr;
    }

    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(context->physicalDevice_, &properties);
    context->apiVersion_ = properties.apiVersion;
    context->deviceName_ = properties.deviceName;

    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queueInfo{};
    queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queueInfo.queueFamilyIndex = context->queueFamily_;
    queueInfo.queueCount = 1;
    queueInfo.pQueuePriorities = &priority;

    VkPhysicalDeviceFeatures supportedFeatures{};
    vkGetPhysicalDeviceFeatures(context->physicalDevice_, &supportedFeatures);
    VkPhysicalDeviceFeatures features{};
    // Per-attachment blend for MRT is optional in core Vulkan. Enable it when
    // the physical device reports support so differing CB_BLENDn_CONTROL
    // registers can be represented instead of silently sharing COLOR0 state.
    if (supportedFeatures.independentBlend) {
        features.independentBlend = VK_TRUE;
        context->independentBlend_ = true;
    }
    VkDeviceCreateInfo deviceInfo{};
    deviceInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    deviceInfo.queueCreateInfoCount = 1;
    deviceInfo.pQueueCreateInfos = &queueInfo;
    deviceInfo.pEnabledFeatures = &features;
    result = vkCreateDevice(context->physicalDevice_, &deviceInfo, nullptr,
                            &context->device_);
    if (result != VK_SUCCESS) {
        error = "vkCreateDevice failed: " + ResultText(result) + ".";
        return nullptr;
    }
    vkGetDeviceQueue(context->device_, context->queueFamily_, 0, &context->queue_);

    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = context->queueFamily_;
    result = vkCreateCommandPool(context->device_, &poolInfo, nullptr,
                                 &context->commandPool_);
    if (result != VK_SUCCESS) {
        error = "vkCreateCommandPool failed: " + ResultText(result) + ".";
        return nullptr;
    }

    return context;
}

bool VulkanContext::WaitIdle(std::string& error) {
    error.clear();
    if (device_ == VK_NULL_HANDLE) return true;
    const VkResult result = vkDeviceWaitIdle(device_);
    if (result != VK_SUCCESS) {
        error = "vkDeviceWaitIdle failed: " + ResultText(result) + ".";
        return false;
    }
    DestroyDeferredResources();
    return true;
}

void VulkanContext::DeferFence(VkFence fence) {
    if (fence != VK_NULL_HANDLE) deferredFences_.push_back(fence);
}

void VulkanContext::DeferCleanup(std::function<void()> cleanup) {
    if (cleanup) deferredCleanups_.push_back(std::move(cleanup));
}

void VulkanContext::DestroyDeferredResources() {
    if (device_ == VK_NULL_HANDLE) {
        deferredFences_.clear();
        deferredCleanups_.clear();
        return;
    }
    for (VkFence fence : deferredFences_) {
        if (fence != VK_NULL_HANDLE) vkDestroyFence(device_, fence, nullptr);
    }
    deferredFences_.clear();
    for (auto& cleanup : deferredCleanups_) cleanup();
    deferredCleanups_.clear();
}

VulkanContext::~VulkanContext() {
    if (device_ != VK_NULL_HANDLE) {
        const VkResult idle = vkDeviceWaitIdle(device_);
        if (idle == VK_SUCCESS) DestroyDeferredResources();
        else {
            // The device is lost; destroying it releases its child objects.
            deferredFences_.clear();
            deferredCleanups_.clear();
        }
        if (commandPool_ != VK_NULL_HANDLE) {
            vkDestroyCommandPool(device_, commandPool_, nullptr);
        }
        vkDestroyDevice(device_, nullptr);
    }
    if (instance_ != VK_NULL_HANDLE) {
        vkDestroyInstance(instance_, nullptr);
    }
}

} // namespace Layra::Core::Gpu
