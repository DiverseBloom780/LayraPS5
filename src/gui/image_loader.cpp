// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "image_loader.h"

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_MAX_DIMENSIONS 8192
#include "../../lib/stb/stb_image.h"
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <limits>

namespace Layra::GUI {

bool LoadImageFile(const std::string& path, DecodedImage& image, std::string& error) {
    image = {};
    error.clear();
    if (path.empty()) {
        error = "Image path is empty.";
        return false;
    }

    int width = 0;
    int height = 0;
    int channels = 0;
    stbi_uc* pixels = stbi_load(path.c_str(), &width, &height, &channels, 4);
    if (!pixels) {
        const char* reason = stbi_failure_reason();
        error = reason ? reason : "stb_image could not decode the file.";
        return false;
    }
    if (width <= 0 || height <= 0 ||
        static_cast<uint64_t>(width) * static_cast<uint64_t>(height) >
            std::numeric_limits<size_t>::max() / 4) {
        stbi_image_free(pixels);
        error = "Decoded image dimensions are invalid.";
        return false;
    }

    const size_t bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
    image.width = width;
    image.height = height;
    image.rgba.assign(pixels, pixels + bytes);
    stbi_image_free(pixels);
    return true;
}

} // namespace Layra::GUI
