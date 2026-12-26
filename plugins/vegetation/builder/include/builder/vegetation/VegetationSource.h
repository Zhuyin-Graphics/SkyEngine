//
// Reflected JSON authoring source codec for .vegetation assets (owned by SkyVegetation.Builder).
//

#pragma once

#include <vegetation/VegetationAsset.h>

#include <string>
#include <vector>

namespace sky {
    class SerializationContext;
} // namespace sky

namespace sky::vegetation {

    // Authoring source document for .vegetation JSON files cooked by SkyVegetation.Builder.
    struct VegetationSourceData {
        VegetationPlacementConfig         config;
        VegetationPalette                 palette;
        std::vector<VegetationDensityMap> densityMaps;
        std::vector<VegetationInstance>   instances;

        bool        ParseJson(const std::string &jsonText, std::string &error);
        std::string ToJson() const;

        static void Reflect(SerializationContext *context);
    };

    // Process-once reflection owner for .vegetation authoring structs (invoked by SkyVegetation.Builder).
    void RegisterVegetationSourceTypes();

} // namespace sky::vegetation
