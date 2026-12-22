//
// Created on 2026/12/17.
//

#include <core/math/Matrix4.h>
#include <framework/serialization/PropertyCommon.h>
#include <framework/serialization/SerializationContext.h>
#include <string>
#include <string_view>
#include <water/WaterIntegration.h>
#include <water/WaterPhysics.h>
#include <water/assets/WaterArchive.h>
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
    void RegisterWaterMetadata(SerializationContext *context)
    {
        if (context == nullptr)
            return;

        constexpr auto assetType = static_cast<uint32_t>(CommonPropertyKey::ASSET_TYPE);
        constexpr auto label     = static_cast<uint32_t>(CommonPropertyKey::LABEL);
        constexpr auto min       = static_cast<uint32_t>(CommonPropertyKey::RANGE_MIN);
        constexpr auto max       = static_cast<uint32_t>(CommonPropertyKey::RANGE_MAX);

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
            .Enum(WaterDebugView::FFT_CASCADES, "FFT Cascades");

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

        context->Register<OceanBodyParams>("OceanBodyParams")
            .Member<&OceanBodyParams::enabled>("enabled")
            .Member<&OceanBodyParams::infinite>("infinite")
            .Member<&OceanBodyParams::seaLevel>("seaLevel")
            .Member<&OceanBodyParams::bedElevation>("bedElevation")
            .Member<&OceanBodyParams::boundsMin>("boundsMin")
            .Member<&OceanBodyParams::boundsMax>("boundsMax")
            .Member<&OceanBodyParams::fft>("fft")
            .Member<&OceanBodyParams::wavelet>("wavelet")
            .Member<&OceanBodyParams::procedural>("procedural");

        context->Register<RiverBodyParams>("RiverBodyParams")
            .Member<&RiverBodyParams::enabled>("enabled")
            .Member<&RiverBodyParams::surfaceElevation>("surfaceElevation")
            .Member<&RiverBodyParams::channelHalfWidth>("channelHalfWidth")
            .Member<&RiverBodyParams::channelDepth>("channelDepth")
            .Member<&RiverBodyParams::flowVelocity>("flowVelocity")
            .Member<&RiverBodyParams::flowMapStrength>("flowMapStrength")
            .Member<&RiverBodyParams::flowUvScale>("flowUvScale")
            .Member<&RiverBodyParams::flowMapAsset>("flowMapAsset")
            .Property(assetType, Any(std::string("AuroraTexture")))
            .Member<&RiverBodyParams::customMeshAsset>("customMeshAsset")
            .Property(assetType, Any(std::string("AuroraMesh")))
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
            .Member<&WaterfallBodyParams::flowMapAsset>("flowMapAsset")
            .Property(assetType, Any(std::string("AuroraTexture")))
            .Member<&WaterfallBodyParams::customMeshAsset>("customMeshAsset")
            .Property(assetType, Any(std::string("AuroraMesh")))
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
            .Property(assetType, Any(std::string("AuroraMesh")))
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
    }
} // namespace sky::water
