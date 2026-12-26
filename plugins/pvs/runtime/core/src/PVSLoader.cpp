//
// Created by Zach Lee on 2026/2/23.
//

#include <pvs/PVSLoader.h>

namespace sky {

    void PVSSector::Save(BinaryOutputArchive &bin) const
    {
        if (version != CURRENT_VERSION || cells.size() > MAX_CELLS || chunks.size() > MAX_CHUNKS || chunkSize > MAX_CHUNK_SIZE ||
            static_cast<uint64_t>(chunks.size()) * chunkSize > MAX_TOTAL_BYTES || (!chunks.empty() && chunkSize == 0)) {
            bin.Invalidate();
            return;
        }
        for (const auto &chunk : chunks) {
            if (chunkSize > 0 && chunk.storage == nullptr) {
                bin.Invalidate();
                return;
            }
        }

        bin.SaveValue(version);
        bin.SaveValue(chunkSize);

        bin.SaveValue(static_cast<uint32_t>(cells.size()));
        if (!cells.empty()) {
            bin.SaveValue(reinterpret_cast<const char *>(cells.data()), static_cast<uint32_t>(cells.size() * sizeof(PVSCell)));
        }

        bin.SaveValue(static_cast<uint32_t>(chunks.size()));
        for (const auto &chunk : chunks) {
            if (chunkSize > 0) {
                bin.SaveValue(reinterpret_cast<const char *>(chunk.storage.get()), chunkSize);
            }
        }
    }

    void PVSSector::Load(BinaryInputArchive &bin)
    {
        PVSSector candidate;
        bin.LoadValue(candidate.version);
        bin.LoadValue(candidate.chunkSize);
        if (!bin.IsValid() || candidate.version != CURRENT_VERSION || candidate.chunkSize > MAX_CHUNK_SIZE) {
            bin.Invalidate();
            return;
        }

        uint32_t cellCount = 0;
        if (!bin.LoadCheckedCount(cellCount, MAX_CELLS, sizeof(PVSCell))) {
            return;
        }
        candidate.cells.resize(cellCount);
        if (cellCount > 0) {
            bin.LoadValue(reinterpret_cast<char *>(candidate.cells.data()), static_cast<uint32_t>(cellCount * sizeof(PVSCell)));
        }
        if (!bin.IsValid()) {
            return;
        }

        uint32_t chunkCount = 0;
        if (!bin.LoadCheckedCount(chunkCount, MAX_CHUNKS, candidate.chunkSize)) {
            return;
        }
        const uint64_t totalChunkBytes = static_cast<uint64_t>(chunkCount) * candidate.chunkSize;
        if ((chunkCount > 0 && candidate.chunkSize == 0) || totalChunkBytes > MAX_TOTAL_BYTES) {
            bin.Invalidate();
            return;
        }
        candidate.chunks.resize(chunkCount);
        for (uint32_t i = 0; i < chunkCount; ++i) {
            candidate.chunks[i].storage = std::make_unique<uint8_t[]>(candidate.chunkSize);
            bin.LoadValue(reinterpret_cast<char *>(candidate.chunks[i].storage.get()), candidate.chunkSize);
            if (!bin.IsValid()) {
                return;
            }
        }

        for (const auto &cell : candidate.cells) {
            if (cell.chunkIndex == static_cast<uint16_t>(~0)) {
                continue;
            }
            if (cell.chunkIndex >= chunkCount || cell.dataOffset >= candidate.chunkSize) {
                bin.Invalidate();
                return;
            }
        }

        *this = std::move(candidate);
    }

    void PVSLoader::Update(const Vector3 &pos)
    {
        auto newCoord = config.CalculateSectorCoordByWorldPosition(pos);
        if (newCoord == currentSectorCoord && !loadedSectors.empty()) {
            return;
        }
        currentSectorCoord = newCoord;

        const int32_t loadRadius   = streamingConfig.loadRadius;
        const int32_t unloadRadius = loadRadius + streamingConfig.unloadMargin;

        // Unload sectors beyond unload radius (hysteresis prevents thrashing)
        for (auto it = loadedSectors.begin(); it != loadedSectors.end();) {
            if (SectorDistance(it->first, currentSectorCoord) > unloadRadius) {
                it = loadedSectors.erase(it);
            } else {
                ++it;
            }
        }

        // Stream in sectors within load radius (2D)
        for (int32_t x = currentSectorCoord.x - loadRadius; x <= currentSectorCoord.x + loadRadius; ++x) {
            for (int32_t y = currentSectorCoord.y - loadRadius; y <= currentSectorCoord.y + loadRadius; ++y) {
                PVSSectorCoord coord{x, y};
                if (!IsSectorLoaded(coord)) {
                    LoadSector(coord);
                }
            }
        }
    }

    const PVSSector *PVSLoader::FindSector(const PVSSectorCoord &coord) const
    {
        auto it = loadedSectors.find(coord);
        return it != loadedSectors.end() ? &it->second : nullptr;
    }

    const uint8_t *PVSLoader::QueryVisibility(const PVSCellCoord &cellCoord) const
    {
        // Resolve the sector that actually contains the cell so streamed neighbor sectors can be queried.
        const auto       sectorCoord = config.CalculateSectorCoordByCellCoord(cellCoord);
        const PVSSector *sector      = FindSector(sectorCoord);
        if (sector == nullptr) {
            return nullptr;
        }

        const uint32_t cellIndex = config.CalculateCellIndexInSector(cellCoord);
        if (cellIndex >= sector->cells.size()) {
            return nullptr;
        }

        const auto &cell = sector->cells[cellIndex];
        if (cell.chunkIndex >= sector->chunks.size() || sector->chunks[cell.chunkIndex].storage == nullptr ||
            cell.dataOffset >= sector->chunkSize) {
            return nullptr;
        }

        return sector->chunks[cell.chunkIndex].storage.get() + cell.dataOffset;
    }

    bool PVSLoader::IsSectorLoaded(const PVSSectorCoord &coord) const
    {
        return loadedSectors.count(coord) > 0;
    }

    void PVSLoader::LoadSector(const PVSSectorCoord &coord)
    {
        if (sectorProvider != nullptr) {
            PVSSector sector;

            if (sectorProvider->LoadSector(coord, sector)) {
                if (cellDataSize == 0 && config.cellsPerChunk > 0) {
                    cellDataSize = sector.chunkSize / config.cellsPerChunk;
                }
                loadedSectors.emplace(coord, std::move(sector));
            } else {
                // Record the miss but keep streaming; the update must not fail.
                ++missingSectorCount;
            }
        }
    }

    void PVSLoader::UnloadSector(const PVSSectorCoord &coord)
    {
        loadedSectors.erase(coord);
    }

} // namespace sky