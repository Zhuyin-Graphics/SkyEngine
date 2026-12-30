//
// Created by Zach Lee on 2026/3/30.
//

#pragma once

#include <aurora/rhi/Core.h>
#include <aurora/rhi/Image.h>
#include <aurora/rhi/ShaderArtifact.h>
#include <aurora/rhi/ShaderParameters.h>
#include <core/template/ReferenceObject.h>

#include <string>
#include <vector>

namespace sky::aurora {

    class Device;

    class ShaderFunction : public RefObject {
    public:
        virtual const Device *GetDevice() const noexcept
        {
            return nullptr;
        }
        struct Descriptor {
            ShaderStageFlagBit     stage;
            std::string            entry;
            ShaderStageArtifactPtr artifact;
        };
        ShaderFunction()           = default;
        ~ShaderFunction() override = default;
        const ShaderStageArtifactPtr &GetArtifact() const noexcept
        {
            return artifact;
        }
        const std::string &GetNativeEntry() const noexcept
        {
            return artifact->identity.nativeEntry;
        }

    protected:
        bool                   InitArtifact(const Descriptor &desc, API backend, std::string &error);
        ShaderStageArtifactPtr artifact;
    };
    using ShaderFunctionPtr = CounterPtr<ShaderFunction>;

    struct ShaderSpecializationEntry {
        uint32_t id    = 0; // specialization constant id
        uint32_t value = 0;
        ShaderStageFlagBit stage = ShaderStageFlagBit::FS;
        ShaderVariantType type = ShaderVariantType::UINT32;
        std::string key;
        bool operator==(const ShaderSpecializationEntry &) const = default;
    };
    struct ShaderSpecialization {
        std::vector<ShaderSpecializationEntry> entries;
    };

    struct ShaderBindingPolicy {
        uint32_t           set = 0, binding = 0;
        ShaderResourceType type = ShaderResourceType::UNIFORM_BUFFER_DYNAMIC;
    };

    class Shader : public RefObject {
    public:
        // Unknown owners cannot enter backend-specific native paths.
        virtual const Device *GetDevice() const noexcept
        {
            return nullptr;
        }
        // Whole-program layout used by graph analysis; backends return their frozen reflection.
        virtual const ShaderReflection &GetReflection() const
        {
            static const ShaderReflection empty;
            return empty;
        }
        const ShaderParameterTable &GetParameterTable() const noexcept
        {
            return parameters;
        }

        struct Descriptor {
            union {
                struct {
                    ShaderFunction *vs;
                    ShaderFunction *ps;
                };
                struct {
                    ShaderFunction *cs;
                };
            };
            const ShaderReflection           *reflection     = nullptr; // Optional assertion of the layout derived from the stage artifacts.
            const ShaderSpecialization       *specialization = nullptr; // spec constant values
            std::vector<ShaderBindingPolicy>  bindingPolicies;
            std::vector<ShaderParameterAlias> parameterAliases;
        };

        Shader()           = default;
        ~Shader() override = default;

        uint64_t GetUniqueId() const noexcept
        {
            return uniqueId;
        }
        void SetUniqueId(uint64_t id) noexcept
        {
            uniqueId = id;
        }

    protected:
        bool                 InitParameterTable(const Descriptor &desc, std::string &error);
        ShaderSpecialization specialization;
        ShaderParameterTable parameters;
        uint64_t             uniqueId = 0;
    };
    using ShaderPtr = CounterPtr<Shader>;

    bool BuildShaderProgramReflection(const Shader::Descriptor &desc, const Device &device, ShaderReflection &reflection, std::string &error);

    ShaderScalarType  InferPixelFormatScalarType(PixelFormat format) noexcept;
    ShaderTextureType InferImageTextureShape(const Image::Descriptor &desc) noexcept;
    bool              MatchesShaderTextureShape(const ShaderTextureType &actual, const ShaderTextureType &expected) noexcept;
    bool              MatchesShaderTextureShape(const Image::Descriptor &desc, const ShaderTextureType &expected) noexcept;

} // namespace sky::aurora
