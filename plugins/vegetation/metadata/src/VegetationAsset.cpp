//
// Created on 2026/09/22.
//

#include <vegetation/VegetationAsset.h>

#include <framework/asset/AssetBulkCodec.h>
#include <framework/asset/AssetManager.h>
#include <framework/serialization/BinaryArchive.h>
#include <framework/serialization/SerializationContext.h>

#include <cstring>

namespace sky::vegetation {

    namespace {
        constexpr uint32_t MAX_VEGETATION_EXCLUSION_BOXES     = 65536;
        constexpr uint32_t MAX_VEGETATION_EXCLUSION_CORRIDORS = 16384;
        constexpr uint32_t MAX_VEGETATION_CORRIDOR_POINTS     = 65536;
        constexpr uint32_t MAX_VEGETATION_BIOMES              = 1024;
        constexpr uint32_t MAX_VEGETATION_SPECIES             = 1024;
        constexpr uint32_t MAX_VEGETATION_DENSITY_MAPS        = 4096;
        constexpr uint32_t MAX_VEGETATION_INSTANCES           = 4U * 1024U * 1024U;
        constexpr uint64_t EXCLUSION_BOX_BYTES                = sizeof(float) * 6;
        constexpr uint64_t MIN_CORRIDOR_BYTES                 = sizeof(float) + sizeof(uint32_t);
        constexpr uint64_t CORRIDOR_POINT_BYTES               = sizeof(float) * 3;
        constexpr uint64_t MIN_BIOME_BYTES                    = sizeof(uint32_t) * 3 + sizeof(float) * 6;
        constexpr uint64_t SPECIES_BYTES                      = 16 + sizeof(float) * 5;
        constexpr uint64_t DENSITY_MAP_SLICE_BYTES            = sizeof(float) * 4 + sizeof(uint32_t) * 2 + sizeof(uint64_t) * 2;

        void AppendBytes(std::vector<uint8_t> &out, const void *src, size_t count)
        {
            const auto *bytes = static_cast<const uint8_t *>(src);
            out.insert(out.end(), bytes, bytes + count);
        }
    } // namespace

    bool VegetationAssetData::ValidateBulk(uint64_t bulkSize) const
    {
        if (densityMapSlices.size() > MAX_VEGETATION_DENSITY_MAPS || instanceCount > MAX_VEGETATION_INSTANCES) {
            return false;
        }
        const uint64_t expectedInstancesBytes = static_cast<uint64_t>(instanceCount) * PACKED_INSTANCE_BYTES;
        if (instancesBulkSize != expectedInstancesBytes || !BulkSliceFits(instancesBulkOffset, instancesBulkSize, bulkSize)) {
            return false;
        }
        for (const auto &slice : densityMapSlices) {
            if (!BulkSliceFits(slice.bulkOffset, slice.bulkSize, bulkSize)) {
                return false;
            }
        }
        return true;
    }

    bool PackVegetationBulk(VegetationAssetData &data, std::vector<uint8_t> &outBulk)
    {
        outBulk.clear();
        data.densityMapSlices.clear();
        data.instanceCount       = 0;
        data.instancesBulkOffset = 0;
        data.instancesBulkSize   = 0;

        if (data.densityMaps.size() > MAX_VEGETATION_DENSITY_MAPS || data.instances.size() > MAX_VEGETATION_INSTANCES) {
            return false;
        }

        data.densityMapSlices.reserve(data.densityMaps.size());
        for (const auto &map : data.densityMaps) {
            VegetationDensityMapBulkDesc desc;
            desc.origin     = map.origin;
            desc.resolution = map.resolution;
            desc.sizeX      = map.sizeX;
            desc.sizeY      = map.sizeY;
            if (!AppendBulkBytes(outBulk, map.data, desc.bulkOffset, desc.bulkSize)) {
                outBulk.clear();
                data.densityMapSlices.clear();
                return false;
            }
            data.densityMapSlices.push_back(desc);
        }

        data.instanceCount       = static_cast<uint32_t>(data.instances.size());
        data.instancesBulkOffset = outBulk.size();
        data.instancesBulkSize   = static_cast<uint64_t>(data.instanceCount) * VegetationAssetData::PACKED_INSTANCE_BYTES;
        outBulk.reserve(outBulk.size() + static_cast<size_t>(data.instancesBulkSize));
        for (const auto &inst : data.instances) {
            AppendBytes(outBulk, &inst.position.x, sizeof(float));
            AppendBytes(outBulk, &inst.position.y, sizeof(float));
            AppendBytes(outBulk, &inst.position.z, sizeof(float));
            AppendBytes(outBulk, &inst.rotation, sizeof(float));
            AppendBytes(outBulk, &inst.scale, sizeof(float));
            AppendBytes(outBulk, &inst.biomeId, sizeof(uint32_t));
            AppendBytes(outBulk, &inst.speciesIndex, sizeof(uint32_t));
        }

        data.densityMaps.clear();
        data.instances.clear();
        data.version = VegetationAssetData::CURRENT_VERSION;
        return data.ValidateBulk(outBulk.size());
    }

    bool ReadVegetationDensityMap(const AssetBase &asset, const VegetationDensityMapBulkDesc &desc, std::vector<uint8_t> &outData)
    {
        if (!ReadBulkExact(asset, desc.bulkOffset, desc.bulkSize, outData)) {
            outData.clear();
            return false;
        }
        return true;
    }

    bool ReadVegetationInstances(const AssetBase &asset, const VegetationAssetData &data, std::vector<VegetationInstance> &outInstances)
    {
        outInstances.clear();
        if (data.instanceCount == 0) {
            return true;
        }
        const uint64_t expectedBytes = static_cast<uint64_t>(data.instanceCount) * VegetationAssetData::PACKED_INSTANCE_BYTES;
        if (data.instancesBulkSize != expectedBytes) {
            return false;
        }
        std::vector<uint8_t> bytes;
        if (!ReadBulkExact(asset, data.instancesBulkOffset, data.instancesBulkSize, bytes)) {
            return false;
        }
        outInstances.resize(data.instanceCount);
        const uint8_t *cursor = bytes.data();
        for (uint32_t i = 0; i < data.instanceCount; ++i) {
            auto &inst = outInstances[i];
            std::memcpy(&inst.position.x, cursor, sizeof(float));
            cursor += sizeof(float);
            std::memcpy(&inst.position.y, cursor, sizeof(float));
            cursor += sizeof(float);
            std::memcpy(&inst.position.z, cursor, sizeof(float));
            cursor += sizeof(float);
            std::memcpy(&inst.rotation, cursor, sizeof(float));
            cursor += sizeof(float);
            std::memcpy(&inst.scale, cursor, sizeof(float));
            cursor += sizeof(float);
            std::memcpy(&inst.biomeId, cursor, sizeof(uint32_t));
            cursor += sizeof(uint32_t);
            std::memcpy(&inst.speciesIndex, cursor, sizeof(uint32_t));
            cursor += sizeof(uint32_t);
        }
        return true;
    }

    void VegetationAssetData::Save(BinaryOutputArchive &archive) const
    {
        if (version != CURRENT_VERSION || config.exclusion.boxes.size() > MAX_VEGETATION_EXCLUSION_BOXES ||
            config.exclusion.corridors.size() > MAX_VEGETATION_EXCLUSION_CORRIDORS || palette.biomes.size() > MAX_VEGETATION_BIOMES ||
            densityMapSlices.size() > MAX_VEGETATION_DENSITY_MAPS || instanceCount > MAX_VEGETATION_INSTANCES ||
            instancesBulkSize != static_cast<uint64_t>(instanceCount) * PACKED_INSTANCE_BYTES) {
            archive.Invalidate();
            return;
        }

        archive.SaveValue(version);
        archive.SaveValue(config.seed);
        archive.SaveValue(config.pointsPerSquareMeter);

        archive.SaveValue(static_cast<uint32_t>(config.exclusion.boxes.size()));
        for (const auto &box : config.exclusion.boxes) {
            SaveVec3(archive, box.min);
            SaveVec3(archive, box.max);
        }

        archive.SaveValue(static_cast<uint32_t>(config.exclusion.corridors.size()));
        for (const auto &corridor : config.exclusion.corridors) {
            if (corridor.points.size() > MAX_VEGETATION_CORRIDOR_POINTS) {
                archive.Invalidate();
                return;
            }
            archive.SaveValue(corridor.halfWidth);
            archive.SaveValue(static_cast<uint32_t>(corridor.points.size()));
            for (const auto &pt : corridor.points) {
                SaveVec3(archive, pt);
            }
        }

        archive.SaveValue(static_cast<uint32_t>(palette.biomes.size()));
        for (const auto &biome : palette.biomes) {
            if (biome.species.size() > MAX_VEGETATION_SPECIES) {
                archive.Invalidate();
                return;
            }
            archive.SaveValue(biome.id);
            archive.SaveValue(biome.minSlopeDeg);
            archive.SaveValue(biome.maxSlopeDeg);
            archive.SaveValue(biome.minHeight);
            archive.SaveValue(biome.maxHeight);
            archive.SaveValue(biome.layerIndex);
            archive.SaveValue(biome.minLayerWeight);
            archive.SaveValue(biome.density);

            archive.SaveValue(static_cast<uint32_t>(biome.species.size()));
            for (const auto &species : biome.species) {
                archive.SaveValue(reinterpret_cast<const char *>(species.mesh.data), sizeof(species.mesh.data));
                archive.SaveValue(species.density);
                archive.SaveValue(species.scaleMin);
                archive.SaveValue(species.scaleMax);
                archive.SaveValue(species.rotationJitter);
                archive.SaveValue(species.windResponse);
            }
        }

        archive.SaveValue(static_cast<uint32_t>(densityMapSlices.size()));
        for (const auto &slice : densityMapSlices) {
            SaveVec3(archive, slice.origin);
            archive.SaveValue(slice.resolution);
            archive.SaveValue(slice.sizeX);
            archive.SaveValue(slice.sizeY);
            archive.SaveValue(slice.bulkOffset);
            archive.SaveValue(slice.bulkSize);
        }

        archive.SaveValue(instanceCount);
        archive.SaveValue(instancesBulkOffset);
        archive.SaveValue(instancesBulkSize);
    }

    void VegetationAssetData::Load(BinaryInputArchive &archive)
    {
        VegetationAssetData candidate;
        archive.LoadValue(candidate.version);
        archive.LoadValue(candidate.config.seed);
        archive.LoadValue(candidate.config.pointsPerSquareMeter);
        if (!archive.IsValid() || candidate.version != CURRENT_VERSION) {
            archive.Invalidate();
            return;
        }

        uint32_t boxCount = 0;
        if (!archive.LoadCheckedCount(boxCount, MAX_VEGETATION_EXCLUSION_BOXES, EXCLUSION_BOX_BYTES)) {
            return;
        }
        candidate.config.exclusion.boxes.resize(boxCount);
        for (auto &box : candidate.config.exclusion.boxes) {
            LoadVec3(archive, box.min);
            LoadVec3(archive, box.max);
            if (!archive.IsValid()) {
                return;
            }
        }

        uint32_t corridorCount = 0;
        if (!archive.LoadCheckedCount(corridorCount, MAX_VEGETATION_EXCLUSION_CORRIDORS, MIN_CORRIDOR_BYTES)) {
            return;
        }
        candidate.config.exclusion.corridors.resize(corridorCount);
        for (auto &corridor : candidate.config.exclusion.corridors) {
            archive.LoadValue(corridor.halfWidth);
            uint32_t pointCount = 0;
            if (!archive.LoadCheckedCount(pointCount, MAX_VEGETATION_CORRIDOR_POINTS, CORRIDOR_POINT_BYTES)) {
                return;
            }
            corridor.points.resize(pointCount);
            for (auto &pt : corridor.points) {
                LoadVec3(archive, pt);
                if (!archive.IsValid()) {
                    return;
                }
            }
        }

        uint32_t biomeCount = 0;
        if (!archive.LoadCheckedCount(biomeCount, MAX_VEGETATION_BIOMES, MIN_BIOME_BYTES)) {
            return;
        }
        candidate.palette.biomes.resize(biomeCount);
        for (auto &biome : candidate.palette.biomes) {
            archive.LoadValue(biome.id);
            archive.LoadValue(biome.minSlopeDeg);
            archive.LoadValue(biome.maxSlopeDeg);
            archive.LoadValue(biome.minHeight);
            archive.LoadValue(biome.maxHeight);
            archive.LoadValue(biome.layerIndex);
            archive.LoadValue(biome.minLayerWeight);
            archive.LoadValue(biome.density);

            uint32_t speciesCount = 0;
            if (!archive.LoadCheckedCount(speciesCount, MAX_VEGETATION_SPECIES, SPECIES_BYTES)) {
                return;
            }
            biome.species.resize(speciesCount);
            for (auto &species : biome.species) {
                archive.LoadValue(reinterpret_cast<char *>(species.mesh.data), sizeof(species.mesh.data));
                archive.LoadValue(species.density);
                archive.LoadValue(species.scaleMin);
                archive.LoadValue(species.scaleMax);
                archive.LoadValue(species.rotationJitter);
                archive.LoadValue(species.windResponse);
                if (!archive.IsValid()) {
                    return;
                }
            }
        }

        uint32_t mapCount = 0;
        if (!archive.LoadCheckedCount(mapCount, MAX_VEGETATION_DENSITY_MAPS, DENSITY_MAP_SLICE_BYTES)) {
            return;
        }
        candidate.densityMapSlices.resize(mapCount);
        for (auto &slice : candidate.densityMapSlices) {
            LoadVec3(archive, slice.origin);
            archive.LoadValue(slice.resolution);
            archive.LoadValue(slice.sizeX);
            archive.LoadValue(slice.sizeY);
            archive.LoadValue(slice.bulkOffset);
            archive.LoadValue(slice.bulkSize);
            if (!archive.IsValid()) {
                return;
            }
        }

        archive.LoadValue(candidate.instanceCount);
        archive.LoadValue(candidate.instancesBulkOffset);
        archive.LoadValue(candidate.instancesBulkSize);
        if (!archive.IsValid() || candidate.instanceCount > MAX_VEGETATION_INSTANCES ||
            candidate.instancesBulkSize != static_cast<uint64_t>(candidate.instanceCount) * PACKED_INSTANCE_BYTES) {
            archive.Invalidate();
            return;
        }

        *this = std::move(candidate);
    }

    void VegetationAssetData::Reflect(SerializationContext *context)
    {
        context->Register<VegetationAssetData>("VegetationAssetData")
            .BinLoad<&VegetationAssetData::Load>()
            .BinSave<&VegetationAssetData::Save>();
    }

    void RegisterVegetationAssetType()
    {
        VegetationAssetData::Reflect(SerializationContext::Get());
        AssetManager::Get()->RegisterAssetHandler<VegetationAsset>();
    }

} // namespace sky::vegetation
