// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "guest_cpuid.h"

#include <algorithm>
#include <cstring>

#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(__GNUC__)
#include <cpuid.h>
#endif

namespace Layra::Core::Cpu {
namespace {

bool HostHasFeature(unsigned leaf, unsigned subleaf, unsigned reg, unsigned bit) {
#if defined(_MSC_VER)
    int values[4]{};
    __cpuidex(values, static_cast<int>(leaf), static_cast<int>(subleaf));
    return (static_cast<unsigned>(values[reg]) & (1u << bit)) != 0;
#elif defined(__GNUC__)
    unsigned values[4]{};
    __cpuid_count(leaf, subleaf, values[0], values[1], values[2], values[3]);
    return (values[reg] & (1u << bit)) != 0;
#else
    (void)leaf; (void)subleaf; (void)reg; (void)bit;
    return false;
#endif
}

void StoreBrand(uint32_t output[4]) {
    // Four native 32-bit words spell the synthetic brand without converting
    // through a host-endian string copy.
    output[0] = 0x7279614C; // "Layr"
    output[1] = 0x35535061; // "aPS5"
    output[2] = 0x55504320; // " CPU"
    output[3] = 0x00000000;
}

} // namespace

GuestCpuFeatures DetectGuestCpuFeatures() {
    GuestCpuFeatures features;
    // Only complete, individually implemented features are advertised. The
    // SSE3/SSSE3/SSE4.1/AVX/AVX2 execution paths are curated finite subsets,
    // so their family bits stay clear even when the host CPU supports them;
    // advertising the whole family would promise encodings this recompiler
    // intentionally rejects. POPCNT and LZCNT are discrete instructions.
    features.sse3 = false;
    features.ssse3 = false;
    features.sse41 = false;
    features.sse42 = false;
    features.avx = false;
    features.avx2 = false;
    features.popcnt = HostHasFeature(1, 0, 2, 23);
    features.lzcnt = HostHasFeature(0x80000001u, 0, 2, 5);
    // The XSAVE layout/state model is implemented for x87/SSE/YMM; XCR0 is
    // independent of CPUID AVX advertisement and remains the tested subset.
    features.xsave = true;
    features.supportedXcr0 = 0x7;
    return features;
}

void QueryGuestCpuid(const GuestCpuFeatures& f, uint32_t leaf, uint32_t subleaf,
                     uint32_t output[4]) {
    output[0] = output[1] = output[2] = output[3] = 0;
    switch (leaf) {
    case 0x0: {
        output[0] = 0xD; // highest basic leaf
        output[1] = 0x7279614C; // "Layr"
        output[2] = 0x35535061; // "aPS5"
        output[3] = 0x55504320; // " CPU"
        return;
    }
    case 0x1: {
        output[0] = 0x000306F2; // synthetic family/model/stepping
        output[1] = 0;
        uint32_t ecx = 0;
        if (f.sse3) ecx |= 1u << 0;
        if (f.ssse3) ecx |= 1u << 9;
        if (f.sse41) ecx |= 1u << 19;
        if (f.popcnt) ecx |= 1u << 23;
        if (f.xsave) {
            ecx |= 1u << 26; // XSAVE
            ecx |= 1u << 27; // OSXSAVE
        }
        if (f.avx) ecx |= 1u << 28;
        output[2] = ecx;
        uint32_t edx = 0;
        edx |= 1u << 8;  // CMPXCHG8B
        edx |= 1u << 15; // CMOV
        edx |= 1u << 24; // FXSR (legacy state layout is xsave-compatible)
        if (f.sse) edx |= 1u << 25;
        if (f.sse2) edx |= 1u << 26;
        // x87/MMX remain clear: neither is modelled by the recompiler.
        output[3] = edx;
        return;
    }
    case 0x4: {
        // No deterministic cache descriptors. EAX type 0 terminates the leaf.
        return;
    }
    case 0x7: {
        if (subleaf != 0) return;
        uint32_t ebx = 0;
        if (f.avx2) ebx |= 1u << 5;
        output[1] = ebx;
        return;
    }
    case 0xD: {
        output[0] = static_cast<uint32_t>(f.supportedXcr0);
        output[3] = static_cast<uint32_t>(f.supportedXcr0 >> 32);
        if (subleaf == 0) {
            output[1] = 832; // bytes required for the implemented XCR0 = 0x7
            output[2] = 832;
        } else if (subleaf == 1) {
            output[0] = 160; // x87 state size
            output[1] = 0;   // x87 component offset
            output[2] = 0;
        } else if (subleaf == 2) {
            output[0] = 416; // SSE state including the 16 XMM registers
            output[1] = 160; // XMM component offset
            output[2] = 0;
        } else if (subleaf == 3) {
            output[0] = 256; // YMM_Hi128 component size
            output[1] = 576; // YMM_Hi128 component offset
            output[2] = 0;
        }
        return;
    }
    case 0x80000000u:
        output[0] = 0x80000008u;
        output[1] = 0x7279614C;
        output[2] = 0x35535061;
        output[3] = 0x55504320;
        return;
    case 0x80000001u: {
        uint32_t ecx = 0;
        if (f.lzcnt) ecx |= 1u << 5;
        output[2] = ecx;
        output[3] = 1u << 29; // long mode
        return;
    }
    case 0x80000002u:
    case 0x80000003u:
    case 0x80000004u:
        StoreBrand(output);
        // The brand is only four words; spread a readable suffix by leaf.
        if (leaf == 0x80000003u) {
            output[0] = 0x74726956; // "Virt"
            output[1] = 0x6C6175u;  // "ual "
            output[2] = 0x20555043u; // "CPU "
            output[3] = 0;
        } else if (leaf == 0x80000004u) {
            output[0] = 0x6E6F4D20u; // " Mon"
            output[1] = 0x726F7469u; // "itor"
            output[2] = 0;
            output[3] = 0;
        }
        return;
    case 0x80000005u:
    case 0x80000006u:
        return;
    case 0x80000007u:
        return;
    case 0x80000008u:
        output[0] = 0x3030; // 48-bit physical and virtual addresses
        return;
    default:
        return;
    }
}

} // namespace Layra::Core::Cpu
