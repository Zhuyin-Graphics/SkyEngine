//
// Created on 2026/12/17.
//

#pragma once

#include <water/geometry/IWaterGeometry.h>

namespace sky::water {
    struct SimpleMeshSettings {
        uint32_t tessX       = 16;
        uint32_t tessZ       = 16;
        bool     doubleSided = false;
    };

    WaterStatus ValidateSimpleMeshSettings(const SimpleMeshSettings &value);

    class SimpleMeshGeometry final : public IWaterGeometry {
    public:
        explicit SimpleMeshGeometry(SimpleMeshSettings settings = {});
        WaterGeometryType GetType() const override
        {
            return WaterGeometryType::SIMPLE_MESH;
        }
        WaterStatus                     Validate() const override;
        WaterMeshPatch                  GeneratePatch(const Vector3 &cameraPos,
                                                      const Vector3 &boundsMin,
                                                      const Vector3 &boundsMax) const override;
        WaterGeometryRenderDesc         DescribeRender(const Vector3 &boundsMin,
                                                       const Vector3 &boundsMax,
                                                       float          elevation) const override;
        std::unique_ptr<IWaterGeometry> Clone() const override;
        const SimpleMeshSettings       &GetSettings() const
        {
            return settings;
        }
        void SetSettings(const SimpleMeshSettings &value)
        {
            settings = value;
        }

    private:
        SimpleMeshSettings settings;
    };
} // namespace sky::water
