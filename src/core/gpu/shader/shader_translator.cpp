// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// The observable semantics implemented here follow the GFX10 instructions
// decoded by SharpEmu's GCN front end (GPL-2.0-or-later). VCC true selects
// source 1 of V_CNDMASK_B32, S5 is the vertex-index user SGPR, VS EXP targets
// 0-3 are clip position and 4-11 are interpolated parameters, PS EXP targets
// 0-7 are color outputs and 8 is gl_FragDepth.

#include "shader_translator.h"

#include "spirv_builder.h"

#include <cstring>
#include <iomanip>
#include <sstream>
#include <array>
#include <map>

namespace Layra::Core::Gpu {
namespace {

constexpr uint32_t kInputStorageClass = 1;
constexpr uint32_t kOutputStorageClass = 3;
constexpr uint32_t kUniformConstantStorageClass = 0;
constexpr uint32_t kUniformStorageClass = 2;
constexpr uint32_t kPushConstantStorageClass = 9;
constexpr uint32_t kDecorationBlock = 2;
constexpr uint32_t kDecorationBufferBlock = 3;
constexpr uint32_t kDecorationArrayStride = 6;
constexpr uint32_t kDecorationBuiltIn = 11;
constexpr uint32_t kDecorationLocation = 30;
constexpr uint32_t kDecorationBinding = 33;
constexpr uint32_t kDecorationDescriptorSet = 34;
constexpr uint32_t kDecorationOffset = 35;
constexpr uint32_t kBuiltInPosition = 0;
constexpr uint32_t kBuiltInFragDepth = 1;
constexpr uint32_t kBuiltInVertexIndex = 42;
constexpr uint32_t kExecutionModelVertex = 0;
constexpr uint32_t kExecutionModelFragment = 4;
constexpr uint32_t kExecutionModelCompute = 5;
constexpr uint32_t kExecutionModeOriginUpperLeft = 7;
constexpr uint32_t kExecutionModeDepthReplacing = 12;

enum class ScalarType : uint8_t { Unknown, Float, UInt };

struct Value {
    uint32_t id = 0;
    ScalarType type = ScalarType::Unknown;
};

struct PendingInterpolation {
    uint32_t attribute = 0;
    uint32_t channel = 0;
    bool valid = false;
};

std::string Hex(uint64_t value) {
    std::ostringstream out;
    out << "0x" << std::hex << value;
    return out.str();
}

bool DecodeInlineFloat(uint32_t encoded, float& value) {
    if (encoded >= 128 && encoded <= 192) {
        value = static_cast<float>(encoded - 128);
        return true;
    }
    if (encoded >= 193 && encoded <= 208) {
        value = -static_cast<float>(encoded - 192);
        return true;
    }
    switch (encoded) {
    case 240: value = 0.5f; return true;
    case 241: value = -0.5f; return true;
    case 242: value = 1.0f; return true;
    case 243: value = -1.0f; return true;
    case 244: value = 2.0f; return true;
    case 245: value = -2.0f; return true;
    case 246: value = 4.0f; return true;
    case 247: value = -4.0f; return true;
    case 248: value = 1.0f / 6.28318530717958647692f; return true;
    default: return false;
    }
}

bool DecodeInlineInt(uint32_t encoded, int32_t& value) {
    if (encoded >= 128 && encoded <= 192) {
        value = static_cast<int32_t>(encoded - 128);
        return true;
    }
    if (encoded >= 193 && encoded <= 208) {
        value = -static_cast<int32_t>(encoded - 192);
        return true;
    }
    return false;
}

float LiteralFloat(uint32_t bits) {
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

} // namespace

bool ShaderTranslator::Translate(const GcnProgram& program, ShaderStage stage,
                                 SpirvModule& module, std::string& error) const {
    return Translate(program, stage, ShaderTranslationOptions{}, module, error);
}

bool ShaderTranslator::Translate(const GcnProgram& program, ShaderStage stage,
                                 const ShaderTranslationOptions& options,
                                 SpirvModule& module, std::string& error) const {
    module = {};
    if (program.instructions.empty()) {
        error = "GCN program is empty.";
        return false;
    }

    SpirvBuilder builder;
    const uint32_t voidType = builder.TypeVoid();
    const uint32_t boolType = builder.TypeBool();
    const uint32_t floatType = builder.TypeFloat(32);
    const uint32_t uintType = builder.TypeInt(32, false);
    const uint32_t vec2Type = builder.TypeVector(floatType, 2);
    const uint32_t vec4Type = builder.TypeVector(floatType, 4);

    struct OutputBinding {
        uint32_t variable = 0;
        uint32_t type = 0;
        bool builtIn = false;
    };
    std::map<uint32_t, OutputBinding> outputs;
    std::map<uint32_t, uint32_t> inputVariables;
    struct SampledImageVariable {
        uint32_t variable = 0;
        uint32_t sampledType = 0;
    };
    std::map<uint32_t, SampledImageVariable> sampledImages;
    std::vector<uint32_t> interfaces;

    uint32_t vertexIndexVariable = 0;
    if (stage == ShaderStage::Vertex) {
        const uint32_t inputPointer = builder.TypePointer(kInputStorageClass, uintType);
        vertexIndexVariable = builder.Variable(inputPointer, kInputStorageClass);
        builder.Name(vertexIndexVariable, "vertex_index");
        builder.Decorate(vertexIndexVariable, kDecorationBuiltIn, kBuiltInVertexIndex);
        interfaces.push_back(vertexIndexVariable);
        const uint32_t outputPointer =
            builder.TypePointer(kOutputStorageClass, vec4Type);
        const uint32_t position = builder.Variable(outputPointer, kOutputStorageClass);
        builder.Name(position, "gl_Position");
        builder.Decorate(position, kDecorationBuiltIn, kBuiltInPosition);
        interfaces.push_back(position);
        outputs[0] = {position, vec4Type, true};
    }

    // Vertex inputs are global Input variables created before the function and
    // loaded after the entry block label so their values precede every
    // instruction that can read the matching VGPR.
    struct VertexLoad {
        uint32_t components = 0;
        uint32_t variable = 0;
        uint32_t type = 0;
        bool integer = false;
    };
    std::vector<VertexLoad> vertexLoads;
    if (stage == ShaderStage::Vertex) {
        for (const ShaderVertexInput& input : options.vertexInputs) {
            if (input.components == 0 || input.components > 4) {
                error = "vertex input has an invalid component count.";
                return false;
            }
            const uint32_t componentType = input.integer ? uintType : floatType;
            const uint32_t type = input.components == 1
                ? componentType
                : builder.TypeVector(componentType, input.components);
            const uint32_t pointer = builder.TypePointer(kInputStorageClass, type);
            const uint32_t variable = builder.Variable(pointer, kInputStorageClass);
            builder.Name(variable, "vertex_input_" +
                         std::to_string(input.location));
            builder.Decorate(variable, kDecorationLocation, input.location);
            interfaces.push_back(variable);
            vertexLoads.push_back({input.components, variable, type, input.integer});
        }
    }

    const uint32_t functionType = builder.TypeFunction(voidType, {});
    const uint32_t entryPoint = builder.Function(voidType, functionType);
    builder.Label();

    Value values[256]{};
    Value scalarValues[128]{};
    uint32_t inputComponent = 0;
    for (const VertexLoad& load : vertexLoads) {
        const uint32_t loaded = builder.Load(load.type, load.variable);
        for (uint32_t component = 0; component < load.components; ++component) {
            const uint32_t scalar = load.components == 1
                ? loaded
                : builder.CompositeExtract(load.integer ? uintType : floatType,
                                           loaded, component);
            values[inputComponent + component] = {
                scalar, load.integer ? ScalarType::UInt : ScalarType::Float};
        }
        inputComponent += load.components;
    }

    uint32_t pushConstantVariable = 0;
    uint32_t pushConstantPointerType = 0;

    auto ensurePushConstants = [&]() -> uint32_t {
        if (pushConstantVariable != 0) return pushConstantVariable;
        std::vector<uint32_t> members(32, uintType);
        const uint32_t structType = builder.TypeStruct(members);
        builder.DecorateNoValue(structType, kDecorationBlock);
        builder.Name(structType, "guest_user_data");
        for (uint32_t member = 0; member < 32; ++member) {
            builder.MemberDecorate(structType, member, kDecorationOffset,
                                   member * 4u);
        }
        pushConstantPointerType = builder.TypePointer(kPushConstantStorageClass,
                                                      structType);
        pushConstantVariable = builder.Variable(pushConstantPointerType,
                                                kPushConstantStorageClass);
        builder.Name(pushConstantVariable, "user_data");
        module.usesPushConstants = true;
        return pushConstantVariable;
    };

    auto pushConstant = [&](uint32_t index, ScalarType desired, uint32_t& id) -> bool {
        const uint32_t variable = ensurePushConstants();
        const uint32_t uintPointer = builder.TypePointer(kPushConstantStorageClass,
                                                         uintType);
        const uint32_t indexConstant = builder.ConstantUInt(uintType, index);
        const uint32_t address = builder.AccessChain(uintPointer, variable,
                                                     {indexConstant});
        const uint32_t loaded = builder.Load(uintType, address);
        id = desired == ScalarType::UInt
            ? loaded
            : builder.Bitcast(floatType, loaded);
        return true;
    };

    struct BufferVariable {
        uint32_t variable = 0;
        uint32_t elementPointer = 0;
        uint32_t binding = 0;
        size_t moduleIndex = 0;
        bool uniform = true;
    };
    std::map<uint32_t, BufferVariable> bufferVariables;
    auto ensureBuffer = [&](uint32_t baseSgpr, bool uniform,
                            BufferVariable& out) -> bool {
        const auto existing = bufferVariables.find(baseSgpr);
        if (existing != bufferVariables.end()) {
            if (existing->second.uniform != uniform) {
                error = "A guest SGPR range is used as both a uniform and storage buffer.";
                return false;
            }
            out = existing->second;
            return true;
        }
        if (baseSgpr + 3u >= 32u) {
            error = "S_LOAD_DWORD buffer descriptor is not wholly inside user SGPRs.";
            return false;
        }
        if (module.buffers.size() >= 4u) {
            error = "A shader stage uses more than four guest uniform buffers.";
            return false;
        }
        BufferVariable buffer;
        buffer.binding = options.bufferBindingBase +
                         static_cast<uint32_t>(module.buffers.size());
        buffer.moduleIndex = module.buffers.size();
        buffer.uniform = uniform;
        const uint32_t block = [&]() {
            if (uniform) {
                // Uniform buffer blocks cannot contain a runtime array of
                // scalars without optional device features. A fixed array of
                // 16-byte vectors satisfies the relaxed uniform layout and
                // still permits every raw dword offset by extraction.
                constexpr uint32_t kUniformWindowVectors = 4096; // 64 KiB
                const uint32_t uvec4 = builder.TypeVector(uintType, 4);
                const uint32_t window =
                    builder.TypeArray(uvec4, kUniformWindowVectors);
                builder.Decorate(window, kDecorationArrayStride, 16);
                buffer.elementPointer =
                    builder.TypePointer(kUniformStorageClass, uvec4);
                const uint32_t result = builder.TypeStruct({window});
                builder.DecorateNoValue(result, kDecorationBlock);
                builder.MemberDecorate(result, 0, kDecorationOffset, 0);
                return result;
            }
            // A storage buffer allows a scalar runtime array with a 4-byte
            // stride, which maps directly to the guest dword store.
            const uint32_t runtimeArray = builder.TypeRuntimeArray(uintType);
            builder.Decorate(runtimeArray, kDecorationArrayStride, 4);
            buffer.elementPointer =
                builder.TypePointer(kUniformStorageClass, uintType);
            const uint32_t result = builder.TypeStruct({runtimeArray});
            builder.DecorateNoValue(result, kDecorationBufferBlock);
            builder.MemberDecorate(result, 0, kDecorationOffset, 0);
            return result;
        }();
        const uint32_t blockPointer =
            builder.TypePointer(kUniformStorageClass, block);
        buffer.variable = builder.Variable(blockPointer, kUniformStorageClass);
        builder.Name(block, "guest_buffer_" + std::to_string(buffer.binding));
        builder.Name(buffer.variable, "guest_buffer_" +
                                      std::to_string(buffer.binding));
        builder.Decorate(buffer.variable, kDecorationDescriptorSet, 0);
        builder.Decorate(buffer.variable, kDecorationBinding, buffer.binding);
        module.buffers.push_back(
            {buffer.binding, baseSgpr, uniform, 0, 0});
        bufferVariables.emplace(baseSgpr, buffer);
        out = buffer;
        return true;
    };

    Value lastCondition{};
    bool exported = stage == ShaderStage::Compute;
    bool positionExported = false;
    bool depthExported = false;
    PendingInterpolation pending[256]{};

    auto fail = [&](const GcnInstruction& instruction, const std::string& why) {
        error = "GCN PC " + Hex(instruction.pc) + ": " + why;
        return false;
    };

    auto readOperand = [&](const GcnInstruction& instruction,
                           const GcnOperand& operand, ScalarType desired,
                           Value& out) -> bool {
        auto failOperand = [&](const std::string& why) {
            error = "GCN PC " + Hex(instruction.pc) + ": " + why;
            return false;
        };
        switch (operand.kind) {
        case GcnOperandKind::Vgpr: {
            if (operand.value >= 256) return failOperand("VGPR index out of range.");
            const Value& source = values[operand.value];
            if (source.id == 0) {
                return failOperand("VGPR v" + std::to_string(operand.value) +
                                   " is read before it is written.");
            }
            if (desired != ScalarType::Unknown && source.type != desired) {
                return failOperand("VGPR v" + std::to_string(operand.value) +
                                   " has the wrong scalar type for this instruction.");
            }
            out = source;
            return true;
        }
        case GcnOperandKind::Sgpr:
            if (operand.value < 128 && scalarValues[operand.value].id != 0) {
                out = scalarValues[operand.value];
                if (desired == ScalarType::Float) {
                    out.id = builder.Bitcast(floatType, out.id);
                    out.type = ScalarType::Float;
                }
                return true;
            }
            if (stage == ShaderStage::Vertex && operand.value == 5) {
                if (desired != ScalarType::Unknown && desired != ScalarType::UInt) {
                    return failOperand("vertex index is an unsigned integer, not a float.");
                }
                // The vertex index is a built-in, not a user SGPR. Read the
                // built-in every time it is encoded as s5.
                const uint32_t value = builder.Load(uintType, vertexIndexVariable);
                out = {value, ScalarType::UInt};
                return true;
            }
            if (operand.value >= 32) {
                return failOperand("unsupported scalar register s" +
                                   std::to_string(operand.value) + ".");
            }
            if (stage == ShaderStage::Fragment || stage == ShaderStage::Vertex) {
                const ScalarType type = desired == ScalarType::UInt
                    ? ScalarType::UInt : ScalarType::Float;
                uint32_t id = 0;
                if (!pushConstant(operand.value, type, id)) {
                    return failOperand("could not load user SGPR s" +
                                       std::to_string(operand.value) + ".");
                }
                out = {id, type};
                return true;
            }
            return failOperand("unsupported scalar register s" +
                               std::to_string(operand.value) + ".");
        case GcnOperandKind::InlineConstant:
            if (desired == ScalarType::UInt) {
                int32_t integer = 0;
                if (!DecodeInlineInt(operand.value, integer)) {
                    return failOperand("inline constant " + std::to_string(operand.value) +
                                       " is not an integer constant.");
                }
                out = {builder.ConstantUInt(uintType, static_cast<uint32_t>(integer)),
                       ScalarType::UInt};
                return true;
            }
            if (desired == ScalarType::Float || desired == ScalarType::Unknown) {
                float floating = 0.0f;
                if (!DecodeInlineFloat(operand.value, floating)) {
                    return failOperand("inline constant " + std::to_string(operand.value) +
                                       " is not a float constant.");
                }
                out = {builder.ConstantFloat(floatType, floating), ScalarType::Float};
                return true;
            }
            return failOperand("unusable inline constant.");
        case GcnOperandKind::Literal:
            if (desired == ScalarType::UInt) {
                out = {builder.ConstantUInt(uintType, operand.value), ScalarType::UInt};
            } else {
                out = {builder.ConstantFloat(floatType, LiteralFloat(operand.value)),
                       ScalarType::Float};
            }
            return true;
        case GcnOperandKind::Vcc:
            return failOperand("VCC cannot be read as a scalar value.");
        }
        return failOperand("unknown operand kind.");
    };

    auto fragmentInput = [&](uint32_t attribute, uint32_t& variable,
                             uint32_t& loaded) -> bool {
        auto it = inputVariables.find(attribute);
        if (it != inputVariables.end()) {
            loaded = builder.Load(vec4Type, it->second);
            variable = it->second;
            return true;
        }
        const uint32_t pointer = builder.TypePointer(kInputStorageClass, vec4Type);
        const uint32_t created = builder.Variable(pointer, kInputStorageClass);
        builder.Name(created, "interpolant_" + std::to_string(attribute));
        builder.Decorate(created, kDecorationLocation, attribute);
        interfaces.push_back(created);
        inputVariables[attribute] = created;
        variable = created;
        loaded = builder.Load(vec4Type, created);
        return true;
    };

    for (const GcnInstruction& instruction : program.instructions) {
        switch (instruction.opcode) {
        case GcnOpcode::Nop:
            break;
        case GcnOpcode::MovB32: {
            if (instruction.operandCount != 1 || instruction.destination >= 256) {
                return fail(instruction, "malformed V_MOV_B32.");
            }
            ScalarType desired = ScalarType::Unknown;
            if (instruction.operands[0].kind == GcnOperandKind::Sgpr) {
                desired = (stage == ShaderStage::Vertex &&
                           instruction.operands[0].value == 5)
                    ? ScalarType::UInt : ScalarType::Float;
            } else if (instruction.operands[0].kind == GcnOperandKind::Vgpr) {
                desired = ScalarType::Unknown;
            } else {
                desired = ScalarType::Float;
            }
            Value source;
            if (!readOperand(instruction, instruction.operands[0], desired, source)) {
                return false;
            }
            values[instruction.destination] = source;
            pending[instruction.destination] = {};
            break;
        }
        case GcnOpcode::CmpEqU32: {
            if (instruction.operandCount != 2) {
                return fail(instruction, "malformed V_CMP_EQ_U32.");
            }
            Value left;
            Value right;
            if (!readOperand(instruction, instruction.operands[0], ScalarType::UInt, left) ||
                !readOperand(instruction, instruction.operands[1], ScalarType::UInt, right)) {
                return false;
            }
            lastCondition = {builder.IEqual(boolType, left.id, right.id),
                             ScalarType::Unknown};
            break;
        }
        case GcnOpcode::CndmaskB32: {
            if (instruction.operandCount != 3 || instruction.destination >= 256) {
                return fail(instruction, "malformed V_CNDMASK_B32.");
            }
            if (instruction.operands[2].kind != GcnOperandKind::Vcc) {
                return fail(instruction, "V_CNDMASK_B32 selector is not VCC.");
            }
            if (lastCondition.id == 0) {
                return fail(instruction, "V_CNDMASK_B32 has no preceding VCC comparison.");
            }
            Value falseValue;
            Value trueValue;
            if (!readOperand(instruction, instruction.operands[0], ScalarType::Float,
                             falseValue) ||
                !readOperand(instruction, instruction.operands[1], ScalarType::Float,
                             trueValue)) {
                return false;
            }
            values[instruction.destination] = {
                builder.Select(floatType, lastCondition.id, trueValue.id, falseValue.id),
                ScalarType::Float};
            break;
        }
        case GcnOpcode::AddF32:
        case GcnOpcode::MulF32: {
            if (instruction.operandCount != 2 || instruction.destination >= 256) {
                return fail(instruction, "malformed floating-point VOP3.");
            }
            Value left;
            Value right;
            if (!readOperand(instruction, instruction.operands[0], ScalarType::Float, left) ||
                !readOperand(instruction, instruction.operands[1], ScalarType::Float, right)) {
                return false;
            }
            const uint32_t result = instruction.opcode == GcnOpcode::AddF32
                ? builder.FAdd(floatType, left.id, right.id)
                : builder.FMul(floatType, left.id, right.id);
            values[instruction.destination] = {result, ScalarType::Float};
            break;
        }
        case GcnOpcode::MadF32: {
            if (instruction.operandCount != 3 || instruction.destination >= 256) {
                return fail(instruction, "malformed V_MAD_F32.");
            }
            Value a;
            Value b;
            Value c;
            if (!readOperand(instruction, instruction.operands[0], ScalarType::Float, a) ||
                !readOperand(instruction, instruction.operands[1], ScalarType::Float, b) ||
                !readOperand(instruction, instruction.operands[2], ScalarType::Float, c)) {
                return false;
            }
            const uint32_t product = builder.FMul(floatType, a.id, b.id);
            values[instruction.destination] = {
                builder.FAdd(floatType, product, c.id), ScalarType::Float};
            break;
        }
        case GcnOpcode::InterpP1: {
            if (stage != ShaderStage::Fragment) {
                return fail(instruction, "V_INTERP_P1 is only modeled in a pixel shader.");
            }
            if (instruction.operandCount != 1 || instruction.destination >= 256) {
                return fail(instruction, "malformed V_INTERP_P1_F32.");
            }
            if (instruction.operands[0].kind != GcnOperandKind::Vgpr) {
                return fail(instruction, "V_INTERP_P1 source is not a VGPR.");
            }
            if (instruction.interpolationAttribute >= 32 ||
                instruction.interpolationChannel >= 4) {
                return fail(instruction, "V_INTERP_P1 attribute or channel is out of range.");
            }
            values[instruction.destination] = {};
            pending[instruction.destination] = {
                instruction.interpolationAttribute,
                instruction.interpolationChannel, true};
            break;
        }
        case GcnOpcode::InterpP2: {
            if (stage != ShaderStage::Fragment) {
                return fail(instruction, "V_INTERP_P2 is only modeled in a pixel shader.");
            }
            if (instruction.operandCount != 1 || instruction.destination >= 256) {
                return fail(instruction, "malformed V_INTERP_P2_F32.");
            }
            if (instruction.operands[0].kind != GcnOperandKind::Vgpr ||
                instruction.operands[0].value >= 256) {
                return fail(instruction, "V_INTERP_P2 source is not a VGPR.");
            }
            const PendingInterpolation& pair = pending[instruction.operands[0].value];
            if (!pair.valid) {
                return fail(instruction, "V_INTERP_P2 has no matching V_INTERP_P1.");
            }
            if (pair.attribute != instruction.interpolationAttribute ||
                pair.channel != instruction.interpolationChannel) {
                return fail(instruction, "V_INTERP_P2 does not match its P1 attribute/channel.");
            }
            uint32_t variable = 0;
            uint32_t loaded = 0;
            if (!fragmentInput(pair.attribute, variable, loaded)) {
                return fail(instruction, "could not create the fragment interpolant.");
            }
            (void)variable;
            const uint32_t component =
                builder.CompositeExtract(floatType, loaded, pair.channel);
            values[instruction.destination] = {component, ScalarType::Float};
            pending[instruction.operands[0].value] = {};
            break;
        }
        case GcnOpcode::SLoadDword:
        case GcnOpcode::SLoadDwordX2:
        case GcnOpcode::SLoadDwordX4: {
            const uint32_t expected = instruction.opcode == GcnOpcode::SLoadDword
                ? 1u : (instruction.opcode == GcnOpcode::SLoadDwordX2 ? 2u : 4u);
            if (instruction.scalarCount != expected) {
                return fail(instruction, "malformed S_LOAD_DWORD count.");
            }
            if (instruction.scalarBase + 1u >= 128u ||
                instruction.scalarDestination + expected > 128u) {
                return fail(instruction, "S_LOAD_DWORD SGPR range is out of bounds.");
            }
            BufferVariable buffer;
            if (!ensureBuffer(instruction.scalarBase, true, buffer)) return false;
            const uint32_t zero = builder.ConstantUInt(uintType, 0);
            uint32_t& maximumDword =
                module.buffers[buffer.moduleIndex].maximumLoadDword;
            for (uint32_t component = 0; component < expected; ++component) {
                const uint32_t element = static_cast<uint32_t>(
                    instruction.scalarOffsetDwords) + component;
                if (element >= 4096u * 4u) {
                    return fail(instruction, "S_LOAD_DWORD offset exceeds the 64 KiB uniform window.");
                }
                maximumDword = std::max(maximumDword, element);
                const uint32_t vectorIndex =
                    builder.ConstantUInt(uintType, element / 4u);
                const uint32_t address = builder.AccessChain(
                    buffer.elementPointer, buffer.variable, {zero, vectorIndex});
                const uint32_t vector = builder.Load(
                    builder.TypeVector(uintType, 4), address);
                scalarValues[instruction.scalarDestination + component] = {
                    builder.CompositeExtract(uintType, vector, element % 4u),
                    ScalarType::UInt};
            }
            break;
        }
        case GcnOpcode::BufferStoreDword: {
            if (stage != ShaderStage::Compute) {
                return fail(instruction, "BUFFER_STORE_DWORD is only modeled in a compute shader.");
            }
            if (instruction.bufferSoffset != 0) {
                return fail(instruction, "BUFFER_STORE_DWORD requires the zero SGPR offset form.");
            }
            if ((instruction.bufferOffset & 3u) != 0) {
                return fail(instruction, "BUFFER_STORE_DWORD byte offset is not dword aligned.");
            }
            BufferVariable buffer;
            if (!ensureBuffer(instruction.bufferSrsrc, false, buffer)) return false;
            Value data;
            if (!readOperand(instruction,
                             GcnOperand{ GcnOperandKind::Vgpr,
                                         instruction.bufferVdata },
                             ScalarType::Unknown, data)) {
                return false;
            }
            const uint32_t bits = data.type == ScalarType::Float
                ? builder.Bitcast(uintType, data.id) : data.id;
            const uint32_t element = instruction.bufferOffset / 4u;
            if (element >= 65536u) {
                return fail(instruction, "BUFFER_STORE_DWORD offset exceeds the 64 KiB storage window.");
            }
            ShaderBufferBinding& storage = module.buffers[buffer.moduleIndex];
            uint32_t& maximumDword = storage.maximumStoreDword;
            maximumDword = (std::max)(maximumDword, element);
            storage.storeDwords.push_back(element);
            const uint32_t zero = builder.ConstantUInt(uintType, 0);
            const uint32_t index = builder.ConstantUInt(uintType, element);
            const uint32_t address = builder.AccessChain(
                buffer.elementPointer, buffer.variable, {zero, index});
            builder.Store(address, bits);
            break;
        }
        case GcnOpcode::ImageSample: {
            if (stage != ShaderStage::Fragment) {
                return fail(instruction, "IMAGE_SAMPLE is only modeled in a pixel shader.");
            }
            Value u;
            Value v;
            if (!readOperand(instruction,
                             GcnOperand{ GcnOperandKind::Vgpr, instruction.imageVaddr },
                             ScalarType::Float, u) ||
                !readOperand(instruction,
                             GcnOperand{ GcnOperandKind::Vgpr,
                                         static_cast<uint32_t>(instruction.imageVaddr) + 1u },
                             ScalarType::Float, v)) {
                return false;
            }
            const uint32_t coordinate =
                builder.CompositeConstruct(vec2Type, {u.id, v.id});
            const uint32_t key =
                (static_cast<uint32_t>(instruction.imageSrsrc) << 8) |
                instruction.imageSsamp;
            SampledImageVariable image;
            auto it = sampledImages.find(key);
            if (it != sampledImages.end()) {
                image = it->second;
            } else {
                const uint32_t imageType =
                    builder.TypeImage(floatType, 1, 0, 0, 0, 1, 0);
                image.sampledType = builder.TypeSampledImage(imageType);
                const uint32_t pointer = builder.TypePointer(
                    kUniformConstantStorageClass, image.sampledType);
                image.variable = builder.Variable(pointer,
                                                  kUniformConstantStorageClass);
                const uint32_t binding = options.imageBindingBase +
                                         static_cast<uint32_t>(module.images.size());
                builder.Name(image.variable,
                             "guest_texture_" + std::to_string(binding));
                builder.Decorate(image.variable, kDecorationDescriptorSet, 0);
                builder.Decorate(image.variable, kDecorationBinding, binding);
                sampledImages[key] = image;
                module.images.push_back({binding, instruction.imageSrsrc,
                                         instruction.imageSsamp});
            }
            const uint32_t sampled = builder.Load(image.sampledType, image.variable);
            const uint32_t color =
                builder.ImageSampleImplicitLod(vec4Type, sampled, coordinate);
            for (uint32_t component = 0; component < 4; ++component) {
                const uint32_t scalar =
                    builder.CompositeExtract(floatType, color, component);
                values[instruction.imageVdata + component] = {scalar,
                                                              ScalarType::Float};
            }
            break;
        }
        case GcnOpcode::Export: {
            if (instruction.operandCount != 4) {
                return fail(instruction, "malformed EXP.");
            }
            if (stage == ShaderStage::Vertex) {
                if (instruction.exportTarget != 32 &&
                    (instruction.exportTarget < 4 || instruction.exportTarget > 11)) {
                    return fail(instruction, "unsupported vertex export target " +
                                                 std::to_string(instruction.exportTarget) + ".");
                }
                if (instruction.exportEnable != 0x0Fu) {
                    return fail(instruction, "only full four-component exports are supported.");
                }
                std::vector<uint32_t> components;
                components.reserve(4);
                for (uint8_t index = 0; index < 4; ++index) {
                    Value value;
                    if (!readOperand(instruction, instruction.operands[index],
                                     ScalarType::Float, value)) {
                        return false;
                    }
                    components.push_back(value.id);
                }
                const uint32_t vector = builder.CompositeConstruct(vec4Type, components);
                if (instruction.exportTarget == 32) {
                    if (positionExported) {
                        return fail(instruction, "gl_Position is exported twice.");
                    }
                    builder.Store(outputs[0].variable, vector);
                    positionExported = true;
                } else {
                    const uint32_t target = instruction.exportTarget - 4;
                    if (outputs.count(0x100u | target) != 0) {
                        return fail(instruction, "vertex parameter " +
                                                     std::to_string(target) +
                                                     " is exported twice.");
                    }
                    const uint32_t pointer =
                        builder.TypePointer(kOutputStorageClass, vec4Type);
                    const uint32_t variable =
                        builder.Variable(pointer, kOutputStorageClass);
                    builder.Name(variable, "parameter_" + std::to_string(target));
                    builder.Decorate(variable, kDecorationLocation, target);
                    interfaces.push_back(variable);
                    builder.Store(variable, vector);
                    outputs[0x100u | target] = {variable, vec4Type, false};
                }
                exported = true;
                break;
            }

            if (instruction.exportTarget <= 7) {
                if (instruction.exportEnable != 0x0Fu) {
                    return fail(instruction, "only full four-component color exports "
                                             "are supported.");
                }
                std::vector<uint32_t> components;
                components.reserve(4);
                for (uint8_t index = 0; index < 4; ++index) {
                    Value value;
                    if (!readOperand(instruction, instruction.operands[index],
                                     ScalarType::Float, value)) {
                        return false;
                    }
                    components.push_back(value.id);
                }
                const uint32_t vector = builder.CompositeConstruct(vec4Type, components);
                if (outputs.count(instruction.exportTarget) != 0) {
                    return fail(instruction, "color target " +
                                                 std::to_string(instruction.exportTarget) +
                                                 " is exported twice.");
                }
                const uint32_t pointer =
                    builder.TypePointer(kOutputStorageClass, vec4Type);
                const uint32_t variable =
                    builder.Variable(pointer, kOutputStorageClass);
                builder.Name(variable, "color" + std::to_string(instruction.exportTarget));
                builder.Decorate(variable, kDecorationLocation,
                                 instruction.exportTarget);
                interfaces.push_back(variable);
                builder.Store(variable, vector);
                outputs[instruction.exportTarget] = {variable, vec4Type, false};
                exported = true;
                break;
            }
            if (instruction.exportTarget == 8) {
                if ((instruction.exportEnable & 1u) == 0 || depthExported) {
                    return fail(instruction, "malformed or duplicate depth export.");
                }
                Value depth;
                if (!readOperand(instruction, instruction.operands[0],
                                 ScalarType::Float, depth)) {
                    return false;
                }
                const uint32_t pointer =
                    builder.TypePointer(kOutputStorageClass, floatType);
                const uint32_t variable =
                    builder.Variable(pointer, kOutputStorageClass);
                builder.Name(variable, "gl_FragDepth");
                builder.Decorate(variable, kDecorationBuiltIn, kBuiltInFragDepth);
                interfaces.push_back(variable);
                builder.Store(variable, depth.id);
                depthExported = true;
                exported = true;
                break;
            }
            return fail(instruction, "unsupported pixel export target " +
                                         std::to_string(instruction.exportTarget) + ".");
        }
        case GcnOpcode::EndProgram:
            if (!exported) {
                return fail(instruction, "shader ended without a supported export.");
            }
            if (stage == ShaderStage::Vertex && !positionExported) {
                return fail(instruction, "vertex shader did not export gl_Position.");
            }
            const uint32_t executionModel =
                stage == ShaderStage::Vertex ? kExecutionModelVertex
                : (stage == ShaderStage::Fragment ? kExecutionModelFragment
                                                   : kExecutionModelCompute);
            builder.EntryPoint(executionModel, entryPoint, "main", interfaces);
            if (stage == ShaderStage::Fragment) {
                builder.ExecutionMode(entryPoint, kExecutionModeOriginUpperLeft);
                if (depthExported) {
                    builder.ExecutionMode(entryPoint, kExecutionModeDepthReplacing);
                }
            } else if (stage == ShaderStage::Compute) {
                builder.ExecutionModeLocalSize(entryPoint, 1, 1, 1);
            }
            builder.Return();
            builder.FunctionEnd();
            module.words = builder.Finish();
            return true;
        }
    }

    error = "GCN program did not contain S_ENDPGM.";
    return false;
}

} // namespace Layra::Core::Gpu
