#pragma once

#include <aurora/renderer/RenderResourceHandles.h>
#include <aurora/rhi/ShaderParameters.h>
#include <aurora/shader/ShaderVariant.h>
#include <core/name/Name.h>

#include <cstdint>
#include <string>
#include <vector>

namespace sky::aurora {
    enum class MaterialKeyKind : uint8_t { FIELD, TEXTURE, SAMPLER, OPTION, END };

    struct MaterialFieldLayout {
        Name           name;
        ShaderDataType dataType   = ShaderDataType::UNKNOWN;
        uint32_t       byteOffset = 0;
        uint32_t       byteSize   = 0;
        uint32_t       arrayCount = 1;

        bool operator==(const MaterialFieldLayout &) const = default;
    };

    struct MaterialTextureSlotDesc {
        Name                name;
        uint32_t            binding               = 0;
        ShaderTextureType   expectedType{};
        FallbackTextureKind fallback              = FallbackTextureKind::WHITE;
        uint32_t            bindlessUniformOffset = UINT32_MAX;

        bool operator==(const MaterialTextureSlotDesc &) const = default;
    };

    struct MaterialSamplerSlotDesc {
        Name              name;
        uint32_t          binding               = 0;
        ShaderSamplerType expectedType          = ShaderSamplerType::REGULAR;
        uint32_t          bindlessUniformOffset = UINT32_MAX;

        bool operator==(const MaterialSamplerSlotDesc &) const = default;
    };

    struct MaterialSet2Layout {
        uint64_t                             layoutFingerprint = 0;
        uint32_t                             uniformBinding    = UINT32_MAX;
        uint32_t                             uniformByteSize   = 0;
        std::vector<MaterialFieldLayout>     fields;
        std::vector<MaterialTextureSlotDesc> textures;
        std::vector<MaterialSamplerSlotDesc> samplers;

        const MaterialFieldLayout     *FindField(Name name) const noexcept;
        const MaterialTextureSlotDesc *FindTexture(Name name) const noexcept;
        const MaterialSamplerSlotDesc *FindSampler(Name name) const noexcept;

        bool operator==(const MaterialSet2Layout &) const = default;
    };

    struct MaterialKey {
        std::string       name;
        std::string       owner;
        MaterialKeyKind   kind          = MaterialKeyKind::FIELD;
        ShaderDataType    dataType      = ShaderDataType::UNKNOWN;
        uint32_t          arrayCount    = 0;
        ShaderTextureType texture;
        ShaderSamplerType sampler       = ShaderSamplerType::UNKNOWN;
        ShaderVariantType optionType    = ShaderVariantType::UINT32;
        uint8_t           optionWidth   = 0;
        uint32_t          optionDefault = 0;

        bool operator==(const MaterialKey &) const = default;
    };

    struct MaterialSchema {
        static constexpr uint32_t kVersion = 1;
        std::vector<MaterialKey>  keys;
        MaterialSet2Layout        set2Layout;
    };

    bool BuildMaterialSet2Layout(const ShaderReflection &reflection, MaterialSet2Layout &out, std::string &error);
    bool BuildMaterialSchema(const ShaderReflection &reflection, const ShaderVariantSchema &options, MaterialSchema &out, std::string &error);
    bool MergeMaterialSchemas(const MaterialSchema &input, MaterialSchema &output, std::string &error);
} // namespace sky::aurora
