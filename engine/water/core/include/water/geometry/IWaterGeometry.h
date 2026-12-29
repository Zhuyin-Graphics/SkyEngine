//
// Created on 2026/12/17.
//

#pragma once

#include <core/math/Matrix4.h>
#include <core/math/Vector3.h>
#include <core/math/Vector4.h>
#include <cstdint>
#include <memory>
#include <vector>
#include <water/WaterCommon.h>

namespace sky::water {
    enum class WaterGeometryType : uint32_t {
        INFINITE_OCEAN_MESH,
        SIMPLE_MESH,
        CUSTOM_MESH,
        END
    };

    struct WaterMeshVertex {
        Vector4 positionAndU{};                 // xyz = position, w = u
        Vector4 normalAndV{0.f, 1.f, 0.f, 0.f}; // xyz = normal, w = v
    };

    struct WaterMeshPatch {
        std::vector<WaterMeshVertex> vertices;
        std::vector<uint32_t>        indices;
    };

    struct WaterGeometryRenderDesc {
        WaterGeometryType type                  = WaterGeometryType::SIMPLE_MESH;
        Vector3           centerOffset{};
        float             extentX               = 128.f;
        float             extentZ               = 128.f;
        float             elevation             = 0.f;
        uint32_t          subdivX               = 16;
        uint32_t          subdivZ               = 16;
        uint32_t          lodLevels             = 6;
        float             lodSplitRatio         = 2.0f;
        float             verticalBoundsPadding = 32.f; // displacement-aware frustum AABB Y padding
        bool              followCamera          = false;
        bool              doubleSided           = false;
        Uuid              customMeshAsset;
    };

    // Pure surface geometry abstraction; contains zero wave simulation logic.
    class IWaterGeometry {
    public:
        virtual ~IWaterGeometry()                                              = default;
        virtual WaterGeometryType               GetType() const                = 0;
        virtual WaterStatus                     Validate() const               = 0;
        virtual WaterMeshPatch                  GeneratePatch(const Vector3 &cameraPos,
                                                              const Vector3 &boundsMin,
                                                              const Vector3 &boundsMax) const = 0;
        virtual WaterGeometryRenderDesc         DescribeRender(const Vector3 &boundsMin,
                                                               const Vector3 &boundsMax,
                                                               float          elevation) const = 0;
        virtual std::unique_ptr<IWaterGeometry> Clone() const                  = 0;
    };

    WaterStatus    ValidateWaterGeometryRenderDesc(const WaterGeometryRenderDesc &value);
    WaterMeshPatch BuildWaterMeshFromRenderDesc(const WaterGeometryRenderDesc &desc,
                                                const Vector3                 &cameraPos,
                                                const Matrix4                 *viewProj = nullptr);
} // namespace sky::water
