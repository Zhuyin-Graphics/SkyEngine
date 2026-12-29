## Why

Pure heightfield vertex displacement on the base ocean mesh (`WaterDepth.slang`: `disp.x += breakRoll * excess` and `disp.y -= draw * pull`) hits hard geometric and optical ceilings for dramatic ocean anomalies:

- **Topological ceiling (breaking waves cannot curl)**: The base ocean is a single-valued 2.5D heightfield. Pushing crests horizontally beyond steepness limits causes self-intersection, inverted normals, and visual artifacts instead of hollow plunging/barrel waves.
- **Mesh orientation & LOD mismatch (whirlpool aliasing and collapse)**: The camera-centered Cartesian quadtree/soft-meshlet ocean grid (`InfiniteOceanGeometry`) produces severe diagonal aliasing, stretched triangles, and distant LOD collapse on steep deep whirlpool funnels.
- **Single-instance limits & hemisphere normal ceiling**: `OceanBodyParams::procedural` currently holds only one global `BreakingWaveSettings` and one global `WhirlpoolSettings`, and `WaterSurface.slang` reconstructs `ny = sqrt(saturate(1 - nx^2 - nz^2))`, assuming `ny >= 0`, which cannot shade overhanging breaking-wave inner walls without distortion, caustic bleed-through, or falsely triggering underwater Snell's window shading.

This change builds cleanly on Phase 1 (`water` spec) and Phase 2A (`add-water-fft-config-and-sync-codec`: `OceanFftCpuField`, `WaterPayload` v5, `WaterArchive` v4) to deliver a high-expressiveness, strictly localized **hybrid ocean anomaly architecture** integrated into SkyEngine's unified TBDR water G-Buffer pipeline.

## What Changes

- **Hybrid Ocean Anomaly Model (`engine/water/core`, `Water.Interface`, Core-only)**:
  - Split breaking waves into `BreakingWaveMode::SPILLING` (stays on the base FFT/Gerstner ocean mesh via Jacobian/crest foam and spray anchors) and `BreakingWaveMode::PLUNGING_RIBBON` (base ocean OBB GPU/CPU meshlet hole-punch + fragment discard synchronized strictly with drawn instances via `holeActive` bit `4u`, paired with an instanced continuous single-sheet S-fold trough-to-barrel parametric ribbon patch with outer perimeter overlap, double-sided rendering, attenuated green-filtered thin-wall SSS, and trailing base-ocean foam).
  - Split whirlpools into `WhirlpoolMode::HEIGHTFIELD` (gentle shallow vortex on the base ocean) and `WhirlpoolMode::POLAR_FUNNEL` (GPU meshlet hole-punch + CPU fallback hole-punch parity + seam fragment discard on the base ocean paired with an instanced nonlinear polar radial funnel mesh with 4-tier distance-adaptive template LOD, spiral waves/foam, and throat absorption/mist).
  - Support bounded multi-instance feature lists on `OceanBodyParams`, `WaterRenderBodyDraw`, and `WaterBodySyncState` (`OceanWhirlpoolFeature` up to `MAX_OCEAN_WHIRLPOOLS = 4`, `OceanBreakingWaveFeature` up to `MAX_OCEAN_BREAKING_WAVES = 8`) with explicit overlap rejection for intersecting `POLAR_FUNNEL` `seamRadius` circles and defined legacy fallback semantics for `OceanProceduralSettings`.
  - Match `OceanWaterComponent`'s existing `ActorWorldOffset` translation convention so moving the Ocean Actor shifts bounds and all authored anomaly `centerXZ` coordinates together.
  - Add shared pure analytical CPU/GPU field evaluators (`EvaluateWhirlpoolField`, `EvaluateBreakingWaveField`) in `engine/water/core` so `OceanWaterSurface::SampleSurface` (buoyancy, swimming, drifters) matches GPU drawdown/crest elevation, tangential swirl, radial inflow, forward surge velocity, and foam.
  - Add a decoupled pure-data emitter query (`EvaluateAnomalyEmitters`) returning lip/impact line and whirlpool throat/rim anchors for Phase 3 `Particle`/`Audio` integration with zero dependency on `engine/particle` or `engine/audio`.
- **Full-Sphere TBDR Normal Encoding, 16-Bucket `bodyAux.r`, Caustic Suppression & TSAA Reactive (`WaterDepth.slang` / `WaterSurface.slang`)**:
  - Upgrade `surfaceData.zw` from hemisphere `(nx, nz + 2.0)` to octahedral full-sphere encoding `(oct.x, oct.y + 2.0)` at zero extra G-Buffer bandwidth, preserving the `surfData.w <= 0.5` background discard sentinel (so Subpass 2 `water.tsaa.reactive` automatically emits `reactive = 1.0` for all anomaly pixels without ghosting).
  - Upgrade `bodyAux.r` to 16-bucket packing (`bodyIdx` in bits `0..2`, `isThinWall` in bit `3`) decoded unconditionally before the single-body fast path in `WaterSurface.slang`, guarding `underwaterView` (`!isThinWall`), suppressing seabed caustics projection on thin-wall curling sheets, attenuating raw sky refraction bleed with green-filtered transmission, and driving backlit olive-emerald thin-wall SSS from `barrelThickness` even against open sky (`hasSeabed == false`).
- **Fixed UBO Pass Bindings, Hole-Punch Parity, 4-Tier Adaptive Template LOD, Bounds Padding & Foam Trail (`engine/water/render`, `engine/water/assets/shaders/water/`, `engine/water/resources.json`)**:
  - Pass compact fixed-size ConstantBuffer arrays (`WaterMeshletCullPass.h` and `WaterDepthPass.h`, including `breakingHolesPosDir[8]`, `breakingHolesExtents[8]`, and `anomalyHoleCounts`) for cross-backend stability (Vulkan/Metal/D3D12) with zero new descriptor bindings or StorageBuffer requirements.
  - Extend `WaterMeshletCull.slang` and the CPU soft-meshlet fallback path to cull ocean meshlets completely inside active `POLAR_FUNNEL` `seamRadius - xzPad` circles and active drawn `PLUNGING_RIBBON` inner OBB bounds (`halfL - xzPad`, `halfW - xzPad`), discard inner fragments in `WaterDepth.slang` (synchronized via `holeActive` bit `4u` in `breakingTiming[i].w`), fold anomaly heights/drawdowns into `verticalBoundsPadding`, and frustum-cull anomaly instances on CPU before submission.
  - Generate 4-tier distance-adaptive nonlinear static template LOD meshes (all `uint16_t`-safe, zero hardware HS/DS tessellation) for both `POLAR_FUNNEL` (`64×128`, `40×80`, `24×48`, `12×24`) and `PLUNGING_RIBBON` (`144×72`, `96×48`, `56×28`, `28×16`).
  - Accumulate decaying post-plunge whitewater foam trails on the base ocean FS behind active `PLUNGING_RIBBON` breaking waves with zero extra passes.
  - Render instanced nonlinear Polar Funnel and Plunging Ribbon meshes directly into Subpass 0 (`"water.depth"`) using shared `EvalOceanBaseDisplacement` + C1-continuous anomaly helpers so Subpass 1 (`"water.surface"`) fuses refraction, SSS, SSR, GGX specular, foam, and aerial fog uniformly with zero pasted-patch artifacts (explicitly using single-layer `D32` depth + thin-wall transmission).
- **Wire Encoding, Archive, Metadata, Editor & Debug View (`engine/water/{assets,render,adaptor,editor}`)**:
  - Bump `WaterPayload` to `VERSION = 6` and `WaterArchive` to `VERSION = 5` with transactional decoding and strict validation.
  - Add `WaterDebugView::ANOMALY_PATCHES` (before `END = 13`) wired through `Water.Editor` debug actions.
  - Register all new anomaly structs and enums solely in `Water.Metadata` to drive generic reflected inspector editing (`ReflectedFormView` / `ReflectedInspectorPanel`).

## Capabilities

### Modified Capabilities

- `water`: Hybrid ocean anomalies (Spilling vs. Plunging Ribbon breaking waves, Heightfield vs. Polar Funnel whirlpools with GPU/CPU meshlet hole-punch), full-sphere octahedral TBDR G-Buffer normal encoding, 16-bucket `bodyAux.r` thin-wall flag with caustic suppression and underwater guard, base-ocean breaking-wave foam trails, automatic TSAA reactive coverage, fixed UBO pass bindings, Ocean Actor XZ offset alignment, overlap/legacy contracts, shared CPU/GPU anomaly field parity, decoupled VFX emitter anchors, `WaterPayload` v6, `WaterArchive` v5, `Water.Metadata` reflection, `WaterDebugView::ANOMALY_PATCHES`, and updated `engine/water/resources.json` cook inventory.

## Impact

Scoped strictly to `engine/water/{core,assets,render,adaptor,editor}`, `engine/water/resources.json`, and `docs/features/water-system-design.md`. No `plugins/water` is created, and no changes are required in `engine/core`, `engine/framework`, `engine/aurora`, or `engine/particle`. `SKY_BUILD_WATER=OFF` headless builds of `Water.Interface` and `Water` remain intact. Commit and archive remain user-controlled.
