// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <span>
#include <string>

namespace Layra::Core::Loader {

/// Lightweight container probe used before mapping an image.
///
/// The probe reads only the headers it needs, so the frontend can label an
/// entry as unsupported without paying for a full load, and the runtime can
/// decide whether a system module file is loadable or must be left to HLE.
struct ImageProbe {
    bool recognized = false;  ///< Header layout is understood.
    bool isSelf = false;      ///< Image is a SELF container, not plain ELF.
    bool executable = false;  ///< Loader can map it: ELF or unencrypted SELF.
    bool encrypted = false;   ///< SELF has encrypted/compressed payload segments.
    std::string error;        ///< Human-readable reason when not executable.
};

/// Probes an image from a bounded prefix. A prefix of at least the SELF
/// header, segment table and embedded ELF header is sufficient; the full
/// image is never required here.
ImageProbe ProbeImageBytes(std::span<const uint8_t> bytes);

} // namespace Layra::Core::Loader
