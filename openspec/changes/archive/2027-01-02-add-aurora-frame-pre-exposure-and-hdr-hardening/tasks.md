## 1. Frame Pre-Exposure Core & Pipeline Plumbing

- [x] 1.1 Add `SCENE_PRE_EXPOSURE_MIN_LOG2`, `SCENE_PRE_EXPOSURE_MAX_LOG2`, `SceneFrameExposure`, and `ComputeSceneFrameExposure(const SceneViewSettings &, bool hdr)` in `engine/aurora/core/{include,src}/aurora/renderer/SceneViewSettings.{h,cpp}`.
- [x] 1.2 Extend `SceneStageViewContext` (`IRenderStageContributor.h`), `SceneRenderStageContext` (`IRenderFeature.h`), and `SceneBlackboard` (`SceneBlackboard.h`) with `preExposure`/`invPreExposure`/`sceneMediumPassActive` (`frameExposure` on blackboard) and remove `SceneBlackboard::fullPrecision` so `bb.hdrFormat` is unconditionally `PixelFormat::RGBA16_SFLOAT`.
- [x] 1.3 Add `F(T, FLOAT4, exposureParams)` to `engine/aurora/pipeline/shaders/GlobalBlock.h`, add `DrawBindingContext::SetFrameExposure`, compute `bb.hdr` and `bb.frameExposure` prior to `tsaaStage.Begin` in `SceneRenderPipeline::BuildView`, and propagate `preExposure`/`invPreExposure`/`sceneMediumPassActive` to all stage contributors, legacy extensions, and metering callbacks.
- [x] 1.4 Wire `float preExposure = 1.f` into `SceneTsaaRenderer::Begin` / `Version` and `TsaaStage::Begin` to populate `gTsaa.exposure = {currPreExposure, prevPreExposure, 0, 0}` (validating finite positive pre-exposure without resetting history on exposure changes).

## 2. Bloom Retirement, Merged ToneMap & FP16 Target Migration

- [x] 2.1 Retire `FSPrefilter32F`, `FSComposite32F`, `FSComposite`, and `SampleBilinearLoad` from `Bloom.slang`, `Bloom.slang.json`, `engine/aurora/resources.json`, and `SceneBloomRenderer.{h,cpp}`; update `SceneBloomRenderer::Apply` to run strictly in `RGBA16_SFLOAT` with `residualExposureLog2` and return the half-resolution bloom handle (or empty handle when inactive).
- [x] 2.2 Extend `ToneMapPass.h` (`bloomParams`, `gBloomColor`, `gBloomSampler`), update `PostProcessStage::BuildPostProcessAndToneMap` / `ToneMap` (binding half-res bloom or 1×1 black `"scene.tonemap.bloom.fallback"`, passing `residualExposureLog2` and 8-bit `ditherScale = 1/255`), and update `ToneMap.slang` with `isfinite` sanitization, bloom addition, and deterministic sRGB-space IGN dithering preserving exact black/white.
- [x] 2.3 Migrate `SceneGiRenderer` `probes.irradiance` and `SceneVctRenderer` `radiance` atlas + 7 `transientLevels` to `PixelFormat::RGBA16_SFLOAT` (retaining `RGBA32_SFLOAT` for GI `probes.distance`/`rays` and VCT `surface`).

## 3. Cross-Frame Dynamic Sky IBL Cache

- [x] 3.1 Extend `SceneEnvironmentRenderer` cache key and `BuildSkyEnvironment` to cache persistent `Program::DIFFUSE` (`RGBA16_SFLOAT`, 1 mip) and `Program::SPECULAR` (`RGBA16_SFLOAT`, `specularMipLevels` mips) via `AcquireCachedImage`/`PublishCachedImage` keyed on quantized camera position (1 m Y, 16 m XZ when clouds active) + packed medium (excluding volatile `lightingCacheOrigin`) + sky quality settings, bounded by `quality.lookupCacheEntries` and cleared on `Reset()`.

## 4. Built-in Materials, Decals, Weather, Water, Terrain, Vegetation & Particle Hardening

- [x] 4.1 Apply pre-exposure (`[0, 65000.0]` clamp) in `LitShading.slang`, `LitPbr.slang`, `BuildingFacade.slang`, `Water.slang`, and `Unlit.slang`, and add `dCross / dMax` NaN-safe geometric normal derivation in `Lit.slang` and `Transparent.slang`.
- [x] 4.2 Add `F(T, FLOAT4, exposure)` to `SceneDecalPass.h`, propagate `preExposure` from `DecalStage` -> `SceneDecalRenderer::Render`, and apply pre-exposure in `Decal.slang`.
- [x] 4.3 Add `F(T, FLOAT4, exposure)` to `EnvironmentPass.h`, propagate in `EnvironmentRenderFeature`, scale emitted scattering/sky radiance in `Environment.slang` (leaving transmittance/alpha unscaled), and add `nearPoint.w`/`world.w` & `FSReactive` finite guards.
- [x] 4.4 Add `F(T, FLOAT4, exposure)` to `WaterSurfacePass.h`, propagate in `WaterRenderFeature`, un-expose `gSceneColor` refraction/SSR reads via `invPreExposure` and pre-expose final RGB in `WaterSurface.slang`.
- [x] 4.5 Add `F(T, FLOAT4, exposure)` to `TerrainPass.h` and `VegetationPass.h`; normalize `PHOTOMETRIC` directional lights by `1 / PHYSICAL_LUMINANCE_SCALE`, suppress duplicate inline height fog when `sceneMediumPassActive` is true, and apply pre-exposure in `TerrainClipmap.slang` and `VegetationFoliage.slang`.
- [x] 4.6 Add `F(T, FLOAT4, exposure)` to `ParticleSpritePass.h`, `ParticleMeshPass.h`, and `ParticleRibbonPass.h`, propagate in all 3 particle backends, and apply pre-exposure in `ParticleSpriteRender.slang`, `ParticleMeshRender.slang`, and `ParticleRibbonRender.slang`.
- [x] 4.7 Regenerate all `.slangh` headers via `ShaderHeaders.Update` / `python/shader_headers.py` and verify `python/tests/test_shader_headers.py` and `python/tests/test_cmake_source_ownership.py`.

## 5. Existing Contract-Migration Tests, Blind TDD Verification & Audits

- [x] 5.1 Update the 8 contract-migrated test call sites (`SharedPassHeadersTest.cpp`, `PipelineFullscreenDontCareBlindTest.cpp`, `TsaaAcceptanceTest.cpp`, `RendererRuntimeFeatureTest.cpp`, `TsaaResolveNativeTest.cpp`, `HostSceneFixture.h`, and `EnvironmentNativeTest.cpp` `EnvironmentProfileNativeTest` + `MediumLightingProbe`) to match the new OpenSpec contracts.
- [x] 5.2 Author isolated blind unit & GPU tests covering Frame Pre-Exposure math/propagation, TSAA exposure tracking, `RGBA16_SFLOAT`-only HDR, Bloom-merged `ToneMap` (fallback, `isfinite` sanitization, 8-bit IGN dithering), GI/VCT FP16 vs FP32 formats, dynamic Sky IBL cache hit/miss/eviction/reset, Terrain/Vegetation photometric normalization & duplicate-fog suppression, Water refraction non-double-exposure, and `Lit`/`Transparent`/`Environment` NaN/Reverse-Z guards.
- [x] 5.3 Build and pass all CPU and RTX 3080 GPU test suites (`Aurora.RHI.CpuTest`, `Aurora.CoreTest`, `Aurora.PipelineTest`, `Aurora.Renderer.ResourceTest`, `Aurora.RHITest`, `Aurora.Core.GpuTest`, `Aurora.Pipeline.GpuTest`, `Aurora.Renderer.GpuSubmissionTest`, `Weather.RenderTest`, `Weather.NativeTest`, `Water.RenderTest`, `Water.NativeTest`, `Terrain` / `Vegetation` / `Particle` tests), plus `clang-format --dry-run -Werror`, ASCII/coding-rules audit, and `openspec validate`.
