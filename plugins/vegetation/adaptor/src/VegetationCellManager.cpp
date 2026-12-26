//
// Created on 2026/12/22.
//

#include <vegetation/adaptor/VegetationCellManager.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace sky::vegetation {
    namespace {
        inline float SmoothStep(float edge0, float edge1, float x) noexcept
        {
            const float t = std::clamp((x - edge0) / std::max(edge1 - edge0, 1e-4f), 0.f, 1.f);
            return t * t * (3.f - 2.f * t);
        }

        inline uint32_t FloatToQuantizedBits(float v) noexcept
        {
            return static_cast<uint32_t>(static_cast<int32_t>(std::floor(v * 64.f + 0.5f)));
        }
    } // namespace

    float VegetationCellManager::ComputeInstanceHash01(const VegetationInstance &inst) noexcept
    {
        uint32_t h = FloatToQuantizedBits(inst.position.x) * 73856093u ^ FloatToQuantizedBits(inst.position.z) * 19349663u ^
                     (inst.biomeId * 83492791u) ^ (inst.speciesIndex * 2654435761u);
        h ^= (h >> 16u);
        h *= 0x7feb352du;
        h ^= (h >> 15u);
        return static_cast<float>(h & 0x00FFFFFFu) / 16777215.f;
    }

    void VegetationCellManager::UpsertCell(const VegetationRenderCell &cell)
    {
        const CellKey key{cell.cellX, cell.cellY};
        if (const auto existing = cells.find(key); existing != cells.end()) {
            totalInstanceCount -= static_cast<uint32_t>(existing->second.instances.size());
        }

        VegetationResidentCell resident;
        resident.cellX        = cell.cellX;
        resident.cellY        = cell.cellY;
        resident.densityScale = std::clamp(cell.densityScale, 0.f, 1.f);
        resident.bounds       = cell.bounds;

        const bool hasBounds = resident.bounds.min.x <= resident.bounds.max.x && resident.bounds.min.z <= resident.bounds.max.z &&
                               (resident.bounds.max.x > resident.bounds.min.x || resident.bounds.max.z > resident.bounds.min.z);

        resident.instances.reserve(cell.instances.size());
        bool initBounds = !hasBounds && !cell.instances.empty();
        for (const auto &inst : cell.instances) {
            GpuVegetationInstance gpu{};
            gpu.inst0 = Vector4(inst.position.x, inst.position.y, inst.position.z, std::max(inst.scale, 0.05f));
            gpu.inst1 = Vector4(inst.rotation * 0.017453292519943295f, static_cast<float>(inst.speciesIndex), resident.densityScale,
                                ComputeInstanceHash01(inst));
            resident.instances.push_back(gpu);
            if (initBounds) {
                resident.bounds = AABB(inst.position, inst.position);
                initBounds      = false;
            } else if (!hasBounds) {
                resident.bounds.Merge(AABB(inst.position, inst.position));
            } else {
                resident.bounds.min.y = std::min(resident.bounds.min.y, inst.position.y);
                resident.bounds.max.y = std::max(resident.bounds.max.y, inst.position.y);
            }
        }

        totalInstanceCount += static_cast<uint32_t>(resident.instances.size());
        cells[key] = std::move(resident);
    }

    bool VegetationCellManager::RemoveCell(int32_t cellX, int32_t cellY)
    {
        const auto it = cells.find(CellKey{cellX, cellY});
        if (it == cells.end()) {
            return false;
        }
        totalInstanceCount -= static_cast<uint32_t>(it->second.instances.size());
        cells.erase(it);
        return true;
    }

    void VegetationCellManager::Clear()
    {
        cells.clear();
        totalInstanceCount = 0u;
    }

    bool VegetationCellManager::HasCell(int32_t cellX, int32_t cellY) const
    {
        return cells.contains(CellKey{cellX, cellY});
    }

    void VegetationCellManager::GatherVisibleCellCandidates(const VegetationFrustumPlanes &frustum,
                                                            const Vector3                 &cameraPos,
                                                            const VegetationRenderConfig  &config,
                                                            VegetationCellCullResult      &out) const
    {
        out            = {};
        out.totalCells = static_cast<uint32_t>(cells.size());
        if (cells.empty()) {
            return;
        }

        const float maxH    = std::max(config.maxVegetationHeight, 0.5f);
        const float maxDist = std::max(config.maxDrawDistance, 1.f);
        const float maxDistSq = maxDist * maxDist;
        const float padXZ   = std::max(1.5f, maxH * 0.5f);

        for (const auto &[key, cell] : cells) {
            if (cell.instances.empty()) {
                ++out.skippedEmptyCells;
                continue;
            }

            // Conservative bounds inflated vertically by maxVegetationHeight and laterally by foliage width/sway.
            const Vector3 bMin(cell.bounds.min.x - padXZ, cell.bounds.min.y - 0.5f, cell.bounds.min.z - padXZ);
            const Vector3 bMax(cell.bounds.max.x + padXZ, cell.bounds.max.y + maxH, cell.bounds.max.z + padXZ);

            // Closest point on inflated AABB to camera for conservative distance culling.
            const float cx = std::clamp(cameraPos.x, bMin.x, bMax.x);
            const float cy = std::clamp(cameraPos.y, bMin.y, bMax.y);
            const float cz = std::clamp(cameraPos.z, bMin.z, bMax.z);
            const float dx = cameraPos.x - cx;
            const float dy = cameraPos.y - cy;
            const float dz = cameraPos.z - cz;
            if (dx * dx + dy * dy + dz * dz >= maxDistSq) {
                ++out.culledCells;
                continue;
            }

            if (!AabbIntersectsVegetationFrustum(frustum, bMin, bMax)) {
                ++out.culledCells;
                continue;
            }

            ++out.visibleCells;
            out.candidates.insert(out.candidates.end(), cell.instances.begin(), cell.instances.end());
        }
    }

    void VegetationCellManager::GatherShadowCandidates(const Vector3                      &cameraPos,
                                                       const VegetationRenderConfig       &config,
                                                       std::vector<GpuVegetationInstance> &out) const
    {
        out.clear();
        if (cells.empty()) {
            return;
        }
        const float nearDist  = std::max(config.nearTierDistance, 1.f);
        const float farDist   = std::max(config.farTierDistance, nearDist + 1.f);
        const float maxDist   = std::max(config.maxDrawDistance, farDist + 1.f);
        const float fadeW     = std::max(config.fadeWidth, 1.f);
        const float nearEnd   = nearDist + fadeW;
        const float nearEndSq = nearEnd * nearEnd;
        const float maxH      = std::max(config.maxVegetationHeight, 0.5f);
        const float padXZ     = std::max(1.5f, maxH * 0.5f);

        for (const auto &[key, cell] : cells) {
            if (cell.instances.empty()) {
                continue;
            }
            const Vector3 bMin(cell.bounds.min.x - padXZ, cell.bounds.min.y - 0.5f, cell.bounds.min.z - padXZ);
            const Vector3 bMax(cell.bounds.max.x + padXZ, cell.bounds.max.y + maxH, cell.bounds.max.z + padXZ);
            const float   cx = std::clamp(cameraPos.x, bMin.x, bMax.x);
            const float   cy = std::clamp(cameraPos.y, bMin.y, bMax.y);
            const float   cz = std::clamp(cameraPos.z, bMin.z, bMax.z);
            const float   dx = cameraPos.x - cx;
            const float   dy = cameraPos.y - cy;
            const float   dz = cameraPos.z - cz;
            if (dx * dx + dy * dy + dz * dz >= nearEndSq) {
                continue;
            }
            for (const auto &inst : cell.instances) {
                const float ix    = inst.inst0.x - cameraPos.x;
                const float iy    = inst.inst0.y - cameraPos.y;
                const float iz    = inst.inst0.z - cameraPos.z;
                const float dist2 = ix * ix + iy * iy + iz * iz;
                if (dist2 >= nearEndSq) {
                    continue;
                }
                const float dist   = std::sqrt(dist2);
                const float hash01 = std::clamp(inst.inst1.w, 0.f, 1.f);
                const float distT  = std::clamp((dist - nearDist) / std::max(maxDist - nearDist, 1.f), 0.f, 1.f);
                const float keepP  = std::clamp(inst.inst1.z, 0.f, 1.f) * (1.f - 0.75f * distT);
                if (hash01 > keepP) {
                    continue;
                }
                const float nearFade = 1.f - SmoothStep(nearDist, nearEnd, dist);
                if (nearFade > 0.02f) {
                    GpuVegetationInstance vis = inst;
                    vis.inst1.z               = nearFade;
                    out.push_back(vis);
                }
            }
        }
    }

    void VegetationCellManager::CullInstancesCpu(const std::vector<GpuVegetationInstance> &candidates,
                                                 const VegetationFrustumPlanes            &frustum,
                                                 const Vector3                            &cameraPos,
                                                 const VegetationRenderConfig             &config,
                                                 std::vector<GpuVegetationInstance>       &outNear,
                                                 std::vector<GpuVegetationInstance>       &outFar)
    {
        outNear.clear();
        outFar.clear();
        if (candidates.empty()) {
            return;
        }

        const float nearDist = std::max(config.nearTierDistance, 1.f);
        const float farDist  = std::max(config.farTierDistance, nearDist + 1.f);
        const float maxDist  = std::max(config.maxDrawDistance, farDist + 1.f);
        const float fadeW    = std::max(config.fadeWidth, 1.f);
        const float maxHBase = std::max(config.maxVegetationHeight, 0.5f);
        const float nearEnd  = nearDist + fadeW;
        const float farStart = std::max(0.f, nearDist - fadeW * 0.25f);

        outNear.reserve(candidates.size());
        outFar.reserve(candidates.size() / 2u + 16u);

        for (const auto &inst : candidates) {
            const Vector3 pos(inst.inst0.x, inst.inst0.y, inst.inst0.z);
            const float   scale = std::max(inst.inst0.w, 0.05f);
            const float   dx    = pos.x - cameraPos.x;
            const float   dy    = pos.y - cameraPos.y;
            const float   dz    = pos.z - cameraPos.z;
            const float   dist  = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (dist >= maxDist) {
                continue;
            }

            const float   maxH = maxHBase * scale;
            const float   rad  = std::max(0.8f * scale, 0.5f);
            const Vector3 bMin(pos.x - rad, pos.y - 0.5f, pos.z - rad);
            const Vector3 bMax(pos.x + rad, pos.y + maxH, pos.z + rad);
            if (!AabbIntersectsVegetationFrustum(frustum, bMin, bMax)) {
                continue;
            }

            const float hash01 = std::clamp(inst.inst1.w, 0.f, 1.f);
            const float distT  = std::clamp((dist - nearDist) / std::max(maxDist - nearDist, 1.f), 0.f, 1.f);
            const float keepP  = std::clamp(inst.inst1.z, 0.f, 1.f) * (1.f - 0.75f * distT);
            if (hash01 > keepP) {
                continue;
            }

            if (dist < nearEnd) {
                const float nearFade = 1.f - SmoothStep(nearDist, nearEnd, dist);
                if (nearFade > 0.02f) {
                    GpuVegetationInstance vis = inst;
                    vis.inst1.z               = nearFade;
                    outNear.push_back(vis);
                }
            }

            if (dist >= farStart) {
                const float farIn   = SmoothStep(farStart, nearEnd, dist);
                const float farOut  = 1.f - SmoothStep(farDist, maxDist, dist);
                const float farFade = farIn * farOut;
                if (farFade > 0.02f) {
                    GpuVegetationInstance vis = inst;
                    vis.inst1.z               = farFade;
                    outFar.push_back(vis);
                }
            }
        }
    }

} // namespace sky::vegetation
