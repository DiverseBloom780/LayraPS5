// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gui/image_loader.h"

#include <cstdint>
#include <iostream>
#include <string>

namespace {

bool PixelIs(const Layra::GUI::DecodedImage& image, int x, int y,
             uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    const size_t offset = (static_cast<size_t>(y) * static_cast<size_t>(image.width) +
        static_cast<size_t>(x)) * 4u;
    return image.rgba[offset + 0] == r && image.rgba[offset + 1] == g &&
        image.rgba[offset + 2] == b && image.rgba[offset + 3] == a;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: LayraPS5ImageLoaderTests <fixture.png>\n";
        return 2;
    }

    Layra::GUI::DecodedImage image;
    std::string error;
    if (!Layra::GUI::LoadImageFile(argv[1], image, error)) {
        std::cerr << "FAIL: " << error << "\n";
        return 1;
    }
    if (image.width != 2 || image.height != 2 || image.rgba.size() != 16) {
        std::cerr << "FAIL: decoded dimensions were " << image.width << "x" << image.height
                  << " with " << image.rgba.size() << " bytes\n";
        return 1;
    }
    if (!PixelIs(image, 0, 0, 255, 0, 0, 255) ||
        !PixelIs(image, 1, 0, 0, 255, 0, 255) ||
        !PixelIs(image, 0, 1, 0, 0, 255, 255) ||
        !PixelIs(image, 1, 1, 255, 255, 255, 255)) {
        std::cerr << "FAIL: decoded pixels were not the expected RGBA values\n";
        return 1;
    }

    std::cout << "PASS: image loader decoded 2x2 PNG in RGBA order\n";
    return 0;
}
