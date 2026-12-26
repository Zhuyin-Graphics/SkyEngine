// Pure-CPU asset tag types and material value vocabulary (no GPU/Device pointers).

#pragma once

#include <aurora/rhi/Core.h>
#include <aurora/rhi/Sampler.h>
#include <aurora/rhi/ShaderParameters.h>
#include <aurora/shader/ShaderFieldType.h>
#include <aurora/shader/ShaderTechnique.h>
#include <core/math/Matrix4.h>
#include <core/math/Vector2.h>
#include <core/math/Vector3.h>
#include <core/math/Vector4.h>
#include <core/name/Name.h>
#include <core/shapes/Bounds.h>
#include <core/template/ReferenceObject.h>

#include <cmath>
#include <cstdint>
#include <type_traits>
#include <vector>

namespace sky::aurora {

    using MaterialPropertyType = ShaderValueType;

    constexpr bool IsTextureProperty(MaterialPropertyType type) noexcept
    {
        return type == MaterialPropertyType::TEXTURE2D || type == MaterialPropertyType::TEXTURE_CUBE;
    }

    constexpr uint32_t SizeOfPropertyType(MaterialPropertyType type) noexcept
    {
        switch (type) {
        case MaterialPropertyType::FLOAT: return 4;
        case MaterialPropertyType::FLOAT2: return 8;
        case MaterialPropertyType::FLOAT3: return 12;
        case MaterialPropertyType::FLOAT4: return 16;
        case MaterialPropertyType::MAT4: return 64;
        case MaterialPropertyType::INT: return 4;
        case MaterialPropertyType::UINT: return 4;
        case MaterialPropertyType::BOOL: return 1;
        default: return 0;
        }
    }

    template <class T>
    constexpr MaterialPropertyType MaterialPropertyTypeOf() noexcept
    {
        if constexpr (std::is_same_v<T, float>)
            return MaterialPropertyType::FLOAT;
        else if constexpr (std::is_same_v<T, Vector2>)
            return MaterialPropertyType::FLOAT2;
        else if constexpr (std::is_same_v<T, Vector3>)
            return MaterialPropertyType::FLOAT3;
        else if constexpr (std::is_same_v<T, Vector4>)
            return MaterialPropertyType::FLOAT4;
        else if constexpr (std::is_same_v<T, Matrix4>)
            return MaterialPropertyType::MAT4;
        else if constexpr (std::is_same_v<T, int32_t>)
            return MaterialPropertyType::INT;
        else if constexpr (std::is_same_v<T, uint32_t>)
            return MaterialPropertyType::UINT;
        else if constexpr (std::is_same_v<T, bool>)
            return MaterialPropertyType::BOOL;
        else
            return static_cast<MaterialPropertyType>(UINT8_MAX);
    }

    struct MaterialAssetRenderState {
        DepthStencil            depthStencil;
        RasterState             rasterState;
        std::vector<BlendState> blendStates;
        bool                    alphaToCoverage = false;
    };

    struct MaterialTechnique {
        Name                              techniqueTag;
        ShaderTechnique                   program;
        std::vector<ShaderParameterAlias> aliases;
        MaterialAssetRenderState          renderState;
    };

    // Asset tag shells for AssetTraits<T> and CPU-side LOD bounds; GPU storage lives in RenderResourceManager.
    class Texture : public RefObject {
    public:
        Texture()           = default;
        ~Texture() override = default;
    };

    class Mesh : public RefObject {
    public:
        Mesh() = default;
        explicit Mesh(const AABB &bounds) noexcept : localBounds(bounds) {}
        ~Mesh() override = default;

        const AABB &GetLocalBounds() const noexcept
        {
            return localBounds;
        }
        void SetLocalBounds(const AABB &bounds) noexcept
        {
            localBounds = bounds;
        }

    private:
        AABB localBounds;
    };

    class Material : public RefObject {
    public:
        Material()           = default;
        ~Material() override = default;
    };

    class MaterialInstance : public RefObject {
    public:
        MaterialInstance()           = default;
        ~MaterialInstance() override = default;
    };

} // namespace sky::aurora
