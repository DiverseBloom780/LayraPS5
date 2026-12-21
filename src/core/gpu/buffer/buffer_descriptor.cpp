// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "buffer_descriptor.h"

#include <algorithm>

namespace Layra::Core::Gpu {
namespace {

constexpr uint64_t kAddressMask = 0xFFFFFFFFFFull; // V# base is 40 bits
constexpr uint64_t kMaxBufferBytes = 256ull * 1024ull * 1024ull;

} // namespace

bool DecodeBufferDescriptor(const uint32_t* words,
                            AgcBufferDescriptor& descriptor,
                            std::string& error) {
    descriptor = {};
    error.clear();
    if (words == nullptr) {
        error = "buffer descriptor words are null.";
        return false;
    }
    for (uint32_t index = 0; index < 4; ++index) descriptor.words[index] = words[index];

    // Bits 31:30 of DW3 select descriptor classes we do not model. Bit 31 of
    // DW1 is the swizzled-addressing selector and changes the byte mapping.
    if ((words[3] >> 30) != 0) {
        error = "buffer descriptor uses an unsupported descriptor class.";
        return false;
    }
    if ((words[1] & 0x80000000u) != 0) {
        error = "swizzled buffer addressing is not supported.";
        return false;
    }
    // DATA_FORMAT/NUM_FORMAT occupy DW3 bits 12..18. Raw buffers have zero.
    if (((words[3] >> 12) & 0x7Fu) != 0) {
        error = "typed buffer descriptors are not supported; bind a raw buffer.";
        return false;
    }

    descriptor.baseAddress =
        (static_cast<uint64_t>(words[0]) |
         (static_cast<uint64_t>(words[1]) << 32)) & kAddressMask;
    descriptor.stride = (words[1] >> 16) & 0x3FFFu;
    descriptor.records = words[2];
    descriptor.untyped = true;

    if (descriptor.baseAddress == 0) {
        error = "buffer descriptor has a null base address.";
        return false;
    }
    if ((descriptor.baseAddress & 3u) != 0) {
        error = "buffer descriptor base is not dword aligned.";
        return false;
    }
    if (descriptor.records == 0) {
        error = "buffer descriptor has zero records.";
        return false;
    }
    if (descriptor.stride == 0) {
        descriptor.sizeBytes = descriptor.records;
    } else {
        descriptor.sizeBytes =
            static_cast<uint64_t>(descriptor.stride) * descriptor.records;
    }
    if (descriptor.sizeBytes == 0 || descriptor.sizeBytes > kMaxBufferBytes) {
        error = "buffer descriptor size is outside the supported 256 MiB range.";
        return false;
    }
    if (descriptor.sizeBytes > UINT64_MAX - descriptor.baseAddress) {
        error = "buffer descriptor range overflows the guest address space.";
        return false;
    }
    descriptor.valid = true;
    return true;
}

} // namespace Layra::Core::Gpu
