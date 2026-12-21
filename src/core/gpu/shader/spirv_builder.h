// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace Layra::Core::Gpu {

/// Direct SPIR-V 1.0 binary builder. Instructions are collected by logical
/// section and concatenated in the order required by the SPIR-V specification.
/// No external compiler is involved and no precompiled shader blobs are
/// embedded.
class SpirvBuilder {
public:
    SpirvBuilder();
    ~SpirvBuilder() = default;
    SpirvBuilder(const SpirvBuilder&) = delete;
    SpirvBuilder& operator=(const SpirvBuilder&) = delete;

    uint32_t Id();
    uint32_t Bound() const { return nextId_; }

    uint32_t TypeVoid();
    uint32_t TypeBool();
    uint32_t TypeInt(uint32_t width, bool signedness);
    uint32_t TypeFloat(uint32_t width);
    uint32_t TypeVector(uint32_t componentType, uint32_t count);
    uint32_t TypeRuntimeArray(uint32_t elementType);
    uint32_t TypeArray(uint32_t elementType, uint32_t length);
    uint32_t TypePointer(uint32_t storageClass, uint32_t pointee);
    uint32_t TypeFunction(uint32_t returnType, const std::vector<uint32_t>& parameters);
    uint32_t TypeStruct(const std::vector<uint32_t>& members);
    uint32_t TypeImage(uint32_t sampledType, uint32_t dimension, uint32_t depth,
                       uint32_t arrayed, uint32_t multisampled, uint32_t sampled,
                       uint32_t format);
    uint32_t TypeSampledImage(uint32_t imageType);

    uint32_t ConstantUInt(uint32_t type, uint32_t value);
    uint32_t ConstantFloat(uint32_t type, float value);
    uint32_t ConstantTrue(uint32_t boolType);
    uint32_t ConstantFalse(uint32_t boolType);

    uint32_t Variable(uint32_t pointerType, uint32_t storageClass);
    void Name(uint32_t id, const std::string& name);
    void Decorate(uint32_t id, uint32_t decoration, uint32_t value);
    void DecorateNoValue(uint32_t id, uint32_t decoration);
    void MemberDecorate(uint32_t structType, uint32_t member,
                        uint32_t decoration, uint32_t value);
    void EntryPoint(uint32_t executionModel, uint32_t entryId,
                    const std::string& name, const std::vector<uint32_t>& interfaces);
    void ExecutionMode(uint32_t entryId, uint32_t mode);
    void ExecutionModeLocalSize(uint32_t entryId, uint32_t x, uint32_t y,
                                uint32_t z);

    uint32_t Function(uint32_t returnType, uint32_t functionType);
    uint32_t Label();
    void Return();
    void FunctionEnd();
    uint32_t Load(uint32_t resultType, uint32_t pointer);
    void Store(uint32_t pointer, uint32_t value);
    uint32_t AccessChain(uint32_t resultPointerType, uint32_t base,
                         const std::vector<uint32_t>& indices);
    uint32_t CompositeConstruct(uint32_t resultType, const std::vector<uint32_t>& components);
    uint32_t CompositeExtract(uint32_t resultType, uint32_t composite, uint32_t index);
    uint32_t Select(uint32_t resultType, uint32_t condition, uint32_t trueValue, uint32_t falseValue);
    uint32_t IEqual(uint32_t boolType, uint32_t left, uint32_t right);
    uint32_t FAdd(uint32_t floatType, uint32_t left, uint32_t right);
    uint32_t FMul(uint32_t floatType, uint32_t left, uint32_t right);
    uint32_t FSub(uint32_t floatType, uint32_t left, uint32_t right);
    uint32_t FDiv(uint32_t floatType, uint32_t left, uint32_t right);
    uint32_t FMin(uint32_t floatType, uint32_t left, uint32_t right);
    uint32_t FMax(uint32_t floatType, uint32_t left, uint32_t right);
    uint32_t ConvertUToF(uint32_t floatType, uint32_t value);
    uint32_t Bitcast(uint32_t resultType, uint32_t value);
    uint32_t ImageSampleImplicitLod(uint32_t resultType, uint32_t sampledImage,
                                    uint32_t coordinate);

    std::vector<uint32_t> Finish();

private:
    enum class Section : size_t {
        Capability = 0,
        Extension,
        ExtInstImport,
        MemoryModel,
        EntryPoint,
        ExecutionMode,
        Debug,
        Annotation,
        TypeConstant,
        Global,
        Function,
        Count,
    };

    uint32_t CachedType(uint16_t opcode, const std::vector<uint32_t>& operands);
    void Emit(Section section, uint16_t opcode, const std::vector<uint32_t>& operands);
    void EmitString(Section section, uint16_t opcode,
                    const std::vector<uint32_t>& prefix,
                    const std::string& value,
                    const std::vector<uint32_t>& suffix = {});
    static std::vector<uint32_t> EncodeString(const std::string& value);

    std::array<std::vector<uint32_t>, static_cast<size_t>(Section::Count)> sections_;
    std::map<std::vector<uint32_t>, uint32_t> typeCache_;
    uint32_t nextId_ = 1;
};

} // namespace Layra::Core::Gpu
