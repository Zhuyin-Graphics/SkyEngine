//
// Created on 2026/12/22.
//

#include <vegetation/adaptor/VegetationGeometry.h>

#include <algorithm>
#include <cmath>

namespace sky::vegetation {
    namespace {
        Vector4 NormalizePlane(const Vector4 &p) noexcept
        {
            const float len = std::sqrt(p.x * p.x + p.y * p.y + p.z * p.z);
            if (len > 1e-6f) {
                return p * (1.f / len);
            }
            return Vector4(0.f, 1.f, 0.f, 0.f);
        }
    } // namespace

    VegetationMeshData BuildNearFoliageTuftMesh()
    {
        VegetationMeshData mesh;
        constexpr uint32_t kBladeCount = 9u;
        constexpr uint32_t kSegments   = 4u;
        mesh.vertices.reserve(kBladeCount * (kSegments + 1u) * 2u);
        mesh.indices.reserve(kBladeCount * kSegments * 6u);

        struct BladeDesc {
            float angleRad;
            float offsetX;
            float offsetZ;
            float heightScale;
            float halfWidth;
            float leanAmount;
            float variation;
        };

        // Nine slender, gracefully arcing blades fanned across a natural cluster footprint.
        constexpr BladeDesc kBlades[kBladeCount] = {
            {0.10f,  0.00f,  0.00f, 1.12f, 0.095f, 0.26f, 0.08f},
            {0.82f,  0.20f,  0.14f, 0.96f, 0.088f, 0.34f, 0.21f},
            {1.54f, -0.08f,  0.26f, 1.04f, 0.092f, 0.30f, 0.33f},
            {2.28f, -0.24f,  0.12f, 0.84f, 0.085f, 0.38f, 0.46f},
            {3.02f, -0.22f, -0.18f, 0.98f, 0.090f, 0.32f, 0.58f},
            {3.76f,  0.02f, -0.28f, 0.88f, 0.084f, 0.36f, 0.70f},
            {4.52f,  0.24f, -0.16f, 1.06f, 0.092f, 0.29f, 0.81f},
            {5.24f,  0.14f, -0.02f, 0.76f, 0.080f, 0.42f, 0.90f},
            {5.92f, -0.12f,  0.04f, 0.70f, 0.078f, 0.44f, 0.97f},
        };

        for (uint32_t b = 0u; b < kBladeCount; ++b) {
            const auto    &bd      = kBlades[b];
            const float    cs      = std::cos(bd.angleRad);
            const float    sn      = std::sin(bd.angleRad);
            const Vector3  tangent(cs, 0.f, sn);
            const Vector3  forward(-sn, 0.f, cs);
            const uint32_t baseVtx = static_cast<uint32_t>(mesh.vertices.size());

            for (uint32_t s = 0u; s <= kSegments; ++s) {
                const float t     = static_cast<float>(s) / static_cast<float>(kSegments);
                const float halfW = bd.halfWidth * (1.f - 0.86f * t * t);
                const float y     = bd.heightScale * (t - 0.09f * bd.leanAmount * t * t * t);
                const float lean  = bd.leanAmount * t * t;

                const Vector3 center(bd.offsetX + forward.x * lean, y, bd.offsetZ + forward.z * lean);
                Vector3       nrm(forward.x * (0.28f + 0.32f * t), 0.92f, forward.z * (0.28f + 0.32f * t));
                nrm.Normalize();

                const Vector3 leftPos  = center - tangent * halfW;
                const Vector3 rightPos = center + tangent * halfW;

                mesh.vertices.push_back(VegetationVertex{leftPos, nrm, Vector4(0.f, t, bd.variation, 0.f)});
                mesh.vertices.push_back(VegetationVertex{rightPos, nrm, Vector4(1.f, t, bd.variation, 0.f)});
            }

            for (uint32_t s = 0u; s < kSegments; ++s) {
                const uint32_t r0 = baseVtx + s * 2u;
                const uint32_t r1 = r0 + 2u;
                mesh.indices.push_back(r0 + 0u);
                mesh.indices.push_back(r1 + 0u);
                mesh.indices.push_back(r0 + 1u);
                mesh.indices.push_back(r0 + 1u);
                mesh.indices.push_back(r1 + 0u);
                mesh.indices.push_back(r1 + 1u);
            }
        }
        return mesh;
    }

    VegetationMeshData BuildFarBillboardPatchMesh()
    {
        VegetationMeshData mesh;
        mesh.vertices.reserve(8u);
        mesh.indices.reserve(12u);

        // Two orthogonal crossed vertical quads (x-aligned and z-aligned) shaped into a 7-blade tuft in FS.
        constexpr float kHalfW = 0.74f;
        constexpr float kH     = 1.06f;

        const auto appendCard = [&](const Vector3 &right, const Vector3 &normal, float variation) {
            const uint32_t base = static_cast<uint32_t>(mesh.vertices.size());
            mesh.vertices.push_back(VegetationVertex{right * -kHalfW, normal, Vector4(0.f, 0.f, variation, 1.f)});
            mesh.vertices.push_back(VegetationVertex{right * kHalfW, normal, Vector4(1.f, 0.f, variation, 1.f)});
            mesh.vertices.push_back(VegetationVertex{right * -kHalfW + Vector3(0.f, kH, 0.f), normal, Vector4(0.f, 1.f, variation, 1.f)});
            mesh.vertices.push_back(VegetationVertex{right * kHalfW + Vector3(0.f, kH, 0.f), normal, Vector4(1.f, 1.f, variation, 1.f)});

            mesh.indices.push_back(base + 0u);
            mesh.indices.push_back(base + 2u);
            mesh.indices.push_back(base + 1u);
            mesh.indices.push_back(base + 1u);
            mesh.indices.push_back(base + 2u);
            mesh.indices.push_back(base + 3u);
        };

        Vector3 n0(0.f, 0.90f, 0.43f);
        n0.Normalize();
        Vector3 n1(0.43f, 0.90f, 0.f);
        n1.Normalize();
        appendCard(Vector3(1.f, 0.f, 0.f), n0, 0.25f);
        appendCard(Vector3(0.f, 0.f, 1.f), n1, 0.75f);
        return mesh;
    }

    VegetationFrustumPlanes ExtractVegetationFrustumPlanes(const Matrix4 &m) noexcept
    {
        const Vector4 r0(m[0][0], m[1][0], m[2][0], m[3][0]);
        const Vector4 r1(m[0][1], m[1][1], m[2][1], m[3][1]);
        const Vector4 r2(m[0][2], m[1][2], m[2][2], m[3][2]);
        const Vector4 r3(m[0][3], m[1][3], m[2][3], m[3][3]);

        VegetationFrustumPlanes out;
        out.planes[0] = NormalizePlane(r3 + r0); // left
        out.planes[1] = NormalizePlane(r3 - r0); // right
        out.planes[2] = NormalizePlane(r3 + r1); // bottom
        out.planes[3] = NormalizePlane(r3 - r1); // top
        out.planes[4] = NormalizePlane(r2);      // z >= 0
        out.planes[5] = NormalizePlane(r3 - r2); // z <= w
        return out;
    }

    bool AabbIntersectsVegetationFrustum(const VegetationFrustumPlanes &frustum, const Vector3 &bMin, const Vector3 &bMax) noexcept
    {
        for (const auto &p : frustum.planes) {
            const float px = p.x >= 0.f ? bMax.x : bMin.x;
            const float py = p.y >= 0.f ? bMax.y : bMin.y;
            const float pz = p.z >= 0.f ? bMax.z : bMin.z;
            if (p.x * px + p.y * py + p.z * pz + p.w < 0.f) {
                return false;
            }
        }
        return true;
    }

} // namespace sky::vegetation
