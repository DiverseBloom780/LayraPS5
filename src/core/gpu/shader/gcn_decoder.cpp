// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// GFX10 decode subset. Header and operand fields follow SharpEmu's
// GcnShaderDecoder.cs and Gen5InlineConstants.cs (GPL-2.0-or-later,
// Copyright (C) 2026 SharpEmu Emulator Project). The implementation is
// rewritten in C++ and deliberately rejects encodings outside this slice.

#include "gcn_ir.h"

#include "core/memory/virtual_memory.h"

#include <cstring>
#include <iomanip>
#include <sstream>

namespace Layra::Core::Gpu {
namespace {

constexpr uint32_t kMaxProgramDwords = 512;
constexpr uint32_t kVccRegister = 106;

std::string PcText(uint32_t pc) {
    std::ostringstream out;
    out << "0x" << std::hex << pc;
    return out.str();
}

bool ReadDword(const Memory::IVirtualMemory& memory, uint64_t address,
               uint32_t& value) {
    uint8_t bytes[4]{};
    if (!memory.TryRead(address, bytes, sizeof(bytes))) return false;
    std::memcpy(&value, bytes, sizeof(value));
    return true;
}

bool IsSgprEncoding(uint32_t encoded) {
    return encoded <= 105 || (encoded >= 106 && encoded <= 127);
}

bool IsInlineConstant(uint32_t encoded) {
    return (encoded >= 128 && encoded <= 208) ||
           (encoded >= 240 && encoded <= 248);
}

bool DecodeOperand(uint32_t encoded, GcnOperand& operand) {
    if (encoded >= 256 && encoded <= 511) {
        operand.kind = GcnOperandKind::Vgpr;
        operand.value = encoded - 256;
        return true;
    }
    if (encoded == kVccRegister) {
        operand.kind = GcnOperandKind::Vcc;
        operand.value = encoded;
        return true;
    }
    if (IsSgprEncoding(encoded)) {
        operand.kind = GcnOperandKind::Sgpr;
        operand.value = encoded;
        return true;
    }
    if (IsInlineConstant(encoded)) {
        operand.kind = GcnOperandKind::InlineConstant;
        operand.value = encoded;
        return true;
    }
    // 255 is the literal marker in the VOP1/VOP2/VOP3 forms used here. The
    // reference decoder rejects the reserved 249/250 and 252-254 encodings;
    // accepting one would consume a literal dword and desynchronize the stream.
    if (encoded == 255) {
        operand.kind = GcnOperandKind::Literal;
        operand.value = 0;
        return true;
    }
    return false;
}

uint32_t OperandCount(uint32_t opcode) {
    switch (opcode) {
    case 0x181: return 1; // V_MOV_B32
    case 0xC2: return 2;  // V_CMP_EQ_U32
    case 0x101: return 3; // V_CNDMASK_B32
    case 0x103: return 2; // V_ADD_F32
    case 0x108: return 2; // V_MUL_F32
    case 0x141: return 3; // V_MAD_F32
    default: return 0;
    }
}

GcnOpcode MapOpcode(uint32_t opcode, bool& valid) {
    valid = true;
    switch (opcode) {
    case 0x181: return GcnOpcode::MovB32;
    case 0xC2: return GcnOpcode::CmpEqU32;
    case 0x101: return GcnOpcode::CndmaskB32;
    case 0x103: return GcnOpcode::AddF32;
    case 0x108: return GcnOpcode::MulF32;
    case 0x141: return GcnOpcode::MadF32;
    default: valid = false; return GcnOpcode::Nop;
    }
}

} // namespace

bool GcnDecoder::Decode(const Memory::IVirtualMemory& memory, uint64_t address,
                        GcnProgram& program, std::string& error) const {
    program = {};
    if (address == 0) {
        error = "GCN shader address is null.";
        return false;
    }
    for (uint32_t dwordIndex = 0; dwordIndex < kMaxProgramDwords;) {
        const uint64_t pcAddress = address + static_cast<uint64_t>(dwordIndex) * 4u;
        uint32_t word = 0;
        if (!ReadDword(memory, pcAddress, word)) {
            error = "GCN shader words are unreadable at " + PcText(dwordIndex * 4) + ".";
            return false;
        }
        GcnInstruction instruction;
        instruction.pc = dwordIndex * 4;
        instruction.word0 = word;

        // EXP: 0xF8000000 | target << 4 | enable, followed by four VGPR
        // byte selectors.
        if ((word >> 26) == 0x3E) {
            uint32_t extra = 0;
            if (!ReadDword(memory, pcAddress + 4, extra)) {
                error = "Truncated GCN EXP at PC " + PcText(instruction.pc) + ".";
                return false;
            }
            instruction.sizeDwords = 2;
            instruction.opcode = GcnOpcode::Export;
            instruction.word1 = extra;
            instruction.exportTarget = static_cast<uint8_t>((word >> 4) & 63);
            instruction.exportEnable = static_cast<uint8_t>(word & 15);
            instruction.operandCount = 4;
            for (uint8_t component = 0; component < 4; ++component) {
                instruction.operands[component].kind = GcnOperandKind::Vgpr;
                instruction.operands[component].value = (extra >> (component * 8)) & 0xFF;
            }
            program.instructions.push_back(instruction);
            dwordIndex += instruction.sizeDwords;
            continue;
        }

        // GFX10 MUBUF BUFFER_STORE_DWORD. The encoding was cross-checked with
        // the LLVM GFX10 disassembler fixture: opcode 28, word0[11:0] is the
        // immediate byte offset and word1 carries vaddr/vdata/srsrc/soffset.
        // Only the plain immediate-offset form is modeled; offset/index
        // enables, LDS, cache and TFE controls are named rejections.
        if ((word & 0xF0000000u) == 0xE0000000u) {
            uint32_t extra = 0;
            if (!ReadDword(memory, pcAddress + 4, extra)) {
                error = "Truncated GCN MUBUF at PC " + PcText(instruction.pc) + ".";
                return false;
            }
            const uint32_t mubufOpcode = (word >> 18) & 0x7Fu;
            if (mubufOpcode != 28u) {
                std::ostringstream out;
                out << "Unsupported GCN MUBUF opcode 0x" << std::hex
                    << mubufOpcode << " at PC " << PcText(instruction.pc) << ".";
                error = out.str();
                return false;
            }
            const bool offen = (word & (1u << 12)) != 0;
            const bool idxen = (word & (1u << 13)) != 0;
            const bool lds = (word & (1u << 16)) != 0;
            const bool glc = (word & (1u << 14)) != 0;
            const bool slc = (word & (1u << 17)) != 0;
            if (offen || idxen || lds || glc || slc || (word & 0x00080000u) != 0) {
                error = "BUFFER_STORE_DWORD uses an unsupported address/cache modifier at PC " +
                        PcText(instruction.pc) + ".";
                return false;
            }
            const uint32_t vaddr = extra & 0xFFu;
            const uint32_t vdata = (extra >> 8) & 0xFFu;
            const uint32_t srsrc = ((extra >> 16) & 0x1Fu) * 4u;
            const uint32_t soffset = (extra >> 24) & 0xFFu;
            if (vaddr >= 256u || vdata >= 256u || srsrc + 4u > 128u) {
                error = "BUFFER_STORE_DWORD register range is out of bounds at PC " +
                        PcText(instruction.pc) + ".";
                return false;
            }
            instruction.opcode = GcnOpcode::BufferStoreDword;
            instruction.word1 = extra;
            instruction.bufferVaddr = static_cast<uint8_t>(vaddr);
            instruction.bufferVdata = static_cast<uint8_t>(vdata);
            instruction.bufferSrsrc = static_cast<uint8_t>(srsrc);
            instruction.bufferSoffset = static_cast<uint8_t>(soffset);
            instruction.bufferOffset = static_cast<uint16_t>(word & 0xFFFu);
            instruction.sizeDwords = 2;
            program.instructions.push_back(instruction);
            dwordIndex += instruction.sizeDwords;
            continue;
        }

        // S_ENDPGM / S_NOP scalar encoding.
        if ((word & 0xC0000000u) == 0x80000000u && ((word >> 23) & 127u) == 127u) {
            const uint32_t opcode = (word >> 16) & 127u;
            if (opcode == 0) {
                instruction.opcode = GcnOpcode::Nop;
                program.instructions.push_back(instruction);
                ++dwordIndex;
                continue;
            }
            if (opcode == 1) {
                instruction.opcode = GcnOpcode::EndProgram;
                program.instructions.push_back(instruction);
                ++dwordIndex;
                program.sizeDwords = dwordIndex;
                return true;
            }
            error = "Unsupported GCN SOPP opcode " + std::to_string(opcode) +
                    " at PC " + PcText(instruction.pc) + ".";
            return false;
        }

        // VINTRP: 0x32 major, opcode bits 16-17 (P1, P2, MOV), destination
        // VGPR bits 18-25, source VGPR bits 0-7, attribute bits 10-15 and
        // channel bits 8-9. Only the P1/P2 pair used by fragment shaders is
        // modeled; V_INTERP_MOV is rejected.
        if ((word >> 26) == 0x32) {
            const uint32_t opcode = (word >> 16) & 3u;
            if (opcode != 0 && opcode != 1) {
                error = "Unsupported VINTRP opcode " + std::to_string(opcode) +
                        " at PC " + PcText(instruction.pc) + ".";
                return false;
            }
            const uint32_t source = word & 0xFFu;
            const uint32_t destination = (word >> 18) & 0xFFu;
            if (source >= 256 || destination >= 256) {
                error = "VINTRP VGPR operand is out of range at PC " +
                        PcText(instruction.pc) + ".";
                return false;
            }
            instruction.opcode = opcode == 0 ? GcnOpcode::InterpP1
                                             : GcnOpcode::InterpP2;
            instruction.operandCount = 1;
            instruction.operands[0].kind = GcnOperandKind::Vgpr;
            instruction.operands[0].value = source;
            instruction.destination = static_cast<uint8_t>(destination);
            instruction.interpolationAttribute =
                static_cast<uint8_t>((word >> 10) & 63u);
            instruction.interpolationChannel =
                static_cast<uint8_t>((word >> 8) & 3u);
            instruction.sizeDwords = 1;
            program.instructions.push_back(instruction);
            ++dwordIndex;
            continue;
        }

        // MIMG IMAGE_SAMPLE (opcode 0x20): two dwords. Only a normalized,
        // non-array 2D sample with a full four-channel data mask is modeled.
        if ((word >> 26) == 0x3C) {
            uint32_t extra = 0;
            if (!ReadDword(memory, pcAddress + 4, extra)) {
                error = "Truncated GCN MIMG at PC " + PcText(instruction.pc) + ".";
                return false;
            }
            const uint32_t imageOpcode = (word >> 18) & 0x7Fu;
            if (imageOpcode != 0x20) {
                std::ostringstream out;
                out << "Unsupported GCN MIMG opcode 0x" << std::hex
                    << imageOpcode << " at PC " << PcText(instruction.pc) << ".";
                error = out.str();
                return false;
            }
            const uint32_t dmask = (word >> 8) & 0xFu;
            if (dmask != 0xFu || (word & ((1u << 12) | (1u << 13) |
                                          (1u << 14) | (1u << 15) |
                                          (1u << 16) | (1u << 17))) != 0) {
                error = "MIMG IMAGE_SAMPLE must be a normalized, non-array 2D "
                        "sample with dmask=0xF at PC " +
                        PcText(instruction.pc) + ".";
                return false;
            }
            instruction.opcode = GcnOpcode::ImageSample;
            instruction.word1 = extra;
            instruction.imageVaddr = static_cast<uint8_t>(extra & 0xFFu);
            instruction.imageVdata = static_cast<uint8_t>((extra >> 8) & 0xFFu);
            instruction.imageSrsrc = static_cast<uint8_t>(((extra >> 16) & 31u) * 4u);
            instruction.imageSsamp = static_cast<uint8_t>(((extra >> 21) & 31u) * 4u);
            instruction.imageDmask = static_cast<uint8_t>(dmask);
            instruction.operandCount = 0;
            instruction.sizeDwords = 2;
            if (static_cast<uint32_t>(instruction.imageVaddr) + 1u >= 256u ||
                static_cast<uint32_t>(instruction.imageVdata) + 3u >= 256u) {
                error = "MIMG register range is out of bounds at PC " +
                        PcText(instruction.pc) + ".";
                return false;
            }
            program.instructions.push_back(instruction);
            dwordIndex += instruction.sizeDwords;
            continue;
        }

        // GFX10 VOP3A/VOP3B use the 0x34/0x35 major encodings with a 10-bit
        // opcode at bits 16-25. This is not the GCN3 9-bit opcode layout.
        if ((word >> 26) == 0x34 || (word >> 26) == 0x35) {
            uint32_t extra = 0;
            if (!ReadDword(memory, pcAddress + 4, extra)) {
                error = "Truncated GCN VOP3 at PC " + PcText(instruction.pc) + ".";
                return false;
            }
            // GFX10 VOP3 control fields: abs is word0[10:8], op_sel is
            // word0[14:11], clamp is word0[15], omod is word1[28:27], and
            // neg is word1[31:29]. None are implemented, so reject every one
            // rather than decoding modified operands as unmodified.
            if ((word & 0xFF00u) != 0 || (extra & 0xF8000000u) != 0) {
                std::ostringstream out;
                out << "Unsupported VOP3 source/output modifiers word0=0x"
                    << std::hex << word << " word1=0x" << extra
                    << " at PC " << PcText(instruction.pc) << ".";
                error = out.str();
                return false;
            }
            const uint32_t opcode = (word >> 16) & 0x3FFu;
            bool valid = false;
            const GcnOpcode mapped = MapOpcode(opcode, valid);
            if (!valid) {
                std::ostringstream out;
                out << "Unsupported GCN VOP3 opcode 0x" << std::hex << opcode
                    << " at PC " << PcText(instruction.pc) << ".";
                error = out.str();
                return false;
            }
            const uint32_t operandCount = OperandCount(opcode);
            instruction.opcode = mapped;
            instruction.word1 = extra;
            instruction.destination = static_cast<uint8_t>(word & 0xFFu);
            instruction.sizeDwords = 2;
            if (mapped == GcnOpcode::CmpEqU32 && instruction.destination != kVccRegister) {
                error = "V_CMP_EQ_U32 must write VCC at PC " +
                        PcText(instruction.pc) + ".";
                return false;
            }
            bool needsLiteral = false;
            instruction.operandCount = static_cast<uint8_t>(operandCount);
            for (uint32_t index = 0; index < operandCount; ++index) {
                const uint32_t encoded = (extra >> (index * 9)) & 511u;
                if (!DecodeOperand(encoded, instruction.operands[index])) {
                    error = "Unsupported VOP3 source encoding " +
                            std::to_string(encoded) + " at PC " +
                            PcText(instruction.pc) + ".";
                    return false;
                }
                if (instruction.operands[index].kind == GcnOperandKind::Literal) {
                    needsLiteral = true;
                }
            }
            if (mapped == GcnOpcode::CndmaskB32 &&
                instruction.operands[2].kind != GcnOperandKind::Vcc) {
                error = "V_CNDMASK_B32 requires VCC as its third source at PC " +
                        PcText(instruction.pc) + ".";
                return false;
            }
            if (needsLiteral) {
                uint32_t literal = 0;
                if (!ReadDword(memory, pcAddress + 8, literal)) {
                    error = "Truncated GCN literal at PC " +
                            PcText(instruction.pc) + ".";
                    return false;
                }
                instruction.word2 = literal;
                instruction.sizeDwords = 3;
                bool assigned = false;
                for (uint32_t index = 0; index < operandCount; ++index) {
                    if (instruction.operands[index].kind == GcnOperandKind::Literal) {
                        if (assigned) {
                            error = "Multiple literal operands are unsupported at PC " +
                                    PcText(instruction.pc) + ".";
                            return false;
                        }
                        instruction.operands[index].value = literal;
                        assigned = true;
                    }
                }
            }
            program.instructions.push_back(instruction);
            dwordIndex += instruction.sizeDwords;
            continue;
        }

        // SMRD scalar-memory loads. Only the immediate-offset S_LOAD_DWORD
        // family is modeled; the dynamic SGPR offset form and SBUFFER forms
        // are named rejections.
        if ((word & 0xF8000000u) == 0xC0000000u) {
            const uint32_t smrdOpcode = (word >> 22) & 31u;
            if (smrdOpcode > 2) {
                std::ostringstream out;
                out << "Unsupported GCN SMRD opcode 0x" << std::hex
                    << smrdOpcode << " at PC " << PcText(instruction.pc) << ".";
                error = out.str();
                return false;
            }
            if ((word & 0x100u) == 0) {
                error = "Dynamic-offset S_LOAD_DWORD is not supported at PC " +
                        PcText(instruction.pc) + ".";
                return false;
            }
            const uint32_t base = ((word >> 9) & 63u) * 2u;
            const uint32_t destination = (word >> 15) & 127u;
            const uint32_t count = 1u << smrdOpcode;
            if (base >= 128u || destination + count > 128u) {
                error = "S_LOAD_DWORD SGPR range is out of bounds at PC " +
                        PcText(instruction.pc) + ".";
                return false;
            }
            instruction.opcode = smrdOpcode == 0 ? GcnOpcode::SLoadDword
                : (smrdOpcode == 1 ? GcnOpcode::SLoadDwordX2
                                   : GcnOpcode::SLoadDwordX4);
            instruction.scalarBase = static_cast<uint8_t>(base);
            instruction.scalarDestination = static_cast<uint8_t>(destination);
            instruction.scalarOffsetDwords = static_cast<uint8_t>(word & 0xFFu);
            instruction.scalarCount = static_cast<uint8_t>(count);
            instruction.sizeDwords = 1;
            program.instructions.push_back(instruction);
            ++dwordIndex;
            continue;
        }

        // Canonical VOP1/VOP2/VOPC encodings. VOP3 above is the wide form of
        // the same operations; both are decoded so production shader words are
        // not forced through the test-friendly wide encoding.
        if ((word & 0xF8000000u) == 0xC0000000u) {
            std::ostringstream out;
            out << "Unsupported GCN SMRD instruction 0x" << std::hex << word
                << " at PC " << PcText(instruction.pc) << ".";
            error = out.str();
            return false;
        }
        if ((word & 0x80000000u) == 0) {
            const uint32_t major = (word >> 25) & 63u;
            if (major == 63u || major == 62u || major <= 63u) {
                const bool vop1 = major == 63u;
                const bool vopc = major == 62u;
                const uint32_t opcode = vop1 ? ((word >> 9) & 0xFFu)
                                             : (vopc ? ((word >> 17) & 0xFFu)
                                                     : major);
                bool valid = true;
                if (vop1) {
                    valid = opcode == 0x01; // V_MOV_B32
                    instruction.opcode = GcnOpcode::MovB32;
                } else if (vopc) {
                    valid = opcode == 0xC2; // V_CMP_EQ_U32
                    instruction.opcode = GcnOpcode::CmpEqU32;
                } else {
                    valid = opcode == 0x01 || opcode == 0x03 || opcode == 0x08;
                    instruction.opcode = opcode == 0x01 ? GcnOpcode::CndmaskB32
                        : (opcode == 0x03 ? GcnOpcode::AddF32 : GcnOpcode::MulF32);
                }
                if (!valid) {
                    std::ostringstream out;
                    out << "Unsupported GCN VOP opcode 0x" << std::hex << opcode
                        << " in word 0x" << word << " at PC "
                        << PcText(instruction.pc) << ".";
                    error = out.str();
                    return false;
                }
                instruction.word1 = 0;
                instruction.destination = vopc
                    ? static_cast<uint8_t>(kVccRegister)
                    : static_cast<uint8_t>((word >> 17) & 0xFFu);
                instruction.operandCount = vop1 ? 1u : 2u;
                instruction.sizeDwords = 1;
                const uint32_t source0 = word & 511u;
                const uint32_t source1 = (word >> 9) & 255u;
                if (!DecodeOperand(source0, instruction.operands[0])) {
                    error = "Unsupported VOP source encoding at PC " +
                            PcText(instruction.pc) + ".";
                    return false;
                }
                if (!vop1) {
                    // In canonical VOP2/VOPC the 8-bit src1 field is a VGPR
                    // number only. It cannot carry SGPR, inline or literal
                    // encodings; treating it as a general source changes
                    // instruction boundaries and is not GFX10 hardware.
                    instruction.operands[1].kind = GcnOperandKind::Vgpr;
                    instruction.operands[1].value = source1;
                }
                if (instruction.opcode == GcnOpcode::CndmaskB32) {
                    instruction.operands[2].kind = GcnOperandKind::Vcc;
                    instruction.operands[2].value = kVccRegister;
                    instruction.operandCount = 3;
                }
                bool literal = instruction.operands[0].kind == GcnOperandKind::Literal;
                for (uint32_t index = 1; index < instruction.operandCount; ++index) {
                    literal = literal ||
                        instruction.operands[index].kind == GcnOperandKind::Literal;
                }
                if (literal) {
                    uint32_t value = 0;
                    if (!ReadDword(memory, pcAddress + 4, value)) {
                        error = "Truncated GCN literal at PC " +
                                PcText(instruction.pc) + ".";
                        return false;
                    }
                    instruction.sizeDwords = 2;
                    instruction.word2 = value;
                    bool assigned = false;
                    for (uint32_t index = 0; index < instruction.operandCount; ++index) {
                        if (instruction.operands[index].kind == GcnOperandKind::Literal) {
                            if (assigned) {
                                error = "Multiple literal operands are unsupported at PC " +
                                        PcText(instruction.pc) + ".";
                                return false;
                            }
                            instruction.operands[index].value = value;
                            assigned = true;
                        }
                    }
                }
                program.instructions.push_back(instruction);
                dwordIndex += instruction.sizeDwords;
                continue;
            }
        }

        std::ostringstream out;
        out << "Unsupported GCN instruction 0x" << std::hex << word
            << " at PC " << PcText(instruction.pc) << ".";
        error = out.str();
        return false;
    }
    error = "GCN shader exceeded " + std::to_string(kMaxProgramDwords) +
            " dwords without S_ENDPGM.";
    return false;
}

} // namespace Layra::Core::Gpu
