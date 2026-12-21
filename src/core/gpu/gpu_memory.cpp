// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu_memory.h"

#include <iomanip>
#include <sstream>

namespace Layra::Core::Gpu {
namespace {

std::string Hex(uint64_t value) {
    std::ostringstream out;
    out << "0x" << std::hex << value;
    return out.str();
}

} // namespace

bool GuestGpuMemory::ReadBytes(uint64_t address, size_t byteCount,
                               std::vector<uint8_t>& bytes,
                               std::string& error) const {
    bytes.clear();
    if (byteCount == 0) return true;
    if (address > UINT64_MAX - byteCount) {
        error = "GPU guest byte read range overflows at " + Hex(address) + ".";
        return false;
    }
    bytes.resize(byteCount);
    if (!memory_.TryRead(address, bytes.data(), byteCount)) {
        error = "GPU guest bytes are unreadable at " + Hex(address) + ".";
        bytes.clear();
        return false;
    }
    return true;
}

bool GuestGpuMemory::WriteBytes(uint64_t address,
                                const std::vector<uint8_t>& bytes,
                                std::string& error) const {
    if (bytes.empty()) return true;
    if (address > UINT64_MAX - bytes.size()) {
        error = "GPU guest write range overflows at " + Hex(address) + ".";
        return false;
    }
    if (!memory_.TryWrite(address, bytes.data(), bytes.size())) {
        error = "GPU guest write failed at " + Hex(address) + ".";
        return false;
    }
    return true;
}

} // namespace Layra::Core::Gpu
