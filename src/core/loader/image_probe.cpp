// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "image_probe.h"
#include "elf_header.h"
#include "self_header.h"

#include <cstring>
#include <vector>

namespace Layra::Core::Loader {
namespace {

template <typename T>
bool ReadAt(std::span<const uint8_t> bytes, uint64_t offset, T& value) {
    if (offset > bytes.size() || sizeof(T) > bytes.size() - offset) return false;
    std::memcpy(&value, bytes.data() + offset, sizeof(T));
    return true;
}

bool ValidateElf(const ElfHeader& header, std::string& error) {
    if (!header.HasElfMagic()) {
        error = "embedded ELF magic is invalid";
        return false;
    }
    if (!header.Is64Bit() || !header.IsLittleEndian()) {
        error = "embedded ELF is not a little-endian 64-bit image";
        return false;
    }
    if (header.machine != 0x3E) {
        error = "embedded ELF is not x86-64";
        return false;
    }
    if (header.headerSize != sizeof(ElfHeader)) {
        error = "embedded ELF header size is invalid";
        return false;
    }
    if (header.programHeaderCount == 0) {
        error = "embedded ELF has no program headers";
        return false;
    }
    return true;
}

} // namespace

ImageProbe ProbeImageBytes(std::span<const uint8_t> bytes) {
    ImageProbe probe;
    if (bytes.size() < sizeof(uint32_t)) {
        probe.error = "image is too small to contain a container header";
        return probe;
    }

    const uint32_t magic = (static_cast<uint32_t>(bytes[0]) << 24) |
                           (static_cast<uint32_t>(bytes[1]) << 16) |
                           (static_cast<uint32_t>(bytes[2]) << 8) |
                           static_cast<uint32_t>(bytes[3]);

    if (magic == kSelfMagic || magic == kPs5SelfMagic) {
        SelfHeader self{};
        if (!ReadAt(bytes, 0, self)) {
            probe.error = "SELF header is truncated";
            return probe;
        }
        if (!self.HasKnownLayout() || self.unknown != 0x22) {
            probe.error = "SELF header signature is not recognized";
            return probe;
        }
        probe.isSelf = true;
        if (self.segmentCount > 4096) {
            probe.error = "SELF segment table exceeds the supported size";
            return probe;
        }
        const uint64_t tableBytes =
            static_cast<uint64_t>(self.segmentCount) * sizeof(SelfSegment);
        if (tableBytes > UINT64_MAX - sizeof(SelfHeader)) {
            probe.error = "SELF segment table size overflows";
            return probe;
        }
        const uint64_t elfOffset = sizeof(SelfHeader) + tableBytes;
        ElfHeader elf{};
        if (!ReadAt(bytes, elfOffset, elf)) {
            probe.error = "SELF payload does not contain an ELF header";
            return probe;
        }
        std::string elfError;
        if (!ValidateElf(elf, elfError)) {
            probe.error = elfError;
            return probe;
        }
        for (uint16_t index = 0; index < self.segmentCount; ++index) {
            SelfSegment segment{};
            const uint64_t offset =
                sizeof(SelfHeader) + static_cast<uint64_t>(index) * sizeof(SelfSegment);
            if (!ReadAt(bytes, offset, segment)) {
                probe.error = "SELF segment table is truncated";
                return probe;
            }
            if (segment.IsEncrypted() || segment.IsCompressed()) probe.encrypted = true;
        }
        probe.recognized = true;
        probe.executable = !probe.encrypted;
        if (probe.encrypted) {
            probe.error = "SELF payload has encrypted or compressed segments";
        }
        return probe;
    }

    constexpr uint32_t kElfMagicBigEndian = 0x7F454C46;
    if (magic == kElfMagicBigEndian) {
        ElfHeader elf{};
        if (!ReadAt(bytes, 0, elf)) {
            probe.error = "ELF header is truncated";
            return probe;
        }
        std::string elfError;
        if (!ValidateElf(elf, elfError)) {
            probe.error = std::move(elfError);
            return probe;
        }
        probe.recognized = true;
        probe.executable = true;
        return probe;
    }

    probe.error = "image is neither a decrypted ELF nor a recognized fake-signed SELF";
    return probe;
}

} // namespace Layra::Core::Loader
