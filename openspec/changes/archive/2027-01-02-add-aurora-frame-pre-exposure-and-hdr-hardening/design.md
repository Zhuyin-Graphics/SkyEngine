## Context

Aurora's 11-stage `SceneRenderPipeline` (with Weather, Water, Terrain, Vegetation, and Particle contributors) currently stores unexposed physical scene radiance directly in the main HDR color attachment. Because physical daylight (`120,000 lux` -> direct solar disk ~`176,730` radiance) exceeds `RGBA16_SFLOAT`'s representable max (`65,504`), `SceneRenderPipeline` sets `bb.fullPrecision = true` and allocates `RGBA32_SFLOAT` whenever `EV100` or physical atmosphere is active. That forces:
- 2× HDR memory footprint and bandwidth across opaque, transparent, decal, GTAO, SSR, TSAA history, and Bloom passes.
- Unfilterable `RGBA32_SFLOAT` fallbacks (`FSPrefilter32F`, `FSComposite32F`) performing software 2×2 `.Load()` bilinear sampling.
- An extra full-resolution HDR allocation and fullscreen pass (`scene.bloom.composite`) immediately before `ToneMap`.
- Hardcoded `gTsaa.exposure = {1, 1, 0, 0}` despite `Tsaa.slang` already implementing exposure-ratio history rescaling (`ratio = gTsaa.exposure.x / gTsaa.exposure.y`) and inverse pre-exposure physical luma weighting (`invP = 1.0 / gTsaa.exposure.x`).

Additionally, auditing all subsystems surfaced five related HDR/stability defects:
1. `SceneEnvironmentRenderer::BuildSkyEnvironment` re-renders `scene.sky.radiance` + `scene.sky.diffuse` + 6× `scene.sky.specular` every frame instead of using its existing `AcquireCachedImage`/`PublishCachedImage` persistent cache.
2. `SceneGiRenderer` and `SceneVctRenderer` allocate all probe/voxel textures as `RGBA32_SFLOAT`, even for irradiance/radiance targets whose photometric inputs are already scaled by `1 / PHYSICAL_LUMINANCE_SCALE`.
3. `TerrainRenderFeature` and `VegetationRenderFeature` omit `1 / PHYSICAL_LUMINANCE_SCALE` for `RenderLightUnit::PHOTOMETRIC` directional lights and apply inline height fog even when Weather `EnvironmentRenderFeature` runs Stage 7 over the same depth buffer.
4. `ToneMap.slang` lacks `isfinite` NaN/Inf sanitization and 8-bit quantization dithering.
5. `Lit.slang` and `Transparent.slang` compute unguarded `normalize(cross(ddx(p), ddy(p)))`, and `Environment.slang` divides by `world.w` / `nearPoint.w` without checking `abs(w) > 1e-6`.

## Goals / Non-Goals

**Goals:**
- Keep scene HDR color and TSAA color history unconditionally `PixelFormat::RGBA16_SFLOAT` while preserving physical EV100 and `RELATIVE_STOPS` reciprocity across the entire validated exposure range (`[-16, 32]` EV100, `[-16, 16]` stops).
- Propagate Frame Pre-Exposure cleanly to every HDR scene producer (built-in materials, decals, Weather, Water, Terrain, Vegetation, Particle) and TSAA/metering consumers without double-exposing read-modify-write passes (`WaterSurface.slang` refraction/SSR, `Environment.slang` transmittance).
- Eliminate `scene.bloom.composite`, `FSPrefilter32F`, `FSComposite32F`, and full-res bloom composite RTs by merging bloom addition into `ToneMap.slang` alongside `isfinite` sanitization and deterministic screen-space 8-bit IGN dithering.
- Migrate GI/VCT irradiance and radiance targets to `RGBA16_SFLOAT` wherever bit precision is mathematically proven safe, and explicitly retain FP32 where precision requires it.
- Cache dynamic Sky IBL (`DIFFUSE` + multi-mip `SPECULAR`) across frames in `SceneEnvironmentRenderer`.
- Fix Terrain/Vegetation photometric scaling + duplicate fog, `Lit`/`Transparent` degenerate-triangle normals, and `Environment.slang` Reverse-Z `world.w` guards.

**Non-Goals:**
- Changing the PC vs Mobile pipeline profile architecture (`ScenePipelineProfile` / `AURORA_MOBILE_PROFILE` is deferred to the subsequent change `split-aurora-pc-mobile-pipeline`).
- Adding auto-exposure / histogram adaptation (this change establishes the pre-exposure & metering contract so future auto-exposure plugs in cleanly).
- Changing offline cook `RGBA32_SFLOAT` image loading or Water FFT `RGBA32_SFLOAT` complex spectrum buffers.

## Decisions

### 1. Universal HDR Frame Pre-Exposure with Clamped Log2 & Exact Residual Split

Define in `engine/aurora/core/include/aurora/renderer/SceneViewSettings.h`:
```cpp
inline constexpr float SCENE_PRE_EXPOSURE_MIN_LOG2 = -12.f;
inline constexpr float SCENE_PRE_EXPOSURE_MAX_LOG2 = 12.f;

struct SceneFrameExposure {
    float preExposure          = 1.f;
    float invPreExposure       = 1.f;
    float preExposureLog2      = 0.f;
    float residualExposureLog2 = 0.f;
    float totalExposureLog2    = 0.f;
};

SceneFrameExposure ComputeSceneFrameExposure(const SceneViewSettings &settings, bool hdr) noexcept;
```
- When `!hdr` or `!std::isfinite(SceneExposureLog2(settings))`, returns identity `{1.f, 1.f, 0.f, 0.f, 0.f}`.
- When `hdr`, `preExposureLog2 = std::clamp(totalExposureLog2, -12.f, 12.f)`, `preExposure = std::exp2(preExposureLog2)`, `invPreExposure = std::exp2(-preExposureLog2)`, `residualExposureLog2 = totalExposureLog2 - preExposureLog2`.
- **Why `[-12, +12]`?** `2^-12 ≈ 2.44e-4` stays 4× above FP16 subnormals (`6.1e-5`) and `2^12 = 4096` stays 16× below FP16 max (`65504`). Extreme exposures (such as `RELATIVE_STOPS = -16` viewing a `176,730`-radiance solar disk, or `RELATIVE_STOPS = +16` viewing `1.0` albedo) scale into `[43.1, 4096.0]` inside `RGBA16_SFLOAT` and apply the remaining `±4` stops losslessly in FP32 inside `ToneMap` (and Bloom prefilter).
- **Why universal for both `EV100` and `RELATIVE_STOPS`?** Both modes can produce radiance outside FP16 range when paired with extreme stop offsets (e.g. `EnvironmentNativeTest` tests `RELATIVE_STOPS = -16` on a `>65504` solar disk and `RELATIVE_STOPS = +16` on white albedo). Applying pre-exposure uniformly whenever `hdr == true` guarantees zero FP16 overflow across all modes and gives `Tsaa.slang` consistent `{curr, prev}` ratio tracking.
- **FP16 Safe-Max Clamping at HDR Producers**: Producers multiply emitted radiance by `preExposure` (defaulting to `1.0` if uniform slot is `<= 0` for standalone tests) and clamp finite outputs to `min(max(c, 0.0), 65000.0)` so an overexposed pinpoint solar disk (e.g. `sunRadius = 0.0001 rad`) saturates cleanly at `65000.0` (tone-mapping to white `255`) rather than overflowing FP16 to `+Inf` (which `ToneMap`'s `SanitizeHdr` would zero out to black).

### 2. Propagation Contract Across Built-in Passes & External Extensions

- **`GlobalBlock.h` (`gGlobal`, Set 0 Binding 0)**: Add `F(T, FLOAT4, exposureParams)` carrying `{preExposure, invPreExposure, prevPreExposure, residualExposureLog2}`. All built-in scene material shaders (`LitShading.slang`, `LitPbr.slang`, `BuildingFacade.slang`, `Water.slang`, `Unlit.slang`) include `GlobalBlock.slangh` and apply pre-exposure to final emitted RGB (with `Transparent.slang` inheriting pre-exposure via `ShadeLitSurfacePass` without double-scaling). `DrawBindingContext::SetFrameExposure` supplies the per-view values (reset to `{1, 1, 1, 0}` on `BeginView`/`Reset`).
- **`SceneBlackboard`, `SceneStageViewContext`, `SceneRenderStageContext`**:
  - Remove `SceneBlackboard::fullPrecision`; keep `bb.hdrFormat = PixelFormat::RGBA16_SFLOAT` unconditionally.
  - Add `SceneFrameExposure frameExposure{}` and `bool sceneMediumPassActive = false` (true whenever `bb.medium.has_value()`) to `SceneBlackboard`, and expose `float preExposure = 1.f`, `float invPreExposure = 1.f`, `bool sceneMediumPassActive = false` on both `SceneStageViewContext` and `SceneRenderStageContext`.
  - Compute `bb.hdr` and `bb.frameExposure` in `SceneRenderPipeline::BuildView` **before** `tsaaStage.Begin` so `SceneTsaaRenderer` receives the frame's `preExposure` immediately.
- **External / Feature Shaders**: Add explicit `F(T, FLOAT4, exposure)` (`{preExposure, invPreExposure, 0, 0}`) to `SceneDecalPass.h`, `EnvironmentPass.h`, `WaterSurfacePass.h`, `TerrainPass.h`, `VegetationPass.h`, `ParticleSpritePass.h`, `ParticleMeshPass.h`, and `ParticleRibbonPass.h` (regenerating `.slangh` via `ShaderHeaders.Update`).
  - **Weather (`Environment.slang`)**: Multiply emitted scattering & sky/celestial radiance by `preExposure` (clamped `[0, 65000.0]`); leave `transmittance` and blend alpha unscaled. `FSIntegrate` writes unexposed scattering into the FP32 reduced volume buffer, and `FSResolve` applies `preExposure` once inside `EnvironmentComposite`.
  - **Water (`WaterSurface.slang`)**: Multiply the 4 `gSceneColor` refraction/SSR samples by `invPreExposure` upon read so all water optical math executes uniformly in unexposed physical space, then multiply final `color` by `preExposure` and clamp to `[0, 65000.0]` at output. Zero double-exposure of refracted/reflected geometry and zero unscaled tint constants.
  - **Terrain & Vegetation**: Scale `RenderLightUnit::PHOTOMETRIC` directional sun intensity by `1.f / aurora::PHYSICAL_LUMINANCE_SCALE`; set `medium.x = 0.f` when `sceneMediumPassActive` is true so Weather owns scene height fog without double-fogging; multiply final RGB by `preExposure` with `[0, 65000.0]` clamp.
  - **Particle (Sprite / Mesh / Ribbon)**: Multiply final RGB (after medium transport, preserving alpha) by `preExposure` with `[0, 65000.0]` clamp.
  - **Metering Contract (`MeasureSceneColor` / `OnMeasureSceneColor`)**: Color producers write pre-exposed radiance (`L * preExposure`); metering extensions reading `stage.color` recover physical radiance via `* stage.invPreExposure`.

### 3. TSAA Exposure Ratio Wiring

- Store `float preExposure = 1.f` in `SceneTsaaRenderer::Version`.
- `SceneTsaaRenderer::Begin(..., float preExposure = 1.f)` rejects non-finite or `<= 0` `preExposure` with `FrameErrorCode::INVALID_ARGUMENT`, sets `version->preExposure = preExposure`, and populates `session.params.exposure = {preExposure, session.previous ? session.previous->preExposure : preExposure, 0.f, 0.f}`.
- `Tsaa.slang` already consumes `gTsaa.exposure.x / gTsaa.exposure.y` to rescale previous history and `1.0 / gTsaa.exposure.x` for Karis luma weighting; no shader math changes are required in `Tsaa.slang`. Changing exposure magnitude does NOT reset TSAA history (`exposureMode` changes continue to reset via code 7).

### 4. Bloom-Merged `ToneMap`, NaN/Inf Sanitization, and 8-bit IGN Dithering

- Retire `FSPrefilter32F`, `FSComposite32F`, `FSComposite`, and `SampleBilinearLoad` from `Bloom.slang`, `Bloom.slang.json`, `engine/aurora/resources.json`, and `SceneBloomRenderer`.
- `SceneBloomRenderer::Apply(context, hdrColor, extent, settings, residualExposureLog2)` operates strictly on `RGBA16_SFLOAT` via hardware linear sampling, applies `exp2(clamp(residualExposureLog2, -32, 32))` in `ApplyThresholdAndClamp`, and returns the half-resolution `bloomImage` handle (or empty `GraphImageHandle{}` when disabled/intensity `<= 0`/extent `< 2×2`), eliminating the full-resolution `compositedImg` RT and `scene.bloom.composite` pass.
- `ToneMapPass.h` adds `F(T, FLOAT4, bloomParams)` (`{bloomIntensity, ditherScale, 0, 0}`), `gBloomColor` (set 1 binding 3), and `gBloomSampler` (set 1 binding 4).
- `PostProcessStage::ToneMap`:
  - Uses linear-clamp `bloomSampler` and binds a 1×1 black `RGBA16_SFLOAT` image (`ClearImagePass` with `profileLabel = "scene.tonemap.bloom.fallback"`) when bloom is inactive (`bloomParams.x = 0.f`), or the half-res `bloomImage` (`bloomParams.x = settings.bloom.intensity`) when active.
  - Sets `display.z = blackboard.frameExposure.residualExposureLog2`.
  - Sets `bloomParams.y = (1.f / 255.f)` when target output format is 8-bit (`RGBA8_UNORM`, `RGBA8_SRGB`, `BGRA8_UNORM`, `BGRA8_SRGB`), else `0.f`.
- `ToneMap.slang`:
  1. `SanitizeHdr(c) = select(isfinite(c), max(c, 0.0), 0.0)` on both `gHdrColor` and `gBloomColor`.
  2. Multiply HDR by `exp2(gToneMap.display.z)` (sanitized), then if `bloomParams.x > 0.0` add `SanitizeHdr(bloom) * bloomParams.x`.
  3. Apply selected tone map (`Reinhard` / `ACESFitted` / `FilmicCalibrated`), clamp via `saturate(SanitizeHdr(mapped))`.
  4. Encode linear -> sRGB (`s`). When `bloomParams.y > 0.0`, compute deterministic screen-space Interleaved Gradient Noise `ign = frac(52.9829189 * frac(dot(floor(position.xy), float2(0.06711056, 0.00583715))))` and apply `s = select(s > 0.0, saturate(s + (ign - 0.5) * bloomParams.y), 0.0)`.
  5. When `display.w > 0.0` (UNORM manual sRGB), return `float4(s, 1.0)`; otherwise (hardware SRGB target), return `float4(SrgbToLinear(s), 1.0)` so 8-bit sRGB dithering has identical `±0.5` LSB magnitude on both UNORM and SRGB swapchains while keeping exact black (`0`) and exact white (`255`) invariant and deterministic across identical frames.

### 5. Precision-Audited FP16 vs FP32 Buffer Boundaries

| Resource | Format | Rationale |
|---|---|---|
| `SceneBlackboard::hdrFormat` (scene HDR, TSAA color history, GTAO/SSR output) | `RGBA16_SFLOAT` | Pre-exposed radiance fits `[2.4e-4, 65000]`. |
| `SceneGiRenderer` `probes.irradiance` | `RGBA16_SFLOAT` | Indirect irradiance uses photometric `1/10000` scale; `.a` is `[0,1]` validity. |
| `SceneGiRenderer` `probes.distance`, `rays` | `RGBA32_SFLOAT` (retained) | `SceneGi.slang:81` stores `distance^2` with `maxDistance <= 10000` (`1e8 > 65504`). |
| `SceneVctRenderer` `radiance` atlas & 7 `transientLevels` | `RGBA16_SFLOAT` | Photometric radiance + `[0,1]` opacity fits FP16 cleanly; halves VCT bandwidth/VRAM. |
| `SceneVctRenderer` `surface` | `RGBA32_SFLOAT` (retained) | `SceneVct.slang:68` packs 24-bit integer RGB (`0..16,777,215`) into `.z`. |
| `SceneTsaaRenderer` `session.motion` & `historyDepth` | `RGBA32_SFLOAT` / `R32_SFLOAT` (retained) | Sub-pixel UV deltas (`<6.1e-5` at 1080p/4K) and metric depth require FP32. |
| `EnvironmentRenderFeature` reduced `volumes[]` | `RGBA32_SFLOAT` (retained) | `.w` stores world-space distance guide up to ~100 km (`>65504`). |
| `SceneEnvironmentRenderer` `ATMOSPHERE_INCIDENT` / `CLOUD_SCATTERING` LUTs | `RGBA32_SFLOAT` (retained) | Tiny 32×32/64×64 cached LUTs; zero per-frame bandwidth impact. |
| `WaterRenderFeature` FFT `H0`/ping-pong | `RGBA32_SFLOAT` (retained) | Complex FFT spectrum precision contract. |

### 6. Cross-Frame Dynamic Sky IBL Cache in `SceneEnvironmentRenderer`

- Replace fixed 32-float `LookupKey` with `std::vector<float>` (or keep `LookupKey` as `std::vector<float>`) so `MakeSkyIblKey` can store the exact key without hash collisions:
  - Quantized camera position: `qy = std::floor(cameraPos.y + 0.5f)` (1 m vertical grid); when volumetric clouds are active (`cloudCoverage > 0.f && cloudExtinction > 0.f`), `qx = std::floor(cameraPos.x / 16.f + 0.5f)` and `qz = std::floor(cameraPos.z / 16.f + 0.5f)` (16 m horizontal grid), else `0.f`.
  - Full `PackSceneMedium(medium)` with `SCENE_MEDIUM_LIGHTING_CACHE_SLOT.yzw` (volatile `lightingCacheOrigin`) zeroed so sub-quantization camera movement does not spuriously bust the cache.
  - Relevant quality dimensions/samples (`skyExtent`, `diffuseExtent`, `specularMipLevels`, `diffuseSamples`, `specularSamples`).
- Acquire `Program::DIFFUSE` (`diffuseExtent`, 1 mip, `RGBA16_SFLOAT`) and `Program::SPECULAR` (`skyExtent`, `specularMipLevels` mips, `RGBA16_SFLOAT`) via `AcquireCachedImage` (bounded by `quality.lookupCacheEntries` LRU capacity, cleared in `Reset()`).
- If both `diffuseUse.ready && specularUse.ready`, reuse both cached images directly without emitting `scene.sky.radiance`, `scene.sky.diffuse`, or `scene.sky.specular`.
- If either is not ready, create transient `RADIANCE` (`skyExtent`), run `scene.sky.radiance`, render whichever cached target(s) are not ready, and call `PublishCachedImage` on each rendered target.

### 7. Contract-Migration Updates to Existing Tests (8 Explicit Sites)

Because Change 2 intentionally retires `RGBA32_SFLOAT` scene HDR and `FSPrefilter32F`/`FSComposite`/`FSComposite32F`, adopts pre-exposure for HDR extensions/meters, and caches dynamic Sky IBL across frames, eight existing test sites must be updated alongside production code to match the new OpenSpec contract:
1. `engine/aurora/pipeline/test/SharedPassHeadersTest.cpp`: drop removed `FSPrefilter32F`/`FSComposite`/`FSComposite32F` from Bloom entry enumeration.
2. `engine/aurora/pipeline/test/PipelineFullscreenDontCareBlindTest.cpp`: assert half-res bloom output without `scene.bloom.composite` and verify single-pass merged `scene.tonemap`.
3. `engine/aurora/core/test/renderer/TsaaAcceptanceTest.cpp`: bind `gBloomColor` + `gBloomSampler` (with `bloomParams = {0, 0, 0, 0}`) in its manual `ToneMapPassBindings` call.
4. `engine/aurora/core/test/renderer/RendererRuntimeFeatureTest.cpp` (`TsaaHdrConstantAndNonfiniteReferenceCases`): test FP16 finite max (`6e4`) instead of FP32 `3e38` (which overflows FP16 to `+Inf`).
5. `engine/aurora/core/test/renderer/TsaaResolveNativeTest.cpp` (`MeterProbe`): scale written radiance by `stage.preExposure` and metered readback by `stage.invPreExposure` per the pre-exposed HDR contract.
6. `engine/weather/render/native_test/EnvironmentNativeTest.cpp` (`EnvironmentProfileNativeTest`): on the repeat identical-sky frame after warm-up, expect dynamic Sky IBL cache hit (`expectProbes(false)`) while preserving bit-identical pixels (`EXPECT_EQ(Pixels({0, 1})->bytes, enabled)`).
7. `engine/aurora/core/test/renderer/HostSceneFixture.h` (`HostMaterialData`): include `<aurora/pipeline/GlobalBlock.slangh>` and scale emitted `gMaterial.tint.rgb` by `gGlobal.exposureParams.x` (clamped `[0.0, 65000.0]`, defaulting to `1.0` when `<= 0`) to match built-in `Unlit.slang` under Frame Pre-Exposure.
8. `engine/weather/render/native_test/EnvironmentNativeTest.cpp` (`MediumLightingProbe`): multiply `params.camera.w` by `stage.preExposure` on linear HDR modes (`input.mode < 16`; raw float-packing modes `>= 16` run with `hdr = false` / identity pre-exposure).

## Risks / Trade-offs

- **Risk: Existing custom test shaders returning raw un-pre-exposed colors under `hdr = 1, exposure != 0`** -> Mitigation: Audited all inline `SV_Target` shaders across `engine/aurora`, `engine/weather`, `engine/water`, `plugins/terrain`, `plugins/vegetation`, `engine/particle`. The three inline HDR test shaders (`MeterProbe`, `HostMaterialData`, and `MediumLightingProbe` `mode < 16`) are explicitly migrated in §7 (#5, #7, #8); all `EnvironmentNativeTest` HDR ground tests use `PRODUCTION_GROUND` (`Lit.slang`), and all built-in shaders fall back to `preExposure = 1.0` if `exposureParams.x <= 0`.
- **Risk: 8-bit dithering breaking strict `EXPECT_EQ` pixel tests** -> Mitigation: Dithering is deterministic screen-space IGN (`position.xy` only, zero frame noise), skipped at exact `0.0`, saturated at `1.0`, and bounded strictly to `±0.5/255` (`<= 1` LSB), preserving all `EXPECT_EQ` repeat-frame comparisons, exact black/white checks, and `±1..3` calibrated ramp tolerances.
- **Risk: Sky IBL cache key missing a dynamic sky input (e.g. cloud offset / sun direction / altitude)** -> Mitigation: Key incorporates all `SCENE_MEDIUM_VECTOR_COUNT` packed floats (except raw `lightingCacheOrigin`, replaced by quantized `(qx, qy, qz)`) plus quality dimensions/samples.
