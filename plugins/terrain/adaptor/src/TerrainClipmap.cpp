//
// Created on 2026/12/21.
//

#include <terrain/adaptor/TerrainClipmap.h>

#include <algorithm>
#include <cmath>

namespace sky::terrain {
    namespace {
        void AppendClipmapSkirtStrip(std::vector<TerrainClipmapVertex> &vertices,
                                     std::vector<uint32_t>             &indices,
                                     const std::vector<uint32_t>       &edgeIndices,
                                     bool                               flipWinding)
        {
            if (edgeIndices.size() < 2u) {
                return;
            }
            const uint32_t baseSkirt = static_cast<uint32_t>(vertices.size());
            for (const uint32_t idx : edgeIndices) {
                TerrainClipmapVertex v = vertices[idx];
                v.skirtFlag            = 1.f;
                vertices.push_back(v);
            }
            for (size_t i = 0u; i + 1u < edgeIndices.size(); ++i) {
                const uint32_t t0 = edgeIndices[i];
                const uint32_t t1 = edgeIndices[i + 1u];
                const uint32_t b0 = baseSkirt + static_cast<uint32_t>(i);
                const uint32_t b1 = baseSkirt + static_cast<uint32_t>(i + 1u);
                if (flipWinding) {
                    indices.push_back(t0);
                    indices.push_back(b0);
                    indices.push_back(t1);
                    indices.push_back(t1);
                    indices.push_back(b0);
                    indices.push_back(b1);
                } else {
                    indices.push_back(t0);
                    indices.push_back(t1);
                    indices.push_back(b0);
                    indices.push_back(t1);
                    indices.push_back(b1);
                    indices.push_back(b0);
                }
            }
        }

        Vector4 NormalizePlane(const Vector4 &p) noexcept
        {
            const float len = std::sqrt(p.x * p.x + p.y * p.y + p.z * p.z);
            if (len > 1e-6f) {
                return p * (1.f / len);
            }
            return Vector4(0.f, 1.f, 0.f, 0.f);
        }
    } // namespace

    TerrainClipmapMesh BuildTerrainClipmapBlockMesh(uint32_t blockQuads, bool includeSkirts)
    {
        const uint32_t quads = std::max(2u, (blockQuads + 1u) & ~1u);
        const uint32_t gridN = quads + 1u;

        TerrainClipmapMesh mesh;
        mesh.blockQuads = quads;
        mesh.hasSkirts  = includeSkirts;
        mesh.vertices.reserve(static_cast<size_t>(gridN) * gridN + (includeSkirts ? gridN * 4u : 0u));
        mesh.indices.reserve(static_cast<size_t>(quads) * quads * 6u + (includeSkirts ? quads * 24u : 0u));

        for (uint32_t gz = 0u; gz < gridN; ++gz) {
            for (uint32_t gx = 0u; gx < gridN; ++gx) {
                mesh.vertices.push_back(TerrainClipmapVertex{static_cast<float>(gx), static_cast<float>(gz), 0.f});
            }
        }

        for (uint32_t gz = 0u; gz < quads; ++gz) {
            for (uint32_t gx = 0u; gx < quads; ++gx) {
                const uint32_t i00 = gz * gridN + gx;
                const uint32_t i10 = i00 + 1u;
                const uint32_t i01 = (gz + 1u) * gridN + gx;
                const uint32_t i11 = i01 + 1u;
                mesh.indices.push_back(i00);
                mesh.indices.push_back(i01);
                mesh.indices.push_back(i10);
                mesh.indices.push_back(i10);
                mesh.indices.push_back(i01);
                mesh.indices.push_back(i11);
            }
        }

        if (includeSkirts) {
            std::vector<uint32_t> north(gridN), south(gridN), west(gridN), east(gridN);
            for (uint32_t i = 0u; i < gridN; ++i) {
                north[i] = i;
                south[i] = (gridN - 1u) * gridN + i;
                west[i]  = i * gridN;
                east[i]  = i * gridN + (gridN - 1u);
            }
            AppendClipmapSkirtStrip(mesh.vertices, mesh.indices, north, false);
            AppendClipmapSkirtStrip(mesh.vertices, mesh.indices, south, true);
            AppendClipmapSkirtStrip(mesh.vertices, mesh.indices, west, true);
            AppendClipmapSkirtStrip(mesh.vertices, mesh.indices, east, false);
        }

        return mesh;
    }

    std::vector<GpuTerrainBlockInstance>
    BuildTerrainClipmapBlocks(const TerrainMeta &meta, const Vector3 &cameraPos, uint32_t numLevels, uint32_t blockQuads)
    {
        std::vector<GpuTerrainBlockInstance> blocks;
        const uint32_t                       levels = std::clamp(numLevels, 1u, 8u);
        const uint32_t                       quads  = std::max(2u, (blockQuads + 1u) & ~1u);
        const float                          res    = meta.resolution > 0.f ? meta.resolution : 1.f;
        blocks.reserve(static_cast<size_t>(64u + (levels - 1u) * 48u));

        float prevMinX = 0.f;
        float prevMaxX = 0.f;
        float prevMinZ = 0.f;
        float prevMaxZ = 0.f;

        for (uint32_t level = 0u; level < levels; ++level) {
            const float    step           = res * static_cast<float>(1u << level);
            const float    blockWorld     = static_cast<float>(quads) * step;
            const float    snapStep       = 2.f * blockWorld;
            const float    centerX        = std::floor(cameraPos.x / snapStep + 0.5f) * snapStep;
            const float    centerZ        = std::floor(cameraPos.z / snapStep + 0.5f) * snapStep;
            const float    ringHalfExtent = 4.f * blockWorld;
            const uint32_t preferredLod   = meta.GetClampedLod(level);

            for (int32_t bz = -4; bz < 4; ++bz) {
                for (int32_t bx = -4; bx < 4; ++bx) {
                    const float minX = centerX + static_cast<float>(bx) * blockWorld;
                    const float minZ = centerZ + static_cast<float>(bz) * blockWorld;
                    const float maxX = minX + blockWorld;
                    const float maxZ = minZ + blockWorld;

                    if (level > 0u) {
                        constexpr float kEps = 1e-3f;
                        const bool      coveredByInner =
                            minX >= prevMinX - kEps && maxX <= prevMaxX + kEps && minZ >= prevMinZ - kEps && maxZ <= prevMaxZ + kEps;
                        if (coveredByInner) {
                            continue;
                        }
                    }

                    GpuTerrainBlockInstance inst;
                    inst.b0 = Vector4(minX, minZ, step, static_cast<float>(level));
                    inst.b1 = Vector4(centerX, centerZ, ringHalfExtent, static_cast<float>(preferredLod));
                    blocks.push_back(inst);
                }
            }

            prevMinX = centerX - ringHalfExtent;
            prevMaxX = centerX + ringHalfExtent;
            prevMinZ = centerZ - ringHalfExtent;
            prevMaxZ = centerZ + ringHalfExtent;
        }

        return blocks;
    }

    TerrainFrustumPlanes ExtractTerrainFrustumPlanes(const Matrix4 &viewProj)
    {
        const auto row = [&](uint32_t r) { return Vector4(viewProj.m[0][r], viewProj.m[1][r], viewProj.m[2][r], viewProj.m[3][r]); };
        const Vector4 r0 = row(0u);
        const Vector4 r1 = row(1u);
        const Vector4 r2 = row(2u);
        const Vector4 r3 = row(3u);

        TerrainFrustumPlanes out;
        out.planes[0] = NormalizePlane(r3 + r0); // Left
        out.planes[1] = NormalizePlane(r3 - r0); // Right
        out.planes[2] = NormalizePlane(r3 + r1); // Bottom
        out.planes[3] = NormalizePlane(r3 - r1); // Top
        out.planes[4] = NormalizePlane(r2);      // Near (or Far in reverse-Z: z >= 0)
        out.planes[5] = NormalizePlane(r3 - r2); // Far (or Near in reverse-Z: z <= w)
        return out;
    }

    bool AabbIntersectsTerrainFrustum(const TerrainFrustumPlanes &frustum, const Vector3 &bMin, const Vector3 &bMax) noexcept
    {
        for (const auto &p : frustum.planes) {
            const Vector3 v(p.x >= 0.f ? bMax.x : bMin.x, p.y >= 0.f ? bMax.y : bMin.y, p.z >= 0.f ? bMax.z : bMin.z);
            if (p.x * v.x + p.y * v.y + p.z * v.z + p.w < 0.f) {
                return false;
            }
        }
        return true;
    }

} // namespace sky::terrain
