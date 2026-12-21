// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

namespace Layra::HLE {

/// Target console generation for HLE export dispatch.
/// Ported from SharpEmu.HLE.Generation.
enum class Generation : uint32_t {
    None = 0,
    Gen4 = 1,  ///< PlayStation 4
    Gen5 = 2,  ///< PlayStation 5
};

inline Generation operator|(Generation a, Generation b) {
    return static_cast<Generation>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}
inline Generation operator&(Generation a, Generation b) {
    return static_cast<Generation>(static_cast<uint32_t>(a) & static_cast<uint32_t>(b));
}

} // namespace Layra::HLE
