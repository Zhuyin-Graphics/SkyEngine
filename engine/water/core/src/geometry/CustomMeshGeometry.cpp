//
// Created on 2026/12/18.
//

#include <water/geometry/CustomMeshGeometry.h>

#include <algorithm>

namespace sky::water {
    WaterStatus ValidateCustomMeshSettings(const CustomMeshSettings &value)
    {
        return ValidateSimpleMeshSettings(value.fallback);
    }

    CustomMeshGeometry::CustomMeshGeometry(CustomMeshSettings s) : settings(s)
    {
    }

    WaterStatus CustomMeshGeometry::Validate() const
    {
        return ValidateCustomMeshSettings(settings);
    }

    WaterGeometryRenderDesc CustomMeshGeometry::DescribeRender(const Vector3 &boundsMin,
                                                                 const Vector3 &boundsMax,
                                                                 float          elevation) const
    {
        WaterGeometryRenderDesc desc;
        desc.type            = WaterGeometryType::CUSTOM_MESH;
        desc.centerOffset    = {(boundsMin.x + boundsMax.x) * 0.5f, elevation, (boundsMin.z + boundsMax.z) * 0.5f};
        desc.extentX         = std::max(0.5f, boundsMax.x - boundsMin.x);
        desc.extentZ         = std::max(0.5f, boundsMax.z - boundsMin.z);
        desc.elevation       = elevation;
        desc.subdivX         = std::clamp(settings.fallback.tessX, 1u, 64u);
        desc.subdivZ         = std::clamp(settings.fallback.tessZ, 1u, 64u);
        desc.doubleSided     = settings.fallback.doubleSided;
        desc.customMeshAsset = settings.meshAsset;
        return desc;
    }

    WaterMeshPatch CustomMeshGeometry::GeneratePatch(const Vector3 &cameraPos,
                                                     const Vector3 &boundsMin,
                                                     const Vector3 &boundsMax) const
    {
        return BuildWaterMeshFromRenderDesc(DescribeRender(boundsMin, boundsMax, boundsMin.y), cameraPos);
    }

    std::unique_ptr<IWaterGeometry> CustomMeshGeometry::Clone() const
    {
        return std::make_unique<CustomMeshGeometry>(settings);
    }
} // namespace sky::water
