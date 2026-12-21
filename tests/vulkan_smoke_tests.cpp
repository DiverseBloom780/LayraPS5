// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu/vulkan/offscreen_target.h"
#include "gpu/vulkan/vulkan_context.h"

#include <atomic>
#include <cstdint>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace Layra::Core::Gpu;

namespace {

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

} // namespace

int main() {
    std::string error;
    auto context = VulkanContext::Create(error);
    if (!context) {
        std::cout << "SKIP: Vulkan device unavailable: " << error << '\n';
        return 77;
    }
    try {
        auto target = OffscreenTarget::Create(
            context->PhysicalDevice(), context->Device(), 32, 16,
            VK_FORMAT_R8G8B8A8_UNORM, error);
        Require(target != nullptr, "offscreen target: " + error);
        VkClearColorValue clear{};
        clear.float32[0] = 0.25f;
        clear.float32[1] = 0.5f;
        clear.float32[2] = 0.75f;
        clear.float32[3] = 1.0f;
        Require(target->Clear(context->Queue(), context->CommandPool(), clear, error),
                "clear: " + error);
        std::vector<uint8_t> pixels;
        const auto readback = target->ReadPixels(*context, pixels);
        Require(readback.Succeeded(), "readback: " + readback.error);
        Require(pixels.size() == 32u * 16u * 4u, "readback size");
        const uint8_t expected[4] = {64, 127, 191, 255};
        if (!(pixels[0] == expected[0] && pixels[1] == expected[1] &&
              pixels[2] == expected[2] && pixels[3] == expected[3])) {
            std::ostringstream detail;
            detail << "clear color was not read back exactly: got ("
                   << static_cast<int>(pixels[0]) << ','
                   << static_cast<int>(pixels[1]) << ','
                   << static_cast<int>(pixels[2]) << ','
                   << static_cast<int>(pixels[3]) << ')';

            throw std::runtime_error(detail.str());
        }
        std::atomic_bool cancelled{true};
        const auto cancelledReadback = target->ReadPixels(*context, pixels, &cancelled);
        Require(cancelledReadback.status == ReadbackStatus::Cancelled &&
                    !cancelledReadback.queueUnsafe,
                "pre-cancelled readback did not return a safe typed cancellation");
        std::cout << "PASS: Vulkan offscreen clear/readback on "
                  << context->DeviceName() << " (API "
                  << VK_VERSION_MAJOR(context->ApiVersion()) << '.'
                  << VK_VERSION_MINOR(context->ApiVersion()) << ")\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << "FAIL: Vulkan smoke test: " << exception.what() << '\n';
        return 1;
    }
}
