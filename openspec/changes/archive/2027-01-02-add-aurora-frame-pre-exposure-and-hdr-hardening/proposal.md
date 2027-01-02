## Why

Aurora currently falls back to `PixelFormat::RGBA32_SFLOAT` (`fullPrecision = true`) for the main scene HDR color buffer, TSAA color history, and Bloom prefilter/composite paths whenever `RenderExposureMode::EV100` or physical volumetric atmosphere is active—doubling HDR memory bandwidth (16 B/px vs 8 B/px), disabling hardware bilinear filtering on `RGBA32_SFLOAT` (forcing sampler-free `FSPrefilter32F`/`FSComposite32F` shader variants), and exceeding mobile TBDR tile budgets. In addition, Bloom currently allocates a full-resolution composited HDR intermediate and runs a dedicated `scene.bloom.composite` pass immediately before `ToneMap`, `ToneMap` lacks `isfinite` NaN/Inf sanitization and 8-bit quantization dithering, `SceneEnvironmentRenderer::BuildSkyEnvironment` recomputes 8 dynamic sky IBL fullscreen passes every frame even when the sky/medium is static, `SceneGiRenderer` and `SceneVctRenderer` keep irradiance/radiance buffers in FP32, Terrain and Vegetation omit `PHYSICAL_LUMINANCE_SCALE` photometric normalization and apply inline height fog redundantly on top of Weather's `EnvironmentRenderFeature`, and `Lit.slang`/`Transparent.slang`/`Environment.slang` contain unguarded `normalize(cross(ddx, ddy))` and `world.xyz / world.w` NaN hazards.

## What Changes

- **Full-Pipeline Frame Pre-Exposure**:
  - Introduce `SceneFrameExposure` and `ComputeSceneFrameExposure(const SceneViewSettings &, bool hdr)` clamping pre-exposure log2 to `[-12, +12]` and carrying the exact remainder in `residualExposureLog2` so `preExposure * exp2(residualExposureLog2) == exp2(SceneExposureLog2(settings))` losslessly across all valid EV100 (`[-16, 32]`) and `RELATIVE_STOPS` (`[-16, 16]`) exposures.
  - Extend `GlobalBlock` (`exposureParams`), `SceneBlackboard` (`frameExposure`, `sceneMediumPassActive`), `SceneStageViewContext`, and `SceneRenderStageContext` (`preExposure`, `invPreExposure`, `sceneMediumPassActive`).
  - Wire pre-exposure scaling (with `[0, 65000.0]` FP16 safe-max clamping to prevent extreme finite solar-disk/specular highlights from overflowing FP16 to `+Inf`) across all built-in scene materials (`Lit`, `LitPbr`, `BuildingFacade`, `Water`, `Transparent`, `Unlit`), `SceneDecalRenderer`, Weather (`EnvironmentRenderFeature`), Water (`WaterRenderFeature`—converting sampled `gSceneColor` refraction/SSR via `invPreExposure` before blending so refracted/reflected pixels are never double-exposed), Terrain (`TerrainRenderFeature`), Vegetation (`VegetationRenderFeature`), and Particle (`Sprite`, `Mesh`, `Ribbon` backends).
  - Wire per-frame `{currentPreExposure, previousPreExposure, 0, 0}` into `SceneTsaaRenderer` (`gTsaa.exposure.xy`) so TSAA rescales prior history smoothly across dynamic exposure changes without history resets.
- **Retire `RGBA32_SFLOAT` Scene HDR & Merge Bloom Composite into `ToneMap`**:
  - Remove `SceneBlackboard::fullPrecision` and keep scene HDR color (`bb.hdrFormat`) unconditionally `PixelFormat::RGBA16_SFLOAT`.
  - **BREAKING (internal shader entries)**: Retire `FSPrefilter32F`, `FSComposite32F`, and `FSComposite` from `Bloom.slang`, `Bloom.slang.json`, `engine/aurora/resources.json`, and `SceneBloomRenderer`. `SceneBloomRenderer::Apply` returns the half-resolution `RGBA16_SFLOAT` bloom texture (or empty handle when inactive) without allocating a full-res composite RT or running `scene.bloom.composite`.
  - Extend `ToneMapPass` (`gBloomColor`, `gBloomSampler`, `bloomParams`) and `ToneMap.slang` to composite bloom (with a 1×1 black fallback when disabled), apply `residualExposureLog2`, sanitize `NaN`/`±Inf`/negative HDR values via `isfinite`, and apply deterministic screen-space Interleaved Gradient Noise (IGN) 8-bit dithering (`±0.5/255` in sRGB space, preserving exact `0` black and `1` white) on 8-bit LDR output formats.
- **Targeted FP16 Render Target Migration (Precision-Preserving)**:
  - Migrate `SceneGiRenderer` probe `irradiance` targets and `SceneVctRenderer` `radiance` atlas + 7 `transientLevels` from `RGBA32_SFLOAT` to `RGBA16_SFLOAT`, while explicitly retaining FP32 where mathematically required (`SceneGiRenderer` `probes.distance`/`rays` for `distance^2 <= 1e8`, `SceneVctRenderer` `surface` for 24-bit integer RGB packing in `.z`, `SceneTsaaRenderer` `motion`/`historyDepth` for sub-pixel UV and metric depth, `EnvironmentRenderFeature` reduced-res `volumes[]` for world-space distance guide in `.w`, tiny cached atmosphere/cloud LUTs, and Water FFT buffers).
- **Cross-Frame Dynamic Sky IBL Cache**:
  - Cache persistent dynamic sky `DIFFUSE` and multi-mip `SPECULAR` IBL images in `SceneEnvironmentRenderer` via `AcquireCachedImage`/`PublishCachedImage`, keyed on quantized camera position + medium parameters (excluding volatile `lightingCacheOrigin`) + quality settings, bounded by `quality.lookupCacheEntries` LRU eviction and cleared on `Reset()`.
- **Shader & Feature Hardening**:
  - Normalize `RenderLightUnit::PHOTOMETRIC` sun intensity by `1 / PHYSICAL_LUMINANCE_SCALE` in `TerrainRenderFeature` and `VegetationRenderFeature`, and suppress duplicate inline height fog when Weather (`sceneMediumPassActive`) is active on the view.
  - Replace bare `normalize(cross(ddx, ddy))` in `Lit.slang` and `Transparent.slang` with scale-normalized `dCross / dMax` NaN-safe geometric normal derivation.
  - Guard `nearPoint.w` and `world.w` divides in `Environment.slang` (`EnvironmentViewRay`, `EnvironmentGuideAtDepth`) and non-finite transmittance in `FSReactive` for Reverse-Z safety.

## Capabilities

### New Capabilities

- None (hardens and upgrades existing rendering capabilities).

### Modified Capabilities

- `aurora-renderer`: Frame Pre-Exposure contract, `RGBA16_SFLOAT`-only scene HDR, TSAA exposure-ratio tracking, Bloom-merged `ToneMap` with NaN/Inf sanitization & 8-bit IGN dithering, targeted GI/VCT FP16 migration, dynamic Sky IBL caching, and NaN-safe material normals.
- `weather`: Pre-exposure scaling of emitted sky/scattering radiance (leaving transmittance unscaled) and Reverse-Z `world.w` / `FSReactive` guards in `EnvironmentRenderFeature` / `Environment.slang`.
- `water`: Pre-exposure alignment in `WaterRenderFeature` / `WaterSurface.slang` without double-exposing `gSceneColor` refraction/SSR samples.
- `terrain`: `PHYSICAL_LUMINANCE_SCALE` photometric normalization, duplicate height-fog suppression when Weather medium pass is active, and pre-exposure scaling in `TerrainRenderFeature` / `TerrainClipmap.slang`.
- `vegetation`: `PHYSICAL_LUMINANCE_SCALE` photometric normalization, duplicate height-fog suppression when Weather medium pass is active, and pre-exposure scaling in `VegetationRenderFeature` / `VegetationFoliage.slang`.
- `particle`: Pre-exposure scaling across Sprite, Mesh, and Ribbon particle renderers.

## Impact

- **Core/Pipeline**: `engine/aurora/core/{include,src}/aurora/renderer/{SceneViewSettings,IRenderFeature,IRenderStageContributor}.*`, `engine/aurora/pipeline/{include,shaders,src}/**`, `engine/aurora/assets/shaders/aurora/{materials,pipeline}/**`, `engine/aurora/resources.json`.
- **Subsystems/Plugins**: `engine/weather/render/**`, `engine/weather/assets/shaders/**`, `engine/water/render/**`, `engine/water/assets/shaders/**`, `engine/particle/adaptor/render/**`, `plugins/terrain/{adaptor,assets}/**`, `plugins/vegetation/{adaptor,assets}/**`.
- **Generated Shader Headers**: Regenerate all `.slangh` exports via `ShaderHeaders.Update` / `python/shader_headers.py`.
- **Contract-Migration Updates to Existing Tests (6 sites)**: `SharedPassHeadersTest.cpp`, `PipelineFullscreenDontCareBlindTest.cpp`, `TsaaAcceptanceTest.cpp`, `RendererRuntimeFeatureTest.cpp` (`TsaaHdrConstantAndNonfiniteReferenceCases`), `TsaaResolveNativeTest.cpp` (`MeterProbe`), and `EnvironmentNativeTest.cpp` (`EnvironmentProfileNativeTest` cached repeat probe check).
