// Lane-exact scalar reference implementation for the curated vector
// instruction set. Kept in a separate included fragment so the JIT emission
// path stays readable; every helper validates its own operand widths and
// memory ranges before touching guest state.

using VectorBytes = std::array<uint8_t, 32>;

template <typename T>
T LoadLane(const VectorBytes& bytes, size_t offset) {
    T value{};
    std::memcpy(&value, bytes.data() + offset, sizeof(T));
    return value;
}

template <typename T>
void StoreLane(VectorBytes& bytes, size_t offset, T value) {
    std::memcpy(bytes.data() + offset, &value, sizeof(T));
}

bool ReadVectorBytes(ExecutionState* state, const DecodedInstruction* ins,
                     const GuestOperand& operand, size_t bytes,
                     VectorBytes& output) {
    if (bytes > output.size()) return false;
    if (operand.kind == OperandKind::Xmm || operand.kind == OperandKind::Ymm) {
        std::memcpy(output.data(),
                    reinterpret_cast<const uint8_t*>(state->ymm) + operand.reg * 32,
                    bytes);
        return true;
    }
    if (operand.kind != OperandKind::Memory) return false;
    ::Layra::Core::Diagnostics::Mb3Canary::SetCurrentGuestPc(state->rip);
    const uint64_t address = CalculateEffectiveAddress(state, ins, operand, true);
    if (!state->context->Memory().TryRead(address, output.data(), bytes)) {
        state->memoryFault = true;
        state->faultAddress = address;
        state->faultBits = static_cast<uint8_t>(bytes * 8);
        state->faultWrite = false;
        return false;
    }
    return true;
}

bool WriteVectorBytes(ExecutionState* state, uint8_t reg, size_t bytes,
                      const VectorBytes& value, bool vex) {
    if (bytes > 32) return false;
    uint8_t* destination = reinterpret_cast<uint8_t*>(state->ymm) + reg * 32;
    std::memcpy(destination, value.data(), bytes);
    if (vex && bytes == 16) std::memset(destination + 16, 0, 16);
    return true;
}

bool ReadScalarValue(ExecutionState* state, const DecodedInstruction* ins,
                     const GuestOperand& operand, uint8_t bits, uint64_t& value) {
    const uint64_t mask = bits == 64 ? UINT64_MAX : ((uint64_t{1} << bits) - 1);
    if (operand.kind == OperandKind::Register) {
        value = state->gpr[operand.reg] & mask;
        return true;
    }
    if (operand.kind == OperandKind::Xmm || operand.kind == OperandKind::Ymm) {
        std::memcpy(&value,
                    reinterpret_cast<const uint8_t*>(state->ymm) + operand.reg * 32,
                    bits / 8);
        value &= mask;
        return true;
    }
    if (operand.kind != OperandKind::Memory) return false;
    ::Layra::Core::Diagnostics::Mb3Canary::SetCurrentGuestPc(state->rip);
    const uint64_t address = CalculateEffectiveAddress(state, ins, operand, true);
    uint8_t bytes[8]{};
    if (!state->context->Memory().TryRead(address, bytes, bits / 8)) {
        state->memoryFault = true;
        state->faultAddress = address;
        state->faultBits = bits;
        state->faultWrite = false;
        return false;
    }
    value = 0;
    for (size_t i = 0; i < bits / 8; ++i) value |= static_cast<uint64_t>(bytes[i]) << (i * 8);
    return true;
}

bool WriteScalarValue(ExecutionState* state, const DecodedInstruction* ins,
                      const GuestOperand& operand, uint8_t bits, uint64_t value) {
    const uint64_t mask = bits == 64 ? UINT64_MAX : ((uint64_t{1} << bits) - 1);
    value &= mask;
    if (operand.kind == OperandKind::Register) {
        if (bits == 32) {
            state->gpr[operand.reg] = value;
        } else {
            state->gpr[operand.reg] =
                (state->gpr[operand.reg] & ~mask) | value;
        }
        return true;
    }
    if (operand.kind != OperandKind::Memory) return false;
    ::Layra::Core::Diagnostics::Mb3Canary::SetCurrentGuestPc(state->rip);
    const uint64_t address = CalculateEffectiveAddress(state, ins, operand, true);
    uint8_t bytes[8]{};
    for (size_t i = 0; i < bits / 8; ++i) bytes[i] = static_cast<uint8_t>(value >> (i * 8));
    if (!state->context->Memory().TryWrite(address, bytes, bits / 8)) {
        state->memoryFault = true;
        return false;
    }
    return true;
}

template <typename T>
T ClampSigned(int64_t value) {
    return static_cast<T>((std::max)(static_cast<int64_t>(std::numeric_limits<T>::min()),
        (std::min)(static_cast<int64_t>(std::numeric_limits<T>::max()), value)));
}

template <typename T>
T ClampUnsigned(int64_t value) {
    return static_cast<T>((std::max)(int64_t{0},
        (std::min)(static_cast<int64_t>(std::numeric_limits<T>::max()), value)));
}

int64_t SignedLane(const VectorBytes& bytes, size_t offset, uint8_t bits) {
    switch (bits) {
    case 8: return static_cast<int8_t>(bytes[offset]);
    case 16: return LoadLane<int16_t>(bytes, offset);
    case 32: return LoadLane<int32_t>(bytes, offset);
    default: return static_cast<int64_t>(LoadLane<int64_t>(bytes, offset));
    }
}

uint64_t UnsignedLane(const VectorBytes& bytes, size_t offset, uint8_t bits) {
    switch (bits) {
    case 8: return bytes[offset];
    case 16: return LoadLane<uint16_t>(bytes, offset);
    case 32: return LoadLane<uint32_t>(bytes, offset);
    default: return LoadLane<uint64_t>(bytes, offset);
    }
}

void StoreIntegerLane(VectorBytes& bytes, size_t offset, uint8_t bits, uint64_t value) {
    switch (bits) {
    case 8: bytes[offset] = static_cast<uint8_t>(value); break;
    case 16: StoreLane<uint16_t>(bytes, offset, static_cast<uint16_t>(value)); break;
    case 32: StoreLane<uint32_t>(bytes, offset, static_cast<uint32_t>(value)); break;
    default: StoreLane<uint64_t>(bytes, offset, value); break;
    }
}

struct StringCompareResult {
    uint32_t intRes2 = 0;
    size_t elements = 0;
    size_t valid1 = 0;
    size_t valid2 = 0;
    uint64_t flags = 0;
};

size_t StringElementCount(uint32_t imm) {
    return (imm & 1u) != 0 ? 8u : 16u;
}

// Shared compare core for VPCMPISTRM/VPCMPISTRI and VPCMPESTRI. valid1 and
// valid2 are the counts of leading valid elements in each source; elements at
// or beyond those counts are invalid. Aggregation, polarity, IntRes2 and
// arithmetic flags follow Intel SDM Section 4.1 for both length forms.
StringCompareResult CompareStringsWithValidity(
    const VectorBytes& a, const VectorBytes& b, uint32_t imm,
    size_t valid1, size_t valid2, uint64_t currentFlags) {
    const bool word = (imm & 1u) != 0;
    const bool signedElements = (imm & 2u) != 0;
    const unsigned aggregation = (imm >> 2) & 3u;
    const unsigned polarity = (imm >> 4) & 3u;
    const size_t elements = StringElementCount(imm);
    valid1 = (std::min)(valid1, elements);
    valid2 = (std::min)(valid2, elements);
    const uint32_t allBits = (uint32_t{1} << elements) - 1u;
    auto rawValue = [&](const VectorBytes& bytes, size_t index) -> uint32_t {
        if (!word) return bytes[index];
        return LoadLane<uint16_t>(bytes, index * 2);
    };
    // Intel SDM Table 4-7: invalid pairs are forced per aggregation.
    auto overrideResult = [&](bool validElem1, bool validElem2,
                              bool comparison) -> bool {
        if (validElem1 && validElem2) return comparison;
        if (aggregation == 2u) return !validElem1 && !validElem2;
        if (aggregation == 3u) return !validElem1;
        return false;
    };
    auto rangeCompare = [&](uint32_t value, uint32_t bound,
                            size_t boundIndex) -> bool {
        if (signedElements) {
            const int32_t v = word ? static_cast<int16_t>(value)
                                   : static_cast<int8_t>(value);
            const int32_t limit = word ? static_cast<int16_t>(bound)
                                       : static_cast<int8_t>(bound);
            return (boundIndex % 2u) == 0 ? v >= limit : v <= limit;
        }
        return (boundIndex % 2u) == 0 ? value >= bound : value <= bound;
    };
    uint32_t intRes1 = 0;
    switch (aggregation) {
    case 0u: // equal any
        for (size_t j = 0; j < elements; ++j) {
            for (size_t i = 0; i < elements; ++i) {
                if (overrideResult(i < valid1, j < valid2,
                        rawValue(a, i) == rawValue(b, j))) {
                    intRes1 |= uint32_t{1} << j;
                    break;
                }
            }
        }
        break;
    case 1u: // ranges: pairs of bounds from the first source
        for (size_t j = 0; j < elements; ++j) {
            for (size_t i = 0; i + 1 < elements; i += 2) {
                const bool lower = overrideResult(i < valid1, j < valid2,
                    rangeCompare(rawValue(b, j), rawValue(a, i), i));
                const bool upper = overrideResult(i + 1 < valid1, j < valid2,
                    rangeCompare(rawValue(b, j), rawValue(a, i + 1), i + 1));
                if (lower && upper) {
                    intRes1 |= uint32_t{1} << j;
                    break;
                }
            }
        }
        break;
    case 2u: // equal each
        for (size_t i = 0; i < elements; ++i) {
            if (overrideResult(i < valid1, i < valid2,
                    rawValue(a, i) == rawValue(b, i))) {
                intRes1 |= uint32_t{1} << i;
            }
        }
        break;
    case 3u: // equal ordered: needle starts at each second-source index
        for (size_t j = 0; j < elements; ++j) {
            bool match = true;
            for (size_t d = 0; d < elements - j; ++d) {
                if (!overrideResult(d < valid1, j + d < valid2,
                        rawValue(a, d) == rawValue(b, j + d))) {
                    match = false;
                    break;
                }
            }
            if (match) intRes1 |= uint32_t{1} << j;
        }
        break;
    default: break;
    }
    intRes1 &= allBits;
    uint32_t intRes2 = intRes1;
    if (polarity == 1u) {
        intRes2 = (~intRes1) & allBits;
    } else if (polarity == 3u) {
        const uint32_t valid2Mask = (uint32_t{1} << valid2) - 1u;
        intRes2 = (intRes1 ^ valid2Mask) & allBits;
    }
    // CF/ZF/SF/OF report comparison results; AF and PF are cleared.
    uint64_t flags = currentFlags & ~kArithmeticFlags;
    if (intRes2 != 0) flags |= kFlagCF;
    if (valid2 < elements) flags |= kFlagZF;
    if (valid1 < elements) flags |= kFlagSF;
    if ((intRes2 & 1u) != 0) flags |= kFlagOF;
    StringCompareResult result;
    result.intRes2 = intRes2;
    result.elements = elements;
    result.valid1 = valid1;
    result.valid2 = valid2;
    result.flags = flags;
    return result;
}

// Implicit form: each operand ends at its first null element (which is itself
// invalid).
StringCompareResult CompareImplicitLengthStrings(
    const VectorBytes& a, const VectorBytes& b, uint32_t imm, uint64_t currentFlags) {
    const bool word = (imm & 1u) != 0;
    const size_t elements = StringElementCount(imm);
    auto rawValue = [&](const VectorBytes& bytes, size_t index) -> uint32_t {
        if (!word) return bytes[index];
        return LoadLane<uint16_t>(bytes, index * 2);
    };
    auto firstNull = [&](const VectorBytes& bytes) -> size_t {
        for (size_t i = 0; i < elements; ++i) {
            if (rawValue(bytes, i) == 0) return i;
        }
        return elements;
    };
    return CompareStringsWithValidity(a, b, imm, firstNull(a), firstNull(b), currentFlags);
}

// Explicit form: EAX/EDX hold signed element counts. The absolute value
// saturates at the number of elements (16 bytes or 8 words); elements beyond
// that count are invalid.
size_t ExplicitStringLength(uint64_t lengthRegister, size_t elements) {
    const int32_t signedLength = static_cast<int32_t>(static_cast<uint32_t>(lengthRegister));
    const int64_t magnitude = signedLength < 0
        ? -static_cast<int64_t>(signedLength)
        : static_cast<int64_t>(signedLength);
    return static_cast<size_t>((std::min)(magnitude, static_cast<int64_t>(elements)));
}

StringCompareResult CompareExplicitLengthStrings(
    const VectorBytes& a, const VectorBytes& b, uint32_t imm,
    uint64_t length1Register, uint64_t length2Register, uint64_t currentFlags) {
    const size_t elements = StringElementCount(imm);
    const size_t valid1 = ExplicitStringLength(length1Register, elements);
    const size_t valid2 = ExplicitStringLength(length2Register, elements);
    return CompareStringsWithValidity(a, b, imm, valid1, valid2, currentFlags);
}

void StoreStringIndexResult(ExecutionState* state, uint32_t imm,
                            const StringCompareResult& compared) {
    // ECX is the index of the least significant set bit of IntRes2, or the
    // most significant set bit when imm8[6] is set. With no set bits, report
    // 16 as VPCMPISTRI does.
    uint32_t index = 16;
    if (compared.intRes2 != 0) {
        if ((imm & 0x40u) != 0) {
            for (size_t i = compared.elements; i-- > 0;) {
                if ((compared.intRes2 & (uint32_t{1} << i)) != 0) {
                    index = static_cast<uint32_t>(i);
                    break;
                }
            }
        } else {
            for (size_t i = 0; i < compared.elements; ++i) {
                if ((compared.intRes2 & (uint32_t{1} << i)) != 0) {
                    index = static_cast<uint32_t>(i);
                    break;
                }
            }
        }
    }
    state->gpr[1] = index; // ECX write zero-extends RCX.
}

bool ExecuteVectorMisc(ExecutionState* state, const DecodedInstruction* ins) {
    const GuestOperand& dst = ins->operands[0];
    const size_t vectorBytes = dst.kind == OperandKind::Ymm ? 32u : 16u;
    const uint8_t elementBits = ins->vectorElementBits ? ins->vectorElementBits : 32;
    const size_t elementBytes = elementBits / 8;
    const uint32_t imm = ins->operandCount
        ? static_cast<uint32_t>(ins->operands[ins->operandCount - 1].immediate & 0xFF)
        : 0;
    VectorBytes a{};
    VectorBytes b{};
    VectorBytes result{};
    auto readFirst = [&](int index) {
        return ReadVectorBytes(state, ins, ins->operands[index], vectorBytes, a);
    };
    auto readSecond = [&](int index, size_t bytes) {
        return ReadVectorBytes(state, ins, ins->operands[index], bytes, b);
    };
    auto readSource = [&](const GuestOperand& operand, size_t bytes, VectorBytes& out) {
        return ReadVectorBytes(state, ins, operand, bytes, out);
    };

    switch (ins->vectorMisc) {
    case VectorMiscOp::AddSub:
    case VectorMiscOp::HorizontalAdd:
    case VectorMiscOp::HorizontalSub:
    case VectorMiscOp::MoveSldup:
    case VectorMiscOp::MoveShdup: {
        const bool unary = ins->vectorMisc == VectorMiscOp::MoveSldup ||
                           ins->vectorMisc == VectorMiscOp::MoveShdup;
        if (unary) {
            if (!readSource(ins->operands[1], vectorBytes, b)) return false;
        } else if (ins->vex) {
            if (ins->operandCount < 3 || !readFirst(1) || !readSecond(2, vectorBytes)) return false;
        } else if (ins->operandCount < 2 || !readFirst(0) || !readSecond(1, vectorBytes)) {
            return false;
        }
        const size_t laneBytes = ins->vectorDouble ? 8u : 4u;
        for (size_t chunk = 0; chunk < vectorBytes; chunk += 16) {
            const size_t lanes = 16 / laneBytes;
            for (size_t i = 0; i < lanes; ++i) {
                const size_t offset = chunk + i * laneBytes;
                if (ins->vectorMisc == VectorMiscOp::MoveSldup) {
                    const size_t sourceOffset = chunk + (i & ~size_t{1}) * laneBytes;
                    std::memcpy(result.data() + offset, b.data() + sourceOffset, laneBytes);
                } else if (ins->vectorMisc == VectorMiscOp::MoveShdup) {
                    const size_t sourceOffset = chunk + ((i | 1) * laneBytes);
                    std::memcpy(result.data() + offset, b.data() + sourceOffset, laneBytes);
                } else if (ins->vectorMisc == VectorMiscOp::AddSub) {
                    const bool subtract = (i & 1) == 0;
                    if (laneBytes == 4) {
                        const float x = LoadLane<float>(a, offset);
                        const float y = LoadLane<float>(b, offset);
                        StoreLane<float>(result, offset, subtract ? x - y : x + y);
                    } else {
                        const double x = LoadLane<double>(a, offset);
                        const double y = LoadLane<double>(b, offset);
                        StoreLane<double>(result, offset, subtract ? x - y : x + y);
                    }
                }
            }
            if (ins->vectorMisc == VectorMiscOp::HorizontalAdd ||
                ins->vectorMisc == VectorMiscOp::HorizontalSub) {
                const bool add = ins->vectorMisc == VectorMiscOp::HorizontalAdd;
                if (laneBytes == 4) {
                    const float a0 = LoadLane<float>(a, chunk);
                    const float a1 = LoadLane<float>(a, chunk + 4);
                    const float a2 = LoadLane<float>(a, chunk + 8);
                    const float a3 = LoadLane<float>(a, chunk + 12);
                    const float b0 = LoadLane<float>(b, chunk);
                    const float b1 = LoadLane<float>(b, chunk + 4);
                    const float b2 = LoadLane<float>(b, chunk + 8);
                    const float b3 = LoadLane<float>(b, chunk + 12);
                    StoreLane<float>(result, chunk, add ? a0 + a1 : a0 - a1);
                    StoreLane<float>(result, chunk + 4, add ? a2 + a3 : a2 - a3);
                    StoreLane<float>(result, chunk + 8, add ? b0 + b1 : b0 - b1);
                    StoreLane<float>(result, chunk + 12, add ? b2 + b3 : b2 - b3);
                } else {
                    const double a0 = LoadLane<double>(a, chunk);
                    const double a1 = LoadLane<double>(a, chunk + 8);
                    const double b0 = LoadLane<double>(b, chunk);
                    const double b1 = LoadLane<double>(b, chunk + 8);
                    StoreLane<double>(result, chunk, add ? a0 + a1 : a0 - a1);
                    StoreLane<double>(result, chunk + 8, add ? b0 + b1 : b0 - b1);
                }
            }
        }
        break;
    }
    case VectorMiscOp::Shuf: {
        if (ins->vex) {
            if (ins->operandCount < 4 || !readFirst(1) || !readSecond(2, vectorBytes)) return false;
        } else if (ins->operandCount < 3 || !readFirst(0) || !readSecond(1, vectorBytes)) {
            return false;
        }
        for (size_t chunk = 0; chunk < vectorBytes; chunk += 16) {
            if (ins->vectorDouble) {
                for (size_t lane = 0; lane < 2; ++lane) {
                    const VectorBytes& source = lane == 0 ? a : b;
                    // VSHUFPD uses imm8[0:1] for the low 128-bit lane and
                    // imm8[2:3] for the high lane of a 256-bit destination.
                    const size_t selectorShift = (chunk / 16) * 2 + lane;
                    const size_t sourceOffset = chunk + ((imm >> selectorShift) & 1u) * 8;
                    std::memcpy(result.data() + chunk + lane * 8,
                        source.data() + sourceOffset, 8);
                }
            } else {
                for (size_t lane = 0; lane < 4; ++lane) {
                    const VectorBytes& source = lane < 2 ? a : b;
                    const size_t selector = (imm >> (lane * 2)) & 3u;
                    std::memcpy(result.data() + chunk + lane * 4,
                        source.data() + chunk + selector * 4, 4);
                }
            }
        }
        break;
    }
    case VectorMiscOp::Pabs:
        if (!readSource(ins->operands[1], vectorBytes, b)) return false;
        for (size_t i = 0; i + elementBytes <= vectorBytes; i += elementBytes) {
            const int64_t value = SignedLane(b, i, elementBits);
            StoreIntegerLane(result, i, elementBits,
                             value < 0 ? static_cast<uint64_t>(-value)
                                       : static_cast<uint64_t>(value));
        }
        break;
    case VectorMiscOp::Palignr:
        if (ins->vex) {
            if (ins->operandCount < 3 || !readFirst(1) || !readSecond(2, vectorBytes)) return false;
        } else if (ins->operandCount < 2 || !readFirst(0) || !readSecond(1, vectorBytes)) {
            return false;
        }
        for (size_t chunk = 0; chunk < vectorBytes; chunk += 16) {
            VectorBytes joined{};
            std::memcpy(joined.data(), b.data() + chunk, 16);
            std::memcpy(joined.data() + 16, a.data() + chunk, 16);
            for (size_t i = 0; i < 16; ++i) {
                const size_t source = i + imm;
                result[chunk + i] = source < 32 ? joined[source] : 0;
            }
        }
        break;
    case VectorMiscOp::PHorizontalAdd:
    case VectorMiscOp::PHorizontalSub:
        if (ins->vex) {
            if (ins->operandCount < 3 || !readFirst(1) || !readSecond(2, vectorBytes)) return false;
        } else if (ins->operandCount < 2 || !readFirst(0) || !readSecond(1, vectorBytes)) {
            return false;
        }
        for (size_t chunk = 0; chunk < vectorBytes; chunk += 16) {
            const size_t lanes = 16 / elementBytes;
            for (size_t i = 0; i < lanes / 2; ++i) {
                const int64_t x = SignedLane(b, chunk + i * 2 * elementBytes, elementBits);
                const int64_t y = SignedLane(b, chunk + (i * 2 + 1) * elementBytes, elementBits);
                const int64_t value = ins->vectorMisc == VectorMiscOp::PHorizontalAdd ? x + y : x - y;
                StoreIntegerLane(result, chunk + i * elementBytes, elementBits,
                                 static_cast<uint64_t>(value));
                const int64_t u = SignedLane(a, chunk + i * 2 * elementBytes, elementBits);
                const int64_t v = SignedLane(a, chunk + (i * 2 + 1) * elementBytes, elementBits);
                const int64_t upper = ins->vectorMisc == VectorMiscOp::PHorizontalAdd ? u + v : u - v;
                StoreIntegerLane(result, chunk + (lanes / 2 + i) * elementBytes,
                                 elementBits, static_cast<uint64_t>(upper));
            }
        }
        break;
    case VectorMiscOp::Pmaddubsw:
        if (ins->vex) {
            if (ins->operandCount < 3 || !readFirst(1) || !readSecond(2, vectorBytes)) return false;
        } else if (ins->operandCount < 2 || !readFirst(0) || !readSecond(1, vectorBytes)) {
            return false;
        }
        for (size_t i = 0; i + 1 < vectorBytes; i += 2) {
            const int64_t product = static_cast<int64_t>(a[i]) *
                                        static_cast<int8_t>(b[i]) +
                                    static_cast<int64_t>(a[i + 1]) *
                                        static_cast<int8_t>(b[i + 1]);
            StoreLane<int16_t>(result, i, ClampSigned<int16_t>(product));
        }
        break;
    case VectorMiscOp::Pmulhrsw:
        if (ins->vex) {
            if (ins->operandCount < 3 || !readFirst(1) || !readSecond(2, vectorBytes)) return false;
        } else if (ins->operandCount < 2 || !readFirst(0) || !readSecond(1, vectorBytes)) {
            return false;
        }
        for (size_t i = 0; i + 2 <= vectorBytes; i += 2) {
            const int32_t product = static_cast<int32_t>(LoadLane<int16_t>(a, i)) *
                                    static_cast<int32_t>(LoadLane<int16_t>(b, i));
            StoreLane<int16_t>(result, i, ClampSigned<int16_t>((product + 0x4000) >> 15));
        }
        break;
    case VectorMiscOp::Psign:
        if (ins->vex) {
            if (ins->operandCount < 3 || !readFirst(1) || !readSecond(2, vectorBytes)) return false;
        } else if (ins->operandCount < 2 || !readFirst(0) || !readSecond(1, vectorBytes)) {
            return false;
        }
        for (size_t i = 0; i + elementBytes <= vectorBytes; i += elementBytes) {
            const int64_t sign = SignedLane(b, i, elementBits);
            const int64_t value = sign < 0 ? -SignedLane(a, i, elementBits)
                                  : sign == 0 ? 0 : SignedLane(a, i, elementBits);
            StoreIntegerLane(result, i, elementBits, static_cast<uint64_t>(value));
        }
        break;
    case VectorMiscOp::PackSigned:
    case VectorMiscOp::PackUnsigned: {
        if (ins->vex) {
            if (ins->operandCount < 3 || !readFirst(1) || !readSecond(2, vectorBytes)) return false;
        } else if (ins->operandCount < 2 || !readFirst(0) || !readSecond(1, vectorBytes)) {
            return false;
        }
        const uint8_t outputBits = elementBits == 16 ? 8 : 16;
        for (size_t chunk = 0; chunk < vectorBytes; chunk += 16) {
            size_t outputOffset = chunk;
            for (const VectorBytes* source : {&a, &b}) {
                for (size_t i = 0; i + elementBytes <= 16; i += elementBytes) {
                    const int64_t value = SignedLane(*source, chunk + i, elementBits);
                    if (outputBits == 8) {
                        result[outputOffset++] = ins->vectorMisc == VectorMiscOp::PackSigned
                            ? static_cast<uint8_t>(ClampSigned<int8_t>(value))
                            : ClampUnsigned<uint8_t>(value);
                    } else {
                        const uint16_t packed = ins->vectorMisc == VectorMiscOp::PackSigned
                            ? static_cast<uint16_t>(ClampSigned<int16_t>(value))
                            : ClampUnsigned<uint16_t>(value);
                        StoreLane<uint16_t>(result, outputOffset, packed);
                        outputOffset += 2;
                    }
                }
            }
        }
        break;
    }
    case VectorMiscOp::PunpackLow:
    case VectorMiscOp::PunpackHigh:
        if (ins->vex) {
            if (ins->operandCount < 3 || !readFirst(1) || !readSecond(2, vectorBytes)) return false;
        } else if (ins->operandCount < 2 || !readFirst(0) || !readSecond(1, vectorBytes)) {
            return false;
        }
        for (size_t chunk = 0; chunk < vectorBytes; chunk += 16) {
            const size_t lanes = 16 / elementBytes;
            const size_t start = ins->vectorMisc == VectorMiscOp::PunpackHigh ? lanes / 2 : 0;
            for (size_t i = 0; i < lanes / 2; ++i) {
                const size_t target = chunk + i * 2 * elementBytes;
                std::memcpy(result.data() + target,
                            a.data() + chunk + (start + i) * elementBytes, elementBytes);
                std::memcpy(result.data() + target + elementBytes,
                            b.data() + chunk + (start + i) * elementBytes, elementBytes);
            }
        }
        break;
    case VectorMiscOp::PMin:
    case VectorMiscOp::PMax:
        if (ins->vex) {
            if (ins->operandCount < 3 || !readFirst(1) || !readSecond(2, vectorBytes)) return false;
        } else if (ins->operandCount < 2 || !readFirst(0) || !readSecond(1, vectorBytes)) {
            return false;
        }
        for (size_t i = 0; i + elementBytes <= vectorBytes; i += elementBytes) {
            uint64_t value = 0;
            if (ins->vectorUnsigned) {
                const uint64_t x = UnsignedLane(a, i, elementBits);
                const uint64_t y = UnsignedLane(b, i, elementBits);
                value = ins->vectorMisc == VectorMiscOp::PMin ? (std::min)(x, y)
                                                              : (std::max)(x, y);
            } else {
                const int64_t x = SignedLane(a, i, elementBits);
                const int64_t y = SignedLane(b, i, elementBits);
                value = static_cast<uint64_t>(ins->vectorMisc == VectorMiscOp::PMin
                    ? (std::min)(x, y) : (std::max)(x, y));
            }
            StoreIntegerLane(result, i, elementBits, value);
        }
        break;
    case VectorMiscOp::PmovSignExtend:
    case VectorMiscOp::PmovZeroExtend: {
        const uint8_t sourceBits = ins->vectorSourceBits;
        const size_t count = vectorBytes / elementBytes;
        const size_t sourceBytes = count * (sourceBits / 8);
        if (!readSource(ins->operands[1], sourceBytes, b)) return false;
        for (size_t i = 0; i < count; ++i) {
            const int64_t signedValue = SignedLane(b, i * (sourceBits / 8), sourceBits);
            const uint64_t value = ins->vectorMisc == VectorMiscOp::PmovSignExtend
                ? static_cast<uint64_t>(signedValue)
                : UnsignedLane(b, i * (sourceBits / 8), sourceBits);
            StoreIntegerLane(result, i * elementBytes, elementBits, value);
        }
        break;
    }
    case VectorMiscOp::Blend: {
        if (ins->vex) {
            if (ins->operandCount < 3 || !readFirst(1) || !readSecond(2, vectorBytes)) return false;
        } else if (ins->operandCount < 2 || !readFirst(0) || !readSecond(1, vectorBytes)) {
            return false;
        }
        for (size_t i = 0; i + elementBytes <= vectorBytes; i += elementBytes) {
            // VBLENDPS/VBLENDPD use imm8 bits 4..7 for the upper 128-bit
            // lane of a 256-bit destination; VPBLENDW applies imm8[7:0] to
            // both lanes.
            const size_t lane = elementBytes >= 4
                ? (i / elementBytes) & 7
                : (i / elementBytes) % (16 / elementBytes);
            const VectorBytes& chosen = ((imm >> lane) & 1u) ? b : a;
            std::memcpy(result.data() + i, chosen.data() + i, elementBytes);
        }
        break;
    }
    case VectorMiscOp::BlendVariable: {
        VectorBytes mask{};
        if (ins->vex) {
            if (ins->operandCount < 4 || !readFirst(1) || !readSecond(2, vectorBytes) ||
                !readSource(ins->operands[3], vectorBytes, mask)) return false;
        } else {
            if (ins->operandCount < 2 || !readFirst(0) || !readSecond(1, vectorBytes) ||
                !readSource(GuestOperand{OperandKind::Xmm, 0, 0, 1, 128}, vectorBytes, mask)) {
                return false;
            }
        }
        for (size_t i = 0; i + elementBytes <= vectorBytes; i += elementBytes) {
            const bool select = elementBits == 8
                ? (mask[i] & 0x80u) != 0
                : (UnsignedLane(mask, i, elementBits) & (uint64_t{1} << (elementBits - 1))) != 0;
            const VectorBytes& chosen = select ? b : a;
            std::memcpy(result.data() + i, chosen.data() + i, elementBytes);
        }
        break;
    }
    case VectorMiscOp::DotProduct: {
        const GuestOperand& first = ins->vex ? ins->operands[1] : ins->operands[0];
        const GuestOperand& second = ins->vex ? ins->operands[2] : ins->operands[1];
        if (!readSource(first, vectorBytes, a) || !readSource(second, vectorBytes, b)) return false;
        if (ins->vectorDouble) {
            double sum = 0.0;
            if (imm & 1u) sum += LoadLane<double>(a, 0) * LoadLane<double>(b, 0);
            if (imm & 2u) sum += LoadLane<double>(a, 8) * LoadLane<double>(b, 8);
            if (imm & 0x10u) StoreLane<double>(result, 0, sum);
            if (imm & 0x20u) StoreLane<double>(result, 8, sum);
        } else {
            float sum = 0.0f;
            for (size_t i = 0; i < 4; ++i) {
                if (imm & (1u << i)) sum += LoadLane<float>(a, i * 4) * LoadLane<float>(b, i * 4);
            }
            for (size_t i = 0; i < 4; ++i) {
                if (imm & (1u << (4 + i))) StoreLane<float>(result, i * 4, sum);
            }
        }
        break;
    }
    case VectorMiscOp::Insertps: {
        const GuestOperand& baseOperand = ins->vex ? ins->operands[1] : ins->operands[0];
        const GuestOperand& sourceOperand = ins->vex ? ins->operands[2] : ins->operands[1];
        if (!readSource(baseOperand, 16, a)) return false;
        uint32_t inserted = 0;
        if (sourceOperand.kind == OperandKind::Memory) {
            // The memory form reads exactly one dword. Its source-select field
            // (imm8[7:6]) is architecturally ignored; reading 16 bytes here
            // would turn a valid end-of-page operand into a false fault.
            ::Layra::Core::Diagnostics::Mb3Canary::SetCurrentGuestPc(state->rip);
            const uint64_t address = CalculateEffectiveAddress(state, ins, sourceOperand, true);
            uint8_t raw[sizeof(uint32_t)]{};
            if (!state->context->Memory().TryRead(address, raw, sizeof(raw))) {
                state->memoryFault = true;
                state->faultAddress = address;
                state->faultBits = 32;
                state->faultWrite = false;
                return false;
            }
            std::memcpy(&inserted, raw, sizeof(inserted));
        } else {
            if (!readSource(sourceOperand, 16, b)) return false;
            const size_t sourceLane = (imm >> 6) & 3u;
            std::memcpy(&inserted, b.data() + sourceLane * 4, sizeof(inserted));
        }
        // Validate both lane fields and apply the zero mask after the insert.
        // A zero-mask bit that covers the inserted lane clears it.
        result = a;
        const size_t destinationLane = (imm >> 4) & 3u;
        std::memcpy(result.data() + destinationLane * 4, &inserted, sizeof(inserted));
        for (size_t i = 0; i < 4; ++i) {
            if ((imm >> i) & 1u) std::memset(result.data() + i * 4, 0, 4);
        }
        break;
    }
    case VectorMiscOp::Extractps: {
        if (!readSource(ins->operands[1], 16, a)) return false;
        const uint64_t value = LoadLane<uint32_t>(a, (imm & 3u) * 4);
        return WriteScalarValue(state, ins, ins->operands[0], 32, value);
    }
    case VectorMiscOp::Pextr: {
        if (!readSource(ins->operands[1], 16, a)) return false;
        const uint8_t bits = ins->vectorSourceBits;
        const size_t lanes = 16 / (bits / 8);
        const uint64_t value = UnsignedLane(a, (imm % lanes) * (bits / 8), bits);
        return WriteScalarValue(state, ins, ins->operands[0], bits, value);
    }
    case VectorMiscOp::Pinsr: {
        const GuestOperand& baseOperand = ins->vex ? ins->operands[1] : ins->operands[0];
        const GuestOperand& sourceOperand = ins->vex ? ins->operands[2] : ins->operands[1];
        const uint8_t bits = ins->vectorSourceBits;
        uint64_t value = 0;
        if (!readSource(baseOperand, 16, a) ||
            !ReadScalarValue(state, ins, sourceOperand, bits, value)) return false;
        result = a;
        const size_t lanes = 16 / (bits / 8);
        StoreIntegerLane(result, (imm % lanes) * (bits / 8), bits, value);
        break;
    }
    case VectorMiscOp::Pcmpestri: {
        // VPCMPESTRI xmm1, xmm2/m128, imm8 has two source operands and explicit
        // signed EAX/EDX lengths. CompareExplicitLengthStrings supplies the
        // shared compare, validity, and flags core.
        if (ins->operandCount != 3 ||
            !readSource(ins->operands[0], 16, a) ||
            !readSource(ins->operands[1], 16, b)) return false;
        const StringCompareResult compared = CompareExplicitLengthStrings(
            a, b, imm, state->gpr[0], state->gpr[2], state->flags);
        state->flags = compared.flags;
        StoreStringIndexResult(state, imm, compared);
        return true;
    }
    case VectorMiscOp::Pcmpistrm:
    case VectorMiscOp::Pcmpistri: {
        // VPCMPISTRM/VPCMPISTRI xmm1, xmm2/m128, imm8 have two explicit
        // source operands. CompareImplicitLengthStrings supplies the shared
        // data type, aggregation, polarity, lengths, and flags.
        if (ins->operandCount != 3 ||
            !readSource(ins->operands[0], 16, a) ||
            !readSource(ins->operands[1], 16, b)) return false;
        const StringCompareResult compared =
            CompareImplicitLengthStrings(a, b, imm, state->flags);
        state->flags = compared.flags;
        if (ins->vectorMisc == VectorMiscOp::Pcmpistri) {
            StoreStringIndexResult(state, imm, compared);
            return true;
        }
        const bool word = (imm & 1u) != 0;
        const bool elementMask = (imm & 0x40u) != 0;
        const size_t laneBytes = word ? 2u : 1u;
        VectorBytes mask{};
        if (elementMask) {
            for (size_t i = 0; i < compared.elements; ++i) {
                if ((compared.intRes2 & (uint32_t{1} << i)) == 0) continue;
                for (size_t byte = 0; byte < laneBytes; ++byte) {
                    mask[i * laneBytes + byte] = 0xFF;
                }
            }
        } else {
            for (size_t i = 0; i < compared.elements; ++i) {
                if ((compared.intRes2 & (uint32_t{1} << i)) != 0) {
                    mask[i / 8] |= static_cast<uint8_t>(1u << (i % 8));
                }
            }
        }
        return WriteVectorBytes(state, 0, 16, mask, ins->vex);
    }
    case VectorMiscOp::Pcmpeqq:
    case VectorMiscOp::Pcmpgtq:
        if (ins->vex) {
            if (ins->operandCount < 3 || !readFirst(1) || !readSecond(2, vectorBytes)) return false;
        } else if (ins->operandCount < 2 || !readFirst(0) || !readSecond(1, vectorBytes)) {
            return false;
        }
        for (size_t i = 0; i < vectorBytes; i += 8) {
            const int64_t x = LoadLane<int64_t>(a, i);
            const int64_t y = LoadLane<int64_t>(b, i);
            const bool match = ins->vectorMisc == VectorMiscOp::Pcmpeqq ? x == y : x > y;
            StoreLane<uint64_t>(result, i, match ? UINT64_MAX : 0);
        }
        break;
    case VectorMiscOp::Vbroadcast: {
        const GuestOperand& source = ins->operands[1];
        uint64_t value = 0;
        if (!ReadScalarValue(state, ins, source, ins->vectorSourceBits, value)) return false;
        for (size_t i = 0; i < vectorBytes; i += ins->vectorSourceBits / 8) {
            StoreIntegerLane(result, i, ins->vectorSourceBits, value);
        }
        break;
    }
    case VectorMiscOp::Vbroadcast128:
        if (ins->operandCount < 2 || !readSecond(1, 16)) return false;
        std::memcpy(result.data(), b.data(), 16);
        std::memcpy(result.data() + 16, b.data(), 16);
        if (::Layra::Core::Diagnostics::Mb3Canary::Enabled())
            ::Layra::Core::Diagnostics::Mb3Canary::NoteVectorBroadcast128(b.data(), result.data());
        break;
    case VectorMiscOp::VpermD: {
        if (ins->operandCount < 3 || !readFirst(1) || !readSecond(2, vectorBytes)) return false;
        const size_t lanes = vectorBytes / 4;
        for (size_t i = 0; i < lanes; ++i) {
            const uint32_t index = LoadLane<uint32_t>(a, i * 4) & (lanes - 1);
            StoreLane<uint32_t>(result, i * 4, LoadLane<uint32_t>(b, index * 4));
        }
        break;
    }
    case VectorMiscOp::VpermQ: {
        // VPERMQ has one 256-bit source and an imm8 selector. Each output
        // qword uses its own two-bit field, (imm >> (2*i)) & 3; the immediate
        // is not a second vector source. Bits above the lane count are
        // architecturally ignored, so mask the selector to the lane count.
        if (ins->operandCount < 3 || !readFirst(1)) return false;
        const size_t lanes = vectorBytes / 8;
        for (size_t i = 0; i < lanes; ++i) {
            const size_t index = ((imm >> (i * 2)) & 3u) % lanes;
            StoreLane<uint64_t>(result, i * 8, LoadLane<uint64_t>(a, index * 8));
        }
        break;
    }
    case VectorMiscOp::VpermPs: {
        if (ins->operandCount < 3 || !readFirst(1) || !readSecond(2, vectorBytes)) return false;
        const size_t lanes = vectorBytes / 4;
        for (size_t i = 0; i < lanes; ++i) {
            const uint32_t index = LoadLane<uint32_t>(a, i * 4) & (lanes - 1);
            std::memcpy(result.data() + i * 4, b.data() + index * 4, 4);
        }
        break;
    }
    case VectorMiscOp::Vpermil: {
        if (ins->operandCount < 2 || !readFirst(1)) return false;
        const size_t laneBytes = elementBits / 8;
        const size_t lanesPerChunk = 16 / laneBytes;
        const bool variable = ins->operandCount >= 3 &&
            ins->operands[2].kind != OperandKind::Immediate;
        VectorBytes control{};
        if (variable && !readSecond(2, vectorBytes)) return false;
        for (size_t chunk = 0; chunk < vectorBytes; chunk += 16) {
            for (size_t i = 0; i < lanesPerChunk; ++i) {
                const uint32_t selector = variable
                    ? (elementBits == 32 ? LoadLane<uint32_t>(b, chunk + i * 4) & 3u
                                         : LoadLane<uint64_t>(b, chunk + i * 8) & 1u)
                    : ((imm >> (i * (elementBits == 32 ? 2 : 1))) &
                       (elementBits == 32 ? 3u : 1u));
                const size_t sourceIndex = selector % lanesPerChunk;
                std::memcpy(result.data() + chunk + i * laneBytes,
                            a.data() + chunk + sourceIndex * laneBytes, laneBytes);
            }
        }
        break;
    }
    case VectorMiscOp::VshiftVariable: {
        if (ins->operandCount < 3 || !readFirst(1) || !readSecond(2, vectorBytes)) return false;
        if (ins->vectorElementBits == 64) {
            for (size_t i = 0; i + 8 <= vectorBytes; i += 8) {
                const uint64_t shift = LoadLane<uint64_t>(a, i) & 63u;
                const uint64_t value = LoadLane<uint64_t>(b, i);
                uint64_t shifted = 0;
                if (ins->vectorShiftKind == 0) shifted = value << shift;
                else if (ins->vectorShiftKind == 1) shifted = value >> shift;
                else shifted = static_cast<uint64_t>(
                    static_cast<int64_t>(value) >> shift);
                StoreLane<uint64_t>(result, i, shifted);
            }
            break;
        }
        for (size_t i = 0; i + 4 <= vectorBytes; i += 4) {
            const uint32_t shift = LoadLane<uint32_t>(a, i) & 31u;
            const uint32_t value = LoadLane<uint32_t>(b, i);
            uint32_t shifted = 0;
            if (ins->vectorShiftKind == 0) shifted = value << shift;
            else if (ins->vectorShiftKind == 1) shifted = value >> shift;
            else shifted = static_cast<uint32_t>(static_cast<int32_t>(value) >> shift);
            StoreLane<uint32_t>(result, i, shifted);
        }
        break;
    }
    case VectorMiscOp::Vpblendd:
        if (ins->operandCount < 3 || !readFirst(1) || !readSecond(2, vectorBytes)) return false;
        for (size_t i = 0; i < vectorBytes; i += 4) {
            const size_t lane = i / 4;
            std::memcpy(result.data() + i, ((imm >> (lane & 7u)) & 1u) ? b.data() + i
                                                                       : a.data() + i, 4);
        }
        break;
    case VectorMiscOp::Vpblendw:
        if (ins->operandCount < 3 || !readFirst(1) || !readSecond(2, vectorBytes)) return false;
        for (size_t i = 0; i < vectorBytes; i += 2) {
            const size_t lane = i / 2;
            std::memcpy(result.data() + i, ((imm >> (lane & 7u)) & 1u) ? b.data() + i
                                                                       : a.data() + i, 2);
        }
        break;
    case VectorMiscOp::Vcmpss: {
        auto evaluate = [&](auto lhs, auto rhs) {
            const bool unordered = lhs != lhs || rhs != rhs;
            switch (imm & 0x1Fu) {
            case 0: case 8: case 16: case 24: return lhs == rhs;
            case 1: case 17: return lhs < rhs;
            case 2: case 18: return lhs <= rhs;
            case 3: case 19: return unordered;
            case 4: case 12: case 20: case 28: return !(lhs == rhs);
            case 5: case 21: return !(lhs < rhs);
            case 6: case 22: return !(lhs <= rhs);
            case 7: case 23: return !unordered;
            case 9: case 25: return !(lhs >= rhs);
            case 10: case 26: return !(lhs > rhs);
            case 11: case 27: return false;
            case 13: case 29: return lhs >= rhs;
            case 14: case 30: return lhs > rhs;
            case 15: case 31: return true;
            default: return false;
            }
        };
        if (ins->operandCount < 4 || !readFirst(1)) return false;
        if (ins->vectorScalar) {
            result = a;
            if (ins->vectorDouble) {
                if (!readSecond(2, 8)) return false;
                const bool match = evaluate(LoadLane<double>(a, 0), LoadLane<double>(b, 0));
                StoreLane<uint64_t>(result, 0, match ? UINT64_MAX : 0);
            } else {
                if (!readSecond(2, 4)) return false;
                const bool match = evaluate(LoadLane<float>(a, 0), LoadLane<float>(b, 0));
                StoreLane<uint32_t>(result, 0, match ? 0xFFFFFFFFu : 0u);
            }
            break;
        }
        if (!readSecond(2, vectorBytes)) return false;
        result = {};
        for (size_t i = 0; i + elementBytes <= vectorBytes; i += elementBytes) {
            const bool match = elementBytes == 8
                ? evaluate(LoadLane<double>(a, i), LoadLane<double>(b, i))
                : evaluate(LoadLane<float>(a, i), LoadLane<float>(b, i));
            if (elementBytes == 8) StoreLane<uint64_t>(result, i, match ? UINT64_MAX : 0);
            else StoreLane<uint32_t>(result, i, match ? 0xFFFFFFFFu : 0u);
        }
        break;
    }
    case VectorMiscOp::VinsertI128:
        if (ins->operandCount < 4 || !readFirst(1) || !readSecond(2, 16)) return false;
        result = a;
        std::memcpy(result.data() + ((imm & 1u) ? 16 : 0), b.data(), 16);
        break;
    case VectorMiscOp::VextractI128:
        if (!readSource(ins->operands[1], 32, a)) return false;
        std::memcpy(result.data(), a.data() + ((imm & 1u) ? 16 : 0), 16);
        if (ins->operands[0].kind == OperandKind::Xmm) {
            return WriteVectorBytes(state, ins->operands[0].reg, 16, result, true);
        }
        if (ins->operands[0].kind == OperandKind::Memory) {
            ::Layra::Core::Diagnostics::Mb3Canary::SetCurrentGuestPc(state->rip);
            const uint64_t address = CalculateEffectiveAddress(
                state, ins, ins->operands[0], true);
            if (!state->context->Memory().TryWrite(address, result.data(), 16)) {
                state->memoryFault = true;
                return false;
            }
            return true;
        }
        return false;
    case VectorMiscOp::Vperm2I128: {
        // VPERM2I128 and VPERM2F128 share the same 128-bit lane selection.
        if (ins->operandCount < 4 || !readFirst(1) || !readSecond(2, 32)) return false;
        const bool zeroLow = (imm & 0x08u) != 0;
        const bool zeroHigh = (imm & 0x80u) != 0;
        const uint32_t lowSelector = imm & 0x03u;
        const uint32_t highSelector = (imm >> 4) & 0x03u;
        auto sourceLane = [&](uint32_t selector) -> const uint8_t* {
            if (selector == 0) return a.data();
            if (selector == 1) return a.data() + 16;
            if (selector == 2) return b.data();
            return b.data() + 16;
        };
        if (!zeroLow) std::memcpy(result.data(), sourceLane(lowSelector), 16);
        if (!zeroHigh) std::memcpy(result.data() + 16, sourceLane(highSelector), 16);
        break;
    }
    case VectorMiscOp::Pmovmskb: {
        // PMOVMSKB/VPMOVMSKB collect the high bit of each source byte into a
        // 32-bit GPR mask. The 32-bit write zero-extends into the full GPR.
        const GuestOperand& source = ins->operands[1];
        const size_t bytes = source.kind == OperandKind::Ymm ? 32u : 16u;
        VectorBytes value{};
        if (!readSource(source, bytes, value)) return false;
        uint64_t mask = 0;
        for (size_t i = 0; i < bytes; ++i) {
            if ((value[i] & 0x80u) != 0) mask |= uint64_t{1} << i;
        }
        return WriteScalarValue(state, ins, ins->operands[0], 32, mask);
    }
    case VectorMiscOp::Movmskpd: {
        // MOVMSKPD/VMOVMSKPD collect the sign bit of each 64-bit lane into
        // bits 0..1 (XMM) or 0..3 (YMM). The 32-bit GPR write zero-extends.
        const GuestOperand& source = ins->operands[1];
        const size_t bytes = source.kind == OperandKind::Ymm ? 32u : 16u;
        VectorBytes value{};
        if (!readSource(source, bytes, value)) return false;
        uint64_t mask = 0;
        for (size_t lane = 0; lane < bytes / 8; ++lane) {
            if ((value[lane * 8 + 7] & 0x80u) != 0) mask |= uint64_t{1} << lane;
        }
        return WriteScalarValue(state, ins, ins->operands[0], 32, mask);
    }
    case VectorMiscOp::Movmskps: {
        // MOVMSKPS/VMOVMSKPS collect the sign bit of each 32-bit lane into
        // bits 0..3 (XMM) or 0..7 (YMM). The 32-bit GPR write zero-extends.
        const GuestOperand& source = ins->operands[1];
        const size_t bytes = source.kind == OperandKind::Ymm ? 32u : 16u;
        VectorBytes value{};
        if (!readSource(source, bytes, value)) return false;
        uint64_t mask = 0;
        for (size_t lane = 0; lane < bytes / 4; ++lane) {
            if ((value[lane * 4 + 3] & 0x80u) != 0) mask |= uint64_t{1} << lane;
        }
        return WriteScalarValue(state, ins, ins->operands[0], 32, mask);
    }
    case VectorMiscOp::None:
        return false;
    }

    if (dst.kind == OperandKind::Xmm || dst.kind == OperandKind::Ymm) {
        return WriteVectorBytes(state, dst.reg, vectorBytes, result, ins->vex);
    }
    return false;
}
