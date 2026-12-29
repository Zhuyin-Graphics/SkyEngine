//
// Created on 2026/12/29.
//

#pragma once

#include <array>
#include <cstdint>
#include <framework/asset/AssetRef.h>
#include <string_view>
#include <water/WaterPhysics.h>
#include <water/WaterRendering.h>
#include <water/body/LakeWaterBody.h>
#include <water/body/OceanWaterBody.h>
#include <water/body/RiverWaterBody.h>
#include <water/body/WaterfallWaterBody.h>
#include <water/geometry/InfiniteOceanGeometry.h>
#include <water/geometry/SimpleMeshGeometry.h>
#include <water/wave/GerstnerWaveSimulator.h>
#include <water/wave/WaveParticleSimulator.h>

namespace sky::water {
    inline constexpr std::string_view kOceanWaterComponentName          = "OceanWaterComponent";
    inline constexpr std::string_view kRiverWaterComponentName          = "RiverWaterComponent";
    inline constexpr std::string_view kLakeWaterComponentName           = "LakeWaterComponent";
    inline constexpr std::string_view kWaterfallWaterComponentName      = "WaterfallWaterComponent";
    inline constexpr std::string_view kWaterSurfaceDrifterComponentName = "WaterSurfaceDrifterComponent";
    inline constexpr std::string_view kWaterBuoyancyComponentName       = "WaterBuoyancyComponent";

    static constexpr uint32_t MAX_BUOYANCY_PONTOONS = 8u;

    struct OceanWaterComponentData {
        OceanBodyParams             params;
        GerstnerWaveConfig          gerstner;
        bool                        enableWaveParticles = true;
        WaveParticleSimulatorConfig waveParticle;
        InfiniteOceanMeshSettings   geometry;
        WaterShadingSettings        shading;
        WaterWeatherBinding         weather;
    };

    struct RiverWaterComponentData {
        RiverBodyParams                 params;
        TaggedAssetRef<"AuroraTexture"> flowMapAsset;
        TaggedAssetRef<"AuroraMesh">    customMeshAsset;
        WaveParticleSimulatorConfig     waveParticle;
        SimpleMeshSettings              geometry;
        WaterShadingSettings            shading;
        WaterWeatherBinding             weather;
    };

    struct LakeWaterComponentData {
        LakeBodyParams              params;
        WaveParticleSimulatorConfig waveParticle;
        SimpleMeshSettings          geometry;
        WaterShadingSettings        shading;
        WaterWeatherBinding         weather;
    };

    struct WaterfallWaterComponentData {
        WaterfallBodyParams             params;
        TaggedAssetRef<"AuroraTexture"> flowMapAsset;
        TaggedAssetRef<"AuroraMesh">    customMeshAsset;
        SimpleMeshSettings              geometry;
        WaterShadingSettings            shading;
        WaterWeatherBinding             weather;
    };

    struct WaterSurfaceDrifterComponentData {
        bool  enabled        = true;
        float driftScale     = 1.f;
        float normalBlend    = 0.85f;
        float verticalOffset = 0.f;
    };

    struct WaterBuoyancyComponentData {
        bool                                               enabled = true;
        BuoyancySettings                                   buoyancy;
        WaterWakeSettings                                  wake;
        uint32_t                                           pontoonCount = 4u;
        std::array<BuoyancyPontoon, MAX_BUOYANCY_PONTOONS> pontoons{{
            {{-0.5f, -0.25f, -0.5f}, 0.35f, 1.f},
            {{0.5f, -0.25f, -0.5f}, 0.35f, 1.f},
            {{-0.5f, -0.25f, 0.5f}, 0.35f, 1.f},
            {{0.5f, -0.25f, 0.5f}, 0.35f, 1.f},
        }};
        // Zero uses the resolved physics body's mass.
        float massOverride = 0.f;
    };

    WaterStatus ValidateOceanWaterComponentData(const OceanWaterComponentData &value);
    WaterStatus ValidateRiverWaterComponentData(const RiverWaterComponentData &value);
    WaterStatus ValidateLakeWaterComponentData(const LakeWaterComponentData &value);
    WaterStatus ValidateWaterfallWaterComponentData(const WaterfallWaterComponentData &value);
    WaterStatus ValidateWaterSurfaceDrifterComponentData(const WaterSurfaceDrifterComponentData &value);
    WaterStatus ValidateBuoyancyComponentData(const WaterBuoyancyComponentData &value);
} // namespace sky::water
