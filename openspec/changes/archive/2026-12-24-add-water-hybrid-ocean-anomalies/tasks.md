## 1. Core Anomaly Data Model, Validation, Transform Offset & CPU Evaluators

- [x] 1.1 Create `engine/water/core/include/water/body/OceanAnomaly.h` and `engine/water/core/src/body/OceanAnomaly.cpp` (`BreakingWaveMode`, `WhirlpoolMode`, `WaterAnomalyEmitterKind`, `OceanWhirlpoolFeature`, `OceanBreakingWaveFeature`, `OceanAnomalyFieldSample`, `WaterAnomalyEmitter`, `OceanAnomalySyncState`, `WaterStateLimits::MAX_OCEAN_WHIRLPOOLS = 4`, `MAX_OCEAN_BREAKING_WAVES = 8`, `ValidateOceanWhirlpoolFeature`, `ValidateOceanBreakingWaveFeature`, `ValidateOceanAnomalies` with non-overlapping `POLAR_FUNNEL` `seamRadius` check, `ResolveBreakingWavePhase`, `EvaluateWhirlpoolField` with C1 outer boundary, `EvaluateBreakingWaveField`, `EvaluateAnomalyEmitters`).
- [x] 1.2 Wire anomaly collections into `OceanBodyParams`, `WaterRenderBodyDraw`, and `WaterBodySyncState::oceanAnomalies`, formalize legacy `OceanProceduralSettings` fallback (`whirlpools` empty vs. non-empty), fold `max(drawdownDepth)` and `max(waveHeight)` into `verticalBoundsPadding`, and add deduplicated per-`(featureIndex, cycleIndex)` `emitImpactRipple` `WaveDisturbance` emission.
- [x] 1.3 Compose active whirlpool and breaking-wave fields inside `OceanWaterSurface::SampleSurface` so buoyancy, swimming, and drifters match GPU elevation, slope normal, swirl/inflow/surge velocity, and foam.
- [x] 1.4 Update `OceanWaterComponent::CreateBody` in `engine/water/adaptor/src/WaterBodyComponents.cpp` to add `ActorWorldOffset(GetActor())` XZ translation to `params.procedural.whirlpool.centerXZ`, `params.whirlpools[i].centerXZ`, and `params.breakingWaves[i].centerXZ`.

## 2. TBDR Octahedral Normals, 16-Bucket `bodyAux.r`, Caustic Suppression & TSAA Reactive

- [x] 2.1 Upgrade `surfaceData.zw` normal encoding/decoding in `WaterDepth.slang` and `WaterSurface.slang` from hemisphere `(nx, nz + 2.0)` to full-sphere octahedral `(oct.x, oct.y + 2.0)` preserving the `surfData.w <= 0.5` background discard sentinel (automatically feeding `FSReactive` `reactive = 1.0` in Subpass 2 `water.tsaa.reactive`).
- [x] 2.2 Pack `bodyAux.r = (float(bodyIdx) + (isThinWall ? 8.0 : 0.0) + 0.5) / 16.0` in `WaterDepth.slang` and decode `packedAux` / `isThinWall` / `bodyIdx` unconditionally **before** the single-body fast path (`display.w <= 1.5`) in `WaterSurface.slang`.
- [x] 2.3 Guard `underwaterView` with `!isThinWall`, suppress seabed caustics projection when `isThinWall == true`, and drive thin-wall Beer-Lambert transmission and backlit emerald SSS from `barrelThickness` even when `hasSeabed == false`.

## 3. Fixed UBO Pass Bindings, Polar Funnel Whirlpool & GPU/CPU Hole-Punch Parity

- [x] 3.1 Add fixed-size ConstantBuffer arrays to `WaterMeshletCullPass.h` (`whirlpoolHoles[4]` + count) and `WaterDepthPass.h` (up to 4 whirlpools + 8 breaking waves + draw/instance metadata), reusing the Subpass 0 binding set across base ocean, polar funnel, and plunging ribbon draws.
- [x] 3.2 Extract shared Slang ocean displacement and C1-continuous whirlpool funnel helpers (`EvalOceanBaseDisplacement`, `EvalWhirlpoolFunnel`, `EvalWhirlpoolFunnelSum`).
- [x] 3.3 Implement inner-AABB meshlet culling (`seamRadius - xzPad`) in BOTH `WaterMeshletCull.slang` AND the CPU soft-meshlet fallback path in `WaterRenderFeature`, plus base ocean fragment discard (`dist < seamRadius`) in `WaterDepth.slang`.
- [x] 3.4 Generate nonlinear polar funnel template mesh LOD buffers in `WaterRenderFeature`, perform CPU `[0, w]` frustum culling per anomaly instance, and render instanced `POLAR_FUNNEL` whirlpools into Subpass 0 with overlap epsilon, inner FFT attenuation, polar spiral secondary waves/foam, and throat absorption/mist.

## 4. Plunging Ribbon Breaking Wave, Base-Ocean Foam Trail & Shader Inventory

- [x] 4.1 Generate nonlinear procedural plunging ribbon template mesh buffers (`v` clustered along curling lip) in `WaterRenderFeature` with CPU `[0, w]` frustum culling.
- [x] 4.2 Add double-sided (`CullMode::NONE`) Subpass 0 rendering for `PLUNGING_RIBBON` instances using pure parametric swell-to-curl-to-plunge deformation, bottom-edge seam blending to `EvalOceanBaseDisplacement + EvalWhirlpoolFunnelSum`, `SV_IsFrontFace` normal flip, `barrelThickness` written to `surfaceData.x`, and `isThinWall = true`.
- [x] 4.3 Accumulate decaying post-plunge whitewater foam trails behind active `PLUNGING_RIBBON` breaking waves in the base ocean fragment shader of `WaterDepth.slang`.
- [x] 4.4 Register all new anomaly shader programs/entries and `WATER_DEBUG_VIEW` variants in `engine/water/resources.json` (shared `WaterOceanCommon.slangh` automatically collected by `shader_project.py`).

## 5. Wire Encoding, Archive, Sync, Metadata & Debug View

- [x] 5.1 Bump `WaterPayload` to `VERSION = 6` with canonical bool, enum `< END`, count, radius, and non-overlapping `POLAR_FUNNEL` validation; reject legacy/corrupted payloads without mutating `out`.
- [x] 5.2 Bump `WaterArchive` to `VERSION = 5` to serialize `OceanBodyParams` anomaly lists and transactional `WaterBodySyncState::oceanAnomalies` in `SaveWaterSyncState` / `LoadWaterSyncState`.
- [x] 5.3 Register `BreakingWaveMode`, `WhirlpoolMode`, `WaterAnomalyEmitterKind`, `OceanWhirlpoolFeature`, and `OceanBreakingWaveFeature` solely in `Water.Metadata` (`RegisterWaterMetadata`) for generic reflected inspector editing.
- [x] 5.4 Add `WaterDebugView::ANOMALY_PATCHES` before `END` (`END = 13`), implement anomaly patch/seam/curl-phase visualization in `WaterDepth.slang` / `WaterSurface.slang`, and confirm `Water.Editor` exposes it in `View -> Water Debug`.

## 6. Tests, Shader Cook Validation & Documentation

- [x] 6.1 Add unit tests in `WaterTest` (validation, `END` bounds, `POLAR_FUNNEL` seam overlap rejection, legacy fallback vs. authoritative `whirlpools`, C1 outer boundary, CPU field parity, `EvaluateAnomalyEmitters`, deduplicated impact ripple), `WaterWorldTest` (`OceanWaterComponent::CreateBody` XZ offset forwarding), `Water.AssetsTest` (`WaterArchive` v5 round-trip & corruption/overlap rejection), and `Water.RenderTest` (`WaterPayload` v6 round-trip, bounds padding, CPU soft-meshlet fallback hole-punch, and instance frustum culling).
- [x] 6.2 Add native GPU tests in `Water.NativeTest` verifying `POLAR_FUNNEL` GPU/CPU hole-punch continuity, `PLUNGING_RIBBON` overhanging octahedral normals + single-body fast path `isThinWall` SSS + caustic suppression + no false underwater flip (including `hasSeabed == false`), base-ocean foam trail, TSAA reactive output `1.0`, and `WaterDebugView::ANOMALY_PATCHES` rendering.
- [x] 6.3 Run `python/shader_headers.py` and `python/shader_project.py` on `engine/water/resources.json` (`vulkan`, `metal`, `d3d12`), verify `CMakeSourceOwnership` and `SKY_BUILD_WATER=OFF`/`ON` builds, update `docs/features/water-system-design.md`, and run `openspec validate add-water-hybrid-ocean-anomalies --strict`.

## 7. Option 1 Seamless OBB Breaking Wave & 4-Tier Adaptive Template LOD

- [x] 7.1 Extend `WaterMeshletCullPass.h` (`breakingHolesPosDir[8]`, `breakingHolesExtents[8]`, `anomalyHoleCounts`) and regenerate `WaterMeshletCullPass.slangh` via `python3 python/shader_headers.py --update`.
- [x] 7.2 Implement synchronized `PLUNGING_RIBBON` OBB hole-punch (`holeActive` bit `4u` in `breakingTiming[i].w`, strictly for drawn visible ribbons with `peakAmp >= 0.03f`) in `WaterRenderFeature.cpp`, `WaterMeshletCull.slang`, CPU soft-meshlet fallback, and base ocean FS `discard` in `WaterDepth.slang`, plus clean OBB seam ring highlight in `ANOMALY_PATCHES`.
- [x] 7.3 Upgrade both `POLAR_FUNNEL` (`64×128`, `40×80`, `24×48`, `12×24`, `r = pow(u, 1.65)`) and `PLUNGING_RIBBON` (`144×72`, `96×48`, `56×28`, `28×16`, `v` clustered across `[0.35, 0.78]`) to 4-tier distance-adaptive nonlinear static template LOD in `WaterRenderFeature`.
- [x] 7.4 Replace `skirtSink` with outer perimeter overlap (`max(0.30, min(halfL, halfW) * 0.025)`) and C1-zero envelope, implement a continuous single-sheet C1 8-knot Catmull-Rom hollow C-barrel profile in `WaterOceanCommon.slangh` with smooth bell-arch lateral taper, restrict `isThinWall` to the upper curling lip/roof with continuous `thickness` blending and `abyssT` darkening, and attenuate/green-filter sky refraction bleed in `WaterSurface.slang`.
- [x] 7.5 Update blind tests (`WaterAnomalyRenderTest.cpp`, `WaterAnomalyNativeTest.cpp`) for UBO reflection, CPU OBB hole-punch, dying ribbon no-hole, 4-tier LOD vertex/index counts, and watertight Metal GPU seam (zero magenta leaks); verify all 11 suites, shader cook validation, Editor re-recordings, keyframes, and docs.

## 8. Multi-Interface Curling Wave Modeling, Thin-Lip Compact-Cavity Profile, Plateau Crest & Wireframe Subdivision

- [x] 8.1 Add shared `EvaluateBreakingWaveProfilePoint` (thin-lip, compact upper-crescent cavity 8-knot Catmull-Rom + plateau crest envelope `1 - Smoothstep(0.68, 0.96, |c|/halfL)`), `BreakingWaveVerticalInterface`, `BreakingWaveWaterInterval`, `BreakingWaveColumnSample`, `EvaluateBreakingWaveColumn`, and `EvaluateBreakingWaveFieldAtPoint` to `<water/body/OceanAnomaly.h>` / `OceanAnomaly.cpp`; wire `position.y`-aware 3D interval sampling into `OceanWaterBody::SampleSurface` and update `EvaluateAnomalyEmitters` `BREAKING_LIP` anchor to match `P3(p)`.
- [x] 8.2 Sync `WaterOceanCommon.slangh` (`EvalBreakingWaveRibbonPos`) and `WaterDepth.slang` (`drawKind == 2u` normal blending without double-counting FFT slope, `lipThinMask` over `v in [0.30, 0.58]`, and dense template grid visualization in `WaterDebugView::WIREFRAME` for `drawKind == 1u / 2u`).
- [x] 8.3 Add blind TDD unit/native GPU tests in `WaterAnomalyTest.cpp` and `WaterAnomalyNativeTest.cpp` covering plateau crest envelope, multi-interface `(x, z)` vertical intervals (`y0 < y1 < y2`), air-cavity vs lip-layer submersion (`EvaluateWaterSubmersion`), lip emitter `P3` alignment, seamless OBB normal continuity, and `WIREFRAME` ribbon subdivision lines.
- [x] 8.4 Author `curling_wave_spray.particle` + `spray_foam.png` in `examples/water_showcase/` attached along the curling lip in `07_curling_wave_barrel.world`, and verify Beauty PIE, `WIREFRAME`, and `ANOMALY_PATCHES` in `SandboxEditor` + re-record `11_curling_wave_barrel.mp4`.
