//
// Created on 2026/12/17.
//

#include <water/assets/WaterArchive.h>

#include <core/math/Matrix4.h>
#include <framework/serialization/BinaryArchive.h>
#include <water/body/LakeWaterBody.h>
#include <water/body/OceanWaterBody.h>
#include <water/body/RiverWaterBody.h>
#include <water/body/WaterfallWaterBody.h>
#include <water/geometry/CustomMeshGeometry.h>
#include <water/geometry/InfiniteOceanGeometry.h>
#include <water/geometry/SimpleMeshGeometry.h>
#include <water/wave/CompositeWaveSimulator.h>
#include <water/wave/GerstnerWaveSimulator.h>
#include <water/wave/WaveParticleSimulator.h>

namespace sky::water {
    namespace {
        constexpr uint32_t PRESET_MAGIC     = 0x57545053;
        constexpr uint32_t BODY_MAGIC       = 0x5754424F;
        constexpr uint32_t CHECKPOINT_MAGIC = 0x5754434D;
        constexpr uint32_t SYNC_MAGIC       = 0x57545359;
        constexpr uint32_t VERSION          = 5;

        void SaveVec2(BinaryOutputArchive &ar, const Vector2 &v)
        {
            ar.SaveValue(v.x);
            ar.SaveValue(v.y);
        }

        void LoadVec2(BinaryInputArchive &ar, Vector2 &v)
        {
            ar.LoadValue(v.x);
            ar.LoadValue(v.y);
        }

        void SaveVec3(BinaryOutputArchive &ar, const Vector3 &v)
        {
            ar.SaveValue(v.x);
            ar.SaveValue(v.y);
            ar.SaveValue(v.z);
        }

        void LoadVec3(BinaryInputArchive &ar, Vector3 &v)
        {
            ar.LoadValue(v.x);
            ar.LoadValue(v.y);
            ar.LoadValue(v.z);
        }

        void SaveMat4(BinaryOutputArchive &ar, const Matrix4 &m)
        {
            for (float v : m.v)
                ar.SaveValue(v);
        }

        void LoadMat4(BinaryInputArchive &ar, Matrix4 &m)
        {
            for (float &v : m.v)
                ar.LoadValue(v);
        }

        void SaveBool(BinaryOutputArchive &ar, bool v)
        {
            ar.SaveValue(static_cast<uint32_t>(v ? 1u : 0u));
        }

        bool LoadBool(BinaryInputArchive &ar, bool &out)
        {
            uint32_t raw = 0;
            ar.LoadValue(raw);
            if (!ar.IsValid() || raw > 1u)
                return false;
            out = (raw != 0u);
            return true;
        }

        void SaveGlobalState(BinaryOutputArchive &ar, const WaterGlobalState &s)
        {
            SaveVec3(ar, s.wind);
            SaveVec2(ar, s.ambientCurrent);
            ar.SaveValue(s.waterLevelOffset);
            ar.SaveValue(s.foamScale);
        }

        bool LoadGlobalState(BinaryInputArchive &ar, WaterGlobalState &s)
        {
            LoadVec3(ar, s.wind);
            LoadVec2(ar, s.ambientCurrent);
            ar.LoadValue(s.waterLevelOffset);
            ar.LoadValue(s.foamScale);
            return ar.IsValid();
        }

        void SaveGerstnerConfig(BinaryOutputArchive &ar, const GerstnerWaveConfig &g)
        {
            ar.SaveValue(g.waveCount);
            for (const auto &w : g.waves) {
                ar.SaveValue(w.wavelength);
                ar.SaveValue(w.amplitude);
                ar.SaveValue(w.steepness);
                ar.SaveValue(w.directionRadians);
                ar.SaveValue(w.speedScale);
                ar.SaveValue(w.phaseOffset);
            }
        }

        bool LoadGerstnerConfig(BinaryInputArchive &ar, GerstnerWaveConfig &g)
        {
            ar.LoadValue(g.waveCount);
            for (auto &w : g.waves) {
                ar.LoadValue(w.wavelength);
                ar.LoadValue(w.amplitude);
                ar.LoadValue(w.steepness);
                ar.LoadValue(w.directionRadians);
                ar.LoadValue(w.speedScale);
                ar.LoadValue(w.phaseOffset);
            }
            return ar.IsValid();
        }

        void SaveOceanFftSettings(BinaryOutputArchive &ar, const OceanFftSettings &f)
        {
            SaveBool(ar, f.enabled);
            ar.SaveValue(f.fetchMeters);
            ar.SaveValue(f.amplitudeScale);
            ar.SaveValue(f.choppiness);
            ar.SaveValue(f.foamScale);
            for (float v : f.cascadeLengths)
                ar.SaveValue(v);
            for (float v : f.cascadeAmpBoosts)
                ar.SaveValue(v);
            for (float v : f.cascadeChopScales)
                ar.SaveValue(v);
            for (float v : f.cascadeFoamBiases)
                ar.SaveValue(v);
            for (float v : f.cascadeDirAligns)
                ar.SaveValue(v);
            for (uint32_t v : f.cascadeSeeds)
                ar.SaveValue(v);
        }

        bool LoadOceanFftSettings(BinaryInputArchive &ar, OceanFftSettings &f)
        {
            bool ok = LoadBool(ar, f.enabled);
            ar.LoadValue(f.fetchMeters);
            ar.LoadValue(f.amplitudeScale);
            ar.LoadValue(f.choppiness);
            ar.LoadValue(f.foamScale);
            for (float &v : f.cascadeLengths)
                ar.LoadValue(v);
            for (float &v : f.cascadeAmpBoosts)
                ar.LoadValue(v);
            for (float &v : f.cascadeChopScales)
                ar.LoadValue(v);
            for (float &v : f.cascadeFoamBiases)
                ar.LoadValue(v);
            for (float &v : f.cascadeDirAligns)
                ar.LoadValue(v);
            for (uint32_t &v : f.cascadeSeeds)
                ar.LoadValue(v);
            return ok && ar.IsValid() && !ValidateOceanFftSettings(f);
        }

        void SaveWhirlpoolFeature(BinaryOutputArchive &ar, const OceanWhirlpoolFeature &w)
        {
            SaveBool(ar, w.enabled);
            ar.SaveValue(static_cast<uint32_t>(w.mode));
            SaveVec2(ar, w.centerXZ);
            ar.SaveValue(w.outerRadius);
            ar.SaveValue(w.coreRadius);
            ar.SaveValue(w.seamRadiusRatio);
            ar.SaveValue(w.tangentialSpeed);
            ar.SaveValue(w.inflowSpeed);
            ar.SaveValue(w.drawdownDepth);
            ar.SaveValue(w.spiralArms);
            ar.SaveValue(w.spiralTwist);
            ar.SaveValue(w.spiralWaveAmp);
            ar.SaveValue(w.foamIntensity);
            ar.SaveValue(w.throatMist);
            ar.SaveValue(w.seed);
        }

        bool LoadWhirlpoolFeature(BinaryInputArchive &ar, OceanWhirlpoolFeature &w)
        {
            bool     ok      = LoadBool(ar, w.enabled);
            uint32_t rawMode = 0;
            ar.LoadValue(rawMode);
            if (!ok || !ar.IsValid() || rawMode >= static_cast<uint32_t>(WhirlpoolMode::END))
                return false;
            w.mode = static_cast<WhirlpoolMode>(rawMode);
            LoadVec2(ar, w.centerXZ);
            ar.LoadValue(w.outerRadius);
            ar.LoadValue(w.coreRadius);
            ar.LoadValue(w.seamRadiusRatio);
            ar.LoadValue(w.tangentialSpeed);
            ar.LoadValue(w.inflowSpeed);
            ar.LoadValue(w.drawdownDepth);
            ar.LoadValue(w.spiralArms);
            ar.LoadValue(w.spiralTwist);
            ar.LoadValue(w.spiralWaveAmp);
            ar.LoadValue(w.foamIntensity);
            ar.LoadValue(w.throatMist);
            ar.LoadValue(w.seed);
            return ar.IsValid() && !ValidateOceanWhirlpoolFeature(w);
        }

        void SaveBreakingWaveFeature(BinaryOutputArchive &ar, const OceanBreakingWaveFeature &b)
        {
            SaveBool(ar, b.enabled);
            ar.SaveValue(static_cast<uint32_t>(b.mode));
            SaveVec2(ar, b.centerXZ);
            SaveVec2(ar, b.directionXZ);
            ar.SaveValue(b.crestLength);
            ar.SaveValue(b.wavelength);
            ar.SaveValue(b.waveHeight);
            ar.SaveValue(b.curlStrength);
            ar.SaveValue(b.barrelThickness);
            ar.SaveValue(b.phase);
            ar.SaveValue(b.cycleDuration);
            ar.SaveValue(b.phaseOffset);
            SaveBool(ar, b.autoLoop);
            ar.SaveValue(b.foamIntensity);
            ar.SaveValue(b.sprayIntensity);
            ar.SaveValue(b.trailLength);
            SaveBool(ar, b.emitImpactRipple);
        }

        bool LoadBreakingWaveFeature(BinaryInputArchive &ar, OceanBreakingWaveFeature &b)
        {
            bool     ok      = LoadBool(ar, b.enabled);
            uint32_t rawMode = 0;
            ar.LoadValue(rawMode);
            if (!ok || !ar.IsValid() || rawMode >= static_cast<uint32_t>(BreakingWaveMode::END))
                return false;
            b.mode = static_cast<BreakingWaveMode>(rawMode);
            LoadVec2(ar, b.centerXZ);
            LoadVec2(ar, b.directionXZ);
            ar.LoadValue(b.crestLength);
            ar.LoadValue(b.wavelength);
            ar.LoadValue(b.waveHeight);
            ar.LoadValue(b.curlStrength);
            ar.LoadValue(b.barrelThickness);
            ar.LoadValue(b.phase);
            ar.LoadValue(b.cycleDuration);
            ar.LoadValue(b.phaseOffset);
            ok = ok && LoadBool(ar, b.autoLoop);
            ar.LoadValue(b.foamIntensity);
            ar.LoadValue(b.sprayIntensity);
            ar.LoadValue(b.trailLength);
            ok = ok && LoadBool(ar, b.emitImpactRipple);
            return ok && ar.IsValid() && !ValidateOceanBreakingWaveFeature(b);
        }

        void SaveAnomalyLists(BinaryOutputArchive &ar,
                              std::span<const OceanWhirlpoolFeature> whirlpools,
                              std::span<const OceanBreakingWaveFeature> breakingWaves)
        {
            ar.SaveValue(static_cast<uint32_t>(whirlpools.size()));
            for (const auto &w : whirlpools)
                SaveWhirlpoolFeature(ar, w);
            ar.SaveValue(static_cast<uint32_t>(breakingWaves.size()));
            for (const auto &b : breakingWaves)
                SaveBreakingWaveFeature(ar, b);
        }

        bool LoadAnomalyLists(BinaryInputArchive &ar,
                              std::vector<OceanWhirlpoolFeature> &whirlpools,
                              std::vector<OceanBreakingWaveFeature> &breakingWaves)
        {
            uint32_t wpCount = 0;
            ar.LoadValue(wpCount);
            if (!ar.IsValid() || wpCount > WaterStateLimits::MAX_OCEAN_WHIRLPOOLS)
                return false;
            whirlpools.clear();
            whirlpools.reserve(wpCount);
            for (uint32_t i = 0; i < wpCount; ++i) {
                OceanWhirlpoolFeature w;
                if (!LoadWhirlpoolFeature(ar, w))
                    return false;
                whirlpools.push_back(w);
            }
            uint32_t bwCount = 0;
            ar.LoadValue(bwCount);
            if (!ar.IsValid() || bwCount > WaterStateLimits::MAX_OCEAN_BREAKING_WAVES)
                return false;
            breakingWaves.clear();
            breakingWaves.reserve(bwCount);
            for (uint32_t i = 0; i < bwCount; ++i) {
                OceanBreakingWaveFeature b;
                if (!LoadBreakingWaveFeature(ar, b))
                    return false;
                breakingWaves.push_back(b);
            }
            return ar.IsValid() && !ValidateOceanAnomalies(whirlpools, breakingWaves);
        }

        void SaveOceanParams(BinaryOutputArchive &ar, const OceanBodyParams &o)
        {
            SaveBool(ar, o.enabled);
            SaveBool(ar, o.infinite);
            ar.SaveValue(o.seaLevel);
            ar.SaveValue(o.bedElevation);
            SaveVec3(ar, o.boundsMin);
            SaveVec3(ar, o.boundsMax);
            SaveOceanFftSettings(ar, o.fft);
            SaveBool(ar, o.wavelet.enabled);
            ar.SaveValue(o.wavelet.amplitude);
            ar.SaveValue(o.wavelet.frequencyScale);
            ar.SaveValue(o.wavelet.propagationSpeed);
            ar.SaveValue(o.wavelet.damping);
            SaveBool(ar, o.procedural.shoreline.enabled);
            ar.SaveValue(o.procedural.shoreline.depthThreshold);
            ar.SaveValue(o.procedural.shoreline.surgeAmplitude);
            ar.SaveValue(o.procedural.shoreline.foamIntensity);
            ar.SaveValue(o.procedural.shoreline.falloffDistance);
            SaveBool(ar, o.procedural.current.enabled);
            SaveVec2(ar, o.procedural.current.velocity);
            ar.SaveValue(o.procedural.current.swirlScale);
            SaveBool(ar, o.procedural.breakingWave.enabled);
            ar.SaveValue(o.procedural.breakingWave.crestThreshold);
            ar.SaveValue(o.procedural.breakingWave.forwardRoll);
            ar.SaveValue(o.procedural.breakingWave.foamGeneration);
            SaveBool(ar, o.procedural.whirlpool.enabled);
            SaveVec2(ar, o.procedural.whirlpool.centerXZ);
            ar.SaveValue(o.procedural.whirlpool.outerRadius);
            ar.SaveValue(o.procedural.whirlpool.coreRadius);
            ar.SaveValue(o.procedural.whirlpool.tangentialSpeed);
            ar.SaveValue(o.procedural.whirlpool.drawdownDepth);
            SaveAnomalyLists(ar, o.whirlpools, o.breakingWaves);
        }

        bool LoadOceanParams(BinaryInputArchive &ar, OceanBodyParams &o)
        {
            bool ok = LoadBool(ar, o.enabled);
            ok = ok && LoadBool(ar, o.infinite);
            ar.LoadValue(o.seaLevel);
            ar.LoadValue(o.bedElevation);
            LoadVec3(ar, o.boundsMin);
            LoadVec3(ar, o.boundsMax);
            ok = ok && LoadOceanFftSettings(ar, o.fft);
            ok = ok && LoadBool(ar, o.wavelet.enabled);
            ar.LoadValue(o.wavelet.amplitude);
            ar.LoadValue(o.wavelet.frequencyScale);
            ar.LoadValue(o.wavelet.propagationSpeed);
            ar.LoadValue(o.wavelet.damping);
            ok = ok && LoadBool(ar, o.procedural.shoreline.enabled);
            ar.LoadValue(o.procedural.shoreline.depthThreshold);
            ar.LoadValue(o.procedural.shoreline.surgeAmplitude);
            ar.LoadValue(o.procedural.shoreline.foamIntensity);
            ar.LoadValue(o.procedural.shoreline.falloffDistance);
            ok = ok && LoadBool(ar, o.procedural.current.enabled);
            LoadVec2(ar, o.procedural.current.velocity);
            ar.LoadValue(o.procedural.current.swirlScale);
            ok = ok && LoadBool(ar, o.procedural.breakingWave.enabled);
            ar.LoadValue(o.procedural.breakingWave.crestThreshold);
            ar.LoadValue(o.procedural.breakingWave.forwardRoll);
            ar.LoadValue(o.procedural.breakingWave.foamGeneration);
            ok = ok && LoadBool(ar, o.procedural.whirlpool.enabled);
            LoadVec2(ar, o.procedural.whirlpool.centerXZ);
            ar.LoadValue(o.procedural.whirlpool.outerRadius);
            ar.LoadValue(o.procedural.whirlpool.coreRadius);
            ar.LoadValue(o.procedural.whirlpool.tangentialSpeed);
            ar.LoadValue(o.procedural.whirlpool.drawdownDepth);
            ok = ok && LoadAnomalyLists(ar, o.whirlpools, o.breakingWaves);
            return ok && ar.IsValid();
        }

        void SaveShading(BinaryOutputArchive &ar, const WaterShadingSettings &s)
        {
            SaveBool(ar, s.reflection.enabled);
            ar.SaveValue(s.reflection.fresnelPower);
            ar.SaveValue(s.reflection.minReflectivity);
            ar.SaveValue(s.reflection.roughness);
            ar.SaveValue(s.reflection.ssrIntensity);
            SaveVec3(ar, s.scattering.deepColor);
            SaveVec3(ar, s.scattering.shallowColor);
            SaveVec3(ar, s.scattering.subsurfaceColor);
            ar.SaveValue(s.scattering.absorptionScale);
            ar.SaveValue(s.scattering.subsurfaceIntensity);
            SaveBool(ar, s.refraction.enabled);
            ar.SaveValue(s.refraction.indexOfRefraction);
            ar.SaveValue(s.refraction.distortionScale);
            ar.SaveValue(s.refraction.clarityDistance);
            SaveBool(ar, s.foam.enabled);
            SaveVec3(ar, s.foam.tint);
            ar.SaveValue(s.foam.shorelineFoamWidth);
            ar.SaveValue(s.foam.crestFoamScale);
            ar.SaveValue(s.foam.wakeFoamScale);
            ar.SaveValue(static_cast<uint32_t>(s.debugView));
        }

        bool LoadShading(BinaryInputArchive &ar, WaterShadingSettings &s)
        {
            uint32_t rawDebug = 0;
            bool     ok       = LoadBool(ar, s.reflection.enabled);
            ar.LoadValue(s.reflection.fresnelPower);
            ar.LoadValue(s.reflection.minReflectivity);
            ar.LoadValue(s.reflection.roughness);
            ar.LoadValue(s.reflection.ssrIntensity);
            LoadVec3(ar, s.scattering.deepColor);
            LoadVec3(ar, s.scattering.shallowColor);
            LoadVec3(ar, s.scattering.subsurfaceColor);
            ar.LoadValue(s.scattering.absorptionScale);
            ar.LoadValue(s.scattering.subsurfaceIntensity);
            ok = ok && LoadBool(ar, s.refraction.enabled);
            ar.LoadValue(s.refraction.indexOfRefraction);
            ar.LoadValue(s.refraction.distortionScale);
            ar.LoadValue(s.refraction.clarityDistance);
            ok = ok && LoadBool(ar, s.foam.enabled);
            LoadVec3(ar, s.foam.tint);
            ar.LoadValue(s.foam.shorelineFoamWidth);
            ar.LoadValue(s.foam.crestFoamScale);
            ar.LoadValue(s.foam.wakeFoamScale);
            ar.LoadValue(rawDebug);
            if (!ok || !ar.IsValid() || rawDebug >= static_cast<uint32_t>(WaterDebugView::END))
                return false;
            s.debugView = static_cast<WaterDebugView>(rawDebug);
            return !ValidateWaterShading(s).has_value();
        }

        bool SaveWaveSimulator(BinaryOutputArchive &ar,
                               const IWaterWaveSimulator &sim,
                               uint32_t                   depth,
                               uint32_t                  &remainingNodes)
        {
            if (depth > WaterStateLimits::MAX_BODY_COMPOSITE_DEPTH || remainingNodes == 0u)
                return false;
            --remainingNodes;
            ar.SaveValue(static_cast<uint32_t>(sim.GetKind()));
            switch (sim.GetKind()) {
            case WaterWaveSimulatorKind::GERSTNER: {
                const auto &g = static_cast<const GerstnerWaveSimulator &>(sim);
                SaveGerstnerConfig(ar, g.GetConfig());
                return ar.IsValid();
            }
            case WaterWaveSimulatorKind::WAVE_PARTICLE: {
                const auto &wp = static_cast<const WaveParticleSimulator &>(sim);
                ar.SaveValue(wp.GetConfig().maxParticles);
                ar.SaveValue(wp.GetConfig().globalDamping);
                ar.SaveValue(wp.GetConfig().foamTransferScale);
                return ar.IsValid();
            }
            case WaterWaveSimulatorKind::COMPOSITE: {
                const auto &comp  = static_cast<const CompositeWaveSimulator &>(sim);
                const auto &items = comp.GetSimulators();
                if (items.size() > WaterStateLimits::MAX_COMPOSITE_CHILDREN)
                    return false;
                const uint32_t count = static_cast<uint32_t>(items.size());
                ar.SaveValue(count);
                for (const auto &child : items) {
                    if (!child || !SaveWaveSimulator(ar, *child, depth + 1u, remainingNodes))
                        return false;
                }
                return ar.IsValid();
            }
            default:
                return false;
            }
        }

        bool LoadWaveSimulator(BinaryInputArchive                 &ar,
                               std::unique_ptr<IWaterWaveSimulator> &out,
                               uint32_t                            depth,
                               uint32_t                           &remainingNodes)
        {
            if (depth > WaterStateLimits::MAX_BODY_COMPOSITE_DEPTH || remainingNodes == 0u)
                return false;
            --remainingNodes;
            uint32_t rawKind = 0;
            ar.LoadValue(rawKind);
            if (!ar.IsValid() || rawKind >= static_cast<uint32_t>(WaterWaveSimulatorKind::END))
                return false;

            switch (static_cast<WaterWaveSimulatorKind>(rawKind)) {
            case WaterWaveSimulatorKind::GERSTNER: {
                GerstnerWaveConfig cfg;
                if (!LoadGerstnerConfig(ar, cfg) || ValidateGerstnerWaveConfig(cfg))
                    return false;
                out = std::make_unique<GerstnerWaveSimulator>(cfg);
                return true;
            }
            case WaterWaveSimulatorKind::WAVE_PARTICLE: {
                WaveParticleSimulatorConfig cfg;
                ar.LoadValue(cfg.maxParticles);
                ar.LoadValue(cfg.globalDamping);
                ar.LoadValue(cfg.foamTransferScale);
                if (!ar.IsValid() || ValidateWaveParticleSimulatorConfig(cfg))
                    return false;
                out = std::make_unique<WaveParticleSimulator>(cfg);
                return true;
            }
            case WaterWaveSimulatorKind::COMPOSITE: {
                uint32_t count = 0;
                ar.LoadValue(count);
                if (!ar.IsValid() || count > WaterStateLimits::MAX_COMPOSITE_CHILDREN)
                    return false;
                auto comp = std::make_unique<CompositeWaveSimulator>();
                for (uint32_t i = 0; i < count; ++i) {
                    std::unique_ptr<IWaterWaveSimulator> child;
                    if (!LoadWaveSimulator(ar, child, depth + 1u, remainingNodes))
                        return false;
                    comp->AddSimulator(std::move(child));
                }
                out = std::move(comp);
                return true;
            }
            default:
                return false;
            }
        }

        bool SaveGeometry(BinaryOutputArchive &ar, const IWaterGeometry &geom)
        {
            ar.SaveValue(static_cast<uint32_t>(geom.GetType()));
            switch (geom.GetType()) {
            case WaterGeometryType::INFINITE_OCEAN_MESH: {
                const auto &s = static_cast<const InfiniteOceanGeometry &>(geom).GetSettings();
                ar.SaveValue(s.worldExtent);
                ar.SaveValue(s.lodLevels);
                ar.SaveValue(s.patchSubdivisions);
                ar.SaveValue(s.lodSplitRatio);
                SaveBool(ar, s.followCameraXZ);
                return true;
            }
            case WaterGeometryType::SIMPLE_MESH: {
                const auto &s = static_cast<const SimpleMeshGeometry &>(geom).GetSettings();
                ar.SaveValue(s.tessX);
                ar.SaveValue(s.tessZ);
                SaveBool(ar, s.doubleSided);
                return true;
            }
            case WaterGeometryType::CUSTOM_MESH: {
                const auto &s = static_cast<const CustomMeshGeometry &>(geom).GetSettings();
                ar.SaveValue(s.meshAsset);
                ar.SaveValue(s.fallback.tessX);
                ar.SaveValue(s.fallback.tessZ);
                SaveBool(ar, s.fallback.doubleSided);
                return true;
            }
            default:
                return false;
            }
        }

        bool LoadGeometry(BinaryInputArchive &ar, std::unique_ptr<IWaterGeometry> &out)
        {
            uint32_t rawType = 0;
            ar.LoadValue(rawType);
            if (!ar.IsValid() || rawType >= static_cast<uint32_t>(WaterGeometryType::END))
                return false;

            switch (static_cast<WaterGeometryType>(rawType)) {
            case WaterGeometryType::INFINITE_OCEAN_MESH: {
                InfiniteOceanMeshSettings s;
                ar.LoadValue(s.worldExtent);
                ar.LoadValue(s.lodLevels);
                ar.LoadValue(s.patchSubdivisions);
                ar.LoadValue(s.lodSplitRatio);
                if (!LoadBool(ar, s.followCameraXZ) || !ar.IsValid() || ValidateInfiniteOceanMeshSettings(s))
                    return false;
                out = std::make_unique<InfiniteOceanGeometry>(s);
                return true;
            }
            case WaterGeometryType::SIMPLE_MESH: {
                SimpleMeshSettings s;
                ar.LoadValue(s.tessX);
                ar.LoadValue(s.tessZ);
                if (!LoadBool(ar, s.doubleSided) || !ar.IsValid() || ValidateSimpleMeshSettings(s))
                    return false;
                out = std::make_unique<SimpleMeshGeometry>(s);
                return true;
            }
            case WaterGeometryType::CUSTOM_MESH: {
                CustomMeshSettings s;
                ar.LoadValue(s.meshAsset);
                ar.LoadValue(s.fallback.tessX);
                ar.LoadValue(s.fallback.tessZ);
                if (!LoadBool(ar, s.fallback.doubleSided) || !ar.IsValid() || ValidateCustomMeshSettings(s))
                    return false;
                out = std::make_unique<CustomMeshGeometry>(s);
                return true;
            }
            default:
                return false;
            }
        }

        void SaveSync(BinaryOutputArchive &ar, const WaterWaveSyncState &sync)
        {
            ar.SaveValue(sync.serverWaveSeconds);
            ar.SaveValue(sync.phaseOffsetSeconds);
            ar.SaveValue(sync.authorityTick);
            SaveBool(ar, sync.synchronized);
        }

        bool LoadSync(BinaryInputArchive &ar, WaterWaveSyncState &sync)
        {
            ar.LoadValue(sync.serverWaveSeconds);
            ar.LoadValue(sync.phaseOffsetSeconds);
            ar.LoadValue(sync.authorityTick);
            return LoadBool(ar, sync.synchronized) && ar.IsValid();
        }

        bool Header(BinaryInputArchive &ar, uint32_t expectedMagic)
        {
            uint32_t magic   = 0;
            uint32_t version = 0;
            ar.LoadValue(magic);
            ar.LoadValue(version);
            return ar.IsValid() && magic == expectedMagic && version == VERSION;
        }

        WaterStatus Invalid(BinaryInputArchive &ar)
        {
            ar.Invalidate();
            return WaterError{WaterErrorCode::INCOMPATIBLE, "Invalid, truncated or unsupported Water payload"};
        }

        WaterStatus WriteResult(const BinaryOutputArchive &ar)
        {
            if (!ar.IsValid())
                return WaterError{WaterErrorCode::INCOMPATIBLE, "Water archive write failed"};
            return {};
        }
    } // namespace

    WaterStatus SaveWaterPreset(BinaryOutputArchive &archive, const WaterGlobalState &value)
    {
        if (const auto error = ValidateWaterGlobalState(value))
            return error;
        archive.SaveValue(PRESET_MAGIC);
        archive.SaveValue(VERSION);
        SaveGlobalState(archive, value);
        return WriteResult(archive);
    }

    WaterStatus LoadWaterPreset(BinaryInputArchive &archive, WaterGlobalState &out)
    {
        if (!Header(archive, PRESET_MAGIC))
            return Invalid(archive);
        WaterGlobalState value;
        if (!LoadGlobalState(archive, value) || ValidateWaterGlobalState(value))
            return Invalid(archive);
        out = value;
        return {};
    }

    WaterStatus SaveWaterBody(BinaryOutputArchive &archive, const IWaterBody &value)
    {
        if (const auto error = value.Validate())
            return error;
        if (!value.GetWaveSimulator() || !value.GetGeometry())
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Water body must own simulator and geometry"};

        archive.SaveValue(BODY_MAGIC);
        archive.SaveValue(VERSION);
        archive.SaveValue(value.GetId());
        archive.SaveValue(static_cast<uint32_t>(value.GetType()));

        switch (value.GetType()) {
        case WaterBodyType::OCEAN:
            SaveOceanParams(archive, static_cast<const OceanWaterBody &>(value).GetParams());
            break;
        case WaterBodyType::RIVER: {
            const auto &p = static_cast<const RiverWaterBody &>(value).GetParams();
            SaveBool(archive, p.enabled);
            archive.SaveValue(p.surfaceElevation);
            archive.SaveValue(p.channelHalfWidth);
            archive.SaveValue(p.channelDepth);
            SaveVec2(archive, p.flowVelocity);
            archive.SaveValue(p.flowMapStrength);
            archive.SaveValue(p.flowUvScale);
            archive.SaveValue(p.flowMapAsset);
            archive.SaveValue(p.customMeshAsset);
            SaveVec3(archive, p.boundsMin);
            SaveVec3(archive, p.boundsMax);
            SaveMat4(archive, p.modelMatrix);
            break;
        }
        case WaterBodyType::LAKE: {
            const auto &p = static_cast<const LakeWaterBody &>(value).GetParams();
            SaveBool(archive, p.enabled);
            archive.SaveValue(p.surfaceElevation);
            archive.SaveValue(p.depth);
            archive.SaveValue(p.windRippleAmplitude);
            archive.SaveValue(p.windRippleScale);
            archive.SaveValue(p.damping);
            SaveVec3(archive, p.boundsMin);
            SaveVec3(archive, p.boundsMax);
            break;
        }
        case WaterBodyType::WATERFALL: {
            const auto &p = static_cast<const WaterfallWaterBody &>(value).GetParams();
            SaveBool(archive, p.enabled);
            archive.SaveValue(p.topElevation);
            archive.SaveValue(p.dropHeight);
            archive.SaveValue(p.width);
            archive.SaveValue(p.flowSpeed);
            archive.SaveValue(p.flowMapStrength);
            archive.SaveValue(p.flowUvScale);
            archive.SaveValue(p.foamTrim);
            archive.SaveValue(p.mistIntensity);
            archive.SaveValue(p.flowMapAsset);
            archive.SaveValue(p.customMeshAsset);
            SaveVec3(archive, p.boundsMin);
            SaveVec3(archive, p.boundsMax);
            SaveMat4(archive, p.modelMatrix);
            break;
        }
        default:
            archive.Invalidate();
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Unsupported WaterBodyType"};
        }

        uint32_t remainingNodes = WaterStateLimits::MAX_COMPOSITE_NODES;
        if (!SaveWaveSimulator(archive, *value.GetWaveSimulator(), 0u, remainingNodes) ||
            !SaveGeometry(archive, *value.GetGeometry())) {
            archive.Invalidate();
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Failed to serialize water simulator or geometry"};
        }
        SaveShading(archive, value.GetShading());
        return WriteResult(archive);
    }

    WaterStatus LoadWaterBody(BinaryInputArchive &archive, std::unique_ptr<IWaterBody> &out)
    {
        if (!Header(archive, BODY_MAGIC))
            return Invalid(archive);
        Uuid     id;
        uint32_t rawType = 0;
        archive.LoadValue(id);
        archive.LoadValue(rawType);
        if (!archive.IsValid() || rawType >= static_cast<uint32_t>(WaterBodyType::END))
            return Invalid(archive);

        const auto                           type = static_cast<WaterBodyType>(rawType);
        OceanBodyParams                      ocean;
        RiverBodyParams                      river;
        LakeBodyParams                       lake;
        WaterfallBodyParams                  waterfall;
        bool                                 paramsOk = false;

        switch (type) {
        case WaterBodyType::OCEAN:
            paramsOk = LoadOceanParams(archive, ocean) && !ValidateOceanBodyParams(ocean);
            break;
        case WaterBodyType::RIVER: {
            bool ok = LoadBool(archive, river.enabled);
            archive.LoadValue(river.surfaceElevation);
            archive.LoadValue(river.channelHalfWidth);
            archive.LoadValue(river.channelDepth);
            LoadVec2(archive, river.flowVelocity);
            archive.LoadValue(river.flowMapStrength);
            archive.LoadValue(river.flowUvScale);
            archive.LoadValue(river.flowMapAsset);
            archive.LoadValue(river.customMeshAsset);
            LoadVec3(archive, river.boundsMin);
            LoadVec3(archive, river.boundsMax);
            LoadMat4(archive, river.modelMatrix);
            paramsOk = ok && archive.IsValid() && !ValidateRiverBodyParams(river);
            break;
        }
        case WaterBodyType::LAKE: {
            bool ok = LoadBool(archive, lake.enabled);
            archive.LoadValue(lake.surfaceElevation);
            archive.LoadValue(lake.depth);
            archive.LoadValue(lake.windRippleAmplitude);
            archive.LoadValue(lake.windRippleScale);
            archive.LoadValue(lake.damping);
            LoadVec3(archive, lake.boundsMin);
            LoadVec3(archive, lake.boundsMax);
            paramsOk = ok && archive.IsValid() && !ValidateLakeBodyParams(lake);
            break;
        }
        case WaterBodyType::WATERFALL: {
            bool ok = LoadBool(archive, waterfall.enabled);
            archive.LoadValue(waterfall.topElevation);
            archive.LoadValue(waterfall.dropHeight);
            archive.LoadValue(waterfall.width);
            archive.LoadValue(waterfall.flowSpeed);
            archive.LoadValue(waterfall.flowMapStrength);
            archive.LoadValue(waterfall.flowUvScale);
            archive.LoadValue(waterfall.foamTrim);
            archive.LoadValue(waterfall.mistIntensity);
            archive.LoadValue(waterfall.flowMapAsset);
            archive.LoadValue(waterfall.customMeshAsset);
            LoadVec3(archive, waterfall.boundsMin);
            LoadVec3(archive, waterfall.boundsMax);
            LoadMat4(archive, waterfall.modelMatrix);
            paramsOk = ok && archive.IsValid() && !ValidateWaterfallBodyParams(waterfall);
            break;
        }
        default:
            break;
        }

        std::unique_ptr<IWaterWaveSimulator> sim;
        std::unique_ptr<IWaterGeometry>      geom;
        WaterShadingSettings                 shading;
        uint32_t                             remainingNodes = WaterStateLimits::MAX_COMPOSITE_NODES;
        if (!paramsOk || !LoadWaveSimulator(archive, sim, 0u, remainingNodes) || !LoadGeometry(archive, geom) ||
            !LoadShading(archive, shading))
            return Invalid(archive);

        std::unique_ptr<IWaterBody> created;
        switch (type) {
        case WaterBodyType::OCEAN:
            created = std::make_unique<OceanWaterBody>(id, ocean, std::move(sim), std::move(geom), shading);
            break;
        case WaterBodyType::RIVER:
            created = std::make_unique<RiverWaterBody>(id, river, std::move(sim), std::move(geom), shading);
            break;
        case WaterBodyType::LAKE:
            created = std::make_unique<LakeWaterBody>(id, lake, std::move(sim), std::move(geom), shading);
            break;
        case WaterBodyType::WATERFALL:
            created = std::make_unique<WaterfallWaterBody>(id, waterfall, std::move(sim), std::move(geom), shading);
            break;
        default:
            return Invalid(archive);
        }
        if (created->Validate())
            return Invalid(archive);
        out = std::move(created);
        return {};
    }

    WaterStatus SaveWaterCheckpoint(BinaryOutputArchive &archive, const WaterCheckpoint &value)
    {
        if (const auto error = ValidateWaterCheckpoint(value))
            return error;
        archive.SaveValue(CHECKPOINT_MAGIC);
        archive.SaveValue(VERSION);
        SaveGlobalState(archive, value.config.initial);
        SaveOceanParams(archive, value.config.defaultOcean);
        SaveGerstnerConfig(archive, value.config.defaultGerstner);
        SaveBool(archive, value.config.enableDefaultOcean);
        archive.SaveValue(value.config.stepSeconds);
        archive.SaveValue(value.config.timeScale);
        archive.SaveValue(value.config.maxSteps);
        archive.SaveValue(value.config.commandCapacity);
        SaveBool(archive, value.config.paused);
        SaveGlobalState(archive, value.source);
        SaveGlobalState(archive, value.target);
        SaveSync(archive, value.sync);
        archive.SaveValue(value.simulationSeconds);
        archive.SaveValue(value.syncAnchorSeconds);
        archive.SaveValue(value.transitionStart);
        archive.SaveValue(value.transitionDuration);
        archive.SaveValue(value.timeDebt);
        archive.SaveValue(value.timeScale);
        archive.SaveValue(value.tick);
        archive.SaveValue(value.nextCommandId);
        SaveBool(archive, value.paused);
        return WriteResult(archive);
    }

    WaterStatus LoadWaterCheckpoint(BinaryInputArchive &archive, WaterCheckpoint &out)
    {
        if (!Header(archive, CHECKPOINT_MAGIC))
            return Invalid(archive);
        WaterCheckpoint value;
        bool            ok = LoadGlobalState(archive, value.config.initial);
        ok = ok && LoadOceanParams(archive, value.config.defaultOcean);
        ok = ok && LoadGerstnerConfig(archive, value.config.defaultGerstner);
        ok = ok && LoadBool(archive, value.config.enableDefaultOcean);
        archive.LoadValue(value.config.stepSeconds);
        archive.LoadValue(value.config.timeScale);
        archive.LoadValue(value.config.maxSteps);
        archive.LoadValue(value.config.commandCapacity);
        ok = ok && LoadBool(archive, value.config.paused);
        ok = ok && LoadGlobalState(archive, value.source);
        ok = ok && LoadGlobalState(archive, value.target);
        ok = ok && LoadSync(archive, value.sync);
        archive.LoadValue(value.simulationSeconds);
        archive.LoadValue(value.syncAnchorSeconds);
        archive.LoadValue(value.transitionStart);
        archive.LoadValue(value.transitionDuration);
        archive.LoadValue(value.timeDebt);
        archive.LoadValue(value.timeScale);
        archive.LoadValue(value.tick);
        archive.LoadValue(value.nextCommandId);
        ok = ok && LoadBool(archive, value.paused);
        if (!ok || !archive.IsValid() || ValidateWaterCheckpoint(value))
            return Invalid(archive);
        out = value;
        return {};
    }

    namespace {
        void SaveSyncCapability(BinaryOutputArchive &ar, const WaterWaveSyncCapability &cap)
        {
            SaveBool(ar, cap.syncable);
            SaveBool(ar, cap.hasTimeIntegration);
        }

        bool LoadSyncCapability(BinaryInputArchive &ar, WaterWaveSyncCapability &cap)
        {
            return LoadBool(ar, cap.syncable) && LoadBool(ar, cap.hasTimeIntegration);
        }

        bool SaveSimulatorSyncState(BinaryOutputArchive               &ar,
                                    const WaterWaveSimulatorSyncState &s,
                                    uint32_t                           depth,
                                    uint32_t                          &remainingNodes)
        {
            if (depth > WaterStateLimits::MAX_SYNC_COMPOSITE_DEPTH || remainingNodes == 0u)
                return false;
            --remainingNodes;
            if (s.kind != WaterWaveSimulatorKind::COMPOSITE && !s.children.empty())
                return false;
            if (s.children.size() > WaterStateLimits::MAX_COMPOSITE_CHILDREN)
                return false;
            ar.SaveValue(static_cast<uint32_t>(s.kind));
            SaveSyncCapability(ar, s.capability);
            SaveBool(ar, s.gerstner.has_value());
            if (s.gerstner.has_value())
                SaveGerstnerConfig(ar, *s.gerstner);
            SaveBool(ar, s.waveParticles.has_value());
            if (s.waveParticles.has_value()) {
                const auto &wp = *s.waveParticles;
                ar.SaveValue(wp.config.maxParticles);
                ar.SaveValue(wp.config.globalDamping);
                ar.SaveValue(wp.config.foamTransferScale);
                ar.SaveValue(wp.nextParticleId);
                ar.SaveValue(static_cast<uint32_t>(wp.particles.size()));
                for (const auto &rec : wp.particles) {
                    ar.SaveValue(rec.particleId);
                    SaveVec2(ar, rec.originXZ);
                    SaveVec2(ar, rec.directionXZ);
                    ar.SaveValue(rec.amplitude);
                    ar.SaveValue(rec.radius);
                    ar.SaveValue(rec.dispersionSpeed);
                    ar.SaveValue(rec.lifetimeSeconds);
                    ar.SaveValue(rec.spawnWavePhaseSeconds);
                }
            }
            ar.SaveValue(static_cast<uint32_t>(s.children.size()));
            for (const auto &child : s.children) {
                if (!SaveSimulatorSyncState(ar, child, depth + 1u, remainingNodes))
                    return false;
            }
            return ar.IsValid();
        }

        bool LoadSimulatorSyncState(BinaryInputArchive          &ar,
                                    WaterWaveSimulatorSyncState &s,
                                    uint32_t                     depth,
                                    uint32_t                    &remainingNodes)
        {
            if (depth > WaterStateLimits::MAX_SYNC_COMPOSITE_DEPTH || remainingNodes == 0u)
                return false;
            --remainingNodes;
            uint32_t rawKind = 0;
            ar.LoadValue(rawKind);
            if (!ar.IsValid() || rawKind >= static_cast<uint32_t>(WaterWaveSimulatorKind::END))
                return false;
            s.kind = static_cast<WaterWaveSimulatorKind>(rawKind);
            if (!LoadSyncCapability(ar, s.capability))
                return false;

            bool hasGerstner = false;
            if (!LoadBool(ar, hasGerstner))
                return false;
            if (hasGerstner) {
                GerstnerWaveConfig cfg;
                if (!LoadGerstnerConfig(ar, cfg) || ValidateGerstnerWaveConfig(cfg))
                    return false;
                s.gerstner = cfg;
            }

            bool hasWp = false;
            if (!LoadBool(ar, hasWp))
                return false;
            if (hasWp) {
                WaveParticleSyncState wp;
                ar.LoadValue(wp.config.maxParticles);
                ar.LoadValue(wp.config.globalDamping);
                ar.LoadValue(wp.config.foamTransferScale);
                ar.LoadValue(wp.nextParticleId);
                uint32_t count = 0;
                ar.LoadValue(count);
                if (!ar.IsValid() || count > WaterStateLimits::MAX_WAVE_PARTICLES)
                    return false;
                wp.particles.reserve(count);
                for (uint32_t i = 0; i < count; ++i) {
                    WaveParticleSyncRecord rec;
                    ar.LoadValue(rec.particleId);
                    LoadVec2(ar, rec.originXZ);
                    LoadVec2(ar, rec.directionXZ);
                    ar.LoadValue(rec.amplitude);
                    ar.LoadValue(rec.radius);
                    ar.LoadValue(rec.dispersionSpeed);
                    ar.LoadValue(rec.lifetimeSeconds);
                    ar.LoadValue(rec.spawnWavePhaseSeconds);
                    if (!ar.IsValid())
                        return false;
                    wp.particles.push_back(rec);
                }
                if (ValidateWaveParticleSyncState(wp))
                    return false;
                s.waveParticles = std::move(wp);
            }

            uint32_t childCount = 0;
            ar.LoadValue(childCount);
            if (!ar.IsValid() || childCount > WaterStateLimits::MAX_COMPOSITE_CHILDREN)
                return false;
            if (s.kind != WaterWaveSimulatorKind::COMPOSITE && childCount != 0u)
                return false;
            s.children.resize(childCount);
            for (uint32_t i = 0; i < childCount; ++i) {
                if (!LoadSimulatorSyncState(ar, s.children[i], depth + 1u, remainingNodes))
                    return false;
            }
            return ar.IsValid();
        }
    } // namespace

    WaterStatus SaveWaterSyncState(BinaryOutputArchive &archive, const WaterSessionSyncState &value)
    {
        if (const auto error = ValidateWaterSessionSyncState(value))
            return error;
        archive.SaveValue(SYNC_MAGIC);
        archive.SaveValue(VERSION);
        archive.SaveValue(value.clock.wavePhaseSeconds);
        archive.SaveValue(value.clock.simulationSeconds);
        archive.SaveValue(value.clock.timeScale);
        archive.SaveValue(value.clock.authorityTick);
        archive.SaveValue(value.clock.clockRevision);
        SaveBool(archive, value.clock.paused);
        SaveGlobalState(archive, value.source);
        SaveGlobalState(archive, value.target);
        archive.SaveValue(value.transitionStart);
        archive.SaveValue(value.transitionDuration);
        SaveBool(archive, value.externalWind.has_value());
        if (value.externalWind.has_value())
            SaveVec3(archive, *value.externalWind);
        SaveSyncCapability(archive, value.capability);
        archive.SaveValue(static_cast<uint32_t>(value.bodies.size()));
        for (const auto &body : value.bodies) {
            archive.SaveValue(body.bodyId);
            archive.SaveValue(static_cast<uint32_t>(body.bodyType));
            SaveSyncCapability(archive, body.capability);
            SaveBool(archive, body.wave.has_value());
            if (body.wave.has_value()) {
                uint32_t remainingNodes = WaterStateLimits::MAX_COMPOSITE_NODES;
                if (!SaveSimulatorSyncState(archive, *body.wave, 0u, remainingNodes)) {
                    archive.Invalidate();
                    return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Failed to serialize water simulator sync state"};
                }
            }
            SaveBool(archive, body.oceanFft.has_value());
            if (body.oceanFft.has_value())
                SaveOceanFftSettings(archive, *body.oceanFft);
            SaveBool(archive, body.oceanAnomalies.has_value());
            if (body.oceanAnomalies.has_value())
                SaveAnomalyLists(archive, body.oceanAnomalies->whirlpools, body.oceanAnomalies->breakingWaves);
        }
        return WriteResult(archive);
    }

    WaterStatus LoadWaterSyncState(BinaryInputArchive &archive, WaterSessionSyncState &out)
    {
        if (!Header(archive, SYNC_MAGIC))
            return Invalid(archive);
        WaterSessionSyncState value;
        archive.LoadValue(value.clock.wavePhaseSeconds);
        archive.LoadValue(value.clock.simulationSeconds);
        archive.LoadValue(value.clock.timeScale);
        archive.LoadValue(value.clock.authorityTick);
        archive.LoadValue(value.clock.clockRevision);
        bool ok = LoadBool(archive, value.clock.paused);
        ok      = ok && LoadGlobalState(archive, value.source);
        ok      = ok && LoadGlobalState(archive, value.target);
        archive.LoadValue(value.transitionStart);
        archive.LoadValue(value.transitionDuration);
        bool hasWind = false;
        ok           = ok && LoadBool(archive, hasWind);
        if (ok && hasWind) {
            Vector3 w{};
            LoadVec3(archive, w);
            value.externalWind = w;
        }
        ok                 = ok && LoadSyncCapability(archive, value.capability);
        uint32_t bodyCount = 0;
        archive.LoadValue(bodyCount);
        if (!ok || !archive.IsValid() || bodyCount > WaterStateLimits::MAX_WATER_BODIES)
            return Invalid(archive);
        value.bodies.resize(bodyCount);
        for (uint32_t i = 0; i < bodyCount; ++i) {
            auto &body = value.bodies[i];
            archive.LoadValue(body.bodyId);
            uint32_t rawType = 0;
            archive.LoadValue(rawType);
            if (!archive.IsValid() || rawType >= static_cast<uint32_t>(WaterBodyType::END))
                return Invalid(archive);
            body.bodyType = static_cast<WaterBodyType>(rawType);
            if (!LoadSyncCapability(archive, body.capability))
                return Invalid(archive);
            bool hasWave = false;
            if (!LoadBool(archive, hasWave))
                return Invalid(archive);
            if (hasWave) {
                WaterWaveSimulatorSyncState wave;
                uint32_t                    remainingNodes = WaterStateLimits::MAX_COMPOSITE_NODES;
                if (!LoadSimulatorSyncState(archive, wave, 0u, remainingNodes))
                    return Invalid(archive);
                body.wave = std::move(wave);
            }
            bool hasFft = false;
            if (!LoadBool(archive, hasFft))
                return Invalid(archive);
            if (hasFft) {
                OceanFftSettings fft;
                if (!LoadOceanFftSettings(archive, fft))
                    return Invalid(archive);
                body.oceanFft = fft;
            }
            bool hasAnomalies = false;
            if (!LoadBool(archive, hasAnomalies))
                return Invalid(archive);
            if (hasAnomalies) {
                OceanAnomalySyncState anomalies;
                if (!LoadAnomalyLists(archive, anomalies.whirlpools, anomalies.breakingWaves))
                    return Invalid(archive);
                body.oceanAnomalies = std::move(anomalies);
            }
        }
        if (!archive.IsValid() || ValidateWaterSessionSyncState(value))
            return Invalid(archive);
        out = std::move(value);
        return {};
    }
} // namespace sky::water
