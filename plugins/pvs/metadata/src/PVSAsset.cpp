//
// Created on 2026/12/23.
//

#include <pvs/PVSAsset.h>

#include <core/archive/MemoryStreamArchive.h>
#include <framework/asset/AssetBulkCodec.h>
#include <framework/asset/AssetManager.h>
#include <framework/serialization/BinaryArchive.h>
#include <framework/serialization/SerializationContext.h>

#include <algorithm>

namespace sky {

    namespace {
        constexpr uint64_t SECTOR_ENTRY_BYTES = sizeof(int32_t) * 2 + sizeof(uint64_t) * 2;

        bool SectorCoordLess(const PVSSectorCoord &lhs, const PVSSectorCoord &rhs)
        {
            return (lhs.x < rhs.x) || (lhs.x == rhs.x && lhs.y < rhs.y);
        }
    } // namespace

    const PVSSectorBulkEntry *PVSAssetData::FindSector(const PVSSectorCoord &coord) const
    {
        auto it = std::lower_bound(
            sectors.begin(), sectors.end(), coord,
            [](const PVSSectorBulkEntry &entry, const PVSSectorCoord &target) { return SectorCoordLess(entry.coord, target); });
        if (it == sectors.end() || it->coord != coord) {
            return nullptr;
        }
        return &(*it);
    }

    bool PVSAssetData::ValidateBulk(uint64_t bulkSize) const
    {
        if (magic != MAGIC || version != CURRENT_VERSION || sectors.size() > MAX_SECTORS) {
            return false;
        }
        for (size_t i = 0; i < sectors.size(); ++i) {
            const auto &entry = sectors[i];
            if (i > 0 && !SectorCoordLess(sectors[i - 1].coord, entry.coord)) {
                return false;
            }
            if (!BulkSliceFits(entry.bulkOffset, entry.bulkSize, bulkSize)) {
                return false;
            }
        }
        return true;
    }

    void PVSAssetData::Save(BinaryOutputArchive &archive) const
    {
        if (magic != MAGIC || version != CURRENT_VERSION || sectors.size() > MAX_SECTORS) {
            archive.Invalidate();
            return;
        }
        for (size_t i = 1; i < sectors.size(); ++i) {
            if (!SectorCoordLess(sectors[i - 1].coord, sectors[i].coord)) {
                archive.Invalidate();
                return;
            }
        }

        archive.SaveValue(magic);
        archive.SaveValue(version);
        config.Save(archive);
        archive.SaveValue(cellDataSize);
        archive.SaveValue(static_cast<uint32_t>(sectors.size()));
        for (const auto &entry : sectors) {
            archive.SaveValue(entry.coord.x);
            archive.SaveValue(entry.coord.y);
            archive.SaveValue(entry.bulkOffset);
            archive.SaveValue(entry.bulkSize);
        }
    }

    void PVSAssetData::Load(BinaryInputArchive &archive)
    {
        PVSAssetData candidate;
        archive.LoadValue(candidate.magic);
        archive.LoadValue(candidate.version);
        if (!archive.IsValid() || candidate.magic != MAGIC || candidate.version != CURRENT_VERSION) {
            archive.Invalidate();
            return;
        }

        candidate.config.Load(archive);
        archive.LoadValue(candidate.cellDataSize);
        uint32_t sectorCount = 0;
        if (!archive.LoadCheckedCount(sectorCount, MAX_SECTORS, SECTOR_ENTRY_BYTES)) {
            return;
        }

        candidate.sectors.resize(sectorCount);
        for (uint32_t i = 0; i < sectorCount; ++i) {
            auto &entry = candidate.sectors[i];
            archive.LoadValue(entry.coord.x);
            archive.LoadValue(entry.coord.y);
            archive.LoadValue(entry.bulkOffset);
            archive.LoadValue(entry.bulkSize);
            if (!archive.IsValid() || (i > 0 && !SectorCoordLess(candidate.sectors[i - 1].coord, entry.coord))) {
                archive.Invalidate();
                return;
            }
        }

        *this = std::move(candidate);
    }

    void PVSAssetData::Reflect(SerializationContext *context)
    {
        context->Register<PVSAssetData>("PVSAssetData")
            .BinLoad<&PVSAssetData::Load>()
            .BinSave<&PVSAssetData::Save>();
    }

    bool PackPVSSectorsToBulk(const std::vector<std::pair<PVSSectorCoord, PVSSector>> &inputSectors,
                              PVSAssetData                                            &outData,
                              std::vector<uint8_t>                                    &outBulk)
    {
        outBulk.clear();
        outData.sectors.clear();
        if (inputSectors.size() > PVSAssetData::MAX_SECTORS) {
            return false;
        }

        std::vector<size_t> order(inputSectors.size());
        for (size_t i = 0; i < order.size(); ++i) {
            order[i] = i;
        }
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
            return SectorCoordLess(inputSectors[a].first, inputSectors[b].first);
        });

        outData.sectors.reserve(order.size());
        for (size_t idx = 0; idx < order.size(); ++idx) {
            const auto &[coord, sector] = inputSectors[order[idx]];
            if (idx > 0 && inputSectors[order[idx - 1]].first == coord) {
                outBulk.clear();
                outData.sectors.clear();
                return false;
            }

            OMemoryArchive      stream;
            BinaryOutputArchive writer(stream);
            sector.Save(writer);
            if (!writer.IsValid()) {
                outBulk.clear();
                outData.sectors.clear();
                return false;
            }

            PVSSectorBulkEntry entry;
            entry.coord     = coord;
            const auto *raw = reinterpret_cast<const uint8_t *>(stream.Data());
            if (!AppendBulkBytes(outBulk, std::span<const uint8_t>(raw, stream.Size()), entry.bulkOffset, entry.bulkSize)) {
                outBulk.clear();
                outData.sectors.clear();
                return false;
            }
            outData.sectors.push_back(entry);
        }

        outData.magic   = PVSAssetData::MAGIC;
        outData.version = PVSAssetData::CURRENT_VERSION;
        return outData.ValidateBulk(outBulk.size());
    }

    bool AssetPVSSectorProvider::LoadHeader(PVSConfig &outConfig)
    {
        if (!asset || !asset->IsLoaded()) {
            return false;
        }
        outConfig = asset->Data().config;
        return true;
    }

    bool AssetPVSSectorProvider::LoadSector(const PVSSectorCoord &coord, PVSSector &outSector)
    {
        if (!asset || !asset->IsLoaded()) {
            return false;
        }
        const PVSSectorBulkEntry *entry = asset->Data().FindSector(coord);
        if (entry == nullptr || entry->bulkSize == 0) {
            return false;
        }

        std::vector<uint8_t> bytes;
        if (!ReadBulkExact(*asset, entry->bulkOffset, entry->bulkSize, bytes)) {
            return false;
        }

        IMemoryArchive     stream(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        BinaryInputArchive reader(stream);
        outSector.Load(reader);
        return reader.IsValid();
    }

    void RegisterPVSAssetType()
    {
        PVSAssetData::Reflect(SerializationContext::Get());
        AssetManager::Get()->RegisterAssetHandler<PVSAsset>();
    }

} // namespace sky
