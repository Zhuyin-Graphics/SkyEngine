//
// Created on 2026/12/17.
//

#include <cmath>
#include <core/math/Matrix4.h>
#include <framework/serialization/PropertyCommon.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/ComponentFactory.h>
#include <framework/world/WorldSubSystemRegistry.h>
#include <string_view>
#include <water/WaterIntegration.h>
#include <water/WaterPhysics.h>
#include <water/assets/WaterArchive.h>
#include <water/assets/WaterComponentData.h>
#include <water/body/LakeWaterBody.h>
#include <water/body/OceanWaterBody.h>
#include <water/body/RiverWaterBody.h>
#include <water/body/WaterfallWaterBody.h>
#include <water/geometry/CustomMeshGeometry.h>
#include <water/geometry/InfiniteOceanGeometry.h>
#include <water/geometry/SimpleMeshGeometry.h>
#include <water/wave/GerstnerWaveSimulator.h>
#include <water/wave/WaterFftSpectrum.h>
#include <water/wave/WaveParticleSimulator.h>

namespace sky::water {
    WaterStatus ValidateOceanWaterComponentData(const OceanWaterComponentData &d)
    {
        if (const auto e = ValidateOceanBodyParams(d.params))
            return e;
        if (const auto e = ValidateGerstnerWaveConfig(d.gerstner))
            return e;
        if (d.enableWaveParticles) {
            if (const auto e = ValidateWaveParticleSimulatorConfig(d.waveParticle))
                return e;
        }
        if (const auto e = ValidateInfiniteOceanMeshSettings(d.geometry))
            return e;
        if (const auto e = ValidateWaterShading(d.shading))
            return e;
        return ValidateWaterWeatherBinding(d.weather);
    }

    WaterStatus ValidateRiverWaterComponentData(const RiverWaterComponentData &d)
    {
        if (const auto e = ValidateRiverBodyParams(d.params))
            return e;
        if (const auto e = ValidateWaveParticleSimulatorConfig(d.waveParticle))
            return e;
        if (const auto e = ValidateSimpleMeshSettings(d.geometry))
            return e;
        if (const auto e = ValidateWaterShading(d.shading))
            return e;
        return ValidateWaterWeatherBinding(d.weather);
    }

    WaterStatus ValidateLakeWaterComponentData(const LakeWaterComponentData &d)
    {
        if (const auto e = ValidateLakeBodyParams(d.params))
            return e;
        if (const auto e = ValidateWaveParticleSimulatorConfig(d.waveParticle))
            return e;
        if (const auto e = ValidateSimpleMeshSettings(d.geometry))
            return e;
        if (const auto e = ValidateWaterShading(d.shading))
            return e;
        return ValidateWaterWeatherBinding(d.weather);
    }

    WaterStatus ValidateWaterfallWaterComponentData(const WaterfallWaterComponentData &d)
    {
        if (const auto e = ValidateWaterfallBodyParams(d.params))
            return e;
        if (const auto e = ValidateSimpleMeshSettings(d.geometry))
            return e;
        if (const auto e = ValidateWaterShading(d.shading))
            return e;
        return ValidateWaterWeatherBinding(d.weather);
    }

    WaterStatus ValidateWaterSurfaceDrifterComponentData(const WaterSurfaceDrifterComponentData &d)
    {
        if (!std::isfinite(d.driftScale) || d.driftScale < 0.f || d.driftScale > 100.f ||
            !std::isfinite(d.normalBlend) || d.normalBlend < 0.f || d.normalBlend > 1.f ||
            !std::isfinite(d.verticalOffset) || d.verticalOffset < -100.f || d.verticalOffset > 100.f) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid WaterSurfaceDrifterComponentData"};
        }
        return {};
    }

    WaterStatus ValidateBuoyancyComponentData(const WaterBuoyancyComponentData &value)
    {
        if (const auto err = ValidateBuoyancySettings(value.buoyancy))
            return err;
        if (const auto err = ValidateWaterWakeSettings(value.wake))
            return err;
        if (value.pontoonCount == 0u || value.pontoonCount > MAX_BUOYANCY_PONTOONS)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Buoyancy pontoonCount must be in [1, 8]"};
        if (!std::isfinite(value.massOverride) || value.massOverride < 0.f || value.massOverride > 1e9f)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Buoyancy massOverride must be finite and non-negative"};

        float totalWeight = 0.f;
        for (uint32_t i = 0; i < value.pontoonCount; ++i) {
            const auto &p = value.pontoons[i];
            if (!std::isfinite(p.localOffset.x) || !std::isfinite(p.localOffset.y) || !std::isfinite(p.localOffset.z) ||
                !std::isfinite(p.radius) || p.radius < 0.001f || p.radius > 1000.f ||
                !std::isfinite(p.volumeWeight) || p.volumeWeight < 0.f || p.volumeWeight > 1000.f) {
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid buoyancy pontoon in component data"};
            }
            totalWeight += p.volumeWeight;
        }
        if (totalWeight <= 0.f)
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Buoyancy pontoon weights must sum above zero"};
        return {};
    }

    namespace {
        template <typename T, WaterStatus (*ValidateFn)(const T &)>
        bool ValidateWaterSchema(const T &value, std::string &error)
        {
            if (const auto invalid = ValidateFn(value)) {
                error = invalid->message;
                return false;
            }
            return true;
        }
    } // namespace

    void RegisterWaterMetadata(SerializationContext *context)
    {
        if (context == nullptr)
            return;

        constexpr auto label          = static_cast<uint32_t>(CommonPropertyKey::LABEL);
        constexpr auto min       = static_cast<uint32_t>(CommonPropertyKey::RANGE_MIN);
        constexpr auto max       = static_cast<uint32_t>(CommonPropertyKey::RANGE_MAX);
        constexpr auto persistDefault = static_cast<uint32_t>(CommonPropertyKey::PERSISTENCE_DEFAULT);

        context->Register<WaterBodyType>("WaterBodyType")
            .EnumRange(WaterBodyType::OCEAN, WaterBodyType::END)
            .Enum(WaterBodyType::OCEAN, "Ocean")
            .Enum(WaterBodyType::RIVER, "River")
            .Enum(WaterBodyType::LAKE, "Lake")
            .Enum(WaterBodyType::WATERFALL, "Waterfall");

        context->Register<WaterWaveSimulatorKind>("WaterWaveSimulatorKind")
            .EnumRange(WaterWaveSimulatorKind::GERSTNER, WaterWaveSimulatorKind::END)
            .Enum(WaterWaveSimulatorKind::GERSTNER, "Gerstner")
            .Enum(WaterWaveSimulatorKind::WAVE_PARTICLE, "Wave Particle")
            .Enum(WaterWaveSimulatorKind::COMPOSITE, "Composite");

        context->Register<WaterGeometryType>("WaterGeometryType")
            .EnumRange(WaterGeometryType::INFINITE_OCEAN_MESH, WaterGeometryType::END)
            .Enum(WaterGeometryType::INFINITE_OCEAN_MESH, "Infinite Ocean Mesh")
            .Enum(WaterGeometryType::SIMPLE_MESH, "Simple Mesh")
            .Enum(WaterGeometryType::CUSTOM_MESH, "Custom Mesh");

        context->Register<WaterDebugView>("WaterDebugView")
            .EnumRange(WaterDebugView::NONE, WaterDebugView::END)
            .Enum(WaterDebugView::NONE, "None")
            .Enum(WaterDebugView::WATER_DEPTH, "Water Depth")
            .Enum(WaterDebugView::SURFACE_NORMAL, "Surface Normal")
            .Enum(WaterDebugView::FLOW_VELOCITY, "Flow Velocity")
            .Enum(WaterDebugView::FOAM_MASK, "Foam Mask")
            .Enum(WaterDebugView::QUADTREE_LOD, "Quadtree LOD")
            .Enum(WaterDebugView::WIREFRAME, "Wireframe")
            .Enum(WaterDebugView::OCTREE_SPATIAL, "Octree / Spatial Cells")
            .Enum(WaterDebugView::WAVE_VELOCITY, "Wave Velocity")
            .Enum(WaterDebugView::WAVE_ENERGY, "Wave Energy")
            .Enum(WaterDebugView::WAVE_PARTICLES, "Wave Particles")
            .Enum(WaterDebugView::FFT_CASCADES, "FFT Cascades")
            .Enum(WaterDebugView::ANOMALY_PATCHES, "Anomaly Patches");

        context->Register<BreakingWaveMode>("BreakingWaveMode")
            .EnumRange(BreakingWaveMode::SPILLING, BreakingWaveMode::END)
            .Enum(BreakingWaveMode::SPILLING, "Spilling")
            .Enum(BreakingWaveMode::PLUNGING_RIBBON, "Plunging Ribbon");

        context->Register<WhirlpoolMode>("WhirlpoolMode")
            .EnumRange(WhirlpoolMode::HEIGHTFIELD, WhirlpoolMode::END)
            .Enum(WhirlpoolMode::HEIGHTFIELD, "Heightfield")
            .Enum(WhirlpoolMode::POLAR_FUNNEL, "Polar Funnel");

        context->Register<WaterAnomalyEmitterKind>("WaterAnomalyEmitterKind")
            .EnumRange(WaterAnomalyEmitterKind::BREAKING_LIP, WaterAnomalyEmitterKind::END)
            .Enum(WaterAnomalyEmitterKind::BREAKING_LIP, "Breaking Lip")
            .Enum(WaterAnomalyEmitterKind::BREAKING_IMPACT, "Breaking Impact")
            .Enum(WaterAnomalyEmitterKind::WHIRLPOOL_RIM, "Whirlpool Rim")
            .Enum(WaterAnomalyEmitterKind::WHIRLPOOL_THROAT, "Whirlpool Throat");

        context->Register<SwimmingPhase>("SwimmingPhase")
            .EnumRange(SwimmingPhase::OUT_OF_WATER, SwimmingPhase::END)
            .Enum(SwimmingPhase::OUT_OF_WATER, "Out of Water")
            .Enum(SwimmingPhase::WADING, "Wading")
            .Enum(SwimmingPhase::SURFACE_SWIMMING, "Surface Swimming")
            .Enum(SwimmingPhase::DIVING, "Diving");

        context->Register<GerstnerWaveLayer>("GerstnerWaveLayer")
            .Member<&GerstnerWaveLayer::wavelength>("wavelength")
            .Property(label, Any(std::string_view("Wavelength (m)")))
            .Property(min, Any(WaterStateLimits::MIN_WAVELENGTH))
            .Property(max, Any(WaterStateLimits::MAX_WAVELENGTH))
            .Member<&GerstnerWaveLayer::amplitude>("amplitude")
            .Property(label, Any(std::string_view("Amplitude (m)")))
            .Property(min, Any(0.f))
            .Property(max, Any(WaterStateLimits::MAX_WAVE_AMPLITUDE))
            .Member<&GerstnerWaveLayer::steepness>("steepness")
            .Property(min, Any(0.f))
            .Property(max, Any(WaterStateLimits::MAX_STEEPNESS))
            .Member<&GerstnerWaveLayer::directionRadians>("directionRadians")
            .Member<&GerstnerWaveLayer::speedScale>("speedScale")
            .Member<&GerstnerWaveLayer::phaseOffset>("phaseOffset");

        context->Register<GerstnerWaveConfig>("GerstnerWaveConfig")
            .Member<&GerstnerWaveConfig::waveCount>("waveCount")
            .Property(min, Any(0u))
            .Property(max, Any(WaterStateLimits::MAX_GERSTNER_WAVES))
            .Member<&GerstnerWaveConfig::waves>("waves");

        context->Register<WaveParticleSimulatorConfig>("WaveParticleSimulatorConfig")
            .Member<&WaveParticleSimulatorConfig::maxParticles>("maxParticles")
            .Property(min, Any(1u))
            .Property(max, Any(WaterStateLimits::MAX_WAVE_PARTICLES))
            .Member<&WaveParticleSimulatorConfig::globalDamping>("globalDamping")
            .Member<&WaveParticleSimulatorConfig::foamTransferScale>("foamTransferScale");

        context->Register<WaveletSettings>("WaveletSettings")
            .Member<&WaveletSettings::enabled>("enabled")
            .Member<&WaveletSettings::amplitude>("amplitude")
            .Member<&WaveletSettings::frequencyScale>("frequencyScale")
            .Member<&WaveletSettings::propagationSpeed>("propagationSpeed")
            .Member<&WaveletSettings::damping>("damping");

        context->Register<ShorelineSettings>("ShorelineSettings")
            .Member<&ShorelineSettings::enabled>("enabled")
            .Member<&ShorelineSettings::depthThreshold>("depthThreshold")
            .Member<&ShorelineSettings::surgeAmplitude>("surgeAmplitude")
            .Member<&ShorelineSettings::foamIntensity>("foamIntensity")
            .Member<&ShorelineSettings::falloffDistance>("falloffDistance");

        context->Register<OceanCurrentSettings>("OceanCurrentSettings")
            .Member<&OceanCurrentSettings::enabled>("enabled")
            .Member<&OceanCurrentSettings::velocity>("velocity")
            .Member<&OceanCurrentSettings::swirlScale>("swirlScale");

        context->Register<BreakingWaveSettings>("BreakingWaveSettings")
            .Member<&BreakingWaveSettings::enabled>("enabled")
            .Member<&BreakingWaveSettings::crestThreshold>("crestThreshold")
            .Member<&BreakingWaveSettings::forwardRoll>("forwardRoll")
            .Member<&BreakingWaveSettings::foamGeneration>("foamGeneration");

        context->Register<WhirlpoolSettings>("WhirlpoolSettings")
            .Member<&WhirlpoolSettings::enabled>("enabled")
            .Member<&WhirlpoolSettings::centerXZ>("centerXZ")
            .Member<&WhirlpoolSettings::outerRadius>("outerRadius")
            .Member<&WhirlpoolSettings::coreRadius>("coreRadius")
            .Member<&WhirlpoolSettings::tangentialSpeed>("tangentialSpeed")
            .Member<&WhirlpoolSettings::drawdownDepth>("drawdownDepth");

        context->Register<OceanProceduralSettings>("OceanProceduralSettings")
            .Member<&OceanProceduralSettings::shoreline>("shoreline")
            .Member<&OceanProceduralSettings::current>("current")
            .Member<&OceanProceduralSettings::breakingWave>("breakingWave")
            .Member<&OceanProceduralSettings::whirlpool>("whirlpool");

        context->Register<OceanFftSettings>("OceanFftSettings")
            .Member<&OceanFftSettings::enabled>("enabled")
            .Property(label, Any(std::string_view("Enable Compute FFT")))
            .Member<&OceanFftSettings::fetchMeters>("fetchMeters")
            .Property(label, Any(std::string_view("Fetch (m)")))
            .Property(min, Any(100.f))
            .Property(max, Any(10000000.f))
            .Member<&OceanFftSettings::amplitudeScale>("amplitudeScale")
            .Property(min, Any(0.f))
            .Property(max, Any(8.f))
            .Member<&OceanFftSettings::choppiness>("choppiness")
            .Property(min, Any(0.f))
            .Property(max, Any(3.f))
            .Member<&OceanFftSettings::foamScale>("foamScale")
            .Property(min, Any(0.f))
            .Property(max, Any(20.f))
            .Member<&OceanFftSettings::cascadeLengths>("cascadeLengths")
            .Member<&OceanFftSettings::cascadeAmpBoosts>("cascadeAmpBoosts")
            .Member<&OceanFftSettings::cascadeChopScales>("cascadeChopScales")
            .Member<&OceanFftSettings::cascadeFoamBiases>("cascadeFoamBiases")
            .Member<&OceanFftSettings::cascadeDirAligns>("cascadeDirAligns")
            .Member<&OceanFftSettings::cascadeSeeds>("cascadeSeeds");

        context->Register<OceanWhirlpoolFeature>("OceanWhirlpoolFeature")
            .Member<&OceanWhirlpoolFeature::enabled>("enabled")
            .Member<&OceanWhirlpoolFeature::mode>("mode")
            .Member<&OceanWhirlpoolFeature::centerXZ>("centerXZ")
            .Member<&OceanWhirlpoolFeature::outerRadius>("outerRadius")
            .Property(min, Any(0.1f))
            .Property(max, Any(WaterStateLimits::MAX_WHIRLPOOL_RADIUS))
            .Member<&OceanWhirlpoolFeature::coreRadius>("coreRadius")
            .Property(min, Any(0.01f))
            .Property(max, Any(WaterStateLimits::MAX_WHIRLPOOL_RADIUS))
            .Member<&OceanWhirlpoolFeature::seamRadiusRatio>("seamRadiusRatio")
            .Property(min, Any(0.55f))
            .Property(max, Any(0.90f))
            .Member<&OceanWhirlpoolFeature::tangentialSpeed>("tangentialSpeed")
            .Property(min, Any(-WaterStateLimits::MAX_SPEED))
            .Property(max, Any(WaterStateLimits::MAX_SPEED))
            .Member<&OceanWhirlpoolFeature::inflowSpeed>("inflowSpeed")
            .Property(min, Any(-WaterStateLimits::MAX_SPEED))
            .Property(max, Any(WaterStateLimits::MAX_SPEED))
            .Member<&OceanWhirlpoolFeature::drawdownDepth>("drawdownDepth")
            .Property(min, Any(0.f))
            .Property(max, Any(WaterStateLimits::MAX_DEPTH))
            .Member<&OceanWhirlpoolFeature::spiralArms>("spiralArms")
            .Property(min, Any(1u))
            .Property(max, Any(32u))
            .Member<&OceanWhirlpoolFeature::spiralTwist>("spiralTwist")
            .Property(min, Any(-20.f))
            .Property(max, Any(20.f))
            .Member<&OceanWhirlpoolFeature::spiralWaveAmp>("spiralWaveAmp")
            .Property(min, Any(0.f))
            .Property(max, Any(WaterStateLimits::MAX_WAVE_AMPLITUDE))
            .Member<&OceanWhirlpoolFeature::foamIntensity>("foamIntensity")
            .Property(min, Any(0.f))
            .Property(max, Any(10.f))
            .Member<&OceanWhirlpoolFeature::throatMist>("throatMist")
            .Property(min, Any(0.f))
            .Property(max, Any(10.f))
            .Member<&OceanWhirlpoolFeature::seed>("seed");

        context->Register<OceanBreakingWaveFeature>("OceanBreakingWaveFeature")
            .Member<&OceanBreakingWaveFeature::enabled>("enabled")
            .Member<&OceanBreakingWaveFeature::mode>("mode")
            .Member<&OceanBreakingWaveFeature::centerXZ>("centerXZ")
            .Member<&OceanBreakingWaveFeature::directionXZ>("directionXZ")
            .Member<&OceanBreakingWaveFeature::crestLength>("crestLength")
            .Property(min, Any(0.5f))
            .Property(max, Any(WaterStateLimits::MAX_WHIRLPOOL_RADIUS))
            .Member<&OceanBreakingWaveFeature::wavelength>("wavelength")
            .Property(min, Any(WaterStateLimits::MIN_WAVELENGTH))
            .Property(max, Any(WaterStateLimits::MAX_WAVELENGTH))
            .Member<&OceanBreakingWaveFeature::waveHeight>("waveHeight")
            .Property(min, Any(0.01f))
            .Property(max, Any(WaterStateLimits::MAX_WAVE_AMPLITUDE))
            .Member<&OceanBreakingWaveFeature::curlStrength>("curlStrength")
            .Property(min, Any(0.f))
            .Property(max, Any(2.f))
            .Member<&OceanBreakingWaveFeature::barrelThickness>("barrelThickness")
            .Property(min, Any(0.01f))
            .Property(max, Any(50.f))
            .Member<&OceanBreakingWaveFeature::phase>("phase")
            .Property(min, Any(0.f))
            .Property(max, Any(1.f))
            .Member<&OceanBreakingWaveFeature::cycleDuration>("cycleDuration")
            .Property(min, Any(0.1f))
            .Property(max, Any(600.f))
            .Member<&OceanBreakingWaveFeature::phaseOffset>("phaseOffset")
            .Property(min, Any(-600.f))
            .Property(max, Any(600.f))
            .Member<&OceanBreakingWaveFeature::autoLoop>("autoLoop")
            .Member<&OceanBreakingWaveFeature::foamIntensity>("foamIntensity")
            .Property(min, Any(0.f))
            .Property(max, Any(10.f))
            .Member<&OceanBreakingWaveFeature::sprayIntensity>("sprayIntensity")
            .Property(min, Any(0.f))
            .Property(max, Any(10.f))
            .Member<&OceanBreakingWaveFeature::trailLength>("trailLength")
            .Property(min, Any(0.f))
            .Property(max, Any(WaterStateLimits::MAX_WHIRLPOOL_RADIUS))
            .Member<&OceanBreakingWaveFeature::emitImpactRipple>("emitImpactRipple");

        context->Register<OceanBodyParams>("OceanBodyParams")
            .Member<&OceanBodyParams::enabled>("enabled")
            .Member<&OceanBodyParams::infinite>("infinite")
            .Member<&OceanBodyParams::seaLevel>("seaLevel")
            .Member<&OceanBodyParams::bedElevation>("bedElevation")
            .Member<&OceanBodyParams::boundsMin>("boundsMin")
            .Member<&OceanBodyParams::boundsMax>("boundsMax")
            .Member<&OceanBodyParams::fft>("fft")
            .Property(persistDefault, Any(OceanFftSettings{}))
            .Member<&OceanBodyParams::wavelet>("wavelet")
            .Member<&OceanBodyParams::procedural>("procedural")
            .Member<&OceanBodyParams::whirlpools>("whirlpools")
            .Property(persistDefault, Any(std::vector<OceanWhirlpoolFeature>{}))
            .Member<&OceanBodyParams::breakingWaves>("breakingWaves")
            .Property(persistDefault, Any(std::vector<OceanBreakingWaveFeature>{}));

        context->Register<RiverBodyParams>("RiverBodyParams")
            .Member<&RiverBodyParams::enabled>("enabled")
            .Member<&RiverBodyParams::surfaceElevation>("surfaceElevation")
            .Member<&RiverBodyParams::channelHalfWidth>("channelHalfWidth")
            .Member<&RiverBodyParams::channelDepth>("channelDepth")
            .Member<&RiverBodyParams::flowVelocity>("flowVelocity")
            .Member<&RiverBodyParams::flowMapStrength>("flowMapStrength")
            .Member<&RiverBodyParams::flowUvScale>("flowUvScale")
            .Member<&RiverBodyParams::boundsMin>("boundsMin")
            .Member<&RiverBodyParams::boundsMax>("boundsMax")
            .Member<&RiverBodyParams::modelMatrix>("modelMatrix");

        context->Register<LakeBodyParams>("LakeBodyParams")
            .Member<&LakeBodyParams::enabled>("enabled")
            .Member<&LakeBodyParams::surfaceElevation>("surfaceElevation")
            .Member<&LakeBodyParams::depth>("depth")
            .Member<&LakeBodyParams::windRippleAmplitude>("windRippleAmplitude")
            .Member<&LakeBodyParams::windRippleScale>("windRippleScale")
            .Member<&LakeBodyParams::damping>("damping")
            .Member<&LakeBodyParams::boundsMin>("boundsMin")
            .Member<&LakeBodyParams::boundsMax>("boundsMax");

        context->Register<WaterfallBodyParams>("WaterfallBodyParams")
            .Member<&WaterfallBodyParams::enabled>("enabled")
            .Member<&WaterfallBodyParams::topElevation>("topElevation")
            .Member<&WaterfallBodyParams::dropHeight>("dropHeight")
            .Member<&WaterfallBodyParams::width>("width")
            .Member<&WaterfallBodyParams::flowSpeed>("flowSpeed")
            .Member<&WaterfallBodyParams::flowMapStrength>("flowMapStrength")
            .Member<&WaterfallBodyParams::flowUvScale>("flowUvScale")
            .Member<&WaterfallBodyParams::foamTrim>("foamTrim")
            .Member<&WaterfallBodyParams::mistIntensity>("mistIntensity")
            .Member<&WaterfallBodyParams::boundsMin>("boundsMin")
            .Member<&WaterfallBodyParams::boundsMax>("boundsMax")
            .Member<&WaterfallBodyParams::modelMatrix>("modelMatrix");

        context->Register<InfiniteOceanMeshSettings>("InfiniteOceanMeshSettings")
            .Member<&InfiniteOceanMeshSettings::worldExtent>("worldExtent")
            .Property(min, Any(16.f))
            .Property(max, Any(1000000.f))
            .Member<&InfiniteOceanMeshSettings::lodLevels>("lodLevels")
            .Property(min, Any(1u))
            .Property(max, Any(10u))
            .Member<&InfiniteOceanMeshSettings::patchSubdivisions>("patchSubdivisions")
            .Property(min, Any(2u))
            .Property(max, Any(64u))
            .Member<&InfiniteOceanMeshSettings::lodSplitRatio>("lodSplitRatio")
            .Property(min, Any(0.5f))
            .Property(max, Any(16.f))
            .Member<&InfiniteOceanMeshSettings::followCameraXZ>("followCameraXZ");

        context->Register<SimpleMeshSettings>("SimpleMeshSettings")
            .Member<&SimpleMeshSettings::tessX>("tessX")
            .Property(min, Any(1u))
            .Property(max, Any(512u))
            .Member<&SimpleMeshSettings::tessZ>("tessZ")
            .Property(min, Any(1u))
            .Property(max, Any(512u))
            .Member<&SimpleMeshSettings::doubleSided>("doubleSided");

        context->Register<CustomMeshSettings>("CustomMeshSettings")
            .Member<&CustomMeshSettings::meshAsset>("meshAsset")
            .Member<&CustomMeshSettings::fallback>("fallback");

        context->Register<BuoyancyPontoon>("BuoyancyPontoon")
            .Member<&BuoyancyPontoon::localOffset>("localOffset")
            .Member<&BuoyancyPontoon::radius>("radius")
            .Member<&BuoyancyPontoon::volumeWeight>("volumeWeight");

        context->Register<BuoyancySettings>("BuoyancySettings")
            .Member<&BuoyancySettings::fluidDensity>("fluidDensity")
            .Member<&BuoyancySettings::gravity>("gravity")
            .Member<&BuoyancySettings::linearDrag>("linearDrag")
            .Member<&BuoyancySettings::angularDrag>("angularDrag")
            .Member<&BuoyancySettings::flowDriveScale>("flowDriveScale")
            .Member<&BuoyancySettings::maxAcceleration>("maxAcceleration");

        context->Register<WaterWakeSettings>("WaterWakeSettings")
            .Member<&WaterWakeSettings::enabled>("enabled")
            .Property(label, Any(std::string_view("Enable Wake Emission")))
            .Member<&WaterWakeSettings::minRelativeSpeed>("minRelativeSpeed")
            .Property(min, Any(0.f))
            .Property(max, Any(WaterStateLimits::MAX_SPEED))
            .Member<&WaterWakeSettings::emitIntervalSeconds>("emitIntervalSeconds")
            .Property(min, Any(0.01f))
            .Property(max, Any(60.f))
            .Member<&WaterWakeSettings::amplitudeScale>("amplitudeScale")
            .Property(min, Any(0.f))
            .Property(max, Any(10.f))
            .Member<&WaterWakeSettings::maxAmplitude>("maxAmplitude")
            .Property(min, Any(0.005f))
            .Property(max, Any(WaterStateLimits::MAX_WAVE_AMPLITUDE))
            .Member<&WaterWakeSettings::baseRadius>("baseRadius")
            .Property(min, Any(0.05f))
            .Property(max, Any(WaterStateLimits::MAX_PARTICLE_RADIUS))
            .Member<&WaterWakeSettings::dispersionSpeed>("dispersionSpeed")
            .Property(min, Any(0.05f))
            .Property(max, Any(WaterStateLimits::MAX_SPEED))
            .Member<&WaterWakeSettings::lifetimeSeconds>("lifetimeSeconds")
            .Property(min, Any(0.05f))
            .Property(max, Any(WaterStateLimits::MAX_PARTICLE_LIFETIME));

        context->Register<WaterReflectionSettings>("WaterReflectionSettings")
            .Member<&WaterReflectionSettings::enabled>("enabled")
            .Member<&WaterReflectionSettings::fresnelPower>("fresnelPower")
            .Member<&WaterReflectionSettings::minReflectivity>("minReflectivity")
            .Member<&WaterReflectionSettings::roughness>("roughness")
            .Member<&WaterReflectionSettings::ssrIntensity>("ssrIntensity");

        context->Register<WaterScatteringSettings>("WaterScatteringSettings")
            .Member<&WaterScatteringSettings::deepColor>("deepColor")
            .Member<&WaterScatteringSettings::shallowColor>("shallowColor")
            .Member<&WaterScatteringSettings::subsurfaceColor>("subsurfaceColor")
            .Member<&WaterScatteringSettings::absorptionScale>("absorptionScale")
            .Member<&WaterScatteringSettings::subsurfaceIntensity>("subsurfaceIntensity");

        context->Register<WaterRefractionSettings>("WaterRefractionSettings")
            .Member<&WaterRefractionSettings::enabled>("enabled")
            .Member<&WaterRefractionSettings::indexOfRefraction>("indexOfRefraction")
            .Member<&WaterRefractionSettings::distortionScale>("distortionScale")
            .Member<&WaterRefractionSettings::clarityDistance>("clarityDistance");

        context->Register<WaterFoamSettings>("WaterFoamSettings")
            .Member<&WaterFoamSettings::enabled>("enabled")
            .Member<&WaterFoamSettings::tint>("tint")
            .Member<&WaterFoamSettings::shorelineFoamWidth>("shorelineFoamWidth")
            .Member<&WaterFoamSettings::crestFoamScale>("crestFoamScale")
            .Member<&WaterFoamSettings::wakeFoamScale>("wakeFoamScale");

        context->Register<WaterShadingSettings>("WaterShadingSettings")
            .Member<&WaterShadingSettings::reflection>("reflection")
            .Member<&WaterShadingSettings::scattering>("scattering")
            .Member<&WaterShadingSettings::refraction>("refraction")
            .Member<&WaterShadingSettings::foam>("foam")
            .Member<&WaterShadingSettings::debugView>("debugView");

        context->Register<WaterWeatherBinding>("WaterWeatherBinding")
            .Member<&WaterWeatherBinding::driveWind>("driveWind")
            .Property(label, Any(std::string_view("Drive Wind from Weather")))
            .Member<&WaterWeatherBinding::windToWaveScale>("windToWaveScale")
            .Member<&WaterWeatherBinding::requireWeather>("requireWeather")
            .Property(label, Any(std::string_view("Require Weather Source")));

        context->Register<WaterGlobalState>("WaterGlobalState")
            .Member<&WaterGlobalState::wind>("wind")
            .Member<&WaterGlobalState::ambientCurrent>("ambientCurrent")
            .Member<&WaterGlobalState::waterLevelOffset>("waterLevelOffset")
            .Member<&WaterGlobalState::foamScale>("foamScale");

        context->Register<WaterConfig>("WaterConfig")
            .Member<&WaterConfig::initial>("initial")
            .Property(label, Any(std::string_view("Initial Water Global State")))
            .Member<&WaterConfig::defaultOcean>("defaultOcean")
            .Member<&WaterConfig::defaultGerstner>("defaultGerstner")
            .Member<&WaterConfig::enableDefaultOcean>("enableDefaultOcean")
            .Member<&WaterConfig::stepSeconds>("stepSeconds")
            .Property(min, Any(WaterLimits::MIN_STEP_SECONDS))
            .Property(max, Any(WaterLimits::MAX_STEP_SECONDS))
            .Member<&WaterConfig::timeScale>("timeScale")
            .Property(min, Any(0.0))
            .Property(max, Any(WaterLimits::MAX_TIME_SCALE))
            .Member<&WaterConfig::maxSteps>("maxSteps")
            .Property(min, Any(1u))
            .Property(max, Any(WaterLimits::MAX_STEPS))
            .Member<&WaterConfig::commandCapacity>("commandCapacity")
            .Property(min, Any(1u))
            .Property(max, Any(WaterLimits::MAX_COMMAND_CAPACITY))
            .Member<&WaterConfig::paused>("paused");

        context->Register<OceanWaterComponentData>("OceanWaterComponentData")
            .Member<&OceanWaterComponentData::params>("params")
            .Member<&OceanWaterComponentData::gerstner>("gerstner")
            .Member<&OceanWaterComponentData::enableWaveParticles>("enableWaveParticles")
            .Member<&OceanWaterComponentData::waveParticle>("waveParticle")
            .Member<&OceanWaterComponentData::geometry>("geometry")
            .Member<&OceanWaterComponentData::shading>("shading")
            .Member<&OceanWaterComponentData::weather>("weather");

        context->Register<RiverWaterComponentData>("RiverWaterComponentData")
            .Member<&RiverWaterComponentData::params>("params")
            .Member<&RiverWaterComponentData::flowMapAsset>("flowMapAsset")
            .Property(label, Any(std::string_view("Flow Map Asset")))
            .Member<&RiverWaterComponentData::customMeshAsset>("customMeshAsset")
            .Property(label, Any(std::string_view("Custom Mesh Asset")))
            .Member<&RiverWaterComponentData::waveParticle>("waveParticle")
            .Member<&RiverWaterComponentData::geometry>("geometry")
            .Member<&RiverWaterComponentData::shading>("shading")
            .Member<&RiverWaterComponentData::weather>("weather");

        context->Register<LakeWaterComponentData>("LakeWaterComponentData")
            .Member<&LakeWaterComponentData::params>("params")
            .Member<&LakeWaterComponentData::waveParticle>("waveParticle")
            .Member<&LakeWaterComponentData::geometry>("geometry")
            .Member<&LakeWaterComponentData::shading>("shading")
            .Member<&LakeWaterComponentData::weather>("weather");

        context->Register<WaterfallWaterComponentData>("WaterfallWaterComponentData")
            .Member<&WaterfallWaterComponentData::params>("params")
            .Member<&WaterfallWaterComponentData::flowMapAsset>("flowMapAsset")
            .Property(label, Any(std::string_view("Flow Map Asset")))
            .Member<&WaterfallWaterComponentData::customMeshAsset>("customMeshAsset")
            .Property(label, Any(std::string_view("Custom Mesh Asset")))
            .Member<&WaterfallWaterComponentData::geometry>("geometry")
            .Member<&WaterfallWaterComponentData::shading>("shading")
            .Member<&WaterfallWaterComponentData::weather>("weather");

        context->Register<WaterSurfaceDrifterComponentData>("WaterSurfaceDrifterComponentData")
            .Member<&WaterSurfaceDrifterComponentData::enabled>("enabled")
            .Member<&WaterSurfaceDrifterComponentData::driftScale>("driftScale")
            .Property(label, Any(std::string_view("Drift Scale")))
            .Property(min, Any(0.f))
            .Property(max, Any(100.f))
            .Member<&WaterSurfaceDrifterComponentData::normalBlend>("normalBlend")
            .Property(min, Any(0.f))
            .Property(max, Any(1.f))
            .Member<&WaterSurfaceDrifterComponentData::verticalOffset>("verticalOffset")
            .Property(min, Any(-100.f))
            .Property(max, Any(100.f));

        context->Register<WaterBuoyancyComponentData>("WaterBuoyancyComponentData")
            .Member<&WaterBuoyancyComponentData::enabled>("enabled")
            .Member<&WaterBuoyancyComponentData::buoyancy>("buoyancy")
            .Member<&WaterBuoyancyComponentData::wake>("wake")
            .Member<&WaterBuoyancyComponentData::pontoonCount>("pontoonCount")
            .Property(label, Any(std::string_view("Pontoon Count")))
            .Property(min, Any(1u))
            .Property(max, Any(MAX_BUOYANCY_PONTOONS))
            .Member<&WaterBuoyancyComponentData::pontoons>("pontoons")
            .Member<&WaterBuoyancyComponentData::massOverride>("massOverride")
            .Property(label, Any(std::string_view("Mass Override (0 = Physics)")))
            .Property(min, Any(0.f))
            .Property(max, Any(1e9f));

        // Publish Water component and subsystem persistence schemas without loading Water.World into headless tools.
        auto      *factory         = ComponentFactory::Get();
        const bool oceanRegistered = factory->RegisterPersistentDataType<OceanWaterComponentData>(
            kOceanWaterComponentName,
            &ComponentFactory::ValidatePersistentData<OceanWaterComponentData, &ValidateWaterSchema<OceanWaterComponentData, &ValidateOceanWaterComponentData>>);
        const bool riverRegistered = factory->RegisterPersistentDataType<RiverWaterComponentData>(
            kRiverWaterComponentName,
            &ComponentFactory::ValidatePersistentData<RiverWaterComponentData, &ValidateWaterSchema<RiverWaterComponentData, &ValidateRiverWaterComponentData>>);
        const bool lakeRegistered = factory->RegisterPersistentDataType<LakeWaterComponentData>(
            kLakeWaterComponentName,
            &ComponentFactory::ValidatePersistentData<LakeWaterComponentData, &ValidateWaterSchema<LakeWaterComponentData, &ValidateLakeWaterComponentData>>);
        const bool waterfallRegistered = factory->RegisterPersistentDataType<WaterfallWaterComponentData>(
            kWaterfallWaterComponentName,
            &ComponentFactory::ValidatePersistentData<WaterfallWaterComponentData, &ValidateWaterSchema<WaterfallWaterComponentData, &ValidateWaterfallWaterComponentData>>);
        const bool drifterRegistered = factory->RegisterPersistentDataType<WaterSurfaceDrifterComponentData>(
            kWaterSurfaceDrifterComponentName,
            &ComponentFactory::ValidatePersistentData<WaterSurfaceDrifterComponentData,
                                                      &ValidateWaterSchema<WaterSurfaceDrifterComponentData, &ValidateWaterSurfaceDrifterComponentData>>);
        const bool buoyancyRegistered = factory->RegisterPersistentDataType<WaterBuoyancyComponentData>(
            kWaterBuoyancyComponentName,
            &ComponentFactory::ValidatePersistentData<WaterBuoyancyComponentData, &ValidateWaterSchema<WaterBuoyancyComponentData, &ValidateBuoyancyComponentData>>);
        SKY_ASSERT(oceanRegistered && riverRegistered && lakeRegistered && waterfallRegistered && drifterRegistered && buoyancyRegistered);
        (void)oceanRegistered;
        (void)riverRegistered;
        (void)lakeRegistered;
        (void)waterfallRegistered;
        (void)drifterRegistered;
        (void)buoyancyRegistered;

        const bool subsystemRegistered = WorldSubSystemRegistry::Get().RegisterPersistentSchema<WaterConfig>(
            Name("Water"),
            [](const WaterConfig &config, std::string &reason) {
                const auto result = ValidateWaterConfig(config);
                reason            = result ? result->message : std::string{};
                return !result;
            },
            true);
        SKY_ASSERT(subsystemRegistered);
        (void)subsystemRegistered;
    }
} // namespace sky::water
