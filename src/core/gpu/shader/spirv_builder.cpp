// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "spirv_builder.h"

#include <cstring>

namespace Layra::Core::Gpu {
namespace {

constexpr uint16_t OpName = 5;
constexpr uint16_t OpMemoryModel = 14;
constexpr uint16_t OpEntryPoint = 15;
constexpr uint16_t OpExecutionMode = 16;
constexpr uint16_t OpCapability = 17;
constexpr uint16_t OpTypeVoid = 19;
constexpr uint16_t OpTypeBool = 20;
constexpr uint16_t OpTypeInt = 21;
constexpr uint16_t OpTypeFloat = 22;
constexpr uint16_t OpTypeVector = 23;
constexpr uint16_t OpTypeImage = 25;
constexpr uint16_t OpTypeSampledImage = 27;
constexpr uint16_t OpTypeArray = 28;
constexpr uint16_t OpTypeRuntimeArray = 29;
constexpr uint16_t OpTypeStruct = 30;
constexpr uint16_t OpTypePointer = 32;
constexpr uint16_t OpTypeFunction = 33;
constexpr uint16_t OpConstantTrue = 41;
constexpr uint16_t OpConstantFalse = 42;
constexpr uint16_t OpConstant = 43;
constexpr uint16_t OpFunction = 54;
constexpr uint16_t OpFunctionEnd = 56;
constexpr uint16_t OpVariable = 59;
constexpr uint16_t OpLoad = 61;
constexpr uint16_t OpStore = 62;
constexpr uint16_t OpDecorate = 71;
constexpr uint16_t OpMemberDecorate = 72;
constexpr uint16_t OpCompositeConstruct = 80;
constexpr uint16_t OpCompositeExtract = 81;
constexpr uint16_t OpImageSampleImplicitLod = 87;
constexpr uint16_t OpConvertUToF = 112;
constexpr uint16_t OpBitcast = 124;
constexpr uint16_t OpFAdd = 129;
constexpr uint16_t OpFSub = 130;
constexpr uint16_t OpFMul = 133;
constexpr uint16_t OpFDiv = 136;
constexpr uint16_t OpFMin = 184;
constexpr uint16_t OpFMax = 185;
constexpr uint16_t OpSelect = 169;
constexpr uint16_t OpAccessChain = 65;
constexpr uint16_t OpIEqual = 170;
constexpr uint16_t OpLabel = 248;
constexpr uint16_t OpReturn = 253;

constexpr uint32_t CapabilityShader = 1;
constexpr uint32_t AddressModelLogical = 0;
constexpr uint32_t MemoryModelGLSL450 = 1;

constexpr uint32_t MagicNumber = 0x07230203u;
constexpr uint32_t Version10 = 0x00010000u;

} // namespace

SpirvBuilder::SpirvBuilder() {
    Emit(Section::Capability, OpCapability, {CapabilityShader});
    Emit(Section::MemoryModel, OpMemoryModel, {AddressModelLogical, MemoryModelGLSL450});
}

uint32_t SpirvBuilder::Id() { return nextId_++; }

uint32_t SpirvBuilder::CachedType(uint16_t opcode,
                                  const std::vector<uint32_t>& parameters) {
    std::vector<uint32_t> key;
    key.reserve(parameters.size() + 1);
    key.push_back(opcode);
    key.insert(key.end(), parameters.begin(), parameters.end());
    const auto existing = typeCache_.find(key);
    if (existing != typeCache_.end()) return existing->second;
    const uint32_t id = Id();
    std::vector<uint32_t> operands{id};
    operands.insert(operands.end(), parameters.begin(), parameters.end());
    Emit(Section::TypeConstant, opcode, operands);
    typeCache_.emplace(std::move(key), id);
    return id;
}

uint32_t SpirvBuilder::TypeVoid() { return CachedType(OpTypeVoid, {}); }

uint32_t SpirvBuilder::TypeBool() { return CachedType(OpTypeBool, {}); }

uint32_t SpirvBuilder::TypeInt(uint32_t width, bool signedness) {
    return CachedType(OpTypeInt, {width, signedness ? 1u : 0u});
}

uint32_t SpirvBuilder::TypeFloat(uint32_t width) {
    return CachedType(OpTypeFloat, {width});
}

uint32_t SpirvBuilder::TypeVector(uint32_t componentType, uint32_t count) {
    return CachedType(OpTypeVector, {componentType, count});
}

uint32_t SpirvBuilder::TypeRuntimeArray(uint32_t elementType) {
    return CachedType(OpTypeRuntimeArray, {elementType});
}

uint32_t SpirvBuilder::TypeArray(uint32_t elementType, uint32_t length) {
    const uint32_t uintType = TypeInt(32, false);
    const uint32_t lengthId = ConstantUInt(uintType, length);
    return CachedType(OpTypeArray, {elementType, lengthId});
}

uint32_t SpirvBuilder::TypePointer(uint32_t storageClass, uint32_t pointee) {
    return CachedType(OpTypePointer, {storageClass, pointee});
}

uint32_t SpirvBuilder::TypeFunction(uint32_t returnType,
                                    const std::vector<uint32_t>& parameters) {
    std::vector<uint32_t> operands{returnType};
    operands.insert(operands.end(), parameters.begin(), parameters.end());
    return CachedType(OpTypeFunction, operands);
}

uint32_t SpirvBuilder::TypeStruct(const std::vector<uint32_t>& members) {
    return CachedType(OpTypeStruct, members);
}

uint32_t SpirvBuilder::TypeImage(uint32_t sampledType, uint32_t dimension,
                                 uint32_t depth, uint32_t arrayed,
                                 uint32_t multisampled, uint32_t sampled,
                                 uint32_t format) {
    return CachedType(OpTypeImage, {sampledType, dimension, depth, arrayed,
                                    multisampled, sampled, format});
}

uint32_t SpirvBuilder::TypeSampledImage(uint32_t imageType) {
    return CachedType(OpTypeSampledImage, {imageType});
}

uint32_t SpirvBuilder::ConstantUInt(uint32_t type, uint32_t value) {
    const uint32_t id = Id();
    Emit(Section::TypeConstant, OpConstant, {type, id, value});
    return id;
}

uint32_t SpirvBuilder::ConstantFloat(uint32_t type, float value) {
    uint32_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value));
    std::memcpy(&bits, &value, sizeof(bits));
    return ConstantUInt(type, bits);
}

uint32_t SpirvBuilder::ConstantTrue(uint32_t boolType) {
    const uint32_t id = Id();
    Emit(Section::TypeConstant, OpConstantTrue, {boolType, id});
    return id;
}

uint32_t SpirvBuilder::ConstantFalse(uint32_t boolType) {
    const uint32_t id = Id();
    Emit(Section::TypeConstant, OpConstantFalse, {boolType, id});
    return id;
}

uint32_t SpirvBuilder::Variable(uint32_t pointerType, uint32_t storageClass) {
    const uint32_t id = Id();
    Emit(Section::Global, OpVariable, {pointerType, id, storageClass});
    return id;
}

void SpirvBuilder::Name(uint32_t id, const std::string& name) {
    EmitString(Section::Debug, OpName, {id}, name);
}

void SpirvBuilder::Decorate(uint32_t id, uint32_t decoration, uint32_t value) {
    Emit(Section::Annotation, OpDecorate, {id, decoration, value});
}

void SpirvBuilder::DecorateNoValue(uint32_t id, uint32_t decoration) {
    Emit(Section::Annotation, OpDecorate, {id, decoration});
}

void SpirvBuilder::MemberDecorate(uint32_t structType, uint32_t member,
                                  uint32_t decoration, uint32_t value) {
    Emit(Section::Annotation, OpMemberDecorate,
         {structType, member, decoration, value});
}

void SpirvBuilder::EntryPoint(uint32_t executionModel, uint32_t entryId,
                              const std::string& name,
                              const std::vector<uint32_t>& interfaces) {
    EmitString(Section::EntryPoint, OpEntryPoint, {executionModel, entryId},
               name, interfaces);
}

void SpirvBuilder::ExecutionModeLocalSize(uint32_t entryId, uint32_t x,
                                          uint32_t y, uint32_t z) {
    Emit(Section::ExecutionMode, OpExecutionMode,
         {entryId, 17u, x, y, z});
}

void SpirvBuilder::ExecutionMode(uint32_t entryId, uint32_t mode) {
    Emit(Section::ExecutionMode, OpExecutionMode, {entryId, mode});
}

uint32_t SpirvBuilder::Function(uint32_t returnType, uint32_t functionType) {
    const uint32_t id = Id();
    Emit(Section::Function, OpFunction, {returnType, id, 0u, functionType});
    return id;
}

uint32_t SpirvBuilder::Label() {
    const uint32_t id = Id();
    Emit(Section::Function, OpLabel, {id});
    return id;
}

void SpirvBuilder::Return() { Emit(Section::Function, OpReturn, {}); }

void SpirvBuilder::FunctionEnd() { Emit(Section::Function, OpFunctionEnd, {}); }

uint32_t SpirvBuilder::Load(uint32_t resultType, uint32_t pointer) {
    const uint32_t id = Id();
    Emit(Section::Function, OpLoad, {resultType, id, pointer});
    return id;
}

void SpirvBuilder::Store(uint32_t pointer, uint32_t value) {
    Emit(Section::Function, OpStore, {pointer, value});
}

uint32_t SpirvBuilder::AccessChain(uint32_t resultPointerType, uint32_t base,
                                   const std::vector<uint32_t>& indices) {
    const uint32_t id = Id();
    std::vector<uint32_t> operands{resultPointerType, id, base};
    operands.insert(operands.end(), indices.begin(), indices.end());
    Emit(Section::Function, OpAccessChain, operands);
    return id;
}

uint32_t SpirvBuilder::CompositeConstruct(uint32_t resultType,
                                          const std::vector<uint32_t>& components) {
    const uint32_t id = Id();
    std::vector<uint32_t> operands{resultType, id};
    operands.insert(operands.end(), components.begin(), components.end());
    Emit(Section::Function, OpCompositeConstruct, operands);
    return id;
}

uint32_t SpirvBuilder::CompositeExtract(uint32_t resultType, uint32_t composite,
                                        uint32_t index) {
    const uint32_t id = Id();
    Emit(Section::Function, OpCompositeExtract, {resultType, id, composite, index});
    return id;
}

uint32_t SpirvBuilder::Select(uint32_t resultType, uint32_t condition,
                              uint32_t trueValue, uint32_t falseValue) {
    const uint32_t id = Id();
    Emit(Section::Function, OpSelect,
         {resultType, id, condition, trueValue, falseValue});
    return id;
}

uint32_t SpirvBuilder::IEqual(uint32_t boolType, uint32_t left, uint32_t right) {
    const uint32_t id = Id();
    Emit(Section::Function, OpIEqual, {boolType, id, left, right});
    return id;
}

uint32_t SpirvBuilder::FAdd(uint32_t floatType, uint32_t left, uint32_t right) {
    const uint32_t id = Id();
    Emit(Section::Function, OpFAdd, {floatType, id, left, right});
    return id;
}

uint32_t SpirvBuilder::FMul(uint32_t floatType, uint32_t left, uint32_t right) {
    const uint32_t id = Id();
    Emit(Section::Function, OpFMul, {floatType, id, left, right});
    return id;
}

uint32_t SpirvBuilder::FSub(uint32_t floatType, uint32_t left, uint32_t right) {
    const uint32_t id = Id();
    Emit(Section::Function, OpFSub, {floatType, id, left, right});
    return id;
}

uint32_t SpirvBuilder::FDiv(uint32_t floatType, uint32_t left, uint32_t right) {
    const uint32_t id = Id();
    Emit(Section::Function, OpFDiv, {floatType, id, left, right});
    return id;
}

uint32_t SpirvBuilder::FMin(uint32_t floatType, uint32_t left, uint32_t right) {
    const uint32_t id = Id();
    Emit(Section::Function, OpFMin, {floatType, id, left, right});
    return id;
}

uint32_t SpirvBuilder::FMax(uint32_t floatType, uint32_t left, uint32_t right) {
    const uint32_t id = Id();
    Emit(Section::Function, OpFMax, {floatType, id, left, right});
    return id;
}

uint32_t SpirvBuilder::ConvertUToF(uint32_t floatType, uint32_t value) {
    const uint32_t id = Id();
    Emit(Section::Function, OpConvertUToF, {floatType, id, value});
    return id;
}

uint32_t SpirvBuilder::Bitcast(uint32_t resultType, uint32_t value) {
    const uint32_t id = Id();
    Emit(Section::Function, OpBitcast, {resultType, id, value});
    return id;
}

uint32_t SpirvBuilder::ImageSampleImplicitLod(uint32_t resultType,
                                              uint32_t sampledImage,
                                              uint32_t coordinate) {
    const uint32_t id = Id();
    Emit(Section::Function, OpImageSampleImplicitLod,
         {resultType, id, sampledImage, coordinate});
    return id;
}

void SpirvBuilder::Emit(Section section, uint16_t opcode,
                        const std::vector<uint32_t>& operands) {
    auto& code = sections_[static_cast<size_t>(section)];
    code.push_back((static_cast<uint32_t>(operands.size() + 1) << 16) | opcode);
    code.insert(code.end(), operands.begin(), operands.end());
}

std::vector<uint32_t> SpirvBuilder::EncodeString(const std::string& value) {
    std::vector<uint32_t> words;
    uint32_t word = 0;
    uint32_t shift = 0;
    for (unsigned char byte : value) {
        word |= static_cast<uint32_t>(byte) << shift;
        shift += 8;
        if (shift == 32) {
            words.push_back(word);
            word = 0;
            shift = 0;
        }
    }
    // The trailing NUL is part of the SPIR-V literal string.
    words.push_back(word);
    return words;
}

void SpirvBuilder::EmitString(Section section, uint16_t opcode,
                              const std::vector<uint32_t>& prefix,
                              const std::string& value,
                              const std::vector<uint32_t>& suffix) {
    std::vector<uint32_t> operands = prefix;
    const auto words = EncodeString(value);
    operands.insert(operands.end(), words.begin(), words.end());
    operands.insert(operands.end(), suffix.begin(), suffix.end());
    Emit(section, opcode, operands);
}

std::vector<uint32_t> SpirvBuilder::Finish() {
    std::vector<uint32_t> module;
    module.push_back(MagicNumber);
    module.push_back(Version10);
    module.push_back(0); // generator: LayraPS5 shader translator
    module.push_back(nextId_);
    module.push_back(0); // schema
    for (const auto& section : sections_) {
        module.insert(module.end(), section.begin(), section.end());
    }
    return module;
}

} // namespace Layra::Core::Gpu
