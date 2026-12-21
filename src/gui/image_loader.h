// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace Layra::GUI {

/// Decoded 8-bit RGBA image, top-left origin, tightly packed rows.
struct DecodedImage {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba;
};

/// Decodes a PNG or JPEG file. Artwork that ships with an extracted title is
/// read from disc; no image bytes are embedded in LayraPS5.
bool LoadImageFile(const std::string& path, DecodedImage& image, std::string& error);

} // namespace Layra::GUI
