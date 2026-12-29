# Verification — `add-water-hybrid-ocean-anomalies`

Date: 2026-12-23
Branch: `feat/water-hybrid-ocean-anomalies` (branched from `water_module`)

## Workflow & Blind Isolation Summary

1. **Role separation**: Test authoring (`water-test-author`) and production implementation (`water-implementer`) ran in separate isolated agent contexts with `openspec/changes/add-water-hybrid-ocean-anomalies/specs/water/spec.md` as the sole shared contract.
2. **TDD Red confirmed**: `WaterAnomalyTest.cpp` failed initially with missing `<water/body/OceanAnomaly.h>`.
3. **Physical blind isolation**: All 6 new feature test files were moved outside the workspace (`scratch/blind_tests/`) and CMake was refreshed before production implementation and before every production fix iteration.
4. **Blind fix iteration**:
   - Production deviations fixed blindly by `water-implementer`:
     - `ValidateOceanBreakingWaveFeature`: reject non-positive `waveHeight` (`<= 0.f`).
     - `ResolveBreakingWavePhase` & `OceanWaterBody::Step` `cycleIndex`: treat `phaseOffset` as normalized `[0, 1)` phase offset added after `wavePhaseSeconds / cycleDuration`.
     - `OceanWaterBody::SampleSurface`: track `baseSpectrumDisp` so `fftAttenuation` attenuates only base FFT/Gerstner displacement and never `WaveParticle` (`SampleNonGerstnerWave`).
   - Test fixture fixes applied by `water-test-author`:
     - `WaterAnomalyTest.cpp`: align drifter input Y with depressed whirlpool surface height (`EvaluateSurfaceDrifters` snap contract).
     - `WaterAnomalyArchiveTest.cpp`: provide valid Gerstner `wave` state on syncable `WaterBodySyncState`.
     - `WaterAnomalyRenderTest.cpp`: fix `AnomalyBuildContext::SetCamera` to use Aurora's right-handed LookAt convention.
     - `WaterAnomalyNativeTest.cpp`: pass monotonic revision `seq` to `UpdateView`.

## Build & Test Results

| Check | Result |
|---|---|
| `WaterTest` (incl. `WaterAnomalyTest.cpp`) | PASS (`0.13 s`) |
| `Water.InterfaceTest` | PASS (`0.03 s`) |
| `Water.AssetsTest` (incl. `WaterAnomalyArchiveTest.cpp`) | PASS (`0.04 s`) |
| `Water.RenderTest` (incl. `WaterAnomalyRenderTest.cpp`, OBB hole-punch, dying guard, 4-tier LOD) | PASS (`4.00 s`) |
| `Water.WorldTest` (incl. `WaterAnomalyWorldTest.cpp`) | PASS (`0.11 s`) |
| `Water.ModuleTest` | PASS (`0.25 s`) |
| `Water.RenderAdaptorTest` | PASS (`0.07 s`) |
| `Water.EditorTest` (incl. `WaterAnomalyEditorTest.cpp`) | PASS (`0.05 s`) |
| `JoltWaterTest` | PASS (`0.71 s`) |
| `TerrainWaterTest` | PASS (`0.01 s`) |
| `Water.NativeTest` (host Apple M4 Metal GPU, 17/17 tests incl. `PlungingRibbonObbHolePunchHasWatertightSeam`) | PASS (`5.11 s`) |
| Headless `SKY_BUILD_WATER=OFF` (`WaterTest`, `Water.InterfaceTest` in `/tmp/sky-water-off-build`, cleaned up) | PASS (`0.77 s`) |
| `python3 python/shader_headers.py --config engine/water/resources.json --context-config engine/aurora/resources.json --check` | PASS (exit 0) |
| `python3 python/shader_project.py` (`collect` + `project_requirements` for `vulkan`, `metal`, `d3d12`) | PASS (`COLLECT_OK 2`, all 3 backends `OK 2`) |
| `python3 python/tests/test_cmake_source_ownership.py` | PASS (`26 tests`, `1 skipped`) |
| `openspec validate add-water-hybrid-ocean-anomalies --strict` | PASS |

## Option 1 + 4-Tier Adaptive LOD & Hollow Barrel Visual Refinement

- Added synchronized `PLUNGING_RIBBON` OBB hole-punch (`WaterMeshletCullPass.h`: `breakingHolesPosDir[8]`, `breakingHolesExtents[8]`, `anomalyHoleCounts`; `holeActive` bit `4u` in `breakingTiming[i].w` strictly for drawn visible ribbons with physical `peakAmp = bw.waveHeight * maxPhase >= 0.03f`), GPU/CPU soft-meshlet parity, and base ocean FS OBB `discard`.
- Upgraded both template meshes to 4-tier distance-adaptive nonlinear static LOD (`uint16_t`-safe, no hardware HS/DS tessellation):
  - `POLAR_FUNNEL` (`r = pow(u, 1.65)`): `64×128`, `40×80`, `24×48`, `12×24`.
  - `PLUNGING_RIBBON` (`v` clustered across `[0.35, 0.78]`): `144×72`, `96×48`, `56×28`, `28×16`.
- Blind fix caught & resolved `peakAmp` missing `bw.waveHeight` scaling (`WaterRenderFeature.cpp`), and `water-test-author` sized the test ribbon (`110×110`) to assert partial interior culling (`0 < instanceCount < baseInstances`).
- Replaced `skirtSink` with perimeter overlap (`max(0.30, min(halfL, halfW) * 0.025)`), smooth C1 bell-arch lateral taper, and an 8-knot C1 Catmull-Rom hollow C-barrel profile (`WaterOceanCommon.slangh`).
- Eliminated the `lipThinMask == 0.08` color discontinuity by blending `thickness` continuously from real scene depth (`lerp(thickness, barrelThickness, thinBlend)`), matching `baseBody` identically to the non-thin-wall deep-ocean branch when `hasSeabed == false`, and making `abyssT` (`thickness > 26.0`) continuous across `isThinWall`, with attenuated green-filtered sky refraction and deep cavity AO (`WaterDepth.slang`, `WaterSurface.slang`).
- Re-recorded `examples/water_showcase/recordings/09_hybrid_ocean_anomalies.mp4` (`75` frames, `meanInterFrameDiff = 8.892 / 255`) and `10_hybrid_ocean_anomalies_debug.mp4` (`60` frames, `meanInterFrameDiff = 1.396 / 255`) and verified all 4 keyframes visually.

## Post-Review Hardening (Batch A & Batch B — 2026-12-24)

Both batches followed strict OpenSpec-first + isolated Test Author (Red) + physically isolated Blind Implementer (Green) + full verification:

- **Batch A** (P0 & shader/core parity): Fixed reversed-edge `smoothstep` UB in `WaterOceanCommon.slangh`/`WaterDepth.slang`, `WaterPayload` v6 bool/tail-slot/`InspectWaterPayloadGeometry` validation, Metal/DX12/Vulkan `SV_IsFrontFace` parity, post-discard explicit gradients in `WaterDepth.slang`, `WaterSurface.slang` thin-wall sky refraction alignment and SSR point-sampled depth, Hi-Z 4-tap `maxSpan <= (1u << maxMip)` guard, `OceanOctreeCacheKey` `centerOffset` + multi-view/multi-body isolation, `WaterSurfaceSample::lipBounded` depth preservation, `EvaluateSurfaceDrifters` zero-length normal fallback, `EvaluateBuoyancyInternal` rotation/staging/clamp safety, `OceanAnomaly` float lower bounds & center `fftAttenuation` continuity, `WaveParticleSimulator` zero-capacity rejection & deterministic eviction, `CompositeWaveSimulator` delta-normal accumulation & export capping, `InfiniteOceanGeometry` octree vertical bounds, and `ResolveOceanFftRuntimeParams` NaN guard.
- **Batch B** (assets/sync, session, adaptor/render source, bridges, editor/CMake, docs & test hardening): Added shared `WaterStateLimits` composite bounds (`MAX_BODY_COMPOSITE_DEPTH = 4`, `MAX_SYNC_COMPOSITE_DEPTH = 8`, `MAX_COMPOSITE_CHILDREN = 8`, `MAX_COMPOSITE_NODES = 64`), unconditional `syncable == false` payload validation, duplicate `bodyId` & `externalWind` range checks, mid-stream `archive.Invalidate()`, `OceanBreakingWaveFeature::waveHeight` `RANGE_MIN = 0.01f`, `WaterSnapshot::timeScale`, transactional `WaterSession::ApplySyncState` with stale `pending` cleanup, `WaterSystem::OnWorldReset` state reset & drifter pause/`timeScale`, `WaterRenderSource` `LoadAsset` reload detection & non-destructive cache eviction + `WaterRenderFeature::PruneCustomMeshes`, `ClearBedHeightProviderIfMatch` + `TerrainWaterBridge::Setup(std::shared_ptr<IWaterSession>, ...)` ownership/lifetime hardening, `WaterEditorService` `static_assert` against `WaterDebugView::END`, `AssetTool` CMake deps on `Water.World`/`Water.Render`, doc alignment (`design.md`, `docs/features/water-system-design.md`), and strengthened/cleaned tests across `WaterTest`, `WaterAnomalyArchiveTest`, `WaterWorldTest`, `WaterRenderSourceTest`, `WaterAnomalyRenderTest`, `WaterAnomalyNativeTest`, `TerrainWaterTest`, and `JoltWaterTest`.

| Final Verification Check (2026-12-24) | Result |
|---|---|
| `openspec validate add-water-hybrid-ocean-anomalies --strict` | PASS (`Change 'add-water-hybrid-ocean-anomalies' is valid`) |
| `python3 python/shader_headers.py --config engine/water/resources.json --context-config engine/aurora/resources.json --check` | PASS (exit `0`) |
| `python3 python/tests/test_cmake_source_ownership.py` | PASS (`Ran 26 tests in 1.505s`, `OK (skipped=1)`) |
| `WaterTest` | PASS (`0.17 sec`) |
| `Water.InterfaceTest` | PASS (`0.04 sec`) |
| `Water.AssetsTest` | PASS (`0.03 sec`) |
| `Water.RenderTest` | PASS (`5.05 sec`) |
| `Water.NativeTest` (gpu) | PASS (`3.18 sec`) |
| `Water.WorldTest` | PASS (`0.10 sec`) |
| `Water.ModuleTest` | PASS (`0.29 sec`) |
| `Water.RenderAdaptorTest` | PASS (`0.08 sec`) |
| `Water.EditorTest` | PASS (`0.06 sec`) |
| `JoltWaterTest` | PASS (`0.74 sec`) |
| `TerrainWaterTest` | PASS (`0.03 sec`) |
| `SKY_BUILD_WATER=OFF` headless (`/tmp/sky-water-off-build`, cleaned up) | PASS (`3/3`: `WaterTest` `1.46 sec`, `Water.InterfaceTest` `0.33 sec`, `TerrainWaterTest` `0.03 sec`; total `1.84 sec`) |
| Total `ctest -R "Water"` | `100% tests passed out of 11` (`9.79 sec`) |

## Commit & Archive Status

Not committed and not archived (awaiting explicit user confirmation per `AGENTS.md`). Pre-existing unstaged edits to `.gitignore` and `AGENTS.md` were left untouched.
