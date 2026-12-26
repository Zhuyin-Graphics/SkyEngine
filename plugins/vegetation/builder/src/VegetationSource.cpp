//
// Reflected JSON authoring source codec for .vegetation assets (see VegetationSource.h).
//

#include <builder/vegetation/VegetationSource.h>

#include <core/archive/MemoryStreamArchive.h>
#include <framework/serialization/JsonArchive.h>
#include <framework/serialization/SerializationContext.h>

#include <cstdint>
#include <utility>

namespace sky::vegetation {

    namespace {
        constexpr uint32_t MAX_VEGETATION_EXCLUSION_BOXES     = 65536;
        constexpr uint32_t MAX_VEGETATION_EXCLUSION_CORRIDORS = 16384;
        constexpr uint32_t MAX_VEGETATION_CORRIDOR_POINTS     = 65536;
        constexpr uint32_t MAX_VEGETATION_BIOMES              = 1024;
        constexpr uint32_t MAX_VEGETATION_SPECIES             = 1024;
        constexpr uint32_t MAX_VEGETATION_DENSITY_MAPS        = 4096;
        constexpr uint32_t MAX_VEGETATION_INSTANCES           = 4U * 1024U * 1024U;

        bool ValidateSourceBounds(const VegetationSourceData &data, std::string &error)
        {
            if (data.config.exclusion.boxes.size() > MAX_VEGETATION_EXCLUSION_BOXES) {
                error = "Vegetation exclusion boxes exceed limit";
                return false;
            }
            if (data.config.exclusion.corridors.size() > MAX_VEGETATION_EXCLUSION_CORRIDORS) {
                error = "Vegetation exclusion corridors exceed limit";
                return false;
            }
            for (const auto &corridor : data.config.exclusion.corridors) {
                if (corridor.points.size() > MAX_VEGETATION_CORRIDOR_POINTS) {
                    error = "Vegetation exclusion corridor point count exceeds limit";
                    return false;
                }
            }
            if (data.palette.biomes.size() > MAX_VEGETATION_BIOMES) {
                error = "Vegetation biomes exceed limit";
                return false;
            }
            for (const auto &biome : data.palette.biomes) {
                if (biome.species.size() > MAX_VEGETATION_SPECIES) {
                    error = "Vegetation biome species exceed limit";
                    return false;
                }
            }
            if (data.densityMaps.size() > MAX_VEGETATION_DENSITY_MAPS) {
                error = "Vegetation densityMaps exceed limit";
                return false;
            }
            if (data.instances.size() > MAX_VEGETATION_INSTANCES) {
                error = "Vegetation instances exceed limit";
                return false;
            }
            return true;
        }
    } // namespace

    bool VegetationSourceData::ParseJson(const std::string &jsonText, std::string &error)
    {
        error.clear();
        if (jsonText.empty()) {
            error = "Empty .vegetation JSON document";
            return false;
        }

        VegetationSourceData parsed;
        IMemoryArchive       stream(jsonText.data(), jsonText.size());
        JsonInputArchive     json(stream);
        json.LoadValueObject(parsed);
        if (!json.GetError().empty()) {
            error = json.GetError();
            return false;
        }
        if (!ValidateSourceBounds(parsed, error)) {
            return false;
        }

        *this = std::move(parsed);
        return true;
    }

    std::string VegetationSourceData::ToJson() const
    {
        OMemoryArchive stream;
        {
            JsonOutputArchive json(stream);
            json.SaveValueObject(*this);
        }
        return std::string(stream.Data(), stream.Size());
    }

    void VegetationSourceData::Reflect(SerializationContext *context)
    {
        context->Register<VegetationExclusionBox>("VegetationExclusionBox")
            .Member<&VegetationExclusionBox::min>("min")
            .Member<&VegetationExclusionBox::max>("max");

        context->Register<VegetationExclusionCorridor>("VegetationExclusionCorridor")
            .Member<&VegetationExclusionCorridor::points>("points")
            .Member<&VegetationExclusionCorridor::halfWidth>("halfWidth");

        context->Register<VegetationExclusionMask>("VegetationExclusionMask")
            .Member<&VegetationExclusionMask::boxes>("boxes")
            .Member<&VegetationExclusionMask::corridors>("corridors");

        context->Register<VegetationPlacementConfig>("VegetationPlacementConfig")
            .Member<&VegetationPlacementConfig::seed>("seed")
            .Member<&VegetationPlacementConfig::pointsPerSquareMeter>("pointsPerSquareMeter")
            .Member<&VegetationPlacementConfig::exclusion>("exclusion");

        context->Register<VegetationSpecies>("VegetationSpecies")
            .Member<&VegetationSpecies::mesh>("mesh")
            .Member<&VegetationSpecies::density>("density")
            .Member<&VegetationSpecies::scaleMin>("scaleMin")
            .Member<&VegetationSpecies::scaleMax>("scaleMax")
            .Member<&VegetationSpecies::rotationJitter>("rotationJitter")
            .Member<&VegetationSpecies::windResponse>("windResponse");

        context->Register<VegetationBiome>("VegetationBiome")
            .Member<&VegetationBiome::id>("id")
            .Member<&VegetationBiome::minSlopeDeg>("minSlopeDeg")
            .Member<&VegetationBiome::maxSlopeDeg>("maxSlopeDeg")
            .Member<&VegetationBiome::minHeight>("minHeight")
            .Member<&VegetationBiome::maxHeight>("maxHeight")
            .Member<&VegetationBiome::layerIndex>("layerIndex")
            .Member<&VegetationBiome::minLayerWeight>("minLayerWeight")
            .Member<&VegetationBiome::density>("density")
            .Member<&VegetationBiome::species>("species");

        context->Register<VegetationPalette>("VegetationPalette")
            .Member<&VegetationPalette::biomes>("biomes");

        context->Register<VegetationDensityMap>("VegetationDensityMap")
            .Member<&VegetationDensityMap::origin>("origin")
            .Member<&VegetationDensityMap::resolution>("resolution")
            .Member<&VegetationDensityMap::sizeX>("sizeX")
            .Member<&VegetationDensityMap::sizeY>("sizeY")
            .Member<&VegetationDensityMap::data>("data");

        context->Register<VegetationInstance>("VegetationInstance")
            .Member<&VegetationInstance::position>("position")
            .Member<&VegetationInstance::rotation>("rotation")
            .Member<&VegetationInstance::scale>("scale")
            .Member<&VegetationInstance::biomeId>("biomeId")
            .Member<&VegetationInstance::speciesIndex>("speciesIndex");

        context->Register<VegetationSourceData>("VegetationSourceData")
            .Member<&VegetationSourceData::config>("config")
            .Member<&VegetationSourceData::palette>("palette")
            .Member<&VegetationSourceData::densityMaps>("densityMaps")
            .Member<&VegetationSourceData::instances>("instances");
    }

    void RegisterVegetationSourceTypes()
    {
        VegetationSourceData::Reflect(SerializationContext::Get());
    }

} // namespace sky::vegetation
