// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Adapted header semantics from SharpEmu PacketHeader.cs
// (Copyright (C) 2026 SharpEmu Emulator Project, GPL-2.0-or-later).

#include "agc_packet.h"

#include <cstring>
#include <sstream>

namespace Layra::Core::Gpu {
namespace {

std::string Hex(uint64_t value) {
    std::ostringstream out;
    out << "0x" << std::hex << value;
    return out.str();
}

bool AddWouldOverflow(uint64_t address, uint64_t amount) {
    return address > UINT64_MAX - amount;
}

} // namespace

AgcPacketHeader AgcPacketHeader::Parse(uint32_t raw) {
    AgcPacketHeader header;
    header.raw = raw;
    header.type = raw >> 30;
    header.opcode = (raw >> 8) & 0xFFu;
    header.custom = (raw >> 2) & 0x3Fu;
    header.predicated = (raw & 1u) != 0;
    // A one-dword NOP carries an all-ones count field. Otherwise the count is
    // the payload dword count.
    header.headerOnlyNop = (raw & 0xFFFFFF00u) == kAgcHeaderOnlyNop;
    header.dwords = header.headerOnlyNop ? 1u : ((raw >> 16) & 0x3FFFu) + 2u;
    return header;
}

bool AgcPacketDecoder::Decode(uint64_t address, uint64_t endAddress,
                              AgcPacket& packet, std::string& error) const {
    packet = {};
    if (endAddress <= address) {
        error = "AGC command stream is empty at " + Hex(address) + ".";
        return false;
    }
    if (endAddress - address < sizeof(uint32_t)) {
        error = "AGC command stream is truncated before a packet header at " +
                Hex(address) + ".";
        return false;
    }
    uint8_t headerBytes[4]{};
    if (!memory_.TryRead(address, headerBytes, sizeof(headerBytes))) {
        error = "AGC packet header is unreadable at " + Hex(address) + ".";
        return false;
    }
    uint32_t raw = 0;
    std::memcpy(&raw, headerBytes, sizeof(raw));
    const AgcPacketHeader header = AgcPacketHeader::Parse(raw);
    if (header.type != kAgcPacketType3) {
        error = "AGC packet at " + Hex(address) + " has type " +
                std::to_string(header.type) + ", not type 3.";
        return false;
    }
    const uint64_t available = endAddress - address;
    if (static_cast<uint64_t>(header.dwords) * sizeof(uint32_t) > available) {
        error = "AGC packet at " + Hex(address) + " declares " +
                std::to_string(header.dwords) + " dwords but only " +
                std::to_string(available / sizeof(uint32_t)) +
                " are inside the stream.";
        return false;
    }
    if (AddWouldOverflow(address, static_cast<uint64_t>(header.dwords) * 4u)) {
        error = "AGC packet at " + Hex(address) + " overflows the address space.";
        return false;
    }
    packet.address = address;
    packet.header = header;
    packet.payloadDwords = header.dwords - 1u;
    return true;
}

bool AgcPacketDecoder::ReadPayload(const AgcPacket& packet,
                                   std::vector<uint32_t>& payload,
                                   std::string& error) const {
    payload.clear();
    if (packet.payloadDwords == 0) return true;
    payload.resize(packet.payloadDwords);
    const uint64_t payloadAddress = packet.address + sizeof(uint32_t);
    if (!memory_.TryRead(payloadAddress,
                         reinterpret_cast<uint8_t*>(payload.data()),
                         payload.size() * sizeof(uint32_t))) {
        error = "AGC packet payload is unreadable at " + Hex(payloadAddress) + ".";
        payload.clear();
        return false;
    }
    return true;
}

} // namespace Layra::Core::Gpu
