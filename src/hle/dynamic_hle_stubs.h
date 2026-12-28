// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

namespace Layra::HLE {

/// Guest-callable trampoline registry for HLE exports that were resolved by
/// name through sceKernelDlsym but never imported by the loaded image.
///
/// Each slot holds `UD2; RET` and is intercepted at the block boundary by the
/// recompiler and native backends. The address itself is real mapped guest
/// memory, so it can be stored and called by guest code.
class DynamicHleStubs {
public:
    static constexpr uint64_t kBaseAddress = 0x0000720000000000ULL;
    static constexpr uint64_t kSlotStride = 0x10;
    static constexpr uint64_t kSlotsPerPage = 0x1000 / kSlotStride;
    static constexpr uint64_t kMaxSlots = 0x1000;

    static DynamicHleStubs& Instance() {
        static DynamicHleStubs instance;
        return instance;
    }

    static bool InRange(uint64_t address) {
        return address >= kBaseAddress &&
            address - kBaseAddress < kMaxSlots * kSlotStride;
    }

    bool Register(uint64_t address, const std::string& nid) {
        if (!InRange(address) || nid.empty() || ((address - kBaseAddress) % kSlotStride) != 0) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (byAddress_.count(address) != 0) return false;
        byAddress_.emplace(address, nid);
        return true;
    }

    bool TryGetNid(uint64_t address, std::string& nid) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = byAddress_.find(address);
        if (found == byAddress_.end()) return false;
        nid = found->second;
        return true;
    }

    void Reset() {
        std::lock_guard<std::mutex> lock(mutex_);
        byAddress_.clear();
    }

    size_t Size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return byAddress_.size();
    }

private:
    DynamicHleStubs() = default;

    mutable std::mutex mutex_;
    std::unordered_map<uint64_t, std::string> byAddress_;
};

} // namespace Layra::HLE
