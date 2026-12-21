// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Guest-visible data symbols supplied by the HLE runtime. SharpEmu models
// these as host objects and rebinds imported data relocations to their
// addresses. LayraPS5 cannot expose host pointers to the guest, so the same
// objects live in a reserved guest data page and are rebound by the loader.

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <exception>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "../core/memory/virtual_memory.h"
#include "../core/loader/program_header.h"

namespace Layra::HLE {

class HleDataSymbols {
public:
    static constexpr uint64_t kGuardValue = 0xC0DEC0DECAFEBA00ULL;
    static constexpr uint64_t kBaseAddress = 0x00006FFF00000000ULL;
    static constexpr uint64_t kPageSize = 0x1000;
    static constexpr uint64_t kProgramNameCapacity = 511;

    static constexpr const char* kStackGuardNid = "f7uOxY9mM1U";
    static constexpr const char* kProgramNameNid = "djxxOmW6-aw";
    static constexpr const char* kLibcNeedFlagNid = "P330P3dFF68";
    static constexpr const char* kLibcInternalNeedFlagNid = "ZT4ODD2Ts9o";
    // libc exports std::_sceLibcClassicLocale as an STT_OBJECT. The title
    // reads it as a std::locale (one _Impl*), then calls through the _Impl
    // vtable, so binding a callable import stub corrupts the first load.
    static constexpr const char* kClassicLocaleNid = "Qoo175Ig+-k";
    // libSceLibcInternal's C-locale character tables. Each table has 257
    // int16 entries: entry 0 is EOF, entry c+1 is byte c. The accessors
    // return the address of entry 1, so the guest can index from -1 to 255.
    static constexpr const char* kGetPctypeNid = "sUP1hBaouOw";
    static constexpr const char* kGetPtoLowerNid = "1uJgoVq3bQU";
    static constexpr const char* kGetPtoUpperNid = "rcQCUr0EaRU";
    static constexpr uint64_t kLibcCtypeTableEntries = 257;
    // Sanitizer replacement tables requested by libc DT_INIT. The Kyty
    // reference snapshot declares MallocReplace as 0x70 bytes (size plus 13
    // function pointers) and NewReplace as 0x68 bytes (size plus 12 function
    // pointers). Atlas libc (PPSA03390) compares the NewReplace size against
    // 0xC0 and reads extended fields through +0xB8, so the new-replace table
    // is sized to 0xC0; the Kyty pointers still fit inside it. No sanitizer
    // replacement functions are registered, so every pointer entry stays null.
    static constexpr const char* kSanitizerMallocReplaceNid = "py6L8jiVAN8";
    static constexpr const char* kSanitizerNewReplaceNid = "bnZxYgAFeA0";
    static constexpr uint64_t kSanitizerMallocReplaceTableSize = 0x70;
    static constexpr uint64_t kSanitizerNewReplaceTableSize = 0xC0;
    static constexpr uint64_t kDataRegionSize = kPageSize * 3;
    static constexpr uint64_t kCodePageSize = kPageSize;
    // Guest-resident code stubs in the HLE code page. The zero stub returns 0;
    // the incref/decref stubs update the _Impl reference count at +8 and are
    // the only vtable slots that must have real behavior.
    static constexpr uint64_t kGuestZeroCodeOffset = 0x00;
    static constexpr uint64_t kGuestIncrefCodeOffset = 0x10;
    static constexpr uint64_t kGuestDecrefCodeOffset = 0x20;

    enum class LibcCtypeTable : uint32_t { Ctype = 0, ToLower = 1, ToUpper = 2 };

    struct ObjectInfo {
        std::string nid;
        uint64_t address = 0;
        uint64_t size = 0;
        bool zeroFilled = false;
    };

    HleDataSymbols() = default;
    HleDataSymbols(const HleDataSymbols&) = delete;
    HleDataSymbols& operator=(const HleDataSymbols&) = delete;

    /// Reserves the runtime data page and seeds every known object. The caller
    /// must clear guest memory first; BeginProcessLoad does that before this is
    /// called.
    bool Initialize(Core::Memory::IVirtualMemory& memory,
                    const std::string& processImageName,
                    std::string& error) {
        std::lock_guard<std::mutex> lock(mutex_);
        memory_ = &memory;
        try {
            memory.Map(kBaseAddress, kDataRegionSize, 0, nullptr, 0,
                Core::Loader::ProgramHeaderFlags::Read |
                Core::Loader::ProgramHeaderFlags::Write);
            memory.Map(kBaseAddress + kGuestCodeOffset, kCodePageSize, 0, nullptr, 0,
                Core::Loader::ProgramHeaderFlags::Read |
                Core::Loader::ProgramHeaderFlags::Write |
                Core::Loader::ProgramHeaderFlags::Execute);
        } catch (const std::exception& exception) {
            memory_ = nullptr;
            error = std::string("could not reserve the HLE data-symbol page: ") +
                exception.what();
            return false;
        }

        std::array<uint8_t, kDataRegionSize> page{};
        const auto writeU64 = [&](uint64_t offset, uint64_t value) {
            std::memcpy(page.data() + offset, &value, sizeof(value));
        };
        const auto writeU32 = [&](uint64_t offset, uint32_t value) {
            std::memcpy(page.data() + offset, &value, sizeof(value));
        };

        writeU64(kGuardOffset, kGuardValue);
        writeU64(kGuardOffset + 8, kGuardValue);
        writeU32(kLibcNeedFlagOffset, 1);
        writeU32(kLibcInternalNeedFlagOffset, 1);
        writeU64(kSanitizerMallocReplaceOffset, kSanitizerMallocReplaceTableSize);
        writeU64(kSanitizerNewReplaceOffset, kSanitizerNewReplaceTableSize);
        SeedClassicLocale(page, writeU64);
        SeedLibcCtypeTables(page);
        nextImportDataOffset_ = kImportDataStartOffset;
        importDataObjects_.clear();
        importDataObjectSizes_.clear();

        const std::string effective = processImageName.empty()
            ? std::string("eboot.bin") : processImageName;
        const size_t length = (std::min)(effective.size(), size_t{kProgramNameCapacity});
        std::memcpy(page.data() + kProgramNameBufferOffset, effective.data(), length);
        page[kProgramNameBufferOffset + length] = 0;
        writeU64(kProgramNamePointerOffset, kBaseAddress + kProgramNameBufferOffset);
        writeU64(kArgumentVectorOffset, kBaseAddress + kProgramNameBufferOffset);
        writeU64(kArgumentVectorOffset + 8, 0);

        const uint8_t zeroCode[] = {0x31, 0xC0, 0xC3}; // xor eax, eax; ret
        const uint8_t increfCode[] = {0x48, 0x83, 0x47, 0x08, 0x01, 0xC3}; // add qword [rdi+8],1; ret
        const uint8_t decrefCode[] = {
            0x48, 0x83, 0x6F, 0x08, 0x01,       // sub qword [rdi+8],1
            0x0F, 0x94, 0xC0,                   // setz al
            0x0F, 0xB6, 0xC0,                   // movzx eax,al
            0xC3                                // ret
        };
        if (!memory.TryWrite(kBaseAddress, page.data(), page.size()) ||
            !memory.TryWrite(kBaseAddress + kGuestCodeOffset + kGuestZeroCodeOffset,
                             zeroCode, sizeof(zeroCode)) ||
            !memory.TryWrite(kBaseAddress + kGuestCodeOffset + kGuestIncrefCodeOffset,
                             increfCode, sizeof(increfCode)) ||
            !memory.TryWrite(kBaseAddress + kGuestCodeOffset + kGuestDecrefCodeOffset,
                             decrefCode, sizeof(decrefCode)) ||
            !memory.Protect(kBaseAddress + kGuestCodeOffset, kCodePageSize,
                Core::Loader::ProgramHeaderFlags::Read |
                Core::Loader::ProgramHeaderFlags::Execute)) {
            memory_ = nullptr;
            error = "could not write the HLE data-symbol page.";
            return false;
        }
        initialized_ = true;
        processImageName_ = effective;
        return true;
    }

    void Shutdown() {
        std::lock_guard<std::mutex> lock(mutex_);
        initialized_ = false;
        memory_ = nullptr;
        processImageName_.clear();
    }

    bool IsInitialized() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return initialized_;
    }

    bool TryGetAddress(const std::string& nid, uint64_t& address) const {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!initialized_) return false;
        if (nid == kStackGuardNid) {
            address = kBaseAddress + kGuardOffset;
            return true;
        }
        if (nid == kProgramNameNid) {
            address = kBaseAddress + kProgramNamePointerOffset;
            return true;
        }
        if (nid == kLibcNeedFlagNid) {
            address = kBaseAddress + kLibcNeedFlagOffset;
            return true;
        }
        if (nid == kLibcInternalNeedFlagNid) {
            address = kBaseAddress + kLibcInternalNeedFlagOffset;
            return true;
        }
        if (nid == kClassicLocaleNid) {
            address = kBaseAddress + kClassicLocaleObjectOffset;
            return true;
        }
        return false;
    }

    /// Binds an imported STT_OBJECT that has no dedicated runtime model to a
    /// zero-filled guest object. Object imports must never receive a callable
    /// stub: the guest loads the slot and dereferences it as data.
    bool EnsureDataObject(const std::string& nid, uint64_t size,
                          uint64_t& address) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!initialized_ || !memory_) return false;
        const auto existing = importDataObjects_.find(nid);
        if (existing != importDataObjects_.end()) {
            address = existing->second;
            return true;
        }
        const uint64_t objectSize = (std::max)(size, uint64_t{8});
        if (objectSize > kImportDataEndOffset - nextImportDataOffset_) return false;
        const uint64_t rounded = (objectSize + 15) & ~uint64_t{15};
        if (rounded > kImportDataEndOffset - nextImportDataOffset_) return false;
        address = kBaseAddress + nextImportDataOffset_;
        nextImportDataOffset_ += rounded;
        importDataObjects_.emplace(nid, address);
        importDataObjectSizes_[nid] = objectSize;
        return true;
    }

    std::vector<ObjectInfo> SnapshotObjects() const {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!initialized_) return {};
        std::vector<ObjectInfo> objects = {
            {kStackGuardNid, kBaseAddress + kGuardOffset, 8, false},
            {kProgramNameNid, kBaseAddress + kProgramNamePointerOffset, 8, false},
            {kLibcNeedFlagNid, kBaseAddress + kLibcNeedFlagOffset, 4, false},
            {kLibcInternalNeedFlagNid, kBaseAddress + kLibcInternalNeedFlagOffset, 4, false},
            {kClassicLocaleNid, kBaseAddress + kClassicLocaleObjectOffset, 0x20, false},
        };
        for (const auto& [nid, address] : importDataObjects_) {
            const auto size = importDataObjectSizes_.find(nid);
            objects.push_back({nid, address,
                size == importDataObjectSizes_.end() ? 8 : size->second, true});
        }
        return objects;
    }

    static bool IsKnownNid(const std::string& nid) {
        return nid == kStackGuardNid || nid == kProgramNameNid ||
            nid == kLibcNeedFlagNid || nid == kLibcInternalNeedFlagNid ||
            nid == kClassicLocaleNid;
    }

    static std::vector<std::string> KnownNids() {
        return {kStackGuardNid, kProgramNameNid, kLibcNeedFlagNid,
                kLibcInternalNeedFlagNid, kClassicLocaleNid};
    }

    /// True when the NID is one of the three libSceLibcInternal C-locale
    /// accessors. These return guest addresses, never host pointers.
    static bool IsLibcCtypeAccessor(const std::string& nid, LibcCtypeTable& table) {
        if (nid == kGetPctypeNid) {
            table = LibcCtypeTable::Ctype;
            return true;
        }
        if (nid == kGetPtoLowerNid) {
            table = LibcCtypeTable::ToLower;
            return true;
        }
        if (nid == kGetPtoUpperNid) {
            table = LibcCtypeTable::ToUpper;
            return true;
        }
        return false;
    }

    /// Guest address of the first table entry (byte 0). Only valid while the
    /// data page is initialized.
    static uint64_t LibcCtypeTableAddress(LibcCtypeTable table) {
        switch (table) {
        case LibcCtypeTable::Ctype:
            return kBaseAddress + kLibcCtypeTableOffset + 2;
        case LibcCtypeTable::ToLower:
            return kBaseAddress + kLibcToLowerTableOffset + 2;
        case LibcCtypeTable::ToUpper:
            return kBaseAddress + kLibcToUpperTableOffset + 2;
        }
        return 0;
    }

    /// Seeds the compatibility TCB words used by the PS5 CRT's stack guard.
    /// Called for every guest thread, not only the process entry thread.
    static bool SeedThreadTcb(Core::Memory::IVirtualMemory& memory,
                              uint64_t fsBase) {
        if (fsBase == 0) return false;
        return memory.TryWrite(fsBase + 0x28,
                               reinterpret_cast<const uint8_t*>(&kGuardValue),
                               sizeof(kGuardValue)) &&
            memory.TryWrite(fsBase + 0x800,
                            reinterpret_cast<const uint8_t*>(&kGuardValue),
                            sizeof(kGuardValue)) &&
            memory.TryWrite(fsBase + 0x810,
                            reinterpret_cast<const uint8_t*>(&kGuardValue),
                            sizeof(kGuardValue));
    }

    uint64_t ProcessArgumentVectorAddress() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return initialized_ ? kBaseAddress + kArgumentVectorOffset : 0;
    }

    /// Process-global pointer used by the kernel export table. The runtime
    /// installs its instance before loading an image and clears it on teardown.
    static void SetActive(HleDataSymbols* symbols) {
        std::lock_guard<std::mutex> lock(activeMutex());
        active() = symbols;
    }

    static HleDataSymbols* Active() {
        std::lock_guard<std::mutex> lock(activeMutex());
        return active();
    }

    static uint64_t StackGuardObjectAddress() {
        return kBaseAddress + kGuardOffset;
    }

    /// Guest addresses of the sanitizer replacement tables. Both tables are
    /// seeded in the HLE data page with their size qword at +0; every function
    /// pointer entry is zero.
    static uint64_t SanitizerMallocReplaceTableAddress() {
        return kBaseAddress + kSanitizerMallocReplaceOffset;
    }

    static uint64_t SanitizerNewReplaceTableAddress() {
        return kBaseAddress + kSanitizerNewReplaceOffset;
    }

private:
    static constexpr uint64_t kGuardOffset = 0x00;
    static constexpr uint64_t kProgramNameBufferOffset = 0x40;
    static constexpr uint64_t kProgramNamePointerOffset = 0x240;
    static constexpr uint64_t kArgumentVectorOffset = 0x250;
    static constexpr uint64_t kLibcNeedFlagOffset = 0x270;
    static constexpr uint64_t kLibcInternalNeedFlagOffset = 0x274;
    static constexpr uint64_t kClassicLocaleObjectOffset = 0x280;
    static constexpr uint64_t kClassicLocaleImplOffset = 0x2A0;
    static constexpr uint64_t kClassicLocaleVtableOffset = 0x300;
    static constexpr uint64_t kClassicLocaleVtableSlots = 32;
    static constexpr uint64_t kClassicLocaleFacetsOffset = 0x500;
    static constexpr uint64_t kClassicLocaleNameOffset = 0x700;
    static constexpr uint64_t kClassicLocaleFacetOffset = 0x740;
    // ctype<char> stores the 256-entry widen/class table pointer at +0x10.
    static constexpr uint64_t kClassicLocaleCtypeTableOffset = 0x800;
    static constexpr uint64_t kClassicLocaleCtypeTableEntries = 256;
    static constexpr uint64_t kClassicLocaleFacetCount = 64;
    static constexpr uint64_t kLibcCtypeTableOffset = 0xA00;
    static constexpr uint64_t kLibcToLowerTableOffset = 0xC80;
    static constexpr uint64_t kLibcToUpperTableOffset = 0xF00;
    static constexpr uint64_t kSanitizerMallocReplaceOffset = 0x1200;
    static constexpr uint64_t kSanitizerNewReplaceOffset = 0x1280;
    static constexpr uint64_t kGuestCodeOffset = kDataRegionSize;
    static constexpr uint64_t kImportDataStartOffset = 0x1400;
    static constexpr uint64_t kImportDataEndOffset = kDataRegionSize;

    /// Builds the guest-side data the Dinkumware std::locale implementation
    /// expects for the classic locale: a locale holding one _Impl pointer, an
    /// _Impl with vtable/facets/name, and guest code stubs for the virtual
    /// incref/decref and facet hooks. Static initializers only reference the
    /// classic locale's identity and facets; no host pointers are exposed.
    template <typename WriteU64>
    static void SeedClassicLocale(std::array<uint8_t, kDataRegionSize>& page,
                                  const WriteU64& writeU64) {
        const uint64_t base = kBaseAddress;
        const uint64_t retZero = base + kGuestCodeOffset;

        // Two qwords of vtable header, then one slot per locale facet hook and
        // the _Impl virtuals. Returning zero is safe for facet hooks.
        for (uint64_t slot = 0; slot < kClassicLocaleVtableSlots; ++slot) {
            writeU64(kClassicLocaleVtableOffset + slot * 8, retZero);
        }
        // _Facet_base declares _Incref and _Decref as its first two virtuals.
        // Point them at guest-resident code that updates the _Impl refcount so
        // locale copies and destruction keep the object alive for the correct
        // lifetime. The remaining slots stay return-zero hooks.
        writeU64(kClassicLocaleVtableOffset,
                 base + kGuestCodeOffset + kGuestIncrefCodeOffset);
        writeU64(kClassicLocaleVtableOffset + 8,
                 base + kGuestCodeOffset + kGuestDecrefCodeOffset);
        writeU64(kClassicLocaleObjectOffset, base + kClassicLocaleImplOffset);
        writeU64(kClassicLocaleImplOffset + 0x00, base + kClassicLocaleVtableOffset);
        writeU64(kClassicLocaleImplOffset + 0x08, 1); // reference count
        writeU64(kClassicLocaleImplOffset + 0x10, base + kClassicLocaleFacetsOffset);
        writeU64(kClassicLocaleImplOffset + 0x18, kClassicLocaleFacetCount);
        writeU64(kClassicLocaleImplOffset + 0x20, 0x3F); // all categories
        page[kClassicLocaleImplOffset + 0x24] = 0;     // not transparent
        page[kClassicLocaleImplOffset + 0x28] = 0;     // name pointer, patched below
        std::memcpy(page.data() + kClassicLocaleNameOffset, "C", 2);
        writeU64(kClassicLocaleImplOffset + 0x28, base + kClassicLocaleNameOffset);
        for (uint64_t index = 0; index < kClassicLocaleFacetCount; ++index) {
            writeU64(kClassicLocaleFacetsOffset + index * 8,
                base + kClassicLocaleFacetOffset);
        }
        writeU64(kClassicLocaleFacetOffset + 0x00, base + kClassicLocaleVtableOffset);
        writeU64(kClassicLocaleFacetOffset + 0x10, base + kClassicLocaleCtypeTableOffset);
        for (uint64_t index = 0; index < kClassicLocaleCtypeTableEntries; ++index) {
            const uint16_t entry = static_cast<uint16_t>(index);
            std::memcpy(page.data() + kClassicLocaleCtypeTableOffset + index * 2,
                &entry, sizeof(entry));
        }
    }

    /// Seeds the three 257-entry C-locale tables. The flag bits and the
    /// punctuation/control classification match the table shipped in
    /// libSceLibcInternal 11.00 (verified against shadPS4's dump).
    static void SeedLibcCtypeTables(std::array<uint8_t, kDataRegionSize>& page) {
        constexpr int16_t kFlagXDigit = 0x001;
        constexpr int16_t kFlagUpper = 0x002;
        constexpr int16_t kFlagSpace = 0x004;
        constexpr int16_t kFlagPunct = 0x008;
        constexpr int16_t kFlagLower = 0x010;
        constexpr int16_t kFlagDigit = 0x020;
        constexpr int16_t kFlagCtrlWs = 0x040;
        constexpr int16_t kFlagCtrl = 0x080;
        constexpr int16_t kFlagTab = 0x400;
        const auto isDigit = [](int c) { return c >= '0' && c <= '9'; };
        const auto isUpper = [](int c) { return c >= 'A' && c <= 'Z'; };
        const auto isLower = [](int c) { return c >= 'a' && c <= 'z'; };
        const auto writeEntry = [&](uint64_t offset, uint64_t index, int16_t value) {
            std::memcpy(page.data() + offset + index * 2, &value, sizeof(value));
        };
        const auto writeTable = [&](uint64_t offset, int16_t eofValue, bool caseTable,
                                    bool toUpper) {
            writeEntry(offset, 0, eofValue);
            for (int c = 0; c < 256; ++c) {
                int16_t value = static_cast<int16_t>(c);
                if (caseTable) {
                    if (toUpper && isLower(c)) value = static_cast<int16_t>(c - 'a' + 'A');
                    else if (!toUpper && isUpper(c)) value = static_cast<int16_t>(c - 'A' + 'a');
                } else {
                    int16_t flags = 0;
                    if (c < 0x20 || c == 0x7f) flags |= kFlagCtrl;
                    if (c >= '\t' && c <= '\r') flags |= kFlagCtrlWs;
                    if (c == '\t') flags |= kFlagTab;
                    if (c == ' ') flags |= kFlagSpace;
                    if (isDigit(c)) flags |= kFlagDigit | kFlagXDigit;
                    if (isUpper(c)) flags |= kFlagUpper;
                    if (isLower(c)) flags |= kFlagLower;
                    if ((c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f')) flags |= kFlagXDigit;
                    if (c > ' ' && c < 0x7f && !isDigit(c) && !isUpper(c) && !isLower(c)) {
                        flags |= kFlagPunct;
                    }
                    value = flags;
                }
                writeEntry(offset, static_cast<uint64_t>(c) + 1, value);
            }
        };
        writeTable(kLibcCtypeTableOffset, 0, false, false);
        writeTable(kLibcToLowerTableOffset, -1, true, false);
        writeTable(kLibcToUpperTableOffset, -1, true, true);
    }

    static std::mutex& activeMutex() {
        static std::mutex mutex;
        return mutex;
    }
    static HleDataSymbols*& active() {
        static HleDataSymbols* pointer = nullptr;
        return pointer;
    }

    mutable std::mutex mutex_;
    Core::Memory::IVirtualMemory* memory_ = nullptr;
    bool initialized_ = false;
    uint64_t nextImportDataOffset_ = kImportDataStartOffset;
    std::unordered_map<std::string, uint64_t> importDataObjects_;
    std::unordered_map<std::string, uint64_t> importDataObjectSizes_;
    std::string processImageName_;
};

} // namespace Layra::HLE
