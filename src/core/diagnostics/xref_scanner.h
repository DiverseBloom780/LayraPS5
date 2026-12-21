// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "guest_address_map.h"

#include <cstdint>
#include <string>
#include <vector>

namespace Layra::Core::Memory {
class IVirtualMemory;
}

namespace Layra::Core::Diagnostics {

struct XrefRequest {
    uint64_t start = 0;
    uint64_t end = 0;
};

struct XrefHit {
    uint64_t target = 0;
    uint64_t from = 0;
    std::string kind;
    std::string instruction;
    std::string module;
    uint64_t moduleOffset = 0;
    std::string symbol;
    std::string library;
    uint32_t relocationType = 0;
};

struct XrefResult {
    std::vector<XrefHit> hits;
    bool truncated = false;
    uint64_t scannedInstructions = 0;
    uint64_t scannedBytes = 0;
};

/// Bounded static scan of mapped guest image code for references to the
/// requested addresses. Synthetic stubs and HLE data pages are not scanned.
XrefResult ScanXrefs(const GuestAddressMap& map, const Memory::IVirtualMemory& memory,
                     const std::vector<XrefRequest>& requests, size_t hitLimit);

} // namespace Layra::Core::Diagnostics
