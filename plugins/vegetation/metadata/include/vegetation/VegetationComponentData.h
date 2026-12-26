//
// Created on 2026/12/23.
//

#pragma once

#include <core/util/Uuid.h>
#include <framework/asset/AssetRef.h>
#include <vegetation/VegetationAsset.h>
#include <vegetation/VegetationTypes.h>

#include <cstdint>
#include <string_view>

namespace sky {
    class SerializationContext;
} // namespace sky

namespace sky::vegetation {

    inline constexpr std::string_view kVegetationComponentName = "VegetationComponent";

    // Logic-only vegetation component data: asset/source references, seed, density and streaming parameters.
    struct VegetationComponentData {
        AssetRef<VegetationAsset> vegetationAsset;
        uint32_t                  seed                 = 0;
        float                     pointsPerSquareMeter = 1.f;
        float                     loadRadius           = 64.f;
        float                     unloadRadius         = 96.f;
        uint32_t                  loadBudget           = 8;

        static void Reflect(SerializationContext *context);
    };

    void RegisterVegetationMetadata(SerializationContext *context);

} // namespace sky::vegetation
