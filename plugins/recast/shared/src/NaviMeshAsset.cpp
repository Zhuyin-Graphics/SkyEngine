//
// Created on 2026/09/21.
//

#include <navigation/NaviMeshAsset.h>

#include <navigation/NaviMeshFactory.h>

#include <framework/asset/AssetBulkCodec.h>
#include <framework/serialization/BinaryArchive.h>
#include <framework/serialization/SerializationContext.h>

#include <cmath>
#include <set>
#include <tuple>
#include <utility>

namespace sky::ai {

    namespace {
        constexpr uint32_t MAX_ASSET_TILES     = 65536;
        constexpr uint32_t MAX_OFFMESH_LINKS   = 65536;
        constexpr uint64_t TILE_ENTRY_BYTES    = sizeof(int32_t) * 2 + sizeof(uint32_t) + sizeof(uint64_t) * 2;
        constexpr uint64_t OFFMESH_LINK_BYTES  = sizeof(float) * 7 + sizeof(uint8_t) * 2 + sizeof(uint16_t) + sizeof(uint32_t);
        constexpr uint64_t TRAILING_FIXED_BYTES = sizeof(uint64_t) * 2 + sizeof(uint32_t);

        using TileIdentity = std::tuple<int32_t, int32_t, uint32_t>;

        bool ValidModeRaw(uint32_t raw)
        {
            return raw < static_cast<uint32_t>(NaviMeshExportMode::END);
        }

        bool ValidOffMeshLink(const NaviOffMeshLink &link)
        {
            return std::isfinite(link.start.x) && std::isfinite(link.start.y) && std::isfinite(link.start.z) &&
                   std::isfinite(link.end.x) && std::isfinite(link.end.y) && std::isfinite(link.end.z) &&
                   std::isfinite(link.radius) && link.radius > 0.f && IsValidNaviArea(link.area);
        }

        bool CanSave(const NaviMeshData &data)
        {
            if (!ValidModeRaw(static_cast<uint32_t>(data.mode)) ||
                data.params.version != NaviMeshBuildParams::CURRENT_VERSION ||
                data.tileTable.size() > MAX_ASSET_TILES || data.offMeshLinks.size() > MAX_OFFMESH_LINKS) {
                return false;
            }
            if (data.params.maxTiles == 0 || data.params.maxTiles > (1U << 20) ||
                data.params.tileVoxels < 0 || data.params.tileVoxels > 255) {
                return false;
            }
            for (const auto &link : data.offMeshLinks) {
                if (!ValidOffMeshLink(link)) {
                    return false;
                }
            }
            std::set<TileIdentity> seen;
            for (const auto &entry : data.tileTable) {
                if (!seen.emplace(entry.tx, entry.ty, entry.layer).second) {
                    return false;
                }
            }
            return true;
        }
    } // namespace

    bool NaviMeshData::ValidateBulk(uint64_t bulkSize) const
    {
        if (!CanSave(*this)) {
            return false;
        }
        if (!BulkSliceFits(fullDataOffset, fullDataSize, bulkSize)) {
            return false;
        }
        for (const auto &entry : tileTable) {
            if (!BulkSliceFits(entry.bulkOffset, entry.bulkSize, bulkSize)) {
                return false;
            }
        }
        return true;
    }

    bool PackNaviMeshBulk(NaviMeshData &data, std::vector<uint8_t> &outBulk)
    {
        outBulk.clear();
        data.tileTable.clear();
        data.fullDataOffset = 0;
        data.fullDataSize   = 0;
        data.params.version = NaviMeshBuildParams::CURRENT_VERSION;

        if (!ValidModeRaw(static_cast<uint32_t>(data.mode))) {
            return false;
        }

        if (data.mode == NaviMeshExportMode::Tiled) {
            if (data.tiles.size() > MAX_ASSET_TILES) {
                return false;
            }
            std::set<TileIdentity> seen;
            data.tileTable.reserve(data.tiles.size());
            for (const auto &tile : data.tiles) {
                if (!seen.emplace(tile.tx, tile.ty, tile.layer).second) {
                    outBulk.clear();
                    data.tileTable.clear();
                    return false;
                }
                NaviMeshTileBulkEntry entry;
                entry.tx    = tile.tx;
                entry.ty    = tile.ty;
                entry.layer = tile.layer;
                if (!AppendBulkBytes(outBulk, tile.data, entry.bulkOffset, entry.bulkSize)) {
                    outBulk.clear();
                    data.tileTable.clear();
                    return false;
                }
                data.tileTable.push_back(entry);
            }
        } else {
            if (!AppendBulkBytes(outBulk, data.fullData, data.fullDataOffset, data.fullDataSize)) {
                outBulk.clear();
                return false;
            }
        }

        data.tiles.clear();
        data.fullData.clear();
        return data.ValidateBulk(outBulk.size());
    }

    bool ReadNaviMeshTileFromBulk(const AssetBase &asset, const NaviMeshTileBulkEntry &entry, NaviMeshTilePayload &outTile)
    {
        NaviMeshTilePayload decoded;
        decoded.tx    = entry.tx;
        decoded.ty    = entry.ty;
        decoded.layer = entry.layer;
        if (!ReadBulkExact(asset, entry.bulkOffset, entry.bulkSize, decoded.data)) {
            return false;
        }
        outTile = std::move(decoded);
        return true;
    }

    bool MaterializeNaviMeshDataFromBulk(const AssetBase &asset, const NaviMeshData &header, NaviMeshData &outData)
    {
        NaviMeshData result;
        result.mode           = header.mode;
        result.params         = header.params;
        result.tileTable      = header.tileTable;
        result.fullDataOffset = header.fullDataOffset;
        result.fullDataSize   = header.fullDataSize;
        result.offMeshLinks   = header.offMeshLinks;

        if (header.mode == NaviMeshExportMode::Tiled) {
            if (!header.tileTable.empty()) {
                result.tiles.reserve(header.tileTable.size());
                for (const auto &entry : header.tileTable) {
                    NaviMeshTilePayload tile;
                    if (!ReadNaviMeshTileFromBulk(asset, entry, tile)) {
                        return false;
                    }
                    result.tiles.push_back(std::move(tile));
                }
            } else {
                result.tiles = header.tiles;
            }
        } else {
            if (header.fullDataSize > 0) {
                if (!ReadBulkExact(asset, header.fullDataOffset, header.fullDataSize, result.fullData)) {
                    return false;
                }
            } else {
                result.fullData = header.fullData;
            }
        }

        outData = std::move(result);
        return true;
    }

    void NaviMeshData::Save(BinaryOutputArchive &archive) const
    {
        if (!CanSave(*this)) {
            archive.Invalidate();
            return;
        }
        archive.SaveValue(static_cast<uint32_t>(mode));
        archive.SaveValue(params.version);

        archive.SaveValue(params.agent.height);
        archive.SaveValue(params.agent.radius);
        archive.SaveValue(params.agent.maxSlope);
        archive.SaveValue(params.agent.maxClimb);

        archive.SaveValue(params.resolution.cellSize);
        archive.SaveValue(params.resolution.cellHeight);
        archive.SaveValue(params.resolution.tileSize);

        archive.SaveValue(params.maxSimplificationError);
        archive.SaveValue(params.borderSize);

        SaveVec3(archive, params.bounds.min);
        SaveVec3(archive, params.bounds.max);

        archive.SaveValue(params.tileVoxels);
        archive.SaveValue(params.maxTiles);

        archive.SaveValue(static_cast<uint32_t>(tileTable.size()));
        for (const auto &entry : tileTable) {
            archive.SaveValue(entry.tx);
            archive.SaveValue(entry.ty);
            archive.SaveValue(entry.layer);
            archive.SaveValue(entry.bulkOffset);
            archive.SaveValue(entry.bulkSize);
        }

        archive.SaveValue(fullDataOffset);
        archive.SaveValue(fullDataSize);

        archive.SaveValue(static_cast<uint32_t>(offMeshLinks.size()));
        for (const auto &link : offMeshLinks) {
            SaveVec3(archive, link.start);
            SaveVec3(archive, link.end);
            archive.SaveValue(link.radius);
            archive.SaveValue(static_cast<uint8_t>(link.bidirectional ? 1u : 0u));
            archive.SaveValue(static_cast<uint8_t>(link.area));
            archive.SaveValue(link.flags);
            archive.SaveValue(link.userId);
        }
    }

    void NaviMeshData::Load(BinaryInputArchive &archive)
    {
        NaviMeshData loaded;
        // Invalidate archive on failure without modifying caller's existing valid data.
        const auto fail = [&] { archive.Invalidate(); };

        uint32_t rawMode = 0;
        archive.LoadValue(rawMode);
        archive.LoadValue(loaded.params.version);
        if (!archive.IsValid() || !ValidModeRaw(rawMode) || loaded.params.version != NaviMeshBuildParams::CURRENT_VERSION) {
            fail();
            return;
        }
        loaded.mode = static_cast<NaviMeshExportMode>(rawMode);

        archive.LoadValue(loaded.params.agent.height);
        archive.LoadValue(loaded.params.agent.radius);
        archive.LoadValue(loaded.params.agent.maxSlope);
        archive.LoadValue(loaded.params.agent.maxClimb);

        archive.LoadValue(loaded.params.resolution.cellSize);
        archive.LoadValue(loaded.params.resolution.cellHeight);
        archive.LoadValue(loaded.params.resolution.tileSize);

        archive.LoadValue(loaded.params.maxSimplificationError);
        archive.LoadValue(loaded.params.borderSize);

        LoadVec3(archive, loaded.params.bounds.min);
        LoadVec3(archive, loaded.params.bounds.max);

        archive.LoadValue(loaded.params.tileVoxels);
        archive.LoadValue(loaded.params.maxTiles);
        if (!archive.IsValid() || loaded.params.tileVoxels < 0 || loaded.params.tileVoxels > 255 ||
            loaded.params.maxTiles == 0 || loaded.params.maxTiles > (1U << 20)) {
            fail();
            return;
        }

        uint32_t tileCount = 0;
        if (!archive.LoadCheckedCount(tileCount, MAX_ASSET_TILES, TILE_ENTRY_BYTES, TRAILING_FIXED_BYTES)) {
            return;
        }
        loaded.tileTable.resize(tileCount);
        std::set<TileIdentity> seen;
        for (uint32_t i = 0; i < tileCount; ++i) {
            auto &entry = loaded.tileTable[i];
            archive.LoadValue(entry.tx);
            archive.LoadValue(entry.ty);
            archive.LoadValue(entry.layer);
            archive.LoadValue(entry.bulkOffset);
            archive.LoadValue(entry.bulkSize);
            if (!archive.IsValid() || !seen.emplace(entry.tx, entry.ty, entry.layer).second) {
                fail();
                return;
            }
        }

        archive.LoadValue(loaded.fullDataOffset);
        archive.LoadValue(loaded.fullDataSize);
        if (!archive.IsValid()) {
            fail();
            return;
        }

        uint32_t linkCount = 0;
        if (!archive.LoadCheckedCount(linkCount, MAX_OFFMESH_LINKS, OFFMESH_LINK_BYTES)) {
            return;
        }
        loaded.offMeshLinks.resize(linkCount);
        for (uint32_t i = 0; i < linkCount; ++i) {
            auto   &link     = loaded.offMeshLinks[i];
            uint8_t rawBidir = 0;
            uint8_t rawArea  = 0;
            LoadVec3(archive, link.start);
            LoadVec3(archive, link.end);
            archive.LoadValue(link.radius);
            archive.LoadValue(rawBidir);
            archive.LoadValue(rawArea);
            archive.LoadValue(link.flags);
            archive.LoadValue(link.userId);
            if (!archive.IsValid() || rawBidir > 1 || rawArea >= static_cast<uint8_t>(NaviAreaType::END)) {
                fail();
                return;
            }
            link.bidirectional = rawBidir != 0;
            link.area          = static_cast<NaviAreaType>(rawArea);
            if (!ValidOffMeshLink(link)) {
                fail();
                return;
            }
        }

        *this = std::move(loaded);
    }

    void NaviMeshData::Reflect(SerializationContext *context)
    {
        context->Register<NaviMeshData>("NaviMeshData").BinLoad<&NaviMeshData::Load>().BinSave<&NaviMeshData::Save>();
    }

    CounterPtr<NaviMesh> CreateNaviMeshFromAsset(const NaviMeshAssetPtr &asset)
    {
        if (asset == nullptr) {
            return {};
        }

        return asset->GetOrCreateResource([](Asset<NaviMesh> &inAsset) -> CounterPtr<NaviMesh> {
            auto mesh = NaviMeshFactory::Get()->CreateNaviMesh();
            if (mesh == nullptr) {
                return {};
            }

            NaviMeshData materialized;
            if (!MaterializeNaviMeshDataFromBulk(inAsset, inAsset.Data(), materialized)) {
                return {};
            }

            if (!mesh->LoadData(materialized)) {
                return {};
            }

            return mesh;
        });
    }

} // namespace sky::ai
