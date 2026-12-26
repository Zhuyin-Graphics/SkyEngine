//
// Created on 2026/09/22.
//

#include <terrain/TerrainSource.h>

#include <framework/serialization/SerializationContext.h>

#include <algorithm>
#include <cmath>
#include <limits>

namespace sky::terrain {

    namespace {
        bool FailValidation(std::string *outError, const char *message)
        {
            if (outError != nullptr) {
                *outError = message;
            }
            return false;
        }
    } // namespace

    void TerrainSourceData::Reflect(SerializationContext *context)
    {
        context->Register<TerrainSourceData>("TerrainSourceData")
            .Member<&TerrainSourceData::tileSize>("tileSize")
            .Member<&TerrainSourceData::resolution>("resolution")
            .Member<&TerrainSourceData::heightFormat>("heightFormat")
            .Member<&TerrainSourceData::decodeScale>("decodeScale")
            .Member<&TerrainSourceData::decodeOffset>("decodeOffset")
            .Member<&TerrainSourceData::tileCountX>("tileCountX")
            .Member<&TerrainSourceData::tileCountY>("tileCountY")
            .Member<&TerrainSourceData::tileStartX>("tileStartX")
            .Member<&TerrainSourceData::tileStartY>("tileStartY")
            .Member<&TerrainSourceData::originX>("originX")
            .Member<&TerrainSourceData::originY>("originY")
            .Member<&TerrainSourceData::originZ>("originZ")
            .Member<&TerrainSourceData::seed>("seed")
            .Member<&TerrainSourceData::baseFrequency>("baseFrequency")
            .Member<&TerrainSourceData::octaves>("octaves")
            .Member<&TerrainSourceData::lacunarity>("lacunarity")
            .Member<&TerrainSourceData::gain>("gain")
            .Member<&TerrainSourceData::warpStrength>("warpStrength")
            .Member<&TerrainSourceData::warpFrequency>("warpFrequency")
            .Member<&TerrainSourceData::ridgedStrength>("ridgedStrength")
            .Member<&TerrainSourceData::heightScale>("heightScale")
            .Member<&TerrainSourceData::heightOffset>("heightOffset")
            .Member<&TerrainSourceData::lodCount>("lodCount")
            .Member<&TerrainSourceData::layerCount>("layerCount");
    }

    bool ValidateTerrainSource(const TerrainSourceData &source, std::string *outError)
    {
        if (outError != nullptr) {
            outError->clear();
        }
        if (!IsValidTerrainHeightFormat(source.heightFormat)) {
            return FailValidation(outError, "Terrain heightFormat is out of valid enum range");
        }
        if (source.tileSize == 0u || source.tileSize > 4096u) {
            return FailValidation(outError, "Terrain tileSize must be in [1, 4096]");
        }
        const uint64_t vertSize64 = static_cast<uint64_t>(source.tileSize) + 1u;
        if (vertSize64 > std::numeric_limits<uint32_t>::max() / std::max<uint64_t>(1u, vertSize64)) {
            return FailValidation(outError, "Terrain tile vertex count overflows 32-bit bounds");
        }
        if (source.lodCount == 0u || source.lodCount > 16u) {
            return FailValidation(outError, "Terrain lodCount must be in [1, 16]");
        }
        if (source.tileCountX > 1024u || source.tileCountY > 1024u) {
            return FailValidation(outError, "Terrain tileCount exceeds maximum limit of 1024");
        }
        if (source.layerCount > 256u) {
            return FailValidation(outError, "Terrain layerCount exceeds maximum limit of 256");
        }
        if (!std::isfinite(source.resolution) || source.resolution <= 0.f) {
            return FailValidation(outError, "Terrain resolution must be finite and positive");
        }
        if (!std::isfinite(source.decodeScale) || !std::isfinite(source.decodeOffset) ||
            !std::isfinite(source.originX) || !std::isfinite(source.originY) || !std::isfinite(source.originZ) ||
            !std::isfinite(source.heightScale) || !std::isfinite(source.heightOffset) ||
            !std::isfinite(source.baseFrequency) || !std::isfinite(source.lacunarity) || !std::isfinite(source.gain) ||
            !std::isfinite(source.warpStrength) || !std::isfinite(source.warpFrequency) || !std::isfinite(source.ridgedStrength)) {
            return FailValidation(outError, "Terrain source contains non-finite floating-point parameters");
        }
        return true;
    }

    bool ToGenerateConfig(const TerrainSourceData &source,
                          TerrainMeta             &outMeta,
                          TerrainGenerateConfig   &outConfig,
                          std::string             *outError)
    {
        if (!ValidateTerrainSource(source, outError)) {
            return false;
        }

        TerrainHeightFormat parsedFormat = TerrainHeightFormat::R16_UNORM;
        if (!TryParseTerrainHeightFormat(source.heightFormat, parsedFormat)) {
            return FailValidation(outError, "Terrain heightFormat is out of valid enum range");
        }

        TerrainMeta candidateMeta;
        candidateMeta.tileSize     = source.tileSize;
        candidateMeta.resolution   = source.resolution;
        candidateMeta.heightFormat = parsedFormat;
        candidateMeta.heightScale  = source.decodeScale;
        candidateMeta.heightOffset = source.decodeOffset;
        candidateMeta.tileCountX   = source.tileCountX;
        candidateMeta.tileCountY   = source.tileCountY;
        candidateMeta.layerCount   = source.layerCount;
        candidateMeta.lodCount     = source.lodCount;
        candidateMeta.origin       = Vector3(source.originX, source.originY, source.originZ);

        TerrainGenerateConfig candidateConfig;
        candidateConfig.seed                 = source.seed;
        candidateConfig.noise.baseFrequency  = source.baseFrequency;
        candidateConfig.noise.octaves        = static_cast<int>(source.octaves);
        candidateConfig.noise.lacunarity     = source.lacunarity;
        candidateConfig.noise.gain           = source.gain;
        candidateConfig.noise.warpStrength   = source.warpStrength;
        candidateConfig.noise.warpFrequency  = source.warpFrequency;
        candidateConfig.noise.ridgedStrength = source.ridgedStrength;
        candidateConfig.heightScale          = source.heightScale;
        candidateConfig.heightOffset         = source.heightOffset;
        candidateConfig.layerCount           = source.layerCount;
        candidateConfig.lodCount             = source.lodCount;

        outMeta   = candidateMeta;
        outConfig = candidateConfig;
        return true;
    }

} // namespace sky::terrain
