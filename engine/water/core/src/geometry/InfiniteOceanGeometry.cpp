//
// Created on 2026/12/17.
//

#include <water/geometry/InfiniteOceanGeometry.h>

#include "WaterValidation.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <queue>
#include <utility>

namespace sky::water {
    namespace {
        WaterMeshPatch BuildSimpleGridPatch(const WaterGeometryRenderDesc &desc, const Vector3 &cameraPos)
        {
            WaterMeshPatch patch;
            if (!detail::FiniteVec3(desc.centerOffset) || !detail::FiniteVec3(cameraPos))
                return patch;

            const uint32_t nx      = std::clamp(desc.subdivX, 1u, 64u);
            const uint32_t nz      = std::clamp(desc.subdivZ, 1u, 64u);
            const float    centerX = desc.followCamera ? cameraPos.x : desc.centerOffset.x;
            const float    centerZ = desc.followCamera ? cameraPos.z : desc.centerOffset.z;
            const float    halfX   = desc.extentX * 0.5f;
            const float    halfZ   = desc.extentZ * 0.5f;

            patch.vertices.reserve(static_cast<size_t>(nx + 1u) * (nz + 1u));
            for (uint32_t iz = 0; iz <= nz; ++iz) {
                const float v = static_cast<float>(iz) / static_cast<float>(nz);
                const float z = centerZ - halfZ + v * desc.extentZ;
                for (uint32_t ix = 0; ix <= nx; ++ix) {
                    const float     u = static_cast<float>(ix) / static_cast<float>(nx);
                    const float     x = centerX - halfX + u * desc.extentX;
                    WaterMeshVertex vert;
                    vert.positionAndU = {x, desc.elevation, z, u};
                    vert.normalAndV   = {0.f, 1.f, 0.f, v};
                    patch.vertices.push_back(vert);
                }
            }

            patch.indices.reserve(static_cast<size_t>(nx) * nz * 6u);
            const uint32_t stride = nx + 1u;
            for (uint32_t iz = 0; iz < nz; ++iz) {
                for (uint32_t ix = 0; ix < nx; ++ix) {
                    const uint32_t i0 = iz * stride + ix;
                    const uint32_t i1 = i0 + 1u;
                    const uint32_t i2 = i0 + stride;
                    const uint32_t i3 = i2 + 1u;
                    patch.indices.push_back(i0);
                    patch.indices.push_back(i2);
                    patch.indices.push_back(i1);
                    patch.indices.push_back(i1);
                    patch.indices.push_back(i2);
                    patch.indices.push_back(i3);
                }
            }
            return patch;
        }
    } // namespace

    WaterUnitGridMesh BuildWaterUnitGrid(uint32_t subdivX, uint32_t subdivZ)
    {
        const uint32_t nx     = std::clamp(subdivX, 1u, 64u);
        const uint32_t nz     = std::clamp(subdivZ, 1u, 64u);
        const uint32_t stride = nx + 1u;

        WaterUnitGridMesh grid;
        grid.vertices.reserve(static_cast<size_t>(stride) * (nz + 1u));
        for (uint32_t iz = 0; iz <= nz; ++iz) {
            const float v   = static_cast<float>(iz) / static_cast<float>(nz);
            const float fIz = static_cast<float>(iz);
            for (uint32_t ix = 0; ix <= nx; ++ix) {
                const float     u   = static_cast<float>(ix) / static_cast<float>(nx);
                const float     fIx = static_cast<float>(ix);
                WaterMeshVertex vert;
                vert.positionAndU = {u, v, fIx, fIz};
                vert.normalAndV   = {0.f, 1.f, 0.f, v};
                grid.vertices.push_back(vert);
            }
        }

        grid.indices.reserve(static_cast<size_t>(nx) * nz * 6u);
        for (uint32_t iz = 0; iz < nz; ++iz) {
            for (uint32_t ix = 0; ix < nx; ++ix) {
                const uint16_t i0 = static_cast<uint16_t>(iz * stride + ix);
                const uint16_t i1 = static_cast<uint16_t>(i0 + 1u);
                const uint16_t i2 = static_cast<uint16_t>(i0 + stride);
                const uint16_t i3 = static_cast<uint16_t>(i2 + 1u);
                grid.indices.push_back(i0);
                grid.indices.push_back(i2);
                grid.indices.push_back(i1);
                grid.indices.push_back(i1);
                grid.indices.push_back(i2);
                grid.indices.push_back(i3);
            }
        }
        return grid;
    }

    WaterStatus ValidateWaterGeometryRenderDesc(const WaterGeometryRenderDesc &value)
    {
        if (static_cast<uint32_t>(value.type) >= static_cast<uint32_t>(WaterGeometryType::END))
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid WaterGeometryType"};
        if (!detail::FiniteVec3(value.centerOffset) ||
            !detail::InRange(value.extentX, 0.1, 1000000.0) ||
            !detail::InRange(value.extentZ, 0.1, 1000000.0) ||
            !detail::InRange(value.elevation, -WaterStateLimits::MAX_ELEVATION, WaterStateLimits::MAX_ELEVATION) ||
            value.subdivX == 0 || value.subdivX > 512 ||
            value.subdivZ == 0 || value.subdivZ > 512 ||
            value.lodLevels == 0 || value.lodLevels > 16 ||
            !detail::InRange(value.lodSplitRatio, 0.5, 16.0) ||
            !detail::InRange(value.verticalBoundsPadding, 0.0, WaterStateLimits::MAX_ELEVATION)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid WaterGeometryRenderDesc"};
        }
        return {};
    }

    WaterMeshPatch BuildWaterMeshFromRenderDesc(const WaterGeometryRenderDesc &desc,
                                                const Vector3                 &cameraPos,
                                                const Matrix4                 *viewProj)
    {
        if (desc.type == WaterGeometryType::INFINITE_OCEAN_MESH) {
            InfiniteOceanMeshSettings s;
            s.worldExtent       = std::clamp(std::max(desc.extentX, desc.extentZ), 16.f, 1000000.f);
            s.lodLevels         = std::clamp(desc.lodLevels, 1u, 10u);
            s.patchSubdivisions = std::max(2u, std::clamp(desc.subdivX, 2u, 64u) & ~1u);
            s.lodSplitRatio     = std::clamp(desc.lodSplitRatio, 0.5f, 16.f);
            s.followCameraXZ    = desc.followCamera;

            const Vector3 boundsMin{desc.centerOffset.x - desc.extentX * 0.5f, desc.elevation, desc.centerOffset.z - desc.extentZ * 0.5f};
            const Vector3 boundsMax{desc.centerOffset.x + desc.extentX * 0.5f, desc.elevation, desc.centerOffset.z + desc.extentZ * 0.5f};
            return InfiniteOceanGeometry(s).GeneratePatchForView(cameraPos, boundsMin, boundsMax, viewProj, desc.verticalBoundsPadding);
        }
        return BuildSimpleGridPatch(desc, cameraPos);
    }

    WaterStatus ValidateInfiniteOceanMeshSettings(const InfiniteOceanMeshSettings &value)
    {
        if (!detail::InRange(value.worldExtent, 16.0, 1000000.0) ||
            value.lodLevels == 0 || value.lodLevels > 10 ||
            value.patchSubdivisions < 2 || value.patchSubdivisions > 64 || (value.patchSubdivisions % 2u) != 0u ||
            !detail::InRange(value.lodSplitRatio, 0.5, 16.0)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid InfiniteOceanMeshSettings"};
        }
        return {};
    }

    InfiniteOceanGeometry::InfiniteOceanGeometry(InfiniteOceanMeshSettings s) : settings(s)
    {
    }

    WaterStatus InfiniteOceanGeometry::Validate() const
    {
        return ValidateInfiniteOceanMeshSettings(settings);
    }

    WaterGeometryRenderDesc InfiniteOceanGeometry::DescribeRender(const Vector3 &boundsMin,
                                                                    const Vector3 &boundsMax,
                                                                    float          elevation) const
    {
        const uint32_t subdiv = std::max(2u, std::clamp(settings.patchSubdivisions, 2u, 64u) & ~1u);
        WaterGeometryRenderDesc desc;
        desc.type          = WaterGeometryType::INFINITE_OCEAN_MESH;
        desc.centerOffset  = {(boundsMin.x + boundsMax.x) * 0.5f, elevation, (boundsMin.z + boundsMax.z) * 0.5f};
        desc.extentX       = std::max(settings.worldExtent, std::max(0.f, boundsMax.x - boundsMin.x));
        desc.extentZ       = std::max(settings.worldExtent, std::max(0.f, boundsMax.z - boundsMin.z));
        desc.elevation     = elevation;
        desc.subdivX       = subdiv;
        desc.subdivZ       = subdiv;
        desc.lodLevels     = std::clamp(settings.lodLevels, 1u, 10u);
        desc.lodSplitRatio = std::clamp(settings.lodSplitRatio, 0.5f, 16.f);
        desc.followCamera  = settings.followCameraXZ;
        return desc;
    }

    std::vector<OceanQuadtreeNode> InfiniteOceanGeometry::BuildQuadtreeNodes(const Vector3 &cameraPos,
                                                                               const Vector3 &boundsMin,
                                                                               const Vector3 &boundsMax,
                                                                               const Matrix4 *viewProj,
                                                                               float          verticalPadding) const
    {
        return BuildQuadtreeNodes(cameraPos, boundsMin, boundsMax, viewProj, verticalPadding, nullptr);
    }

    std::vector<OceanQuadtreeNode> InfiniteOceanGeometry::BuildQuadtreeNodes(const Vector3             &cameraPos,
                                                                               const Vector3             &boundsMin,
                                                                               const Vector3             &boundsMax,
                                                                               const Matrix4             *viewProj,
                                                                               float                      verticalPadding,
                                                                               const OceanScreenSpaceLod *screenSpace) const
    {
        std::vector<OceanQuadtreeNode> result;
        if (!detail::FiniteVec3(cameraPos) || !detail::FiniteVec3(boundsMin) || !detail::FiniteVec3(boundsMax))
            return result;

        const bool     useScreenSpace = screenSpace && std::isfinite(screenSpace->projScaleY) && screenSpace->projScaleY > 1.f &&
                                        std::isfinite(screenSpace->targetEdgePixels) && screenSpace->targetEdgePixels > 0.25f &&
                                        screenSpace->effectiveSubdiv >= 2u;
        const float    elevation      = 0.5f * (boundsMin.y + boundsMax.y);
        const float    boundsSpanX    = std::max(0.f, boundsMax.x - boundsMin.x);
        const float    boundsSpanZ    = std::max(0.f, boundsMax.z - boundsMin.z);
        const float    worldExtent    = std::clamp(std::isfinite(settings.worldExtent) ? settings.worldExtent : 4096.f, 16.f, 1000000.f);
        const float    rootSize       = std::clamp(std::max(worldExtent, std::max(boundsSpanX, boundsSpanZ)), 16.f, 1000000.f);
        const uint32_t maxDepth       = std::clamp(settings.lodLevels, 1u, useScreenSpace ? 14u : 10u);
        const uint32_t patchSubdiv    = std::max(2u, std::clamp(settings.patchSubdivisions, 2u, 64u) & ~1u);
        const uint32_t effectiveSubdiv = useScreenSpace ? std::clamp(screenSpace->effectiveSubdiv, 2u, 128u) : patchSubdiv;
        const float    minChildSize   = useScreenSpace ? std::clamp(screenSpace->minNodeSize, 0.25f, 16.f) : 1.f;
        const float    splitRatio     = std::clamp(std::isfinite(settings.lodSplitRatio) ? settings.lodSplitRatio : 2.0f, 0.5f, 16.f);

        Vector2 rootCenter{(boundsMin.x + boundsMax.x) * 0.5f, (boundsMin.z + boundsMax.z) * 0.5f};
        if (settings.followCameraXZ) {
            // Coarse power-of-two root snap keeps every node <= snapStep bit-locked in world space across XZ moves.
            const uint32_t snapDepth = std::min(maxDepth, 4u);
            const float    snapStep  = std::max(minChildSize, rootSize / static_cast<float>(1u << snapDepth));
            rootCenter.x             = std::round(cameraPos.x / snapStep) * snapStep;
            rootCenter.y             = std::round(cameraPos.z / snapStep) * snapStep;
        }

        const float rootMinX = rootCenter.x - rootSize * 0.5f;
        const float rootMinZ = rootCenter.y - rootSize * 0.5f;

        struct TreeNode {
            uint32_t depth       = 0;
            uint32_t ix          = 0;
            uint32_t iz          = 0;
            int32_t  children[4] = {-1, -1, -1, -1}; // index = cz * 2 + cx
            bool     isLeaf      = true;
        };

        std::vector<TreeNode> tree;
        tree.reserve(256);
        tree.push_back(TreeNode{0u, 0u, 0u});

        auto splitNode = [&](size_t idx) {
            tree[idx].isLeaf          = false;
            const uint32_t childDepth = tree[idx].depth + 1u;
            const uint32_t baseIx     = tree[idx].ix * 2u;
            const uint32_t baseIz     = tree[idx].iz * 2u;
            for (uint32_t cz = 0; cz < 2u; ++cz) {
                for (uint32_t cx = 0; cx < 2u; ++cx) {
                    const int32_t childIdx           = static_cast<int32_t>(tree.size());
                    tree[idx].children[cz * 2u + cx] = childIdx;
                    tree.push_back(TreeNode{childDepth, baseIx + cx, baseIz + cz});
                }
            }
        };

        for (size_t i = 0; i < tree.size(); ++i) {
            const TreeNode node = tree[i];
            if (node.depth >= maxDepth)
                continue;
            const float nodeSize  = rootSize / static_cast<float>(1u << node.depth);
            const float childSize = nodeSize * 0.5f;
            if (childSize < minChildSize || (useScreenSpace && tree.size() >= 8192u))
                continue;
            const float minX     = rootMinX + static_cast<float>(node.ix) * nodeSize;
            const float maxX     = minX + nodeSize;
            const float minZ     = rootMinZ + static_cast<float>(node.iz) * nodeSize;
            const float maxZ     = minZ + nodeSize;
            const float nearX    = std::clamp(cameraPos.x, minX, maxX);
            const float nearZ    = std::clamp(cameraPos.z, minZ, maxZ);
            const float dx       = nearX - cameraPos.x;
            const float dy       = elevation - cameraPos.y;
            const float dz       = nearZ - cameraPos.z;
            const float dist      = std::sqrt(dx * dx + dy * dy + dz * dz);
            const float splitDist = useScreenSpace
                                        ? ResolveOceanSplitDistance(nodeSize, *screenSpace, splitRatio)
                                        : (nodeSize * splitRatio);
            if (dist < splitDist)
                splitNode(i);
        }

        auto findNode = [&](uint32_t targetDepth, uint32_t nx, uint32_t nz, uint32_t &outLeafDepth) -> int32_t {
            int32_t cur = 0;
            for (uint32_t level = 0; level < targetDepth; ++level) {
                if (tree[cur].isLeaf) {
                    outLeafDepth = tree[cur].depth;
                    return cur;
                }
                const uint32_t shift = targetDepth - 1u - level;
                const uint32_t cx    = (nx >> shift) & 1u;
                const uint32_t cz    = (nz >> shift) & 1u;
                cur                  = tree[cur].children[cz * 2u + cx];
                if (cur < 0) {
                    outLeafDepth = 0u;
                    return -1;
                }
            }
            outLeafDepth = tree[cur].depth;
            return cur;
        };

        // Enforce 2:1 balance across the full leaf set before culling so neighbor depths stay exact.
        bool changed = true;
        while (changed) {
            changed            = false;
            const size_t count = tree.size();
            for (size_t i = 0; i < count; ++i) {
                if (!tree[i].isLeaf)
                    continue;
                const TreeNode node = tree[i];
                if (node.depth >= maxDepth)
                    continue;
                const float childSize = (rootSize / static_cast<float>(1u << node.depth)) * 0.5f;
                if (childSize < minChildSize)
                    continue;

                const uint32_t dim       = 1u << node.depth;
                bool           mustSplit = false;

                auto neighborHasGrandchildOnEdge = [&](uint32_t nx, uint32_t nz, uint32_t childA, uint32_t childB) {
                    uint32_t      foundDepth = 0;
                    const int32_t nb         = findNode(node.depth, nx, nz, foundDepth);
                    if (nb < 0 || foundDepth != node.depth || tree[nb].isLeaf)
                        return false;
                    const int32_t cA = tree[nb].children[childA];
                    const int32_t cB = tree[nb].children[childB];
                    return (cA >= 0 && !tree[cA].isLeaf) || (cB >= 0 && !tree[cB].isLeaf);
                };

                if (node.ix > 0 && neighborHasGrandchildOnEdge(node.ix - 1u, node.iz, 1u, 3u))
                    mustSplit = true;
                if (!mustSplit && node.ix + 1u < dim && neighborHasGrandchildOnEdge(node.ix + 1u, node.iz, 0u, 2u))
                    mustSplit = true;
                if (!mustSplit && node.iz > 0 && neighborHasGrandchildOnEdge(node.ix, node.iz - 1u, 2u, 3u))
                    mustSplit = true;
                if (!mustSplit && node.iz + 1u < dim && neighborHasGrandchildOnEdge(node.ix, node.iz + 1u, 0u, 1u))
                    mustSplit = true;

                if (mustSplit) {
                    splitNode(i);
                    changed = true;
                }
            }
        }

        struct ClipPlane {
            float a = 0.f;
            float b = 0.f;
            float c = 0.f;
            float d = 0.f;
        };
        std::array<ClipPlane, 6> planes{};
        bool                     doCull = false;
        if (viewProj && detail::FiniteMat4(*viewProj)) {
            const auto   &m  = *viewProj;
            const Vector4 r0{m[0][0], m[1][0], m[2][0], m[3][0]};
            const Vector4 r1{m[0][1], m[1][1], m[2][1], m[3][1]};
            const Vector4 r2{m[0][2], m[1][2], m[2][2], m[3][2]};
            const Vector4 r3{m[0][3], m[1][3], m[2][3], m[3][3]};
            auto          makePlane = [](const Vector4 &v) { return ClipPlane{v.x, v.y, v.z, v.w}; };
            planes[0]               = makePlane(r3 + r0); // left
            planes[1]               = makePlane(r3 - r0); // right
            planes[2]               = makePlane(r3 + r1); // bottom
            planes[3]               = makePlane(r3 - r1); // top
            planes[4]               = makePlane(r2);      // near ([0, w] clip depth)
            planes[5]               = makePlane(r3 - r2); // far  ([0, w] clip depth)
            doCull                  = true;
        }

        const float pad   = std::max(std::isfinite(verticalPadding) ? verticalPadding : 32.f, 1.f);
        const float xzPad = std::min(pad, 6.f);
        const float minY  = elevation - pad;
        const float maxY  = elevation + pad;

        result.reserve(tree.size());
        for (const auto &node : tree) {
            if (!node.isLeaf)
                continue;

            const float    nodeSize = rootSize / static_cast<float>(1u << node.depth);
            const float    minX     = rootMinX + static_cast<float>(node.ix) * nodeSize;
            const float    maxX     = minX + nodeSize;
            const float    minZ     = rootMinZ + static_cast<float>(node.iz) * nodeSize;
            const float    maxZ     = minZ + nodeSize;
            const uint32_t dim      = 1u << node.depth;

            uint8_t mask      = 0;
            uint8_t finerMask = 0;
            if (node.depth > 0) {
                uint32_t foundDepth = 0;
                auto     checkEdge  = [&](uint32_t nx, uint32_t nz, uint8_t bit) {
                    const int32_t nb = findNode(node.depth, nx, nz, foundDepth);
                    if (nb < 0)
                        return;
                    if (foundDepth < node.depth)
                        mask |= bit;
                    else if (foundDepth == node.depth && !tree[nb].isLeaf)
                        finerMask |= bit;
                };
                if (node.ix > 0)
                    checkEdge(node.ix - 1u, node.iz, 0x1u);
                if (node.ix + 1u < dim)
                    checkEdge(node.ix + 1u, node.iz, 0x2u);
                if (node.iz > 0)
                    checkEdge(node.ix, node.iz - 1u, 0x4u);
                if (node.iz + 1u < dim)
                    checkEdge(node.ix, node.iz + 1u, 0x8u);
            }

            if (doCull) {
                const float cMinX = minX - xzPad;
                const float cMaxX = maxX + xzPad;
                const float cMinZ = minZ - xzPad;
                const float cMaxZ = maxZ + xzPad;
                bool        visible = true;
                for (const auto &p : planes) {
                    const float px = (p.a >= 0.f) ? cMaxX : cMinX;
                    const float py = (p.b >= 0.f) ? maxY : minY;
                    const float pz = (p.c >= 0.f) ? cMaxZ : cMinZ;
                    if (p.a * px + p.b * py + p.c * pz + p.d < 0.f) {
                        visible = false;
                        break;
                    }
                }
                if (!visible)
                    continue;
            }

            OceanQuadtreeNode outNode;
            outNode.centerXZ       = {0.5f * (minX + maxX), 0.5f * (minZ + maxZ)};
            outNode.size           = nodeSize;
            outNode.depth          = node.depth;
            outNode.lodLevel       = maxDepth - node.depth;
            outNode.edgeStitchMask    = mask;
            outNode.finerNeighborMask = finerMask;
            result.push_back(outNode);
        }
        return result;
    }

    std::vector<OceanOctreeNode> InfiniteOceanGeometry::BuildOctreeNodes(const Vector3             &cameraPos,
                                                                         const Vector3             &boundsMin,
                                                                         const Vector3             &boundsMax,
                                                                         const Matrix4             *viewProj,
                                                                         float                      verticalPadding,
                                                                         const OceanScreenSpaceLod *screenSpace) const
    {
        std::vector<OceanOctreeNode> result;
        if (!detail::FiniteVec3(cameraPos) || !detail::FiniteVec3(boundsMin) || !detail::FiniteVec3(boundsMax))
            return result;

        const bool useScreenSpace = screenSpace && std::isfinite(screenSpace->projScaleY) && screenSpace->projScaleY > 1.f &&
                                    std::isfinite(screenSpace->targetEdgePixels) && screenSpace->targetEdgePixels > 0.25f &&
                                    screenSpace->effectiveSubdiv >= 2u;
        const float    elevation       = 0.5f * (boundsMin.y + boundsMax.y);
        const float    boundsSpanX     = std::max(0.f, boundsMax.x - boundsMin.x);
        const float    boundsSpanZ     = std::max(0.f, boundsMax.z - boundsMin.z);
        const float    worldExtent     = std::clamp(std::isfinite(settings.worldExtent) ? settings.worldExtent : 4096.f, 16.f, 1000000.f);
        const float    rootSize        = std::clamp(std::max(worldExtent, std::max(boundsSpanX, boundsSpanZ)), 16.f, 1000000.f);
        const uint32_t maxDepth        = std::clamp(settings.lodLevels, 1u, useScreenSpace ? 14u : 10u);
        const float    minChildSize    = useScreenSpace ? std::clamp(screenSpace->minNodeSize, 0.125f, 16.f) : 1.f;
        const float    splitRatio      = std::clamp(std::isfinite(settings.lodSplitRatio) ? settings.lodSplitRatio : 2.0f, 0.5f, 16.f);
        const uint32_t maxActiveLeaves = std::clamp(screenSpace ? screenSpace->maxActiveLeaves : 512u, 16u, 1024u);

        Vector2 rootCenter{(boundsMin.x + boundsMax.x) * 0.5f, (boundsMin.z + boundsMax.z) * 0.5f};
        if (settings.followCameraXZ) {
            const uint32_t snapDepth = std::min(maxDepth, 4u);
            const float    snapStep  = std::max(minChildSize, rootSize / static_cast<float>(1u << snapDepth));
            rootCenter.x             = std::round(cameraPos.x / snapStep) * snapStep;
            rootCenter.y             = std::round(cameraPos.z / snapStep) * snapStep;
        }

        const float rootMinX = rootCenter.x - rootSize * 0.5f;
        const float rootMinZ = rootCenter.y - rootSize * 0.5f;

        struct ClipPlane {
            float a = 0.f;
            float b = 0.f;
            float c = 0.f;
            float d = 0.f;
        };
        std::array<ClipPlane, 6> planes{};
        bool                     doCull = false;
        if (viewProj && detail::FiniteMat4(*viewProj)) {
            const auto   &m  = *viewProj;
            const Vector4 r0{m[0][0], m[1][0], m[2][0], m[3][0]};
            const Vector4 r1{m[0][1], m[1][1], m[2][1], m[3][1]};
            const Vector4 r2{m[0][2], m[1][2], m[2][2], m[3][2]};
            const Vector4 r3{m[0][3], m[1][3], m[2][3], m[3][3]};
            auto          makePlane = [](const Vector4 &v) { return ClipPlane{v.x, v.y, v.z, v.w}; };
            planes[0]               = makePlane(r3 + r0);
            planes[1]               = makePlane(r3 - r0);
            planes[2]               = makePlane(r3 + r1);
            planes[3]               = makePlane(r3 - r1);
            planes[4]               = makePlane(r2);
            planes[5]               = makePlane(r3 - r2);
            doCull                  = true;
        }

        const float pad      = std::max(std::isfinite(verticalPadding) ? verticalPadding : 32.f, 1.f);
        const float xzPad    = std::min(pad, 6.f);
        const float waveMinY = std::min(boundsMin.y, elevation) - pad;
        const float waveMaxY = std::max(boundsMax.y, elevation) + pad;

        auto aabbVisible = [&](float cMinX, float cMaxX, float cMinY, float cMaxY, float cMinZ, float cMaxZ) -> bool {
            if (!doCull)
                return true;
            for (const auto &p : planes) {
                const float px = (p.a >= 0.f) ? cMaxX : cMinX;
                const float py = (p.b >= 0.f) ? cMaxY : cMinY;
                const float pz = (p.c >= 0.f) ? cMaxZ : cMinZ;
                if (p.a * px + p.b * py + p.c * pz + p.d < 0.f)
                    return false;
            }
            return true;
        };

        // 3D Octree cell storing XZ column index plus active vertical wave-band octant [boundsMinY, boundsMaxY].
        struct OctNode {
            uint32_t depth       = 0;
            uint32_t ix          = 0;
            uint32_t iz          = 0;
            float    boundsMinY  = 0.f;
            float    boundsMaxY  = 0.f;
            uint8_t  octantY     = 0;
            int32_t  children[4] = {-1, -1, -1, -1};
            bool     isLeaf      = true;
            bool     inFrustum   = true;
        };

        std::vector<OctNode> tree;
        tree.reserve(maxActiveLeaves * 2u);

        auto initNodeVertical = [&](OctNode &n, float nodeSize) {
            const float halfBand = std::min(pad, std::max(nodeSize * 0.5f, 0.5f));
            const float loMinY   = std::max(waveMinY, elevation - halfBand);
            const float loMaxY   = std::min(waveMaxY, elevation);
            const float hiMinY   = std::max(waveMinY, elevation);
            const float hiMaxY   = std::min(waveMaxY, elevation + halfBand);
            const float minX     = rootMinX + static_cast<float>(n.ix) * nodeSize;
            const float maxX     = minX + nodeSize;
            const float minZ     = rootMinZ + static_cast<float>(n.iz) * nodeSize;
            const float maxZ     = minZ + nodeSize;
            const bool  loVis    = (loMaxY >= loMinY) && aabbVisible(minX - xzPad, maxX + xzPad, loMinY, loMaxY, minZ - xzPad, maxZ + xzPad);
            const bool  hiVis    = (hiMaxY >= hiMinY) && aabbVisible(minX - xzPad, maxX + xzPad, hiMinY, hiMaxY, minZ - xzPad, maxZ + xzPad);
            if (loVis && hiVis) {
                n.boundsMinY = loMinY;
                n.boundsMaxY = hiMaxY;
                n.octantY    = (cameraPos.y >= elevation) ? 1u : 0u;
                n.inFrustum  = true;
            } else if (hiVis) {
                n.boundsMinY = hiMinY;
                n.boundsMaxY = hiMaxY;
                n.octantY    = 1u;
                n.inFrustum  = true;
            } else if (loVis) {
                n.boundsMinY = loMinY;
                n.boundsMaxY = loMaxY;
                n.octantY    = 0u;
                n.inFrustum  = true;
            } else {
                n.boundsMinY = waveMinY;
                n.boundsMaxY = waveMaxY;
                n.octantY    = (cameraPos.y >= elevation) ? 1u : 0u;
                n.inFrustum  = false;
            }
        };

        // Phase 1: build and 2:1-balance the octree using cameraPos only so yaw/pitch rotations never alter topology.
        OctNode root;
        tree.push_back(root);

        auto splitNode = [&](size_t idx) {
            tree[idx].isLeaf          = false;
            const uint32_t childDepth = tree[idx].depth + 1u;
            const uint32_t baseIx     = tree[idx].ix * 2u;
            const uint32_t baseIz     = tree[idx].iz * 2u;
            for (uint32_t cz = 0; cz < 2u; ++cz) {
                for (uint32_t cx = 0; cx < 2u; ++cx) {
                    OctNode child;
                    child.depth                      = childDepth;
                    child.ix                         = baseIx + cx;
                    child.iz                         = baseIz + cz;
                    const int32_t childIdx           = static_cast<int32_t>(tree.size());
                    tree[idx].children[cz * 2u + cx] = childIdx;
                    tree.push_back(child);
                }
            }
        };

        const uint32_t maxTreeNodes    = std::min<uint32_t>(maxActiveLeaves * 16u, 4096u);
        uint32_t       totalLeafCount  = 1u;
        const uint32_t splitLeafBudget = std::max<uint32_t>(16u, doCull ? (maxActiveLeaves * 2u) : ((maxActiveLeaves * 3u) / 4u));

        struct SplitCandidate {
            float  ratio = 0.f;
            size_t idx   = 0;
        };
        struct SplitCandidateCmp {
            bool operator()(const SplitCandidate &a, const SplitCandidate &b) const noexcept
            {
                return a.ratio > b.ratio;
            }
        };
        std::priority_queue<SplitCandidate, std::vector<SplitCandidate>, SplitCandidateCmp> queue;

        auto pushIfSplittable = [&](size_t idx) {
            const OctNode &node = tree[idx];
            if (node.depth >= maxDepth)
                return;
            const float nodeSize  = rootSize / static_cast<float>(1u << node.depth);
            const float childSize = nodeSize * 0.5f;
            if (childSize < minChildSize)
                return;
            const float minX      = rootMinX + static_cast<float>(node.ix) * nodeSize;
            const float maxX      = minX + nodeSize;
            const float minZ      = rootMinZ + static_cast<float>(node.iz) * nodeSize;
            const float maxZ      = minZ + nodeSize;
            const float nearX     = std::clamp(cameraPos.x, minX, maxX);
            const float nearZ     = std::clamp(cameraPos.z, minZ, maxZ);
            const float dx        = nearX - cameraPos.x;
            const float dy        = elevation - cameraPos.y;
            const float dz        = nearZ - cameraPos.z;
            const float dist      = std::sqrt(dx * dx + dy * dy + dz * dz);
            const float splitDist = useScreenSpace
                                        ? ResolveOceanSplitDistance(nodeSize, *screenSpace, splitRatio)
                                        : (nodeSize * splitRatio);
            if (dist < splitDist)
                queue.push(SplitCandidate{dist / std::max(splitDist, 1e-4f), idx});
        };

        pushIfSplittable(0u);
        while (!queue.empty() && tree.size() + 4u <= maxTreeNodes && totalLeafCount + 3u <= splitLeafBudget) {
            const SplitCandidate cand = queue.top();
            queue.pop();
            if (!tree[cand.idx].isLeaf)
                continue;
            splitNode(cand.idx);
            totalLeafCount += 3u;
            for (int32_t cIdx : tree[cand.idx].children) {
                if (cIdx >= 0)
                    pushIfSplittable(static_cast<size_t>(cIdx));
            }
        }

        auto findNode = [&](uint32_t targetDepth, uint32_t nx, uint32_t nz, uint32_t &outLeafDepth) -> int32_t {
            int32_t cur = 0;
            for (uint32_t level = 0; level < targetDepth; ++level) {
                if (tree[cur].isLeaf) {
                    outLeafDepth = tree[cur].depth;
                    return cur;
                }
                const uint32_t shift = targetDepth - 1u - level;
                const uint32_t cx    = (nx >> shift) & 1u;
                const uint32_t cz    = (nz >> shift) & 1u;
                cur                  = tree[cur].children[cz * 2u + cx];
                if (cur < 0) {
                    outLeafDepth = 0u;
                    return -1;
                }
            }
            outLeafDepth = tree[cur].depth;
            return cur;
        };

        // Enforce 2:1 balance across the entire orientation-independent tree so stitch masks stay exact.
        bool changed = true;
        while (changed && tree.size() + 4u <= maxTreeNodes + 512u) {
            changed            = false;
            const size_t count = tree.size();
            for (size_t i = 0; i < count; ++i) {
                if (!tree[i].isLeaf)
                    continue;
                const OctNode node = tree[i];
                if (node.depth >= maxDepth)
                    continue;
                const float childSize = (rootSize / static_cast<float>(1u << node.depth)) * 0.5f;
                if (childSize < minChildSize)
                    continue;

                const uint32_t dim       = 1u << node.depth;
                bool           mustSplit = false;
                auto           neighborHasGrandchildOnEdge = [&](uint32_t nx, uint32_t nz, uint32_t childA, uint32_t childB) {
                    uint32_t      foundDepth = 0;
                    const int32_t nb         = findNode(node.depth, nx, nz, foundDepth);
                    if (nb < 0 || foundDepth != node.depth || tree[nb].isLeaf)
                        return false;
                    const int32_t cA = tree[nb].children[childA];
                    const int32_t cB = tree[nb].children[childB];
                    return (cA >= 0 && !tree[cA].isLeaf) || (cB >= 0 && !tree[cB].isLeaf);
                };

                if (node.ix > 0 && neighborHasGrandchildOnEdge(node.ix - 1u, node.iz, 1u, 3u))
                    mustSplit = true;
                if (!mustSplit && node.ix + 1u < dim && neighborHasGrandchildOnEdge(node.ix + 1u, node.iz, 0u, 2u))
                    mustSplit = true;
                if (!mustSplit && node.iz > 0 && neighborHasGrandchildOnEdge(node.ix, node.iz - 1u, 2u, 3u))
                    mustSplit = true;
                if (!mustSplit && node.iz + 1u < dim && neighborHasGrandchildOnEdge(node.ix, node.iz + 1u, 0u, 1u))
                    mustSplit = true;

                if (mustSplit) {
                    if (tree.size() + 4u > maxTreeNodes + 512u)
                        break;
                    splitNode(i);
                    changed = true;
                }
            }
        }

        // Phase 2: top-down 3D frustum and vertical wave-band culling at emission only (deterministic child order).
        result.reserve(std::min<size_t>(tree.size(), maxActiveLeaves));
        std::vector<size_t> stack;
        stack.reserve(64u);
        stack.push_back(0u);
        while (!stack.empty()) {
            const size_t idx = stack.back();
            stack.pop_back();
            OctNode &node = tree[idx];

            const float nodeSize = rootSize / static_cast<float>(1u << node.depth);
            const float minX     = rootMinX + static_cast<float>(node.ix) * nodeSize;
            const float maxX     = minX + nodeSize;
            const float minZ     = rootMinZ + static_cast<float>(node.iz) * nodeSize;
            const float maxZ     = minZ + nodeSize;

            if (doCull && !aabbVisible(minX - xzPad, maxX + xzPad, waveMinY, waveMaxY, minZ - xzPad, maxZ + xzPad))
                continue;

            if (!node.isLeaf) {
                for (int32_t c = 3; c >= 0; --c) {
                    if (node.children[c] >= 0)
                        stack.push_back(static_cast<size_t>(node.children[c]));
                }
                continue;
            }

            initNodeVertical(node, nodeSize);
            if (!node.inFrustum)
                continue;
            if (result.size() >= maxActiveLeaves)
                break;

            const uint32_t dim       = 1u << node.depth;
            uint8_t        mask      = 0;
            uint8_t        finerMask = 0;
            if (node.depth > 0) {
                uint32_t foundDepth = 0;
                auto     checkEdge  = [&](uint32_t nx, uint32_t nz, uint8_t bit) {
                    const int32_t nb = findNode(node.depth, nx, nz, foundDepth);
                    if (nb < 0)
                        return;
                    if (foundDepth < node.depth)
                        mask |= bit;
                    else if (foundDepth == node.depth && !tree[nb].isLeaf)
                        finerMask |= bit;
                };
                if (node.ix > 0)
                    checkEdge(node.ix - 1u, node.iz, 0x1u);
                if (node.ix + 1u < dim)
                    checkEdge(node.ix + 1u, node.iz, 0x2u);
                if (node.iz > 0)
                    checkEdge(node.ix, node.iz - 1u, 0x4u);
                if (node.iz + 1u < dim)
                    checkEdge(node.ix, node.iz + 1u, 0x8u);
            }

            OceanOctreeNode outNode;
            outNode.center            = {0.5f * (minX + maxX), 0.5f * (node.boundsMinY + node.boundsMaxY), 0.5f * (minZ + maxZ)};
            outNode.size              = nodeSize;
            outNode.boundsMinY        = node.boundsMinY;
            outNode.boundsMaxY        = node.boundsMaxY;
            outNode.depth             = node.depth;
            outNode.lodLevel          = maxDepth - node.depth;
            outNode.octantY           = node.octantY;
            outNode.edgeStitchMask    = mask;
            outNode.finerNeighborMask = finerMask;
            result.push_back(outNode);
        }
        return result;
    }

    WaterMeshPatch InfiniteOceanGeometry::GeneratePatchForView(const Vector3 &cameraPos,
                                                               const Vector3 &boundsMin,
                                                               const Vector3 &boundsMax,
                                                               const Matrix4 *viewProj,
                                                               float          verticalPadding) const
    {
        WaterMeshPatch patch;
        const auto     nodes = BuildQuadtreeNodes(cameraPos, boundsMin, boundsMax, viewProj, verticalPadding);
        if (nodes.empty())
            return patch;

        const float    elevation = 0.5f * (boundsMin.y + boundsMax.y);
        const uint32_t n         = std::max(2u, std::clamp(settings.patchSubdivisions, 2u, 64u) & ~1u);
        const uint32_t stride    = n + 1u;

        patch.vertices.reserve(nodes.size() * stride * stride);
        patch.indices.reserve(nodes.size() * n * n * 6u);

        for (const auto &node : nodes) {
            const uint32_t baseVertex = static_cast<uint32_t>(patch.vertices.size());
            const float    minX       = node.centerXZ.x - node.size * 0.5f;
            const float    minZ       = node.centerXZ.y - node.size * 0.5f;

            for (uint32_t iz = 0; iz <= n; ++iz) {
                const float v = static_cast<float>(iz) / static_cast<float>(n);
                const float z = minZ + v * node.size;
                for (uint32_t ix = 0; ix <= n; ++ix) {
                    const float     u = static_cast<float>(ix) / static_cast<float>(n);
                    const float     x = minX + u * node.size;
                    WaterMeshVertex vert;
                    vert.positionAndU = {x, elevation, z, u};
                    vert.normalAndV   = {0.f, 1.f, 0.f, v};
                    patch.vertices.push_back(vert);
                }
            }

            auto stitchCoord = [&](uint32_t ix, uint32_t iz) -> std::pair<uint32_t, uint32_t> {
                if ((node.edgeStitchMask & 0x1u) && ix == 0u && (iz & 1u) != 0u)
                    iz -= 1u;
                if ((node.edgeStitchMask & 0x2u) && ix == n && (iz & 1u) != 0u)
                    iz -= 1u;
                if ((node.edgeStitchMask & 0x4u) && iz == 0u && (ix & 1u) != 0u)
                    ix -= 1u;
                if ((node.edgeStitchMask & 0x8u) && iz == n && (ix & 1u) != 0u)
                    ix -= 1u;
                return {ix, iz};
            };

            auto emitTri = [&](std::pair<uint32_t, uint32_t> a,
                               std::pair<uint32_t, uint32_t> b,
                               std::pair<uint32_t, uint32_t> c) {
                const int32_t crossY = static_cast<int32_t>(b.first - a.first) * static_cast<int32_t>(c.second - a.second) -
                                       static_cast<int32_t>(b.second - a.second) * static_cast<int32_t>(c.first - a.first);
                if (crossY == 0)
                    return;
                patch.indices.push_back(baseVertex + a.second * stride + a.first);
                patch.indices.push_back(baseVertex + b.second * stride + b.first);
                patch.indices.push_back(baseVertex + c.second * stride + c.first);
            };

            for (uint32_t iz = 0; iz < n; ++iz) {
                for (uint32_t ix = 0; ix < n; ++ix) {
                    const auto c00 = stitchCoord(ix, iz);
                    const auto c10 = stitchCoord(ix + 1u, iz);
                    const auto c01 = stitchCoord(ix, iz + 1u);
                    const auto c11 = stitchCoord(ix + 1u, iz + 1u);
                    emitTri(c00, c01, c10);
                    emitTri(c10, c01, c11);
                }
            }
        }
        return patch;
    }

    WaterMeshPatch InfiniteOceanGeometry::GeneratePatch(const Vector3 &cameraPos,
                                                        const Vector3 &boundsMin,
                                                        const Vector3 &boundsMax) const
    {
        return GeneratePatchForView(cameraPos, boundsMin, boundsMax, nullptr, 32.f);
    }

    std::unique_ptr<IWaterGeometry> InfiniteOceanGeometry::Clone() const
    {
        return std::make_unique<InfiniteOceanGeometry>(settings);
    }
} // namespace sky::water
