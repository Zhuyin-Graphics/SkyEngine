//
// Created on 2026/12/23.
//

#include <builder/pvs/PVSBuilder.h>

#include <pvs/PVSAsset.h>

#include <core/file/FileSystem.h>
#include <framework/asset/AssetManager.h>

#include <rapidjson/document.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace sky::builder {

    namespace {
        bool ParseVec3(const rapidjson::Value &val, Vector3 &out)
        {
            if (!val.IsArray() || val.Size() != 3 || !val[0].IsNumber() || !val[1].IsNumber() || !val[2].IsNumber()) {
                return false;
            }
            const double x = val[0].GetDouble();
            const double y = val[1].GetDouble();
            const double z = val[2].GetDouble();
            if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) {
                return false;
            }
            out.x = static_cast<float>(x);
            out.y = static_cast<float>(y);
            out.z = static_cast<float>(z);
            return std::isfinite(out.x) && std::isfinite(out.y) && std::isfinite(out.z);
        }
    } // namespace

    std::string_view PVSBuilder::QueryType(const std::string &) const
    {
        return AssetTraits<PVSAsset>::ASSET_TYPE;
    }

    void PVSBuilder::Request(const AssetBuildRequest &request, AssetBuildResult &result)
    {
        result.retCode = AssetBuildRetCode::FAILED;
        result.error.clear();
        if (!request.assetInfo || !request.file) {
            result.error = "PVS cook requires an identified source file";
            return;
        }

        rapidjson::Document doc;
        if (!LoadJsonDocument(request, result, doc) || !doc.IsObject()) {
            result.retCode = AssetBuildRetCode::FAILED;
            if (result.error.empty() || !doc.IsObject()) {
                result.error = "Invalid .pvs JSON document";
            }
            return;
        }

        PVSAssetData data;
        data.config.worldOffset     = VEC3_ZERO;
        data.config.cellSize        = 100.f;
        data.config.cellSizeY       = 50.f;
        data.config.cellsInSectorXZ = 8;
        data.config.cellsPerChunk   = 16;

        if (doc.HasMember("worldOffset") && !ParseVec3(doc["worldOffset"], data.config.worldOffset)) {
            result.error = "Invalid PVS worldOffset";
            return;
        }
        if (doc.HasMember("cellSize")) {
            if (!doc["cellSize"].IsNumber() || !std::isfinite(doc["cellSize"].GetDouble()) || doc["cellSize"].GetDouble() <= 0.0 ||
                !std::isfinite(doc["cellSize"].GetFloat()) || doc["cellSize"].GetFloat() <= 0.f) {
                result.error = "PVS cellSize must be finite and positive";
                return;
            }
            data.config.cellSize = doc["cellSize"].GetFloat();
        }
        if (doc.HasMember("cellSizeY")) {
            if (!doc["cellSizeY"].IsNumber() || !std::isfinite(doc["cellSizeY"].GetDouble()) || doc["cellSizeY"].GetDouble() <= 0.0 ||
                !std::isfinite(doc["cellSizeY"].GetFloat()) || doc["cellSizeY"].GetFloat() <= 0.f) {
                result.error = "PVS cellSizeY must be finite and positive";
                return;
            }
            data.config.cellSizeY = doc["cellSizeY"].GetFloat();
        }
        if (doc.HasMember("cellsInSectorXZ")) {
            if (!doc["cellsInSectorXZ"].IsInt() || doc["cellsInSectorXZ"].GetInt() <= 0 || doc["cellsInSectorXZ"].GetInt() > 1024) {
                result.error = "PVS cellsInSectorXZ must be in [1, 1024]";
                return;
            }
            data.config.cellsInSectorXZ = doc["cellsInSectorXZ"].GetInt();
        }
        if (doc.HasMember("cellsPerChunk")) {
            if (!doc["cellsPerChunk"].IsUint() || doc["cellsPerChunk"].GetUint() == 0 || doc["cellsPerChunk"].GetUint() > 65536u) {
                result.error = "PVS cellsPerChunk must be in [1, 65536]";
                return;
            }
            data.config.cellsPerChunk = doc["cellsPerChunk"].GetUint();
        }
        if (doc.HasMember("cellDataSize")) {
            if (!doc["cellDataSize"].IsUint()) {
                result.error = "Invalid PVS cellDataSize";
                return;
            }
            data.cellDataSize = doc["cellDataSize"].GetUint();
        }
        const uint64_t cellsPerSector64 = static_cast<uint64_t>(data.config.cellsInSectorXZ) * static_cast<uint64_t>(data.config.cellsInSectorXZ);
        const uint64_t chunkBytes64     = static_cast<uint64_t>(data.cellDataSize) * static_cast<uint64_t>(data.config.cellsPerChunk);
        if (data.cellDataSize == 0 || cellsPerSector64 == 0 || cellsPerSector64 > PVSSector::MAX_CELLS || chunkBytes64 == 0 ||
            chunkBytes64 > PVSSector::MAX_CHUNK_SIZE) {
            result.error = "PVS sector or chunk byte dimensions exceed supported bounds";
            return;
        }

        std::vector<std::pair<PVSSectorCoord, PVSSector>> sectorList;
        if (doc.HasMember("sectors")) {
            if (!doc["sectors"].IsArray() || doc["sectors"].Size() > PVSAssetData::MAX_SECTORS) {
                result.error = "Invalid PVS sectors array";
                return;
            }
            sectorList.reserve(doc["sectors"].Size());
            for (const auto &sVal : doc["sectors"].GetArray()) {
                if (!sVal.IsObject() || !sVal.HasMember("coord") || !sVal["coord"].IsArray() || sVal["coord"].Size() != 2 ||
                    !sVal["coord"][0].IsInt() || !sVal["coord"][1].IsInt()) {
                    result.error = "PVS sector requires integer [x, y] coord";
                    return;
                }
                PVSSectorCoord coord{sVal["coord"][0].GetInt(), sVal["coord"][1].GetInt()};
                PVSSector      sector;
                sector.Init(data.config, data.cellDataSize);

                if (sVal.HasMember("chunks")) {
                    if (!sVal["chunks"].IsArray() || sVal["chunks"].Size() > PVSSector::MAX_CHUNKS) {
                        result.error = "Invalid PVS sector chunks array";
                        return;
                    }
                    for (const auto &cVal : sVal["chunks"].GetArray()) {
                        if (!cVal.IsArray() || cVal.Size() > sector.chunkSize) {
                            result.error = "Invalid PVS chunk byte array";
                            return;
                        }
                        PVSChunk chunk;
                        chunk.storage = std::make_unique<uint8_t[]>(sector.chunkSize);
                        std::memset(chunk.storage.get(), 0, sector.chunkSize);
                        for (rapidjson::SizeType bi = 0; bi < cVal.Size(); ++bi) {
                            if (!cVal[bi].IsUint() || cVal[bi].GetUint() > 255u) {
                                result.error = "PVS chunk byte out of range";
                                return;
                            }
                            chunk.storage[bi] = static_cast<uint8_t>(cVal[bi].GetUint());
                        }
                        sector.chunks.push_back(std::move(chunk));
                    }
                }

                if (sVal.HasMember("cells")) {
                    if (!sVal["cells"].IsArray()) {
                        result.error = "Invalid PVS sector cells array";
                        return;
                    }
                    for (const auto &cellVal : sVal["cells"].GetArray()) {
                        if (!cellVal.IsObject() || !cellVal.HasMember("index") || !cellVal["index"].IsUint() ||
                            !cellVal.HasMember("chunkIndex") || !cellVal["chunkIndex"].IsUint() ||
                            !cellVal.HasMember("dataOffset") || !cellVal["dataOffset"].IsUint()) {
                            result.error = "PVS cell entry requires index, chunkIndex, and dataOffset";
                            return;
                        }
                        const uint32_t cellIndex  = cellVal["index"].GetUint();
                        const uint32_t chunkIndex = cellVal["chunkIndex"].GetUint();
                        const uint32_t dataOffset = cellVal["dataOffset"].GetUint();
                        if (cellIndex >= sector.cells.size() || chunkIndex >= sector.chunks.size() ||
                            dataOffset >= sector.chunkSize || chunkIndex > 0xFFFEu || dataOffset > 0xFFFFu) {
                            result.error = "PVS cell indices out of bounds";
                            return;
                        }
                        sector.cells[cellIndex].chunkIndex = static_cast<uint16_t>(chunkIndex);
                        sector.cells[cellIndex].dataOffset = static_cast<uint16_t>(dataOffset);
                    }
                }

                sectorList.emplace_back(coord, std::move(sector));
            }
        }

        std::vector<uint8_t> bulk;
        if (!PackPVSSectorsToBulk(sectorList, data, bulk)) {
            result.error = "Failed to pack PVS sectors into product bulk";
            return;
        }

        const auto asset = CreateProduct<PVSAsset>(request, result);
        if (!asset) {
            return;
        }

        asset->Data() = std::move(data);
        if (!bulk.empty()) {
            asset->AddBulk(bulk.data(), bulk.size());
        }

        FinishProduct(asset, request, result);
    }

} // namespace sky::builder
