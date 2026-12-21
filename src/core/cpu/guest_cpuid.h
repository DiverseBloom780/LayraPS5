// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

namespace Layra::Core::Cpu {

/// Describes the synthetic guest CPU model. Advertised family bits describe
/// the implemented instruction families; encodings outside the curated
/// subsets are still rejected explicitly. Host-dependent execution features
/// (AVX/AVX2) are additionally gated on the host CPU because the generated
/// code executes those instructions natively.
struct GuestCpuFeatures {
    bool sse = true;
    bool sse2 = true;
    bool sse3 = false;
    bool ssse3 = false;
    bool sse41 = false;
    bool sse42 = false;
    bool popcnt = false;
    bool lzcnt = false;
    bool avx = false;
    bool avx2 = false;
    bool xsave = true;
    uint64_t supportedXcr0 = 0x7; // x87, SSE, AVX state components.
};

/// Detect the host-dependent subset and combine it with the fixed implemented
/// feature set. The result is deterministic for a given host.
GuestCpuFeatures DetectGuestCpuFeatures();

/// Execute one CPUID query. `leaf`/`subleaf` feed EAX/ECX; the four output
/// values are stored in EAX/EBX/ECX/EDX order.
void QueryGuestCpuid(const GuestCpuFeatures& features, uint32_t leaf,
                     uint32_t subleaf, uint32_t output[4]);

} // namespace Layra::Core::Cpu
