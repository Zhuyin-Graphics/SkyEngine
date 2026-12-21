//
// Created on 2026/12/21.
//

#include <terrain/adaptor/TerrainAtlasManager.h>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>

namespace sky::terrain {

    uint32_t TerrainAtlasManager::HashTileLod(int32_t tx, int32_t tz, uint32_t lod, uint32_t mask) noexcept
    {
        uint32_t h = (static_cast<uint32_t>(tx) * 73856093u) ^ (static_cast<uint32_t>(tz) * 19349663u) ^ (lod * 83492791u);
        h ^= (h >> 16u);
        return h & mask;
    }

    void TerrainAtlasManager::Configure(const TerrainMeta &inMeta, uint32_t inAtlasWidth, uint32_t inAtlasHeight)
    {
        meta        = inMeta;
        lodCount    = std::clamp(meta.lodCount > 0u ? meta.lodCount : 1u, 1u, kMaxLodLayers);
        const uint32_t minAtlasDim = std::max(meta.GetLodVertexSize(0u), 64u);
        atlasWidth  = std::max(inAtlasWidth, minAtlasDim);
        atlasHeight = std::max(inAtlasHeight, minAtlasDim);
        Reset();
    }

    void TerrainAtlasManager::Reset()
    {
        activeSlots.clear();
        pendingUploads.clear();
        lodPools.clear();
        lodPools.resize(lodCount);

        for (uint32_t lod = 0u; lod < lodCount; ++lod) {
            auto          &pool     = lodPools[lod];
            const uint32_t cellSize = std::max(2u, meta.GetLodVertexSize(lod));
            pool.cellSize           = cellSize;
            pool.cols               = atlasWidth / cellSize;
            pool.rows               = atlasHeight / cellSize;
            const uint32_t cap      = pool.cols * pool.rows;
            pool.freeSlots.resize(cap);
            for (uint32_t i = 0u; i < cap; ++i) {
                // LIFO stack: pop lowest slot index first for deterministic testing.
                pool.freeSlots[i] = cap - 1u - i;
            }
        }
        tileTableDirty = true;
    }

    uint32_t TerrainAtlasManager::GetSlotCapacity(uint32_t lod) const noexcept
    {
        if (lod >= lodPools.size()) {
            return 0u;
        }
        return lodPools[lod].cols * lodPools[lod].rows;
    }

    uint32_t TerrainAtlasManager::GetFreeSlotCount(uint32_t lod) const noexcept
    {
        if (lod >= lodPools.size()) {
            return 0u;
        }
        return static_cast<uint32_t>(lodPools[lod].freeSlots.size());
    }

    void TerrainAtlasManager::SynthesizeDefaultSplat(const TerrainRenderTileLodData &tile, std::vector<uint8_t> &outSplat) const
    {
        const uint32_t n       = tile.vertexSize;
        const size_t   count   = static_cast<size_t>(n) * n;
        const float    step    = meta.resolution * static_cast<float>(1u << tile.lod);
        const float    hScale  = std::max(meta.heightScale, 1.f);
        const float    hOffset = meta.heightOffset;
        outSplat.resize(count * 4u);

        for (uint32_t z = 0u; z < n; ++z) {
            for (uint32_t x = 0u; x < n; ++x) {
                const size_t idx = static_cast<size_t>(z) * n + x;
                const float  h   = tile.heights[idx];
                const float  hL  = tile.heights[static_cast<size_t>(z) * n + (x > 0u ? x - 1u : 0u)];
                const float  hR  = tile.heights[static_cast<size_t>(z) * n + (x + 1u < n ? x + 1u : n - 1u)];
                const float  hD  = tile.heights[static_cast<size_t>(z > 0u ? z - 1u : 0u) * n + x];
                const float  hU  = tile.heights[static_cast<size_t>(z + 1u < n ? z + 1u : n - 1u) * n + x];
                const float  dx  = (hR - hL) / std::max((x > 0u && x + 1u < n) ? 2.f * step : step, 1e-3f);
                const float  dz  = (hU - hD) / std::max((z > 0u && z + 1u < n) ? 2.f * step : step, 1e-3f);
                const float  ny  = 1.f / std::sqrt(dx * dx + dz * dz + 1.f);

                const float hNorm = std::clamp((h - hOffset) / hScale, 0.f, 1.f);
                float       wSnow = std::clamp((hNorm - 0.62f) / 0.22f, 0.f, 1.f) * std::clamp((ny - 0.55f) / 0.25f, 0.f, 1.f);
                float       wRock = std::clamp((0.86f - ny) / 0.30f, 0.f, 1.f);
                float       wDirt = std::clamp(1.f - std::fabs(hNorm - 0.42f) / 0.22f, 0.f, 1.f) * (1.f - wRock);
                float       wGrass = std::max(0.f, 1.f - wSnow - wRock - wDirt);
                const float sum    = wGrass + wDirt + wRock + wSnow;
                const float inv    = sum > 1e-5f ? (255.f / sum) : 0.f;

                outSplat[idx * 4u + 0u] = static_cast<uint8_t>(std::clamp(wGrass * inv, 0.f, 255.f));
                outSplat[idx * 4u + 1u] = static_cast<uint8_t>(std::clamp(wDirt * inv, 0.f, 255.f));
                outSplat[idx * 4u + 2u] = static_cast<uint8_t>(std::clamp(wRock * inv, 0.f, 255.f));
                outSplat[idx * 4u + 3u] = static_cast<uint8_t>(std::clamp(wSnow * inv, 0.f, 255.f));
            }
        }
    }

    bool TerrainAtlasManager::AllocateOrUpdate(const TerrainRenderTileLodData &tile)
    {
        if (tile.lod >= lodPools.size()) {
            return false;
        }
        auto &pool = lodPools[tile.lod];
        if (tile.vertexSize != pool.cellSize || tile.heights.size() < static_cast<size_t>(pool.cellSize) * pool.cellSize) {
            return false;
        }

        const SlotKey key{tile.coord, tile.lod};
        auto          it = activeSlots.find(key);
        TerrainAtlasSlot slot;
        if (it != activeSlots.end()) {
            slot           = it->second;
            slot.minHeight = tile.minHeight;
            slot.maxHeight = tile.maxHeight;
            it->second     = slot;
        } else {
            if (pool.freeSlots.empty() || pool.cols == 0u) {
                return false;
            }
            const uint32_t slotIdx = pool.freeSlots.back();
            pool.freeSlots.pop_back();
            slot.slotIndex = slotIdx;
            slot.lod       = tile.lod;
            slot.originX   = (slotIdx % pool.cols) * pool.cellSize;
            slot.originY   = (slotIdx / pool.cols) * pool.cellSize;
            slot.cellSize  = pool.cellSize;
            slot.minHeight = tile.minHeight;
            slot.maxHeight = tile.maxHeight;
            slot.uploaded  = false;
            activeSlots.emplace(key, slot);
        }

        // Deduplicate any stale queued upload for the same (coord, lod) before enqueuing the fresh payload.
        std::erase_if(pendingUploads, [&](const TerrainPendingAtlasUpload &u) { return u.coord == tile.coord && u.lod == tile.lod; });

        TerrainPendingAtlasUpload upload;
        upload.coord    = tile.coord;
        upload.lod      = tile.lod;
        upload.originX  = slot.originX;
        upload.originY  = slot.originY;
        upload.cellSize = slot.cellSize;
        upload.heights.assign(tile.heights.begin(), tile.heights.begin() + static_cast<ptrdiff_t>(pool.cellSize * pool.cellSize));
        const size_t expectedSplat = static_cast<size_t>(pool.cellSize) * pool.cellSize * 4u;
        if (tile.splatRgba.size() >= expectedSplat) {
            upload.splatRgba.assign(tile.splatRgba.begin(), tile.splatRgba.begin() + static_cast<ptrdiff_t>(expectedSplat));
        } else {
            SynthesizeDefaultSplat(tile, upload.splatRgba);
        }
        pendingUploads.push_back(std::move(upload));
        tileTableDirty = true;
        return true;
    }

    bool TerrainAtlasManager::Release(const TerrainTileLodRef &ref)
    {
        const SlotKey key{ref.coord, ref.lod};
        const auto    it = activeSlots.find(key);
        if (it == activeSlots.end()) {
            return false;
        }
        const uint32_t slotIdx = it->second.slotIndex;
        activeSlots.erase(it);
        if (ref.lod < lodPools.size()) {
            lodPools[ref.lod].freeSlots.push_back(slotIdx);
        }
        // Drop any stale pending uploads for this released entry.
        std::erase_if(pendingUploads, [&](const TerrainPendingAtlasUpload &u) { return u.coord == ref.coord && u.lod == ref.lod; });
        tileTableDirty = true;
        return true;
    }

    bool TerrainAtlasManager::HasSlot(const TerrainTileCoord &coord, uint32_t lod) const
    {
        return activeSlots.contains(SlotKey{coord, lod});
    }

    bool TerrainAtlasManager::GetSlot(const TerrainTileCoord &coord, uint32_t lod, TerrainAtlasSlot &outSlot) const
    {
        const auto it = activeSlots.find(SlotKey{coord, lod});
        if (it == activeSlots.end()) {
            return false;
        }
        outSlot = it->second;
        return true;
    }

    std::vector<TerrainPendingAtlasUpload> TerrainAtlasManager::ConsumePendingUploads(uint32_t maxCount)
    {
        std::vector<TerrainPendingAtlasUpload> out;
        if (pendingUploads.empty() || maxCount == 0u) {
            return out;
        }
        if (pendingUploads.size() <= maxCount) {
            out.swap(pendingUploads);
        } else {
            // Prioritize coarser LODs first so distant horizon coverage populates immediately during large-world streaming.
            std::stable_sort(pendingUploads.begin(), pendingUploads.end(),
                             [](const TerrainPendingAtlasUpload &a, const TerrainPendingAtlasUpload &b) { return a.lod > b.lod; });
            out.reserve(maxCount);
            auto split = pendingUploads.begin() + static_cast<ptrdiff_t>(maxCount);
            std::move(pendingUploads.begin(), split, std::back_inserter(out));
            pendingUploads.erase(pendingUploads.begin(), split);
        }
        for (const auto &u : out) {
            if (auto it = activeSlots.find(SlotKey{u.coord, u.lod}); it != activeSlots.end()) {
                it->second.uploaded = true;
            }
        }
        tileTableDirty = true;
        return out;
    }

    void TerrainAtlasManager::BuildGpuTileTable(std::vector<Vector4> &outTable, uint32_t &outCapacity, bool onlyUploaded)
    {
        size_t activeCount = 0u;
        for (const auto &[key, slot] : activeSlots) {
            if (!onlyUploaded || slot.uploaded) {
                ++activeCount;
            }
        }
        uint32_t capacity = 256u;
        while (capacity < activeCount * 2u + 16u && capacity < (1u << 20u)) {
            capacity <<= 1u;
        }
        outCapacity = capacity;
        outTable.assign(static_cast<size_t>(capacity) * 3u, Vector4(0.f, 0.f, 0.f, 0.f));

        const uint32_t mask = capacity - 1u;
        for (const auto &[key, slot] : activeSlots) {
            if (onlyUploaded && !slot.uploaded) {
                continue;
            }
            uint32_t idx = HashTileLod(key.coord.x, key.coord.y, key.lod, mask);
            for (uint32_t probe = 0u; probe < capacity; ++probe) {
                const uint32_t cur  = (idx + probe) & mask;
                const size_t   base = static_cast<size_t>(cur) * 3u;
                if (outTable[base].w < 0.5f) {
                    outTable[base + 0u] = Vector4(static_cast<float>(key.coord.x), static_cast<float>(key.coord.y),
                                                  static_cast<float>(key.lod), 1.f);
                    outTable[base + 1u] = Vector4(static_cast<float>(slot.originX), static_cast<float>(slot.originY),
                                                  static_cast<float>(slot.cellSize), 0.f);
                    outTable[base + 2u] = Vector4(slot.minHeight, slot.maxHeight, 0.f, 0.f);
                    break;
                }
            }
        }
        tileTableDirty = false;
    }

    bool TerrainAtlasManager::LookupAnyResidentBounds(int32_t  tx,
                                                      int32_t  tz,
                                                      uint32_t preferredLod,
                                                      bool     onlyUploaded,
                                                      float   &outMinY,
                                                      float   &outMaxY) const
    {
        const TerrainTileCoord coord{tx, tz};
        const uint32_t         clamped = std::min(preferredLod, lodCount > 0u ? lodCount - 1u : 0u);
        const auto             tryLod  = [&](uint32_t lod) -> bool {
            if (const auto it = activeSlots.find(SlotKey{coord, lod}); it != activeSlots.end()) {
                if (onlyUploaded && !it->second.uploaded) {
                    return false;
                }
                outMinY = it->second.minHeight;
                outMaxY = it->second.maxHeight;
                return true;
            }
            return false;
        };
        if (tryLod(clamped)) {
            return true;
        }
        for (uint32_t d = 1u; d < lodCount; ++d) {
            if (clamped >= d && tryLod(clamped - d)) {
                return true;
            }
            if (clamped + d < lodCount && tryLod(clamped + d)) {
                return true;
            }
        }
        return false;
    }

    void TerrainAtlasManager::CullBlocksCpu(const std::vector<GpuTerrainBlockInstance> &candidates,
                                            const TerrainFrustumPlanes                 &frustum,
                                            float                                       skirtDepth,
                                            std::vector<GpuTerrainBlockInstance>       &outVisible,
                                            bool                                        onlyUploaded) const
    {
        outVisible.clear();
        if (activeSlots.empty() || candidates.empty()) {
            return;
        }
        const float tileWorld = std::max(meta.GetTileWorldSize(), 1e-3f);
        outVisible.reserve(candidates.size());

        for (const auto &inst : candidates) {
            const float    ringHalf   = inst.b1.z;
            const float    blockWorld = ringHalf * 0.25f;
            const float    minX       = inst.b0.x;
            const float    minZ       = inst.b0.y;
            const float    maxX       = minX + blockWorld;
            const float    maxZ       = minZ + blockWorld;

            const int32_t  minTx        = static_cast<int32_t>(std::floor((minX - meta.origin.x) / tileWorld));
            const int32_t  maxTx        = static_cast<int32_t>(std::floor((maxX - 1e-3f - meta.origin.x) / tileWorld));
            const int32_t  minTz        = static_cast<int32_t>(std::floor((minZ - meta.origin.z) / tileWorld));
            const int32_t  maxTz        = static_cast<int32_t>(std::floor((maxZ - 1e-3f - meta.origin.z) / tileWorld));
            const uint32_t preferredLod = static_cast<uint32_t>(std::max(0.f, inst.b1.w + 0.5f));

            bool  anyResident = false;
            float minY        = std::numeric_limits<float>::max();
            float maxY        = std::numeric_limits<float>::lowest();

            const int32_t rawSpanX = std::max(0, maxTx - minTx);
            const int32_t rawSpanZ = std::max(0, maxTz - minTz);
            const int32_t stepX    = std::max(1, (rawSpanX + 16) / 16);
            const int32_t stepZ    = std::max(1, (rawSpanZ + 16) / 16);
            for (int32_t tz = minTz; tz <= maxTz; tz += stepZ) {
                for (int32_t tx = minTx; tx <= maxTx; tx += stepX) {
                    float tMin = 0.f;
                    float tMax = 0.f;
                    if (LookupAnyResidentBounds(tx, tz, preferredLod, onlyUploaded, tMin, tMax)) {
                        anyResident = true;
                        minY        = std::min(minY, tMin);
                        maxY        = std::max(maxY, tMax);
                    }
                }
            }
            if (!anyResident) {
                continue;
            }
            const Vector3 aabbMin(minX, minY - std::max(0.f, skirtDepth), minZ);
            const Vector3 aabbMax(maxX, maxY + 1.f, maxZ);
            if (!AabbIntersectsTerrainFrustum(frustum, aabbMin, aabbMax)) {
                continue;
            }
            outVisible.push_back(inst);
        }
    }

} // namespace sky::terrain
