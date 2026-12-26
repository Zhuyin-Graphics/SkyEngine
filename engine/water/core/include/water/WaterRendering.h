//
// Created on 2026/12/17.
//

#pragma once

#include <array>
#include <atomic>
#include <core/environment/Singleton.h>
#include <core/math/Matrix4.h>
#include <core/math/Vector2.h>
#include <core/math/Vector3.h>
#include <core/math/Vector4.h>
#include <cstdint>
#include <optional>
#include <string_view>
#include <water/WaterCommon.h>
#include <water/body/OceanAnomaly.h>
#include <water/geometry/IWaterGeometry.h>
#include <water/wave/GerstnerWaveSimulator.h>
#include <water/wave/WaterFftSpectrum.h>

namespace sky::water {
    enum class WaterDebugView : uint32_t {
        NONE,
        WATER_DEPTH,
        SURFACE_NORMAL,
        FLOW_VELOCITY,
        FOAM_MASK,
        QUADTREE_LOD,
        WIREFRAME,
        OCTREE_SPATIAL,
        WAVE_VELOCITY,
        WAVE_ENERGY,
        WAVE_PARTICLES,
        FFT_CASCADES,
        ANOMALY_PATCHES,
        END
    };

    const char                    *WaterDebugViewLabel(WaterDebugView view) noexcept;
    std::optional<WaterDebugView>  ParseWaterDebugViewName(std::string_view name) noexcept;

    // Cross-DLL editor/diagnostic override for WaterDebugView; END sentinel means follow component setting.
    class WaterDebugViewOverride final : public Singleton<WaterDebugViewOverride> {
        friend class Singleton<WaterDebugViewOverride>;

    public:
        std::optional<WaterDebugView> GetOverride() const noexcept
        {
            const uint32_t raw = overrideValue.load(std::memory_order_acquire);
            return raw < static_cast<uint32_t>(WaterDebugView::END) ? std::optional<WaterDebugView>(static_cast<WaterDebugView>(raw))
                                                                    : std::nullopt;
        }
        void SetOverride(std::optional<WaterDebugView> view) noexcept
        {
            if (!view.has_value()) {
                overrideValue.store(static_cast<uint32_t>(WaterDebugView::END), std::memory_order_release);
                return;
            }
            const uint32_t raw = static_cast<uint32_t>(*view);
            if (raw < static_cast<uint32_t>(WaterDebugView::END))
                overrideValue.store(raw, std::memory_order_release);
        }
        void ClearOverride() noexcept
        {
            overrideValue.store(static_cast<uint32_t>(WaterDebugView::END), std::memory_order_release);
        }

    private:
        WaterDebugViewOverride() = default;
        std::atomic<uint32_t> overrideValue{static_cast<uint32_t>(WaterDebugView::END)};
    };

    struct WaterReflectionSettings {
        bool  enabled         = true;
        float fresnelPower    = 5.f;
        float minReflectivity = 0.02f;
        float roughness       = 0.06f;
        float ssrIntensity    = 0.65f;
    };

    struct WaterScatteringSettings {
        Vector3 deepColor{0.015f, 0.09f, 0.16f};
        Vector3 shallowColor{0.04f, 0.34f, 0.38f};
        Vector3 subsurfaceColor{0.06f, 0.48f, 0.45f};
        float   absorptionScale     = 0.28f;
        float   subsurfaceIntensity = 0.45f;
    };

    struct WaterRefractionSettings {
        bool  enabled           = true;
        float indexOfRefraction = 1.333f;
        float distortionScale   = 0.25f;
        float clarityDistance   = 18.f;
    };

    struct WaterFoamSettings {
        bool    enabled            = true;
        Vector3 tint{0.92f, 0.96f, 0.99f};
        float   shorelineFoamWidth = 2.5f;
        float   crestFoamScale     = 0.6f;
        float   wakeFoamScale      = 0.8f;
    };

    struct WaterShadingSettings {
        WaterReflectionSettings reflection;
        WaterScatteringSettings scattering;
        WaterRefractionSettings refraction;
        WaterFoamSettings       foam;
        WaterDebugView          debugView = WaterDebugView::NONE;
    };

    struct WaterWeatherBinding {
        bool  driveWind       = true;
        float windToWaveScale = 0.05f;
        bool  requireWeather  = false;
    };

    // Frozen per-body GPU draw packet produced independently of simulator/body OOP types.
    struct WaterRenderBodyDraw {
        WaterBodyType                                                 bodyType = WaterBodyType::OCEAN;
        Vector3                                                       boundsMin{-1000.f, -100.f, -1000.f};
        Vector3                                                       boundsMax{1000.f, 100.f, 1000.f};
        Matrix4                                                       modelMatrix            = Matrix4::Identity();
        float                                                         baseElevation          = 0.f;
        float                                                         bedElevation           = -50.f;
        Vector2                                                       flowVelocity{};
        float                                                         flowMapStrength        = 0.5f;
        float                                                         flowUvScale            = 1.f;
        Vector2                                                       waterfallDropAndSpeed{};
        float                                                         shorelineFoamIntensity = 0.85f;
        float                                                         whirlpoolDrawdown      = 0.f;
        Uuid                                                          customMeshAsset;
        Uuid                                                          flowMapAsset;
        GerstnerWaveConfig                                            gerstner{0};
        OceanFftSettings                                              fft;
        uint32_t                                                      gpuImpulseCount = 0;
        std::array<Vector4, WaterStateLimits::MAX_GPU_WAVE_IMPULSES>  impulseOriginsRadii{};
        std::array<Vector4, WaterStateLimits::MAX_GPU_WAVE_IMPULSES>  impulseAmpsDirs{};
        WaterGeometryRenderDesc                                       geometry;
        WaterShadingSettings                                          shading;
        Vector4                                                       waveletParams{};
        Vector4                                                       whirlpoolParams{};
        Vector4                                                       whirlpoolMotionAndBreaking{};
        Vector4                                                       proceduralMisc{};
        Vector4                                                       lakeRippleOrWaterfall{};
        std::array<OceanWhirlpoolFeature, WaterStateLimits::MAX_OCEAN_WHIRLPOOLS>         whirlpools{};
        uint32_t                                                                          whirlpoolCount = 0;
        std::array<OceanBreakingWaveFeature, WaterStateLimits::MAX_OCEAN_BREAKING_WAVES>  breakingWaves{};
        uint32_t                                                                          breakingWaveCount = 0;
        bool                                                                              syncable           = true;
        bool                                                                              hasTimeIntegration = false;
    };

    struct WaterRenderFrame {
        bool                                                        enabled = true;
        std::array<WaterRenderBodyDraw, WaterStateLimits::MAX_RENDER_WATER_BODIES> draws{};
        uint32_t                                                    drawCount = 0;
        WaterShadingSettings                                        compositeShading;
        Vector3                                                     wind{};
        double                                                      wavePhaseSeconds   = 0.0;
        std::optional<WaterStamp>                                   source;
        bool                                                        synchronizedClock  = false;
        bool                                                        allBodiesSyncable  = true;
        bool                                                        hasTimeIntegration = false;
    };

    WaterStatus ValidateWaterShading(const WaterShadingSettings &value);
    WaterStatus ValidateWaterWeatherBinding(const WaterWeatherBinding &value);
    WaterStatus ValidateWaterRenderBodyDraw(const WaterRenderBodyDraw &value);
    WaterStatus ValidateWaterRenderFrame(const WaterRenderFrame &value);
} // namespace sky::water
