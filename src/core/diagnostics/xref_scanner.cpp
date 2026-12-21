// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "xref_scanner.h"

#include "core/memory/virtual_memory.h"

#include <Zydis/Zydis.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <set>
#include <tuple>

namespace Layra::Core::Diagnostics {
namespace {

bool InRequests(uint64_t value, const std::vector<XrefRequest>& requests) {
    for (const auto& request : requests) {
        if (value >= request.start && value < request.end) return true;
    }
    return false;
}

std::string FormatInstruction(const ZydisDecodedInstruction& instruction,
                              const ZydisDecodedOperand* operands, uint64_t address) {
    ZydisFormatter formatter{};
    if (!ZYAN_SUCCESS(ZydisFormatterInit(&formatter, ZYDIS_FORMATTER_STYLE_INTEL))) return {};
    char text[192]{};
    if (!ZYAN_SUCCESS(ZydisFormatterFormatInstruction(&formatter, &instruction, operands,
            instruction.operand_count_visible, text, sizeof(text), address, nullptr))) {
        return {};
    }
    return text;
}

} // namespace

XrefResult ScanXrefs(const GuestAddressMap& map, const Memory::IVirtualMemory& memory,
                     const std::vector<XrefRequest>& requests, size_t hitLimit) {
    XrefResult result;
    if (requests.empty() || hitLimit == 0) return result;
    constexpr uint64_t kMaxScannedBytes = 64ull * 1024ull * 1024ull;
    constexpr uint64_t kMaxScannedInstructions = 4ull * 1024ull * 1024ull;
    constexpr uint64_t kMaxScanMilliseconds = 2000;
    const auto scanDeadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(kMaxScanMilliseconds);
    std::set<std::tuple<uint64_t, uint64_t, std::string>> seen;

    auto addHit = [&](XrefHit hit) {
        if (result.hits.size() >= hitLimit) {
            result.truncated = true;
            return false;
        }
        const auto key = std::make_tuple(hit.from, hit.target, hit.kind);
        if (!seen.insert(key).second) return true;
        result.hits.push_back(std::move(hit));
        return true;
    };

    for (const auto& relocation : map.Relocations()) {
        if (!InRequests(relocation.target, requests)) continue;
        XrefHit hit;
        hit.target = relocation.target;
        hit.from = relocation.slot;
        hit.kind = "relocation";
        hit.module = relocation.module;
        hit.moduleOffset = relocation.slot >= relocation.moduleBase
            ? relocation.slot - relocation.moduleBase : 0;
        hit.symbol = relocation.symbol;
        hit.library = relocation.library;
        hit.relocationType = relocation.relocationType;
        if (!addHit(std::move(hit))) break;
    }

    ZydisDecoder decoder{};
    if (!ZYAN_SUCCESS(ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64,
                                       ZYDIS_STACK_WIDTH_64))) {
        result.truncated = true;
        return result;
    }

    for (const auto& region : map.ExecutableRegions()) {
        uint64_t cursor = region.start;
        const uint64_t end = region.start + region.size;
        while (cursor < end) {
            if (result.scannedBytes >= kMaxScannedBytes ||
                result.scannedInstructions >= kMaxScannedInstructions ||
                result.hits.size() >= hitLimit) {
                result.truncated = true;
                break;
            }
            if ((result.scannedInstructions & 0xFFF) == 0 &&
                std::chrono::steady_clock::now() >= scanDeadline) {
                result.truncated = true;
                break;
            }
            uint8_t bytes[ZYDIS_MAX_INSTRUCTION_LENGTH]{};
            const uint64_t remaining = end - cursor;
            const size_t length = static_cast<size_t>(
                (std::min)(remaining, static_cast<uint64_t>(sizeof(bytes))));
            if (!memory.TryRead(cursor, bytes, length)) {
                ++cursor;
                continue;
            }
            ZydisDecodedInstruction instruction{};
            ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT]{};
            if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, bytes, length,
                                                     &instruction, operands))) {
                ++cursor;
                continue;
            }
            ++result.scannedInstructions;
            result.scannedBytes += instruction.length;
            for (size_t index = 0; index < instruction.operand_count_visible; ++index) {
                const auto& operand = operands[index];
                uint64_t target = 0;
                std::string kind;
                if (operand.type == ZYDIS_OPERAND_TYPE_MEMORY) {
                    if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&instruction, &operand,
                                                               cursor, &target))) continue;
                    kind = "memory";
                } else if (operand.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                    if (operand.imm.is_relative) {
                        if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&instruction, &operand,
                                                                   cursor, &target))) continue;
                        kind = "branch";
                    } else {
                        target = operand.imm.value.u;
                        kind = "immediate";
                    }
                } else {
                    continue;
                }
                if (!InRequests(target, requests)) continue;
                XrefHit hit;
                hit.target = target;
                hit.from = cursor;
                hit.kind = kind;
                hit.instruction = FormatInstruction(instruction, operands, cursor);
                hit.module = region.module;
                hit.moduleOffset = region.moduleBase != 0 && cursor >= region.moduleBase
                    ? cursor - region.moduleBase : 0;
                if (!addHit(std::move(hit))) break;
            }
            if (result.hits.size() >= hitLimit) {
                result.truncated = true;
                break;
            }
            cursor += instruction.length == 0 ? 1 : instruction.length;
        }
        if (result.truncated) break;
    }
    return result;
}

} // namespace Layra::Core::Diagnostics
