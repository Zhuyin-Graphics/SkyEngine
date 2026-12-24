//
// Created on 2026/12/17.
//

#include <water/WaterRendering.h>

#include "WaterValidation.h"
#include <algorithm>
#include <cctype>
#include <string>

namespace sky::water {
    const char *WaterDebugViewLabel(WaterDebugView view) noexcept
    {
        switch (view) {
        case WaterDebugView::NONE: return "None";
        case WaterDebugView::WATER_DEPTH: return "Water Depth";
        case WaterDebugView::SURFACE_NORMAL: return "Surface Normal";
        case WaterDebugView::FLOW_VELOCITY: return "Flow Velocity";
        case WaterDebugView::FOAM_MASK: return "Foam Mask";
        case WaterDebugView::QUADTREE_LOD: return "Quadtree LOD";
        case WaterDebugView::WIREFRAME: return "Wireframe";
        case WaterDebugView::OCTREE_SPATIAL: return "Octree / Spatial Cells";
        case WaterDebugView::WAVE_VELOCITY: return "Wave Velocity";
        case WaterDebugView::WAVE_ENERGY: return "Wave Energy";
        case WaterDebugView::WAVE_PARTICLES: return "Wave Particles";
        case WaterDebugView::FFT_CASCADES: return "FFT Cascades";
        case WaterDebugView::ANOMALY_PATCHES: return "Anomaly Patches";
        default: return "Unknown";
        }
    }

    std::optional<WaterDebugView> ParseWaterDebugViewName(std::string_view name) noexcept
    {
        std::string key;
        key.reserve(name.size());
        for (const char ch : name)
            key.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));

        if (key == "none" || key == "shaded")
            return WaterDebugView::NONE;
        if (key == "depth" || key == "water_depth")
            return WaterDebugView::WATER_DEPTH;
        if (key == "normal" || key == "surface_normal")
            return WaterDebugView::SURFACE_NORMAL;
        if (key == "flow" || key == "flow_velocity")
            return WaterDebugView::FLOW_VELOCITY;
        if (key == "foam" || key == "foam_mask")
            return WaterDebugView::FOAM_MASK;
        if (key == "quadtree" || key == "quadtree_lod")
            return WaterDebugView::QUADTREE_LOD;
        if (key == "wireframe")
            return WaterDebugView::WIREFRAME;
        if (key == "octree" || key == "octree_spatial" || key == "spatial")
            return WaterDebugView::OCTREE_SPATIAL;
        if (key == "velocity" || key == "wave_velocity")
            return WaterDebugView::WAVE_VELOCITY;
        if (key == "energy" || key == "wave_energy")
            return WaterDebugView::WAVE_ENERGY;
        if (key == "particles" || key == "wave_particles" || key == "waveparticle")
            return WaterDebugView::WAVE_PARTICLES;
        if (key == "fft" || key == "fft_cascades")
            return WaterDebugView::FFT_CASCADES;
        if (key == "anomaly_patches" || key == "anomalies" || key == "anomaly")
            return WaterDebugView::ANOMALY_PATCHES;
        return std::nullopt;
    }

    WaterStatus ValidateWaterShading(const WaterShadingSettings &value)
    {
        if (static_cast<uint32_t>(value.debugView) >= static_cast<uint32_t>(WaterDebugView::END))
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid WaterDebugView"};
        if (!detail::InRange(value.reflection.fresnelPower, 0.1, 32.0) ||
            !detail::InRange(value.reflection.minReflectivity, 0.0, 1.0) ||
            !detail::InRange(value.reflection.roughness, 0.0, 1.0) ||
            !detail::InRange(value.reflection.ssrIntensity, 0.0, 4.0)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid water reflection settings"};
        }
        if (!detail::NonNegativeColor(value.scattering.deepColor) ||
            !detail::NonNegativeColor(value.scattering.shallowColor) ||
            !detail::NonNegativeColor(value.scattering.subsurfaceColor) ||
            !detail::InRange(value.scattering.absorptionScale, 0.0, 100.0) ||
            !detail::InRange(value.scattering.subsurfaceIntensity, 0.0, 10.0)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid water scattering settings"};
        }
        if (!detail::InRange(value.refraction.indexOfRefraction, 1.0, 3.0) ||
            !detail::InRange(value.refraction.distortionScale, 0.0, 10.0) ||
            !detail::InRange(value.refraction.clarityDistance, 0.01, 10000.0)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid water refraction settings"};
        }
        if (!detail::NonNegativeColor(value.foam.tint) ||
            !detail::InRange(value.foam.shorelineFoamWidth, 0.0, 1000.0) ||
            !detail::InRange(value.foam.crestFoamScale, 0.0, 10.0) ||
            !detail::InRange(value.foam.wakeFoamScale, 0.0, 10.0)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid water foam settings"};
        }
        return {};
    }

    WaterStatus ValidateWaterWeatherBinding(const WaterWeatherBinding &value)
    {
        if (!detail::InRange(value.windToWaveScale, 0.0, 10.0))
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid WaterWeatherBinding scale"};
        return {};
    }

    WaterStatus ValidateWaterRenderBodyDraw(const WaterRenderBodyDraw &value)
    {
        if (static_cast<uint32_t>(value.bodyType) >= static_cast<uint32_t>(WaterBodyType::END))
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid WaterBodyType in draw"};
        if (!detail::FiniteVec3(value.boundsMin) || !detail::FiniteVec3(value.boundsMax) ||
            value.boundsMin.x > value.boundsMax.x || value.boundsMin.y > value.boundsMax.y || value.boundsMin.z > value.boundsMax.z) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid draw bounds"};
        }
        if (!detail::InvertibleMat4(value.modelMatrix))
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid draw modelMatrix"};
        if (!detail::InRange(value.baseElevation, -WaterStateLimits::MAX_ELEVATION, WaterStateLimits::MAX_ELEVATION) ||
            !detail::InRange(value.bedElevation, -WaterStateLimits::MAX_ELEVATION, WaterStateLimits::MAX_ELEVATION) ||
            !detail::FiniteVec2(value.flowVelocity) ||
            !detail::InRange(value.flowMapStrength, 0.0, 10.0) ||
            !detail::InRange(value.flowUvScale, 0.001, 1000.0) ||
            !detail::FiniteVec2(value.waterfallDropAndSpeed) ||
            !detail::InRange(value.shorelineFoamIntensity, 0.0, 10.0) ||
            !detail::InRange(value.whirlpoolDrawdown, 0.0, WaterStateLimits::MAX_DEPTH)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid draw elevations or modifiers"};
        }
        if (const auto error = ValidateGerstnerWaveConfig(value.gerstner))
            return error;
        if (const auto error = ValidateOceanFftSettings(value.fft))
            return error;
        if (value.gpuImpulseCount > WaterStateLimits::MAX_GPU_WAVE_IMPULSES)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "GPU wave impulse count exceeds limit"};
        for (uint32_t i = 0; i < value.gpuImpulseCount; ++i) {
            if (!detail::FiniteVec4(value.impulseOriginsRadii[i]) || !detail::FiniteVec4(value.impulseAmpsDirs[i]))
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Non-finite GPU wave impulse"};
        }
        if (const auto error = ValidateWaterGeometryRenderDesc(value.geometry))
            return error;
        if (!detail::FiniteVec4(value.waveletParams) || !detail::FiniteVec4(value.whirlpoolParams) ||
            !detail::FiniteVec4(value.whirlpoolMotionAndBreaking) || !detail::FiniteVec4(value.proceduralMisc) ||
            !detail::FiniteVec4(value.lakeRippleOrWaterfall)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Non-finite procedural draw parameters"};
        }
        if (value.whirlpoolCount > WaterStateLimits::MAX_OCEAN_WHIRLPOOLS ||
            value.breakingWaveCount > WaterStateLimits::MAX_OCEAN_BREAKING_WAVES) {
            return WaterError{WaterErrorCode::CAPACITY, "Ocean anomaly count in draw exceeds limit"};
        }
        if (const auto error = ValidateOceanAnomalies(
                std::span<const OceanWhirlpoolFeature>(value.whirlpools.data(), value.whirlpoolCount),
                std::span<const OceanBreakingWaveFeature>(value.breakingWaves.data(), value.breakingWaveCount))) {
            return error;
        }
        return ValidateWaterShading(value.shading);
    }

    WaterStatus ValidateWaterRenderFrame(const WaterRenderFrame &value)
    {
        if (value.drawCount > WaterStateLimits::MAX_RENDER_WATER_BODIES)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "WaterRenderFrame drawCount exceeds limit"};
        for (uint32_t i = 0; i < value.drawCount; ++i) {
            if (const auto error = ValidateWaterRenderBodyDraw(value.draws[i]))
                return error;
        }
        if (const auto error = ValidateWaterShading(value.compositeShading))
            return error;
        if (!detail::FiniteVec3(value.wind) || !std::isfinite(value.wavePhaseSeconds) || value.wavePhaseSeconds < 0.0)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid WaterRenderFrame wind or clock"};
        if (value.source && (!value.source->world || value.source->generation == 0 || value.source->revision == 0))
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid WaterRenderFrame source stamp"};
        return {};
    }
} // namespace sky::water
