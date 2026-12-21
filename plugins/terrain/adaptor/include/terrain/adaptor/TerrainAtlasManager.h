//
// Created on 2026/12/21.
//

#pragma once

#include <core/math/Vector4.h>
#include <terrain/TerrainRenderSink.h>
#include <terrain/adaptor/TerrainClipmap.h>

#include <cstdint>
#include <map>
#include <vector>

namespace sky::terrain {

    struct TerrainAtlasSlot {
        uint32_t slotIndex  = UINT32_MAX;
        uint32_t lod        = 0u;
        uint32_t originX    = 0u;
        uint32_t originY    = 0u;
        uint32_t cellSize   = 0u;
        float    minHeight  = 0.f;
        float    maxHeight  = 0.f;
        bool     uploaded   = false;
    };

    struct TerrainPendingAtlasUpload {
        TerrainTileCoord     coord;
        uint32_t             lod      = 0u;
        uint32_t             originX  = 0u;
        uint32_t             originY  = 0u;
        uint32_t             cellSize = 0u;
        std::vector<float>   heights;
        std::vector<uint8_t> splatRgba;
    };

    // Pure-CPU per-LOD atlas slot manager, open-addressing GPU tile table builder, and CPU-fallback block culler.
    class TerrainAtlasManager {
    public:
        static constexpr uint32_t kDefaultAtlasSize = 1024u;
        static constexpr uint32_t kMaxLodLayers     = 8u;

        void Configure(const TerrainMeta &inMeta, uint32_t inAtlasWidth = kDefaultAtlasSize, uint32_t inAtlasHeight = kDefaultAtlasSize);
        void Reset();

        bool AllocateOrUpdate(const TerrainRenderTileLodData &tile);
        bool Release(const TerrainTileLodRef &ref);

        bool HasSlot(const TerrainTileCoord &coord, uint32_t lod) const;
        bool GetSlot(const TerrainTileCoord &coord, uint32_t lod, TerrainAtlasSlot &outSlot) const;

        uint32_t GetAtlasWidth() const noexcept { return atlasWidth; }
        uint32_t GetAtlasHeight() const noexcept { return atlasHeight; }
        uint32_t GetLodCount() const noexcept { return lodCount; }
        uint32_t GetSlotCapacity(uint32_t lod) const noexcept;
        uint32_t GetFreeSlotCount(uint32_t lod) const noexcept;
        uint32_t GetResidentCount() const noexcept { return static_cast<uint32_t>(activeSlots.size()); }
        uint32_t GetPendingUploadCount() const noexcept { return static_cast<uint32_t>(pendingUploads.size()); }
        bool     HasPendingUploads() const noexcept { return !pendingUploads.empty(); }
        bool     IsTileTableDirty() const noexcept { return tileTableDirty; }

        const TerrainMeta &GetMeta() const noexcept { return meta; }

        // Drains up to maxCount pending atlas uploads (coarsest LOD first when throttled) and marks those slots uploaded.
        std::vector<TerrainPendingAtlasUpload> ConsumePendingUploads(uint32_t maxCount = UINT32_MAX);

        // Packs resident (coord, lod) slots into a power-of-two open-addressing hash table (3 x Vector4 per entry).
        void BuildGpuTileTable(std::vector<Vector4> &outTable, uint32_t &outCapacity, bool onlyUploaded = false);

        // CPU fallback mirror of TerrainCull.slang: filters candidate clipmap blocks by tile residency & 6-plane frustum.
        void CullBlocksCpu(const std::vector<GpuTerrainBlockInstance> &candidates,
                           const TerrainFrustumPlanes                 &frustum,
                           float                                       skirtDepth,
                           std::vector<GpuTerrainBlockInstance>       &outVisible,
                           bool                                        onlyUploaded = false) const;

        static uint32_t HashTileLod(int32_t tx, int32_t tz, uint32_t lod, uint32_t mask) noexcept;

    private:
        struct SlotKey {
            TerrainTileCoord coord;
            uint32_t         lod = 0u;
            bool             operator<(const SlotKey &rhs) const
            {
                if (coord != rhs.coord) {
                    return coord < rhs.coord;
                }
                return lod < rhs.lod;
            }
        };

        struct LodPool {
            uint32_t              cellSize = 0u;
            uint32_t              cols     = 0u;
            uint32_t              rows     = 0u;
            std::vector<uint32_t> freeSlots;
        };

        bool LookupAnyResidentBounds(int32_t tx, int32_t tz, uint32_t preferredLod, bool onlyUploaded, float &outMinY, float &outMaxY) const;
        void SynthesizeDefaultSplat(const TerrainRenderTileLodData &tile, std::vector<uint8_t> &outSplat) const;

        TerrainMeta                            meta;
        uint32_t                               atlasWidth     = kDefaultAtlasSize;
        uint32_t                               atlasHeight    = kDefaultAtlasSize;
        uint32_t                               lodCount       = 1u;
        bool                                   tileTableDirty = true;
        std::vector<LodPool>                   lodPools;
        std::map<SlotKey, TerrainAtlasSlot>    activeSlots;
        std::vector<TerrainPendingAtlasUpload> pendingUploads;
    };

} // namespace sky::terrain
