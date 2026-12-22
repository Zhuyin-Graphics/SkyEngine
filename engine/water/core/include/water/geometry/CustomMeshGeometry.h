//
// Created on 2026/12/18.
//

#pragma once

#include <water/geometry/IWaterGeometry.h>
#include <water/geometry/SimpleMeshGeometry.h>

namespace sky::water {
    struct CustomMeshSettings {
        Uuid               meshAsset;
        SimpleMeshSettings fallback{16, 16, true};
    };

    WaterStatus ValidateCustomMeshSettings(const CustomMeshSettings &value);

    class CustomMeshGeometry final : public IWaterGeometry {
    public:
        explicit CustomMeshGeometry(CustomMeshSettings settings = {});
        WaterGeometryType GetType() const override
        {
            return WaterGeometryType::CUSTOM_MESH;
        }
        WaterStatus                     Validate() const override;
        WaterMeshPatch                  GeneratePatch(const Vector3 &cameraPos,
                                                      const Vector3 &boundsMin,
                                                      const Vector3 &boundsMax) const override;
        WaterGeometryRenderDesc         DescribeRender(const Vector3 &boundsMin,
                                                       const Vector3 &boundsMax,
                                                       float          elevation) const override;
        std::unique_ptr<IWaterGeometry> Clone() const override;
        const CustomMeshSettings       &GetSettings() const
        {
            return settings;
        }
        void SetSettings(const CustomMeshSettings &value)
        {
            settings = value;
        }

    private:
        CustomMeshSettings settings;
    };
} // namespace sky::water
