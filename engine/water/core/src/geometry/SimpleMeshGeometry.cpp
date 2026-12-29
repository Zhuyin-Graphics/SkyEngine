//
// Created on 2026/12/17.
//

#include <water/geometry/SimpleMeshGeometry.h>

#include <algorithm>

namespace sky::water {
    WaterStatus ValidateSimpleMeshSettings(const SimpleMeshSettings &value)
    {
        if (value.tessX == 0 || value.tessX > 512 || value.tessZ == 0 || value.tessZ > 512)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid SimpleMeshSettings"};
        return {};
    }

    SimpleMeshGeometry::SimpleMeshGeometry(SimpleMeshSettings s) : settings(s)
    {
    }

    WaterStatus SimpleMeshGeometry::Validate() const
    {
        return ValidateSimpleMeshSettings(settings);
    }

    WaterGeometryRenderDesc SimpleMeshGeometry::DescribeRender(const Vector3 &boundsMin,
                                                                 const Vector3 &boundsMax,
                                                                 float          elevation) const
    {
        WaterGeometryRenderDesc desc;
        desc.type         = WaterGeometryType::SIMPLE_MESH;
        desc.centerOffset = {(boundsMin.x + boundsMax.x) * 0.5f, elevation, (boundsMin.z + boundsMax.z) * 0.5f};
        desc.extentX      = std::max(0.5f, boundsMax.x - boundsMin.x);
        desc.extentZ      = std::max(0.5f, boundsMax.z - boundsMin.z);
        desc.elevation    = elevation;
        desc.subdivX      = std::clamp(settings.tessX, 1u, 64u);
        desc.subdivZ      = std::clamp(settings.tessZ, 1u, 64u);
        desc.doubleSided  = settings.doubleSided;
        return desc;
    }

    WaterMeshPatch SimpleMeshGeometry::GeneratePatch(const Vector3 &cameraPos,
                                                     const Vector3 &boundsMin,
                                                     const Vector3 &boundsMax) const
    {
        return BuildWaterMeshFromRenderDesc(DescribeRender(boundsMin, boundsMax, boundsMin.y), cameraPos);
    }

    std::unique_ptr<IWaterGeometry> SimpleMeshGeometry::Clone() const
    {
        return std::make_unique<SimpleMeshGeometry>(settings);
    }
} // namespace sky::water
