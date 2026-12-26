//
// Slang reflection extraction implementation.
//

#include "SlangReflectionExtractor.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <set>
#include <utility>

namespace sky::aurora {

    namespace {
        bool Fail(std::string &error, const std::string &message)
        {
            error = message;
            return false;
        }

        bool ReadAttribute(slang::VariableReflection *variable, const char *name, slang::Attribute *&attribute, std::string &error)
        {
            attribute = nullptr;
            if (!variable)
                return Fail(error, "Missing declaration variable");
            for (uint32_t i = 0; i < variable->getUserAttributeCount(); ++i) {
                auto *candidate = variable->getUserAttributeByIndex(i);
                if (candidate && candidate->getName() && std::strcmp(candidate->getName(), name) == 0) {
                    if (attribute)
                        return Fail(error, "Duplicate Aurora declaration identity attribute");
                    attribute = candidate;
                }
            }
            return true;
        }

        bool ReadIdentityString(slang::Attribute *attribute, uint32_t argument, std::string &value, std::string &error)
        {
            size_t      size = 0;
            const char *text = attribute->getArgumentValueString(argument, &size);
            if (!text || !size || size > 1024 || std::memchr(text, 0, size))
                return Fail(error, "Invalid Aurora declaration identity string");
            value.assign(text, size);
            return true;
        }

        bool HasCategory(slang::VariableLayoutReflection *var, slang::ParameterCategory category)
        {
            for (uint32_t i = 0; i < var->getCategoryCount(); ++i)
                if (var->getCategoryByIndex(i) == category)
                    return true;
            return false;
        }

        bool SpirvUsesPushConstant(std::span<const uint8_t> code)
        {
            if (code.size() < 20 || (code.size() % 4) != 0)
                return false;
            const auto word = [&](size_t idx) {
                const auto *b = code.data() + idx * 4;
                return uint32_t(b[0]) | (uint32_t(b[1]) << 8) | (uint32_t(b[2]) << 16) | (uint32_t(b[3]) << 24);
            };
            if (word(0) != 0x07230203u)
                return false;
            const size_t totalWords = code.size() / 4;
            for (size_t i = 5; i < totalWords;) {
                const uint32_t inst   = word(i);
                const uint32_t count  = inst >> 16;
                const uint32_t opcode = inst & 0xffffu;
                if (!count || count > totalWords - i)
                    return false;
                // OpVariable (59) with StorageClass PushConstant (9).
                if (opcode == 59u && count >= 4u && word(i + 3) == 9u)
                    return true;
                i += count;
            }
            return false;
        }

        bool IsPushConstantParam(slang::VariableLayoutReflection *var)
        {
            if (!var)
                return false;
            if (HasCategory(var, slang::ParameterCategory::PushConstantBuffer))
                return true;
            if (auto *typeLayout = var->getTypeLayout()) {
                for (uint32_t i = 0; i < typeLayout->getCategoryCount(); ++i)
                    if (typeLayout->getCategoryByIndex(i) == slang::ParameterCategory::PushConstantBuffer)
                        return true;
            }
            if (auto *variable = var->getVariable()) {
                for (uint32_t i = 0; i < variable->getUserAttributeCount(); ++i) {
                    auto *attr = variable->getUserAttributeByIndex(i);
                    if (attr && attr->getName() &&
                        (std::strcmp(attr->getName(), "AuroraPushConstant") == 0 || std::strcmp(attr->getName(), "vk_push_constant") == 0))
                        return true;
                }
            }
            return false;
        }

        bool ReflectResourceType(slang::TypeLayoutReflection *layout, ShaderResource &resource, std::string &error)
        {
            auto *type = layout ? layout->getType() : nullptr;
            while (type && type->getKind() == slang::TypeReflection::Kind::Array) {
                resource.descriptorArray = true;
                const auto count         = type->getElementCount();
                resource.count = resource.count && count && count <= UINT32_MAX / resource.count ? resource.count * static_cast<uint32_t>(count) : 0;
                layout         = layout->getElementTypeLayout();
                type           = type->getElementType();
            }
            if (!type || !layout)
                return Fail(error, "Missing resource type layout");
            if (type->getKind() == slang::TypeReflection::Kind::SamplerState) {
                resource.type          = ShaderResourceType::SAMPLER;
                const std::string name = type->getName() ? type->getName() : "";
                resource.sampler       = name == "SamplerState"             ? ShaderSamplerType::REGULAR
                                         : name == "SamplerComparisonState" ? ShaderSamplerType::COMPARISON
                                                                            : ShaderSamplerType::UNKNOWN;
                return resource.sampler != ShaderSamplerType::UNKNOWN || Fail(error, "Unsupported sampler type");
            }
            if (type->getKind() == slang::TypeReflection::Kind::ConstantBuffer) {
                resource.type = ShaderResourceType::UNIFORM_BUFFER;
                auto *element = layout->getElementTypeLayout();
                if (!element)
                    return Fail(error, "Missing uniform element layout");
                for (uint32_t i = 0; i < element->getCategoryCount(); ++i) {
                    const auto category = element->getCategoryByIndex(i);
                    if (category != slang::ParameterCategory::Uniform && element->getSize(category))
                        return Fail(error, "Resource-containing uniform blocks are unsupported");
                }
                return true;
            }
            if (type->getKind() != slang::TypeReflection::Kind::Resource)
                return Fail(error, "Unsupported resource container; use a direct ConstantBuffer or resource declaration");
            const auto access = type->getResourceAccess();
            if (access != SLANG_RESOURCE_ACCESS_READ && access != SLANG_RESOURCE_ACCESS_READ_WRITE)
                return Fail(error, "Unsupported resource access or counter buffer");
            resource.access  = access == SLANG_RESOURCE_ACCESS_READ ? ShaderResourceAccess::READ_ONLY : ShaderResourceAccess::READ_WRITE;
            const auto shape = type->getResourceShape();
            const auto base  = shape & SLANG_RESOURCE_BASE_SHAPE_MASK;
            resource.type    = access == SLANG_RESOURCE_ACCESS_READ ? ShaderResourceType::SAMPLED_IMAGE : ShaderResourceType::STORAGE_IMAGE;
            switch (base) {
            case SLANG_TEXTURE_1D: resource.texture.dimension = ShaderTextureDimension::D1; break;
            case SLANG_TEXTURE_2D: resource.texture.dimension = ShaderTextureDimension::D2; break;
            case SLANG_TEXTURE_3D: resource.texture.dimension = ShaderTextureDimension::D3; break;
            case SLANG_TEXTURE_CUBE: resource.texture.dimension = ShaderTextureDimension::CUBE; break;
            case SLANG_TEXTURE_SUBPASS:
                if (access != SLANG_RESOURCE_ACCESS_READ)
                    return Fail(error, "SubpassInput must be read-only");
                resource.type              = ShaderResourceType::INPUT_ATTACHMENT;
                resource.texture.dimension = ShaderTextureDimension::D2;
                break;
            case SLANG_STRUCTURED_BUFFER: {
                resource.type       = ShaderResourceType::STORAGE_BUFFER;
                resource.bufferKind = ShaderBufferKind::STRUCTURED;
                auto      *element  = layout->getElementTypeLayout();
                const auto stride   = element ? element->getStride(slang::ParameterCategory::Uniform) : 0;
                if (!stride || stride > UINT32_MAX || stride % 4)
                    return Fail(error, "Unknown structured buffer element stride");
                resource.elementStride = static_cast<uint32_t>(stride);
                return true;
            }
            case SLANG_BYTE_ADDRESS_BUFFER:
                resource.type       = ShaderResourceType::STORAGE_BUFFER;
                resource.bufferKind = ShaderBufferKind::RAW;
                return true;
            default: return Fail(error, "Unsupported typed buffer or resource shape");
            }
            resource.texture.arrayed      = (shape & SLANG_TEXTURE_ARRAY_FLAG) != 0;
            resource.texture.multisampled = (shape & SLANG_TEXTURE_MULTISAMPLE_FLAG) != 0;
            if (shape & (SLANG_TEXTURE_SHADOW_FLAG | SLANG_TEXTURE_COMBINED_FLAG | SLANG_TEXTURE_FEEDBACK_FLAG))
                return Fail(error, "Unsupported combined or feedback resource");
            auto *value = type->getResourceResultType();
            if (!value || (value->getKind() != slang::TypeReflection::Kind::Vector && value->getKind() != slang::TypeReflection::Kind::Scalar))
                return Fail(error, "Unsupported image value type");
            resource.texture.components =
                value->getKind() == slang::TypeReflection::Kind::Vector ? static_cast<uint32_t>(value->getElementCount()) : 1;
            resource.texture.scalarType = MapSlangScalarType(value->getScalarType());
            return resource.texture.scalarType != ShaderScalarType::UNKNOWN || Fail(error, "Unsupported image scalar type");
        }

        bool ReflectBlock(slang::VariableLayoutReflection *var,
                          const ShaderResource            &resource,
                          bool                             requireAttributes,
                          ShaderBlockLayout               &block,
                          std::string                     &error)
        {
            auto *element = var->getTypeLayout()->getElementTypeLayout();
            if (!element)
                return Fail(error, "Missing uniform block layout");
            const auto size      = element->getSize(slang::ParameterCategory::Uniform);
            const auto alignment = element->getAlignment();
            if (!size || size > 65536 || alignment <= 0)
                return Fail(error, "Invalid uniform block extent");
            block.name       = resource.name;
            block.set        = resource.set;
            block.binding    = resource.binding;
            block.size       = static_cast<uint32_t>(size);
            block.alignment  = static_cast<uint32_t>(alignment);
            block.structName = element->getName() ? element->getName() : "";
            std::set<std::string> names;
            for (uint32_t f = 0; f < element->getFieldCount(); ++f) {
                auto *field  = element->getFieldByIndex(f);
                auto *layout = field ? field->getTypeLayout() : nullptr;
                auto *type   = layout ? layout->getType() : nullptr;
                if (!field || !type)
                    return Fail(error, "Missing uniform field layout");
                ShaderBlockMember member;
                slang::Attribute *identity = nullptr;
                if (!ReadAttribute(field->getVariable(), "AuroraField", identity, error))
                    return false;
                if (identity) {
                    if (identity->getArgumentCount() != 1 || !ReadIdentityString(identity, 0, member.name, error))
                        return Fail(error, "Invalid AuroraField identity");
                } else if (requireAttributes) {
                    return Fail(error, "Uniform field requires AuroraField identity");
                } else {
                    member.name = field->getName() ? field->getName() : "";
                }
                const auto offset    = field->getOffset(slang::ParameterCategory::Uniform);
                const auto fieldSize = layout->getSize(slang::ParameterCategory::Uniform);
                if (member.name.empty() || !names.insert(member.name).second || offset > size || !fieldSize || fieldSize > size - offset ||
                    layout->getAlignment() <= 0)
                    return Fail(error, "Invalid or duplicate uniform field identity or extent");
                member.offset     = static_cast<uint32_t>(offset);
                member.size       = static_cast<uint32_t>(fieldSize);
                member.alignment  = static_cast<uint32_t>(layout->getAlignment());
                member.scalarType = MapSlangScalarType(type->getScalarType());
                member.rows       = type->getRowCount();
                member.cols       = type->getColumnCount();
                switch (type->getKind()) {
                case slang::TypeReflection::Kind::Scalar: member.kind = ShaderTypeKind::SCALAR; break;
                case slang::TypeReflection::Kind::Vector: member.kind = ShaderTypeKind::VECTOR; break;
                case slang::TypeReflection::Kind::Matrix: {
                    member.kind       = ShaderTypeKind::MATRIX;
                    auto      *vector = layout->getElementTypeLayout();
                    const auto stride = vector ? vector->getStride(slang::ParameterCategory::Uniform) : 0;
                    const auto mode   = layout->getMatrixLayoutMode();
                    if (member.rows != 4 || member.cols != 4 || member.scalarType != ShaderScalarType::FLOAT || stride < 16 || stride > UINT32_MAX ||
                        stride > UINT32_MAX / 4 || member.size != stride * 4 ||
                        (mode != SLANG_MATRIX_LAYOUT_ROW_MAJOR && mode != SLANG_MATRIX_LAYOUT_COLUMN_MAJOR))
                        return Fail(error, "Unsupported matrix storage layout; only reflected float4x4 is supported");
                    member.matrixStride = static_cast<uint32_t>(stride);
                    member.matrixLayout = mode == SLANG_MATRIX_LAYOUT_ROW_MAJOR ? ShaderMatrixLayout::ROW_MAJOR : ShaderMatrixLayout::COLUMN_MAJOR;
                    break;
                }
                case slang::TypeReflection::Kind::Array: {
                    member.kind       = ShaderTypeKind::ARRAY;
                    const auto count  = type->getElementCount();
                    const auto stride = layout->getElementStride(SLANG_PARAMETER_CATEGORY_UNIFORM);
                    auto      *value  = type->getElementType();
                    if (!count || count > 4096 || !stride || stride > UINT32_MAX || !value)
                        return Fail(error, "Unsupported uniform array bounds or stride");
                    const bool isFloat4 = value->getKind() == slang::TypeReflection::Kind::Vector && value->getElementCount() == 4 &&
                                          value->getScalarType() == slang::TypeReflection::ScalarType::Float32 && stride >= 16;
                    const bool isMat4   = !requireAttributes && value->getKind() == slang::TypeReflection::Kind::Matrix &&
                                          value->getRowCount() == 4 && value->getColumnCount() == 4 &&
                                          value->getScalarType() == slang::TypeReflection::ScalarType::Float32 && stride >= 64;
                    if ((!isFloat4 && !isMat4) || count > member.size / stride)
                        return Fail(error, "Only bounded float4 or float4x4 uniform arrays are supported");
                    member.arrayCount  = static_cast<uint32_t>(count);
                    member.arrayStride = static_cast<uint32_t>(stride);
                    member.scalarType  = ShaderScalarType::FLOAT;
                    member.rows        = isMat4 ? 4 : 1;
                    member.cols        = 4;
                    if (isMat4) {
                        auto      *elemLayout = layout->getElementTypeLayout();
                        const auto elemMode   = elemLayout ? elemLayout->getMatrixLayoutMode() : SLANG_MATRIX_LAYOUT_MODE_UNKNOWN;
                        member.matrixStride   = 16;
                        member.matrixLayout =
                            elemMode == SLANG_MATRIX_LAYOUT_ROW_MAJOR ? ShaderMatrixLayout::ROW_MAJOR : ShaderMatrixLayout::COLUMN_MAJOR;
                    }
                    break;
                }
                default: return Fail(error, "Unsupported nested or opaque uniform field");
                }
                if (member.scalarType == ShaderScalarType::UNKNOWN)
                    return Fail(error, "Unsupported uniform scalar storage type");
                // Canonical CPU-facing alignment. Slang reports HLSL cbuffer packing
                // (float4 alignment 4) for DXIL, which must not leak into the shared layout.
                switch (member.kind) {
                case ShaderTypeKind::SCALAR: member.alignment = 4; break;
                case ShaderTypeKind::VECTOR: member.alignment = member.cols == 2 ? 8 : 16; break;
                case ShaderTypeKind::MATRIX:
                case ShaderTypeKind::ARRAY: member.alignment = 16; break;
                default: break;
                }
                block.members.push_back(std::move(member));
            }
            for (const auto &member : block.members)
                block.alignment = std::max(block.alignment, member.alignment);
            return true;
        }

        // Slang's Metal legalization removes SubpassInput globals before collectMetadata;
        // inspect the fragment entry-point parameter list directly for [[color(N)]] inputs.
        std::set<uint32_t> CollectMslColorInputSlots(std::string_view msl, std::string_view entryName)
        {
            std::set<uint32_t> slots;
            if (msl.empty() || entryName.empty())
                return slots;
            const auto isIdentChar = [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
            };
            size_t pos = 0;
            while ((pos = msl.find("fragment", pos)) != std::string_view::npos) {
                const bool leftOk  = pos == 0 || !isIdentChar(msl[pos - 1]);
                const bool rightOk = pos + 8 < msl.size() && !isIdentChar(msl[pos + 8]);
                if (!leftOk || !rightOk) {
                    pos += 8;
                    continue;
                }
                const size_t openParen = msl.find('(', pos + 8);
                const size_t bodyBrace = msl.find('{', pos + 8);
                if (openParen == std::string_view::npos || (bodyBrace != std::string_view::npos && bodyBrace < openParen)) {
                    pos += 8;
                    continue;
                }
                const std::string_view header = msl.substr(pos + 8, openParen - (pos + 8));
                size_t                 nameAt = header.rfind(entryName);
                const bool             nameOk = nameAt != std::string_view::npos &&
                                    (nameAt == 0 || !isIdentChar(header[nameAt - 1])) &&
                                    (nameAt + entryName.size() == header.size() || !isIdentChar(header[nameAt + entryName.size()]));
                if (!nameOk) {
                    pos = openParen + 1;
                    continue;
                }
                int    depth      = 1;
                size_t closeParen = openParen + 1;
                while (closeParen < msl.size() && depth > 0) {
                    if (msl[closeParen] == '(')
                        ++depth;
                    else if (msl[closeParen] == ')')
                        --depth;
                    if (depth > 0)
                        ++closeParen;
                }
                if (depth != 0)
                    break;
                const std::string_view params = msl.substr(openParen + 1, closeParen - (openParen + 1));
                size_t                 scan   = 0;
                while ((scan = params.find("[[", scan)) != std::string_view::npos) {
                    scan += 2;
                    while (scan < params.size() && (params[scan] == ' ' || params[scan] == '\t' || params[scan] == '\n' || params[scan] == '\r'))
                        ++scan;
                    if (params.substr(scan, 5) != "color")
                        continue;
                    scan += 5;
                    while (scan < params.size() && (params[scan] == ' ' || params[scan] == '\t'))
                        ++scan;
                    if (scan >= params.size() || params[scan] != '(')
                        continue;
                    ++scan;
                    while (scan < params.size() && (params[scan] == ' ' || params[scan] == '\t'))
                        ++scan;
                    if (scan >= params.size() || params[scan] < '0' || params[scan] > '9')
                        continue;
                    uint32_t idx = 0;
                    while (scan < params.size() && params[scan] >= '0' && params[scan] <= '9') {
                        idx = idx * 10u + static_cast<uint32_t>(params[scan] - '0');
                        ++scan;
                    }
                    while (scan < params.size() && (params[scan] == ' ' || params[scan] == '\t'))
                        ++scan;
                    if (scan < params.size() && params[scan] == ')')
                        slots.insert(idx);
                }
                break;
            }
            return slots;
        }

        bool NativeAddress(slang::VariableLayoutReflection *var,
                           slang::VariableLayoutReflection *scope,
                           ShaderTarget                     target,
                           const ShaderResource            &resource,
                           ShaderNativeBinding             &native,
                           slang::ParameterCategory        &category,
                           std::string                     &error)
        {
            if (resource.type == ShaderResourceType::INPUT_ATTACHMENT) {
                if (target == ShaderTarget::DXIL)
                    return Fail(error, "SubpassInput is unsupported on DXIL; compile with AURORA_TILE_LOCAL_READ=0");
                if (target == ShaderTarget::MSL) {
                    category        = slang::ParameterCategory::InputAttachmentIndex;
                    native.category = ShaderNativeCategory::METAL_COLOR_ATTACHMENT;
                    native.index    = resource.inputAttachmentIndex;
                    native.space    = 0;
                    native.count    = 1;
                    return true;
                }
                category        = slang::ParameterCategory::DescriptorTableSlot;
                native.category = ShaderNativeCategory::DESCRIPTOR;
            } else if (target == ShaderTarget::MSL) {
                category        = resource.type == ShaderResourceType::SAMPLER ? slang::ParameterCategory::SamplerState
                                  : resource.type == ShaderResourceType::SAMPLED_IMAGE || resource.type == ShaderResourceType::STORAGE_IMAGE
                                      ? slang::ParameterCategory::MetalTexture
                                      : slang::ParameterCategory::MetalBuffer;
                native.category = resource.type == ShaderResourceType::SAMPLER         ? ShaderNativeCategory::METAL_SAMPLER
                                  : category == slang::ParameterCategory::MetalTexture ? ShaderNativeCategory::METAL_TEXTURE
                                                                                       : ShaderNativeCategory::METAL_BUFFER;
            } else if (target == ShaderTarget::SPIRV) {
                category        = slang::ParameterCategory::DescriptorTableSlot;
                native.category = ShaderNativeCategory::DESCRIPTOR;
            } else {
                category        = resource.type == ShaderResourceType::SAMPLER          ? slang::ParameterCategory::SamplerState
                                  : resource.type == ShaderResourceType::UNIFORM_BUFFER ? slang::ParameterCategory::ConstantBuffer
                                  : resource.access == ShaderResourceAccess::READ_ONLY  ? slang::ParameterCategory::ShaderResource
                                                                                        : slang::ParameterCategory::UnorderedAccess;
                native.category = resource.type == ShaderResourceType::SAMPLER          ? ShaderNativeCategory::SAMPLER
                                  : resource.type == ShaderResourceType::UNIFORM_BUFFER ? ShaderNativeCategory::CBV
                                  : resource.access == ShaderResourceAccess::READ_ONLY  ? ShaderNativeCategory::SRV
                                                                                        : ShaderNativeCategory::UAV;
            }
            // MetalBuffer/MetalTexture are target-native aliases; mixed Slang categories need no logical-category filtering.
            const auto index      = var->getOffset(category);
            const auto space      = var->getBindingSpace(category);
            const auto scopeIndex = scope && HasCategory(scope, category) ? scope->getOffset(category) : 0;
            const auto scopeSpace = scope && HasCategory(scope, category) ? scope->getBindingSpace(category) : 0;
            if (index > UINT32_MAX || space > UINT32_MAX || scopeIndex > UINT32_MAX - index || scopeSpace > UINT32_MAX - space)
                return Fail(error, "Unknown or overflowing target resource address");
            native.index = static_cast<uint32_t>(index + scopeIndex);
            native.space = static_cast<uint32_t>(space + scopeSpace);
            native.count = resource.count;
            return true;
        }
    } // namespace

    SlangStage ToSlangStage(ShaderStageFlagBit stage)
    {
        switch (stage) {
        case ShaderStageFlagBit::VS: return SLANG_STAGE_VERTEX;
        case ShaderStageFlagBit::FS: return SLANG_STAGE_FRAGMENT;
        case ShaderStageFlagBit::CS: return SLANG_STAGE_COMPUTE;
        case ShaderStageFlagBit::TAS: return SLANG_STAGE_AMPLIFICATION;
        case ShaderStageFlagBit::MS: return SLANG_STAGE_MESH;
        default: return SLANG_STAGE_NONE;
        }
    }

    const char *SlangTargetProfile(ShaderTarget target)
    {
        switch (target) {
        case ShaderTarget::SPIRV: return "spirv_1_5";
        case ShaderTarget::MSL: return "metallib_2_3";
        case ShaderTarget::DXIL: return "sm_6_5";
        default: return nullptr;
        }
    }

    SlangCompileTarget ToSlangTarget(ShaderTarget target)
    {
        switch (target) {
        case ShaderTarget::SPIRV: return SLANG_SPIRV;
        case ShaderTarget::MSL: return SLANG_METAL;
        case ShaderTarget::DXIL: return SLANG_DXIL;
        default: return SLANG_TARGET_UNKNOWN;
        }
    }

    ShaderScalarType MapSlangScalarType(slang::TypeReflection::ScalarType type)
    {
        switch (type) {
        case slang::TypeReflection::ScalarType::Float32: return ShaderScalarType::FLOAT;
        case slang::TypeReflection::ScalarType::Int32: return ShaderScalarType::INT;
        case slang::TypeReflection::ScalarType::UInt32: return ShaderScalarType::UINT;
        case slang::TypeReflection::ScalarType::Bool: return ShaderScalarType::BOOL;
        default: return ShaderScalarType::UNKNOWN;
        }
    }

    bool ReflectSlangVertexInput(slang::VariableLayoutReflection *variable, uint32_t parentLocation, ShaderReflection &reflection)
    {
        auto *layout = variable ? variable->getTypeLayout() : nullptr;
        if (!layout || !layout->getSize(slang::ParameterCategory::VaryingInput))
            return true;
        const auto offset = variable->getOffset(slang::ParameterCategory::VaryingInput);
        if (offset > UINT32_MAX - parentLocation)
            return false;
        const auto location = parentLocation + static_cast<uint32_t>(offset);
        if (layout->getKind() == slang::TypeReflection::Kind::Struct) {
            for (uint32_t i = 0; i < layout->getFieldCount(); ++i)
                if (!ReflectSlangVertexInput(layout->getFieldByIndex(i), location, reflection))
                    return false;
            return true;
        }
        const auto *semantic = variable->getSemanticName();
        if (!semantic)
            return false;
        std::string name(semantic);
        std::ranges::transform(name, name.begin(), [](unsigned char value) { return static_cast<char>(std::toupper(value)); });
        if (name.starts_with("SV_"))
            return true;
        auto      *type       = layout->getType();
        const auto kind       = type->getKind();
        const auto components = kind == slang::TypeReflection::Kind::Scalar ? 1u : type->getColumnCount();
        const auto scalar     = MapSlangScalarType(type->getScalarType());
        if ((kind != slang::TypeReflection::Kind::Scalar && kind != slang::TypeReflection::Kind::Vector) || !components || components > 4 ||
            scalar == ShaderScalarType::UNKNOWN || scalar == ShaderScalarType::BOOL || variable->getSemanticIndex() > UINT32_MAX ||
            reflection.vertexInputs.size() >= 16)
            return false;
        reflection.vertexInputs.push_back(
            {std::move(name), static_cast<uint32_t>(variable->getSemanticIndex()), location, scalar, static_cast<uint32_t>(components)});
        return true;
    }

    bool CollectSlangResources(slang::ProgramLayout    *layout,
                               ShaderReflection        &reflection,
                               ShaderTarget             target,
                               ShaderStageFlagBit       stage,
                               slang::IMetadata        *metadata,
                               std::string             &error,
                               bool                     includeEntryScope,
                               std::string_view         mslSource,
                               std::string_view         mslEntryName,
                               bool                     requireAttributes,
                               std::span<const uint8_t> targetCode)
    {
        reflection.bindingModel = target == ShaderTarget::SPIRV ? ShaderBindingModel::VULKAN_DESCRIPTORS
                                  : target == ShaderTarget::MSL ? ShaderBindingModel::METAL_DIRECT_ARGUMENTS
                                                                : ShaderBindingModel::D3D12_REGISTERS;
        reflection.kind         = metadata ? ShaderReflectionKind::STAGE : ShaderReflectionKind::DECLARATION;
        if (metadata)
            reflection.stages = stage;
        const auto mslColorInputs = (metadata && target == ShaderTarget::MSL && stage == ShaderStageFlagBit::FS)
                                        ? CollectMslColorInputSlots(mslSource, mslEntryName)
                                        : std::set<uint32_t>{};
        std::set<std::pair<uint32_t, uint32_t>>             keys;
        std::set<std::pair<ShaderNativeCategory, uint32_t>> metalSlots;
        std::set<uint32_t>                                  declaredInputAttachments;
        auto collect = [&](slang::VariableLayoutReflection *var, slang::VariableLayoutReflection *scope, bool entryScope) {
            auto *type = var ? var->getTypeLayout()->getType() : nullptr;
            if (!type)
                return Fail(error, "Missing shader parameter layout");
            if ((entryScope && var->getCategory() == slang::ParameterCategory::None) ||
                var->getCategory() == slang::ParameterCategory::SpecializationConstant ||
                var->getCategory() == slang::ParameterCategory::VaryingInput || var->getCategory() == slang::ParameterCategory::VaryingOutput)
                return true;
            if (IsPushConstantParam(var)) {
                auto *typeLayout = var->getTypeLayout();
                auto *element    = (type->getKind() == slang::TypeReflection::Kind::ConstantBuffer)
                                       ? (typeLayout ? typeLayout->getElementTypeLayout() : nullptr)
                                       : typeLayout;
                const auto size  = element ? element->getSize(slang::ParameterCategory::Uniform) : 0;
                if (!size || size > 128u || (size % 4u) != 0u)
                    return Fail(error, "Push constant block must be non-empty, 4-byte aligned, and at most 128 bytes");
                if (!metadata)
                    return true;
                slang::ParameterCategory usageCategory = slang::ParameterCategory::PushConstantBuffer;
                uint32_t                 nativeReg     = UINT32_MAX;
                uint32_t                 nativeSpace   = 0;
                uint64_t                 querySpace    = 0;
                uint64_t                 queryIndex    = 0;
                if (target == ShaderTarget::DXIL) {
                    usageCategory = HasCategory(var, slang::ParameterCategory::ConstantBuffer)
                                        ? slang::ParameterCategory::ConstantBuffer
                                        : slang::ParameterCategory::PushConstantBuffer;
                    const auto idx        = var->getOffset(usageCategory);
                    const auto spc        = var->getBindingSpace(usageCategory);
                    const auto scopeIdx   = scope && HasCategory(scope, usageCategory) ? scope->getOffset(usageCategory) : 0;
                    const auto scopeSpc   = scope && HasCategory(scope, usageCategory) ? scope->getBindingSpace(usageCategory) : 0;
                    if (idx > UINT32_MAX || spc > UINT32_MAX || scopeIdx > UINT32_MAX - idx || scopeSpc > UINT32_MAX - spc)
                        return Fail(error, "Overflowing DXIL push constant register");
                    nativeReg   = static_cast<uint32_t>(idx + scopeIdx);
                    nativeSpace = static_cast<uint32_t>(spc + scopeSpc);
                    querySpace  = nativeSpace;
                    queryIndex  = nativeReg;
                } else if (target == ShaderTarget::MSL) {
                    usageCategory = HasCategory(var, slang::ParameterCategory::MetalBuffer)
                                        ? slang::ParameterCategory::MetalBuffer
                                        : slang::ParameterCategory::PushConstantBuffer;
                    const auto idx      = var->getOffset(usageCategory);
                    const auto spc      = var->getBindingSpace(usageCategory);
                    const auto scopeIdx = scope && HasCategory(scope, usageCategory) ? scope->getOffset(usageCategory) : 0;
                    const auto scopeSpc = scope && HasCategory(scope, usageCategory) ? scope->getBindingSpace(usageCategory) : 0;
                    if (idx > UINT32_MAX || spc > UINT32_MAX || scopeIdx > UINT32_MAX - idx || scopeSpc > UINT32_MAX - spc)
                        return Fail(error, "Overflowing MSL push constant buffer slot");
                    nativeReg   = static_cast<uint32_t>(idx + scopeIdx);
                    nativeSpace = 0;
                    querySpace  = spc + scopeSpc;
                    queryIndex  = nativeReg;
                }
                bool used = false;
                if (target == ShaderTarget::SPIRV) {
                    // Slang's IMetadata does not mark PushConstantBuffer usage; check emitted SPIR-V OpVariable(PushConstant).
                    used = SpirvUsesPushConstant(targetCode);
                } else if (SLANG_FAILED(metadata->isParameterLocationUsed(static_cast<SlangParameterCategory>(usageCategory), querySpace, queryIndex,
                                                                          used))) {
                    return Fail(error, "Push constant usage query failed");
                }
                if (!used)
                    return true;
                if (target == ShaderTarget::MSL && !metalSlots.emplace(ShaderNativeCategory::METAL_BUFFER, nativeReg).second)
                    return Fail(error, "Metal push constant slot collides with another buffer binding");
                reflection.pushConstants.push_back(PushConstantRange{stage, 0u, static_cast<uint32_t>(size), nativeReg, nativeSpace});
                return true;
            }
            ShaderResource resource;
            if (!ReflectResourceType(var->getTypeLayout(), resource, error))
                return false;
            if (resource.type == ShaderResourceType::INPUT_ATTACHMENT) {
                if (target == ShaderTarget::DXIL)
                    return Fail(error, "SubpassInput is unsupported on DXIL; compile with AURORA_TILE_LOCAL_READ=0");
                if (target == ShaderTarget::MSL && resource.texture.multisampled)
                    return Fail(error, "Multisampled SubpassInputMS is unsupported on Metal");
                if (resource.descriptorArray || resource.count != 1 || resource.texture.arrayed)
                    return Fail(error, "SubpassInput cannot be an array");
                const auto subpassOffset = var->getOffset(slang::ParameterCategory::InputAttachmentIndex);
                const auto scopeSubpass  = scope && HasCategory(scope, slang::ParameterCategory::InputAttachmentIndex)
                                               ? scope->getOffset(slang::ParameterCategory::InputAttachmentIndex)
                                               : 0;
                if (subpassOffset > MAX_COLOR_ATTACHMENTS || scopeSubpass > MAX_COLOR_ATTACHMENTS ||
                    subpassOffset + scopeSubpass >= MAX_COLOR_ATTACHMENTS)
                    return Fail(error, "SubpassInput input_attachment_index exceeds MAX_COLOR_ATTACHMENTS");
                resource.inputAttachmentIndex = static_cast<uint32_t>(subpassOffset + scopeSubpass);
                if (!declaredInputAttachments.insert(resource.inputAttachmentIndex).second)
                    return Fail(error, "Duplicate SubpassInput input_attachment_index");
            }
            resource.name = var->getName() ? var->getName() : "";
            if (metadata)
                resource.stages = stage;
            slang::Attribute *identity = nullptr;
            if (!ReadAttribute(var->getVariable(), "AuroraResource", identity, error))
                return false;
            if (identity) {
                int set = -1, binding = -1;
                if (identity->getArgumentCount() != 3 || SLANG_FAILED(identity->getArgumentValueInt(0, &set)) ||
                    SLANG_FAILED(identity->getArgumentValueInt(1, &binding)) || set < 0 || binding < 0 ||
                    !ReadIdentityString(identity, 2, resource.declarationOwner, error))
                    return Fail(error, "Invalid AuroraResource logical identity");
                resource.set     = static_cast<uint32_t>(set);
                resource.binding = static_cast<uint32_t>(binding);
            } else if (requireAttributes) {
                error = std::string("Resource requires AuroraResource logical identity: ") + (var->getName() ? var->getName() : "?");
                return false;
            } else {
                const auto descIndex = var->getOffset(slang::ParameterCategory::DescriptorTableSlot);
                const auto descSpace = var->getBindingSpace(slang::ParameterCategory::DescriptorTableSlot);
                if (descIndex > UINT32_MAX || descSpace > UINT32_MAX)
                    return Fail(error, "Overflowing logical resource set or binding");
                resource.set     = static_cast<uint32_t>(descSpace);
                resource.binding = static_cast<uint32_t>(descIndex);
            }
            if (resource.name.empty() || !keys.emplace(resource.set, resource.binding).second)
                return Fail(error, "Duplicate or missing logical resource declaration");
            reflection.declarations.push_back(resource);
            ShaderBlockLayout block;
            if (resource.type == ShaderResourceType::UNIFORM_BUFFER && !resource.descriptorArray) {
                if (!ReflectBlock(var, resource, requireAttributes, block, error))
                    return false;
                reflection.declaredBlocks.push_back(block);
            }
            if (!metadata)
                return true;
            if (!resource.count || (target == ShaderTarget::MSL && resource.descriptorArray))
                return Fail(error, "Unsupported descriptor array or unknown resource count");
            ShaderNativeBinding native;
            native.set     = resource.set;
            native.binding = resource.binding;
            native.stage   = stage;
            slang::ParameterCategory category;
            if (!NativeAddress(var, scope, target, resource, native, category, error))
                return false;
            bool used = false;
            if (resource.type == ShaderResourceType::INPUT_ATTACHMENT) {
                if (stage != ShaderStageFlagBit::FS) {
                    used = false;
                } else if (target == ShaderTarget::MSL) {
                    used = mslColorInputs.contains(resource.inputAttachmentIndex);
                } else if (SLANG_FAILED(metadata->isParameterLocationUsed(static_cast<SlangParameterCategory>(category), native.space,
                                                                          native.index, used))) {
                    return Fail(error, "Target resource usage query failed");
                }
            } else if (SLANG_FAILED(metadata->isParameterLocationUsed(static_cast<SlangParameterCategory>(category), native.space, native.index,
                                                                      used))) {
                return Fail(error, "Target resource usage query failed");
            }
            if (!used)
                return true;
            // Slang usage keys retain authored spaces; Metal direct arguments have no native space.
            if (target == ShaderTarget::MSL) {
                if (!metalSlots.emplace(native.category, native.index).second)
                    return Fail(error, "Unsupported Metal direct bindings: distinct register spaces collide at one native argument slot");
                native.space = 0;
            }
            reflection.resources.push_back(std::move(resource));
            reflection.nativeBindings.push_back(native);
            if (reflection.resources.back().type == ShaderResourceType::UNIFORM_BUFFER) {
                if (block.size == 0)
                    return Fail(error, "Unsupported uniform descriptor array");
                reflection.blocks.push_back(std::move(block));
            }
            return true;
        };
        auto *globalScope = layout->getGlobalParamsVarLayout();
        for (uint32_t i = 0; i < layout->getParameterCount(); ++i)
            if (!collect(layout->getParameterByIndex(i), globalScope, false))
                return false;
        if (metadata || includeEntryScope) {
            auto *entry = layout->getEntryPointByIndex(0);
            if (!entry)
                return Fail(error, "Missing entry point target layout");
            for (uint32_t i = 0; i < entry->getParameterCount(); ++i)
                if (!collect(entry->getParameterByIndex(i), entry->getVarLayout(), true))
                    return false;
        }
        reflection.complete = true;
        return true;
    }

    uint64_t ComputeMaterialGroup2Fingerprint(const ShaderReflection &reflection)
    {
        ShaderReflection material;
        for (const auto &resource : reflection.declarations) {
            if (resource.set == 2) {
                auto copy   = resource;
                copy.stages = {};
                material.declarations.push_back(std::move(copy));
            }
        }
        for (const auto &block : reflection.declaredBlocks) {
            if (block.set == 2) {
                material.declaredBlocks.push_back(block);
            }
        }
        return ShaderInterfaceFingerprint(material);
    }

} // namespace sky::aurora
